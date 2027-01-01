#pragma once

#include <switch.h>

typedef struct {
    char name[64];
    u64 pid;
} HenPlugin;

/* Asks a plugin whether it can lead the stack. Returns true when it can. */
typedef bool (*HenAcceptPlugin)(Service* plugin);

/* Opens the plugin that started first among those that accept(). Fails with
 * LibnxError_NotFound when none does. The caller closes out_session. */
Result henFindFirstPlugin(HenAcceptPlugin accept, Service* out_session, HenPlugin* out_plugin);

/* Opens a plugin that henFindFirstPlugin found earlier, without searching. Fails if that
 * process has exited or no longer passes accept(). */
Result henReopenPlugin(const HenPlugin* plugin, HenAcceptPlugin accept, Service* out_session);

/* Returns whether Ultrahand's loader is running, which holds the display. */
bool henIsUltrahandRunning(void);

/* Opens a session to the service manager with HEN's access rights, which plugins already
 * have but the program that runs NROs lacks. Close it with svcCloseHandle, not
 * serviceClose: the manager must not get a Close request. */
Result henOpenServiceManager(Handle* out_manager);

/* Opens a system service through that session. The caller owns out_session. */
Result henOpenSystemService(Handle manager, const char* name, Handle* out_session);
