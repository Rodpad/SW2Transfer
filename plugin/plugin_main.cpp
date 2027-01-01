// SW2Transfer as a kaiHEN plugin: the same HTTP server as the app, with no
// screen, always available from boot, also while a game runs. Built by
// Makefile.plugin with smaller buffers than the app (see there).
//
// This is the plugin's "core", an NRO (/switch/sw2transfer/plugin/
// sw2transfer-core.nro). kaiHEN starts the wrapper (/kaihen/plugins/
// sw2transfer.nso, plugin/wrapper_main.cpp), which loads this into its
// process and runs it with the homebrew loader ABI: this gets its heap and
// the SM and FS sessions from the wrapper. When it stops with the restart
// request there (/switch/sw2transfer/plugin-restart, from the app), the
// wrapper loads the core file again, so an update runs without a console
// restart.
//
// Not released yet: an experiment. Without a screen, the web page, the
// command line and the log file (sdmc:/switch/sw2transfer/plugin-log.txt) are
// the only way to see what it does.
#include "net.h"
#include "sysfs.h"
#include "ops.h"
#include "auth.h"
#include "zipstream.h"
#include "popups.h"
#include <switch.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <string>

Asset g_webPage, g_clientScript, g_favicon, g_zstdWasm;
#include "buildid.h"
const char* g_appVersion = APP_VERSION;
// "1.4.3 (build 9dcfe17)": tells builds of the same version apart (app and plugin).
const char* g_buildLabel = APP_VERSION " (build " BUILD_ID ")";
Conn* makeHttpConn(int fd);
Conn* makeFtpConn(int fd);

// Embedded copies of romfs/web (the plugin has no romfs); see tools/embed_assets.py.
extern const unsigned char asset_index_html[], asset_favicon_png[], asset_sw2xfer_py[], asset_zstd_wasm_gz[];
extern const size_t asset_index_html_size, asset_favicon_png_size, asset_sw2xfer_py_size, asset_zstd_wasm_gz_size;

// ---------------------------------------------------------------- process setup
// The wrapper has set up the process (kaiHEN's plugin runtime); this replaces
// the application setup and uses what the wrapper hands over.
extern "C" {
extern char* fake_heap_start;
void __libnx_init_time(void);  // in libounce, not in its headers: sets up time() after timeInitialize()
extern char* fake_heap_end;
u32 __nx_applet_type = AppletType_None;
size_t __nx_heap_size = 0;  // the wrapper's (see __libnx_initheap below)
u32 __nx_fs_num_sessions = 4;
void __appInit(void) {}
void __appExit(void) {}

static size_t g_heapSize = 0;
// The heap is the part of the process heap that the wrapper gives (never
// svcSetHeapSize here: that would take the wrapper's memory away). Without
// the wrapper there is nothing to run on: leave.
void __libnx_initheap(void) {
  if (!envHasHeapOverride()) svcExitProcess();
  fake_heap_start = (char*)envGetHeapOverrideAddr();
  fake_heap_end = fake_heap_start + envGetHeapOverrideSize();
  g_heapSize = envGetHeapOverrideSize();
}
}

