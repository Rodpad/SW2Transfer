#if defined(__SWITCH__) && defined(SW2_PLUGIN)
#include "../plugin/spare.h"
#endif
#include "net.h"
#include "ops.h"
#include "zipstream.h"
#include <algorithm>
#include <set>
#include <new>
#ifdef __SWITCH__
#include <malloc.h>
#endif
#include <chrono>
#include <condition_variable>
#include <map>
#include <thread>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#ifdef __SWITCH__
#include <switch.h>
#endif

double nowSec() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

// Horizon never moves a thread to another core, and new threads start on the
// creator's core, so spread the workers out explicitly.
// Start-up steps in the background plugin's log (it has no screen to show a failure).
#ifdef SW2_PLUGIN
#define PSTEP(...) logf(__VA_ARGS__)
#else
#define PSTEP(...) do {} while (0)
#endif

static void pinThread(int core) {
#if defined(__SWITCH__) && !defined(SW2_PLUGIN)  // the plugin keeps the core its process is given
  u64 mask = 0;
  svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
  std::vector<int> cores;
  for (int c = 1; c < 64; c++) if (mask & (1ull << c)) cores.push_back(c);  // leave core 0 to the UI
  if (cores.empty()) return;
  int c = cores[core % cores.size()];
  Result rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, c, 1u << c);
  PSTEP("thread %d: core mask 0x%llx, pinned to core %d (rc 0x%x)", core, (unsigned long long)mask, c, rc);
  (void)rc;
#else
  (void)core;
#endif
}

// ------------------------------------------------------------------ log
static std::mutex logMu;
struct LogLine { double t; std::string s; };  // seconds since start
static std::deque<LogLine> logLines;
// The file is only open while a line is written, so that it can be opened from
// the web page meanwhile (a file open for writing can't be). While somebody
// reads it, it can't be written: those lines wait for the next one.
static char logPath[128] = "";
static size_t logWaiting = 0;  // the last lines of logLines, not in the file yet
static void writeLogLocked() {
  if (!logPath[0] || !logWaiting) return;
  FILE* f = fopen(logPath, "a");
  if (!f) return;
  for (size_t i = logLines.size() - std::min(logWaiting, logLines.size()); i < logLines.size(); i++)
    fprintf(f, "[%8.1f] %s\n", logLines[i].t, logLines[i].s.c_str());
  fclose(f);
  logWaiting = 0;
}
void setLogFile(const char* path) { std::lock_guard<std::mutex> lk(logMu); snprintf(logPath, sizeof logPath, "%s", path); }
// No more lines go to the file (they still go to the in-memory log). The plugin
// core MUST call this before it unmounts the SD card: nothing may touch the
// card after FS has gone, in the plugin that halts the console (see leave()
// in plugin/plugin_main.cpp).
void closeLogFile() { std::lock_guard<std::mutex> lk(logMu); writeLogLocked(); logPath[0] = 0; }
void rotateLog(const char* path, const char* prev) {
  remove(prev);
  if (rename(path, prev) != 0) remove(path);  // (no last log, or it can't be moved: start empty anyway)
  if (FILE* f = fopen(path, "w")) fclose(f);
}
void logf(const char* fmt, ...) {
  char b[512];
  va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
  std::lock_guard<std::mutex> lk(logMu);
  // Never throws: it is called where running out of memory is being handled.
  static const double t0 = nowSec();
  const double t = nowSec() - t0;
  try { logLines.push_back({t, b}); logWaiting++; writeLogLocked(); }
  catch (const std::bad_alloc&) {
    writeLogLocked();
    logLines.clear(); logWaiting = 0;
    if (logPath[0]) if (FILE* f = fopen(logPath, "a")) { fprintf(f, "[%8.1f] %s\n", t, b); fclose(f); }
  }
  while (logLines.size() > 200) logLines.pop_front();
  logWaiting = std::min(logWaiting, logLines.size());
#ifndef __SWITCH__
  fprintf(stderr, "%s\n", b);
#endif
}
std::vector<std::string> recentLog(int n) {
  std::lock_guard<std::mutex> lk(logMu);
  std::vector<std::string> out;
  for (int i = (int)logLines.size() - n; i < (int)logLines.size(); i++) if (i >= 0) out.push_back(logLines[i].s);
  return out;
}

// ------------------------------------------------------------------ stats
std::atomic<int64_t> g_bytesUp{0}, g_bytesDown{0};
std::atomic<int> g_connections{0};
const int MAX_CONNECTIONS = SW2_MAX_CONNECTIONS;
std::atomic<bool> g_listenerBroken{false};
std::atomic<bool> g_stopRequested{false};
std::atomic<bool> g_pauseRequested{false};
Signal g_mainWake;
std::atomic<int> g_ftpPort{0};
std::string g_sockMode;
double g_startedAt = 0;
ScreenGrab g_screen;
static std::mutex statMu;
static std::vector<TransferRef> transfers;
#ifdef SW2_PLUGIN
static const size_t MAX_FINISHED = 200;  // finished transfers kept for the lists
#else
static const size_t MAX_FINISHED = 5000;
#endif

// Thousands of small files leave a finished transfer each: keep the newest.
// (One not finished may just be between two chunks: kept.)
static void forgetFinishedLocked(double t) {
  auto over = [t](const TransferRef& x) { return x->conns <= 0 && ((x->total >= 0 && x->bytes >= x->total) || t - x->lastActive > 2.0); };
  size_t done = std::count_if(transfers.begin(), transfers.end(), over);
  if (done <= MAX_FINISHED) return;
  size_t drop = done - MAX_FINISHED;
  transfers.erase(std::remove_if(transfers.begin(), transfers.end(), [&](const TransferRef& x) { return drop && over(x) && drop--; }), transfers.end());
}

// ------------------------------------------------------------------ queue
void Rate::add(double now, double value, double tau) {
  // After a break (the console slept, or nobody asked) it starts again.
  if (t == 0 || now - t > 5 || value < v) { t = start = now; v = value; sum = weight = 0; return; }
  const double dt = now - t;
  if (dt < 0.2) return;
  const double a = 1 - exp(-dt / tau);
  sum += ((value - v) / dt - sum) * a;
  weight += (1 - weight) * a;
  t = now; v = value;
}
double Rate::eta(double left) const {
  if (t - start < 2 || get() < 1024) return -1;  // too early, or as good as stopped
  const double s = left > 0 ? left / get() : 0;
  return s < 100 * 3600 ? s : -1;
}
void etaText(double seconds, char* out, size_t n) {
  if (!n) return;
  out[0] = 0;
  if (!(seconds >= 0)) return;
  // Rounded, more the longer it is, so that it counts down calmly.
  const double step = seconds < 60 ? 5 : seconds < 600 ? 10 : 60;
  const long s = (long)(ceil(seconds / step) * step);
  if (s <= 5) snprintf(out, n, "a few seconds");
  else if (s < 60) snprintf(out, n, "%ld s", s);
  else if (s < 600 && s % 60) snprintf(out, n, "%ld min %ld s", s / 60, s % 60);
  else if (s < 3600) snprintf(out, n, "%ld min", s / 60);
  else if (s / 60 % 60) snprintf(out, n, "%ld h %ld min", s / 3600, s / 60 % 60);
  else snprintf(out, n, "%ld h", s / 3600);
}

// All under statMu, in fixed memory.
struct ClientQueue {
  uint64_t uid = 0;       // 0: free
  char id[24] = "";       // the client's; "": transfers whose client reports nothing
  unsigned report = 0;    // the latest report counted (they can arrive out of order)
  int files = 0, left = 0, failed = 0;
  int64_t total = 0, done = 0;
  double last = 0;        // when something last moved or was reported
  Rate rate;
  bool waiting = false;   // the client is waiting for its user to answer a question: no estimate
  bool known() const { return id[0] != 0; }
};
static ClientQueue queues[8];
static char cancelledQueues[8][24]; static int cancelledAt = 0;  // a late report must not bring one back
static uint64_t queueUid = 0;
static struct {
  QueueInfo info;         // running: the sums of its client queues that have ended; ended: how it ended
  double started = 0, ended = 0, lastUp = -100, lastDown = -100, ticked = 0, moved = 0;
  bool cancelled = false, gone = false;
  Rate speed;
} session;
// A small file takes longer than its bytes say: each one counts as this much more.
static const double FILE_COST = 256 * 1024;
static double queueWork(const ClientQueue& q) { return (double)q.done + FILE_COST * (q.files - q.left); }

