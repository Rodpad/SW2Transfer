// SW2Transfer background plugin: the wrapper. kaiHEN starts this small NSO
// at boot from /kaihen/plugins/sw2transfer.nso. It loads the real plugin, the
// "core" (/switch/sw2transfer/plugin/sw2transfer-core.nro: the HTTP and FTP
// server, plugin/plugin_main.cpp), into its own process and runs it, as
// kaiHEN's hbloader runs an NRO: RO maps it (ldr:ro LoadNro) and the core
// gets the homebrew loader ABI (its heap, the SM and FS sessions).
//
// When the core returns, the wrapper looks for the restart request
// (/switch/sw2transfer/plugin-restart): if it is there, it unloads the core
// and loads the core file again, which the app may just have replaced. So an
// updated plugin runs without a console restart, on any kaiHEN that has RO
// (kaiHEN does not see anything: its process keeps running). Without the
// request, the core was stopped (Stop in the app): the process ends, as
// before.
//
// Following kaihen#53 (comment 7424372007: "a wrapper plugin that maps and
// calls your actual plugin") and ounce-hbloader's switch2/clean_main.cpp.
// The wrapper changes rarely; a new wrapper needs a kaiHEN restart.
//
// kaiHEN versions: this starts on 20261201.1 and on 1.0.0. From 1.0.0 (HEN
// protocol 15) kaiHEN can stop and reload its plugins. It ends one at once
// unless the plugin accepts its request to exit, so this publishes a plugin
// service that does, and passes the request on to the core, which cancels its
// transfers and cleans up. Older versions never send that request.
#include <switch.h>
#include <kaihen/plugin.h>
#include <string.h>
#include <stdarg.h>
#include <stdio.h>
#include "buildid.h"

extern "C" {
// The core's runtime keeps its own copy of everything, so the wrapper keeps
// little: no applet, its heap is set below.
u32 __nx_applet_type = AppletType_None;
size_t __nx_heap_size = 0;
u32 __nx_fs_num_sessions = 1;
void __appInit(void) {}
void __appExit(void) {}
int sw2CallOnStack(int (*fn)(void), void* stack_top);
u32 sw2EnterCore(const ConfigEntry* entries, u64 return_handle, u64 entry, void* stack_top);
extern char* fake_heap_start;
extern char* fake_heap_end;
}