// ---------------------------------------------------------------- sockets
// The pool comes out of the plugin's small heap: efficiency x (send + receive
// buffer). Every open socket takes part of it, and when it runs out every
// socket on the console stalls, so it is 2.7 times what MAX_CONNECTIONS (12)
// sockets fill one way, as it was with 1 MB socket buffers. The
// buffers have a fixed size: net.cpp sets 128 KB on every socket, and 512 KB
// on the first two running transfers, because one connection alone was half
// as fast with 128 KB (measured). At most 2 x 512 + 10 x 128 KB fill one way.
static std::string initSockets() {
  struct Tier { u32 buf, max, eff; const char* name; };
  static const Tier tiers[] = {
    {0x20000, 0x80000, 4, "128 KB buffers, 512 KB for two transfers"},  // pool 4 MB
    {0x20000, 0, 16, "128 KB buffers"},  // pool 4 MB
    {0x18000, 0, 16, "96 KB buffers"},   // pool 3 MB
    {0x10000, 0, 16, "64 KB buffers"},   // pool 2 MB
    {0x10000, 0, 4, "64 KB buffers, small pool"},  // as kaiHEN's ftpd plugin
  };
  for (const Tier& t : tiers) {
    if (t.eff * 2 * (t.max ? t.max : t.buf) > g_heapSize / 5 * 2) continue;  // leave room for the rest
    SocketInitConfig c = *socketGetDefaultInitConfig();
    c.tcp_tx_buf_size = t.buf; c.tcp_rx_buf_size = t.buf;
    c.tcp_tx_buf_max_size = t.max; c.tcp_rx_buf_max_size = t.max;
    c.udp_tx_buf_size = 0; c.udp_rx_buf_size = 0;
    c.sb_efficiency = t.eff;
    c.num_bsd_sessions = 6;  // network threads + spare
    c.bsd_service_type = BsdServiceType_Auto;
    Result rc = socketInitialize(&c);
    if (R_SUCCEEDED(rc)) return t.name;
    logf("sockets (%s): 0x%x", t.name, rc);
  }
  return "";
}

static void sleepMs(int ms) { svcSleepThread((u64)ms * 1000000ULL); }

// kaiHEN's request to exit, from the wrapper (0: none, with an older wrapper
// or kaiHEN): signaled when kaiHEN reloads or stops the plugin. kaiHEN 1.0.0
// allows 5 seconds for it before it ends the process.
static Handle g_exitEvent = INVALID_HANDLE;
static bool g_exitAsked = false;
static bool exitAsked() {
  if (!g_exitAsked && g_exitEvent != INVALID_HANDLE && R_SUCCEEDED(svcWaitSynchronizationSingle(g_exitEvent, 0))) g_exitAsked = true;
  return g_exitAsked;
}
// Waits, but no longer than until there is something to do (g_mainWake) or
// kaiHEN asks to exit.
static void idleMs(int ms) { g_mainWake.wait(ms, g_exitEvent); }

// ---------------------------------------------------------------- console sleep
// The console tells its services when it goes to sleep and wakes up through
// psc:m, one state after the other: awake, partly awake, ready to sleep, and
// back. Each service has to acknowledge every one, or the console can't go on:
//  - acknowledge at once, and do no work first (no SD card, no log, no locks
//    held by others): serverSleep() only leaves a note for the other threads;
//  - when anything fails, let go of the module, and serve as if there were no
//    sleep. The same when it can't be registered.
// Only "awake" counts as awake: the plugin also rests while the console is
// partly awake for something of its own.
// SD card file to leave the console's sleep alone, should it ever cause trouble:
static const char* IGNORE_SLEEP_FILE = "sdmc:/switch/sw2transfer/plugin-ignore-sleep";
namespace sleepwatch {
SysThread thread;
UEvent quit;
std::atomic<int> sleeps{0};     // times the console started to go to sleep
std::atomic<Result> error{0};   // why the thread gave up, for the main loop to log

// Takes one state change. False: give up.
bool take(PscPmModule& m, bool& awake) {
  PscPmState state;
  u32 flags;
  Result rc = pscPmModuleGetRequest(&m, &state, &flags);
  if (R_FAILED(rc)) { error = rc; return false; }
  const bool now = state == PscPmState_Awake;
  if (awake && !now) sleeps++;
  awake = now;
  serverSleep(!now);
  rc = pscPmModuleAcknowledge(&m, state);
  if (R_FAILED(rc)) { error = rc; return false; }
  return true;
}
void run() {
  Result rc = pscmInitialize();
  if (R_FAILED(rc)) { logf("sleep: not told about it (psc:m 0x%x); serving all the time", rc); return; }
  // An id that none of the known modules has (PscPmModuleId, from Switch 1; if
  // a Switch 2 one does, registering fails and that is all); after FS, so the SD card still works when this is told.
  static const u32 after[] = {PscPmModuleId_Fs};
  PscPmModule m{};
  rc = pscmGetPmModule(&m, (PscPmModuleId)126, after, 1, true);
  if (R_FAILED(rc)) { logf("sleep: not told about it (module 0x%x); serving all the time", rc); pscmExit(); return; }
  logf("sleep: the plugin rests while the console sleeps");
  bool awake = true;
  for (bool ok = true; ok;) {
    s32 i = -1;
    rc = waitMulti(&i, UINT64_MAX, waiterForEvent(&m.event), waiterForUEvent(&quit));
    if (R_FAILED(rc)) { error = rc; break; }
    if (i == 0) { ok = take(m, awake); continue; }
    // Stopping. A change that came at the same moment is still acknowledged.
    if (R_SUCCEEDED(eventWait(&m.event, 0))) take(m, awake);
    break;
  }
  pscPmModuleFinalize(&m);
  eventClose(&m.event);
  pscPmModuleClose(&m);
  pscmExit();
  serverSleep(false);
}
void start() {
  struct stat st;
  if (stat(IGNORE_SLEEP_FILE, &st) == 0) { logf("sleep: left alone (plugin-ignore-sleep is there)"); return; }
  ueventCreate(&quit, false);
  try { thread.start(run, 0x4000); } catch (const std::bad_alloc&) { logf("sleep: no memory to watch for it"); }
}
// Before the core returns: the module must not outlive the thread that answers for it.
void stop() {
  if (!thread.joinable()) return;
  ueventSignal(&quit);
  thread.join();
}
}  // namespace sleepwatch