static ClientQueue* queueOpenLocked(const char* id, double t) {
  ClientQueue* s = nullptr;
  for (auto& q : queues) {
    if (q.uid && !strcmp(q.id, id)) return &q;
    if (!q.uid && !s) s = &q;
  }
  if (!s) return nullptr;
  if (session.info.state != QueueInfo::RUNNING) {
    const uint64_t n = session.info.id + 1;
    session.info = QueueInfo();
    session.info.id = n; session.info.state = QueueInfo::RUNNING;
    session.info.total = 0; session.info.files = 0;
    session.started = session.moved = t; session.cancelled = session.gone = false;
    session.lastUp = session.lastDown = -100;
  }
  *s = ClientQueue();
  s->uid = ++queueUid; s->last = t;
  snprintf(s->id, sizeof s->id, "%s", id);
  return s;
}
static void queueCloseLocked(ClientQueue& q, QueueInfo::State how, double t) {
  QueueInfo& i = session.info;
  if (!q.known()) q.total = q.done;
  if (how == QueueInfo::FINISHED) { q.done = q.total; q.left = 0; }  // (the client knows best)
  if (how == QueueInfo::CANCELLED) session.cancelled = true;
  if (how == QueueInfo::FAILED) { session.gone = true; q.failed += q.left; q.left = 0; }
  i.done += std::min(q.done, q.total); i.total += q.total;
  i.files += q.files; i.filesFailed += q.failed;
  i.filesDone += std::max(0, q.files - q.left - q.failed);
  q.uid = 0;
  for (auto& o : queues) if (o.uid) return;
  i.state = session.cancelled ? QueueInfo::CANCELLED : session.gone || i.filesFailed ? QueueInfo::FAILED : QueueInfo::FINISHED;
  i.filesLeft = std::max(0, i.files - i.filesDone - i.filesFailed);
  i.seconds = std::max(0.0, session.moved - session.started);
  session.ended = t;
}
// Counts what has moved since the last time, and ends the queues that are over.
static void queueTickLocked(double t) {
  const bool gap = t - session.ticked > 5;
  session.ticked = t;
  session.speed.add(t, (double)(g_bytesUp + g_bytesDown), 2);
  for (auto& q : queues) if (!q.known()) q.left = 0;  // (counted again: the files on their way)
  for (auto& p : transfers) {
    Transfer& x = *p;
    if (x.copy || x.queue == UINT64_MAX) continue;
    if (!x.queue) {
      // Its first request may be about to say which queue it is from.
      if (t - x.started < 0.5) continue;
      if (x.cancelled || (x.conns <= 0 && t - x.lastActive > 3)) { x.queue = UINT64_MAX; continue; }  // over
      ClientQueue* q = queueOpenLocked("", t);
      if (!q) continue;
      x.queue = q->uid; q->files++;
    }
    for (auto& q : queues) {
      if (q.uid != x.queue) continue;
      const int64_t b = x.bytes;
      q.done += b - x.queueSeen; x.queueSeen = b;
      q.last = std::max(q.last, x.conns > 0 ? t : x.lastActive);
      session.moved = std::max(session.moved, x.conns > 0 ? t : x.lastActive);
      if (!q.known() && x.conns > 0) q.left++;
      if (x.conns > 0 || t - x.lastActive < 1.5) (x.upload ? session.lastUp : session.lastDown) = t;
    }
  }
  for (auto& q : queues) {
    if (!q.uid) continue;
    if (q.waiting) q.rate = Rate();  // starts again when the client carries on
    else q.rate.add(t, queueWork(q), 8);
    if (gap) q.last = t;  // (the console may have slept)
    const double idle = t - q.last;
    if (!q.known()) { if (idle > 3) queueCloseLocked(q, QueueInfo::FINISHED, t); }
    else if (idle > 6 && q.done >= q.total && q.total > 0) queueCloseLocked(q, QueueInfo::FINISHED, t);  // (a browser's own download doesn't tell; an open queue does, every 4 s)
    else if (idle > 20) queueCloseLocked(q, QueueInfo::FAILED, t);  // the client has gone
  }
}
static ClientQueue* queueReportLocked(const std::string& report, const std::string& end, double t) {
  char id[24]; unsigned n; int files, left, failed, used = 0; long long total, done;
  if (sscanf(report.c_str(), "%23[0-9A-Za-z].%u.%d.%d.%d.%lld.%lld%n", id, &n, &files, &left, &failed, &total, &done, &used) != 7) return nullptr;
  const bool waiting = used > 0 && report.compare((size_t)used, std::string::npos, ".w") == 0;  // (older clients send nothing after done)
  if (left < 0 || failed < 0 || files < left || files - left < failed || done < 0 || total < done) return nullptr;
  for (auto& c : cancelledQueues) if (!strcmp(c, id)) return nullptr;
  ClientQueue* q = nullptr;
  for (auto& o : queues) if (o.uid && !strcmp(o.id, id)) q = &o;
  if (!q && !end.empty()) return nullptr;
  if (!q && !(q = queueOpenLocked(id, t))) return nullptr;
  q->last = t;
  if (n > q->report || !q->report) {
    q->report = n;
    q->files = files; q->left = left; q->failed = failed; q->total = total;
    q->done = std::max<int64_t>(q->done, done);
    q->waiting = waiting;
    if (!q->rate.t) q->rate.add(t, queueWork(*q), 8);
  }
  if (!end.empty())
    queueCloseLocked(*q, end == "cancelled" ? QueueInfo::CANCELLED : end == "failed" ? QueueInfo::FAILED : QueueInfo::FINISHED, t);
  return q;
}
void queueReport(const std::string& report, const std::string& end) {
  std::lock_guard<std::mutex> lk(statMu);
  const double t = nowSec();
  queueTickLocked(t);
  queueReportLocked(report, end, t);
}
void queueTag(const TransferRef& x, const std::string& report) {
  if (!x || report.empty()) return;
  std::lock_guard<std::mutex> lk(statMu);
  const double t = nowSec();
  queueTickLocked(t);  // (first: the report's total includes what has just arrived)
  ClientQueue* q = queueReportLocked(report, "", t);
  if (!q || x->queue == q->uid) return;
  // (A file sent again at once keeps its row: only what comes now counts here.)
  if (x->queue) x->queueSeen = x->bytes;
  x->queue = q->uid;
}
static void queueCancelLocked() {
  const double t = nowSec();
  queueTickLocked(t);
  for (auto& q : queues) {
    if (!q.uid) continue;
    if (q.known()) { memcpy(cancelledQueues[cancelledAt], q.id, sizeof q.id); cancelledAt = (cancelledAt + 1) % 8; }
    queueCloseLocked(q, QueueInfo::CANCELLED, t);
  }
}
QueueInfo queueInfo() noexcept {
  std::lock_guard<std::mutex> lk(statMu);
  const double t = nowSec();
  queueTickLocked(t);
  QueueInfo i = session.info;
  if (i.state == QueueInfo::NONE) return i;
  if (i.state != QueueInfo::RUNNING) {
    i.receiving = session.lastUp >= 0; i.sending = session.lastDown >= 0;  // what it did, for its last popup
    i.endedAgo = t - session.ended; return i;
  }
  i.seconds = t - session.started;
  i.speed = session.speed.get();
  i.receiving = t - session.lastUp < 3; i.sending = t - session.lastDown < 3;
  if (!i.receiving && !i.sending) (session.lastDown > session.lastUp ? i.sending : i.receiving) = true;  // (between files: what it did last)
  i.filesLeft = 0;
  bool known = true, sure = true;
  double eta = 0;
  for (auto& q : queues) {
    if (!q.uid) continue;
    i.done += q.known() ? std::min(q.done, q.total) : q.done;
    i.filesFailed += q.failed;
    i.filesDone += std::max(0, q.files - q.left - q.failed);
    if (!q.known()) { known = false; continue; }
    i.total += q.total; i.files += q.files; i.filesLeft += q.left;
    if (q.waiting) sure = false;  // paused until its user answers: no estimate
    const double e = q.rate.eta((double)std::max<int64_t>(0, q.total - q.done) + FILE_COST * q.left);
    if (e < 0) sure = false;
    eta = std::max(eta, e);  // they run side by side: over when the slowest is
  }
  if (!known) { i.total = -1; i.files = i.filesLeft = -1; }
  i.eta = known && sure ? eta : -1;
  return i;
}

TransferRef transferAttach(const std::string& path, bool upload, int64_t total, const char* via) {
  std::lock_guard<std::mutex> lk(statMu);
  double t = nowSec();
  for (auto& x : transfers) {
    // A file being moved again after a pause (a new run) starts fresh.
    // (A checksum has a row of its own, even beside a download of the same file.)
    if (x->path == path && x->upload == upload && (x->via == "checksum") == (strcmp(via, "checksum") == 0) &&
        (x->conns > 0 || t - x->lastActive < 2.0)) {
      x->conns++; x->lastActive = t;
      if (x->conns > x->peakConns) x->peakConns = x->conns.load();
      if (total >= 0) x->total = total;
      return x;
    }
  }
  if (transfers.size() > 2 * MAX_FINISHED) { queueTickLocked(t); forgetFinishedLocked(t); }
  static uint64_t nextId = 0;
  auto x = std::make_shared<Transfer>();
  x->id = ++nextId;
  x->via = via;
  x->path = path; x->upload = upload; x->total = total; x->conns = 1; x->peakConns = 1; x->started = x->lastActive = t;
  transfers.push_back(x);
  return x;
}
void transferDetach(const TransferRef& x) {
  if (!x) return;
  std::lock_guard<std::mutex> lk(statMu);
  x->conns--; x->lastActive = nowSec();
}
std::vector<TransferRef> transfersActive(double keepSec) {
  std::lock_guard<std::mutex> lk(statMu);
  double t = nowSec();
  queueTickLocked(t);  // before any of them is dropped
  std::vector<TransferRef> out, keep;
  for (auto& x : transfers) {
    // Cancelled transfers stay listed longer so the cancel is seen.
    bool live = x->conns > 0 || t - x->lastActive < (x->cancelled ? std::max(keepSec, 30.0) : keepSec);
    if (live) { out.push_back(x); keep.push_back(x); }
    else if (t - x->lastActive < 30) keep.push_back(x);  // (another caller may still list it)
  }
  transfers.swap(keep);
  forgetFinishedLocked(t);
  return out;
}

// ------------------------------------------------------------------ cancel
std::atomic<int> g_cancelEpoch{0};
static std::mutex idMu;
#ifdef SW2_PLUGIN
static const size_t MAX_IDS = 512;  // every file sent has an id: only the latest matter
#else
static const size_t MAX_IDS = 4096;
#endif
// Kept as hashes in tables that are always there: an allocation for each of
// them would leave the plugin's free memory in hundreds of small pieces.
static struct { uint64_t id, seen; } knownIds[MAX_IDS];  // seen: a count (0: free)
static uint64_t cancelledIds[2 * MAX_IDS];                // the latest, in turn (0: free)
static size_t cancelledNext = 0;
static uint64_t idSeq = 0;
static uint64_t idHash(const std::string& id) {  // FNV-1a
  uint64_t h = 14695981039346656037ull;
  for (unsigned char c : id) h = (h ^ c) * 1099511628211ull;
  return h ? h : 1;
}

bool xferIdAllowed(const std::string& id) {
  if (id.empty()) return true;
  const uint64_t h = idHash(id);
  std::lock_guard<std::mutex> lk(idMu);
  for (uint64_t c : cancelledIds) if (c == h) return false;
  auto* slot = &knownIds[0];  // its own, or else the one not seen for longest
  for (auto& k : knownIds) {
    if (k.seen && k.id == h) { slot = &k; break; }
    if (k.seen < slot->seen) slot = &k;
  }
  slot->id = h; slot->seen = ++idSeq;
  return true;
}

