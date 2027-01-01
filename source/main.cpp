// SW2Transfer: multi-connection file transfer and file management server for the Switch 2
// (hbmenu under kaiHEN). HTTP (web page + sw2xfer client) on
// 6967; one file can be read or written by many connections at once.
#include <switch.h>
#include <kaihen.h>
#include <algorithm>
#include "updater.h"
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fstream>
#include <map>
#include <sstream>
#include <thread>
#include "gfx.h"
#include <png.h>
#include <math.h>
#include "net.h"
#include "ops.h"
#include "auth.h"

Asset g_webPage, g_clientScript, g_favicon, g_zstdWasm;
#include "buildid.h"
const char* g_appVersion = APP_VERSION;
// "1.4.3 (build 9dcfe17)": tells builds of the same version apart (app and plugin).
const char* g_buildLabel = APP_VERSION " (build " BUILD_ID ")";
Conn* makeHttpConn(int fd);
Conn* makeFtpConn(int fd);

#ifdef SW2_ZSTD_TEST
// The zstd test app (make ZSTD_TEST=1) sits beside the released app: its own
// folder and ports, and it never looks for, pauses, updates or installs the
// background plugin, or updates itself. It shares only the password.
#define APP_DIR "sdmc:/switch/sw2transfer-zstd"
#define APP_NOTE " zstd test"
#else
#define APP_DIR "sdmc:/switch/sw2transfer"
#define APP_NOTE ""
#endif
static const char* DATA_DIR = APP_DIR;

// Socket buffers. The service keeps one memory pool for all our sockets, sized
// sb_efficiency x (send max + receive max); every open socket takes part of it
// and when it runs out every socket on the console stalls (ftpd too). Tests on
// the Switch 2: 1 MB buffers are as fast as 4 MB (46 MB/s on one connection,
// 54 MB/s on 8), so small buffers with a high efficiency leave room for many
// connections. net.cpp also caps open connections at MAX_CONNECTIONS.
static std::string initSockets() {
  static const struct { u32 tx, rx, txMax, rxMax, eff; const char* name; } tries[] = {
    {0x40000, 0x40000, 0x100000, 0x100000, 32, "buffers up to 1 MB"},
    {0x20000, 0x20000, 0x80000, 0x80000, 32, "buffers up to 512 KB"},
  };
  for (auto& t : tries) {
    SocketInitConfig c = *socketGetDefaultInitConfig();
    c.tcp_tx_buf_size = t.tx; c.tcp_rx_buf_size = t.rx;
    c.tcp_tx_buf_max_size = t.txMax; c.tcp_rx_buf_max_size = t.rxMax;
    c.sb_efficiency = t.eff;
    c.num_bsd_sessions = 8;  // network threads each hold one while polling
    c.bsd_service_type = BsdServiceType_Auto;
    if (R_SUCCEEDED(socketInitialize(&c))) return t.name;
  }
  if (R_SUCCEEDED(socketInitializeDefault())) return "default buffers";
  return "";
}

static std::string ipString() {
  u32 ip = 0;
  if (R_FAILED(nifmGetCurrentIpAddress(&ip)) || !ip) return "";
  in_addr a; a.s_addr = ip;
  return inet_ntoa(a);
}

static std::string mbs(double bytesPerSec) {
  char b[32]; snprintf(b, sizeof b, "%.1f MB/s", bytesPerSec / 1048576.0); return b;
}
static std::string human(double n) {
  char b[32];
  if (n < 1024) snprintf(b, sizeof b, "%.0f B", n);
  else if (n < 1048576) snprintf(b, sizeof b, "%.1f KB", n / 1024);
  else if (n < 1073741824.0) snprintf(b, sizeof b, "%.1f MB", n / 1048576);
  else snprintf(b, sizeof b, "%.2f GB", n / 1073741824.0);
  return b;
}
static std::string timeLeft(double eta) {  // "4 min 10 s left", or "" when there is no estimate
  char b[48]; etaText(eta, b, sizeof b);
  return b[0] ? std::string(b) + " left" : "";
}

// ---------------------------------------------------------------- background plugin
// The kaiHEN plugin build of SW2Transfer (plugin/plugin_main.cpp) serves
// transfers from startup, also while games run. When this app opens, it asks
// the plugin to let it serve while it is open (/api/pause): only the app can
// open the NAND and the game card. The plugin serves again once the app has
// closed. While the plugin has transfers in progress it says no; then the app
// shows the plugin's activity (polled from 127.0.0.1:6967/api/status), passes
// on Password, Cancel all and Stop, and asks again when they have finished.
// The panel (A) installs, updates, stops and removes it.
//
// The plugin is two files: a small wrapper, the kaiHEN plugin that kaiHEN
// starts at boot, and the core, the server, which the wrapper loads and runs
// (plugin/wrapper_main.cpp). To start an updated core without a console
// restart, the app asks for a restart (PLUGIN_RESTART_FILE) and stops the
// core: the wrapper then loads the core file again. A new wrapper, or a
// plugin from before the wrapper, still takes a console restart.
static const char* PLUGIN_DIR = "sdmc:/kaihen/plugins";
static const char* PLUGIN_PATH = "sdmc:/kaihen/plugins/sw2transfer.nso";  // the wrapper
// kaiHEN 1.0.0 moves that file to a folder of its own when it starts, and
// starts it from there. Installing still writes PLUGIN_PATH, which every
// version takes: 1.0.0 then moves it over the one in the folder.
#define PLUGIN_FOLDER "sdmc:/kaihen/plugins/sw2transfer"
static const char* PLUGIN_FOLDER_PATH = PLUGIN_FOLDER "/sw2transfer.nso";
// Where a kaiHEN up to 20261201.1 packs the plugin each time it starts it (a
// newer one packs it in the plugin's folder, and may leave this one behind).
static const char* OLD_PACKAGES = "sdmc:/kaihen/plugin-packages";
static const char* OLD_PACKAGE = "sdmc:/kaihen/plugin-packages/sw2transfer.nsp";
// Every version writes this when it starts: a line for each plugin it found.
static const char* PLUGIN_STATUS = "sdmc:/kaihen/plugin-status.txt";
static const char* PLUGIN_BUNDLED = "romfs:/plugin/sw2transfer.nso";
static const char* CORE_DIR = "sdmc:/switch/sw2transfer/plugin";
static const char* CORE_PATH = "sdmc:/switch/sw2transfer/plugin/sw2transfer-core.nro";
static const char* CORE_BUNDLED = "romfs:/plugin/sw2transfer-core.nro";
static const char* PLUGIN_RESTART_FILE = "sdmc:/switch/sw2transfer/plugin-restart";
// The running core writes its build here, and that the wrapper runs it.
static const char* PLUGIN_RUNNING_FILE = "sdmc:/switch/sw2transfer/plugin-running.txt";
// The wrapper's boot guard: there when a run of the core did not get going
// (or stop) cleanly, and then the wrapper does not load it at boot. A new
// install clears it, to try again.
static const char* PLUGIN_GUARD_FILE = "sdmc:/switch/sw2transfer/plugin-guard";
// Which build the app installed (the plugin file itself is compressed, so its
// version cannot simply be read from it).
static const char* PLUGIN_RECORD = "sdmc:/switch/sw2transfer/plugin-installed.txt";

// One HTTP request to this console's port 6967. Returns the HTTP status, -1
// when nothing listens there (connection refused), or -2 on other failures.
static int localHttp(const char* method, const std::string& path, std::string& body, int timeoutMs = 2000) {
  body.clear();
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -2;
  timeval tv; tv.tv_sec = timeoutMs / 1000; tv.tv_usec = (timeoutMs % 1000) * 1000;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  sockaddr_in a{}; a.sin_family = AF_INET; a.sin_port = htons(6967); a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (connect(fd, (sockaddr*)&a, sizeof a) != 0) { int e = errno; close(fd); return e == ECONNREFUSED ? -1 : -2; }
  std::string req = std::string(method) + " " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
  for (size_t off = 0; off < req.size();) {
    ssize_t n = send(fd, req.data() + off, req.size() - off, 0);
    if (n <= 0) { close(fd); return -2; }
    off += n;
  }
  std::string in; char b[8192];
  for (;;) {
    ssize_t n = recv(fd, b, sizeof b, 0);
    if (n > 0) { in.append(b, n); if (in.size() > (4u << 20)) break; continue; }
    if (n == 0) break;
    close(fd); return -2;
  }
  close(fd);
  size_t sp = in.find(' '), he = in.find("\r\n\r\n");
  if (sp == std::string::npos || he == std::string::npos) return -2;
  body = in.substr(he + 4);
  return atoi(in.c_str() + sp + 1);
}

// What the plugin reports, refreshed by a poller thread. Every poll builds new
// rows (with the speed worked out from the previous poll), so the screen never
// reads a row the poller is changing.
struct PluginView {
  std::mutex mu;
  bool ok = false;     // the last poll was answered
  int refused = 0;     // polls in a row that found nothing listening
  std::string version, sockets;
  int ftpPort = 0;
  double uptime = 0, polledAt = 0;
  int64_t up = 0, down = 0;
  int conns = 0;
  std::map<uint64_t, TransferRef> rows;
  std::vector<TransferRef> active;
  QueueInfo queue;     // stays empty with a plugin from before it
  std::vector<std::string> logs;
};

static std::vector<std::string> splitTabs(const std::string& line, size_t n) {  // n fields; the last takes the rest
  std::vector<std::string> f;
  size_t p = 0;
  while (f.size() + 1 < n) {
    size_t t = line.find('\t', p);
    if (t == std::string::npos) break;
    f.push_back(line.substr(p, t - p)); p = t + 1;
  }
  f.push_back(line.substr(p));
  return f;
}

static void pollPlugin(PluginView& v) {
  std::string body;
  int code = localHttp("GET", "/api/status", body, 3000);
  double now = nowSec();
  std::lock_guard<std::mutex> lk(v.mu);
  if (code != 200) { v.ok = false; v.refused = code == -1 ? v.refused + 1 : 0; return; }
  double dt = v.polledAt > 0 ? now - v.polledAt : 0;
  v.ok = true; v.refused = 0; v.polledAt = now;
  std::map<uint64_t, TransferRef> rows;
  std::vector<TransferRef> active;
  QueueInfo queue;
  std::vector<std::string> logs;
  for (size_t p = 0; p < body.size();) {
    size_t e = body.find('\n', p);
    if (e == std::string::npos) e = body.size();
    std::string line = body.substr(p, e - p);
    p = e + 1;
    if (line.size() < 2) continue;
    if (line[0] == 'S') {
      // 9 fields; plugins from before FTP send 8 (no FTP port).
      auto f = splitTabs(line, 9);
      if (f.size() == 9 && f[7].find_first_not_of("0123456789") != std::string::npos) f = splitTabs(line, 8);
      if (f.size() < 8) continue;
      v.version = f[1]; v.up = atoll(f[3].c_str()); v.down = atoll(f[4].c_str());
      v.conns = atoi(f[5].c_str()); v.uptime = atof(f[6].c_str());
      v.ftpPort = f.size() == 9 ? atoi(f[7].c_str()) : 0;
      v.sockets = f.back();
    } else if (line[0] == 'T') {
      // 13 fields; plugins from before the via field send 12 (paths start with '/').
      auto f = splitTabs(line, 13);
      if (f.size() == 13 && !f[11].empty() && f[11][0] == '/') f = splitTabs(line, 12);
      if (f.size() < 12) continue;
      auto x = std::make_shared<Transfer>();
      x->id = strtoull(f[1].c_str(), nullptr, 10);
      x->upload = f[2] == "1"; x->copy = f[3] == "1"; x->cancelled = f[4] == "1";
      x->bytes = atoll(f[5].c_str()); x->total = atoll(f[6].c_str());
      x->conns = atoi(f[7].c_str()); x->peakConns = atoi(f[8].c_str());
      x->started = now - atof(f[9].c_str()); x->lastActive = now - atof(f[10].c_str());
      x->path = f.back();
      if (f.size() == 13 && f[11] != "-") x->via = f[11];
      auto prev = v.rows.find(x->id);
      if (prev != v.rows.end() && dt > 0) {
        double inst = (x->bytes - prev->second->bytes) / dt;
        x->uiSpeed = prev->second->uiSpeed == 0 ? inst : prev->second->uiSpeed * 0.5 + inst * 0.5;
        x->uiRate = prev->second->uiRate;
      }
      x->uiRate.add(now, (double)x->bytes, 8);
      x->uiLastBytes = x->bytes;
      rows[x->id] = x;
      active.push_back(x);
    } else if (line[0] == 'Q') {
      auto f = splitTabs(line, 15);
      if (f.size() < 15) continue;
      queue.id = strtoull(f[1].c_str(), nullptr, 10); queue.state = (QueueInfo::State)atoi(f[2].c_str());
      queue.receiving = f[3] == "1"; queue.sending = f[4] == "1"; queue.speed = atof(f[5].c_str());
      queue.done = atoll(f[6].c_str()); queue.total = atoll(f[7].c_str());
      queue.files = atoi(f[8].c_str()); queue.filesLeft = atoi(f[9].c_str());
      queue.filesDone = atoi(f[10].c_str()); queue.filesFailed = atoi(f[11].c_str());
      queue.eta = atof(f[12].c_str()); queue.seconds = atof(f[13].c_str()); queue.endedAgo = atof(f[14].c_str());
    } else if (line[0] == 'L') logs.push_back(line.substr(2));
  }
  v.queue = queue;
  v.rows.swap(rows); v.active.swap(active); v.logs.swap(logs);
}

