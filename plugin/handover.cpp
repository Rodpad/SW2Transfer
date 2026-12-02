// SW2Transfer plugin: the IPC service it publishes through HEN, so the app can
// hand it HEN's sessions (see sysfs.h: handoverToPlugin / adoptHen).
//
// kaiHEN's own PluginService carries scalar commands only; handles need a
// server of our own (as <kaihen/plugin.h> says). The protocol, as kaiHEN's
// plugin library speaks it:
//   - the control session (from pluginRuntimeInitializeWithService): HEN sends
//     command 0 to get a new client session; we create a session pair, keep
//     the server end and answer with the client end (copied, then closed here);
//   - a client session: command 0 carries copy handles: HEN's fs session, and
//     its loader root if the app had one. Libnx's serviceCreate also asks for
//     the pointer buffer size (control command 3): we have none.
#include "handover.h"
#include "net.h"
#include "sysfs.h"
#include <switch.h>
#include <string.h>

namespace {

const int MAX_CLIENTS = 4;
Handle g_control = INVALID_HANDLE;
Handle g_clients[MAX_CLIENTS];
int g_numClients = 0;
SysThread* g_thread = new SysThread;  // never joined or destroyed: the process ends around it
const Result ERR_BAD = MAKERESULT(Module_Libnx, LibnxError_BadInput);
const Result ERR_FULL = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);

void dropClient(int i) {
  svcCloseHandle(g_clients[i]);
  g_clients[i] = g_clients[--g_numClients];
}

// A CMIF reply in the thread's message buffer.
void makeReply(Result rc, const void* payload, size_t size, Handle copy) {
  u32 words = (u32)((16 + sizeof(CmifOutHeader) + size + 3) / 4);
  HipcRequest r = hipcMakeRequestInline(armGetTls(), .type = 0, .num_data_words = words,
                                        .num_copy_handles = copy != INVALID_HANDLE ? 1u : 0u);
  if (copy != INVALID_HANDLE) r.copy_handles[0] = copy;
  CmifOutHeader* h = (CmifOutHeader*)(((uintptr_t)r.data_words + 15) & ~(uintptr_t)15);
  h->magic = CMIF_OUT_HEADER_MAGIC;
  h->version = 0;
  h->result = rc;
  h->token = 0;
  if (size) memcpy(h + 1, payload, size);
}

void serve() {
  for (;;) {
    Handle hs[1 + MAX_CLIENTS];
    int n = 0;
    hs[n++] = g_control;
    for (int i = 0; i < g_numClients; i++) hs[n++] = g_clients[i];
    s32 idx = -1;
    Result rc = svcReplyAndReceive(&idx, hs, n, INVALID_HANDLE, UINT64_MAX);
    if (R_FAILED(rc)) {
      if (idx > 0 && idx < n) { dropClient(idx - 1); continue; }  // a client went away
      if (rc != KERNELRESULT(ConnectionClosed) && rc != KERNELRESULT(InvalidHandle))
        logf("plugin service: stopped (error 0x%x)", (unsigned)rc);
      return;  // the control session is gone: the plugin is ending
    }
    HipcParsedRequest req = hipcParseRequest(armGetTls());
    Handle from = hs[idx];
    if (req.meta.type == CmifCommandType_Close) {
      for (u32 i = 0; i < req.meta.num_copy_handles; i++) svcCloseHandle(req.data.copy_handles[i]);
      if (idx > 0) dropClient(idx - 1);
      continue;
    }
    const CmifInHeader* in = (const CmifInHeader*)(((uintptr_t)req.data.data_words + 15) & ~(uintptr_t)15);
    Result res = ERR_BAD;
    Handle give = INVALID_HANDLE;
    u32 payload = 0;
    size_t payloadSize = 0;
    u32 kept = 0;  // received handles taken over (the rest are closed)
    if (req.meta.type == CmifCommandType_Control) {
      if (in->command_id == 3) { res = 0; payloadSize = sizeof(u16); }  // QueryPointerBufferSize: 0
    } else if (req.meta.type == CmifCommandType_Request) {
      if (idx == 0) {  // HEN: a new client session
        if (in->command_id == 0) {
          if (g_numClients >= MAX_CLIENTS) res = ERR_FULL;
          else {
            Handle srv = INVALID_HANDLE, cli = INVALID_HANDLE;
            res = svcCreateSession(&srv, &cli, false, 0);
            if (R_SUCCEEDED(res)) { g_clients[g_numClients++] = srv; give = cli; }
          }
        }
      } else if (in->command_id == 0 && req.meta.num_copy_handles >= 1) {  // the app: HEN's sessions
        Handle fs = req.data.copy_handles[0];
        Handle ldr = req.meta.num_copy_handles >= 2 ? req.data.copy_handles[1] : INVALID_HANDLE;
        kept = req.meta.num_copy_handles >= 2 ? 2 : 1;
        sysfs::adoptHen(fs, ldr);
        res = 0;
      }
    }
    for (u32 i = kept; i < req.meta.num_copy_handles; i++) svcCloseHandle(req.data.copy_handles[i]);
    for (u32 i = 0; i < req.meta.num_move_handles; i++) svcCloseHandle(req.data.move_handles[i]);
    makeReply(res, &payload, payloadSize, give);
    s32 unused;
    rc = svcReplyAndReceive(&unused, nullptr, 0, from, 0);  // reply only (times out waiting: expected)
    if (give != INVALID_HANDLE) svcCloseHandle(give);  // HEN has its copy
    if (R_FAILED(rc) && rc != KERNELRESULT(TimedOut) && idx > 0) dropClient(idx - 1);
  }
}

}  // namespace

void handoverStart(Handle control) {
  g_control = control;
  if (!g_thread->start(serve, 0x4000)) logf("plugin service: can't start its thread");
}
