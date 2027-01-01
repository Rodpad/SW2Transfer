// HTTP server for the web page and the sw2xfer client.
//
//   GET  /                         web page (romfs:/web/index.html)
//   GET  /api/info                 {"name","version","free"}
//   GET  /api/list?path=/x         {"path","readOnly","entries":[{"name","dir","size","ro" (read-only view)}]}
//   GET  /dl/<path>[?dl=1]         file, Range: bytes=a-b supported (206)
//   HEAD /dl/<path>                size only
//   POST /api/create?path=&size=   create/replace a file, preallocated
//   PUT  /ul/<path>?offset=N       write the body at offset N (no truncation)
//   POST /api/mkdir?path=   /api/delete?path=[&recursive=1]   /api/rename?from=&to=
//   GET  /api/zip?dir=/x&names=a%0Ab   prepares a zip of dir/a and dir/b (folders with everything in them):
//                                  {"token","size","files","folders","bytes"}
//   GET  /zip/<token>/<name>.zip   that zip, streamed (stored, Zip64 past 4 GB; one connection)
//   GET  /api/search?path=/x&q=word[&exact=1]   names in /x and below: {"path","results":[{"path","dir","size",...}]}
//   GET  /api/search?sid=page&progress=1         how far that page's search has got: {"running","folders","found"}
//   GET  /api/speed?bytes=N        N zero bytes from memory (network test, no SD access)
//   PUT  /api/speed                body read and dropped (network test, nothing written)
//   POST /api/queue?queue=...[&end=finished|cancelled|failed]   how far the client's queue is (see QueueInfo in net.h;
//                                  a trailing ".w" means it waits for its user to answer a question: no estimate);
//                                  /ul, /dl and /zip requests take the same queue=
//
// A multi-connection upload is create + many PUTs at different offsets on
// separate connections; a download is many ranged GETs. Keep-alive is used.
#include "net.h"
#include "ops.h"
#include "auth.h"
#include "zipstream.h"
#include "sysfs.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <deque>
#include <map>
#include <chrono>
#include <thread>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netinet/in.h>

extern Asset g_webPage, g_clientScript, g_favicon, g_zstdWasm;
extern const char* g_appVersion;

namespace {

std::string lower(std::string s) { for (auto& c : s) c = tolower((unsigned char)c); return s; }

// Name search (GET /api/search). A name matches a pattern with * (any run of
// characters) and ? (one character); case is ignored, as the SD card does.
bool globMatch(const char* p, const char* s) {
  const char *star = nullptr, *back = nullptr;
  while (*s) {
    if (*p == '*') { star = ++p; back = s; continue; }
    if (*p && (*p == '?' || tolower((unsigned char)*p) == tolower((unsigned char)*s))) { p++; s++; continue; }
    if (!star) return false;
    p = star; s = ++back;
  }
  while (*p == '*') p++;
  return !*p;
}
// Each page (its "sid") has one search at a time: a new one, or an empty one
// when the search is cleared, stops the one before it. The page asks how far
// the running one has got (progress=1) to show it.
struct SearchState { uint64_t gen = 0; size_t folders = 0, found = 0; bool running = false; };
std::mutex g_searchMu;
std::map<std::string, SearchState> g_searchGen;
uint64_t g_searchNext = 0;
#ifdef SW2_PLUGIN
const size_t SEARCH_MAX_RESULTS = 500;  // the plugin's heap is small
#else
const size_t SEARCH_MAX_RESULTS = 2000;
#endif
const int SEARCH_MAX_SECONDS = 60;

std::string urlDecode(const std::string& s) {
  std::string o;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '%' && i + 2 < s.size() && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
      o += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16); i += 2;
    } else if (s[i] == '+') o += ' ';
    else o += s[i];
  }
  return o;
}
std::string urlDecodePath(const std::string& s) {  // '+' stays '+' in paths
  std::string o;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '%' && i + 2 < s.size() && isxdigit((unsigned char)s[i + 1]) && isxdigit((unsigned char)s[i + 2])) {
      o += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16); i += 2;
    } else o += s[i];
  }
  return o;
}
std::string jsonStr(const std::string& s) {
  std::string o = "\"";
  for (unsigned char c : s) {
    if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
    else if (c < 0x20) { char b[8]; snprintf(b, sizeof b, "\\u%04x", c); o += b; }
    else o += (char)c;
  }
  return o + "\"";
}

std::string headString(int code, const std::string& type, int64_t len, bool keepAlive, const std::string& extra) {
  const char* reason = code == 200 ? "OK" : code == 206 ? "Partial Content" : code == 400 ? "Bad Request" : code == 404 ? "Not Found" :
                       code == 416 ? "Range Not Satisfiable" : code == 410 ? "Gone" : code == 401 ? "Unauthorized" : code == 429 ? "Too Many Requests" : code == 409 ? "Conflict" : code == 507 ? "Insufficient Storage" : code == 500 ? "Internal Server Error" : "Error";
  std::string out = "HTTP/1.1 " + std::to_string(code) + " " + reason + "\r\n";
  out += "Content-Type: " + type + "\r\n";
  if (len >= 0) out += "Content-Length: " + std::to_string(len) + "\r\n";
  else if (keepAlive) out += "Transfer-Encoding: chunked\r\n";  // (length not known; else it ends where the connection does)
  // No Access-Control-Allow-Origin: only the page served from here (and
  // non-browser clients) may use the API, not other websites.
  // no-cache, not no-store: Chrome fails every request ("Failed to fetch") once a page has had about 16,384
  // no-store responses (2 MB upload chunks and the status the page asks for every second), which stopped web
  // page uploads of extra large files partway.
  // A streamed zip can't start part-way (its CRCs come from the data before).
  out += type == "application/zip" ? "Accept-Ranges: none\r\n" : "Accept-Ranges: bytes\r\n";
  out += "Cache-Control: no-cache\r\n";
  out += keepAlive ? "Connection: keep-alive\r\n" : "Connection: close\r\n";
  return out + extra + "\r\n";
}
// A complete JSON response, built on any thread.
std::string jsonResponse(int code, std::string body, bool keepAlive) {
  body.insert(0, headString(code, "application/json", (int64_t)body.size(), keepAlive, ""));  // (in place: a long listing isn't copied)
  return body;
}

// At most this many uploads/downloads move data at once, across all clients.
// Each one fills its socket buffers, and past what the socket memory pool
// (initSockets) holds the Switch's network service stalls every socket. Requests over the limit wait, unread, for a free slot.
const int MAX_TRANSFERS = SW2_MAX_TRANSFERS;
std::atomic<int> g_transferSlots{0};
bool takeTransferSlot() {
  int n = g_transferSlots.load();
  while (n < MAX_TRANSFERS)
    if (g_transferSlots.compare_exchange_weak(n, n + 1)) return true;
  return false;
}