static bool fileExists(const char* p) { struct stat st; return stat(p, &st) == 0; }
static std::string readWhole(const char* p) {
  std::ifstream f(p, std::ios::binary);
  std::stringstream ss; ss << f.rdbuf();
  return ss.str();
}
// Writes a file under a new name first, then swaps it in, so a half-written
// one is never there.
static bool writeAtomic(const char* path, const std::string& bytes) {
  std::string tmp = std::string(path) + ".new";
  FILE* f = fopen(tmp.c_str(), "wb");
  if (!f) return false;
  bool ok = fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
  ok = fclose(f) == 0 && ok;
  if (ok) { remove(path); ok = rename(tmp.c_str(), path) == 0; }
  if (!ok) remove(tmp.c_str());
  return ok;
}
// The same from the files on the SD card, for a kaiHEN between those two
// releases: the package it made last is the one in the folder. Without an old
// package, the older kaiHEN never started the plugin, so if it is in the status
// file, a newer one did.
static bool folderPackageIsNewer() {
  if (!fileExists(OLD_PACKAGES)) return true;
  struct stat old, now;
  if (stat(OLD_PACKAGE, &old) != 0) return ("\n" + readWhole(PLUGIN_STATUS)).find("\nsw2transfer:") != std::string::npos;
  return stat(PLUGIN_FOLDER "/sw2transfer.nsp", &now) == 0 && now.st_mtime > old.st_mtime;
}
static bool openHen(Service* hen) {
  Service ro{};
  if (R_FAILED(kaihenGetRoSession(&ro))) return false;
  Result rc = kaihenOpenHomebrewSession(&ro, hen);
  serviceClose(&ro);
  return R_SUCCEEDED(rc);
}
// Whether the running kaiHEN starts plugins from folders: 1.0.0 (HEN protocol
// 15) does. An older one ignores a folder that a newer one left behind.
static bool kaihenHasFolders() {
  static int protocol = -1;  // 0: HEN can't be asked
  if (protocol < 0) {
    protocol = 0;
    Service hen{};
    if (openHen(&hen)) {
      HenStatus st{};
      if (R_SUCCEEDED(henGetStatus(&hen, &st))) protocol = (int)st.protocol_version;
      serviceClose(&hen);
    }
    logf("kaiHEN: HEN protocol %d", protocol);
  }
  return protocol >= 15 || folderPackageIsNewer();
}
// kaiHEN 1.0.0 and later (and what is built from them) start one plugin while
// they run: HEN's commands 100 and 101 (kaihen/protocol.h), spelled out here so
// that the app builds with an older libkaihen too. An older HEN answers that it
// doesn't know the command; whether it does is asked, never guessed from a
// version.
struct HenActionRequest { char name[64]; u32 action; u32 reserved; };
struct HenActionStatus { u32 phase; u32 stage; Result result; u32 outcome; u64 process_id; };
static_assert(sizeof(HenActionRequest) == 72 && sizeof(HenActionStatus) == 24, "HEN's layout");
enum { HEN_RUN_PLUGIN_ACTION = 100, HEN_GET_PLUGIN_ACTION_STATUS = 101, HEN_ACTION_START = 1, HEN_PHASE_FINISHED = 3 };
static bool kaihenStartsPlugins() {
  static int can = -1;
  if (can < 0) {
    can = 0;
    Service hen{};
    if (openHen(&hen)) {
      HenActionStatus st{};
      Result rc = serviceDispatchOut(&hen, HEN_GET_PLUGIN_ACTION_STATUS, st);  // only reads
      can = R_SUCCEEDED(rc);
      serviceClose(&hen);
      logf("kaiHEN: %s", can ? "it can start a plugin while it runs" : "it starts plugins only when it starts");
    }
  }
  return can == 1;
}
// Has kaiHEN start the installed plugin now, and waits until its core has
// started (it waits for this app to close, as after any start with the app
// open). False with the reason: the plugin will then start with kaiHEN.
static bool startPluginNow(std::string& err) {
  Service hen{};
  if (!kaihenStartsPlugins() || !openHen(&hen)) { err = "this kaiHEN can't"; return false; }
  HenActionRequest req{};
  snprintf(req.name, sizeof req.name, "sw2transfer");
  req.action = HEN_ACTION_START;
  Result rc = 0;
  char code[48];
  for (int i = 0; i < 20; i++) {  // a plugin that was just stopped is still ending, or kaiHEN is busy: up to 10 s
    rc = serviceDispatchIn(&hen, HEN_RUN_PLUGIN_ACTION, req);
    if (R_SUCCEEDED(rc) || (rc != MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized) && rc != 0x95c)) break;
    svcSleepThread(500000000ULL);
  }
  if (rc == MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized)) {  // it runs already (kaiHEN started it a moment ago)
    serviceClose(&hen);
    for (int i = 0; i < 150; i++) {  // up to 15 s: it waits 10 s before it loads its core
      if (fileExists(PLUGIN_RUNNING_FILE)) return true;
      svcSleepThread(100000000ULL);
    }
    err = "kaiHEN says it runs, but it did not start in 15 seconds";
    return false;
  }
  if (R_FAILED(rc)) { serviceClose(&hen); snprintf(code, sizeof code, "kaiHEN answered 0x%x", rc); err = code; return false; }
  remove(PLUGIN_RUNNING_FILE);  // the core of the new one writes it when it has started
  HenActionStatus st{};
  for (int i = 0; i < 300; i++) {  // up to 30 s: kaiHEN waits for a game that is starting, then 5 s for the plugin
    svcSleepThread(100000000ULL);
    rc = serviceDispatchOut(&hen, HEN_GET_PLUGIN_ACTION_STATUS, st);
    if (R_FAILED(rc) || st.phase == HEN_PHASE_FINISHED) break;
  }
  serviceClose(&hen);
  if (R_FAILED(rc) || st.phase != HEN_PHASE_FINISHED || R_FAILED(st.result)) {
    snprintf(code, sizeof code, "kaiHEN answered 0x%x at step %u", R_FAILED(rc) ? rc : st.result, st.stage);
    err = st.phase != HEN_PHASE_FINISHED && R_SUCCEEDED(rc) ? "kaiHEN did not finish in 30 seconds" : code;
    return false;
  }
  logf("kaiHEN started the background plugin (outcome %u)", st.outcome);
  for (int i = 0; i < 300; i++) {  // up to 30 s: the plugin waits 10 s before it loads its core
    if (fileExists(PLUGIN_RUNNING_FILE)) return true;
    svcSleepThread(100000000ULL);
  }
  err = "the plugin did not start in 30 seconds";
  return false;
}
// The plugin file that kaiHEN will start next, or null when there is none. A
// new file in PLUGIN_PATH comes before the one in the folder.
static const char* installedPluginPath() {
  if (fileExists(PLUGIN_PATH)) return PLUGIN_PATH;
  return kaihenHasFolders() && fileExists(PLUGIN_FOLDER_PATH) ? PLUGIN_FOLDER_PATH : nullptr;
}
static std::string installedPluginBytes() {
  const char* p = installedPluginPath();
  return p ? readWhole(p) : "";
}
// A different copy in PLUGIN_PATH would replace an up-to-date one in the folder
// the next time kaiHEN starts: drops it.
static bool dropOtherWrapper(const std::string& wrapper) {
  if (wrapper.empty() || !fileExists(PLUGIN_PATH) || !kaihenHasFolders()) return false;
  if (readWhole(PLUGIN_FOLDER_PATH) != wrapper || readWhole(PLUGIN_PATH) == wrapper) return false;
  return remove(PLUGIN_PATH) == 0;
}
// Deletes the plugin from both places, with what kaiHEN keeps in the folder.
static bool removePluginFiles() {
  for (const char* p : {PLUGIN_PATH, PLUGIN_FOLDER_PATH})
    if (remove(p) != 0 && fileExists(p)) return false;
  for (const char* p : {PLUGIN_FOLDER "/sw2transfer.nsp", PLUGIN_FOLDER "/toolbox.json", PLUGIN_FOLDER "/flags/manual.flag", OLD_PACKAGE}) remove(p);
  rmdir(PLUGIN_FOLDER "/flags");
  rmdir(PLUGIN_FOLDER);  // (stays when the user keeps other files in it)
  return true;
}
// Copies the plugin carried by this app to the SD card: the core first, then
// the wrapper (only when it changed: a running wrapper keeps the one it
// started with until the console restarts).
static bool installPlugin(const std::string& wrapper, const std::string& core, std::string& err) {
  if (wrapper.empty() || core.empty()) { err = "this app has no plugin inside"; return false; }
  mkdir(CORE_DIR, 0777);
  if (!writeAtomic(CORE_PATH, core)) { err = "writing the plugin failed (/switch/sw2transfer/plugin)"; return false; }
  mkdir("sdmc:/kaihen", 0777);
  mkdir(PLUGIN_DIR, 0777);
  if (installedPluginBytes() != wrapper && !writeAtomic(PLUGIN_PATH, wrapper)) { err = "writing the plugin failed (/kaihen/plugins)"; return false; }
  if (FILE* r = fopen(PLUGIN_RECORD, "w")) { fputs(g_buildLabel, r); fclose(r); }  // the bundled plugin is this app's build
  remove(PLUGIN_GUARD_FILE);
  return true;
}
// What the running core wrote: its build, and whether the wrapper runs it.
static void readRunning(std::string& label, bool& wrapper) {
  std::string s = readWhole(PLUGIN_RUNNING_FILE);
  size_t nl = s.find('\n');
  label = s.substr(0, nl);
  wrapper = nl != std::string::npos && s.find("wrapper", nl) != std::string::npos;
}
// Asks the plugin to let this app serve while it is open, and waits until it
// has let go of the port. 1: done; 0: it has transfers in progress (ask again
// later); -1: it can't (an older plugin) or didn't.
static int pausePlugin() {
  std::string b;
  int code = localHttp("POST", "/api/pause", b, 3000);
  if (code == 409) return 0;
  if (code != 200) return -1;
  for (int i = 0; i < 50; i++) {  // up to 5 s
    if (localHttp("GET", "/api/info", b, 500) == -1) return 1;
    svcSleepThread(100000000ULL);
  }
  return -1;
}
// Stops the plugin while it waits for this app to close: it watches for this
// file (it has no port open to ask).
static const char* PLUGIN_STOP_FILE = "sdmc:/switch/sw2transfer/plugin-stop";
static bool stopPausedPlugin(std::string& err) {
  FILE* f = fopen(PLUGIN_STOP_FILE, "w");
  if (!f) { err = "cannot write the request"; return false; }
  fclose(f);
  struct stat st;
  for (int i = 0; i < 40; i++) {  // up to 4 s; it looks every 0.5 s
    svcSleepThread(100000000ULL);
    if (stat(PLUGIN_STOP_FILE, &st) != 0) return true;
  }
  remove(PLUGIN_STOP_FILE);
  err = "the plugin did not answer";
  return false;
}
// Asks the running plugin to stop and waits until it no longer answers.
static bool stopPlugin(std::string& err) {
  std::string b;
  int code = localHttp("POST", "/api/stop", b, 3000);
  if (code != 200) { err = code < 0 ? "the plugin did not answer" : "the plugin refused (" + std::to_string(code) + ")"; return false; }
  for (int i = 0; i < 100; i++) {  // up to 10 s: it cancels transfers in progress first
    if (localHttp("GET", "/api/info", b, 1000) == -1) return true;
    svcSleepThread(100000000ULL);
  }
  err = "the plugin is still answering";
  return false;
}

static std::string ago(double sec) {
  char b[48];
  if (sec < 90) snprintf(b, sizeof b, "%.0f s", sec);
  else if (sec < 5400) snprintf(b, sizeof b, "%.0f min", sec / 60);
  else if (sec < 172800) snprintf(b, sizeof b, "%.1f h", sec / 3600);
  else snprintf(b, sizeof b, "%.0f days", sec / 86400);
  return b;
}

// ---------------------------------------------------------------- touch
// On-screen buttons: each frame registers the buttons it draws; a tap (finger
// down and up without moving much) on one acts as a press of its key, so the
// key handling below serves buttons and touch alike.
struct TouchBtn { float x, y, w, h; u64 key; };
static std::vector<TouchBtn> g_btns, g_btnsPrev;  // this frame's; last frame's (what a tap hits)
// The D-pad moves a focus over the buttons that can be pressed (the main row,
// or the open panel's, or a confirmation's) and A presses the focused one. A
// button is focused when its key is this (0: none drawn focused).
static u64 g_focusCode = 0;
// The "yes" button of a confirmation, and the Updates panel's app buttons:
// keys no controller sends.
static const u64 KEY_CONFIRM = 1ULL << 60, KEY_APP_UPDATE = 1ULL << 59, KEY_APP_CHECK = 1ULL << 58;
static float g_touchX = -1, g_touchY = -1;         // finger now, in UI units (-1: none)

