// SW2Transfer app: starts the background plugin as kaiHEN's bootstrap does at
// boot, so an updated plugin runs without restarting the console.
//
// What the bootstrap does (read from the plugin package it writes and from
// libkaihen_plugin's start-up code, pluginRuntimeInitialize):
//   1. Packs the plugin as /kaihen/plugin-packages/<name>.nsp: a PFS0 with
//      "main" (the NSO) and "main.npdm" (kaiHEN's; the process runs as the
//      system program "migration", 040000000000003a).
//   2. Points that program's path at the package (lr: RedirectProgramPath,
//      "@Sdcard:/kaihen/plugin-packages/<name>.nsp") and launches it (pm:shell).
//   3. The plugin registers the service "mig:usr" (in service space set 1) and
//      waits. The bootstrap connects and sends command 1 with two copied
//      handles: the SM session and the fsp-srv session the plugin is to use.
//      The answer carries three: an event to signal ("go"), the plugin's
//      ready event, and its control session (or none).
//   4. The bootstrap signals "go"; the plugin signals ready once it has set
//      itself up (it gives up if "go" doesn't come within 5 s).
// The app does the same with the services HEN gives it: an SM session with
// FS's identity (HenHomebrewCommand_GetServiceManager), through which it gets
// lr, pm:shell, pm:dmnt, fsp-srv and mig:usr.
#include "pluginctl.h"
#include "net.h"
#include <switch.h>
#include <kaihen.h>
#include <stdarg.h>
#include <stdio.h>
#include <time.h>
#include <string.h>
#include <vector>

