// SW2Transfer plugin: the IPC service through which the app hands it HEN's
// sessions (see handover.cpp).
#pragma once
#include <switch.h>

// Serves the control session from pluginRuntimeInitializeWithService on a
// thread of its own, until the process ends.
void handoverStart(Handle control);