void cancelAll(const char* by) {
  {
    std::lock_guard<std::mutex> lk(idMu);
    for (auto& k : knownIds) {
      if (!k.seen) continue;
      cancelledIds[cancelledNext] = k.id;
      cancelledNext = (cancelledNext + 1) % (2 * MAX_IDS);
      k.seen = 0;
    }
  }
  logf("cancel: start (%s)", by);
  g_cancelEpoch++;
  opsCancelAll();
  logf("cancel: copies stopped");
  // Uploads that had not finished: delete what was written once their
  // connections have closed.
  std::vector<TransferRef> partial;
  {
    std::lock_guard<std::mutex> lk(statMu);
    queueCancelLocked();
    for (auto& x : transfers) {
      if (x->conns <= 0 && nowSec() - x->lastActive > 2.0) continue;
      x->cancelled = true;
      if (x->upload && !x->copy && x->total >= 0 && x->bytes < x->total) partial.push_back(x);
    }
  }
  logf("cancelled all transfers (%s)", by);
  if (partial.empty()) return;
  // Deleting a file that still has an open handle (or a write in flight)
  // wedged the Switch's file system once, so wait until nothing holds it,
  // close it, and only then delete; if it stays busy, leave it.
  logf("cancel: %d partly received file(s) to clean up", (int)partial.size());
  opsBackground([partial] {
    for (auto& x : partial) {
      logf("cleanup: waiting for %s", x->path.c_str());
      bool idle = false;
      for (int i = 0; i < 300 && !idle; i++) {  // up to 30 s
        idle = x->conns <= 0 && !vfs::inUse(x->path);
        if (!idle) std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
      if (!idle) { logf("left partly received file %s (still in use)", x->path.c_str()); continue; }
      logf("cleanup: closing %s", x->path.c_str());
      vfs::release(x->path);  // flush + close the cached handle
      logf("cleanup: closed");
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
      if (vfs::inUse(x->path)) { logf("left partly received file %s (reopened)", x->path.c_str()); continue; }
      std::string err;
      if (vfs::removeFile(x->path, err)) logf("removed partly received file %s", x->path.c_str());
      else logf("could not remove partly received file %s: %s", x->path.c_str(), err.c_str());
    }
  });
}

// ------------------------------------------------------------------ SysThread
bool SysThread::start(std::function<void()> fn, size_t stackSize) {
  if (started_) return false;
  fn_ = std::move(fn);
#ifdef __SWITCH__
  s32 prio = 0x2C;
  svcGetThreadPriority(&prio, CUR_THREAD_HANDLE);  // as the thread starting it
  Result rc = threadCreate(&t_, entry, this, nullptr, stackSize, prio, -2);
  if (R_SUCCEEDED(rc)) {
    rc = threadStart(&t_);
    if (R_FAILED(rc)) threadClose(&t_);
  }
  if (R_FAILED(rc)) { logf("cannot start a thread: 0x%x", rc); return false; }
#else
  (void)stackSize;
  t_ = std::thread([this] { fn_(); });
#endif
  started_ = true;
  return true;
}
void SysThread::join() {
  if (!started_) return;
#ifdef __SWITCH__
  threadWaitForExit(&t_);
  threadClose(&t_);
#else
  t_.join();
#endif
  started_ = false;
}

// ------------------------------------------------------------------ disk pool
static std::mutex diskMu;
static std::condition_variable diskCv;
static std::deque<JobRef> diskQueue;
static std::vector<std::unique_ptr<SysThread>> diskThreads;
static bool diskQuit = false;
static std::atomic<double> diskBusySince[16];  // when each disk thread's current job began (0: idle), for the watchdog

void diskStart(int n) {
  diskQuit = false;
  for (int i = 0; i < n; i++) {
    diskThreads.emplace_back(new SysThread());
    diskThreads.back()->start([i] {
      PSTEP("disk thread %d running", i);
      pinThread(i + 1);
      for (;;) {
        JobRef j;
        {
          std::unique_lock<std::mutex> lk(diskMu);
          diskCv.wait(lk, [] { return diskQuit || !diskQueue.empty(); });
          if (diskQueue.empty()) return;
          j = diskQueue.front(); diskQueue.pop_front();
        }
        if (i < 16) diskBusySince[i] = nowSec();
        try { j->work(); } catch (const std::bad_alloc&) { logf("out of memory in an SD card job (%s)", memoryReport().c_str()); }
        // Drop what the job holds (its buffer and file) now: a buffer abandoned mid-write (its connection closed
        // early) points at its job, and the job's captures point back, so neither would ever be freed and the file
        // would stay open for good (the Switch then refuses to delete it: 2002-0007).
        j->work = nullptr;
        if (i < 16) diskBusySince[i] = 0;
        j->done.store(true, std::memory_order_release);
      }
    });
  }
}
void diskStop() {
  { std::lock_guard<std::mutex> lk(diskMu); diskQuit = true; }
  diskCv.notify_all();
  for (auto& t : diskThreads) t->join();
  diskThreads.clear();
}
JobRef diskSubmit(std::function<void()> work) {
  auto j = std::make_shared<Job>();
  j->work = std::move(work);
  { std::lock_guard<std::mutex> lk(diskMu); diskQueue.push_back(j); }
  diskCv.notify_one();
  return j;
}

// ------------------------------------------------------------------ pump
// Buffers. The app allocates them as needed and keeps up to POOL_MAX spare.
// The plugin's heap is small (its socket pool comes out of it too), and after
// a day of 1 MB allocations coming and going it can be too fragmented for the
// next one: an allocation that failed ended the process without a word. So
// the plugin allocates its buffers once, when it starts, keeps every one, and
// never allocates more than it has: a connection that finds none free waits
// for one. In both, a buffer that can't be allocated means waiting, not dying.
static std::mutex poolMu;
static std::vector<std::shared_ptr<Buf>> bufPool;  // reused 1 MB buffers
static std::atomic<int> g_bufLive{0};               // buffers that exist (in the pool or in use)
static int g_bufCap = 1 << 30;                      // the most there may be (the plugin: what it got at start)
Buf::Buf() { g_bufLive++; }
Buf::~Buf() { g_bufLive--; }
int bufLive() { return g_bufLive; }
#ifdef SW2_ZSTD
static const size_t BUF_SIZE = CHUNK + 4096;  // room to compress and unpack in place (ZPack::fill, zstdWrite)
#else
static const size_t BUF_SIZE = CHUNK;
#endif
static std::shared_ptr<Buf> newBuf() {
  try {
    auto b = std::make_shared<Buf>();
    b->data.resize(BUF_SIZE);
    return b;
  } catch (const std::bad_alloc&) { return nullptr; }
}
// The plugin has fewer buffers than transfers, shared. A pump that holds none
// gets one in the order they asked (bufWaiters), and one that has some gets
// more (up to NBUF) only while nobody waits. A pump whose client has stopped
// gives its buffers up when others wait (Pump::yieldStalled). So one transfer
// on its own reads and writes ahead, and none can keep the rest from moving.
static std::vector<const Pump*> bufWaiters;        // under poolMu, longest waiting first
static std::vector<std::shared_ptr<Buf>> bufBusy;  // (plugin) given back while an SD job still used them
static int spareLocked() {
  for (size_t i = 0; i < bufBusy.size();) {
    auto& b = bufBusy[i];
    if (!b->job->done.load(std::memory_order_acquire)) { i++; continue; }
    b->job.reset(); b->len = b->pos = 0; b->state = Buf::EMPTY;
    b->crcs.clear(); b->err.clear(); b->posted = false;
    bufPool.push_back(b);
    bufBusy.erase(bufBusy.begin() + i);
  }
  return (int)bufPool.size() + (g_bufCap - g_bufLive);
}
static bool extraAvailable() {
  std::lock_guard<std::mutex> lk(poolMu);
  return spareLocked() > (int)bufWaiters.size();
}
static bool othersWait(const Pump* me) {
  std::lock_guard<std::mutex> lk(poolMu);
  return bufWaiters.size() > (std::find(bufWaiters.begin(), bufWaiters.end(), me) != bufWaiters.end() ? 1u : 0u);
}
static void giveBuf(std::shared_ptr<Buf> b) {
  if (b->job && !b->job->done) {  // still owned by a disk job
#ifdef SW2_PLUGIN
    std::lock_guard<std::mutex> lk(poolMu);
    bufBusy.push_back(b);  // back in the pool once the job is done
#endif
    return;  // (the app: let it go)
  }
  b->job.reset(); b->len = b->pos = 0; b->state = Buf::EMPTY;
  b->crcs.clear(); b->err.clear(); b->posted = false;
  std::lock_guard<std::mutex> lk(poolMu);
#ifdef SW2_PLUGIN
  bufPool.push_back(b);  // the plugin keeps every buffer it has
#else
  if (bufPool.size() < SW2_POOL_MAX) bufPool.push_back(b);
#endif
}
char* CardBuf::get(size_t& size) {
#ifdef SW2_PLUGIN
  if (!lent_) {
    std::lock_guard<std::mutex> lk(poolMu);
    if (spareLocked() > (int)bufWaiters.size() && !bufPool.empty()) { lent_ = bufPool.back(); bufPool.pop_back(); }
  }
  if (lent_) { size = CHUNK; return lent_->data.data(); }
#endif
  for (size_t n = SW2_COPY_BUF; !own_ && n >= 4096; n /= 2) {
    own_.reset(new (std::nothrow) char[n]);
    ownSize_ = n;
  }
  if (!own_) throw std::bad_alloc();
  size = ownSize_;
  return own_.get();
}
void CardBuf::done() {
  if (lent_) giveBuf(lent_);
  lent_ = nullptr;
}
#ifdef SW2_PLUGIN
// SW2_POOL_MAX buffers, leaving RESERVE of the heap for everything else
// (thread stacks, requests, folder listings); fewer if the heap is short.
static void bufPreallocate() {
  static const size_t RESERVE = 1536u << 10;
  std::lock_guard<std::mutex> lk(poolMu);
  if (!bufPool.empty() || g_bufLive) return;  // (serving again after a pause: they are still there)
  void* keep = malloc(RESERVE);  // held while allocating, so the buffers can't take it
  const int want = SW2_POOL_MAX;
  bufPool.reserve(want); bufBusy.reserve(want); bufWaiters.reserve(MAX_CONNECTIONS + 2);  // giving a buffer back never allocates
  while (keep && g_bufLive < want) { auto b = newBuf(); if (!b) break; bufPool.push_back(b); }
  free(keep);
  g_bufCap = std::max(1, (int)g_bufLive);
#ifdef SW2_ZSTD
  zstdStart();  // now, while the heap is still in one piece
#endif
  logf("buffers: %d of %d (%d KB each), %s", (int)g_bufLive, want, CHUNK >> 10, memoryReport().c_str());
}
#endif
#if defined(__SWITCH__) && defined(SW2_PLUGIN)
extern "C" char* fake_heap_end;
extern "C" void* sbrk(ptrdiff_t);
static size_t heapFree() { return (size_t)mallinfo().fordblks + (size_t)(fake_heap_end - (char*)sbrk(0)); }
void heapGuard(size_t need) {
  static const size_t KEEP = 384u << 10;  // for requests, logs and replies
  if (heapFree() >= need + KEEP) return;
  zipstream::reap(5);  // a zip prepared but not being fetched can go first
  if (heapFree() < need + KEEP) throw std::bad_alloc();
}
#else
void heapGuard(size_t) {}
#endif
std::string socketReport();
std::string memoryReport() try {
  char b[160];
#ifndef __SWITCH__
  snprintf(b, sizeof b, "%d buffer(s)", (int)g_bufLive);
  return b;
#else
  struct mallinfo mi = mallinfo();
#ifdef SW2_PLUGIN
  const size_t fr = heapFree();
#else
  const size_t fr = mi.fordblks;
#endif
  snprintf(b, sizeof b, "heap %d KB in use, %d KB free in %d piece(s), %d buffer(s)", (int)(mi.uordblks >> 10),
           (int)(fr >> 10), (int)mi.ordblks, (int)g_bufLive);
#ifdef SW2_PLUGIN
  char c[120];
  snprintf(c, sizeof c, ", longest piece about %d KB, spare memory needed %d time(s), up to %d KB", (int)(spare::largestFree() >> 10), spare::used(), (int)(spare::peak() >> 10));
  return b + socketReport() + c;
#else
  return b + socketReport();
#endif
#endif
} catch (const std::bad_alloc&) { return "heap full"; }  // (short: no allocation)

static void submitWrite(const std::shared_ptr<Buf>& b, const vfs::FileRef& f);
#ifdef SW2_ZSTD
#define ZSTD_STATIC_LINKING_ONLY  // (a workspace of our own, the margin for unpacking in place)
#include "../third_party/zstd/zstd.h"
ZStats g_zstats;
static int64_t nowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
// One decoder for all uploads: it unpacks several times faster than the SD card
// writes, so the SD card threads take turns.
static std::mutex zdMu;
static ZSTD_DCtx* zDecoder = nullptr;
void zstdStart() {
  std::lock_guard<std::mutex> lk(zdMu);
  if (!zDecoder) zDecoder = ZSTD_createDCtx();
}
static bool timedWrite(vfs::File* f, int64_t off, const char* p, size_t n) {
  const int64_t t = nowNs();
  const bool ok = vfs::write(f, off, p, n);
  g_zstats.writeNs += nowNs() - t; g_zstats.writeBytes += n;
  return ok;
}
// Unpacks one block and writes it. 0, -1 (write failed) or -2 (bad data).
static int64_t zstdWrite(Buf& b, vfs::File* f) {
  g_zstats.blocks++; g_zstats.wireBytes += b.zstored + 8; g_zstats.rawBytes += b.zraw;
  if (b.zplain) { g_zstats.plainBlocks++; return timedWrite(f, b.fileOff, b.data.data() + b.data.size() - b.zstored, b.len) ? 0 : -1; }
  // The compressed block is at the buffer's end and is unpacked to its start.
  // The margin is the room that must be left between the two; it depends on
  // what the block says about itself, so it is checked for every one.
  const char* src = b.data.data() + b.data.size() - b.zstored;
  const size_t margin = ZSTD_decompressionMargin(src, b.zstored);
  if (ZSTD_isError(margin) || b.zraw + margin > b.data.size()) return -2;
  {
    std::lock_guard<std::mutex> lk(zdMu);
    if (!zDecoder && !(zDecoder = ZSTD_createDCtx())) throw std::bad_alloc();
    const int64_t t = nowNs();
    const size_t got = ZSTD_decompressDCtx(zDecoder, b.data.data(), b.zraw, src, b.zstored);
    g_zstats.decodeNs += nowNs() - t;
    if (ZSTD_isError(got) || got != b.zraw) return -2;
  }
  return timedWrite(f, b.fileOff, b.data.data(), b.zraw) ? 0 : -1;
}

// Downloads. Everything the encoder needs is in one transfer buffer: a block's
// output first, then zstd's own workspace. The app has one for each download;
// the plugin one for all of them, held only while there are any.
static const size_t ZOUT = 256u << 10;   // a block of a download, before compression
static const size_t ZROOM = 4096;        // see BUF_SIZE
struct ZPack {
  std::shared_ptr<Buf> buf;
  ZSTD_CCtx* ctx = nullptr;  // inside buf
  std::mutex mu;
  ~ZPack() { if (buf) giveBuf(buf); }
  // Reads b's part of the file and leaves it compressed in b, as one piece of
  // an HTTP chunked body. The result: its length, or -1 (read failed).
  int64_t fill(Buf& b, vfs::File* f, size_t n, bool last);
};
std::shared_ptr<ZPack> zstdPacker() try {
  auto make = []() -> std::shared_ptr<ZPack> {
    auto z = std::make_shared<ZPack>();
    {
      std::lock_guard<std::mutex> lk(poolMu);
      if (spareLocked() <= (int)bufWaiters.size() + 1) return nullptr;  // (one must be left to send with)
      if (!bufPool.empty()) { z->buf = bufPool.back(); bufPool.pop_back(); }
      else z->buf = newBuf();
    }
    if (!z->buf) return nullptr;
    z->ctx = ZSTD_initStaticCCtx(z->buf->data.data() + ZOUT, z->buf->data.size() - ZOUT);
    if (!z->ctx || ZSTD_isError(ZSTD_CCtx_setParameter(z->ctx, ZSTD_c_compressionLevel, 1))) return nullptr;
    return z;
  };
#ifdef SW2_PLUGIN
  static std::mutex mu;
  static std::weak_ptr<ZPack> shared;
  std::lock_guard<std::mutex> lk(mu);
  auto z = shared.lock();
  if (!z) shared = z = make();
  return z;
#else
  return make();
#endif
} catch (const std::bad_alloc&) { return nullptr; }
int64_t ZPack::fill(Buf& b, vfs::File* f, size_t n, bool last) {
  // The file's data goes in ZROOM after the start and is replaced from the
  // start on: a block never takes more than 8 bytes over what it held, so what
  // is written stays behind what is still to be read.
  char* const base = b.data.data();
  int64_t t = nowNs();
  if (vfs::read(f, b.fileOff, base + ZROOM, n) != (int64_t)n) return -1;
  g_zstats.readNs += nowNs() - t;
  enum { HEAD = 10 };  // "xxxxxxxx\r\n", the piece's length
  char* out = base + HEAD;
  auto put32 = [&out](uint32_t v) { for (int i = 0; i < 4; i++) *out++ = (char)(v >> 8 * i); };
  for (size_t at = 0; at < n;) {
    const size_t k = std::min(ZOUT, n - at);
    const char* src = base + ZROOM + at;
    std::lock_guard<std::mutex> lk(mu);
    t = nowNs();
    // (room for less than the block: one that doesn't get at least 3% smaller is sent as it is)
    const size_t z = ZSTD_compress2(ctx, buf->data.data(), k - k / 32, src, k);
    g_zstats.encodeNs += nowNs() - t;
    const bool plain = ZSTD_isError(z) || z == 0;
    put32(plain ? (uint32_t)k | 0x80000000u : (uint32_t)z); put32((uint32_t)k);
    if (plain) memmove(out, src, k); else memcpy(out, buf->data.data(), z);
    out += plain ? k : z;
    g_zstats.outBlocks++; g_zstats.outPlainBlocks += plain; g_zstats.outRawBytes += k; g_zstats.outWireBytes += (plain ? k : z) + 8;
    at += k;
  }
  char head[HEAD + 1];
  snprintf(head, sizeof head, "%08x\r\n", (unsigned)(out - base - HEAD));
  memcpy(base, head, HEAD);
  const char* tail = last ? "\r\n0\r\n\r\n" : "\r\n";
  const size_t tl = strlen(tail);
  memcpy(out, tail, tl);
  return out + tl - base;
}
#endif
void Pump::stopWaiting() {
  if (!waiting) return;
  std::lock_guard<std::mutex> lk(poolMu);
  bufWaiters.erase(std::remove(bufWaiters.begin(), bufWaiters.end(), this), bufWaiters.end());
  waiting = false;
}
// nullptr: none for us now. If q is empty we are then in line (waiting), and
// tick() asks again.
std::shared_ptr<Buf> Pump::take() {
  {
    std::lock_guard<std::mutex> lk(poolMu);
    const int spare = spareLocked();
    if (!q.empty()) {
      if (spare <= (int)bufWaiters.size()) return nullptr;
    } else {
      if (!waiting) { bufWaiters.push_back(this); waiting = true; }
      if (std::find(bufWaiters.begin(), bufWaiters.end(), this) - bufWaiters.begin() >= spare) return nullptr;
    }
    std::shared_ptr<Buf> b;
    if (!bufPool.empty()) { b = bufPool.back(); bufPool.pop_back(); }
    else b = newBuf();
    if (b) {
      if (waiting) { bufWaiters.erase(std::remove(bufWaiters.begin(), bufWaiters.end(), this), bufWaiters.end()); waiting = false; }
      lastGo = nowSec();
      return b;
    }
  }
  static std::atomic<double> lastSaid{0};
  if (nowSec() - lastSaid > 60) { lastSaid = nowSec(); logf("out of memory for a transfer buffer (%s); transfers wait for one", memoryReport().c_str()); }
  return nullptr;
}
void Pump::drop(bool front) {  // q's first or last buffer, given back
  auto b = front ? q.front() : q.back();
  if (front) q.pop_front(); else q.pop_back();
  giveBuf(b);
}
// Nothing moved for a second and others wait for a buffer: let them have ours.
void Pump::yieldStalled() {
  if (q.empty() || nowSec() - lastGo < 1.0 || !othersWait(this)) return;
#ifdef SW2_ZSTD
  if (mode == RECV_FILE && zstd) {  // part of a block can't be written: only a buffer with nothing in it can go
    if (q.back()->state == Buf::FILLING && !q.back()->zstored && !zhave) drop(false);
    return;
  }
#endif
  if (mode == RECV_FILE) {
    // What has come so far is written now (it may be less than a full buffer).
    if (q.back()->state != Buf::FILLING) return;
    if (q.back()->len) submitWrite(q.back(), file); else drop(false);
  } else if (mode == SEND_FILE || mode == SEND_ZIP) {
    // Data read ahead is dropped and read again later. (Not a zip's first
    // buffer: its CRCs have been counted.)
    if (busy()) return;
    const bool keep = q.front()->posted;
    while (q.size() > (keep ? 1u : 0u)) {
      auto& b = q.back();
#ifdef SW2_ZSTD
      // (compressed: it is made again, the same, and goes on where it was)
      const int64_t at = b->fileOff + (zpack ? 0 : (int64_t)b->pos);
      if (zpack && &b == &q.front()) zskip = (uint32_t)b->pos;
#else
      const int64_t at = b->fileOff + (int64_t)b->pos;
#endif
      remaining += nextOff - at; nextOff = at;
      srcEnd = false;
      drop(false);
    }
    if (q.empty()) parked = true;  // until the client reads again
  }
}

void Pump::reset() {
  boostIdle();
  stopWaiting();
  for (auto& b : q) giveBuf(b);
  q.clear();
  parked = false; gen.reset(); genJob.reset(); genOut.reset(); lastGo = nowSec();
  if (stat) { transferDetach(stat); stat.reset(); }
  file.reset(); zip.reset();
  mem.clear(); memPos = 0; view = nullptr; viewLen = 0;
  mode = NONE; nextOff = 0; remaining = -1; srcEnd = false; failed = false; error.clear(); moved = 0;
#ifdef SW2_ZSTD
  zstd = false; zhave = 0; zrawLeft = 0; zpack.reset(); zskip = 0;
#endif
}
void Pump::sendMem(std::string s) { reset(); mode = SEND_MEM; mem = std::move(s); srcEnd = true; }
void Pump::sendView(const char* p, size_t n) { reset(); mode = SEND_VIEW; view = p; viewLen = n; srcEnd = true; }
void Pump::sendGen(Gen g) { reset(); mode = SEND_GEN; gen = std::make_shared<Gen>(std::move(g)); tick(); }
void Pump::sendFile(vfs::FileRef f, int64_t off, int64_t len, TransferRef st) {
  reset(); mode = SEND_FILE; file = f; stat = st; nextOff = off;
  if (len < 0) { int64_t s = vfs::size(f.get()); len = s > off ? s - off : 0; }
  remaining = len; srcEnd = len == 0;
  tick();
}
void Pump::sendZip(std::shared_ptr<zipstream::Stream> z, TransferRef st) {
  reset(); mode = SEND_ZIP; zip = z; stat = st; nextOff = 0;
  remaining = z->zip->total; srcEnd = remaining == 0;
  tick();
}
void Pump::recvFile(vfs::FileRef f, int64_t off, int64_t len, TransferRef st, const char* pre, size_t preLen) {
  reset(); mode = RECV_FILE; file = f; stat = st; nextOff = off; remaining = len; srcEnd = len == 0;
  if (pre && preLen && !srcEnd) {
    size_t n = std::min<size_t>(preLen, CHUNK);
    if (remaining >= 0 && (int64_t)n > remaining) n = (size_t)remaining;
    mem.assign(pre, n);
    takePre();
  }
  tick();
}
// The start of an upload that came with its request. If no buffer is free, it
// waits in mem (nothing more is read) and each tick tries again.
void Pump::takePre() {
#ifdef SW2_ZSTD
  if (zstd) {
    while (memPos < mem.size() && !failed) {
      std::shared_ptr<Buf> b;
      if (!q.empty() && q.back()->state == Buf::FILLING) b = q.back();
      else {
        if (q.size() >= NBUF || !(b = take())) return;
        b->state = Buf::FILLING; b->len = 0; b->zstored = 0; q.push_back(b);
      }
      char* dst;
      const size_t n = std::min(zWant(b, dst), mem.size() - memPos);
      memcpy(dst, mem.data() + memPos, n);
      memPos += n;
      zGot(b, n);
    }
    std::string().swap(mem); memPos = 0;
    return;
  }
#endif
  auto b = take();
  if (!b) return;
  size_t n = mem.size();
  b->state = Buf::FILLING; b->fileOff = nextOff;
  memcpy(b->data.data(), mem.data(), n);
  b->len = n; nextOff += n; moved += n;
  std::string().swap(mem);
  q.push_back(b);
  if (remaining >= 0) remaining -= n;
  if (stat) stat->bytes += n;
  g_bytesUp += n;
  if (remaining == 0) srcEnd = true;
}

#ifdef SW2_ZSTD
void Pump::recvZstd(vfs::FileRef f, int64_t off, int64_t wireLen, int64_t rawLen, TransferRef st, const char* pre, size_t preLen) {
  reset(); mode = RECV_FILE; zstd = true; file = f; stat = st; nextOff = off; remaining = wireLen; zrawLeft = rawLen;
  srcEnd = wireLen == 0;
  if (srcEnd && rawLen) { failed = true; error = "bad compressed data"; }
  if (preLen && !srcEnd) { mem.assign(pre, (size_t)std::min<int64_t>(preLen, remaining)); takePre(); }
  tick();
}
// Where the next bytes go: the block's header first, then its data.
size_t Pump::zWant(const std::shared_ptr<Buf>& b, char*& dst) {
  if (!b->zstored) { dst = (char*)zhdr + zhave; return sizeof zhdr - zhave; }
  dst = b->data.data() + b->data.size() - b->zstored + b->len;
  return b->zstored - b->len;
}
void Pump::zGot(const std::shared_ptr<Buf>& b, size_t n) {
  moved += n; remaining -= n;
  lastGo = nowSec();
  if (stat) stat->lastActive = lastGo;
  if (!b->zstored) {
    zhave += n;
    if (zhave == sizeof zhdr) {
      auto u32 = [](const uint8_t* p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; };
      const uint32_t s = u32(zhdr), len = s & 0x7fffffffu, raw = u32(zhdr + 4);
      const bool plain = s >> 31;
      if (!len || len > CHUNK || !raw || raw > ZBLOCK || len > remaining || raw > zrawLeft || (plain && len != raw)) {
        failed = true; error = "bad compressed data";
      } else {
        b->zstored = len; b->zraw = raw; b->zplain = plain;
        b->fileOff = nextOff; nextOff += raw; zrawLeft -= raw;
      }
    }
  } else {
    b->len += n;
    if (b->len == b->zstored) {
      // Counted as what it becomes, so that progress and speed are the file's.
      if (stat) stat->bytes += b->zraw;
      g_bytesUp += b->zraw;
      zhave = 0;
      b->state = Buf::DISK;
      std::shared_ptr<Buf> bb = b; vfs::FileRef ff = file;
      b->result = -3;  // (kept if the job runs out of memory)
      b->job = diskSubmit([bb, ff] { bb->result = zstdWrite(*bb, ff.get()); });
    }
  }
  if (remaining == 0) {
    srcEnd = true;
    if (!failed && (zrawLeft || zhave)) { failed = true; error = "bad compressed data"; }
  }
}
void Pump::sendZstd(std::shared_ptr<ZPack> z, vfs::FileRef f, int64_t off, int64_t len, TransferRef st) {
  reset(); mode = SEND_FILE; zpack = std::move(z); file = f; stat = st; nextOff = off;
  remaining = len; srcEnd = len == 0;
  tick();
}
#endif

static void submitWrite(const std::shared_ptr<Buf>& b, const vfs::FileRef& f) {
  b->state = Buf::DISK;
  std::shared_ptr<Buf> bb = b; vfs::FileRef ff = f;
#ifdef SW2_ZSTD
  b->job = diskSubmit([bb, ff] { bb->result = timedWrite(ff.get(), bb->fileOff, bb->data.data(), bb->len) ? 0 : -1; });
#else
  b->job = diskSubmit([bb, ff] { bb->result = vfs::write(ff.get(), bb->fileOff, bb->data.data(), bb->len) ? 0 : -1; });
#endif
}

void Pump::tick() {
  if (mode == SEND_FILE) {
    for (auto& b : q) {
      if (b->state == Buf::DISK && b->job->done.load(std::memory_order_acquire)) {
        if (b->result < 0) { failed = true; error = "read failed"; }
        else {
#ifdef SW2_ZSTD
          if (zpack) {
            b->pos = b->zskip;
            if (b->result < (int64_t)b->zskip) { failed = true; error = "the file changed"; b->pos = (size_t)b->result; }
          } else
#endif
          { if ((int64_t)b->result < (int64_t)b->len) srcEnd = true; b->pos = 0; }  // file shorter than expected
          b->len = (size_t)b->result; b->state = Buf::FULL; lastGo = nowSec();
        }
      }
    }
    while (!q.empty() && q.front()->state == Buf::FULL && q.front()->pos >= q.front()->len) { drop(true); }
    while (!failed && !srcEnd && !parked && remaining > 0 && q.size() < NBUF) {
      auto b = take();
      if (!b) break;  // none free: the next tick tries again
      size_t n = (size_t)std::min<int64_t>(CHUNK, remaining);
      b->fileOff = nextOff; b->len = n; b->state = Buf::DISK;
      std::shared_ptr<Buf> bb = b; vfs::FileRef ff = file;
#ifdef SW2_ZSTD
      if (zpack) {
        b->zraw = (uint32_t)n; b->zskip = zskip; zskip = 0; b->result = -1;  // (kept if the job runs out of memory)
        const bool last = (int64_t)n == remaining;
        auto z = zpack;
        b->job = diskSubmit([bb, ff, z, last] { bb->result = z->fill(*bb, ff.get(), bb->zraw, last); });
      } else
#endif
      b->job = diskSubmit([bb, ff] { bb->result = vfs::read(ff.get(), bb->fileOff, bb->data.data(), bb->len); });
      q.push_back(b);
      nextOff += n; remaining -= n;
      if (remaining == 0) srcEnd = true;
    }
  } else if (mode == SEND_ZIP) {
    for (auto& b : q) {
      if (b->state == Buf::DISK && b->job->done.load(std::memory_order_acquire)) {
        if (b->result < 0) { failed = true; error = b->err; }
        else { b->pos = 0; b->state = Buf::FULL; lastGo = nowSec(); }
      }
    }
    while (!q.empty() && q.front()->state == Buf::FULL && q.front()->pos >= q.front()->len) { drop(true); }
    // More read-ahead than usual: a buffer may hold many small files.
#ifdef SW2_PLUGIN
    const size_t ZIP_NBUF = NBUF + 1;
#else
    const size_t ZIP_NBUF = 2 * NBUF;
#endif
    while (!failed && !srcEnd && !parked && remaining > 0 && q.size() < ZIP_NBUF) {
      auto b = take();
      if (!b) break;
      size_t n = (size_t)std::min<int64_t>(CHUNK, remaining);
      b->fileOff = nextOff; b->len = n; b->state = Buf::DISK; b->posted = false;
      std::shared_ptr<Buf> bb = b; auto zz = zip;
      b->job = diskSubmit([bb, zz] {
        bb->result = zz->fill(bb->fileOff, bb->data.data(), bb->len, bb->crcs, bb->err) ? (int64_t)bb->len : -1;
      });
      q.push_back(b);
      nextOff += n; remaining -= n;
      if (remaining == 0) srcEnd = true;
    }
    // CRCs are filled in strictly in stream order, just before a buffer is sent.
    if (!q.empty() && q.front()->state == Buf::FULL && !q.front()->posted) {
      zip->post(q.front()->fileOff, q.front()->data.data(), q.front()->len, q.front()->crcs); q.front()->posted = true;
    }
  } else if (mode == RECV_FILE) {
    if (!mem.empty()) {
      takePre();
#ifdef SW2_ZSTD
      if (!mem.empty() && !zstd) return;  // (several small blocks may have come at once: the finished ones must go first)
#else
      if (!mem.empty()) return;
#endif
    }
    // A filling buffer becomes a write when full or when the source ended.
#ifdef SW2_ZSTD
    if (zstd) {  // (its blocks go to the card as each is complete: zGot)
    } else
#endif
    if (!q.empty() && q.back()->state == Buf::FILLING && (q.back()->len == CHUNK || srcEnd)) {
      if (q.back()->len) submitWrite(q.back(), file);
      else { drop(false); }
    }
    while (!q.empty() && q.front()->state == Buf::DISK && q.front()->job->done.load(std::memory_order_acquire)) {
#ifdef SW2_ZSTD
      if (q.front()->result < -1) { failed = true; error = q.front()->result == -2 ? "bad compressed data" : "out of memory"; }
      else
#endif
      if (q.front()->result < 0) { failed = true; error = "write failed (card full?)"; }
      drop(true);
    }
    // Its turn for a buffer has come (it asked when there was data to read).
    if (waiting && !srcEnd && !failed) {
      if (auto b = take()) {
        b->state = Buf::FILLING; b->fileOff = nextOff; b->len = 0;
#ifdef SW2_ZSTD
        b->zstored = 0;
#endif
        q.push_back(b);
      }
    }
  } else if (mode == SEND_GEN) {
    if (genJob && genJob->done.load(std::memory_order_acquire)) {
      if (genOut->failed) { failed = true; error = "out of memory"; }
      else { mem = std::move(genOut->s); memPos = 0; srcEnd = !genOut->more; }
      genJob.reset(); genOut.reset();
    }
    if (!genJob && !failed && !srcEnd && memPos >= mem.size()) {
      auto o = genOut = std::make_shared<GenOut>(); auto g = gen;
      genJob = diskSubmit([o, g] { try { o->more = (*g)(o->s); } catch (const std::bad_alloc&) { o->failed = true; } });
    }
  }
  yieldStalled();
}

short Pump::events() const {
  if (failed) return 0;
  switch (mode) {
    case SEND_MEM: case SEND_GEN: return memPos < mem.size() ? POLLOUT : 0;
    case SEND_VIEW: return memPos < viewLen ? POLLOUT : 0;
    case SEND_FILE: return parked || (!q.empty() && q.front()->state == Buf::FULL) ? POLLOUT : 0;
    case SEND_ZIP: return parked || (!q.empty() && q.front()->state == Buf::FULL && q.front()->posted) ? POLLOUT : 0;
    case RECV_FILE:
      if (srcEnd || !mem.empty()) return 0;
      if (!q.empty() && q.back()->state == Buf::FILLING) return POLLIN;
      if (waiting) return 0;  // in line for a buffer
      return q.empty() || (q.size() < NBUF && extraAvailable()) ? POLLIN : 0;
    default: return 0;
  }
}

void Pump::onReadable(int fd) {
  if (stat) boost(fd);
  if (mode != RECV_FILE || srcEnd || failed || waiting || !mem.empty()) return;
#ifdef SW2_ZSTD
  if (zstd) {
    for (int round = 0; round < 16 && !srcEnd && !failed; round++) {
      std::shared_ptr<Buf> b;
      if (!q.empty() && q.back()->state == Buf::FILLING) b = q.back();
      else {
        if (q.size() >= NBUF || !(b = take())) return;
        b->state = Buf::FILLING; b->len = 0; b->zstored = 0; q.push_back(b);
      }
      char* dst;
      const size_t cap = zWant(b, dst);  // (never past the request's end once the header is in)
      ssize_t n = recv(fd, dst, (size_t)std::min<int64_t>(cap, remaining), 0);
      if (n > 0) { zGot(b, (size_t)n); if ((size_t)n < cap) return; continue; }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
      failed = true;
      error = n == 0 ? std::string("connection closed early") : std::string("receive: ") + strerror(errno);
    }
    return;
  }
#endif
  for (int round = 0; round < 8; round++) {
    std::shared_ptr<Buf> b;
    if (!q.empty() && q.back()->state == Buf::FILLING) b = q.back();
    else if (q.size() < NBUF) {
      b = take();
      if (!b) return;  // none free: in line now, or (with writes going) until there is a spare one
      b->state = Buf::FILLING; b->fileOff = nextOff; b->len = 0; q.push_back(b);
    }
    else return;
    size_t cap = CHUNK - b->len;
    if (remaining >= 0 && (int64_t)cap > remaining) cap = (size_t)remaining;
    ssize_t n = recv(fd, b->data.data() + b->len, cap, 0);
    if (n > 0) {
      b->len += n; nextOff += n; moved += n;
      if (remaining >= 0) remaining -= n;
      lastGo = nowSec();
      if (stat) { stat->bytes += n; stat->lastActive = lastGo; }
      g_bytesUp += n;
      if (remaining == 0) srcEnd = true;
      if (b->len == CHUNK || srcEnd) { if (b->len) submitWrite(b, file); }
      if (srcEnd) return;
      if ((size_t)n < cap) return;  // drained for now
    } else if (n == 0) {
      srcEnd = true;
      if (remaining > 0) { failed = true; error = "connection closed early"; }
      if (b->len) submitWrite(b, file); else { drop(false); }
      return;
    } else {
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return;
      failed = true; error = std::string("receive: ") + strerror(errno);
      if (b->len) submitWrite(b, file); else { drop(false); }
      return;
    }
  }
}

void Pump::onWritable(int fd) {
  if (stat) boost(fd);
  if (failed) return;
  if (mode == SEND_VIEW) {
    while (memPos < viewLen) {
      ssize_t n = send(fd, view + memPos, viewLen - memPos, 0);
      if (n > 0) { memPos += n; moved += n; g_bytesDown += n; continue; }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
      failed = true; error = "connection lost"; return;
    }
    return;
  }
  if (mode == SEND_MEM || mode == SEND_GEN) {
    while (memPos < mem.size()) {
      ssize_t n = send(fd, mem.data() + memPos, mem.size() - memPos, 0);
      if (n > 0) { memPos += n; moved += n; g_bytesDown += n; continue; }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
      failed = true; error = "connection lost"; return;
    }
    if (mode == SEND_GEN) tick();  // the next piece
    return;
  }
  if (mode != SEND_FILE && mode != SEND_ZIP) return;
  if (parked) { parked = false; lastGo = nowSec(); tick(); return; }  // it reads again: back in line
  while (!q.empty() && q.front()->state == Buf::FULL && (mode == SEND_FILE || q.front()->posted)) {
    auto& b = q.front();
    if (b->pos < b->len) {
      ssize_t n = send(fd, b->data.data() + b->pos, b->len - b->pos, 0);
      if (n > 0) {
        int64_t counts = n;
#ifdef SW2_ZSTD
        // Counted as what it stands for, so that progress and speed are the file's.
        if (zpack) counts = (int64_t)b->zraw * (int64_t)(b->pos + n) / (int64_t)b->len - (int64_t)b->zraw * (int64_t)b->pos / (int64_t)b->len;
#endif
        b->pos += n; moved += n; g_bytesDown += counts;
        lastGo = nowSec();
        if (stat) { stat->bytes += counts; stat->lastActive = lastGo; }
      } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        return;
      } else { failed = true; error = "connection lost"; return; }
    }
    if (b->pos >= b->len) { drop(true); tick(); }
  }
}

