// SW2Transfer networking core.
//
// The Switch's socket service only allows a few concurrent IPC sessions
// (libnx caps it at 16, and a blocked recv holds one), so connections are not
// a thread each. A few network threads poll non-blocking sockets; reads and
// writes of the SD card happen on a disk thread pool in 1 MB chunks. One file
// can be served to or filled from many connections at once (positional I/O
// on one shared handle), which is what makes multi-connection transfers fast.
#pragma once
#include <stdint.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include <poll.h>
#include "vfs.h"
#ifdef __SWITCH__
#include <switch.h>
#else
#include <thread>
#endif

#ifndef SW2_THREAD_STACK
#define SW2_THREAD_STACK 0x40000  // (the plugin: smaller, see Makefile.plugin)
#endif
// A joinable thread. On the Switch it is a libnx thread, as kaiHEN's own
// plugins use: std::thread does not start in a kaiHEN plugin process (the
// process aborts). Never detach (see ops.h).
class SysThread {
 public:
  SysThread() = default;
  SysThread(const SysThread&) = delete;
  SysThread& operator=(const SysThread&) = delete;
  ~SysThread() { join(); }
  bool start(std::function<void()> fn, size_t stackSize = SW2_THREAD_STACK);  // false (and logged) if it could not start
  void join();
  bool joinable() const { return started_; }
 private:
  std::function<void()> fn_;
  bool started_ = false;
#ifdef __SWITCH__
  Thread t_{};
  static void entry(void* self) { static_cast<SysThread*>(self)->fn_(); }
#else
  std::thread t_;
#endif
};

double nowSec();
void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
std::vector<std::string> recentLog(int n);

void setLogFile(const char* path);
// Must run before the SD card is unmounted (fsdevUnmountAll/fsExit) in any
// code that returns instead of ending its process: the plugin core does
// (plugin_main.cpp, leave()). A line written to the file after FS has gone
// halts the console.
void closeLogFile();
// Keeps the last run's log as prev (one generation) and starts path empty, so a
// crash or hang is still readable after the console restarts.
void rotateLog(const char* path, const char* prev);

// ------------------------------------------------------------------ stats
// How fast something moves, from its running total: an average that forgets
// old samples over about tau seconds.
struct Rate {
  double t = 0, v = 0, start = 0, sum = 0, weight = 0;
  void add(double now, double value, double tau);
  double get() const { return weight > 0 ? sum / weight : 0; }
  double eta(double left) const;  // seconds, -1: can't say (yet)
};
// "4 min 10 s", or "" when there is no estimate (seconds below 0).
void etaText(double seconds, char* out, size_t n);

// One entry per file and direction, shared by all connections moving it.
struct Transfer {
  uint64_t id = 0;       // unique in this process (the app's UI mode follows rows by it)
  std::string path;
  bool upload;
  bool copy = false;     // a copy on the card (shown as such)
  std::atomic<bool> cancelled{false};
  std::atomic<int64_t> bytes{0};
  std::atomic<int64_t> total{-1};   // whole file size when known
  std::atomic<int> conns{0};
  std::atomic<int> peakConns{0};
  std::string via;       // how it came: "web", "terminal" (command line), "ftp" ("" for copies)  // most connections at once (shown once finished)
  double started = 0, lastActive = 0;
  // UI-side smoothing
  int64_t uiLastBytes = 0; double uiSpeed = 0;
  Rate uiRate;             // for its ETA
  // The queue it is part of (see QueueInfo; 0: none yet), and how much of it has been counted there.
  uint64_t queue = 0; int64_t queueSeen = 0;
};
using TransferRef = std::shared_ptr<Transfer>;
TransferRef transferAttach(const std::string& path, bool upload, int64_t total, const char* via = "");
void transferDetach(const TransferRef& t);
std::vector<TransferRef> transfersActive(double keepSec);  // active or recent
extern std::atomic<int64_t> g_bytesUp, g_bytesDown;

