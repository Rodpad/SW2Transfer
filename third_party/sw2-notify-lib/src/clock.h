#pragma once

#include <switch.h>

/* Milliseconds on the clock that all processes share. */
static inline u64 clockNowMs(void) {
    return armTicksToNs(armGetSystemTick()) / 1000000u;
}

static inline u64 clockMsSince(u64 start_ms) {
    return clockNowMs() - start_ms;
}