bool Pump::busy() const {
  if (genJob) return true;
  for (auto& b : q) if (b->state == Buf::DISK) return true;
  return false;
}
bool Pump::finished() const {
  if (mode == NONE) return true;
  if (mode == SEND_MEM) return memPos >= mem.size();
  if (mode == SEND_VIEW) return memPos >= viewLen;
  if (mode == SEND_GEN) return srcEnd && !genJob && memPos >= mem.size();
  return srcEnd && q.empty() && (mode != RECV_FILE || mem.empty());
}

// ------------------------------------------------------------------ sockets
Conn::~Conn() { if (fd >= 0) close(fd); }

bool setNonBlocking(int fd) {
  int fl = fcntl(fd, F_GETFL, 0);
  return fl >= 0 && fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
}
// Socket buffers come out of one small pool (see the plugin's initSockets), so
// every socket gets a fixed SW2_SOCK_BUF, and only the first SW2_SOCK_BIG_MAX
// running transfers get SW2_SOCK_BUF_BIG: one connection alone needs the larger
// window for full speed, several together do not. 0 leaves the system's sizes.
#ifndef SW2_SOCK_BUF
#define SW2_SOCK_BUF 0
#endif
#ifndef SW2_SOCK_BUF_BIG
#define SW2_SOCK_BUF_BIG 0
#endif
#ifndef SW2_SOCK_BIG_MAX
#define SW2_SOCK_BIG_MAX 2
#endif
#ifndef SW2_SOCK_BIG_ALIVE
#define SW2_SOCK_BIG_ALIVE 4
#endif
static std::atomic<int> g_bigSockets{0}, g_bigAlive{0}, g_bigRefused{0};
static bool setSockBuf(int fd, int bytes) {
  if (bytes <= 0) return true;
  bool a = setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof bytes) == 0;
  bool b = setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof bytes) == 0;
  return a && b;
}
std::string socketReport() try {
  if (!SW2_SOCK_BUF_BIG) return "";
  char b[96];
  snprintf(b, sizeof b, ", %d large socket(s) in use, %d open, %d refused", (int)g_bigSockets, (int)g_bigAlive, (int)g_bigRefused);
  return b;
} catch (const std::bad_alloc&) { return ""; }
// A socket is made larger once, at its first transfer, and is never made
// smaller again: after sizes went back and forth on sockets in use, downloads
// on the Switch stayed slow. SW2_SOCK_BIG_MAX transfers have a place at a time;
// a connection idle for 3 s gives its place up but stays large until it closes
// (http.cpp closes it sooner), and at most SW2_SOCK_BIG_ALIVE are large at all.
void Pump::boost(int fd) {
  boostIdleSince = 0;
  if (boostFd >= 0 || boostTried || !SW2_SOCK_BUF_BIG) return;
  if (g_bigSockets.load() >= SW2_SOCK_BIG_MAX || g_bigAlive.load() >= SW2_SOCK_BIG_ALIVE) return;  // asks again later
  if (g_bigSockets.fetch_add(1) >= SW2_SOCK_BIG_MAX) { g_bigSockets--; return; }
  if (g_bigAlive.fetch_add(1) >= SW2_SOCK_BIG_ALIVE) { g_bigAlive--; g_bigSockets--; return; }
  boostTried = true;
  bool ok = setSockBuf(fd, SW2_SOCK_BUF_BIG);
  int err = errno;
  static std::atomic<int> told{0};
  if (told++ < 60) {  // enough to see whether it still works after many transfers
    int s = 0, r = 0; socklen_t l = sizeof s;
    getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &s, &l); l = sizeof r;
    getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &r, &l);
    logf("socket buffers: asked for %d KB, %s, now send %d KB, receive %d KB (%d in use, %d open)", SW2_SOCK_BUF_BIG / 1024,
         ok ? "accepted" : strerror(err), s / 1024, r / 1024, (int)g_bigSockets, (int)g_bigAlive);
  }
  if (!ok) { g_bigSockets--; g_bigAlive--; g_bigRefused++; return; }
  boostFd = fd; boostLarge = true;
}
// The transfer is over: the socket keeps its place for the next request.
void Pump::boostIdle() { if (boostFd >= 0 && boostIdleSince == 0) boostIdleSince = nowSec(); }
// Called now and then: an idle connection gives its place up, for good.
void Pump::boostTick() {
  if (boostFd < 0 || boostIdleSince == 0 || nowSec() - boostIdleSince < 3) return;
  boostFd = -1; g_bigSockets--;
}
// The socket closes, or the Pump goes away.
void Pump::boostClosed() {
  if (boostFd >= 0) { boostFd = -1; g_bigSockets--; }
  if (boostLarge) { boostLarge = false; g_bigAlive--; }
  boostTried = false; boostIdleSince = 0;
}
void tuneSocket(int fd) {
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
  setSockBuf(fd, SW2_SOCK_BUF);
}
int listenOn(int port, std::string& err) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) { err = strerror(errno); return -1; }
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(port); a.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(fd, (sockaddr*)&a, sizeof a) || listen(fd, 4)) { err = strerror(errno); close(fd); return -1; }
  setNonBlocking(fd);
  return fd;
}
bool sendAll(int fd, std::string& out) {
  while (!out.empty()) {
    ssize_t n = send(fd, out.data(), out.size(), 0);
    if (n > 0) { out.erase(0, n); continue; }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return true;
    return false;
  }
  return true;
}

