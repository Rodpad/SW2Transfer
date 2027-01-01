#include "notify.h"

#include <stdlib.h>
#include <string.h>
#include <switch.h>

#include "clock.h"
#include "leader.h"
#include "nro_icon.h"
#include "outbox.h"
#include "screen.h"
#include "trace.h"

/* How often the thread tells the leader about this homebrew's notifications. Short enough
 * to keep them there (STACK_LEASE_MS). */
#define ASK_INTERVAL_MS 100u
#define NS_PER_MS 1000000ull

#define THREAD_STACK_BYTES 0x4000u
#define THREAD_PRIORITY 0x2C
#define THREAD_DEFAULT_CORE (-2)

/* The program's arguments, set by libounce. */
extern int __system_argc;
extern char** __system_argv;

static Mutex g_lock;  // Protects g_running.
static bool g_running;
/* Not kernel events: creating one ends the process of an NRO. */
static UEvent g_wake_event;
static UEvent g_stop_event;
static Thread g_thread;

typedef enum {
    Wake_Time,
    Wake_Signal,
    Wake_Stop,
} Wake;

static Wake waitForWork(u64 timeout_ns) {
    s32 index = -1;
    const Result rc = waitMulti(&index, timeout_ns, waiterForUEvent(&g_stop_event),
                                waiterForUEvent(&g_wake_event));
    if (R_VALUE(rc) == KERNELRESULT(TimedOut)) {
        return Wake_Time;
    }
    if (R_FAILED(rc)) {
        logLine("notify: wait failed rc=0x%08x", (unsigned)rc);
        return Wake_Stop;
    }
    return index == 0 ? Wake_Stop : Wake_Signal;
}

static void runThread(void* argument) {
    (void)argument;
    u64 last_ask_ms = 0;
    u64 timeout_ns = UINT64_MAX;
    outboxPrepare();
    for (;;) {
        const Wake wake = waitForWork(timeout_ns);
        if (wake == Wake_Stop) {
            break;
        }
        const bool touchable = screenCheckTouch();
        if (wake == Wake_Signal || clockNowMs() - last_ask_ms >= ASK_INTERVAL_MS) {
            last_ask_ms = clockNowMs();
            outboxUpdate();
        }
        screenUpdate();
        if (screenIsBusy()) {
            outboxDisplayBusy();
        }
        leaderUpdate();
        if (outboxIsEmpty() && !leaderIsActive()) {
            timeout_ns = UINT64_MAX;
        } else {
            timeout_ns = (touchable ? TOUCH_POLL_MS : ASK_INTERVAL_MS) * NS_PER_MS;
        }
    }
    outboxClear();
    // Free the display first: the next leader then finds it available.
    screenClose();
    leaderStop();
}

/* An NRO can leave its own core to the program, so that neither waits for the other. A
 * plugin has a single core. */
static int chooseCore(void) {
    u64 allowed_cores = 0;
    if (envIsNso() ||
        R_FAILED(svcGetInfo(&allowed_cores, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0))) {
        return THREAD_DEFAULT_CORE;
    }
    const u64 other_cores = allowed_cores & ~(1ull << svcGetCurrentProcessorNumber());
    return other_cores != 0 ? 63 - __builtin_clzll(other_cores) : THREAD_DEFAULT_CORE;
}

static Result startThread(void) {
    // Waiting clears the wake event, so a signal sent during the work wakes us again.
    ueventCreate(&g_wake_event, true);
    ueventCreate(&g_stop_event, false);
    const int core = chooseCore();
    Result rc = threadCreate(&g_thread, runThread, NULL, NULL, THREAD_STACK_BYTES,
                             THREAD_PRIORITY, core);
    if (R_FAILED(rc)) {
        return rc;
    }
    TRACE("notify: thread on core %d", core);
    leaderStart(SCREEN_STACK_HEIGHT_PX, SCREEN_GAP_PX, &g_wake_event);
    rc = threadStart(&g_thread);
    if (R_FAILED(rc)) {
        leaderStop();
        threadClose(&g_thread);
    }
    return rc;
}

bool notifyInitialize(void) {
    mutexLock(&g_lock);
    if (!g_running) {
        const Result rc = startThread();
        g_running = R_SUCCEEDED(rc);
        if (!g_running) {
            logLine("notify: start failed rc=0x%08x", (unsigned)rc);
        }
    }
    const bool running = g_running;
    mutexUnlock(&g_lock);
    return running;
}

static bool hasText(const Notification* notification) {
    return notification != NULL && notification->text != NULL && notification->text[0] != '\0';
}

NotifyId notifyShow(const Notification* notification) {
    if (!hasText(notification)) {
        return 0;
    }
    mutexLock(&g_lock);
    const NotifyId id = g_running ? outboxShow(notification) : 0;
    if (id != 0) {
        ueventSignal(&g_wake_event);
    }
    mutexUnlock(&g_lock);
    return id;
}

bool notifyUpdate(NotifyId id, const Notification* notification) {
    // No signal: the thread is awake while there are notifications.
    return hasText(notification) && outboxChange(id, notification);
}

NotifyState notifyGetState(NotifyId id) {
    return outboxGetState(id);
}

void notifyClose(NotifyId id) {
    outboxClose(id);
}

bool notifySetDefaults(const Notification* defaults) {
    return outboxSetDefaults(defaults);
}

bool notifyUseNroIcon(void) {
    // The menu passes the path of the NRO as its first argument.
    if (envIsNso() || __system_argc < 1 || __system_argv[0] == NULL) {
        return false;
    }
    u8* icon = malloc(CARD_ICON_BYTES);
    const bool found =
        icon != NULL && nroIconLoad(__system_argv[0], icon) && outboxSetDefaultIcon(icon);
    free(icon);
    if (!found) {
        logLine("notify: no icon in %s", __system_argv[0]);
    }
    return found;
}

bool notifyHandleCommand(uint32_t command_id, const void* input, size_t input_size, void* output,
                        size_t* output_size) {
    if (command_id != PROTOCOL_COMMAND || input == NULL || input_size < sizeof(Request)) {
        return false;
    }
    Request request;
    Reply reply;
    memcpy(&request, input, sizeof(request));
    if (!leaderHandle(&request, &reply)) {
        return false;
    }
    memcpy(output, &reply, sizeof(reply));
    *output_size = sizeof(reply);
    return true;
}

void notifySetLogger(NotifyLogger logger, bool verbose) {
    g_logger = logger;
    g_trace_enabled = verbose;
}

void notifyExit(void) {
    mutexLock(&g_lock);
    const bool was_running = g_running;
    g_running = false;
    mutexUnlock(&g_lock);
    if (!was_running) {
        return;
    }
    ueventSignal(&g_stop_event);
    threadWaitForExit(&g_thread);
    threadClose(&g_thread);
    (void)outboxSetDefaults(NULL);
}
