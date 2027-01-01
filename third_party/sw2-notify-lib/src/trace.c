#include "trace.h"

#include "format.h"

#define LINE_BYTES 256

NotifyLogger g_logger;
bool g_trace_enabled;

void logLine(const char* format, ...) {
    const NotifyLogger logger = g_logger;
    if (logger == NULL) {
        return;
    }
    char line[LINE_BYTES];
    va_list arguments;
    va_start(arguments, format);
    (void)formatTextList(line, sizeof(line), format, arguments);
    va_end(arguments);
    logger(line);
}