// Button layout: [pad] (badge with the key) [gap] label [pad]. gfx::text centres
// its text in a line box 1.25 x size tall, so that is what gets centred.
static const float BTN_PAD = 18, BTN_GAP = 12;
static float badgeSize(float size) { return roundf(size * 1.25f * UI_SCALE) / UI_SCALE; }
// A badge is round for one key; a longer key ("+/B") gets a pill as wide as its text.
static float badgeWidth(const std::string& key, float size) {
  float d = badgeSize(size);
  if (key.size() <= 1) return d;
  return roundf(std::max(d, gfx::textWidth(key, size * 0.8f, gfx::BOLD) + d * 0.7f) * UI_SCALE) / UI_SCALE;
}
static float buttonWidth(const std::string& key, const std::string& label, float size) {
  return BTN_PAD + (key.empty() ? 0 : badgeWidth(key, size) + BTN_GAP) + gfx::textWidth(label, size) + BTN_PAD;
}
// Draws a button (round badge with the key, then the label) and registers it.
static void touchButton(float x, float y, float w, float h, const std::string& key, const std::string& label, u64 code, float size = 17,
                        bool centred = false) {
  using gfx::rgb;
  // Whole screen pixels, and the outline drawn as a filled shape: a thin
  // border at a fractional position can fall between pixels and vanish on one
  // side (as SW2PS2's R icon did).
  auto snap = [](float v) { return roundf(v * UI_SCALE) / UI_SCALE; };
  float x2 = snap(x + w), y2 = snap(y + h);
  x = snap(x); y = snap(y); w = x2 - x; h = y2 - y;
  bool pressed = g_touchX >= x && g_touchX < x + w && g_touchY >= y && g_touchY < y + h;
  bool focused = g_focusCode != 0 && code == g_focusCode;
  const float b = (focused ? 4 : 2) / UI_SCALE;  // 2 screen pixels; a thicker blue outline when focused
  gfx::rect(x, y, w, h, pressed || focused ? rgb(0x4fa3ff) : rgb(0x3a3f4a), 12);
  gfx::rect(x + b, y + b, w - 2 * b, h - 2 * b, pressed || focused ? rgb(0x2f3440) : rgb(0x1a1d23), 12 - b);
  float cx = x + BTN_PAD;
  if (centred) cx = snap(x + (w - (buttonWidth(key, label, size) - 2 * BTN_PAD)) / 2);  // badge and label in the middle
  if (!key.empty()) {
    float d = badgeSize(size), by = snap(y + (h - d) / 2), ks = size * 0.8f;
    const float rb = 2 / UI_SCALE, bw = badgeWidth(key, size);  // the badge ring stays thin when the button is focused
    // a blue ring (drawn filled, like the outline) with the key in blue
    gfx::rect(cx, by, bw, d, rgb(0x4fa3ff), d / 2);
    gfx::rect(cx + rb, by + rb, bw - 2 * rb, d - 2 * rb, pressed || focused ? rgb(0x2f3440) : rgb(0x1a1d23), d / 2 - rb);
    gfx::textCenter(key, cx + bw / 2, by + d / 2, ks, rgb(0x4fa3ff), gfx::BOLD);
    cx += bw + BTN_GAP;
  }
  gfx::textMid(label, cx, y + h / 2, size, rgb(0xe8eaee));
  g_btns.push_back({x, y, w, h, code});
}

// Turns the touch screen into key presses on the buttons of the last frame.
// Its coordinates are taken as 1280x720 until one beyond that is seen (the
// Switch 2 screen may report 1920x1080); the bottom row of buttons is beyond
// it either way. The first taps are logged to check this.
struct TouchReader {
  bool down = false, moved = false, wide = false;
  float sx = 0, sy = 0, lx = 0, ly = 0;
  u32 rawX = 0, rawY = 0;
  int logged = 0;
  u64 poll() {
    HidTouchScreenState st{};
    if (hidGetTouchScreenStates(&st, 1) && st.count > 0) {
      rawX = st.touches[0].x; rawY = st.touches[0].y;
      if (rawX > 1280 || rawY > 720) wide = true;
      float ux = rawX * (float)gfx::UI_W / (wide ? 1920.f : 1280.f), uy = rawY * (float)gfx::UI_H / (wide ? 1080.f : 720.f);
      if (!down) { down = true; moved = false; sx = ux; sy = uy; }
      if (fabsf(ux - sx) > 40 || fabsf(uy - sy) > 40) moved = true;
      lx = ux; ly = uy; g_touchX = ux; g_touchY = uy;
      return 0;
    }
    if (!down) return 0;
    down = false; g_touchX = g_touchY = -1;
    if (logged < 10) { logged++; logf("touch: tap at raw %u,%u -> UI %.0f,%.0f (%s)", rawX, rawY, lx, ly, wide ? "1920x1080" : "1280x720"); }
    if (moved) return 0;
    for (auto& b : g_btnsPrev)
      if (lx >= b.x && lx < b.x + b.w && ly >= b.y && ly < b.y + b.h) return b.key;
    return 0;
  }
};

// Help screen (Y): how to use the web page and the command-line client.
static void drawHelp(const std::string& host, int port) {
  using gfx::rgb;
  const auto TEXT = rgb(0xe8eaee), MUTED = rgb(0x9aa1ad), TITLE = rgb(0x4fa3ff), CODE = rgb(0x8fc8ff);
  const float M = 40;
  gfx::rect(0, 0, gfx::UI_W, gfx::UI_H, rgb(0x111317, 0.97f));
  gfx::rect(M - 16, 20, gfx::UI_W - 2 * (M - 16), gfx::UI_H - 40, rgb(0x1a1d23), 14, 1, rgb(0x2a2e36));
  std::string url = "http://" + host + ":" + std::to_string(port);
  struct L { int kind; std::string s; };  // 0 heading, 1 text, 2 code, 3 gap
  const std::string B = "\xE2\x80\xA2  ";
  std::vector<L> lines = {
    {0, "Web browser (no install)"},
    {1, B + "On a computer or phone on the same network, open " + url + " (the fastest way, with the command line below)"},
    {1, B + "Click a folder to open it; uploads go into the folder you are in. Upload files, Upload folder, or drag them onto the page."},
    {1, B + "Click a file to show its buttons; the box ticks it. Download saves one file as itself; anything more comes as one zip. View shows a file without downloading it. Checksum shows its SHA-256 checksum."},
    {1, B + "Cancel transfers (on the web page or here) or the cancel command stops every transfer and copy. Unfinished files are deleted."},
    {1, B + "Password: choose Password here to set, change or remove it. Browsers, FTP and the command line then ask for it."},
    {1, B + "FTP: use any FTP client (FileZilla, Cyberduck, WinSCP...) with server " + host + ", port 6700 and passive mode. If you set a password, use it here too; you don't need a user name."},
    {1, B + "Background plugin (in Updates here): lets you transfer files from the moment your console starts, even while you play, without opening this app. It updates by itself when you open this app."},
    {1, B + "Updates: the app checks for a new version when it starts and offers it. Choose Updates here to update it, or the background plugin."},
    {1, B + "To leave this app, press +/B on the main screen."},
    {3, ""},
    {0, "Terminal (Mac, Windows or Linux, with Python 3)"},
    {1, "Download sw2xfer.py from " + url + "/sw2xfer.py or https://github.com/rodpad/SW2Transfer, then start every command with this."},
    {2, "python3 sw2xfer.py --host " + host},
    {1, "Then add one command and its paths, for example upload /SourceFileOrFolder /DestinationPath. With several sources, the last path is where they go."},
  };
  float y = 44;
  gfx::text("Help", M + 8, y, 30, TITLE, gfx::BOLD);
  y += 56;
  const float X = M + 24, WIDTH = gfx::UI_W - 2 * M - 30;
  for (auto& l : lines) {
    if (l.kind == 0) { gfx::text(l.s, M + 8, y, 22, TEXT, gfx::BOLD); y += 34; }
    else if (l.kind == 1) { gfx::text(gfx::ellipsize(l.s, WIDTH, 17), X, y, 17, MUTED); y += 28; }
    else if (l.kind == 2) { gfx::text(l.s, X, y, 18, CODE, gfx::MONO); y += 28; }
    else y += 10;
  }
  // Every command (left) and option (right) of sw2xfer.py, with what it does.
  struct Item { const char* name; const char* what; };
  const Item cmds[] = {
    {"upload", "Send files or folders to the Switch."},
    {"download", "Copy files or folders from the Switch to your computer."},
    {"ls", "List what's in a folder on the Switch."},
    {"mkdir", "Make a new folder on the Switch."},
    {"rm", "Delete a file. Add -r to delete a folder."},
    {"mv", "Move or rename a file or folder."},
    {"checksum", "Show a file's SHA-256 checksum, worked out on the Switch."},
    {"cancel", "Stop every transfer and copy, from any device."},
    {"info", "Show the Switch's name, version and free space."},
    {"logout", "Forget the password saved on this computer."},
    {"bench", "Test how fast transfers are on your network."},
  };
  const Item opts[] = {
    {"--host <switch-ip>", "The Switch's address, shown on its screen. Always needed."},
    {"--port 6967", "Use this if the Switch uses a different web port."},
    {"-n, --connections 8", "Choose how many connections to use at once."},
    {"--chunk 2M", "Choose how big each piece of a large file is."},
    {"--overwrite-existing", "Replace files that are already there, without asking."},
    {"--skip-existing", "Keep files that are already there, without asking."},
    {"--zip", "With download, get everything as one zip file."},
    {"-r, --recursive", "With rm, delete a folder and everything in it."},
    {"--size 256M", "With bench, choose the size of the test file."},
    {"--levels 1,4,8", "With bench, choose which connection counts to test."},
  };
  const float half = (WIDTH - 32) / 2, OX = X + half + 32, ROW = 22;
  y += 4;
  gfx::text("Commands (you need one)", X, y, 17, TEXT, gfx::BOLD);
  gfx::text("Options (you only need --host)", OX, y, 17, TEXT, gfx::BOLD);
  y += 28;
  for (int i = 0; i < 10; i++) {
    gfx::text(cmds[i].name, X, y + i * ROW, 16, CODE, gfx::MONO);
    gfx::text(gfx::ellipsize(cmds[i].what, half - 110, 16), X + 110, y + i * ROW, 16, MUTED);
    gfx::text(opts[i].name, OX, y + i * ROW, 16, CODE, gfx::MONO);
    gfx::text(gfx::ellipsize(opts[i].what, half - 220, 16), OX + 220, y + i * ROW, 16, MUTED);
  }
  float bw = buttonWidth("B", "Close", 24);
  touchButton(gfx::UI_W - M - bw, gfx::UI_H - 96, bw, 62, "B", "Close", HidNpadButton_B, 24);
}

// A confirmation over everything: the question, then what it means, and two
// buttons (no, the focus at first, then yes). B is no too.
static void drawConfirm(const std::string& text, const std::string& yes, const std::string& no) {
  using gfx::rgb;
  const auto TEXT = rgb(0xe8eaee), MUTED = rgb(0xc4c9d2);
  std::string first = text, rest;
  size_t q = text.find("? ");
  if (q != std::string::npos) { first = text.substr(0, q + 1); rest = text.substr(q + 2); }
  const float W = 900, PX = (gfx::UI_W - W) / 2, WRAP = W - 80;
  std::vector<std::string> lines;  // the rest, word-wrapped
  { std::string line, word;
    for (const char* p = rest.c_str();; p++) {
      if (*p && *p != ' ') { word += *p; continue; }
      std::string next = line.empty() ? word : line + " " + word;
      if (!line.empty() && gfx::textWidth(next, 20) > WRAP) { lines.push_back(line); line = word; }
      else line = next;
      word.clear();
      if (!*p) break;
    }
    if (!line.empty()) lines.push_back(line); }
  const float H = 40 + 40 + lines.size() * 32 + 30 + 62 + 36, PY = (gfx::UI_H - H) / 2;
  gfx::rect(0, 0, gfx::UI_W, gfx::UI_H, rgb(0x000000, 0.6f));
  gfx::rect(PX, PY, W, H, rgb(0x1a1d23), 16, 1, rgb(0x4fa3ff));
  float y = PY + 36;
  gfx::text(gfx::ellipsize(first, WRAP, 24, gfx::BOLD), PX + 40, y, 24, TEXT, gfx::BOLD);
  y += 44;
  for (auto& l : lines) { gfx::text(l, PX + 40, y, 20, MUTED); y += 32; }
  y += 30;
  float bn = buttonWidth("B", no, 22), by = buttonWidth("", yes, 22), bw = std::max(bn, by);
  float x = PX + W - 40 - 2 * bw - 16;
  touchButton(x, y, bw, 62, "B", no, HidNpadButton_B, 22, true);
  touchButton(x + bw + 16, y, bw, 62, "", yes, KEY_CONFIRM, 22, true);
}

