// Starting the background plugin through kaiHEN (see henplugin.h).
//
// kaiHEN's HEN starts, stops and restarts plugins with its homebrew commands
// 100 to 103 (kaiHEN commit 3d6a75f, 2026-12-06; libkaihen/PLUGINS.md,
// "Starting, stopping and restarting"). It starts a plugin as its bootstrap
// does at the console's start: it checks the .nso, writes its package,
// launches it and hands it its services. The commands are defined here
// rather than taken from <kaihen.h>, so this builds with a devkit from before
// them; a HEN without them answers KAIHEN_RESULT_UNKNOWN_COMMAND (releases up
// to 20261129: libnx's BadInput), and the app then says to restart the
// console, as before.
//
// The app stops the plugin itself first (/api/stop, or the stop file while it
// is paused): the plugin then cancels its transfers and removes unfinished
// uploads before it ends, which any plugin build does, also one from before
// this. HEN's own Restart would end a plugin without kaiHEN's exit request
// at once.
#include "henplugin.h"
#include "net.h"
#include <switch.h>
#include <kaihen.h>
#include <stdio.h>
#include <string.h>

namespace henplugin {
namespace {

const char* NAME = "sw2transfer";  // /kaihen/plugins/<name>.nso

// HEN's homebrew commands and their data (libkaihen/include/kaihen/protocol.h).
const u32 CMD_RUN_PLUGIN_ACTION = 100;         // in: ActionRequest
const u32 CMD_GET_PLUGIN_ACTION_STATUS = 101;  // out: ActionStatus
const u32 CMD_GET_PLUGIN_PROCESS = 103;        // in: PluginName, out: PluginProcess
const u32 ACTION_START = 1;
const u32 PHASE_FINISHED = 3;
enum { OUTCOME_NONE, OUTCOME_STOPPED, OUTCOME_RUNNING, OUTCOME_PUBLISHED, OUTCOME_NOT_READY, OUTCOME_TOO_MANY_SERVICES };
const Result RESULT_UNKNOWN_COMMAND = 0x1ba0a;
const Result RESULT_BAD_PLUGIN_FILE = 0x55c;
const Result RESULT_PLUGIN_EXITED = 0x75c;
const Result RESULT_PLUGIN_BUSY = 0x95c;
const Result RESULT_PLUGIN_UNKNOWN = 0xb5c;

struct PluginName { char name[64]; };
struct ActionRequest { PluginName name; u32 action; u32 reserved; };
struct ActionStatus { u32 phase; u32 stage; Result result; u32 outcome; u64 processId; };
struct PluginProcess { u64 processId; u32 state; u32 reserved; };
static_assert(sizeof(ActionRequest) == 72, "HenPluginActionRequest");
static_assert(sizeof(ActionStatus) == 24, "HenPluginActionStatus");
static_assert(sizeof(PluginProcess) == 16, "HenPluginProcess");

PluginName pluginName() {
  PluginName n;
  memset(&n, 0, sizeof n);
  strncpy(n.name, NAME, sizeof n.name - 1);
  return n;
}

std::string rcStr(Result rc) {
  char b[32];
  snprintf(b, sizeof b, "%04u-%04u", 2000 + R_MODULE(rc), R_DESCRIPTION(rc));
  return b;
}

// HEN's homebrew session, asked for on the ldr:ro session hbloader gave the app.
Result openHen(Service* hen) {
  Service ro{};
  Result rc = kaihenGetRoSession(&ro);  // borrowed: not closed
  if (R_SUCCEEDED(rc)) rc = kaihenOpenHomebrewSession(&ro, hen);
  return rc;
}

void sleepMs(int ms) { svcSleepThread((u64)ms * 1000000ULL); }

int g_available = -1;  // -1 not asked yet
std::string g_why;

}  // namespace

bool available(std::string* why) {
  if (g_available < 0) {
    Service hen{};
    Result rc = openHen(&hen);
    if (R_FAILED(rc)) g_why = "no kaiHEN session (" + rcStr(rc) + ")";
    else {
      PluginName n = pluginName();
      PluginProcess p{};
      rc = serviceDispatchInOut(&hen, CMD_GET_PLUGIN_PROCESS, n, p);
      serviceClose(&hen);
      if (R_SUCCEEDED(rc)) g_available = 1;
      else if (rc == RESULT_UNKNOWN_COMMAND || rc == MAKERESULT(Module_Libnx, LibnxError_BadInput))
        g_why = "this kaiHEN starts plugins only when the console starts";
      else g_why = "kaiHEN answered " + rcStr(rc);
    }
    if (g_available < 0) g_available = 0;
    logf("kaiHEN plugin start without a console restart: %s", g_available ? "available" : g_why.c_str());
  }
  if (why) *why = g_why;
  return g_available == 1;
}

bool start(std::string& said) {
  Service hen{};
  Result rc = openHen(&hen);
  if (R_FAILED(rc)) { said = "no kaiHEN session (" + rcStr(rc) + ")"; return false; }
  const ActionRequest req = {pluginName(), ACTION_START, 0};
  // The plugin that was just stopped may take a moment to end: while HEN
  // still sees it, Start answers AlreadyInitialized.
  for (int i = 0; i < 50; i++) {
    rc = serviceDispatchIn(&hen, CMD_RUN_PLUGIN_ACTION, req);
    if (rc != MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized) && rc != RESULT_PLUGIN_BUSY) break;
    sleepMs(200);
  }
  if (R_FAILED(rc)) {
    serviceClose(&hen);
    said = rc == MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized) ? "the old plugin is still running"
           : rc == RESULT_PLUGIN_UNKNOWN ? "kaiHEN can't tell which process is the plugin until the console restarts"
           : rc == RESULT_PLUGIN_BUSY ? "kaiHEN is busy"
           : "kaiHEN refused (" + rcStr(rc) + ")";
    return false;
  }
  // HEN accepted it; follow it until it has finished (it first waits up to 10 s
  // for a game that is starting, then the start itself takes a few seconds).
  ActionStatus st{};
  bool finished = false;
  for (int i = 0; i < 300 && !finished; i++) {
    sleepMs(100);
    if (R_FAILED(rc = serviceDispatchOut(&hen, CMD_GET_PLUGIN_ACTION_STATUS, st))) break;
    finished = st.phase == PHASE_FINISHED;
  }
  serviceClose(&hen);
  if (!finished) { said = R_FAILED(rc) ? "kaiHEN stopped answering (" + rcStr(rc) + ")" : "kaiHEN did not finish starting it in 30 seconds"; return false; }
  if (R_FAILED(st.result)) {
    said = st.result == RESULT_BAD_PLUGIN_FILE ? "kaiHEN says the plugin file is incomplete"
           : st.result == RESULT_PLUGIN_EXITED ? "the plugin ended as it started (its log is plugin-log.txt)"
           : st.result == RESULT_PLUGIN_BUSY ? "a game was starting for too long"
           : "kaiHEN could not start it (" + rcStr(st.result) + ", step " + std::to_string(st.stage) + ")";
    return false;
  }
  said = st.outcome == OUTCOME_NOT_READY ? "started, but slow to get ready" : "started";
  return true;
}

}  // namespace henplugin