// GET /api/status: what the app's screen shows, for the app running as a
// screen for the background plugin. One record per line, tab-separated, free
// text last (tabs and newlines in it become spaces):
//   S version background bytesUp bytesDown connections uptimeSeconds ftpPort sockets
//   T id up copy cancelled bytes total conns peakConns startedAgo activeAgo via path
//   Q id state receiving sending speed done total files filesLeft filesDone filesFailed eta seconds endedAgo   (QueueInfo)
//   L logLine
// It goes out in pieces (chunked when keepAlive), so that a long list of
// transfers never needs one long stretch of memory.
Pump::Gen statusGen(bool keepAlive) {
  struct St { std::vector<TransferRef> xs; size_t i = 0; int stage = 0; double t = 0; };
  auto st = std::make_shared<St>();
  return [st, keepAlive](std::string& s) {
    auto clean = [](std::string v) { for (auto& c : v) if (c == '\t' || c == '\n' || c == '\r') c = ' '; return v; };
    char b[256];
    if (st->stage == 0) {
      st->t = nowSec();
#ifdef SW2_PLUGIN
      const int background = 1;
#else
      const int background = 0;
#endif
      snprintf(b, sizeof b, "S\t%s\t%d\t%lld\t%lld\t%d\t%.0f\t%d\t", g_buildLabel, background, (long long)g_bytesUp.load(),
               (long long)g_bytesDown.load(), g_connections.load(), g_startedAt > 0 ? st->t - g_startedAt : 0.0, g_ftpPort.load());
      s += b + clean(g_sockMode) + "\n";
      st->xs = transfersActive(8.0);
      st->stage = 1;
    }
    if (st->stage == 1) {
      const double t = st->t;
      for (; st->i < st->xs.size() && s.size() < 6000; st->i++) {
        auto& x = st->xs[st->i];
        snprintf(b, sizeof b, "T\t%llu\t%d\t%d\t%d\t%lld\t%lld\t%d\t%d\t%.2f\t%.2f\t", (unsigned long long)x->id, x->upload ? 1 : 0,
                 x->copy ? 1 : 0, x->cancelled ? 1 : 0, (long long)x->bytes.load(), (long long)x->total.load(), x->conns.load(),
                 x->peakConns.load(), t - x->started, t - x->lastActive);
        s += b + (x->via.empty() ? std::string("-") : x->via) + "\t" + clean(x->path) + "\n";
      }
      if (st->i >= st->xs.size()) { std::vector<TransferRef>().swap(st->xs); st->stage = 2; }
    }
    if (st->stage == 2 && s.size() < 6000) {
      const QueueInfo i = queueInfo();
      snprintf(b, sizeof b, "Q\t%llu\t%d\t%d\t%d\t%.0f\t%lld\t%lld\t%d\t%d\t%d\t%d\t%.1f\t%.1f\t%.1f\n", (unsigned long long)i.id, (int)i.state,
               i.receiving ? 1 : 0, i.sending ? 1 : 0, i.speed, (long long)i.done, (long long)i.total, i.files, i.filesLeft, i.filesDone,
               i.filesFailed, i.eta, i.seconds, i.endedAgo);
      s += b;
      for (auto& l : recentLog(12)) s += "L\t" + clean(l) + "\n";
      st->stage = 3;
    }
    const bool go = st->stage < 3;
    if (keepAlive) {  // (no chunks otherwise: the answer ends where the connection does)
      char h[24]; snprintf(h, sizeof h, "%zx\r\n", s.size());
      s.insert(0, h); s += "\r\n";
      if (!go) s += "0\r\n\r\n";
    }
    return go;
  };
}

struct HttpConn : Conn {
  std::string in, out;
  enum State { HEADERS, BODY_PUMP, SENDING, WAIT_JOB, DISCARD, SINK, SPEED_SEND, PARKED } state = HEADERS;
  bool hasSlot = false;  // holds one of the MAX_TRANSFERS slots
  int64_t discardLeft = 0;  // body bytes still to read and drop (refused upload, or PUT /api/speed)
  int64_t speedLen = 0, speedLeft = 0;  // /api/speed byte counts
  Pump pump;
  bool keepAlive = true, closeAfter = false;
  std::string method, target, reqPath;
  std::map<std::string, std::string> query, headers;
  JobRef job; std::shared_ptr<std::string> jobOut;
  std::shared_ptr<Pump::Gen> jobMore;  // set by the job when jobOut is only the start: makes the rest
  std::string putPath; int64_t putLen = 0, putOff = 0;
  double lastActivity;
  int64_t lastMoved = 0;  // pump.moved when last seen (moving bytes counts as activity)
  int epoch = 0;  // g_cancelEpoch when the current transfer started

  HttpConn(int f) { fd = f; lastActivity = nowSec(); }
  // However the connection ends, its transfer is finished (or the Switch's
  // transfers panel keeps showing it as running).
  ~HttpConn() { pump.reset(); releaseSlot(); }
  void releaseSlot() { if (hasSlot) { hasSlot = false; g_transferSlots--; } }

  int pollfds(pollfd* o) override {
    short ev = 0;
    if (state == HEADERS || state == DISCARD || state == SINK) ev |= POLLIN;
    if (!out.empty() || state == SPEED_SEND) ev |= POLLOUT;
    else if (state == SENDING || state == BODY_PUMP) ev |= pump.events();
    o[0] = {fd, ev, 0};
    return 1;
  }
  bool busy() override { return pump.busy() || pump.inLine() || state == WAIT_JOB; }
  std::string describe() override {
    static const char* names[] = {"waiting for a request", "receiving a file", "sending", "waiting for the SD card",
                                  "dropping a body", "speed test (receiving)", "speed test (sending)", "waiting for a transfer slot"};
    char b[300];
    snprintf(b, sizeof b, "HTTP %s: %s %s, %lld bytes moved, last activity %.0f s ago", names[state], method.c_str(),
             reqPath.c_str(), (long long)pump.moved, nowSec() - lastActivity);
    return b;
  }

  void handle(const pollfd* p, int) override {
    short r = p[0].revents;
    if (r) lastActivity = nowSec();
    if (r & POLLNVAL) { fail("socket closed"); return; }
    if (r & POLLOUT) {
      if (!out.empty() && !sendAll(fd, out)) { fail("connection lost"); return; }
      if (out.empty() && pump.active()) pump.onWritable(fd);
      if (out.empty() && state == SPEED_SEND) sendZeros();
    }
    if (r & POLLIN) {
      if (state == HEADERS) readHeaders();
      else if (state == DISCARD || state == SINK) discard();
      else if (state == BODY_PUMP) pump.onReadable(fd);
    }
    if ((r & (POLLERR | POLLHUP)) && !(r & POLLIN)) fail("connection closed");
  }

  void fail(const std::string& why) {
    if (pump.active() && pump.stat && !pump.finished())
      // (a lost connection is a warning: the client may send that part again)
      logf("%sHTTP %s %s: %s", why == "cancelled" ? "" : why.compare(0, 11, "read failed") == 0 || why.compare(0, 12, "write failed") == 0 ? "ERROR: " : "WARNING: ",
           method.c_str(), vfs::pathOf(pump.file.get()).c_str(), why.c_str());
    pump.reset();
    dead = true;
  }