// ------------------------------------------------------------------ threads
struct NetThread {
  std::vector<std::unique_ptr<Conn>> conns;
  std::mutex mu;
  std::vector<Conn*> incoming;
  SysThread th;
  std::atomic<double> beat{0};  // last time round the loop (the watchdog's sign of life)
  std::atomic<bool> resting{false};  // waiting for work or for the console to wake: no sign of life expected
  Signal wake;                  // while it has nothing to poll: a connection was added, or it has to look around
  int liveNow = 0;              // connections it holds, listeners not counted (under mu)
  NetThread() { incoming.reserve(MAX_CONNECTIONS + 2); }
  void add(Conn* c) { { std::lock_guard<std::mutex> lk(mu); incoming.push_back(c); } wake.set(); }
};
static std::vector<NetThread*> threads;
static std::atomic<int> g_reportReq{0}, g_dropReq{0};  // the watchdog asks; each network thread does it on its next loop
static std::atomic<bool> netQuit{false};
static std::atomic<unsigned> rr{0};
static Signal watchdogWake;

// ------------------------------------------------------------------ console sleep
std::atomic<bool> g_asleep{false};
static std::mutex sleepMu;
static std::condition_variable sleepCv;  // the console woke, or the server stops
void serverSleep(bool asleep) {
  { std::lock_guard<std::mutex> lk(sleepMu); g_asleep = asleep; }
  if (!asleep) sleepCv.notify_all();
  g_mainWake.set();
}
// Stands still while the console sleeps, unless quit is set.
static void waitWhileAsleep(const std::atomic<bool>& quit) {
  if (!g_asleep) return;
  std::unique_lock<std::mutex> lk(sleepMu);
  sleepCv.wait(lk, [&] { return !g_asleep || quit; });
}
static void quitSleepers(std::atomic<bool>& quit) {
  { std::lock_guard<std::mutex> lk(sleepMu); quit = true; }
  sleepCv.notify_all();
}