static time_t settingsTime(const char* path) {
  struct stat st;
  return stat(path, &st) == 0 ? st.st_mtime : 0;
}

static const char* RESTART_FILE = "sdmc:/switch/sw2transfer/plugin-restart";  // the app's restart request (the wrapper acts on it)
static const char* RUNNING_FILE = "sdmc:/switch/sw2transfer/plugin-running.txt";  // which core runs, for the app
// The wrapper's boot guard (see wrapper_main.cpp): removed once the network
// is up, created again just before returning to the wrapper.
static const char* GUARD_FILE = "sdmc:/switch/sw2transfer/plugin-guard";
static void setGuard() { if (FILE* f = fopen(GUARD_FILE, "w")) fclose(f); }

// Everything this core opened closes before it returns: the wrapper keeps
// running in the same process, and loads the next core into it.
// Each step is logged before it runs, so a log that stops shows which one
// failed.
//
// !!! CRITICAL: THIS HALTS THE WHOLE CONSOLE IF IT IS GOT WRONG !!!
// Every FILE* (fopen), fd and directory handle the core opened must be closed
// BEFORE fsdevUnmountAll()/fsExit() below. When main returns, the C library
// closes whatever is still open (exit -> fclose), and by then the SD card is
// unmounted and FS is closed. In this plugin process that is not a quiet
// error: the Switch 2 stops with a hard system halt (seen twice on
// 2026-12-09, at boot and on a live plugin update, before closeLogFile()
// was added). So:
//  - a new long-lived open file in the core gets closed here, before
//    fsdevUnmountAll(), like the log (closeLogFile());
//  - nothing may log to a file, or touch sdmc:, after closeLogFile();
//  - every path out of main that has opened files goes through leave().
// The wrapper's boot guard (plugin-guard) only limits the damage to one halt;
// it does not prevent it. Test any change here with a live update (A in the
// app's plugin panel) before release.
static int leave(int code, bool sockets) {
  logf("returning to the wrapper (%d)", code);
  // Not when kaiHEN asked: if it ends the process first (after 5 seconds), a
  // guard left behind would keep the plugin off after the reload.
  if (!g_exitAsked) setGuard();
  if (sockets) { logf("leaving: sockets"); socketExit(); }
  logf("leaving: time");
  timeExit();
  logf("leaving: SD card, FS and SM (the last line of this log)");
  closeLogFile();  // MUST stay before fsdevUnmountAll(): see CRITICAL above
  fsdevUnmountAll();
  fsExit();
  smExit();
  return code;
}