// The queue: everything clients are transferring, added together. A queue
// lives in its client (the web page, sw2xfer.py), which sends its totals with
// each request: ?queue=id.report.files.left.failed.bytes.done (report counts up;
// bytes and done are of the original files), and POST /api/queue with the same
// when nothing else goes out, or, with &end=finished|cancelled|failed, at its
// end. The bytes moved are counted here. FTP and older clients say nothing
// about what is still to come. Copies and checksums on the card don't count.
struct QueueInfo {
  enum State { NONE, RUNNING, FINISHED, CANCELLED, FAILED } state = NONE;  // an ended one stays until the next starts
  uint64_t id = 0;                 // changes when a new queue starts
  bool receiving = false, sending = false;
  double speed = 0;                // bytes per second, both directions
  int64_t done = 0, total = -1;    // -1: not known
  int files = -1, filesLeft = -1;  // -1: not known
  int filesDone = 0, filesFailed = 0;
  double eta = -1;                 // seconds, -1: not known
  double seconds = 0;              // since it started (its whole length once ended)
  double endedAgo = -1;            // seconds since it ended, -1 while it runs
};
QueueInfo queueInfo() noexcept;  // never allocates: safe anywhere in the plugin
void queueReport(const std::string& report, const std::string& end = "");
void queueTag(const TransferRef& t, const std::string& report);  // t is part of that queue

// Cancel all: every transfer running now is stopped, on every device.
// Clients tag each file's requests with an id (?x=...); ids seen before a
// cancel are refused afterwards (HTTP 410), so clients stop instead of
// retrying. Half-written uploads are deleted.
extern std::atomic<int> g_cancelEpoch;
void cancelAll(const char* by);
bool xferIdAllowed(const std::string& id);  // false = cancelled
extern std::atomic<int> g_connections;
// Open client connections are capped: every socket takes part of the Switch's
// socket memory pool, and past roughly the pool's size every socket on the
// console stalls. Over the cap, new connections wait in a short listen queue.
extern const int MAX_CONNECTIONS;
// Set when the listening socket fails (e.g. after sleep); the owner restarts the server.
extern std::atomic<bool> g_listenerBroken;
// Background plugin: POST /api/stop from the console sets this; the plugin then
// stops serving until the console restarts.
extern std::atomic<bool> g_stopRequested;
// (plugin) The app asked to serve while it is open: the plugin lets go of its
// ports and takes them back when the app closes (plugin/plugin_main.cpp).
extern std::atomic<bool> g_pauseRequested;
extern std::string g_sockMode;
extern const char* g_buildLabel;  // version and build, e.g. "1.4.3 (build 9dcfe17)"  // shown on the app's screen and in /api/status
extern double g_startedAt;      // nowSec() when the process started serving

// ------------------------------------------------------------------ waiting
// Something for one thread to wait on, with no checking in between. A set()
// before the wait counts (it is never lost); several count as one.
class Signal {
 public:
#ifdef __SWITCH__
  Signal() { ueventCreate(&ev_, true); }
  void set() { ueventSignal(&ev_); }
  // Waits until set(), for ms at most (below 0: no limit). also: a kernel
  // event that ends the wait too (left signaled).
  void wait(int ms, Handle also = INVALID_HANDLE) {
    const u64 ns = ms < 0 ? UINT64_MAX : (u64)ms * 1000000ULL;
    s32 i;
    if (also == INVALID_HANDLE) waitSingle(waiterForUEvent(&ev_), ns);
    else waitMulti(&i, ns, waiterForUEvent(&ev_), waiterForHandle(also));
  }
 private:
  UEvent ev_;
#else
  void set() { { std::lock_guard<std::mutex> lk(mu_); on_ = true; } cv_.notify_one(); }
  void wait(int ms) {
    std::unique_lock<std::mutex> lk(mu_);
    if (ms < 0) cv_.wait(lk, [this] { return on_; });
    else cv_.wait_for(lk, std::chrono::milliseconds(ms), [this] { return on_; });
    on_ = false;
  }
 private:
  std::mutex mu_;
  std::condition_variable cv_;
  bool on_ = false;
#endif
};
// Wakes the plugin's main loop (plugin/plugin_main.cpp): a first client
// connected, the app asked for something, or the console slept or woke.
extern Signal g_mainWake;