struct Listener : Conn {
  ConnFactory make;
  int port = 0;
  double retryAt = 0;            // no socket: when to try again
  double noticeSince = 0; int notices = 0;  // error reports from poll on a socket that still works
  int pollfds(pollfd* o) override {
    if (fd < 0) return 0;
    o[0] = {fd, (short)(g_connections < MAX_CONNECTIONS ? POLLIN : 0), 0};
    return 1;
  }
  std::string describe() override {
    return "listening on port " + std::to_string(port) + (fd < 0 ? " (no socket: opening a new one)" : "") +
           (g_connections >= MAX_CONNECTIONS ? " (paused: at the connection cap)" : "");
  }
  void tick() override {
    if (fd >= 0 || nowSec() < retryAt) return;
    std::string err;
    fd = listenOn(port, err);
    if (fd >= 0) logf("port %d: listening again", port);
    else retryAt = nowSec() + 2;
  }
  void adopt(int c) {
    setNonBlocking(c); tuneSocket(c);
    Conn* conn = nullptr;
    try { conn = make(c); } catch (const std::bad_alloc&) {}  // no memory: only this client is turned away
    if (!conn) { close(c); return; }
    const bool first = g_connections++ == 0;
    threads[rr++ % threads.size()]->add(conn);
    if (first) { watchdogWake.set(); g_mainWake.set(); }  // both rest while nobody is connected
  }
  // poll can report an error on a listening socket that still works (seen on
  // the console when another app starts or exits). Check before acting, and
  // then replace only this socket: connections and transfers carry on.
  void handle(const pollfd* in, int) override {
    short r = in[0].revents;
    if (r & (POLLERR | POLLHUP | POLLNVAL)) {
      int soerr = 0; socklen_t sl = sizeof soerr;
      if (!(r & POLLNVAL)) getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &sl);
      int c = (r & POLLNVAL) ? -1 : accept(fd, nullptr, nullptr), e = errno;
      double t = nowSec();
      if (t - noticeSince > 1) { noticeSince = t; notices = 0; }
      bool works = c >= 0 || e == EAGAIN || e == EWOULDBLOCK;
      if (works && ++notices < 20) {  // (20 a second would be a busy loop: then replace it)
        if (notices == 1) logf("port %d: poll reported 0x%x (socket error %d); the socket still works", port, r, soerr);
        if (c >= 0) adopt(c);
        return;
      }
      if (c >= 0) adopt(c);
      logf("port %d: listening socket failed (poll 0x%x, socket error %d, accept errno %d); opening a new one", port, r, soerr, e);
      close(fd); fd = -1; retryAt = 0;
      return;
    }
    if (!(r & POLLIN)) return;
    while (g_connections < MAX_CONNECTIONS) {
      int c = accept(fd, nullptr, nullptr);
      if (c < 0) return;
      adopt(c);
    }
  }
};

