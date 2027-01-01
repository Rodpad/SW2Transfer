#pragma once

#include <stdbool.h>

#include "notify.h"

/* Both set by notifySetLogger. */
extern NotifyLogger g_logger;
extern bool g_trace_enabled;

/* Sends one line to the homebrew's logger, if there is one. */
__attribute__((format(printf, 1, 2))) void logLine(const char* format, ...);

/* For successful steps. */
#define TRACE(...)                \
    do {                          \
        if (g_trace_enabled) {    \
            logLine(__VA_ARGS__); \
        }                         \
    } while (0)