// The console is going to sleep (true) or is awake again (false). While it
// sleeps, the network threads and the watchdog stand still; connections and
// transfers stay as they are and carry on after it. Only the last call counts,
// so any number of quick changes ends up right. Never blocks, from any thread.
void serverSleep(bool asleep);
extern std::atomic<bool> g_asleep;

// ------------------------------------------------------------------ disk pool
struct Job {
  std::function<void()> work;
  std::atomic<bool> done{false};
};
using JobRef = std::shared_ptr<Job>;
void diskStart(int threads);
void diskStop();
JobRef diskSubmit(std::function<void()> work);

// ------------------------------------------------------------------ pump
// Moves bytes between a non-blocking socket and a file (or memory),
// double-buffered so the disk and the network work at the same time.
// Sizes: the app's defaults; the background plugin (SW2_PLUGIN) builds with
// smaller ones (see Makefile.plugin), since it runs alongside games.
#ifndef SW2_CHUNK
#define SW2_CHUNK (1 << 20)   // disk I/O size and per-connection buffer
#endif
#ifndef SW2_NBUF
#define SW2_NBUF 3            // buffers in flight per connection
#endif
#ifndef SW2_POOL_MAX
#define SW2_POOL_MAX 64       // spare buffers kept for reuse
#endif
#ifndef SW2_MAX_CONNECTIONS
#define SW2_MAX_CONNECTIONS 16
#endif
#ifndef SW2_MAX_TRANSFERS
#define SW2_MAX_TRANSFERS 8
#endif
#ifndef SW2_COPY_BUF
#define SW2_COPY_BUF (4 << 20)  // copies and checksums on the card
#endif
enum { CHUNK = SW2_CHUNK, NBUF = SW2_NBUF };
// Throws std::bad_alloc when the plugin's small heap is nearly full. Work that
// can grow with what is on the card (folder listings, searches, zips) calls it
// as it goes, so it stops with an error and leaves memory for everything else.
// An allocation nobody catches ends the process, and in the plugin that halts
// the console. Does nothing in the app.
void heapGuard(size_t need = 0);