// With no clients, nothing is checked at intervals: the thread with the
// listening sockets waits in poll, which a new connection ends at once, and
// the others wait to be given a connection. The limits are only for what poll
// can't see (a request to stop, the console going to sleep).
static const int LISTEN_WAIT_MS = 1000, REST_WAIT_MS = 60000;

static void netLoop(NetThread* t, int index) {
  PSTEP("network thread %d running", index);
  pinThread(index);
  std::vector<pollfd> pfds;
  std::vector<int> counts;
  pfds.reserve(4 * (MAX_CONNECTIONS + 2)); counts.reserve(MAX_CONNECTIONS + 2);  // no allocations outside the try below
  { std::lock_guard<std::mutex> lk(t->mu); t->conns.reserve(MAX_CONNECTIONS + 2); }
  int reportSeen = g_reportReq, dropSeen = g_dropReq;
  while (!netQuit) {
    if (g_asleep) {
      t->resting = true;
      waitWhileAsleep(netQuit);
      t->beat = nowSec();
      t->resting = false;
      continue;
    }
    t->beat = nowSec();
    {
      std::lock_guard<std::mutex> lk(t->mu);
      for (auto c : t->incoming) t->conns.emplace_back(c);
      t->incoming.clear();
    }
    if (g_reportReq != reportSeen) {
      reportSeen = g_reportReq;
      logf("  network thread %d: %d connection(s)", index, (int)t->conns.size());
      try { for (auto& c : t->conns) logf("    %s", c->describe().c_str()); } catch (const std::bad_alloc&) {}
    }
    if (g_dropReq != dropSeen) {
      dropSeen = g_dropReq;
      for (auto& c : t->conns) if (!dynamic_cast<Listener*>(c.get())) c->dead = true;  // removed below, as any closed one
    }
    pfds.clear(); counts.clear();
    bool anyBusy = false, onlyListening = true;
    for (auto& c : t->conns) {
      if (c->fd < 0 || !dynamic_cast<Listener*>(c.get())) onlyListening = false;
      pollfd tmp[4];
      int n = c->pollfds(tmp);
      counts.push_back(n);
      for (int i = 0; i < n; i++) { tmp[i].revents = 0; pfds.push_back(tmp[i]); }
      if (c->busy()) anyBusy = true;
    }
    if (t->conns.empty()) {
      t->resting = true;
      t->wake.wait(REST_WAIT_MS);
      t->beat = nowSec();
      t->resting = false;
      continue;
    }
    // (At the connection cap the listeners are not polled for connections:
    // look again soon whether there is room.)
    int timeout = anyBusy ? 1 : onlyListening && g_connections < MAX_CONNECTIONS ? LISTEN_WAIT_MS : 20;
    if (pfds.empty()) std::this_thread::sleep_for(std::chrono::milliseconds(timeout));
    else poll(pfds.data(), pfds.size(), timeout);
    size_t k = 0;
    for (size_t i = 0; i < t->conns.size(); i++) {
      Conn* c = t->conns[i].get();
      try {
        if (counts[i]) c->handle(&pfds[k], counts[i]);
        if (!c->dead) c->tick();
      } catch (const std::bad_alloc&) {
        // Out of memory: close this connection, keep the server (and its
        // listening sockets: without them nobody could connect again).
        if (!dynamic_cast<Listener*>(c)) {
          c->dead = true;
          logf("out of memory: closed a connection (%s)", memoryReport().c_str());
        }
      }
      k += counts[i];
    }
    for (size_t i = 0; i < t->conns.size();) {
      if (t->conns[i]->dead) {
        if (!dynamic_cast<Listener*>(t->conns[i].get())) g_connections--;
        t->conns.erase(t->conns.begin() + i);
      } else i++;
    }
    int live = 0;
    for (auto& c : t->conns) if (!dynamic_cast<Listener*>(c.get())) live++;
    std::lock_guard<std::mutex> lk(t->mu);
    t->liveNow = live;
  }
  // Connections dropped by the stop leave the count too (or after a few
  // restarts mid-transfer it stays above MAX_CONNECTIONS and nobody gets in).
  for (auto& c : t->conns) if (!dynamic_cast<Listener*>(c.get())) g_connections--;
  t->conns.clear();
  std::lock_guard<std::mutex> lk(t->mu);
  for (auto c : t->incoming) { if (!dynamic_cast<Listener*>(c)) g_connections--; delete c; }
  t->incoming.clear();
}