// Background plugin panel (Plugin on the main screen).
struct PluginPanel {
  bool running = false, installed = false, upToDate = false, stoppedHere = false;
  bool paused = false;  // running, but waiting while this app serves
  bool updateWaiting = false;  // running an older build than the one on the SD card
  bool runningWrapper = false;  // the running plugin is the wrapper: it can start an update without a console restart
  bool restartFailed = false;   // a restart in place failed: only a console restart starts it now
  bool starting = false;        // kaiHEN is starting it now
  bool canStart = false;        // this kaiHEN can start it while it runs, and nothing holds it back
  bool startFailed = false;     // that was tried and failed: only a kaiHEN restart starts it now
  bool heldBack = false;        // skipped after a start or stop that didn't finish: off until it is installed again
  // Set once the user has picked something that only a kaiHEN restart moves
  // on from (Remove, an Add or Update that starts at the next restart, or a
  // restart in place that failed): the panel then shows this and only Close,
  // for the rest of this app session.
  std::string waitKaihen;
  std::string version, sockets;  // of the running plugin
  std::string installedVersion;  // what the app recorded when it installed it ("" unknown)
  double uptime = 0;
  updater::Status app;  // this app's own update (the top of the panel)
};
static void drawPluginPanel(const PluginPanel& st) {
  const bool live = st.paused && st.runningWrapper;  // the running plugin can start an update in place
  // A plugin with the wrapper updates by itself when this app opens (see "on opening").
  const bool autoUpdates = st.installed && st.runningWrapper && !st.restartFailed && (st.running || st.paused);
  using gfx::rgb;
  const auto MUTED = rgb(0x9aa1ad), ACCENT = rgb(0xff3b4f), GREEN = rgb(0x5bd17a), BLUE = rgb(0x4fa3ff);
  const float M = 40, X = M + 24, WRAP = gfx::UI_W - 2 * M - 60;
  gfx::rect(0, 0, gfx::UI_W, gfx::UI_H, rgb(0x111317, 0.97f));
  gfx::rect(M - 16, 20, gfx::UI_W - 2 * (M - 16), gfx::UI_H - 40, rgb(0x1a1d23), 14, 1, rgb(0x2a2e36));
  float y = 44;
  gfx::text("Updates", M + 8, y, 30, BLUE, gfx::BOLD);
  y += 56;
  const auto TEXT = rgb(0xe8eaee);
  // This app
  gfx::text("SW2Transfer app", M + 8, y, 22, TEXT, gfx::BOLD);
  y += 36;
  {
    const auto& a = st.app;
    std::string line; gfx::Color c = MUTED;
    char pct[16]; snprintf(pct, sizeof pct, "%d%%", (int)(a.progress * 100));
    switch (a.state) {
      case updater::IDLE: case updater::CHECKING: line = "Version " APP_VERSION ". Checking for updates\xE2\x80\xA6"; break;
      case updater::UP_TO_DATE: line = "Version " APP_VERSION ". Up to date."; c = GREEN; break;
      case updater::AVAILABLE: line = "Version " APP_VERSION ". Version " + a.latest + " is available."; c = ACCENT; break;
      case updater::CHECK_FAILED: line = "Version " APP_VERSION ". Couldn't check for updates (" + a.error + ")."; break;
      case updater::DOWNLOADING: line = "Downloading version " + a.latest + "\xE2\x80\xA6 " + pct; c = BLUE; break;
      case updater::READY: line = "SW2Transfer has updated to v" + a.latest + ". Close and open the app to start using it."; c = GREEN; break;
      case updater::DOWNLOAD_FAILED: line = "Couldn't update to version " + a.latest + " (" + a.error + "). Nothing was changed."; c = ACCENT; break;
    }
    gfx::text(gfx::ellipsize(line, WRAP, 20), X, y, 20, c);
    y += 40;
  }
  gfx::text("Background plugin", M + 8, y, 22, TEXT, gfx::BOLD);
  y += 36;
  const char* about[] = {
    "With the background plugin, you can transfer files from the moment your console starts, even while you play, "
    "without opening this app. It uses the same address and the same password as this app.",
  };
  auto wrapped = [&](const std::string& para, gfx::Color c) {  // word-wrapped to the panel
    std::string line, word;
    auto flush = [&]() { gfx::text(line, X, y, 20, c); y += 32; line.clear(); };
    for (const char* p = para.c_str();; p++) {
      if (*p && *p != ' ') { word += *p; continue; }
      std::string next = line.empty() ? word : line + " " + word;
      if (!line.empty() && gfx::textWidth(next, 20) > WRAP) { flush(); line = word; }
      else line = next;
      word.clear();
      if (!*p) break;
    }
    if (!line.empty()) flush();
  };
  for (auto para : about) { wrapped(para, MUTED); y += 10; }
  y += 20;
  std::string state; gfx::Color col = MUTED;
  // Only whether it runs: while this app is open the plugin waits for it, and that is still running.
  if (st.running || st.paused) { state = "Running"; col = GREEN; }
  else if (st.installed && st.starting) { state = "Starting"; col = BLUE; }
  else if (st.installed && st.heldBack) { state = "Turned off"; col = ACCENT; }
  else if (st.installed && st.canStart && !st.startFailed) { state = "Not running"; col = st.stoppedHere ? ACCENT : BLUE; }
  else if (st.installed && st.stoppedHere) { state = "Not running. It will start when you restart kaiHEN."; col = ACCENT; }
  else if (st.installed) { state = "Not running. It will start when you restart kaiHEN."; col = BLUE; }
  else state = "Not installed";
  gfx::text(state, X, y, 26, col, gfx::BOLD);
  y += 42;
  if (st.running) {
    std::string d = "Version: " + (st.version.empty() ? std::string("unknown") : st.version) + "  \xC2\xB7  running for " + ago(st.uptime) +
                    (st.sockets.empty() ? "" : "  \xC2\xB7  sockets: " + st.sockets);
    gfx::text(gfx::ellipsize(d, WRAP, 20), X, y, 20, MUTED); y += 32;
  } else if (st.installed) {
    gfx::text("Version: " + (st.installedVersion.empty() ? std::string("unknown (installed by an older SW2Transfer)") : st.installedVersion), X, y, 20, MUTED); y += 32;
  }
  if (!st.waitKaihen.empty()) {  // nothing to choose until kaiHEN restarts: say what happens then
    wrapped(st.waitKaihen, BLUE);
  } else {
  if (st.installed && st.heldBack && !st.running && !st.paused && !st.starting) {
    wrapped(st.upToDate ? "The plugin didn't start properly last time, so it has been turned off. To turn it back on, uninstall it and install it again."
                        : "The plugin didn't start properly last time, so it has been turned off. Updating it will turn it back on.", ACCENT);
  }
  if (st.restartFailed) {
    wrapped("The plugin didn't start again. Restart kaiHEN to start it.", ACCENT);
  }
  if (autoUpdates && (!st.upToDate || st.updateWaiting)) {
    wrapped(std::string("An update is ready (") + g_buildLabel + "). It will install by itself once your transfers have finished.", BLUE);
  } else if (st.installed && !st.upToDate) {
    wrapped(std::string("An update is available (") + g_buildLabel + "). Choose Update plugin below to install it.", ACCENT);
  } else if (st.updateWaiting) {
    wrapped(std::string("An update is ready (") + g_buildLabel + (live && !st.restartFailed ? "). Choose Start using the update below."
              : st.running && st.runningWrapper ? "). You can start using it here once your transfers have finished."
              : (st.running || st.paused) && !st.runningWrapper && !st.restartFailed
                  // From a plugin from before the wrapper: it can't switch to the update itself, once.
                  ? "). Restart kaiHEN once to start using it. After that, you'll be able to update from here without restarting."
                  : "). Restart kaiHEN to start using it."), ACCENT);
  }
  }
  y += 12;
  struct A { const char* key; std::string what; bool show; };
  // Installed, up to date and not running, on a kaiHEN that can start it now.
  const bool startable = st.installed && st.upToDate && !st.running && !st.paused && st.canStart && !st.startFailed;
  const bool appCan = st.app.state == updater::AVAILABLE || st.app.state == updater::DOWNLOAD_FAILED;
  A acts[] = {  // a list the D-pad moves through: no keys shown but B on Close
    {"", "Update SW2Transfer to v" + st.app.latest, appCan},
    {"", "Check for app updates again", st.app.state == updater::CHECK_FAILED},
    {"", !st.installed ? "Install plugin" : !st.upToDate ? "Update plugin" : startable ? "Start plugin" : "Start using the update",
     st.waitKaihen.empty() && !autoUpdates && !st.starting && (!st.installed || !st.upToDate || startable || (live && !st.restartFailed && st.updateWaiting))},
    {"", "Uninstall plugin", st.waitKaihen.empty() && !st.starting && (st.installed || st.running || st.paused)},
    {"B", "Close", true},
  };
  // The keys the main loop acts on for each (app update, app check, A install/update/start, Y remove, B close).
  const u64 codes[] = {KEY_APP_UPDATE, KEY_APP_CHECK, HidNpadButton_A, HidNpadButton_Y, HidNpadButton_B};
  float bw = 0;  // one width for all, a tidy list
  for (auto& a : acts) if (a.show) bw = std::max(bw, buttonWidth(a.key, a.what, 24));
  for (int i = 0; i < 5; i++) {
    auto& a = acts[i];
    if (!a.show) continue;
    touchButton(X, y, bw, 62, a.key, a.what, codes[i], 24);
    y += 70;
  }
}

// The app icon for the title bar: decoded from romfs, shrunk on the CPU by
// area averaging to exactly px x px screen pixels (the GPU path samples
// nearest), with rounded corners.
static gfx::Image* loadIcon(int px, float radius) {
  png_image img; memset(&img, 0, sizeof img); img.version = PNG_IMAGE_VERSION;
  if (!png_image_begin_read_from_file(&img, "romfs:/web/favicon.png")) return nullptr;
  img.format = PNG_FORMAT_RGBA;
  std::vector<uint8_t> src(PNG_IMAGE_SIZE(img));
  if (!png_image_finish_read(&img, NULL, src.data(), 0, NULL)) return nullptr;
  int sw = img.width, sh = img.height;
  std::vector<uint32_t> out((size_t)px * px);
  for (int y = 0; y < px; y++)
    for (int x = 0; x < px; x++) {
      int x0 = x * sw / px, x1 = std::max(x0 + 1, (x + 1) * sw / px);
      int y0 = y * sh / px, y1 = std::max(y0 + 1, (y + 1) * sh / px);
      double acc[4] = {0, 0, 0, 0}; int n = 0;
      for (int sy = y0; sy < y1; sy++)
        for (int sx = x0; sx < x1; sx++, n++)
          for (int c = 0; c < 4; c++) acc[c] += src[((size_t)sy * sw + sx) * 4 + c];
      // rounded corner: distance from the corner circle's centre, 1 px soft edge
      float cx = std::min(std::max(x + 0.5f, radius), px - radius), cy = std::min(std::max(y + 0.5f, radius), px - radius);
      float d = sqrtf((x + 0.5f - cx) * (x + 0.5f - cx) + (y + 0.5f - cy) * (y + 0.5f - cy));
      float cover = std::min(1.0f, std::max(0.0f, radius - d + 0.5f));
      uint32_t r = (uint32_t)(acc[0] / n), g = (uint32_t)(acc[1] / n), b = (uint32_t)(acc[2] / n), a = (uint32_t)(acc[3] / n * cover);
      out[(size_t)y * px + x] = r | (g << 8) | (b << 16) | (a << 24);
    }
  gfx::Image* im = gfx::imageCreate(px, px);
  gfx::imageUpload(im, out.data());
  return im;
}

// System keyboard in password mode. Returns 1 with text, 0 if cancelled,
// -1 if the keyboard could not be opened (err set).
static int askPassword(const char* header, const char* sub, std::string& out, std::string& err) {
  SwkbdConfig kbd;
  Result rc = swkbdCreate(&kbd, 0);
  if (R_FAILED(rc)) { char b[64]; snprintf(b, sizeof b, "keyboard unavailable (0x%x)", rc); err = b; return -1; }
  swkbdConfigMakePresetPassword(&kbd);
  swkbdConfigSetHeaderText(&kbd, header);
  swkbdConfigSetSubText(&kbd, sub);
  swkbdConfigSetGuideText(&kbd, "Password");
  swkbdConfigSetStringLenMin(&kbd, 0);
  swkbdConfigSetStringLenMax(&kbd, 64);
  char buf[512] = {0};
  rc = swkbdShow(&kbd, buf, sizeof buf);
  swkbdClose(&kbd);
  if (R_FAILED(rc)) return 0;  // B / cancelled
  out = buf;
  return 1;
}