// Buffers: how many exist, and memory use for the log.
int bufLive();
std::string memoryReport();
// A built-in file (the web page, sw2xfer.py...): it stays where it is and is sent from there.
struct Asset { const char* data = nullptr; size_t size = 0; bool empty() const { return size == 0; } };
struct Buf {
  Buf(); ~Buf();         // counted (bufLive)
  std::vector<char> data;
  size_t len = 0, pos = 0;
  int64_t fileOff = 0;
  int64_t result = 0;   // job result: bytes read, or 0/-1 for writes
  JobRef job;
  enum State { EMPTY, FILLING, FULL, DISK } state = EMPTY;
  // Zip streams: the CRC of each piece of file data read into it, the read's
  // error, and whether its CRCs have been filled in (it may be sent then).
  std::vector<uint32_t> crcs;
  std::string err;
  bool posted = false;
#ifdef SW2_ZSTD
  // One block of a compressed upload (Pump::recvZstd): what is stored in data,
  // and what it becomes. zstored 0: its header has not come yet.
  // (Downloads: zraw is what the buffer's compressed bytes stand for, zskip how
  // many of them the client already has.)
  uint32_t zstored = 0, zraw = 0, zskip = 0;
  bool zplain = false;  // sent as it is (it didn't get smaller)
#endif
};
// A buffer for work on the card (copies, checksums), asked for before each step
// and handed back after it. The plugin's heap is small and in ever more pieces
// the longer it runs, so a big block may not be there: it lends a transfer
// buffer while no transfer waits for one, and else uses the biggest block it
// can get. get() throws std::bad_alloc when there is none at all.
class CardBuf {
 public:
  ~CardBuf() { done(); }
  char* get(size_t& size);
  void done();
 private:
  std::shared_ptr<Buf> lent_;
  std::unique_ptr<char[]> own_;
  size_t ownSize_ = 0;
};
#ifdef SW2_ZSTD
// Where uploads spend their time on the SD card threads, since the start
// (GET /api/zstats): the test tool takes the difference over a transfer.
struct ZStats {
  std::atomic<int64_t> blocks{0}, plainBlocks{0}, wireBytes{0}, rawBytes{0}, decodeNs{0}, writeNs{0}, writeBytes{0};
  // Compressed downloads: blocks made, what they held and became, and the time to read and to compress them.
  std::atomic<int64_t> outBlocks{0}, outPlainBlocks{0}, outRawBytes{0}, outWireBytes{0}, encodeNs{0}, readNs{0};
};
// What compressing downloads needs (a zstd context and a small output buffer),
// all inside one transfer buffer. nullptr: no buffer to spare now, or too
// little memory; the download then goes as it is.
struct ZPack;
std::shared_ptr<ZPack> zstdPacker();
void zstdStart();  // the decoder for uploads, allocated once (0.2 MB)
// Uploads: the largest block, before compression. It is unpacked inside the
// buffer it arrived in (from its end towards its start), which takes 128 KB of
// room beside the block: no second buffer.
enum { ZBLOCK = CHUNK - (128 << 10) };
extern ZStats g_zstats;
#endif
namespace zipstream { struct Stream; }
struct Pump {
  enum Mode { NONE, SEND_MEM, SEND_FILE, RECV_FILE, SEND_ZIP, SEND_GEN, SEND_VIEW } mode = NONE;
  const char* view = nullptr; size_t viewLen = 0;  // SEND_VIEW: bytes that stay put (an Asset), sent without a copy
  std::string mem; size_t memPos = 0;  // SEND_MEM: what to send. RECV_FILE: first bytes still waiting for a buffer
  vfs::FileRef file;
  int64_t nextOff = 0;          // next file offset to read/write
  int64_t remaining = -1;       // bytes still to schedule (-1: until EOF / peer close)
  bool srcEnd = false;          // no more data will come from the source
  bool failed = false; std::string error;
  std::deque<std::shared_ptr<Buf>> q;  // in file order
  TransferRef stat;
  int64_t moved = 0;
  int boostFd = -1; bool boostTried = false, boostLarge = false; double boostIdleSince = 0;  // this socket has the larger buffers
  void boost(int fd); void boostIdle(); void boostTick(); void boostClosed();
  std::shared_ptr<zipstream::Stream> zip;  // SEND_ZIP (nextOff/remaining count stream bytes)