bool serverStart(const ServerConfig& cfg, ConnFactory http, std::string& err, ConnFactory ftp) {
  // Logged once per run of failed tries, not on each: the plugin, paused,
  // tries every second while the app holds the port.
  static bool lastOpenFailed = false;
  if (!lastOpenFailed) PSTEP("start: opening port %d", cfg.httpPort);
  int fHttp = listenOn(cfg.httpPort, err);
  lastOpenFailed = fHttp < 0;
  if (fHttp < 0) { err = "HTTP port " + std::to_string(cfg.httpPort) + ": " + err; return false; }
  PSTEP("start: listening");
  vfs::logHook = [](const char* s) { logf("%s", s); };
  if (g_startedAt == 0) g_startedAt = nowSec();
  PSTEP("start: starting %d disk threads", cfg.diskThreads);
  diskStart(cfg.diskThreads);
  PSTEP("start: disk threads started");
#ifdef SW2_PLUGIN
  bufPreallocate();
#endif
  netQuit = false;
  for (int i = 0; i < cfg.netThreads; i++) threads.push_back(new NetThread());
  auto l2 = new Listener(); l2->fd = fHttp; l2->make = http; l2->port = cfg.httpPort;
  threads[0]->add(l2);
  g_ftpPort = 0;
  if (ftp) {
    std::string ferr;
    int fFtp = listenOn(cfg.ftpPort, ferr);
    if (fFtp < 0) logf("FTP port %d: %s (FTP off)", cfg.ftpPort, ferr.c_str());
    else {
      auto lf = new Listener(); lf->fd = fFtp; lf->make = ftp; lf->port = cfg.ftpPort;
      threads[0]->add(lf);  // with the other one, so that the other threads can rest
      g_ftpPort = cfg.ftpPort;
    }
  }
  for (int i = 0; i < (int)threads.size(); i++) {
    PSTEP("start: starting network thread %d", i);
    NetThread* nt = threads[i];
    nt->th.start([nt, i] { netLoop(nt, i); });
  }
  PSTEP("start: network threads started");
  watchdogStart();
  return true;
}
void serverStop() {
  watchdogStop();
  quitSleepers(netQuit);
  g_ftpPort = 0;
  for (auto t : threads) t->wake.set();
  for (auto t : threads) { t->th.join(); delete t; }
  threads.clear();
  diskStop();
  vfs::reap(true);
}

// ------------------------------------------------------------------ watchdog
static SysThread watchdogThread;
static std::atomic<bool> watchdogQuit{false};
static bool watchdogRunning = false;

static void watchdogLoop() {
  int64_t lastBytes = -1; double lastMove = nowSec(), lastReport = 0;
  int driftSeen = 0, driftCount = 0, driftLive = -1;
  bool troubled = false;
#ifdef SW2_PLUGIN
  double lastMem = nowSec();
#endif
  bool idle = false;  // nobody connected and nothing wrong at the last check
  while (!watchdogQuit) {
    waitWhileAsleep(watchdogQuit);
    if (idle) watchdogWake.wait(REST_WAIT_MS);  // until somebody connects
    for (double until = nowSec() + 2; !watchdogQuit && !g_asleep;) {  // 2 s
      double left = until - nowSec();
      if (left <= 0) break;
      watchdogWake.wait((int)(left * 1000) + 1);
    }
    if (watchdogQuit) break;
    if (g_asleep) continue;  // (and then 2 s awake before anything is judged)
    double now = nowSec();
#ifdef SW2_PLUGIN
    if (now - lastMem >= 600) { lastMem = now; logf("memory: %s", memoryReport().c_str()); }
#endif
    int64_t bytes = g_bytesUp + g_bytesDown;
    if (bytes != lastBytes) { lastBytes = bytes; lastMove = now; }
    std::vector<std::string> problems;
    bool netStuck = false;
    char b[200];
    // Network threads: each goes round its loop at least every second, unless it rests.
    int live = 0;
    for (size_t i = 0; i < threads.size(); i++) {
      double beat = threads[i]->beat;
      if (!threads[i]->resting && beat > 0 && now - beat > 15) {
        snprintf(b, sizeof b, "network thread %d has not gone round its loop for %.0f s", (int)i, now - beat);
        problems.push_back(b); netStuck = true;
      }
      std::lock_guard<std::mutex> lk(threads[i]->mu);
      live += threads[i]->liveNow;
      for (auto c : threads[i]->incoming) if (!dynamic_cast<Listener*>(c)) live++;
    }
    // Disk threads: one job is one read, write or folder listing.
    for (size_t i = 0; i < diskThreads.size() && i < 16; i++) {
      double since = diskBusySince[i];
      if (since > 0 && now - since > 30) {
        snprintf(b, sizeof b, "disk thread %d: one SD card job has been running for %.0f s", (int)i, now - since);
        problems.push_back(b);
      }
    }
    // The count of connections against the connections there are. A difference
    // that stays the same for 3 checks (6 s) is drift, not a connection on its way.
    int counted = g_connections;
    if (!netStuck && counted != live) {
      if (counted - live == driftSeen && live == driftLive) driftCount++; else { driftSeen = counted - live; driftLive = live; driftCount = 1; }
      if (driftCount >= 3) {
        snprintf(b, sizeof b, "the connection count said %d but there are %d; corrected", counted, live);
        problems.push_back(b);
        g_connections -= driftSeen;
        driftCount = 0;
      }
    } else driftCount = 0;
    // At the cap with nothing moving: nobody new can get in, and those in are stuck.
    if (!netStuck && g_connections >= MAX_CONNECTIONS && now - lastMove > 30) {
      snprintf(b, sizeof b, "at the connection cap (%d) with nothing moving for %.0f s: closing all connections", MAX_CONNECTIONS, now - lastMove);
      problems.push_back(b);
      lastMove = now;  // (once, then give it time)
      g_reportReq++;   // what they were doing, before they go
      g_dropReq++;
    }
    idle = problems.empty() && counted == 0 && live == 0;
    for (size_t i = 0; i < diskThreads.size() && i < 16; i++) if (diskBusySince[i] > 0) idle = false;
    if (problems.empty()) {
      if (troubled) { logf("WATCHDOG: everything is running again"); troubled = false; }
      continue;
    }
    if (troubled && now - lastReport < 60 && problems.size() == 1 && problems[0].find("corrected") == std::string::npos) continue;
    troubled = true; lastReport = now;
    for (auto& p : problems) logf("WATCHDOG: %s", p.c_str());
    logf("WATCHDOG: connections %d (cap %d), moved %lld bytes so far, last movement %.0f s ago, sockets %s",
         (int)g_connections, MAX_CONNECTIONS, (long long)bytes, now - lastMove, g_sockMode.c_str());
    for (auto& x : transfersActive(30.0))
      logf("WATCHDOG:   %s %s: %lld of %lld bytes, %d connection(s), last active %.0f s ago", x->upload ? "receiving" : "sending",
           x->path.c_str(), (long long)x->bytes.load(), (long long)x->total.load(), x->conns.load(), now - x->lastActive);
    if (netStuck) logf("WATCHDOG: a network thread is stuck: SW2Transfer can't recover from this by itself; restart the console");
    else {  // each network thread lists its connections on its next loop
      g_reportReq++;
      for (auto t : threads) t->wake.set();
    }
  }
}

void watchdogStart() {
  if (watchdogRunning) return;
  watchdogQuit = false;
  watchdogRunning = watchdogThread.start([] {
    while (!watchdogQuit) {
      try { watchdogLoop(); } catch (const std::bad_alloc&) {}  // (out of memory in a report: go on without it)
    }
  }, 0x8000);
}
void watchdogStop() {
  if (!watchdogRunning) return;
  quitSleepers(watchdogQuit);
  watchdogWake.set();
  watchdogThread.join();
  watchdogRunning = false;
}
