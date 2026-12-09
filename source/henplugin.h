// Starting the background plugin through kaiHEN while the console runs, so an
// added or updated plugin works without a console restart (app only).
#pragma once
#include <string>

namespace henplugin {
// Whether this kaiHEN can start plugins while the console runs (kaiHEN from
// December 2026 on; older ones start plugins only at the console's start).
// Asked once, then remembered. why: what it answered when it can't.
bool available(std::string* why = nullptr);
// Starts /kaihen/plugins/sw2transfer.nso, which must not be running (stop it
// first). Waits for kaiHEN's outcome, up to about 30 seconds (kaiHEN first
// waits for a game that is starting). said: what happened, for the log and
// the screen.
bool start(std::string& said);
}  // namespace henplugin
