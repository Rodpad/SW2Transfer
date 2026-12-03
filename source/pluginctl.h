// SW2Transfer app: starts the background plugin again without a console
// restart (after an update, or after it was stopped). See pluginctl.cpp.
#pragma once
#include <string>

// Starts /kaihen/plugins/sw2transfer.nso (nso: its bytes) as kaiHEN's
// bootstrap does at boot. The plugin must not be running. said: what
// happened, for the log and the screen.
bool pluginStart(const std::string& nso, std::string& said);
// Whether pluginStart can work at all: kaiHEN's package for it is there (the
// bootstrap writes it at boot once the plugin has been added).
bool pluginCanStart();
