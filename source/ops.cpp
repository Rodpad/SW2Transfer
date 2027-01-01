// Background file operations (copy, checksum) for the web page: copying gigabytes on
// the SD card takes a while, so it runs on its own thread, one job after
// another, and the page polls /api/jobs for progress.
#include "ops.h"
#include "auth.h"
#include "sysfs.h"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <new>
#include <thread>

namespace {
std::mutex mu;
std::condition_variable cv;
std::deque<std::shared_ptr<OpJob>> queue;
std::deque<std::function<void()>> tasks;  // background chores, run before copies
std::vector<std::shared_ptr<OpJob>> all;
SysThread worker;
bool quit = false;
int nextId = 1;

int64_t treeSize(const std::string& path) {
  int64_t s = 0;
  vfs::Kind k = vfs::stat(path, &s);
  if (k != vfs::DIR_) return k == vfs::FILE_ ? s : 0;
  std::vector<vfs::Entry> ents; std::string err;
  int64_t t = 0;
  if (auto l = vfs::openList(path, err))
    while (l->next(ents, err)) for (auto& e : ents) t += e.dir ? treeSize(path + "/" + e.name) : e.size;
  return t;
}

bool copyFile(OpJob& j, const std::string& from, const std::string& to) {
  std::string err;
  auto in = vfs::openRead(from, err);
  if (!in && sysfs::owns(from)) {  // in use by the console: the page said it would be left out
    int64_t s = 0;
    vfs::stat(from, &s);
    j.skipped++; j.total -= s;
    logf("copy: left out %s: %s", from.c_str(), err.c_str());
    return true;
  }
  if (!in) { j.error = from + ": " + err; return false; }
  int64_t size = vfs::size(in.get());
  auto out = vfs::openWrite(to, vfs::TRUNC_FORCE, size, err);
  if (!out) { j.error = to + ": " + err; return false; }
  CardBuf buf;
  for (int64_t off = 0; off < size;) {
    if (j.cancel) { j.error = "cancelled"; return false; }
    size_t room;
    char* const data = buf.get(room);
    size_t n = (size_t)std::min<int64_t>((int64_t)room, size - off);
    int64_t got = vfs::read(in.get(), off, data, n);
    if (got <= 0) { j.error = "read failed: " + from; return false; }
    if (!vfs::write(out.get(), off, data, (size_t)got)) { j.error = "write failed (card full?): " + to; return false; }
    buf.done();
    off += got; j.done += got;
    if (j.stat) { j.stat->bytes += got; j.stat->lastActive = nowSec(); }
  }
  return true;
}

bool copyTree(OpJob& j, const std::string& from, const std::string& to) {
  if (vfs::stat(from) == vfs::FILE_) return copyFile(j, from, to);
  std::string err;
  if (!vfs::mkdir(to, err) && vfs::stat(to) != vfs::DIR_) { j.error = to + ": " + err; return false; }
  std::vector<vfs::Entry> ents;
  auto l = vfs::openList(from, err);
  if (!l) { j.error = from + ": " + err; return false; }
  err.clear();
  while (l->next(ents, err))
    for (auto& e : ents)
      if (!copyTree(j, from + "/" + e.name, to + "/" + e.name)) return false;
  if (!err.empty()) { j.error = from + ": " + err; return false; }
  return true;
}

// SHA-256 of one file. A file the console or a game has open for writing
// can't be opened; one that changes size while it is read gets no checksum.
bool checksumFile(OpJob& j) {
  std::string err;
  auto in = vfs::openRead(j.from, err);
  if (!in) { j.error = "The file couldn't be opened. It may be in use, so try again later."; logf("checksum: %s: %s", j.from.c_str(), err.c_str()); return false; }
  int64_t size = vfs::size(in.get());
  j.total = size;
  auth::Sha256Stream h;
  CardBuf buf;
  for (int64_t off = 0; off < size;) {
    if (j.cancel) { j.error = "cancelled"; return false; }
    size_t room;
    char* const data = buf.get(room);
    size_t n = (size_t)std::min<int64_t>((int64_t)room, size - off);
    int64_t got = vfs::read(in.get(), off, data, n);
    if (got <= 0) { j.error = "The file couldn't be read. It may be in use, so try again later."; return false; }
    h.update(data, (size_t)got);
    buf.done();
    off += got; j.done += got;
    if (j.stat) { j.stat->bytes += got; j.stat->lastActive = nowSec(); }
  }
  // Asked through the open file: by its path the size can read 0 while an upload
  // that has just ended still has the file open.
  const int64_t now = vfs::size(in.get());
  in.reset();
  if (now != size) { j.error = "The file changed while its checksum was being worked out. Try again."; return false; }
  j.sha256 = h.hex();
  return true;
}

// Out of memory fails the job, not the process.
bool guarded(OpJob& j, const std::function<bool()>& fn) {
  try { return fn(); } catch (const std::bad_alloc&) {
    logf("out of memory in a copy or checksum (%s)", memoryReport().c_str());
    j.error = "There wasn't enough memory. Try again when no transfers are running.";
    return false;
  }
}

void runJob(std::shared_ptr<OpJob> j) {
  j->state = OpJob::RUNNING;
  if (j->checksum) {
    int64_t s = 0; vfs::stat(j->from, &s);
    j->total = s;
    j->stat = transferAttach(j->from, false, s, "checksum");
    j->stat->copy = true;  // on the card, not over the network
    bool ok = guarded(*j, [&] { return checksumFile(*j); });
    transferDetach(j->stat);
    logf("checksum %s: %s", j->from.c_str(), ok ? j->sha256.c_str() : j->error.c_str());
    j->state = ok ? OpJob::DONE : OpJob::FAILED;
    return;
  }
  guarded(*j, [&] { j->total = treeSize(j->from); return true; });
  j->stat = transferAttach(j->to, true, j->total);
  j->stat->copy = true;
  bool ok = guarded(*j, [&] { return copyTree(*j, j->from, j->to); });
  if (!ok && j->cancel) {
    // Remove the half-made copy (the destination did not exist before).
    std::string err;
    if (vfs::stat(j->to) == vfs::DIR_) vfs::removeDir(j->to, true, err); else vfs::removeFile(j->to, err);
    j->error = "cancelled";
  }
  transferDetach(j->stat);
  logf("copy %s -> %s: %s", j->from.c_str(), j->to.c_str(), ok ? "done" : j->error.c_str());
  j->state = ok ? OpJob::DONE : OpJob::FAILED;
}

void run() {
  for (;;) {
    std::shared_ptr<OpJob> j;
    std::function<void()> task;
    {
      std::unique_lock<std::mutex> lk(mu);
      cv.wait(lk, [] { return quit || !queue.empty() || !tasks.empty(); });
      if (quit) return;
      if (!tasks.empty()) { task = std::move(tasks.front()); tasks.pop_front(); }
      else { j = queue.front(); queue.pop_front(); }
    }
    if (task) {
      try { task(); } catch (const std::bad_alloc&) { logf("out of memory in a background chore (%s)", memoryReport().c_str()); }
      continue;
    }
    try { runJob(j); } catch (const std::bad_alloc&) {
      transferDetach(j->stat);
      logf("out of memory in a copy or checksum (%s)", memoryReport().c_str());
      j->state = OpJob::FAILED;
    }
  }
}
}  // namespace

