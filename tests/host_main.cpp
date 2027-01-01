// Host build of the SW2Transfer servers for testing on the Mac:
//   tests/host_build.sh && build-host/sw2transfer-host <root dir> [httpPort]
#include "../source/net.h"
#include "../source/auth.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <fstream>
#include <sstream>
#include <unistd.h>
#include <thread>

Asset g_webPage, g_clientScript, g_favicon, g_zstdWasm;
const char* g_buildLabel = "host";
const char* g_appVersion = "host";
Conn* makeHttpConn(int fd);
Conn* makeFtpConn(int fd);

int main(int argc, char** argv) {
  if (argc < 2) { fprintf(stderr, "usage: %s <root> [httpPort [ftpPort]]\n", argv[0]); return 1; }
  signal(SIGPIPE, SIG_IGN);
  vfs::init(argv[1]);
  auto asset = [](const char* path) {
    std::ifstream w(path, std::ios::binary); std::stringstream ss; ss << w.rdbuf();
    auto* s = new std::string(ss.str());
    return Asset{s->data(), s->size()};
  };
  g_webPage = asset("romfs/web/index.html");
  g_favicon = asset("romfs/web/favicon.png");
  g_zstdWasm = asset("romfs/web/zstd.wasm.gz");
  g_clientScript = asset("tools/sw2xfer.py");
  // Password settings next to the served folder; SW2T_PASSWORD sets one at start.
  auth::init(std::string(argv[1]) + "/../sw2t-settings.json");
  if (const char* pw = getenv("SW2T_PASSWORD")) auth::setPassword(pw);
  ServerConfig cfg;
  if (argc > 2) cfg.httpPort = atoi(argv[2]);
  if (argc > 3) cfg.ftpPort = atoi(argv[3]);
  std::string err;
  if (!serverStart(cfg, makeHttpConn, err, makeFtpConn)) { fprintf(stderr, "%s\n", err.c_str()); return 1; }
  logf("serving %s: HTTP %d, FTP %d", argv[1], cfg.httpPort, g_ftpPort.load());
  // SW2T_RESTART_MS=n: stop and start the server every n ms (the plugin's
  // restart after a listening-socket failure), to test that path under load.
  int restartMs = getenv("SW2T_RESTART_MS") ? atoi(getenv("SW2T_RESTART_MS")) : 0;
  // SW2T_SLEEP_MS=n: the console "sleeps" and "wakes" every n ms, with a burst
  // of quick changes each time. SW2T_SLEEP_FILE=path: asleep while path exists.
  int sleepMs = getenv("SW2T_SLEEP_MS") ? atoi(getenv("SW2T_SLEEP_MS")) : 0;
  const char* sleepFile = getenv("SW2T_SLEEP_FILE");
  std::thread([=] {
    for (bool was = false; sleepMs || sleepFile;) {
      std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs ? sleepMs : 50));
      if (sleepMs) {
        for (int i = 0; i < 101; i++) serverSleep(i % 2 == 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(sleepMs));
        for (int i = 0; i < 101; i++) serverSleep(i % 2 != 0);
      } else {
        bool now = access(sleepFile, F_OK) == 0;
        if (now != was) serverSleep(was = now);
      }
    }
  }).detach();
  for (int n = 0;; n++) {
    std::this_thread::sleep_for(std::chrono::milliseconds(restartMs ? restartMs : 1000));
    vfs::reap(); transfersActive(5);
    if (restartMs) {
      serverStop();
      if (!serverStart(cfg, makeHttpConn, err, makeFtpConn)) fprintf(stderr, "restart %d: %s\n", n, err.c_str());
    }
  }
}
