#pragma once

#include <stdarg.h>
#include <stdio.h>

/* newlib's versions without floating-point numbers, which are 20 KB smaller. */
#ifdef __SWITCH__
#define formatText sniprintf
#define formatTextList vsniprintf
#else
#define formatText snprintf
#define formatTextList vsnprintf
#endif