std::shared_ptr<OpJob> opsCopy(const std::string& from, const std::string& to, std::string& err) {
  if (from == "/") { err = "cannot copy the whole card"; return nullptr; }
  if (vfs::stat(from) == vfs::NONE) { err = "not found: " + from; return nullptr; }
  if (vfs::readOnly(to)) { err = "read-only: the firmware, NAND and game card folders can't be changed"; return nullptr; }
  if (vfs::stat(to) != vfs::NONE) { err = "already exists: " + to; return nullptr; }
  if (to == from || to.compare(0, from.size() + 1, from + "/") == 0) { err = "cannot copy a folder into itself"; return nullptr; }
  auto j = std::make_shared<OpJob>();
  j->from = from; j->to = to;
  std::lock_guard<std::mutex> lk(mu);
  j->id = nextId++;
  queue.push_back(j);
  all.push_back(j);
  if (all.size() > 200) all.erase(all.begin());
  if (!worker.joinable()) worker.start(run);
  cv.notify_one();
  return j;
}

std::shared_ptr<OpJob> opsChecksum(const std::string& path, std::string& err) {
  vfs::Kind k = vfs::stat(path);
  if (k == vfs::NONE) { err = "not found: " + path; return nullptr; }
  if (k != vfs::FILE_) { err = "only files have a checksum"; return nullptr; }
  auto j = std::make_shared<OpJob>();
  j->from = path; j->checksum = true;
  std::lock_guard<std::mutex> lk(mu);
  j->id = nextId++;
  queue.push_back(j);
  all.push_back(j);
  if (all.size() > 200) all.erase(all.begin());
  if (!worker.joinable()) worker.start(run);
  cv.notify_one();
  return j;
}

std::vector<std::shared_ptr<OpJob>> opsJobs() {
  std::lock_guard<std::mutex> lk(mu);
  return all;
}

void opsBackground(std::function<void()> fn) {
  std::lock_guard<std::mutex> lk(mu);
  tasks.push_back(std::move(fn));
  if (!worker.joinable()) worker.start(run);
  cv.notify_one();
}

void opsCancelAll() {
  std::lock_guard<std::mutex> lk(mu);
  for (auto& j : queue) { j->cancel = true; j->error = "cancelled"; j->state = OpJob::FAILED; }
  queue.clear();
  for (auto& j : all) if (j->state == OpJob::RUNNING) j->cancel = true;
}

void opsReady() {
  std::lock_guard<std::mutex> lk(mu);
  if (!worker.joinable() && !quit) worker.start(run);
}

void opsStop() {
  {
    std::lock_guard<std::mutex> lk(mu);
    quit = true;
    for (auto& j : all) j->cancel = true;
  }
  cv.notify_all();
  if (worker.joinable()) worker.join();
}