  void tick() override {
    if (dead) return;
    pump.boostTick();
    if (pump.moved != lastMoved) { lastMoved = pump.moved; lastActivity = nowSec(); }
    // Mid-request with nothing moving (the client gone, or an SD card job that doesn't return): give up after
    // 2 minutes (5 waiting for a transfer slot), so the connection and its slot are free again.
    if (state != HEADERS && nowSec() - lastActivity > (state == PARKED ? 300 : 120)) {
      logf("HTTP %s %s: nothing moved for %.0f s (%s); closing it", method.c_str(), reqPath.c_str(),
           nowSec() - lastActivity, describe().c_str());
      fail("no progress");
      return;
    }
    if (state == PARKED) { route(); if (dead || state == PARKED) return; }  // waiting for a transfer slot
    if (state == WAIT_JOB && job->done.load(std::memory_order_acquire)) {
      if (out.empty()) out = std::move(*jobOut); else out += *jobOut;
      auto more = std::move(jobMore);
      job.reset(); jobOut.reset(); jobMore.reset();
      if (more && *more) { pump.sendGen(std::move(*more)); state = SENDING; epoch = g_cancelEpoch; }
      else finishRequest();
    }
    if ((state == BODY_PUMP || state == SENDING) && pump.mode != Pump::SEND_GEN && pump.mode != Pump::SEND_VIEW && epoch != g_cancelEpoch) { fail("cancelled"); return; }
    if (state == BODY_PUMP || state == SENDING) {
      pump.tick();
      if (pump.failed) { fail(pump.error); return; }
      if (pump.finished() && out.empty()) {
        if (state == BODY_PUMP) {
          pump.reset();
          respond(200, "application/json", "{\"ok\":true,\"written\":" + std::to_string(putLen) + "}");
        }
        finishRequest();
      }
    }
    if (!out.empty() && !sendAll(fd, out)) { fail("connection lost"); return; }
    if (state == HEADERS && out.empty() && closeAfter) { dead = true; return; }
    if (state == HEADERS && out.empty() && !in.empty()) parseRequest();  // pipelined
    // Idle keep-alive: closed after 2 minutes, or 2 seconds when the connection cap is reached (others are waiting).
    if (state == HEADERS && in.empty() && nowSec() - lastActivity > (g_connections >= MAX_CONNECTIONS ? 2 : pump.boostLarge && pump.boostFd < 0 ? 10 : 120)) dead = true;
  }

  void finishRequest() {
    lastActivity = nowSec();
    releaseSlot();
    if (state == SENDING || state == BODY_PUMP) pump.reset();
    state = HEADERS;
    if (!keepAlive) closeAfter = true;
    // A request that came right behind this one (pipelined) starts at the next
    // tick, not from here: thousands of tiny ones would run through the stack.
  }