namespace {

const char* CORE_PATH = "/switch/sw2transfer/plugin/sw2transfer-core.nro";
const char* RESTART_PATH = "/switch/sw2transfer/plugin-restart";
const char* RUNNING_PATH = "/switch/sw2transfer/plugin-running.txt";
const char* LOG_PATH = "/switch/sw2transfer/plugin-wrapper-log.txt";
const char* LOG_PREVIOUS_PATH = "/switch/sw2transfer/plugin-wrapper-log-previous.txt";
// The boot guard. The wrapper creates it before it runs the core; the core
// removes it once its network is up, and creates it again just before it
// returns; the wrapper removes it once the core has returned and is
// unloaded. So it is only there at boot when a core run did not get that
// far (the console crashed or was switched off in it): then the wrapper does
// not load the core, and the console starts without it. Installing the
// plugin from the app removes it, to try again.
const char* GUARD_PATH = "/switch/sw2transfer/plugin-guard";
// At boot the core starts this long after the wrapper is ready, so that
// kaiHEN has finished starting before the core runs.
const u64 BOOT_DELAY_NS = 10000000000ULL;
const size_t PAGE = 0x1000;
const size_t WRAPPER_HEAP = 512u << 10;  // the wrapper's own malloc
const size_t CORE_HEAP_MIN = 4u << 20;   // less than this and the core is not started

// The process heap: the wrapper's 512 KB first, then the core's image (the NRO
// and its BSS, which RO maps elsewhere), then the core's heap.
u8* g_heapBase = nullptr;
size_t g_heapSize = 0;

alignas(16) u8 g_coreStack[0x40000];
// The wrapper's own stack: kaiHEN 1.0.0 gives the main thread only 8 KiB.
alignas(16) u8 g_wrapperStack[0x8000];

// kaiHEN's request to exit (see the top); INVALID_HANDLE when this kaiHEN
// runtime has none. It stays signaled once kaiHEN has asked.
Handle g_exitEvent = INVALID_HANDLE;
// Waits up to ns, or until kaiHEN asks the plugin to exit: true then.
bool exitAsked(u64 ns = 0) {
  if (g_exitEvent != INVALID_HANDLE) return R_SUCCEEDED(svcWaitSynchronizationSingle(g_exitEvent, ns));
  if (ns) svcSleepThread(ns);
  return false;
}
#if HEN_PROTOCOL_VERSION >= 15
PluginService g_service;
// The service has no commands of its own: it is there for the exit request.
Result noCommands(u32, const void*, size_t, void*, size_t* outSize, void*) {
  *outSize = 0;
  return KAIHEN_RESULT_UNKNOWN_COMMAND;
}
#endif
// kaiHEN's SM and FS sessions, and the exit request. HEN waits for answers on
// the control session once the plugin is ready, so the service has to run by
// then: without it the plugin does not start.
Result runtimeOpen(Handle* ready) {
#if HEN_PROTOCOL_VERSION >= 15
  Handle control = INVALID_HANDLE;
  Result rc = pluginRuntimeInitializeWithService(ready, &control);
  if (R_FAILED(rc)) return rc;
  rc = pluginServiceStart(&g_service, control, noCommands, nullptr);
  if (R_FAILED(rc)) { pluginRuntimeExit(); return rc; }
  if (R_FAILED(pluginServiceAcceptExit(&g_service, &g_exitEvent))) g_exitEvent = INVALID_HANDLE;
  return 0;
#else
  return pluginRuntimeInitialize(ready);
#endif
}
void runtimeClose() {
#if HEN_PROTOCOL_VERSION >= 15
  g_exitEvent = INVALID_HANDLE;  // the service closes it
  pluginServiceStop(&g_service);
#endif
  pluginRuntimeExit();
}

// libnx keeps its ThreadVars (the reent and thread pointers) in TLS
// 0x100..0x200; the core's runtime replaces them with its own. Restored after
// the core returns, as hbloader does.
const size_t SAVED_TLS_OFFSET = 0x100, SAVED_TLS_SIZE = 0x100;
u8 g_savedTls[SAVED_TLS_SIZE];

FsFileSystem g_sd;
bool g_sdOpen = false;

u64 nameU64(const char* name) {
  SmServiceName n = smEncodeName(name);
  u64 v = 0;
  memcpy(&v, &n, sizeof v);
  return v;
}

size_t pageAlign(size_t n) { return (n + PAGE - 1) & ~(PAGE - 1); }

// A line in the wrapper's log (kept apart from plugin-log.txt, which each
// core run replaces).
void wlog(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void wlog(const char* fmt, ...) {
  if (!g_sdOpen) return;
  char line[256];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(line, sizeof line - 1, fmt, ap);
  va_end(ap);
  if (n < 0) return;
  if (n > (int)sizeof line - 2) n = sizeof line - 2;
  line[n++] = '\n';
  fsFsCreateFile(&g_sd, LOG_PATH, 0, 0);
  FsFile f;
  if (R_FAILED(fsFsOpenFile(&g_sd, LOG_PATH, FsOpenMode_Write | FsOpenMode_Append, &f))) return;
  s64 size = 0;
  fsFileGetSize(&f, &size);
  fsFileWrite(&f, size, line, n, FsWriteOption_Flush);
  fsFileClose(&f);
}

bool exists(const char* path) {
  FsDirEntryType t;
  return R_SUCCEEDED(fsFsGetEntryType(&g_sd, path, &t)) && t == FsDirEntryType_File;
}

// Reads the core's NRO image (without its assets) to the start of the free
// heap. out: the header.
Result readCore(u8* staging, size_t capacity, NroHeader* out) {
  FsFile f;
  Result rc = fsFsOpenFile(&g_sd, CORE_PATH, FsOpenMode_Read, &f);
  if (R_FAILED(rc)) return rc;
  s64 fileSize = 0;
  u64 n = 0;
  rc = fsFileGetSize(&f, &fileSize);
  const size_t head = sizeof(NroStart) + sizeof(NroHeader);
  if (R_SUCCEEDED(rc) && (fileSize < (s64)head || capacity < head)) rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
  if (R_SUCCEEDED(rc)) rc = fsFileRead(&f, 0, staging, head, 0, &n);
  if (R_SUCCEEDED(rc) && n != head) rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
  if (R_SUCCEEDED(rc)) {
    memcpy(out, staging + sizeof(NroStart), sizeof *out);
    if (out->magic != NROHEADER_MAGIC || !out->size || out->size > (u64)fileSize || out->size > capacity ||
        ((out->size | out->bss_size) & (PAGE - 1)))
      rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
  }
  for (u64 off = 0; R_SUCCEEDED(rc) && off < out->size; off += n) {
    u64 want = out->size - off < 0x10000 ? out->size - off : 0x10000;
    rc = fsFileRead(&f, off, staging + off, want, 0, &n);
    if (R_SUCCEEDED(rc) && n != want) rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
  }
  fsFileClose(&f);
  return rc;
}

// Loads the core, runs it until it returns, and unloads it.
Result runCore() {
  u8* staging = g_heapBase + WRAPPER_HEAP;
  const size_t capacity = g_heapSize - WRAPPER_HEAP;
  NroHeader h;
  Result rc = readCore(staging, capacity, &h);
  if (R_FAILED(rc)) { wlog("cannot read %s: 0x%x", CORE_PATH, rc); return rc; }
  const size_t image = pageAlign((size_t)h.size + h.bss_size);
  if (image + CORE_HEAP_MIN > capacity) { wlog("the core (%u KB) leaves too little heap", (unsigned)(image >> 10)); return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory); }
  memset(staging + h.size, 0, h.bss_size);

  u64 base = 0;
  rc = ldrRoLoadNro(&base, (u64)staging, h.size, (u64)(staging + h.size), h.bss_size);
  if (R_FAILED(rc)) { wlog("RO could not map the core: 0x%x", rc); return rc; }

  // The core's environment, as the homebrew loader gives it to an NRO.
  // The core shares this process's handles, so it can wait on the event itself.
  static char argv[64];
  snprintf(argv, sizeof argv, "sw2transfer-core --wrapper --exit-event=%u", (unsigned)g_exitEvent);
  static ConfigEntry entries[12];
  int i = 0;
  auto add = [&](u32 key, u32 flags, u64 a, u64 b) { entries[i].Key = key; entries[i].Flags = flags; entries[i].Value[0] = a; entries[i].Value[1] = b; i++; };
  add(EntryType_MainThreadHandle, EntryFlag_IsMandatory, envGetMainThreadHandle(), 0);
  add(EntryType_OverrideHeap, EntryFlag_IsMandatory, (u64)(staging + image), capacity - image);
  add(EntryType_Argv, 0, 0, (u64)argv);
  add(EntryType_SyscallAvailableHint, 0, UINT64_MAX, UINT64_MAX);
  add(EntryType_SyscallAvailableHint2, 0, UINT64_MAX, 0);
  // The SM session from kaiHEN's bootstrap (HEN's SM proxy) and the FS root:
  // the core's runtime uses them without closing them (they stay ours).
  // The core gets a copy of the FS root of its own each run, as hbloader
  // gives each NRO (closed again below); the SM session is the plugin's
  // (the core's runtime does not close an override).
  Handle sm = smGetServiceOverride(smEncodeName("sm:"));
  Handle root = smGetServiceOverride(smEncodeName("fsp-srv"));
  Handle fs = INVALID_HANDLE;
  if (root != INVALID_HANDLE) {
    Result crc = cmifCloneCurrentObject(root, &fs);
    if (R_FAILED(crc)) { wlog("could not copy the FS root: 0x%x", crc); fs = INVALID_HANDLE; }
  }
  if (sm == INVALID_HANDLE || fs == INVALID_HANDLE) {
    wlog("no SM or FS session to give the core: not starting it");
    if (fs != INVALID_HANDLE) svcCloseHandle(fs);
    ldrRoUnloadNro(base);
    return MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
  }
  add(EntryType_OverrideService, 0, nameU64("sm:"), sm);
  add(EntryType_OverrideService, 0, nameU64("fsp-srv"), fs);
  if (hosversionGet()) add(EntryType_HosVersion, 0, hosversionGet(), 0);
  add(EntryType_EndOfList, 0, 0, 0);

  wlog("core: %u KB at 0x%llx, heap %u MB", (unsigned)(h.size >> 10), (unsigned long long)base, (unsigned)((capacity - image) >> 20));
  u8* tls = (u8*)armGetTls();
  memcpy(g_savedTls, tls + SAVED_TLS_OFFSET, SAVED_TLS_SIZE);
  fsFsCreateFile(&g_sd, GUARD_PATH, 0, 0);  // only from here can a run take the console down
  wlog("entering the core");
  // The core returns here through its C runtime's exit. Anything it leaves
  // open past its own FS/SM teardown (a FILE, a thread, a destructor that
  // writes) runs after FS is gone and halts the console: see leave() in
  // plugin_main.cpp before changing how the core ends.
  sw2EnterCore(entries, UINT64_MAX, base, g_coreStack + sizeof g_coreStack);
  memcpy(tls + SAVED_TLS_OFFSET, g_savedTls, SAVED_TLS_SIZE);
  wlog("the core returned");
  svcCloseHandle(fs);

  rc = ldrRoUnloadNro(base);
  wlog("unloaded: 0x%x", rc);
  if (R_SUCCEEDED(rc)) fsFsDeleteFile(&g_sd, GUARD_PATH);  // the run ended safely
  return rc;
}

}  // namespace