int main(int argc, char** argv) {
  romfsInit();
  // This app's own file (for an update to replace on exit).
  const std::string appPath = argc > 0 && argv[0] && strncmp(argv[0], "sdmc:/", 6) == 0 ? argv[0] : "sdmc:/switch/sw2transfer/sw2transfer.nro";
  mkdir(DATA_DIR, 0777);
  rotateLog(APP_DIR "/log.txt", APP_DIR "/log-previous.txt");  // (the last run's, kept)
  setLogFile(APP_DIR "/log.txt");
  logf("SW2Transfer %s", g_buildLabel);
  // Each start-up step is logged before it runs, so a start that goes back to
  // the homebrew menu shows in log-previous.txt where it stopped.
  logf("start: network status");
  Result nrc = nifmInitialize(NifmServiceType_User);
  if (R_FAILED(nrc)) logf("start: network status unavailable (0x%x)", nrc);
  logf("start: sockets");
  std::string sockMode = initSockets();
  logf("sockets: %s", sockMode.empty() ? "FAILED" : sockMode.c_str());
  g_sockMode = sockMode;
  // The built-in files, read once and kept for as long as the app runs.
  auto asset = [](const char* path) {
    std::ifstream w(path, std::ios::binary); std::stringstream ss; ss << w.rdbuf();
    auto* s = new std::string(ss.str());
    return Asset{s->data(), s->size()};
  };
  g_webPage = asset("romfs:/web/index.html");
  g_favicon = asset("romfs:/web/favicon.png");
  g_zstdWasm = asset("romfs:/web/zstd.wasm.gz");
  g_clientScript = asset("romfs:/web/sw2xfer.py");
  logf("start: files and password");
  vfs::init("");
  auth::init("sdmc:/switch/sw2transfer/settings.json");
  logf("password: %s", auth::enabled() ? "on" : "off");

  ServerConfig cfg;
#ifdef SW2_ZSTD_TEST
  cfg.httpPort = 6977; cfg.ftpPort = 6710;
#endif
  std::string err;
  bool serving = false;
  auto startServer = [&]() {
    err.clear();
    serving = !sockMode.empty() && serverStart(cfg, makeHttpConn, err, makeFtpConn);
    if (!serving && err.empty()) err = "socket service unavailable";
    if (serving) logf("serving: HTTP %d", cfg.httpPort);
    else logf("cannot start: %s", err.c_str());
  };
  // Is the background plugin already serving? Then show it instead.
  PluginView view;
  std::atomic<bool> pluginMode{false};
#ifndef SW2_ZSTD_TEST
  if (!sockMode.empty()) {
    logf("start: asking for the background plugin");
    std::string b;
    int code = localHttp("GET", "/api/info", b, 1500);
    // Just restarted after updating itself: the background plugin is still
    // waking from the old app's session, so give it a few seconds to answer
    // (then this app can hand over and update it).
    bool afterUpdate = false;
    for (int i = 1; i < argc; i++) if (argv[i] && strcmp(argv[i], "--after-update") == 0) afterUpdate = true;
    for (int i = 0; afterUpdate && code == -1 && i < 20; i++) {
      if (i == 0) logf("start: after an update, waiting for the background plugin");
      svcSleepThread(250000000ULL);
      code = localHttp("GET", "/api/info", b, 1500);
    }
    pluginMode = code == 200 && b.find("\"background\":true") != std::string::npos;
    if (!pluginMode) logf("start: %s", code == -1 ? "no background plugin" : code == -2 ? "port 6967 open but not answering (a stuck plugin?)"
                                                    : ("port 6967 answered " + std::to_string(code) + ", not as the plugin").c_str());
  }
#endif
  bool pluginPaused = false;  // the plugin waits while this app serves
  int pauseAnswer = -1;       // 0: the plugin was busy, ask again
  auto takeOver = [&]() {     // serve here while the app is open
    pauseAnswer = pausePlugin();
    if (pauseAnswer != 1) { logf(pauseAnswer == 0 ? "the background plugin has transfers in progress: showing its activity until they finish"
                                                  : "the background plugin can't pause (an older version?): showing its activity"); return false; }
    startServer();
    pluginMode = false;
    pluginPaused = true;
    { std::lock_guard<std::mutex> lk(view.mu); view.refused = 0; }
    logf("serving here while the app is open; the background plugin waits");
    return true;
  };
  if (pluginMode) { pollPlugin(view); takeOver(); }  // (its version, for the panel)
  if (pluginMode) { logf("the background plugin is running: showing its activity"); pollPlugin(view); }
  else if (!serving) startServer();
  double lastPauseAsk = nowSec();
  double guardSeen = nowSec(); bool guardRechecked = false;  // (see the main loop)
#ifdef SW2_ZSTD_TEST
  const std::string bundledPlugin, bundledCore;
#else
  const std::string bundledPlugin = readWhole(PLUGIN_BUNDLED), bundledCore = readWhole(CORE_BUNDLED);
#endif
  if (dropOtherWrapper(bundledPlugin)) logf("removed another version of the plugin from /kaihen/plugins");
  PluginPanel panel;
  auto refreshPanel = [&]() {
    panel.installed = installedPluginPath() != nullptr;
    panel.upToDate = panel.installed && installedPluginBytes() == bundledPlugin && readWhole(CORE_PATH) == bundledCore;
    std::string label;
    readRunning(label, panel.runningWrapper);
    panel.runningWrapper = panel.runningWrapper && (pluginMode || pluginPaused);
    if (panel.runningWrapper && !label.empty()) { std::lock_guard<std::mutex> lk(view.mu); view.version = label; }
    panel.installedVersion = panel.installed ? readWhole(PLUGIN_RECORD) : "";
    if (panel.upToDate) panel.installedVersion = g_buildLabel;
    // (A plugin that was skipped after a failed start stays off until it is installed or updated again.)
    panel.heldBack = !pluginMode && !pluginPaused && !panel.starting && fileExists(PLUGIN_GUARD_FILE);
    panel.canStart = kaihenStartsPlugins() && !panel.heldBack;
  };
#ifndef SW2_ZSTD_TEST
  refreshPanel();
  updater::checkAsync(3);  // on the poller thread, once the screen is up: never holds up the app
#endif

  // The console stays awake (and the screen bright) during transfers only.
  bool keepsAwake = false;
  auto keepAwake = [&](bool on) {
    if (on == keepsAwake) return;
    keepsAwake = on;
    if (!on) appletReportUserIsActive();  // the time to auto-sleep counts from here, not from the last button press
    appletSetAutoSleepDisabled(on);
    appletSetMediaPlaybackState(on);
  };

  logf("start: screen");
  if (!gfx::init(err)) { logf("gfx: %s", err.c_str()); if (serving) serverStop(); socketExit(); romfsExit(); return 1; }
  std::atomic<bool> pollQuit{false};
  std::thread poller([&] {
    while (!pollQuit) {
      if (pluginMode) pollPlugin(view);
      updater::work();  // the app update check and download, when asked for
      for (int i = 0; i < 5 && !pollQuit; i++) svcSleepThread(100000000ULL);
    }
  });
  padConfigureInput(1, HidNpadStyleSet_NpadStandard);
  PadState pad; padInitializeDefault(&pad);
  hidInitializeTouchScreen();
  logf("start: done");
  TouchReader touch;
  // 40 UI units = 50 screen pixels (UI_SCALE 1.25)
  const float ICON = 40;
  gfx::Image* icon = loadIcon((int)(ICON * UI_SCALE + 0.5f), 8 * UI_SCALE);

  using gfx::rgb;
  const auto BG = rgb(0x111317), PANEL = rgb(0x1a1d23), LINE = rgb(0x2a2e36), TEXT = rgb(0xe8eaee), MUTED = rgb(0x9aa1ad);
  const auto ACCENT = rgb(0xff3b4f), UP = rgb(0x4fa3ff), DOWN = rgb(0x5bd17a), BARBG = rgb(0x2a2e36);

  enum { HIST = 120 };  // half-second samples = 60 s
  std::vector<double> histUp(HIST, 0), histDown(HIST, 0);
  int64_t lastUp = 0, lastDown = 0; double lastSample = nowSec(), lastReap = nowSec();
  double speedUp = 0, speedDown = 0;
  bool graphLive = false;
  std::string ip = ipString(); double ipCheck = nowSec();

  bool showHelp = false;
  std::string toast; bool toastBad = false; double toastUntil = 0;  // short message after setting a password
  // An open confirmation (0 none): what it does when its yes is chosen.
  enum { C_NONE, C_ADD, C_REMOVE, C_CANCEL_ALL, C_APP_PROMPT, C_APP_UPDATE, C_APP_READY };
  bool appPromptAsked = false, appRestart = false, appReadyShown = false, quitNow = false;
  updater::State appLastState = updater::IDLE;
  int confirmKind = C_NONE;
  std::string confirmText, confirmYes, confirmNo;
  // Where the focus is on each screen (0: the first button).
  u64 mainFocus = 0, panelFocus = 0, helpFocus = 0, confirmFocus = 0;
  // Cancel is chosen first, unless yesFirst (the startup update question).
  auto ask = [&](int kind, const std::string& text, const std::string& yes, const std::string& no = "Cancel", bool yesFirst = false) {
    confirmKind = kind; confirmText = text; confirmYes = yes; confirmNo = no; confirmFocus = yesFirst ? KEY_CONFIRM : HidNpadButton_B;
  };
  bool showPanel = false;
  bool autoUpdateTried = false;  // once per app session: see "on opening" below
  int pendingStop = 0;     // 1 stop, 2 stop and uninstall: done on the frame after "Stopping..." is shown
  bool pendingRestart = false;  // have the wrapper start the core file again, the same way
  int pendingStart = 0;         // have kaiHEN start the plugin, the same way (1 after an install, 2 after an update, 3 Start plugin)
  int lastMode = -1;       // 1 showing the plugin, 0 serving here (to reset the speed sample on a change)
  auto say = [&](const std::string& msg, bool bad, double secs = 5) { toast = msg; toastBad = bad; toastUntil = nowSec() + secs; };
  while (appletMainLoop()) {
    padUpdate(&pad);
    g_btnsPrev.swap(g_btns); g_btns.clear();
    // Only + (exit) and B (back) act straight from the controller; the rest
    // goes through the focused button: the D-pad (or a stick) moves the focus
    // and A presses it. A tap presses the button tapped.
    u64 padDown = padGetButtonsDown(&pad);
    u64 down = (padDown & (HidNpadButton_Plus | HidNpadButton_B)) | touch.poll();
    {
      u64& focus = confirmKind ? confirmFocus : showPanel ? panelFocus : showHelp ? helpFocus : mainFocus;
      int n = (int)g_btnsPrev.size(), at = -1;
      for (int i = 0; i < n; i++) if (g_btnsPrev[i].key == focus) at = i;
      if (at < 0 && n > 0) { at = 0; focus = g_btnsPrev[0].key; }
      if (at >= 0) {
        if (padDown & (HidNpadButton_AnyLeft | HidNpadButton_AnyUp)) at = std::max(0, at - 1);
        if (padDown & (HidNpadButton_AnyRight | HidNpadButton_AnyDown)) at = std::min(n - 1, at + 1);
        focus = g_btnsPrev[at].key;
        if (padDown & HidNpadButton_A) down |= focus;
      }
    }
    if (down & HidNpadButton_Plus) break;
    if (pendingStop) {  // stop (and maybe remove) the plugin; serve from here after
      bool del = pendingStop == 2;
      pendingStop = 0;
      std::string e;
      bool ok = true, wasRunning = pluginMode;
      if (wasRunning) {
        ok = stopPlugin(e);
        if (ok) { pluginMode = false; panel.stoppedHere = true; logf("background plugin stopped from the Switch"); startServer(); }
      } else if (pluginPaused) {
        ok = stopPausedPlugin(e);
        if (ok) { pluginPaused = false; panel.stoppedHere = true; logf("background plugin stopped from the Switch"); }
      } else if (del) {  // one this app didn't see (it was still starting when the app opened) waits for the port: it stops too
        std::string unseen;
        if (stopPausedPlugin(unseen)) logf("background plugin stopped from the Switch (it was waiting unseen)");
      }
      if (ok && del && !removePluginFiles()) { ok = false; e = "could not delete it"; }
      if (ok && del) { remove(PLUGIN_RECORD); remove(CORE_PATH); remove(PLUGIN_RUNNING_FILE); remove(PLUGIN_GUARD_FILE); }
      if (ok && del) { panel.stoppedHere = false; logf("background plugin removed"); }
      refreshPanel();
      // After an uninstall the plugin has ended and Install stays on offer (a new one
      // starts at once where kaiHEN can start it, otherwise when kaiHEN restarts).
      if (ok && !del) panel.waitKaihen = "Stopped. It will start again when you restart kaiHEN.";
      if (!ok) say(std::string(del ? "Couldn't uninstall the plugin: " : "Couldn't stop the plugin: ") + e, true, 6);
      else if (del) say("Background plugin uninstalled. To transfer files, keep SW2Transfer open.", false, 7);
      else say("Background plugin stopped. To transfer files, keep SW2Transfer open.", false, 7);
    }
    if (pendingStart) {  // kaiHEN starts the plugin; it waits while this app is open
      const int kind = pendingStart;  // 1 just installed, 2 just updated, 3 Start plugin
      pendingStart = 0;
      std::string e;
      const bool started = startPluginNow(e);
      panel.starting = false;
      if (started) {
        std::string label; bool wrapper = false;
        readRunning(label, wrapper);
        pluginPaused = true;
        panel.stoppedHere = false;
        { std::lock_guard<std::mutex> lk(view.mu); view.version = label; view.refused = 0; }
        logf("background plugin started by kaiHEN: %s", label.c_str());
        say(kind == 1 ? "The background plugin is installed and running."
            : kind == 2 ? "The background plugin has updated and is running." : "The background plugin is running.", false, 7);
        refreshPanel();
      } else {
        logf("background plugin: kaiHEN did not start it: %s", e.c_str());
        refreshPanel();
        panel.startFailed = true;
        if (panel.heldBack) {  // a restart won't start it either: the panel says how to turn it back on
          say("The background plugin didn't start properly, so it has been turned off. Choose Updates to turn it back on.", true, 8);
        } else {
          panel.waitKaihen = kind == 1 ? "Installed. It will start the next time you restart kaiHEN."
                           : kind == 2 ? "Updated. The update will start the next time you restart kaiHEN."
                                       : "The plugin didn't start. It will start when you restart kaiHEN.";
          say(kind == 1 ? "Background plugin installed. It will start when you restart kaiHEN."
              : kind == 2 ? "Background plugin updated. It will start when you restart kaiHEN."
                          : "The background plugin didn't start. Restart kaiHEN to start it.", kind == 3, 7);
        }
      }
    }
    if (pendingRestart) {  // the core stops (it cleans up), and the wrapper loads the core file again
      pendingRestart = false;
      std::string e;
      remove(PLUGIN_RUNNING_FILE);  // the new core writes it again
      bool ok = writeAtomic(PLUGIN_RESTART_FILE, "restart\n");
      if (!ok) e = "cannot write the request";
      if (ok) ok = stopPausedPlugin(e);  // (only while paused: see the panel's A)
      bool back = false;
      if (ok) {
        for (int i = 0; i < 150 && !back; i++) {  // up to 15 s
          svcSleepThread(100000000ULL);
          back = fileExists(PLUGIN_RUNNING_FILE);
        }
      }
      std::string label; bool wrapper = false;
      readRunning(label, wrapper);
      if (back) {
        logf("background plugin restarted in place: %s", label.c_str());
        { std::lock_guard<std::mutex> lk(view.mu); view.version = label; view.refused = 0; }
        say(label == g_buildLabel ? "The background plugin has updated to v" APP_VERSION "."
                                  : "The background plugin is running, but not the latest version. Restart kaiHEN.", label != g_buildLabel, 7);
      } else {
        remove(PLUGIN_RESTART_FILE);
        pluginPaused = false;
        panel.stoppedHere = true;
        logf("background plugin restart in place failed: %s", ok ? "it did not start again in 15 s" : e.c_str());
        // A kaiHEN that starts plugins while it runs can start it again (it refuses while
        // the old one still runs), unless the plugin is held back after a failed start.
        if (fileExists(PLUGIN_GUARD_FILE)) {  // a restart won't start it either: the panel says how to turn it back on
          say("The background plugin didn't start again, so it has been turned off. Choose Updates to turn it back on.", true, 8);
        } else if (kaihenStartsPlugins()) {
          say("The background plugin didn't start again (" + (ok ? std::string("no answer in 15 seconds") : e) + "). Choose Start plugin in Updates to start it.", true, 8);
        } else {
          panel.restartFailed = true;
          panel.waitKaihen = "The plugin didn't start again. It will start when you restart kaiHEN.";
          say("The background plugin didn't start again (" + (ok ? std::string("no answer in 15 seconds") : e) + "). Restart kaiHEN to start it.", true, 8);
        }
      }
      refreshPanel();
    }
    // Updates opens the panel; inside it the focused action runs and B closes it
    // (this press is used up, so opening never installs).
    bool confirmedAdd = false;  // the add or update was confirmed: the panel's A below does it
    if (confirmKind) {  // nothing else reacts while a confirmation is open
      if (down & HidNpadButton_B) {
        if (confirmKind == C_APP_PROMPT) { updater::declinePrompt(); logf("update: not now (not asked again until the app changes)"); }
        confirmKind = C_NONE;
      } else if (down & KEY_CONFIRM) {
        int k = confirmKind;
        confirmKind = C_NONE;
        if (k == C_APP_PROMPT || k == C_APP_UPDATE) { logf("update: downloading"); updater::downloadAsync(); }
        else if (k == C_APP_READY) { appRestart = true; quitNow = true; }
        else if (k == C_ADD) confirmedAdd = true;
        else if (k == C_REMOVE) { pendingStop = 2; say("Uninstalling the background plugin\xE2\x80\xA6", false, 30); }
        else if (k == C_CANCEL_ALL) {
          if (pluginMode) { std::string b; localHttp("POST", "/api/cancel", b); }
          else cancelAll("Switch");
        }
      }
      down = confirmedAdd ? HidNpadButton_A : 0;
    }
    if (quitNow) break;
#ifdef SW2_ZSTD_TEST
    if (!showHelp && !confirmKind) down &= ~(u64)HidNpadButton_A;  // no Updates screen in the test app
#endif
    if ((down & HidNpadButton_A) && !showHelp && !showPanel) { showPanel = true; panelFocus = 0; refreshPanel(); down = 0; }
    if (showPanel) {  // the panel has the buttons
      if (down & HidNpadButton_B) showPanel = false;
      const bool live = pluginPaused && panel.runningWrapper && !panel.restartFailed;  // as drawPluginPanel offers it
      if (down & KEY_APP_CHECK) updater::checkAsync();
      if (down & KEY_APP_UPDATE)
        ask(C_APP_UPDATE, "Update SW2Transfer to v" + panel.app.latest + "?", "Update", "Cancel", true);
      if (!panel.waitKaihen.empty()) down &= ~(u64)(HidNpadButton_A | HidNpadButton_Y);  // only Close until kaiHEN restarts
      // An add or update that can't start now (it waits for a kaiHEN restart) is confirmed first.
      const bool startsNowOrLater = live || (pluginMode && panel.runningWrapper && !panel.restartFailed);
      if ((down & HidNpadButton_A) && (!panel.installed || !panel.upToDate) && !startsNowOrLater && !confirmedAdd) {
        if (!panel.installed && !pluginMode && !pluginPaused && kaihenStartsPlugins())
          ask(C_ADD, "Install the background plugin? It will start as soon as it is installed.", "Install plugin");
        else if (panel.installed && !pluginMode && !pluginPaused && kaihenStartsPlugins())
          ask(C_ADD, "Update the background plugin? It will start as soon as it is updated.", "Update plugin");
        else if (!panel.installed) ask(C_ADD, "Install the background plugin? It will start the next time you restart kaiHEN.", "Install plugin");
        else if ((pluginMode || pluginPaused) && !panel.runningWrapper && !panel.restartFailed)
          ask(C_ADD, "Update the background plugin? You'll need to restart kaiHEN once to start using the update. After that, you'll be able to update from here without restarting.", "Update plugin");
        else ask(C_ADD, "Update the background plugin? The update will start the next time you restart kaiHEN.", "Update plugin");
        down &= ~(u64)HidNpadButton_A;
      }
      if ((down & HidNpadButton_A) && (!panel.installed || !panel.upToDate)) {
        std::string e;
        bool was = panel.installed, running = pluginMode || pluginPaused;
        if (installPlugin(bundledPlugin, bundledCore, e)) {
          logf(was ? "background plugin updated" : "background plugin added");
          if (live) { pendingRestart = true; say("Updating the background plugin\xE2\x80\xA6", false, 30); }
          else if (pluginMode && panel.runningWrapper && !panel.restartFailed)
            say("Background plugin updated. You can start using it here once your transfers have finished.", false, 8);
          else if (!running && kaihenStartsPlugins()) { pendingStart = was ? 2 : 1; panel.starting = true; say("Starting the background plugin\xE2\x80\xA6", false, 70); }
          else {
            panel.waitKaihen = !was ? "Installed. It will start the next time you restart kaiHEN."
                             : running && !panel.runningWrapper && !panel.restartFailed
                                 // From a plugin from before the wrapper: one restart, then updates start from here.
                                 ? "Updated. Restart kaiHEN once to start using the update. After that, you'll be able to update from here without restarting."
                                 : "Updated. The update will start the next time you restart kaiHEN.";
            say(was ? (running ? (panel.runningWrapper || panel.restartFailed
                                         ? "Background plugin updated. Restart kaiHEN to start using it."
                                         // From a plugin from before the wrapper: one restart, then updates start from here.
                                         : "Background plugin updated. Restart kaiHEN once to start using it.")
                                  : "Background plugin updated. It will start when you restart kaiHEN.")
                       : "Background plugin installed. It will start when you restart kaiHEN.", false, 7);
          }
        } else say(std::string(was ? "Couldn't update the plugin: " : "Couldn't install the plugin: ") + e, true, 6);
        refreshPanel();
      } else if ((down & HidNpadButton_A) && live && panel.updateWaiting) {
        pendingRestart = true;
        say("Starting the update\xE2\x80\xA6", false, 30);
      } else if ((down & HidNpadButton_A) && panel.installed && panel.upToDate && !pluginMode && !pluginPaused &&
                 panel.canStart && !panel.startFailed && !panel.starting) {  // Start plugin
        pendingStart = 3; panel.starting = true;
        say("Starting the background plugin\xE2\x80\xA6", false, 70);
      }
      if ((down & HidNpadButton_Y) && (panel.installed || pluginMode || pluginPaused))
        ask(C_REMOVE, kaihenStartsPlugins() ? "Uninstall the background plugin? Any transfers in progress will be cancelled."
                                            : "Uninstall the background plugin? Any transfers in progress will be cancelled. If you install it again, you'll need to restart kaiHEN to start it.", "Uninstall plugin");
      down = 0;
    }
    // A plugin that was just starting or stopping when the panel was last read looks
    // turned off for a moment: look once more.
    if (panel.heldBack && !guardRechecked && nowSec() - guardSeen > 3) { guardRechecked = true; refreshPanel(); }
    if (!panel.heldBack) { guardRechecked = false; guardSeen = nowSec(); }
    if (pluginMode && pauseAnswer == 0 && nowSec() - lastPauseAsk > 3) {  // its transfers may have finished
      lastPauseAsk = nowSec();
      bool idle;
      { std::lock_guard<std::mutex> lk(view.mu); idle = view.ok && view.active.empty(); }
      if (idle) takeOver();  // quietly: whether the app or the plugin serves is not the user's concern
    }
    if (pluginMode) {  // the plugin went away (stopped elsewhere, or failed): serve from here
      int refused;
      { std::lock_guard<std::mutex> lk(view.mu); refused = view.refused; }
      if (refused >= 3) {
        pluginMode = false;
        logf("the background plugin stopped answering");
        startServer();
        say(serving ? "The background plugin stopped running. You can still transfer files while this app is open." : "The background plugin stopped running", !serving, 6);
      }
    }
    if ((down & HidNpadButton_Minus) && !showHelp) {
      // Set, change or remove the password with the system keyboard.
      bool had = auth::enabled();
      std::string pw, again, kerr;
      int r = askPassword(had ? "Change the password" : "Set a password",
                          had ? "Leave blank to remove the password." : "Browsers and the command line will ask for it.", pw, kerr);
      if (r < 0) { toast = "Couldn't set a password: " + kerr; toastBad = true; }
      else if (r > 0 && pw.empty()) {
        if (had) {
          bool ok = auth::setPassword(""); toast = ok ? "Password removed" : "Could not save the setting"; toastBad = !ok;
          if (ok) logf("password removed");
          if (ok && pluginMode) { std::string b; localHttp("POST", "/api/reload", b); }
        }
      } else if (r > 0) {
        int r2 = askPassword("Type the password again", "To make sure it is right.", again, kerr);
        if (r2 > 0 && again == pw) {
          bool ok = auth::setPassword(pw);
          toast = ok ? "Password set" : "Could not save the password"; toastBad = !ok;
          if (ok) logf("password set");
          if (ok && pluginMode) { std::string b; localHttp("POST", "/api/reload", b); }
        } else if (r2 > 0) { toast = "The passwords didn't match, so nothing changed"; toastBad = true; }
      }
      if (!toast.empty()) toastUntil = nowSec() + 4;
    }
    if (down & HidNpadButton_Y) showHelp = !showHelp;
    // B on the main screen exits like +; over Help (or a panel or prompt, handled above) it goes back.
    if ((down & HidNpadButton_B) && !showHelp && !showPanel && !confirmKind) break;
    if (down & HidNpadButton_B) showHelp = false;
    if ((down & HidNpadButton_X) && !showHelp)
      ask(C_CANCEL_ALL, "Cancel all transfers? Every transfer and copy will stop, and unfinished files will be deleted.", "Cancel transfers", "Keep them");
    double t = nowSec();
    // What to show: the plugin's numbers, or this app's own server.
    std::vector<TransferRef> active;
    QueueInfo queue;
    int64_t totUp, totDown;
    int conns;
    std::vector<std::string> logs;
    std::string plVersion, plSockets;
    double plUptime = 0;
    int ftpPort = g_ftpPort;
    bool plAnswering = true;
    bool viaPlugin = pluginMode;
    if (viaPlugin) {
      std::lock_guard<std::mutex> lk(view.mu);
      active = view.active; queue = view.queue; totUp = view.up; totDown = view.down; conns = view.conns; logs = view.logs;
      plVersion = view.version; plSockets = view.sockets; plUptime = view.uptime + (view.polledAt > 0 ? t - view.polledAt : 0);
      plAnswering = view.polledAt > 0 && t - view.polledAt < 4;
      ftpPort = view.ftpPort;
    } else {
      active = transfersActive(8.0); queue = queueInfo(); totUp = g_bytesUp; totDown = g_bytesDown; conns = g_connections; logs = recentLog(12);
    }
    // (The list keeps a finished transfer for 8 seconds, which covers the
    // gaps between files.)
    keepAwake((plAnswering && !active.empty()) || updater::status().state == updater::DOWNLOADING);
    if ((int)viaPlugin != lastMode) { lastMode = viaPlugin; lastUp = totUp; lastDown = totDown; lastSample = t; }
    panel.running = viaPlugin; panel.paused = pluginPaused;
    { std::lock_guard<std::mutex> lk(view.mu);
      panel.updateWaiting = panel.installed && panel.upToDate && (viaPlugin || pluginPaused) && !view.version.empty() && view.version != g_buildLabel; }
    panel.version = plVersion; panel.sockets = plSockets; panel.uptime = plUptime;
    panel.app = updater::status();
    {  // this app's own update: ask once at startup, show the download, then offer a restart
      const auto& a = panel.app;
      if (a.state == updater::AVAILABLE && !appPromptAsked && !confirmKind && !showPanel && !showHelp) {
        appPromptAsked = true;
        if (!updater::promptDeclined())
          ask(C_APP_PROMPT, "SW2Transfer v" + a.latest + " is available. Update now?", "Update", "Not now", true);
      }
      if (a.state == updater::DOWNLOADING) {
        char m[80]; snprintf(m, sizeof m, "Downloading SW2Transfer v%s\xE2\x80\xA6 %d%%", a.latest.c_str(), (int)(a.progress * 100));
        say(m, false, 2);
      }
      if (a.state != appLastState) {
        if (a.state == updater::DOWNLOAD_FAILED) say("Couldn't update SW2Transfer: " + a.error + ". Nothing was changed.", true, 8);
        if (a.state == updater::READY && !appReadyShown) {
          appReadyShown = true;
          toastUntil = 0; toast.clear();
          ask(C_APP_READY, "SW2Transfer has updated to v" + a.latest + ". Restart the app to start using it?", "Restart app", "Later");
        }
        appLastState = a.state;
      }
    }
    // On opening the app, a plugin that can switch to an update by itself (the
    // wrapper) is updated to this app's build with no question: only once it
    // waits for this app (so none of its transfers are cut), once per session.
    // An older plugin, or one the user uninstalled, is left to the panel.
    if (!autoUpdateTried && pluginPaused && panel.runningWrapper && !panel.restartFailed && panel.installed &&
        !pendingRestart && !pendingStart && !pendingStop && !confirmKind) {
      autoUpdateTried = true;
      if (!panel.upToDate || panel.updateWaiting) {
        std::string e;
        bool ok = panel.upToDate || installPlugin(bundledPlugin, bundledCore, e);
        if (ok) {
          logf("background plugin: updating it on opening");
          pendingRestart = true;
          say("Updating the background plugin\xE2\x80\xA6", false, 30);
        } else {
          logf("background plugin: could not update it on opening: %s", e.c_str());
          say("Couldn't update the background plugin: " + e, true, 6);
        }
        refreshPanel();
      }
    }
    if (t - lastSample >= 0.5) {
      if (!viaPlugin) for (auto& x : active) {  // the plugin's rows come with their speed
        int64_t b = x->bytes;
        double inst = (b - x->uiLastBytes) / (t - lastSample);
        x->uiLastBytes = b;
        x->uiSpeed = x->uiSpeed == 0 ? inst : x->uiSpeed * 0.5 + inst * 0.5;
        x->uiRate.add(t, (double)b, 8);
      }
      int64_t u = totUp, d = totDown; double dt = t - lastSample;
      speedUp = (u - lastUp) / dt; speedDown = (d - lastDown) / dt;
      lastUp = u; lastDown = d; lastSample = t;
      // The graph only moves while something is transferring; when all is
      // done it stays put, showing the last transfer.
      bool live = speedUp > 0 || speedDown > 0;
      for (auto& x : active) if (x->conns > 0 && !x->copy) live = true;
      // After a transfer it keeps scrolling until the last bar has gone.
      for (int i = 0; i < HIST && !live; i++) if (histUp[i] + histDown[i] > 0) live = true;
      if (live) {
        histUp.erase(histUp.begin()); histUp.push_back(speedUp);
        histDown.erase(histDown.begin()); histDown.push_back(speedDown);
      }
      graphLive = live;
    }
    if (t - lastReap > 0.25) { vfs::reap(); lastReap = t; }
    if (t - ipCheck > 3.0) { ip = ipString(); ipCheck = t; }

    gfx::beginFrame(BG);
    const float W = gfx::UI_W, M = 32;
    // Title bar
    float tx = M;
    if (icon) { gfx::imageDraw(icon, M, 20, ICON, ICON); tx = M + ICON + 14; }
    gfx::text("SW2", tx, 22, 30, TEXT, gfx::BOLD);
    float tw = gfx::textWidth("SW2", 30, gfx::BOLD);
    gfx::text("Transfer", tx + tw, 22, 30, ACCENT, gfx::BOLD);
    gfx::text(std::string("v") + APP_VERSION + APP_NOTE, tx + tw + gfx::textWidth("Transfer", 30, gfx::BOLD) + 12, 34, 16, MUTED);
    // Only problems are shown here; the addresses below carry the current IP
    // (re-read every 3 s, so they follow a change of network).
    std::string status = ip.empty() ? "No network connection" : !viaPlugin && !serving ? "Transfers unavailable: " + err : "";
    if (!status.empty()) gfx::text(status, W - M - gfx::textWidth(status, 20, gfx::BOLD), 30, 20, ACCENT, gfx::BOLD);
    else if (viaPlugin) {  // make it plain that the background plugin is doing the work
      const char* pill = plAnswering ? "Background plugin running" : "Background plugin not answering";
      // [18] dot [10] text [18], centred on the pill's middle line
      float pw = roundf((18 + 8 + 10 + gfx::textWidth(pill, 18, gfx::BOLD) + 18) * UI_SCALE) / UI_SCALE, px = roundf((W - M - pw) * UI_SCALE) / UI_SCALE;
      // an outline (drawn filled, 2 screen pixels), dot and text in the same colour
      const auto pc = plAnswering ? DOWN : rgb(0xe0a030);
      const float pb = 2 / UI_SCALE;
      gfx::rect(px, 22, pw, 38, pc, 19);
      gfx::rect(px + pb, 22 + pb, pw - 2 * pb, 38 - 2 * pb, BG, 19 - pb);
      gfx::rect(px + 18, 22 + 19 - 4, 8, 8, pc, 4);
      gfx::textMid(pill, px + 18 + 8 + 10, 22 + 19, 18, pc, gfx::BOLD);
    } else if (pluginPaused) {
      const char* note = "Background plugin running";
      gfx::text(note, W - M - gfx::textWidth(note, 16), 34, 16, MUTED);
    } else if (panel.installed) {
      const char* note = panel.starting ? "Background plugin starting"
                         : panel.heldBack ? "Background plugin turned off. Choose Updates to turn it back on."
                         : panel.canStart && !panel.startFailed ? "Background plugin not running"
                                                                : "Background plugin not running. It will start when you restart kaiHEN.";
      gfx::text(note, W - M - gfx::textWidth(note, 16), 34, 16, MUTED);
    }

    // How to connect: two cards. The addresses use the current IP.
    std::string host = ip.empty() ? "<switch-ip>" : ip;
    float y = 84;
    const float GAP = 16;  // between every two panels, across and down
    const float CW = W - 2 * M;
    {  // how to connect (left half) and who can (right half)
      const float h = 112, half = (CW - GAP) / 2, rx = M + half + GAP;
      bool locked = auth::enabled();
      gfx::rect(M, y, half, h, PANEL, 14, 1, LINE);
      struct Row { const char* label; std::string value; bool ok; } rows[2] = {
        {"Transfer by web browser:", "http://" + host + ":" + std::to_string(cfg.httpPort), true},
        {"Transfer by FTP:", ftpPort ? "ftp://" + host + ":" + std::to_string(ftpPort)
                                     : std::string(viaPlugin ? "Update the plugin to use FTP" : "Off: port " + std::to_string(cfg.ftpPort) + " is in use"), ftpPort != 0}};
      float lw = gfx::textWidth(rows[0].label, 18, gfx::BOLD) + 16;  // values line up after the longer label
      for (int i = 0; i < 2; i++) {
        float cy = y + (i == 0 ? 36 : 76), vx = M + 28 + lw;
        gfx::textMid(rows[i].label, M + 28, cy, 18, TEXT, gfx::BOLD);
        // room for the Fastest tag after the value (row 1)
        std::string v = gfx::ellipsize(rows[i].value, half - 28 - lw - (i == 0 ? 120 : 20), 20, rows[i].ok ? gfx::MONO : gfx::REGULAR);
        vx += gfx::textMid(v, vx, cy, 20, !rows[i].ok ? MUTED : i == 0 ? DOWN : TEXT, rows[i].ok ? gfx::MONO : gfx::REGULAR) + 14;
        if (i == 0) {  // the recommended way: a small outlined tag
          const float tb = 2 / UI_SCALE, th = 26, tw = roundf((gfx::textWidth("Fastest", 14, gfx::BOLD) + 24) * UI_SCALE) / UI_SCALE;
          float tx = roundf(vx * UI_SCALE) / UI_SCALE, ty = roundf((cy - th / 2) * UI_SCALE) / UI_SCALE;
          gfx::rect(tx, ty, tw, th, DOWN, th / 2);
          gfx::rect(tx + tb, ty + tb, tw - 2 * tb, th - 2 * tb, PANEL, th / 2 - tb);
          gfx::textMid("Fastest", tx + 12, ty + th / 2, 14, DOWN, gfx::BOLD);
        }
      }
      gfx::rect(rx, y, half, h, PANEL, 14, 1, LINE);
      const char* pwText = locked ? "Password protected: web page, FTP and terminal" : "No password: anyone on your network can connect";
      const char* hint = "Open the web address on a computer or phone on your network";
      const char* ftpHint = locked ? "For FTP, use passive mode and your password (no user name)" : "For FTP, use any FTP client in passive mode";
      float inner = half - 48;
      gfx::textMid(gfx::ellipsize(pwText, inner, 16, gfx::BOLD), rx + 24, y + 28, 16, locked ? DOWN : TEXT, gfx::BOLD);
      gfx::textMid(gfx::ellipsize(hint, inner, 16), rx + 24, y + 56, 16, MUTED);
      gfx::textMid(gfx::ellipsize(ftpHint, inner, 16), rx + 24, y + 84, 16, MUTED);
      y += h + GAP;
    }
    {  // terminal: one example; every command and option is in Help
      const float h = 48 + 40 + 16 + 24 + 14;
      gfx::rect(M, y, CW, h, PANEL, 14, 1, LINE);
      gfx::text("Transfer by terminal", M + 28, y + 14, 18, TEXT, gfx::BOLD);
      const std::string hint = "Requires Python 3 on your computer, and sw2xfer.py from http://" + host + ":" + std::to_string(cfg.httpPort) + "/sw2xfer.py or https://github.com/rodpad/SW2Transfer";
      gfx::text(gfx::ellipsize(hint, CW - 56 - 260, 16), W - M - 28 - std::min(gfx::textWidth(hint, 16), CW - 56 - 260), y + 16, 16, MUTED);
      float ry = y + 48;
      gfx::text("Upload example", M + 28, ry + 9, 18, TEXT, gfx::BOLD);
      float bx = M + 28 + gfx::textWidth("Upload example", 18, gfx::BOLD) + 24, bw = W - M - 28 - bx;
      gfx::rect(bx, ry, bw, 40, BG, 8, 1, LINE);
      std::string cmd = "python3 sw2xfer.py --host " + host + " upload /SourceFileOrFolder /DestinationPath";
      gfx::text(gfx::ellipsize(cmd, bw - 32, 20, gfx::MONO), bx + 16, ry + 8, 20, TEXT, gfx::MONO);
      gfx::text("To see every command and option, choose Help.", M + 28, ry + 40 + 16, 16, MUTED);
      y += h + GAP;
    }

    // Speed + graph
    float gw = W - 2 * M, gh = 184;
    gfx::rect(M, y, gw, gh, PANEL, 14, 1, LINE);
    gfx::text("Total", M + 24, y + 16, 18, MUTED);
    gfx::text(mbs(speedUp + speedDown), M + 24, y + 40, 40, TEXT, gfx::BOLD);
    gfx::text("Receiving  " + mbs(speedUp), M + 24, y + 94, 20, UP, gfx::BOLD);
    gfx::text("Sending  " + mbs(speedDown), M + 24, y + 120, 20, DOWN, gfx::BOLD);
    char line[160];
    snprintf(line, sizeof line, "%d connection%s", conns, conns == 1 ? "" : "s");
    gfx::text(line, M + 24, y + 150, 16, MUTED);
    {
      float gx = M + 300, gy = y + 20, gwid = gw - 300 - 24, ght = gh - 40;
      gfx::rect(gx, gy, gwid, ght, BG, 8);
      double peak = 1048576.0 * 5;
      for (int i = 0; i < HIST; i++) peak = std::max(peak, histUp[i] + histDown[i]);
      float bw = gwid / HIST;
      for (int i = 0; i < HIST; i++) {
        float hd = (float)(histDown[i] / peak) * (ght - 8), hu = (float)(histUp[i] / peak) * (ght - 8);
        if (hd > 0.5f) gfx::rect(gx + i * bw + 1, gy + ght - 4 - hd, bw - 1, hd, DOWN);
        if (hu > 0.5f) gfx::rect(gx + i * bw + 1, gy + ght - 4 - hd - hu, bw - 1, hu, UP);
      }
      bool any = false;
      for (int i = 0; i < HIST; i++) if (histUp[i] + histDown[i] > 0) any = true;
      // Label over the bars, on a backing in the graph's background colour
      // (slightly see-through) so it stays readable when bars are behind it.
      if (any) {  // an empty graph says nothing
        std::string label = "peak " + mbs(peak) + (graphLive ? " \xC2\xB7 last 60 s" : " \xC2\xB7 last transfer");
        gfx::rect(gx + 6, gy + 5, gfx::textWidth(label, 14) + 14, 24, rgb(0x111317, 0.85f), 6);
        gfx::text(label, gx + 13, gy + 8, 14, MUTED);
      }
    }

    // Below the graph: Transfers (left half, down to the bottom of the
    // buttons) and Log (right half, above the buttons).
    y += gh + GAP;
    const float colW = (W - 2 * M - GAP) / 2, rightX = M + colW + GAP;
    const float btnTop = gfx::UI_H - 70, btnBottom = gfx::UI_H - 14;
    {  // Transfers
      float th = btnBottom - y, inner = colW - 48;
      gfx::rect(M, y, colW, th, PANEL, 14, 1, LINE);
      gfx::text("Transfers", M + 24, y + 14, 18, TEXT, gfx::BOLD);
      if (queue.state == QueueInfo::RUNNING && queue.files > 1) {  // the whole queue (a single file's row says it all)
        std::string s = std::to_string(queue.filesLeft) + (queue.filesLeft == 1 ? " file left" : " files left") + "  \xC2\xB7  " +
                        human((double)queue.done) + " / " + human((double)queue.total);
        const std::string left = timeLeft(queue.eta);
        const float lw = left.empty() ? 0 : gfx::textWidth(left, 16, gfx::BOLD), sw = gfx::textWidth(s, 15), gap = left.empty() ? 0 : 16;
        gfx::text(s, M + 24 + inner - lw - gap - sw, y + 17, 15, MUTED);
        if (!left.empty()) gfx::text(left, M + 24 + inner - lw, y + 16, 16, TEXT, gfx::BOLD);
      }
      float ry = y + 50;
      if (active.empty()) gfx::text("Waiting for transfers", M + 24, ry, 17, MUTED);
      for (auto& x : active) {
        if (ry + 52 > y + th - 10) break;
        double dt = t - x->started;
        int64_t b = x->bytes, tot = x->total;
        bool cancelled = x->cancelled;
        // Between two pieces of a file no request is open for a moment: that is still the transfer going on, not its end.
        bool live = !cancelled && (x->conns > 0 || (tot > 0 && b < tot && t - x->lastActive < 1.5));
        double sp = live ? x->uiSpeed : (dt > 0 ? b / std::max(0.001, x->lastActive - x->started) : 0);
        auto col = cancelled ? ACCENT : x->upload ? UP : DOWN;
        // line 1: what and the file's name; its speed (or state) on the right
        std::string state = live ? mbs(sp) : cancelled ? "Cancelled" : "done";
        float sw = gfx::textWidth(state, 16, gfx::MONO);
        gfx::text(state, M + 24 + inner - sw, ry, 16, live || cancelled ? col : MUTED, gfx::MONO);
        size_t slash = x->path.find_last_of('/');
        std::string fname = slash == std::string::npos ? x->path : x->path.substr(slash + 1);
        std::string verb = x->via == "checksum" ? "Checksum  " : x->copy ? "Copy to  "
                           // From the Switch's side (the web page and sw2xfer.py say upload and download, the computer's).
                           : live || cancelled ? (x->upload ? "Receiving  " : "Sending  ") : (x->upload ? "Received  " : "Sent  ");
        float vw = gfx::textWidth(verb, 17, gfx::BOLD);
        gfx::text(verb, M + 24, ry, 17, live || cancelled ? col : MUTED, gfx::BOLD);
        gfx::text(gfx::ellipsize(fname, inner - vw - sw - 16, 17), M + 24 + vw, ry, 17, live ? TEXT : MUTED);
        // line 2: connections and size, then the progress bar
        const char* via = x->via == "web" ? "Web  \xC2\xB7  " : x->via == "ftp" ? "FTP  \xC2\xB7  " : x->via == "terminal" ? "Command line  \xC2\xB7  " : "";
        snprintf(line, sizeof line, "%s%d conn  \xC2\xB7  %s%s%s", via, live ? (int)x->conns : (int)x->peakConns, human((double)b).c_str(),
                 tot > 0 ? " / " : live ? " so far" : "", tot > 0 ? human((double)tot).c_str() : "");
        gfx::text(line, M + 24, ry + 24, 14, MUTED);
        if (live && tot > 0) {
          const std::string left = timeLeft(!x->copy && queue.state == QueueInfo::RUNNING && queue.filesLeft == 1 ? queue.eta  // (the queue's last file: the same time for both)
                                                                                                    : x->uiRate.eta((double)(tot - b)));
          gfx::text(left, M + 24 + inner - gfx::textWidth(left, 14), ry + 24, 14, MUTED);
        }
        gfx::rect(M + 24, ry + 46, inner, 5, BARBG, 2.5f);
        if (tot <= 0 && live) {
          // size not known (most FTP uploads): a segment sliding back and forth
          float seg = inner * 0.25f, ph = (float)fmod(t * 0.6, 2.0), pos = ph < 1 ? ph : 2 - ph;
          gfx::rect(M + 24 + (inner - seg) * pos, ry + 46, seg, 5, col, 2.5f);
        } else {
          float frac = tot > 0 ? std::min(1.0, (double)b / tot) : (cancelled ? 0 : 1);
          if (frac > 0) gfx::rect(M + 24, ry + 46, inner * frac, 5, col, 2.5f);
        }
        ry += 64;
      }
    }
    {  // Log, with this session's (or the plugin's) totals in its header
      float lh = btnTop - GAP - y, inner = colW - 48;
      gfx::rect(rightX, y, colW, lh, PANEL, 14, 1, LINE);
      gfx::text("Log", rightX + 24, y + 14, 18, TEXT, gfx::BOLD);
      if (viaPlugin)
        snprintf(line, sizeof line, "plugin, running for %s: up %s, down %s", ago(plUptime).c_str(), human((double)totUp).c_str(), human((double)totDown).c_str());
      else
        snprintf(line, sizeof line, "this session: up %s, down %s", human((double)totUp).c_str(), human((double)totDown).c_str());
      float hw = std::min(gfx::textWidth(line, 15), inner - 70);
      gfx::text(gfx::ellipsize(line, hw, 15), rightX + 24 + inner - hw, y + 17, 15, MUTED);
      int fit = std::max(0, (int)((lh - 52) / 21));
      size_t first = logs.size() > (size_t)fit ? logs.size() - fit : 0;
      float ly = y + 48;
      for (size_t i = first; i < logs.size(); i++) { gfx::text(gfx::ellipsize(logs[i], inner, 14, gfx::MONO), rightX + 24, ly, 14, MUTED, gfx::MONO); ly += 21; }
    }

    // Footer
    if (toastUntil > 0 && nowSec() > toastUntil) { toastUntil = 0; toast.clear(); }
    if (!toast.empty()) {
      float aw = gfx::textWidth(toast, 20, gfx::BOLD) + 48;
      gfx::rect((W - aw) / 2, gfx::UI_H - 132, aw, 44, toastBad ? ACCENT : rgb(0x2f8f4e), 22);
      gfx::textMid(toast, (W - aw) / 2 + 24, gfx::UI_H - 132 + 22, 20, TEXT, gfx::BOLD);
    }
    {  // buttons under the log: press them, or tap them
      // (the keys are what the main loop acts on; only Exit's, + and B, are shown and work on their own)
      struct B { const char* key; const char* label; u64 code; } bs[] = {
        {"", "Cancel transfers", HidNpadButton_X}, {"", "Password", HidNpadButton_Minus},
#ifndef SW2_ZSTD_TEST
        {"", "Updates", HidNpadButton_A},
#endif
        {"", "Help", HidNpadButton_Y}, {"+/B", "Exit", HidNpadButton_Plus}};
      const int NB = sizeof bs / sizeof bs[0];
      g_focusCode = showHelp || showPanel || confirmKind ? 0 : mainFocus;
      // the largest text (22 down to 16) at which the row fits the right column
      float size = 22, total = 0;
      for (; size > 16; size -= 1) {
        total = (NB - 1) * GAP;
        for (auto& b : bs) total += buttonWidth(b.key, b.label, size);
        if (total <= colW) break;
      }
      // spanning the log panel exactly: the spare width shared out evenly
      float extra = std::max(0.0f, colW - total) / NB, bx = rightX;
      for (int i = 0; i < NB; i++) {
        float bw = i == NB - 1 ? W - M - bx : buttonWidth(bs[i].key, bs[i].label, size) + extra;
        touchButton(bx, btnTop, bw, btnBottom - btnTop, bs[i].key, bs[i].label, bs[i].code, size, true);
        bx += bw + GAP;
      }
    }
    if (showHelp || showPanel) g_btns.clear();  // only the overlay's buttons can be tapped
    g_focusCode = confirmKind ? 0 : showPanel ? panelFocus : helpFocus;
    if (showHelp) drawHelp(host, cfg.httpPort);
    if (showPanel) drawPluginPanel(panel);
    if (showPanel && !toast.empty()) {  // messages from the panel show over it
      float aw = gfx::textWidth(toast, 20, gfx::BOLD) + 48;
      gfx::rect((W - aw) / 2, 40, aw, 44, toastBad ? ACCENT : rgb(0x2f8f4e), 22);
      gfx::textMid(toast, (W - aw) / 2 + 24, 40 + 22, 20, TEXT, gfx::BOLD);
    }
    if (confirmKind) {  // over everything; only its two buttons can be pressed
      g_btns.clear();
      g_focusCode = confirmFocus;
      drawConfirm(confirmText, confirmYes, confirmNo);
    }
    {
      std::lock_guard<std::mutex> lk(g_screen.mu);
      if (g_screen.want) {
        std::vector<uint8_t> png;
        if (gfx::screenshotPng(png)) g_screen.png.assign((const char*)png.data(), png.size());
        g_screen.want = false; g_screen.ready = true;
      }
    }
    gfx::endFrame(1);
    gfx::waitPrevious();
  }

  logf("exiting");
  pollQuit = true;
  updater::cancel();
  poller.join();
  opsStop();
  if (serving) serverStop();
  keepAwake(false);
  gfx::imageDestroy(icon);
  gfx::shutdown();
  socketExit();
  nifmExit();
  romfsExit();  // closes this app's own file: an update can take its place now
  if (updater::pending()) {
    std::string e;
    if (updater::applyPending(appPath, e)) {
      logf("update: in place at %s", appPath.c_str());
      if (appRestart && envHasNextLoad()) envSetNextLoad(appPath.c_str(), (appPath + " --after-update").c_str());
    } else logf("update: not applied: %s", e.c_str());
  }
  return 0;
}
