#pragma once
// Updates of the app itself, from the latest GitHub release.
//
// The check reads the latest release (pre-releases are not "latest"), and an
// update downloads its sw2transfer.nro and SHA256SUMS, checks the file's
// SHA-256 and leaves it next to the app as sw2transfer.nro.new. The running
// app's own file is held open (its romfs), so the swap is done on exit, after
// romfsExit: see applyPending().
#include <atomic>
#include <mutex>
#include <string>

namespace updater {

enum State { IDLE, CHECKING, UP_TO_DATE, AVAILABLE, CHECK_FAILED, DOWNLOADING, READY, DOWNLOAD_FAILED };

struct Status {
  State state = IDLE;
  std::string latest;   // "2.1.1" (without the v), once known
  std::string error;    // what failed, for the user
  double progress = 0;  // 0..1 while downloading
};

// Asks for a check, delaySec from now (a call while one runs does nothing).
// Checks and downloads run in work(), called from the app's poller thread:
// no thread of their own.
void checkAsync(double delaySec = 0);
// Asks for the latest release to be downloaded (after a check found one).
void downloadAsync();
// Runs whatever was asked for; blocks while it does.
void work();
// The app is closing: stops a check or download that is running.
void cancel();
Status status();
// True when a is a newer version than b ("2.1.0" vs "2.0.9").
bool newer(const std::string& a, const std::string& b);

// The startup question is not asked again once declined, until the app's own
// version changes (it was updated, one way or another).
bool promptDeclined();
void declinePrompt();

// On exit: put a downloaded update in place of the app's file (romfs must be
// closed). Returns false, with the reason, if it could not; the old app then
// stays as it was.
bool applyPending(const std::string& appPath, std::string& err);
bool pending();  // a verified update is waiting to be put in place

}  // namespace updater