  void sendMem(std::string s);
  void sendView(const char* p, size_t n);
  // Sends what g produces, piece by piece: it runs on the disk pool, puts the
  // next piece in its argument and returns whether there may be more.
  using Gen = std::function<bool(std::string&)>;
  void sendGen(Gen g);
  void sendFile(vfs::FileRef f, int64_t off, int64_t len, TransferRef st);
  void sendZip(std::shared_ptr<zipstream::Stream> z, TransferRef st);
  void recvFile(vfs::FileRef f, int64_t off, int64_t len, TransferRef st, const char* pre = nullptr, size_t preLen = 0);
#ifdef SW2_ZSTD
  // sendFile, compressed on the way: an HTTP chunked body (the size isn't known
  // before) of blocks as uploads use them, each of up to 256 KB of the file.
  void sendZstd(std::shared_ptr<ZPack> z, vfs::FileRef f, int64_t off, int64_t len, TransferRef st);
  // Receives an upload compressed in independent blocks of up to ZBLOCK bytes:
  // each is an 8-byte header (little endian: stored length, with bit 31 set
  // when the data is not compressed; original length), then the data. wireLen:
  // the bytes to come, headers included. rawLen: what they become, at off.
  void recvZstd(vfs::FileRef f, int64_t off, int64_t wireLen, int64_t rawLen, TransferRef st, const char* pre, size_t preLen);
#endif
  void reset();
  short events() const;         // POLLIN / POLLOUT wanted on the socket
  // Returns false on socket error/peer close where it matters.
  void onReadable(int fd);
  void onWritable(int fd);
  void tick();                  // collect finished disk jobs, schedule more
  bool busy() const;            // disk jobs in flight
  bool active() const { return mode != NONE; }
  bool finished() const;
  ~Pump() { reset(); boostClosed(); }
private:
  bool waiting = false;         // in line for a buffer (q is empty)
  bool parked = false;          // gave its buffers up; goes on when the client reads
  double lastGo = 0;            // when bytes last moved, or it got a buffer
  struct GenOut { std::string s; bool more = false, failed = false; };
  std::shared_ptr<Gen> gen; JobRef genJob; std::shared_ptr<GenOut> genOut;
  std::shared_ptr<Buf> take();  // a buffer for this pump, or nullptr
  void stopWaiting();
  void yieldStalled();
  void drop(bool front);
  void takePre();               // mem (RECV_FILE) into a buffer
#ifdef SW2_ZSTD
  bool zstd = false;            // RECV_FILE: the data comes in compressed blocks
  uint8_t zhdr[8]; size_t zhave = 0;  // the current block's header, as far as it has come
  std::shared_ptr<ZPack> zpack;  // SEND_FILE: what compresses the data on its way out
  uint32_t zskip = 0;           // how much of the next buffer the client already has
  int64_t zrawLeft = 0;         // what the blocks still to come must add up to
  size_t zWant(const std::shared_ptr<Buf>& b, char*& dst);
  void zGot(const std::shared_ptr<Buf>& b, size_t n);
#endif
public:
  bool inLine() const { return waiting; }
};

// ------------------------------------------------------------------ net loop
struct Conn {
  int fd = -1;
  bool dead = false;
  virtual ~Conn();
  // Fill up to 4 pollfds (first one is normally fd), return how many.
  virtual int pollfds(struct pollfd* out) = 0;
  virtual void handle(const struct pollfd* in, int n) = 0;
  virtual void tick() {}
  virtual bool busy() { return false; }
  virtual std::string describe() { return "connection"; }  // for the watchdog's report
};
using ConnFactory = std::function<Conn*(int fd)>;

void tuneSocket(int fd);
bool setNonBlocking(int fd);
int listenOn(int port, std::string& err);
bool sendAll(int fd, std::string& out);  // non-blocking: sends what it can, erases it; false on error

// Starts the listeners and network threads. Returns false with err if a port
// could not be opened.
struct ServerConfig { int httpPort = 6967; int ftpPort = 6700; int netThreads = 4; int diskThreads = 4; };
// FTP is optional: if its port cannot be opened, HTTP still starts (g_ftpPort stays 0).
bool serverStart(const ServerConfig& cfg, ConnFactory http, std::string& err, ConnFactory ftp = nullptr);
extern std::atomic<int> g_ftpPort;  // the FTP port being served, 0 if none
void serverStop();

// Watchdog (started and stopped with the server): every 2 s it checks that the
// network threads still loop, that no SD job runs for long, that the connection
// count matches the connections there are, and that the server isn't stuck at
// the connection cap with nothing moving. On a problem it writes a WATCHDOG
// report to the log, and frees what it safely can: it corrects the count, and
// closes all connections when the cap is reached and nothing moves for 30 s.
void watchdogStart();
void watchdogStop();

// Screen capture for GET /api/screen: the UI thread fills it after drawing.
struct ScreenGrab { std::mutex mu; bool want = false, ready = false; std::string png; };
extern ScreenGrab g_screen;