int main(int argc, char** argv) {
  for (int i = 1; i < argc; i++)
    if (!strncmp(argv[i], "--exit-event=", 13)) g_exitEvent = (Handle)strtoul(argv[i] + 13, nullptr, 10);
  // The wrapper's SM session (an override, which this does not close): the
  // services below other than FS (sockets, time) are asked for through it.
  if (R_FAILED(smInitialize())) return 1;
  sysfs::captureRoot();  // before fsInitialize turns the bootstrap's FS root into the shared session

  FsFileSystem sd;
  if (R_FAILED(fsInitialize()) || R_FAILED(fsOpenSdCardFileSystem(&sd))) { smExit(); return 1; }
  fsdevMountDevice("sdmc", sd);
  Result trc = timeInitialize();
  if (R_SUCCEEDED(trc)) __libnx_init_time();  // for sign-in expiry

  static const char* SETTINGS = "sdmc:/switch/sw2transfer/settings.json";
  mkdir("sdmc:/switch", 0777);
  mkdir("sdmc:/switch/sw2transfer", 0777);
  rotateLog("sdmc:/switch/sw2transfer/plugin-log.txt", "sdmc:/switch/sw2transfer/plugin-log-previous.txt");  // (the last run's, kept)
  setLogFile("sdmc:/switch/sw2transfer/plugin-log.txt");
  logf("SW2Transfer %s background plugin (core, run by the wrapper), heap %u MB", g_buildLabel, (unsigned)(g_heapSize >> 20));
  // The app reads this to know which build runs, and that it can be
  // restarted in place (paused, it has no port open to ask).
  if (FILE* f = fopen(RUNNING_FILE, "w")) { fprintf(f, "%s\nwrapper\n", g_buildLabel); fclose(f); }

  // Sent from the program itself: no copies of them in the plugin's small memory.
  g_webPage = {(const char*)asset_index_html, asset_index_html_size};
  g_favicon = {(const char*)asset_favicon_png, asset_favicon_png_size};
  g_zstdWasm = {(const char*)asset_zstd_wasm_gz, asset_zstd_wasm_gz_size};
  g_clientScript = {(const char*)asset_sw2xfer_py, asset_sw2xfer_py_size};
  vfs::init("");
  auth::init(SETTINGS);
  time_t settingsSeen = settingsTime(SETTINGS);
  logf("password: %s", auth::enabled() ? "on" : "off");
  if (R_FAILED(trc)) logf("time: 0x%x", trc);

  std::string sockMode = initSockets();
  logf("sockets: %s", sockMode.empty() ? "FAILED" : sockMode.c_str());
  g_sockMode = sockMode + ", heap " + std::to_string(g_heapSize >> 20) + " MB";
  {
    u64 mask = 0; svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
    u64 used = 0, total = 0;
    svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    logf("cores allowed 0x%llx, memory used %llu of %llu KB, clock %lld", (unsigned long long)mask,
         (unsigned long long)(used >> 10), (unsigned long long)(total >> 10), (long long)time(nullptr));
  }
  if (sockMode.empty()) return leave(1, false);
  remove(GUARD_FILE);  // started: a console restart from here on loads this core again

  ServerConfig cfg;
  cfg.netThreads = 2;
  cfg.diskThreads = 4;
  bool serving = false;
  std::string lastErr;
  int tick = 0;
  // While the SW2Transfer app is open it serves instead (it can open the NAND
  // and the game card; this plugin can't): it asks with /api/pause, we let go
  // of the ports, and take them back once they are free again (the app closed).
  // A file from the app stops us meanwhile (the app's panel: Stop, Uninstall).
  static const char* STOP_FILE = "sdmc:/switch/sw2transfer/plugin-stop";
  remove(STOP_FILE);
  bool paused = false;
  u64 pausedAt = 0;
  double lastBusy = nowSec();
  int sleepsSeen = 0;
  double sleepLogged = -60;
  sleepwatch::start();
  for (;;) {
    if (exitAsked()) { logf("kaiHEN asked the plugin to exit"); break; }
    if (g_asleep) { popups::hide(); idleMs(-1); continue; }  // nothing at all until the console wakes (or kaiHEN asks to exit)
    // Logged once awake (no SD card work on the way to sleep), and quick changes
    // together, in one line every 10 seconds at most.
    if (int n = sleepwatch::sleeps; n != sleepsSeen) {
      lastBusy = nowSec();
      if (lastBusy - sleepLogged > 10) {
        logf("the console slept and woke up%s", n - sleepsSeen > 1 ? (" (" + std::to_string(n - sleepsSeen) + " times)").c_str() : "");
        sleepsSeen = n;
        sleepLogged = lastBusy;
      }
    }
    if (Result e = sleepwatch::error.exchange(0)) logf("sleep: 0x%x; from here on the plugin serves all the time", e);
    if (g_pauseRequested) {
      g_pauseRequested = false;
      popups::hide();
      sleepMs(300);  // the answer leaves first
      serverStop();
      serving = false;
      paused = true;
      pausedAt = armGetSystemTick();
      lastErr.clear();
      logf("paused while the app serves");
    }
    if (!serving) {
      struct stat st;  // (also when the app started us again while it had the port)
      if (stat(STOP_FILE, &st) == 0) { remove(STOP_FILE); logf("stop requested by the app"); break; }
      if (paused) {
        // The app binds the ports at once; until it has, they are still free.
        if (armTicksToNs(armGetSystemTick() - pausedAt) < 8000000000ULL) { idleMs(500); continue; }
      }
      std::string err;
      serving = serverStart(cfg, makeHttpConn, err, makeFtpConn);
      if (serving) {
        opsReady();
        logf(paused ? "the app closed: serving again, HTTP %d" : "serving: HTTP %d", cfg.httpPort);
        if (paused) { auth::init(SETTINGS); settingsSeen = settingsTime(SETTINGS); }  // the password may have changed in the app
        paused = false;
        lastErr.clear();
      } else {
        if (err != lastErr && !paused) logf("cannot start yet: %s", err.c_str());  // e.g. no network yet, or the app has the port
        lastErr = err;
        idleMs(paused ? 1000 : 2000);
        continue;
      }
    }
    // With nobody connected for a while there is nothing to look after: files
    // are closed and lists cleared by then. A first connection ends the wait.
    const bool idle = nowSec() - lastBusy > 40;
    idleMs(idle ? 60000 : 250);
    if (g_asleep) continue;
    if (g_connections > 0) lastBusy = nowSec();
    vfs::reap();
    popups::tick();
    // A queue ends only by being looked at. (A tiny file can be over before its connection is seen here.)
    if (queueInfo().state == QueueInfo::RUNNING) lastBusy = nowSec();
    if (++tick % 4 == 0) {
      zipstream::reap();
      // Forgets finished transfers. (Copies and checksums run with nobody connected.)
      try { if (!transfersActive(8.0).empty()) lastBusy = nowSec(); } catch (const std::bad_alloc&) { lastBusy = nowSec(); }
    }
    if (idle || tick % 20 == 0) {  // the app may have changed the password
      time_t t = settingsTime(SETTINGS);
      if (t != settingsSeen) try { auth::init(SETTINGS); settingsSeen = t; logf("password: %s", auth::enabled() ? "on" : "off"); } catch (const std::bad_alloc&) {}
    }
    if (g_stopRequested) break;  // the app's "Stop until restart"
    if (g_listenerBroken) {  // e.g. after sleep: start again with a new socket
      logf("listening socket failed; restarting");
      serverStop();
      g_listenerBroken = false;
      serving = false;
    }
  }
  // Stopped from the app: give the answer to /api/stop time to leave, then end
  // the process. kaiHEN starts it again at the next restart.
  // Transfers in progress are cancelled (unfinished uploads removed) while
  // the server still runs, so their connections see it and close.
  sleepwatch::stop();  // first: from here on it could not answer the console in time
  popups::stop();  // before leave(): its thread and its display use this core's memory
  if (!g_exitAsked) sleepMs(300);
  if (serving) {
    cancelAll("stop");
    sleepMs(1500);
    serverStop();
  }
  opsStop();  // waits for the clean-up of unfinished uploads
  struct stat rst;
  if (g_exitAsked) logf("stopped for kaiHEN");
  else logf(stat(RESTART_FILE, &rst) == 0 ? "stopped: the wrapper starts the plugin file again" : "stopped until the console restarts");
  return leave(0, true);
}