namespace {

const u64 PROGRAM_ID = 0x040000000000003aULL;  // "migration": kaiHEN runs plugins as it
const char* PACKAGE = "sdmc:/kaihen/plugin-packages/sw2transfer.nsp";
const char* PACKAGE_LR = "@Sdcard:/kaihen/plugin-packages/sw2transfer.nsp";

std::string rcStr(Result rc) {
  char b[32];
  snprintf(b, sizeof b, "%04u-%04u", 2000 + R_MODULE(rc), R_DESCRIPTION(rc));
  return b;
}

// Each step also goes to plugin-start.txt, which (unlike log.txt) isn't
// replaced when the app starts again.
void note(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char* fmt, ...) {
  char b[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(b, sizeof b, fmt, ap);
  va_end(ap);
  logf("plugin start: %s", b);
  if (FILE* f = fopen("sdmc:/switch/sw2transfer/plugin-start.txt", "a")) {
    time_t t = time(nullptr);
    char when[32];
    strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", gmtime(&t));
    fprintf(f, "%s  %s\n", when, b);
    fclose(f);
  }
}

std::string readFile(const char* path) {
  std::string s;
  FILE* f = fopen(path, "rb");
  if (!f) return s;
  char b[65536];
  size_t n;
  while ((n = fread(b, 1, sizeof b, f)) > 0) s.append(b, n);
  fclose(f);
  return s;
}

// A file from a PFS0 ("" when it isn't there).
std::string pfs0File(const std::string& d, const char* want) {
  if (d.size() < 16 || memcmp(d.data(), "PFS0", 4) != 0) return "";
  u32 n, strSize;
  memcpy(&n, d.data() + 4, 4);
  memcpy(&strSize, d.data() + 8, 4);
  size_t strings = 16 + (size_t)n * 24, data = strings + strSize;
  if (data > d.size()) return "";
  for (u32 i = 0; i < n; i++) {
    u64 off, size;
    u32 nameOff;
    memcpy(&off, d.data() + 16 + i * 24, 8);
    memcpy(&size, d.data() + 24 + i * 24, 8);
    memcpy(&nameOff, d.data() + 32 + i * 24, 4);
    if (strings + nameOff >= data) continue;
    if (strcmp(d.c_str() + strings + nameOff, want) == 0 && data + off + size <= d.size()) return d.substr(data + off, size);
  }
  return "";
}

std::string pfs0Build(const std::vector<std::pair<std::string, std::string>>& files) {
  std::string names;
  for (auto& f : files) names += f.first + '\0';
  while ((16 + files.size() * 24 + names.size()) % 0x20) names += '\0';  // data aligned, as Nintendo's tools do
  std::string out("PFS0", 4);
  auto put32 = [&](u32 v) { out.append((const char*)&v, 4); };
  auto put64 = [&](u64 v) { out.append((const char*)&v, 8); };
  put32(files.size()); put32(names.size()); put32(0);
  u64 off = 0;
  u32 nameOff = 0;
  for (auto& f : files) {
    put64(off); put64(f.second.size()); put32(nameOff); put32(0);
    off += f.second.size();
    nameOff += f.first.size() + 1;
  }
  out += names;
  for (auto& f : files) out += f.second;
  return out;
}

bool writeFile(const char* path, const std::string& s) {
  std::string tmp = std::string(path) + ".new";
  FILE* f = fopen(tmp.c_str(), "wb");
  if (!f) return false;
  bool ok = fwrite(s.data(), 1, s.size(), f) == s.size();
  ok = fclose(f) == 0 && ok;
  if (ok) { remove(path); ok = rename(tmp.c_str(), path) == 0; }
  if (!ok) remove(tmp.c_str());
  return ok;
}

// SM GetServiceHandle (CMIF command 1) on the given SM session.
Result getService(Service* sm, const char* name, Handle* out) {
  SmServiceName n = smEncodeName(name);
  return serviceDispatchIn(sm, 1, n, .out_handle_attrs = {SfOutHandleAttr_HipcMove}, .out_handles = out);
}
// The same in a service space set (TIPC, as the plugin registers "mig:usr").
Result getServiceInSpace(Handle sm, u32 space, const char* name, Handle* out) {
  TipcService t;
  tipcCreate(&t, sm);
  const struct {
    u32 space_set;
    SmServiceName name;
  } in = {space, smEncodeName(name)};
  static_assert(sizeof(in) == 12, "space-set request");
  return tipcDispatchIn(&t, 1, in, .out_handle_attrs = {SfOutHandleAttr_HipcMove}, .out_handles = out);
}

// A lookup that may never be answered: SM holds a request for a service that
// isn't registered (in the space it looks in) until it is. So each try runs on
// a thread of its own, on an SM session of its own, and is given up after a
// while (the thread is then left waiting: it ends with the app).
struct Lookup {
  Handle sm = INVALID_HANDLE;
  bool inSpace = false;
  Handle out = INVALID_HANDLE;
  Result rc = 0;
  volatile bool done = false;
};
void lookupThread(void* arg) {
  Lookup* l = (Lookup*)arg;
  if (l->inSpace) l->rc = getServiceInSpace(l->sm, 1, "mig:usr", &l->out);
  else {
    Service s{};
    s.session = l->sm;  // no pointer buffer query: just the request
    l->rc = getService(&s, "mig:usr", &l->out);
  }
  l->done = true;
}
// true: answered (rc, handle in out); false: no answer in time (l is then leaked).
bool lookupWithTimeout(Lookup* l, int ms) {
  Thread t;
  if (R_FAILED(threadCreate(&t, lookupThread, l, nullptr, 0x4000, 0x2C, -2))) { l->rc = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory); return true; }
  threadStart(&t);
  for (int i = 0; i < ms / 20 && !l->done; i++) svcSleepThread(20000000ULL);
  if (!l->done) return false;
  threadWaitForExit(&t);
  threadClose(&t);
  return true;
}

}  // namespace