  void discard() {
#ifdef SW2_PLUGIN
    char b[16384];  // its threads have small stacks
#else
    char b[65536];
#endif
    while (discardLeft > 0) {
      ssize_t n = recv(fd, b, (size_t)std::min<int64_t>(sizeof b, discardLeft), 0);
      if (n > 0) { discardLeft -= n; if (state == SINK) g_bytesUp += n; continue; }
      if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) { dead = true; return; }
      return;
    }
    if (state == SINK) respond(200, "application/json", "{\"ok\":true,\"received\":" + std::to_string(speedLen) + "}");
    finishRequest();
  }

  // GET /api/speed: zeros straight from memory.
  void sendZeros() {
#ifdef SW2_PLUGIN
    static const char zeros[1 << 16] = {};  // the plugin keeps its memory small
#else
    static const char zeros[1 << 20] = {};
#endif
    while (speedLeft > 0) {
      ssize_t n = send(fd, zeros, (size_t)std::min<int64_t>(sizeof zeros, speedLeft), 0);
      if (n > 0) { speedLeft -= n; g_bytesDown += n; continue; }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
      dead = true; return;
    }
    finishRequest();
  }

  void readHeaders() {
#ifdef SW2_PLUGIN
    char b[4096];  // (what comes of the body with it is copied twice: kept short, for the plugin's memory)
#else
    char b[16384];
#endif
    for (;;) {
      ssize_t n = recv(fd, b, sizeof b, 0);
      if (n == 0) { dead = true; return; }
      if (n < 0) { if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) dead = true; break; }
      in.append(b, n);
      if (in.size() > 262144 && in.find("\r\n\r\n") == std::string::npos) { dead = true; return; }
      if (in.find("\r\n\r\n") != std::string::npos || (size_t)n < sizeof b) break;  // body is read by the pump
    }
    if (state == HEADERS) parseRequest();
  }

  std::string peerName() {
    sockaddr_in a{}; socklen_t al = sizeof a;
    if (getpeername(fd, (sockaddr*)&a, &al)) return "?";
    return inet_ntoa(a.sin_addr);
  }
  // Browsers say "Mozilla/..."; sw2xfer.py, curl and scripts are the command line.
  const char* via() { return lower(header("user-agent")).find("mozilla") != std::string::npos ? "web" : "terminal"; }
  std::string header(const std::string& k) { auto it = headers.find(k); return it == headers.end() ? "" : it->second; }

  void respond(int code, const std::string& type, const std::string& body, const std::string& extra = "") {
    respondHead(code, type, (int64_t)body.size(), extra);
    if (method != "HEAD") out += body;
  }
  // A built-in file goes out from where it is, as much at a time as the socket
  // takes: nothing of its size is copied, so it still loads when the plugin's
  // free memory is in small pieces.
  void respondAsset(const char* type, const Asset& a, const std::string& extra = "") {
    if (a.empty()) { respond(404, "text/plain", ""); return finishRequest(); }
    respondHead(200, type, (int64_t)a.size, extra);
    if (method == "HEAD") return finishRequest();
    pump.sendView(a.data, a.size);
    state = SENDING; epoch = g_cancelEpoch;
  }
  void respondHead(int code, const std::string& type, int64_t len, const std::string& extra = "") {
    out += headString(code, type, len, keepAlive, extra);
  }
  void error(int code, const std::string& msg) { respond(code, "application/json", "{\"ok\":false,\"error\":" + jsonStr(msg) + "}"); }

  void parseRequest() {
    size_t end = in.find("\r\n\r\n");
    if (end == std::string::npos) return;
    std::string head = in.substr(0, end);
    in.erase(0, end + 4);
    headers.clear(); query.clear();
    size_t le = head.find("\r\n");
    std::string first = head.substr(0, le);
    size_t a = first.find(' '), bpos = first.find(' ', a + 1);
    if (a == std::string::npos || bpos == std::string::npos) { keepAlive = false; error(400, "bad request line"); return; }
    method = first.substr(0, a);
    target = first.substr(a + 1, bpos - a - 1);
    std::string ver = first.substr(bpos + 1);
    size_t pos = le == std::string::npos ? head.size() : le + 2;
    while (pos < head.size()) {
      size_t e = head.find("\r\n", pos);
      if (e == std::string::npos) e = head.size();
      std::string l = head.substr(pos, e - pos);
      size_t c = l.find(':');
      if (c != std::string::npos) {
        std::string v = l.substr(c + 1);
        while (!v.empty() && v[0] == ' ') v.erase(0, 1);
        headers[lower(l.substr(0, c))] = v;
      }
      pos = e + 2;
    }
    std::string conn = lower(header("connection"));
    keepAlive = ver == "HTTP/1.1" ? conn != "close" : conn == "keep-alive";
    size_t qm = target.find('?');
    reqPath = urlDecodePath(target.substr(0, qm));
    if (qm != std::string::npos) {
      std::string qs = target.substr(qm + 1);
      size_t i = 0;
      while (i <= qs.size()) {
        size_t amp = qs.find('&', i); if (amp == std::string::npos) amp = qs.size();
        std::string kv = qs.substr(i, amp - i);
        size_t eq = kv.find('=');
        if (!kv.empty()) query[urlDecode(kv.substr(0, eq))] = eq == std::string::npos ? "" : urlDecode(kv.substr(eq + 1));
        i = amp + 1;
      }
    }
    route();
  }

  std::string q(const std::string& k) { auto it = query.find(k); return it == query.end() ? "" : it->second; }

  // Runs fn on the disk pool (it must not touch this connection); its
  // result is the complete response.
  void async(std::function<std::string(bool)> fn) {
    auto res = std::make_shared<std::string>();
    jobOut = res;
    bool ka = keepAlive;
    job = diskSubmit([res, fn, ka] {
      try { *res = fn(ka); } catch (const std::bad_alloc&) {
        logf("out of memory for a request (%s)", memoryReport().c_str());
#ifdef SW2_PLUGIN
        *res = jsonResponse(507, "{\"ok\":false,\"error\":\"This is too much for the background plugin's memory. Open the SW2Transfer app on the Switch and try again, or choose fewer files.\"}", ka);
#else
        *res = jsonResponse(507, "{\"ok\":false,\"error\":\"The Switch ran out of memory. Choose fewer files and try again.\"}", ka);
#endif
      }
    });
    state = WAIT_JOB;
  }

  // Answers with an error, then reads and drops any request body: a client
  // still sending an upload only sees the answer if we do not close on it.
  void refuse(int code, const std::string& body) {
    keepAlive = false;
    respond(code, "application/json", body);
    int64_t len = atoll(header("content-length").c_str());
    int64_t have = std::min<int64_t>((int64_t)in.size(), len > 0 ? len : 0);
    in.erase(0, have);
    discardLeft = len > have ? len - have : 0;
    if (discardLeft > 0) { state = DISCARD; return; }
    finishRequest();
  }

  // Login token from "Authorization: Bearer <t>" (command line) or the
  // sw2t cookie (browser).
  std::string token() {
    std::string a = header("authorization");
    if (a.compare(0, 7, "Bearer ") == 0) return a.substr(7);
    std::string c = header("cookie");
    size_t p = c.find("sw2t=");
    while (p != std::string::npos && p > 0 && c[p - 1] != ' ' && c[p - 1] != ';') p = c.find("sw2t=", p + 1);
    if (p == std::string::npos) return "";
    size_t e = c.find(';', p);
    return c.substr(p + 5, e == std::string::npos ? std::string::npos : e - p - 5);
  }

  void route() {
    if (method == "OPTIONS") { respond(200, "text/plain", ""); return finishRequest(); }
    // Password: everything except the page itself, its icon, the client
    // script, info and login needs a valid token when a password is set.
    bool open = (method == "GET" && (reqPath == "/" || reqPath == "/index.html" || reqPath == "/favicon.png" ||
                                     reqPath == "/favicon.ico" || reqPath == "/sw2xfer.py" || reqPath == "/zstd.wasm")) ||
                reqPath == "/api/info" || reqPath == "/api/login" || reqPath == "/api/logout";
    // The console itself (the app showing the background plugin) needs no
    // password: only software on the console can connect from 127.0.0.1, and it
    // can read the SD card anyway.
    bool local = peerName() == "127.0.0.1";
    if (!open && !local && auth::enabled() && !auth::checkToken(token()))
      return refuse(401, "{\"ok\":false,\"error\":\"password required\",\"login\":true}");
    if (reqPath == "/api/status") {  // for the app's screen (tab-separated; see statusGen)
      drainBody();
      respondHead(200, "text/plain; charset=utf-8", -1);
      if (method == "HEAD") return finishRequest();
      pump.sendGen(statusGen(keepAlive));
      state = SENDING; epoch = g_cancelEpoch;
      return;
    }
    if (method == "POST" && reqPath == "/api/pause") {  // the app opened: it serves while it is open
      drainBody();
      if (!local) { error(403, "only from the console itself"); return finishRequest(); }
#ifdef SW2_PLUGIN
      bool busy = false;
      for (auto& x : transfersActive(3.0)) if (!x->cancelled) busy = true;
      if (busy) { respond(409, "application/json", "{\"ok\":false,\"busy\":true,\"error\":\"transfers in progress\"}"); return finishRequest(); }
      logf("the SW2Transfer app opened: it serves while it is open");
      g_pauseRequested = true;
      g_mainWake.set();
      respond(200, "application/json", "{\"ok\":true}");
#else
      error(404, "not the background plugin");
#endif
      return finishRequest();
    }
    if (method == "POST" && (reqPath == "/api/reload" || reqPath == "/api/stop")) {
      drainBody();
      if (!local) { error(403, "only from the console itself"); return finishRequest(); }
      if (reqPath == "/api/reload") { auth::reload(); logf("password: %s (changed on the Switch)", auth::enabled() ? "on" : "off"); }
#ifdef SW2_PLUGIN
      else { logf("stop requested on the Switch"); g_stopRequested = true; g_mainWake.set(); }
#else
      else { error(404, "not the background plugin"); return finishRequest(); }
#endif
      respond(200, "application/json", "{\"ok\":true}");
      return finishRequest();
    }
    if (method == "POST" && reqPath == "/api/login") {
      int left = 0;
      if (auth::loginLocked(&left))
        return refuse(429, "{\"ok\":false,\"error\":\"too many wrong passwords, try again in " + std::to_string(left) + " s\"}");
      std::string pw = urlDecodePath(header("x-sw2-password"));  // URL-encoded by the clients (headers are ASCII)
      std::string peer = peerName();
      drainBody();
      // PBKDF2 takes a moment: check it on the disk pool.
      async([pw, peer](bool ka) {
        if (!auth::enabled()) return jsonResponse(200, "{\"ok\":true,\"token\":\"\",\"expires\":0}", ka);
        bool ok = auth::checkPassword(pw);
        auth::loginResult(ok);
        logf("login from %s: %s", peer.c_str(), ok ? "ok" : "wrong password");
        if (!ok) return jsonResponse(401, "{\"ok\":false,\"error\":\"wrong password\",\"login\":true}", ka);
        std::string t = auth::makeToken(auth::TOKEN_SECONDS);
        std::string body = "{\"ok\":true,\"token\":\"" + t + "\",\"expires\":" + t.substr(0, t.find('.')) + "}";
        std::string cookie = "Set-Cookie: sw2t=" + t + "; Max-Age=" + std::to_string((long long)auth::TOKEN_SECONDS) + "; Path=/; HttpOnly; SameSite=Strict\r\n";
        return headString(200, "application/json", (int64_t)body.size(), ka, cookie) + body;
      });
      return;
    }
    if (method == "POST" && reqPath == "/api/logout") {
      drainBody();
      respond(200, "application/json", "{\"ok\":true}", "Set-Cookie: sw2t=; Max-Age=0; Path=/; HttpOnly; SameSite=Strict\r\n");
      return finishRequest();
    }
    // Requests of a transfer that was cancelled are refused, so clients stop.
    if (!xferIdAllowed(q("x"))) return refuse(410, "{\"ok\":false,\"error\":\"cancelled\"}");
    bool bulk = ((method == "GET" || method == "HEAD") && (reqPath.compare(0, 4, "/dl/") == 0 || reqPath.compare(0, 5, "/zip/") == 0)) || (method == "PUT" && reqPath.compare(0, 4, "/ul/") == 0) ||
                reqPath == "/api/speed";
    if (bulk && !hasSlot) {
      if (!takeTransferSlot()) { state = PARKED; return; }
      hasSlot = true;
      if (state == PARKED) state = HEADERS;
    }
    if (method == "GET" && (reqPath == "/" || reqPath == "/index.html")) {
      return respondAsset("text/html; charset=utf-8", g_webPage);
    }
    if (method == "GET" && (reqPath == "/favicon.png" || reqPath == "/favicon.ico")) {
      return respondAsset("image/png", g_favicon);
    }
    if (method == "GET" && reqPath == "/zstd.wasm") {  // the web page's compressor for uploads, kept gzipped
      return respondAsset("application/wasm", g_zstdWasm, "Content-Encoding: gzip\r\n");
    }
    if (reqPath == "/api/speed" && (method == "GET" || method == "PUT")) {  // network test: no SD access
      if (method == "GET") {
        speedLeft = std::max<int64_t>(0, std::min<int64_t>(atoll(q("bytes").c_str()), (int64_t)8 << 30));
        respondHead(200, "application/octet-stream", speedLeft);
        if (speedLeft == 0) return finishRequest();
        state = SPEED_SEND;
        return;
      }
      speedLen = std::max<int64_t>(0, atoll(header("content-length").c_str()));
      int64_t have = std::min<int64_t>((int64_t)in.size(), speedLen);
      in.erase(0, have);
      g_bytesUp += have;
      discardLeft = speedLen - have;
      state = SINK;
      return discard();
    }
    if (method == "GET" && reqPath == "/sw2xfer.py") {
      return respondAsset("text/x-python; charset=utf-8", g_clientScript, "Content-Disposition: attachment; filename=\"sw2xfer.py\"\r\n");
    }
    if (reqPath == "/api/info") {
      int64_t fr = vfs::freeSpace();
      std::string src;
      for (auto& so : sysfs::sources()) src += std::string(src.empty() ? "" : ",") + "{\"path\":" + jsonStr(so.path) + ",\"name\":" + jsonStr(so.name) + (so.needsApp ? ",\"needsApp\":true" : "") + "}";
      respond(200, "application/json", std::string("{\"name\":\"SW2Transfer\",\"version\":") + jsonStr(g_appVersion) + ",\"free\":" + std::to_string(fr) +
                                             ",\"auth\":" + (auth::enabled() ? "true" : "false") + ",\"ftp\":" + std::to_string(g_ftpPort.load()) + ",\"sources\":[" + src + "]" +
#ifdef SW2_PLUGIN
                                             ",\"background\":true" +
#endif
#ifdef SW2_ZSTD
                                             ",\"zstd\":" + std::to_string((int)ZBLOCK) + ",\"zstdDownload\":true" +  // compressed transfers: the largest block
#endif
                                             "}");
      return finishRequest();
    }
#ifdef SW2_ZSTD
    if (reqPath == "/api/zstats") {
      auto& s = g_zstats;
      char b[800];
      snprintf(b, sizeof b, "{\"ok\":true,\"blocks\":%lld,\"plainBlocks\":%lld,\"wireBytes\":%lld,\"rawBytes\":%lld,\"decodeNs\":%lld,\"writeNs\":%lld,\"writeBytes\":%lld,"
               "\"outBlocks\":%lld,\"outPlainBlocks\":%lld,\"outRawBytes\":%lld,\"outWireBytes\":%lld,\"encodeNs\":%lld,\"readNs\":%lld}",
               (long long)s.blocks, (long long)s.plainBlocks, (long long)s.wireBytes, (long long)s.rawBytes, (long long)s.decodeNs, (long long)s.writeNs, (long long)s.writeBytes,
               (long long)s.outBlocks, (long long)s.outPlainBlocks, (long long)s.outRawBytes, (long long)s.outWireBytes, (long long)s.encodeNs, (long long)s.readNs);
      respond(200, "application/json", b);
      return finishRequest();
    }
#endif
    if (reqPath == "/api/list") {
      std::string path = vfs::resolve("/", q("path"));
      // Listing goes through the disk pool so a big folder never stalls others,
      // and is sent in pieces, so a folder of any length takes little memory.
      auto more = std::make_shared<Pump::Gen>();
      jobMore = more;
      async([path, more](bool ka) {
        std::string err;
        std::shared_ptr<vfs::Lister> l = vfs::openList(path, err);
        if (!l)
          return jsonResponse(404, "{\"ok\":false,\"error\":" + jsonStr(err) + (err.find(sysfs::NEEDS_APP) != std::string::npos ? ",\"needsApp\":true" : "") + "}", ka);
        bool first = true;
        // Adds entries until s is long enough. false: that was the end.
        auto bad = std::make_shared<std::string>();  // why the folder could not be read further
        auto fill = [path, l, first, bad](std::string& s) mutable {
          std::vector<vfs::Entry> ents; std::string e;
          while (s.size() < 12000) {
            if (!l->next(ents, e)) {
              if (!e.empty()) { logf("listing %s: %s", path.c_str(), e.c_str()); *bad = e; throw std::bad_alloc(); }  // breaks the answer off
              s += "]}";
              return false;
            }
            for (auto& x : ents) {
              if (!first) s += ",";
              first = false;
              s += "{\"name\":" + jsonStr(x.name) + ",\"dir\":" + (x.dir ? "true" : "false") + ",\"size\":" + std::to_string(x.size) +
                   ",\"created\":" + std::to_string(x.created) + ",\"modified\":" + std::to_string(x.modified) +
                   (vfs::readOnly(path == "/" ? "/" + x.name : path + "/" + x.name) ? ",\"ro\":true" : "") + "}";
            }
          }
          return true;
        };
        std::string s = "{\"ok\":true,\"path\":" + jsonStr(path) + ",\"readOnly\":" + (vfs::readOnly(path) ? "true" : "false") + ",\"entries\":[";
        bool go;
        try { go = fill(s); } catch (const std::bad_alloc&) {
          if (bad->empty()) throw;
          return jsonResponse(404, "{\"ok\":false,\"error\":" + jsonStr(*bad) + "}", ka);
        }
        if (!go) return jsonResponse(200, std::move(s), ka);
        auto chunk = [ka](std::string& t) {
          if (!ka) return;  // (no chunks: the answer ends where the connection does)
          char h[24]; snprintf(h, sizeof h, "%zx\r\n", t.size());
          t.insert(0, h); t += "\r\n";
        };
        *more = [fill, chunk, ka](std::string& t) mutable {
          const bool go = fill(t);
          chunk(t);
          if (!go && ka) t += "0\r\n\r\n";
          return go;
        };
        chunk(s);
        return headString(200, "application/json", -1, ka, "") + s;
      });
      return;
    }
    // GET /api/search?path=/x&q=word[&exact=1][&sid=page]  files and folders in
    // /x and everything under it whose name contains word (* and ? also work),
    // or, with exact=1, is exactly word. Case is ignored.
    if (method == "GET" && reqPath == "/api/search" && q("progress") == "1") {  // answered here: no SD access
      drainBody();
      SearchState st;
      { std::lock_guard<std::mutex> lk(g_searchMu); auto it = g_searchGen.find(q("sid")); if (it != g_searchGen.end()) st = it->second; }
      respond(200, "application/json", std::string("{\"ok\":true,\"running\":") + (st.running ? "true" : "false") + ",\"folders\":" + std::to_string(st.folders) +
                                       ",\"found\":" + std::to_string(st.found) + "}");
      return;
    }
    if (method == "GET" && reqPath == "/api/search") {
      std::string path = vfs::resolve("/", q("path")), pat = q("q"), sid = q("sid");
      const bool exact = q("exact") == "1";
      uint64_t gen;
      {
        std::lock_guard<std::mutex> lk(g_searchMu);
        if (g_searchGen.size() > 64) g_searchGen.clear();
        SearchState& st = g_searchGen[sid];
        st = SearchState();
        st.gen = gen = ++g_searchNext;
        st.running = !pat.empty();
      }
      drainBody();
      // Sent in pieces, like a listing: one long answer needs one long free piece
      // of memory, which the plugin no longer has after a while.
      struct Search {
        std::string path, pat, sid, glob, want, stop;
        bool exact = false, first = true, ended = false;
        uint64_t gen = 0;
        size_t found = 0, folders = 0;
        std::chrono::steady_clock::time_point t0;
        std::deque<std::string> todo;        // folders still to look in
        std::string dir;                     // the one being read
        std::shared_ptr<vfs::Lister> l;
        std::vector<vfs::Entry> ents; size_t at = 0;
        bool stale() { std::lock_guard<std::mutex> lk(g_searchMu); auto it = g_searchGen.find(sid); return it == g_searchGen.end() || it->second.gen != gen; }
        // Progress for the page, and "not running" once this search ends, however it ends.
        void note(bool running) {
          std::lock_guard<std::mutex> lk(g_searchMu);
          auto it = g_searchGen.find(sid);
          if (it != g_searchGen.end() && it->second.gen == gen) { it->second.folders = folders; it->second.found = found; it->second.running = running; }
        }
        ~Search() { if (!ended) note(false); }
        bool late() { return std::chrono::steady_clock::now() - t0 > std::chrono::seconds(SEARCH_MAX_SECONDS); }
        // Adds results until s is long enough. false: that was the end.
        bool fill(std::string& s) {
          while (stop.empty()) {
            if (at < ents.size()) {
              if (s.size() > 12000) return true;
              const vfs::Entry& e = ents[at++];
              std::string full = dir == "/" ? "/" + e.name : dir + "/" + e.name;
              if (e.dir) todo.push_back(full);
              if (!(exact ? lower(e.name) == want : globMatch(glob.c_str(), e.name.c_str()))) continue;
              if (found == SEARCH_MAX_RESULTS) { stop = "results"; break; }
              found++;
              if (!first) s += ",";
              first = false;
              s += "{\"path\":" + jsonStr(full) + ",\"dir\":" + (e.dir ? "true" : "false") + ",\"size\":" + std::to_string(e.size) +
                   ",\"created\":" + std::to_string(e.created) + ",\"modified\":" + std::to_string(e.modified) + (vfs::readOnly(full) ? ",\"ro\":true" : "") + "}";
              continue;
            }
            heapGuard();
            if (stale()) { stop = "replaced"; break; }
            std::string err;
            if (l) {
              at = 0;
              if (l->next(ents, err)) continue;
              ents.clear(); l.reset();
              note(true);
            }
            if (todo.empty()) break;
            if (late()) { stop = "time"; break; }
            dir = std::move(todo.back()); todo.pop_back();
            l = vfs::openList(dir, err);  // a folder that can't be read is passed over
            if (l) folders++;
          }
          l.reset(); ended = true;
          note(false);
          logf("HTTP search for %s%s%s in %s: %zu found in %zu folder(s)%s", exact ? "\"" : "", pat.c_str(), exact ? "\"" : "", path.c_str(), found, folders,
               stop.empty() ? "" : stop == "time" ? " (stopped: time limit)" : stop == "results" ? " (stopped: result limit)" : " (stopped: a newer search)");
          s += "],\"folders\":" + std::to_string(folders) + (stop.empty() ? "" : ",\"stopped\":\"" + stop + "\"") + "}";
          return false;
        }
      };
      auto more = std::make_shared<Pump::Gen>();
      jobMore = more;
      async([path, pat, sid, exact, gen, more](bool ka) {
        if (pat.empty()) return jsonResponse(200, "{\"ok\":true,\"path\":" + jsonStr(path) + ",\"results\":[]}", ka);
        auto f = std::make_shared<Search>();
        f->path = f->dir = path; f->pat = pat; f->sid = sid; f->exact = exact; f->gen = gen;
        f->glob = "*" + pat + "*"; f->want = lower(pat);
        f->t0 = std::chrono::steady_clock::now();
        std::string err;
        f->l = vfs::openList(path, err);
        if (!f->l) return jsonResponse(404, "{\"ok\":false,\"error\":" + jsonStr(err) + (err.find(sysfs::NEEDS_APP) != std::string::npos ? ",\"needsApp\":true" : "") + "}", ka);
        f->folders = 1;
        std::string s = "{\"ok\":true,\"path\":" + jsonStr(path) + ",\"results\":[";
        if (!f->fill(s)) {
          if (f->stop == "replaced") return jsonResponse(409, "{\"ok\":false,\"error\":\"search replaced by a newer one\"}", ka);
          return jsonResponse(200, std::move(s), ka);
        }
        auto chunk = [ka](std::string& t) {
          if (!ka) return;  // (no chunks: the answer ends where the connection does)
          char h[24]; snprintf(h, sizeof h, "%zx\r\n", t.size());
          t.insert(0, h); t += "\r\n";
        };
        *more = [f, chunk, ka](std::string& t) {
          const bool go = f->fill(t);
          chunk(t);
          if (!go && ka) t += "0\r\n\r\n";
          return go;
        };
        chunk(s);
        return headString(200, "application/json", -1, ka, "") + s;
      });
      return;
    }
    // GET /api/check?dir=&names=  what in a selection the console won't let be
    // read (files it has open), asked before a transfer starts.
    if (method == "GET" && (reqPath == "/api/zip" || reqPath == "/api/check")) {
      const bool check = reqPath == "/api/check";
      std::string dir = vfs::resolve("/", q("dir"));
      std::vector<std::string> names;
      std::string all = q("names");
      for (size_t i = 0; i <= all.size();) {
        size_t e = all.find('\n', i); if (e == std::string::npos) e = all.size();
        if (e > i) names.push_back(all.substr(i, e - i));
        i = e + 1;
      }
      drainBody();
      // Walking the folders goes through the disk pool.
      async([dir, names, check](bool ka) {
        std::string err;
        if (names.empty()) return jsonResponse(400, "{\"ok\":false,\"error\":\"nothing selected\"}", ka);
        auto z = zipstream::build(dir, names, err);
        if (!z) return jsonResponse(404, "{\"ok\":false,\"error\":" + jsonStr(err) + "}", ka);
        std::string un = ",\"unreadable\":[";
        for (size_t i = 0; i < z->leftList.size(); i++)
          un += std::string(i ? "," : "") + "{\"path\":" + jsonStr(z->leftList[i].name) + ",\"why\":" + jsonStr(z->leftList[i].why) +
                (z->leftList[i].blocked ? ",\"blocked\":true" : "") + "}";
        un += "]";
        if (check)  // files that will transfer (the note doesn't count)
          return jsonResponse(200, "{\"ok\":true,\"files\":" + std::to_string(z->files - (z->left ? 1 : 0)) + un + "}", ka);
        std::string t = zipstream::remember(z);
        logf("HTTP zip of %d file(s), %d folder(s) in %s: %lld bytes%s", z->files, z->folders, dir.c_str(), (long long)z->total,
             z->left ? (", " + std::to_string(z->left) + " unreadable left out").c_str() : "");
        return jsonResponse(200, "{\"ok\":true,\"token\":\"" + t + "\",\"size\":" + std::to_string(z->total) + ",\"files\":" +
                                 std::to_string(z->files) + ",\"folders\":" + std::to_string(z->folders) + ",\"bytes\":" + std::to_string(z->bytes) + ",\"left\":" + std::to_string(z->left) + un + "}", ka);
      });
      return;
    }
    if ((method == "GET" || method == "HEAD") && reqPath.compare(0, 5, "/zip/") == 0) return zipDownload();
    if ((method == "GET" || method == "HEAD") && reqPath.compare(0, 4, "/dl/") == 0) return download(vfs::resolve("/", reqPath.substr(3)));
    if (method == "PUT" && reqPath.compare(0, 4, "/ul/") == 0) return upload(vfs::resolve("/", reqPath.substr(3)));
    if (method == "POST" && reqPath == "/api/create") {
      std::string path = vfs::resolve("/", q("path"));
      int64_t size = q("size").empty() ? 0 : atoll(q("size").c_str());
      drainBody();
      async([path, size](bool ka) {
        if (!vfs::mkdirs(vfs::parentOf(path))) {
          logf("ERROR: could not receive %s: its folder could not be created", path.c_str());
          return jsonResponse(500, "{\"ok\":false,\"error\":\"cannot create folder\"}", ka);
        }
        std::string err;
        auto f = vfs::openWrite(path, vfs::TRUNC_FORCE, size, err);
        if (!f) logf("ERROR: could not receive %s: %s", path.c_str(), err.c_str());
        if (!f) return jsonResponse(500, "{\"ok\":false,\"error\":" + jsonStr(err) + "}", ka);
        logf("HTTP create %s (%lld bytes)", path.c_str(), (long long)size);
        return jsonResponse(200, "{\"ok\":true}", ka);
      });
      return;
    }
    if (method == "POST" && reqPath == "/api/cancel") {
      drainBody();
      cancelAll("web/command");
      logf("cancel: answering");
      respond(200, "application/json", "{\"ok\":true}");
      return finishRequest();
    }
    if (method == "POST" && reqPath == "/api/queue") {
      drainBody();
      queueReport(q("queue"), q("end"));
      respond(200, "application/json", "{\"ok\":true}");
      return finishRequest();
    }
    if (method == "POST" && reqPath == "/api/copy") {
      std::string err;
      drainBody();
      auto j = opsCopy(vfs::resolve("/", q("from")), vfs::resolve("/", q("to")), err);
      if (!j) error(409, err);
      else respond(200, "application/json", "{\"ok\":true,\"job\":" + std::to_string(j->id) + "}");
      return finishRequest();
    }
    if (method == "POST" && reqPath == "/api/checksum") {  // SHA-256 of a file, as a job (see /api/jobs)
      std::string err;
      drainBody();
      auto j = opsChecksum(vfs::resolve("/", q("path")), err);
      if (!j) error(409, err);
      else respond(200, "application/json", "{\"ok\":true,\"job\":" + std::to_string(j->id) + "}");
      return finishRequest();
    }
    if (method == "GET" && reqPath == "/api/screen") {  // picture of the Switch screen (PNG, nothing saved)
#ifdef SW2_PLUGIN
      respond(404, "application/json", "{\"ok\":false,\"error\":\"the background plugin has no screen\"}");
      return finishRequest();
#endif
      async([](bool ka) {
        { std::lock_guard<std::mutex> lk(g_screen.mu); g_screen.want = true; g_screen.ready = false; g_screen.png.clear(); }
        for (int i = 0; i < 200; i++) {
          {
            std::lock_guard<std::mutex> lk(g_screen.mu);
            if (g_screen.ready) return headString(200, "image/png", (int64_t)g_screen.png.size(), ka, "") + g_screen.png;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return jsonResponse(503, "{\"ok\":false,\"error\":\"no frame\"}", ka);
      });
      return;
    }
    if (reqPath == "/api/jobs") {
      std::string s = "{\"ok\":true,\"jobs\":[";
      bool first = true;
      for (auto& j : opsJobs()) {
        if (!first) s += ",";
        first = false;
        static const char* st[] = {"queued", "running", "done", "failed"};
        s += "{\"id\":" + std::to_string(j->id) + ",\"from\":" + jsonStr(j->from) + ",\"to\":" + jsonStr(j->to) +
             ",\"total\":" + std::to_string(j->total.load()) + ",\"done\":" + std::to_string(j->done.load()) +
             ",\"state\":\"" + st[j->state.load()] + "\",\"error\":" + jsonStr(j->state == OpJob::FAILED ? j->error : "") +
             ",\"skipped\":" + std::to_string(j->skipped.load()) +
             (j->checksum ? ",\"checksum\":true,\"sha256\":" + jsonStr(j->state == OpJob::DONE ? j->sha256 : "") : std::string()) + "}";
      }
      respond(200, "application/json", s + "]}");
      return finishRequest();
    }
    if (method == "POST" && (reqPath == "/api/mkdir" || reqPath == "/api/delete" || reqPath == "/api/rename")) {
      std::string what = reqPath.substr(5);
      std::string path = vfs::resolve("/", q(what == "rename" ? "from" : "path"));
      std::string to = vfs::resolve("/", q("to"));
      bool rec = q("recursive") == "1";
      drainBody();
      async([what, path, to, rec](bool ka) {
        std::string err; bool ok;
        if (what == "mkdir") ok = vfs::mkdirs(path) || (err = vfs::readOnly(path) ? "read-only: the firmware, NAND and game card folders can't be changed" : "cannot create", false);
        else if (what == "rename") {
          // Never replace: moving onto an existing name fails.
          if (vfs::stat(to) != vfs::NONE) { err = "already exists: " + to; ok = false; }
          else if (to.compare(0, path.size() + 1, path + "/") == 0) { err = "cannot move a folder into itself"; ok = false; }
          else ok = vfs::rename(path, to, err);
        }
        else ok = vfs::stat(path) == vfs::DIR_ ? vfs::removeDir(path, rec, err) : vfs::removeFile(path, err);
        if (ok) logf("HTTP %s %s", what.c_str(), path.c_str());
        return ok ? jsonResponse(200, "{\"ok\":true}", ka) : jsonResponse(500, "{\"ok\":false,\"error\":" + jsonStr(err) + "}", ka);
      });
      return;
    }
    drainBody();
    error(404, "no such endpoint");
    finishRequest();
  }

  // Requests we do not read a body for: drop any Content-Length bytes.
  void drainBody() {
    int64_t len = atoll(header("content-length").c_str());
    if (len <= 0) return;
    if ((int64_t)in.size() >= len) in.erase(0, len);
    else { in.clear(); keepAlive = false; }
  }

  void download(const std::string& path) {
    std::string err;
    if (vfs::stat(path) != vfs::FILE_) {
      if (method == "GET") logf("ERROR: could not send %s: not found", path.c_str());  // (HEAD: a client asking whether it exists)
      error(404, "not found"); return finishRequest(); }
    auto f = vfs::openRead(path, err);
    if (!f) { logf("ERROR: could not send %s: %s", path.c_str(), err.c_str()); error(404, err); return finishRequest(); }
    int64_t size = vfs::size(f.get());
    int64_t from = 0, to = size - 1;
    bool ranged = false;
    std::string range = header("range");
    if (range.compare(0, 6, "bytes=") == 0 && range.find(',') == std::string::npos) {
      std::string r = range.substr(6);
      size_t d = r.find('-');
      if (d != std::string::npos) {
        std::string a = r.substr(0, d), b = r.substr(d + 1);
        if (a.empty()) { int64_t n = atoll(b.c_str()); from = size > n ? size - n : 0; }
        else { from = atoll(a.c_str()); if (!b.empty()) to = std::min<int64_t>(atoll(b.c_str()), size - 1); }
        ranged = true;
      }
    }
    if (ranged && (from >= size || from > to)) {
      respond(416, "application/json", "{\"ok\":false}", "Content-Range: bytes */" + std::to_string(size) + "\r\n");
      return finishRequest();
    }
    int64_t len = size == 0 ? 0 : to - from + 1;
    std::string extra;
    if (ranged) extra += "Content-Range: bytes " + std::to_string(from) + "-" + std::to_string(to) + "/" + std::to_string(size) + "\r\n";
    if (q("dl") == "1") extra += "Content-Disposition: attachment; filename=\"" + vfs::baseName(path) + "\"\r\n";
#ifdef SW2_ZSTD
    // z=1: the client takes the range compressed, in the blocks uploads use. The
    // answer says whether it is (X-SW2-Zstd). A client's level (zl) is not
    // followed: level 1 keeps up with the network and needs the least memory.
    if (q("z") == "1" && method == "GET" && len > 0 && keepAlive) {  // (keepAlive: the body is chunked)
      if (auto z = zstdPacker()) {
        respondHead(ranged ? 206 : 200, "application/octet-stream", -1, extra + "X-SW2-Zstd: 1\r\nX-SW2-Raw: " + std::to_string(len) + "\r\n");
        pump.sendZstd(std::move(z), f, from, len, transferAttach(path, false, size, via()));
        epoch = g_cancelEpoch;
        state = SENDING;
        queueTag(pump.stat, q("queue"));
        return;
      }
    }
#endif
    respondHead(ranged ? 206 : 200, "application/octet-stream", len, extra);
    if (method == "HEAD" || len == 0) return finishRequest();
    // One byte of a larger file: a client asking whether it can be read, not a transfer.
    pump.sendFile(f, from, len, len == 1 && size > 1 ? nullptr : transferAttach(path, false, size, via()));
    epoch = g_cancelEpoch;
    state = SENDING;
    queueTag(pump.stat, q("queue"));
  }

  // GET /zip/<token>/<name>: a zip prepared by /api/zip.
  void zipDownload() {
    std::string rest = reqPath.substr(5);
    size_t sl = rest.find('/');
    auto z = zipstream::find(rest.substr(0, sl));
    if (!z) { error(404, "this download has expired: start it again from the page"); return finishRequest(); }
    std::string name = sl == std::string::npos || sl + 1 >= rest.size() ? "transfer.zip" : rest.substr(sl + 1);
    std::string ascii, pct;
    static const char* hex = "0123456789ABCDEF";
    for (unsigned char c : name) {
      ascii += c >= 0x20 && c < 0x7f && c != '"' && c != '\\' ? (char)c : '_';
      if (isalnum(c) || strchr("-._~", c)) pct += (char)c; else { pct += '%'; pct += hex[c >> 4]; pct += hex[c & 15]; }
    }
    respondHead(200, "application/zip", z->total,
                "Content-Disposition: attachment; filename=\"" + ascii + "\"; filename*=UTF-8''" + pct + "\r\n");
    if (method == "HEAD") return finishRequest();
    logf("HTTP zip %s/%s: sending %lld bytes", z->base == "/" ? "" : z->base.c_str(), name.c_str(), (long long)z->total);
    pump.sendZip(std::make_shared<zipstream::Stream>(z),
                 transferAttach((z->base == "/" ? "/" : z->base + "/") + name, false, z->total, via()));
    epoch = g_cancelEpoch;
    state = SENDING;
    queueTag(pump.stat, q("queue"));
  }

  void upload(const std::string& path) {
    std::string cl = header("content-length");
    if (cl.empty()) { keepAlive = false; error(400, "Content-Length required"); return finishRequest(); }
    putLen = atoll(cl.c_str());
    putOff = q("offset").empty() ? 0 : atoll(q("offset").c_str());
    int64_t total = q("total").empty() ? -1 : atoll(q("total").c_str());
#ifdef SW2_ZSTD
    // z=1&raw=N: the body is compressed blocks (Pump::recvZstd) that become N bytes.
    const bool z = q("z") == "1";
    const int64_t wire = putLen;
    if (z) putLen = std::max<int64_t>(0, atoll(q("raw").c_str()));
#else
    const int64_t wire = putLen;
#endif
    if (vfs::stat(vfs::parentOf(path)) != vfs::DIR_ && !vfs::mkdirs(vfs::parentOf(path))) {
      logf("ERROR: could not receive %s: its folder could not be created", path.c_str());
      keepAlive = false; error(500, "no such folder"); return finishRequest();
    }
    std::string err;
    // A PUT without an offset and without create first behaves like a plain
    // upload (replaces the file); with an offset it writes in place.
    bool whole = q("offset").empty();
    auto f = vfs::openWrite(path, whole ? vfs::TRUNC_FORCE : vfs::TRUNC_NO, whole ? putLen : -1, err);
    if (!f) { logf("ERROR: could not receive %s: %s", path.c_str(), err.c_str()); keepAlive = false; error(500, err); return finishRequest(); }
    if (lower(header("expect")) == "100-continue") out += "HTTP/1.1 100 Continue\r\n\r\n";
    size_t pre = (size_t)std::min<int64_t>(std::min<int64_t>((int64_t)in.size(), wire), CHUNK);
#ifdef SW2_ZSTD
    if (z) pump.recvZstd(f, putOff, wire, putLen, transferAttach(path, true, total >= 0 ? total : (whole ? putLen : -1), via()), in.data(), pre);
    else
#endif
    pump.recvFile(f, putOff, putLen, transferAttach(path, true, total >= 0 ? total : (whole ? putLen : -1), via()), in.data(), pre);
    in.erase(0, pre);
    epoch = g_cancelEpoch;
    state = BODY_PUMP;
    queueTag(pump.stat, q("queue"));
  }
};

}  // namespace

Conn* makeHttpConn(int fd) { return new HttpConn(fd); }