extern "C" void __libnx_initheap(void) {
  // As the plugin before (plugin_main.cpp): ask for less when the console
  // has less, rather than stop the boot. The core gets all but 512 KB and its
  // image; it sizes its buffers to what it gets. 14 MB keeps the process
  // under 16 (what goes where: Makefile.plugin). In steps of 2 MB.
  static const size_t tries[] = {14u << 20, 12u << 20, 10u << 20, 8u << 20, 6u << 20};
  for (size_t sz : tries) {
    void* addr = nullptr;
    if (R_SUCCEEDED(svcSetHeapSize(&addr, sz))) {
      g_heapBase = (u8*)addr;
      g_heapSize = sz;
      fake_heap_start = (char*)addr;
      fake_heap_end = (char*)addr + WRAPPER_HEAP;
      return;
    }
  }
  svcExitProcess();  // no memory at all: leave quietly rather than crash the boot
}

static int wrapperMain() {
  Handle ready;
  if (R_FAILED(runtimeOpen(&ready))) return 1;
  if (R_FAILED(fsInitialize()) || R_FAILED(fsOpenSdCardFileSystem(&g_sd))) {
    svcSignalEvent(ready);
    runtimeClose();
    return 1;
  }
  g_sdOpen = true;
  // A new log each boot; the last boot's is kept (it shows how a crash ended).
  fsFsDeleteFile(&g_sd, LOG_PREVIOUS_PATH);
  if (R_FAILED(fsFsRenameFile(&g_sd, LOG_PATH, LOG_PREVIOUS_PATH))) fsFsDeleteFile(&g_sd, LOG_PATH);
  wlog("SW2Transfer plugin wrapper " APP_VERSION " (build " BUILD_ID "), heap %u MB", (unsigned)(g_heapSize >> 20));
  fsFsDeleteFile(&g_sd, RESTART_PATH);  // left from before the console restarted
  fsFsDeleteFile(&g_sd, RUNNING_PATH);  // the core writes it once it runs
  // Ready before anything that could go wrong: a crash after this does not
  // stop kaiHEN's startup.
  svcSignalEvent(ready);
  if (exists(GUARD_PATH)) {
    wlog("the last run of the core did not finish starting or stopping (plugin-guard is there): "
         "not loading it; install the plugin from the app to try again");
    fsFsClose(&g_sd);
    fsExit();
    runtimeClose();
    return 0;
  }
  {
    u64 program = 0, cores = 0;
    svcGetInfo(&program, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&cores, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
    wlog("built for HEN protocol %d, running as %016llx, cores 0x%llx, exit requests %s", HEN_PROTOCOL_VERSION,
         (unsigned long long)program, (unsigned long long)cores, g_exitEvent != INVALID_HANDLE ? "on" : "off");
  }
  const bool leaving = exitAsked(BOOT_DELAY_NS);
  if (leaving) wlog("kaiHEN asked the plugin to exit before the core started");
  Result rc = leaving ? 0 : ldrRoInitialize();
  if (!leaving) wlog("ldr:ro: 0x%x", rc);
  if (!leaving && R_SUCCEEDED(rc)) {
    for (int runs = 1;; runs++) {
      if (R_FAILED(runCore())) break;
      if (exitAsked()) { wlog("kaiHEN asked the plugin to exit: ending"); break; }
      if (!exists(RESTART_PATH)) { wlog("the core stopped (no restart asked for): ending"); break; }
      fsFsDeleteFile(&g_sd, RESTART_PATH);
      wlog("restart %d: loading the core again", runs);
    }
    ldrRoExit();
  }
  fsFsDeleteFile(&g_sd, RUNNING_PATH);
  fsFsClose(&g_sd);
  fsExit();
  runtimeClose();
  return 0;
}

int main(int, char**) { return sw2CallOnStack(wrapperMain, g_wrapperStack + sizeof g_wrapperStack); }