bool pluginStart(const std::string& nso, std::string& said) {
  // The package: the new NSO with kaiHEN's npdm from the one the bootstrap wrote.
  std::string npdm = pfs0File(readFile(PACKAGE), "main.npdm");
  if (npdm.size() < 0x80 || memcmp(npdm.data(), "META", 4) != 0) { said = "kaiHEN's plugin package isn't there"; return false; }
  if (nso.empty()) { said = "no plugin to start"; return false; }
  if (!writeFile(PACKAGE, pfs0Build({{"main", nso}, {"main.npdm", npdm}}))) { said = "cannot write the plugin package"; return false; }

  Service ro, hen{}, sm{};
  Result rc = kaihenGetRoSession(&ro);
  if (R_SUCCEEDED(rc)) rc = kaihenOpenHomebrewSession(&ro, &hen);
  if (R_FAILED(rc)) { said = "no HEN session: " + rcStr(rc); return false; }
  Handle smH = INVALID_HANDLE, smForPlugin = INVALID_HANDLE;
  rc = henGetServiceManager(&hen, &smH);
  if (R_SUCCEEDED(rc)) rc = henGetServiceManager(&hen, &smForPlugin);
  if (R_FAILED(rc)) { serviceClose(&hen); said = "HEN gave no service manager: " + rcStr(rc); return false; }
  serviceCreate(&sm, smH);  // borrowed: never Initialize or Close on it (closing the handle is fine)

  Handle lrH = INVALID_HANDLE, pmH = INVALID_HANDLE, dmH = INVALID_HANDLE, fsH = INVALID_HANDLE, migH = INVALID_HANDLE;
  Handle hs[3] = {INVALID_HANDLE, INVALID_HANDLE, INVALID_HANDLE};
  Service lr{}, lrs{}, pm{}, dm{}, mig{};
  bool ok = false;
  do {
    if (R_FAILED(rc = getService(&sm, "lr", &lrH))) { said = "lr: " + rcStr(rc); break; }
    if (R_FAILED(rc = getService(&sm, "pm:shell", &pmH))) { said = "pm:shell: " + rcStr(rc); break; }
    if (R_FAILED(rc = getService(&sm, "pm:dmnt", &dmH))) { said = "pm:dmnt: " + rcStr(rc); break; }
    if (R_FAILED(rc = getService(&sm, "fsp-srv", &fsH))) { said = "fsp-srv: " + rcStr(rc); break; }
    serviceCreate(&lr, lrH); serviceCreate(&pm, pmH); serviceCreate(&dm, dmH);
    lrH = pmH = dmH = INVALID_HANDLE;

    // The old plugin must have gone. It was asked to stop and has closed its
    // ports; give its process a few seconds to end, then end it (pm:shell
    // TerminateProgram): its transfers were already cancelled. pm:dmnt
    // GetProcessId says whether it runs, if it answers "not found" for a
    // program that surely isn't running.
    u64 pid = 0;
    auto runs = [&](u64 id) { u64 p = 0; bool r = R_SUCCEEDED(serviceDispatchInOut(&dm, 2, id, p)); if (r) pid = p; return r; };
    bool canTell = !runs(0x04000000000fff00ULL);
    note("starting; %s", canTell ? "process check works" : "process check doesn't work here: ending the old one to be sure");
    bool gone = canTell && !runs(PROGRAM_ID);
    for (int i = 0; i < 50 && canTell && !gone; i++) { svcSleepThread(100000000ULL); gone = !runs(PROGRAM_ID); }
    if (!gone) {
      rc = serviceDispatchIn(&pm, 2, PROGRAM_ID);  // TerminateProgram
      note("old plugin %s: ending it: %s", canTell ? "still running after 5 s" : "may still run", R_SUCCEEDED(rc) ? "ended" : rcStr(rc).c_str());
      svcSleepThread(1000000000ULL);
      gone = !canTell || !runs(PROGRAM_ID);
      for (int i = 0; i < 30 && !gone; i++) { svcSleepThread(100000000ULL); gone = !runs(PROGRAM_ID); }
    }
    if (!gone) { said = "the old plugin is still running"; break; }

    // Its path: the package (lr OpenLocationResolver(BuiltInSystem), RedirectProgramPath).
    u8 storage = NcmStorageId_BuiltInSystem;
    if (R_FAILED(rc = serviceDispatchIn(&lr, 0, storage, .out_num_objects = 1, .out_objects = &lrs))) { said = "lr resolver: " + rcStr(rc); break; }
    // The bootstrap's redirect from boot may still be there (ResolveProgramPath).
    // Paths go as "auto select" buffers: in the pointer buffer when the
    // session has one big enough, else mapped (lr refuses the wrong kind).
    char path[FS_MAX_PATH] = {};
    rc = serviceDispatchIn(&lrs, 0, PROGRAM_ID, .buffer_attrs = {SfBufferAttr_HipcAutoSelect | SfBufferAttr_Out}, .buffers = {{path, sizeof path}});
    path[sizeof path - 1] = 0;
    note("lr (pointer buffer %u): program path %s", (unsigned)lrs.pointer_buffer_size, R_SUCCEEDED(rc) ? path : ("unknown: " + rcStr(rc)).c_str());
    if (R_FAILED(rc) || strcmp(path, PACKAGE_LR) != 0) {
      if (rc == KERNELRESULT(ConnectionClosed)) {  // lr dropped that one: a fresh resolver for the redirect
        serviceClose(&lrs);
        if (R_FAILED(rc = serviceDispatchIn(&lr, 0, storage, .out_num_objects = 1, .out_objects = &lrs))) { said = "lr resolver: " + rcStr(rc); break; }
      }
      memset(path, 0, sizeof path);
      strncpy(path, PACKAGE_LR, sizeof path - 1);
      rc = serviceDispatchIn(&lrs, 1, PROGRAM_ID, .buffer_attrs = {SfBufferAttr_HipcAutoSelect | SfBufferAttr_In}, .buffers = {{path, sizeof path}});
      note("lr redirect: %s", R_SUCCEEDED(rc) ? "OK" : rcStr(rc).c_str());
      if (R_FAILED(rc)) { said = "lr redirect: " + rcStr(rc); break; }
    }

    // Launch (pm:shell LaunchProgram).
    const struct {
      u32 flags;
      u32 pad;
      NcmProgramLocation loc;
    } in = {0, 0, {PROGRAM_ID, NcmStorageId_BuiltInSystem, {}}};
    pid = 0;
    if (R_FAILED(rc = serviceDispatchInOut(&pm, 0, in, pid))) { said = "launch: " + rcStr(rc); break; }
    note("launched as process %llu", (unsigned long long)pid);

    // Its "mig:usr": registered in service space set 1 at once. Asked in that
    // space first, then plainly; each on a fresh SM session from HEN.
    svcSleepThread(500000000ULL);
    std::string tried;
    for (int way = 0; way < 2 && migH == INVALID_HANDLE; way++) {
      Lookup* l = new Lookup;
      l->inSpace = way == 0;
      if (R_FAILED(rc = henGetServiceManager(&hen, &l->sm))) { delete l; tried += " (no SM session: " + rcStr(rc) + ")"; continue; }
      const char* how = way == 0 ? "in space 1" : "plainly";
      if (!lookupWithTimeout(l, 3000)) { tried += std::string(" ") + how + ": no answer;"; note("its mig:usr %s: no answer", how); continue; }  // l leaked with its thread
      note("its mig:usr %s: %s", how, R_SUCCEEDED(l->rc) ? "OK" : rcStr(l->rc).c_str());
      if (R_SUCCEEDED(l->rc)) migH = l->out;
      else tried += std::string(" ") + how + ": " + rcStr(l->rc) + ";";
      svcCloseHandle(l->sm);
      delete l;
    }
    if (migH == INVALID_HANDLE) { said = "the new plugin couldn't be reached:" + tried; serviceDispatchIn(&pm, 1, pid); break; }
    serviceCreate(&mig, migH);
    migH = INVALID_HANDLE;
    rc = serviceDispatch(&mig, 1, .in_num_handles = 2, .in_handles = {smForPlugin, fsH},
                         .out_handle_attrs = {SfOutHandleAttr_HipcCopy, SfOutHandleAttr_HipcCopy, SfOutHandleAttr_HipcCopy}, .out_handles = hs);
    if (R_FAILED(rc)) { said = "handing over to the new plugin: " + rcStr(rc); serviceDispatchIn(&pm, 1, pid); break; }
    svcSignalEvent(hs[0]);  // go
    serviceClose(&mig);
    s32 idx;
    rc = svcWaitSynchronization(&idx, &hs[1], 1, 5000000000ULL);
    if (R_FAILED(rc)) { said = "the new plugin didn't get ready: " + rcStr(rc); break; }
    said = "started again";
    ok = true;
  } while (false);
  for (Handle h : hs) if (h != INVALID_HANDLE) svcCloseHandle(h);
  for (Handle h : {lrH, pmH, dmH, migH}) if (h != INVALID_HANDLE) svcCloseHandle(h);
  if (fsH != INVALID_HANDLE) svcCloseHandle(fsH);  // the plugin has its copy
  svcCloseHandle(smForPlugin);
  serviceClose(&lrs); serviceClose(&lr); serviceClose(&pm); serviceClose(&dm); serviceClose(&mig);
  svcCloseHandle(smH);
  serviceClose(&hen);
  note("%s", ok ? "running" : ("failed: " + said).c_str());
  if (FILE* f = fopen("sdmc:/kaihen/plugin-status.txt", "w")) {
    fprintf(f, "sw2transfer: %s\n", ok ? "running (started again by the SW2Transfer app)" : ("not started again by the app: " + said).c_str());
    fclose(f);
  }
  return ok;
}

bool pluginCanStart() {
  FILE* f = fopen(PACKAGE, "rb");
  if (!f) return false;
  fclose(f);
  return true;
}
