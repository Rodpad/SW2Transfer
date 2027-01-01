#include "popups.h"
#include "popup_card.h"
#include "net.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <algorithm>

#ifdef __SWITCH__
// The library asks libounce how the program was started. The core is a
// homebrew program (NRO) to libounce, but runs inside a plugin's process: it has
// the plugin's access to the display (so no session to HEN is needed for it),
// and its heap ends where the process heap ends, so the 10 MB can go right after
// it (loan.c checks that). Makefile.plugin builds the library with these names
// in place of envIsNso and envHasHeapOverride.
extern "C" bool sw2NotifyIsPlugin(void) { return true; }
extern "C" bool sw2NotifyHeapOverride(void) { return false; }
#endif

namespace popups {
namespace {
const char* OFF_FILE = "sdmc:/switch/sw2transfer/plugin-no-popups";
// There from the first popup of a run until it has left the screen (or for 15
// seconds, so that switching the console off later isn't taken for a crash). Still
// there at the next start: the console went down with a popup on the screen, so
// there are no more until this file is deleted.
const char* GUARD_FILE = "sdmc:/switch/sw2transfer/popups-guard";
const double END_S = 6, LOG_S = 20;  // (long enough to read where the log is)
const double UPDATE_S = 1;
const uint32_t LEASE_MS = 5000;  // a card goes by itself when it isn't updated for this long

bool off = true;
bool looked = false, blocked = false;     // the guard file, looked at once
bool started = false, failed = false;     // the library
enum { GUARD_NONE, GUARD_SET, GUARD_DONE } guard = GUARD_NONE;
NotifyId guardCard = 0;
double guardSince = 0;

uint64_t queue = 0;          // the queue the rest is about
bool ended = true;           // its last popup was shown, or isn't wanted
bool told = false;            // how it ended is in the log
bool shown = false;          // this queue had a popup while it ran
bool dismissed = false;      // touched away: nothing until the result
double lastTick = 0, lastSent = 0;
double lingerUntil = 0;      // a popup that names the log stays until then
QueueInfo lingering;
NotifyId card = 0;
bool measured = false, goneTold = false;  // the memory lines in the log, once each
double goneAt = 0;

// What the library has to say, kept for the main loop: its thread has a small
// stack and must not wait for the SD card.
std::mutex linesMu;
char lines[4][160];
int lineCount = 0;
void keepLine(const char* m) {
  std::lock_guard<std::mutex> lk(linesMu);
  if (lineCount < 4) snprintf(lines[lineCount++], sizeof lines[0], "%s", m);
}
void logLines() {
  char copy[4][160]; int n;
  { std::lock_guard<std::mutex> lk(linesMu); n = lineCount; memcpy(copy, lines, sizeof copy); lineCount = 0; }
  for (int i = 0; i < n; i++) logf("popups: %s", copy[i]);
}

bool there(const char* p) { struct stat st; return stat(p, &st) == 0; }

// The library starts with the first popup, not with the console.
bool ready() {
  if (started) return true;
  if (failed) return false;
  notifySetLogger(keepLine, false);
  started = notifyInitialize();
  if (!started) { failed = true; logf("popups: could not start"); }
  return started;
}

PopupNumbers numbers(const QueueInfo& q) {
  PopupNumbers n;
  n.direction = q.receiving && q.sending ? PopupNumbers::BOTH : q.sending ? PopupNumbers::SENDING : PopupNumbers::RECEIVING;
  n.speed = q.speed; n.done = q.done; n.total = q.total;
  n.filesTotal = q.files; n.filesLeft = q.filesLeft;
  n.elapsed = q.seconds;
  etaText(q.eta, n.eta, sizeof n.eta);
  etaText(q.seconds, n.took, sizeof n.took);
  n.filesDone = q.filesDone; n.filesFailed = q.filesFailed;
  n.end = q.state == QueueInfo::FINISHED ? PopupNumbers::FINISHED : q.state == QueueInfo::CANCELLED ? PopupNumbers::CANCELLED
        : q.state == QueueInfo::FAILED ? PopupNumbers::FAILED : PopupNumbers::RUNNING;
  return n;
}

// Changes the card on the screen, or shows a new one (when fresh) if there is none.
bool put(const QueueInfo& q, uint32_t ms, bool fresh) {
  static PopupCard c;
  popupFill(c, numbers(q));
  c.n.duration_ms = ms;
  if (card && notifyUpdate(card, &c.n)) return true;
  card = 0;
  if (!fresh || !ready()) return false;
  if (guard == GUARD_NONE) {
    if (FILE* f = fopen(GUARD_FILE, "w")) fclose(f);
    guard = GUARD_SET;
  }
  card = notifyShow(&c.n);
  if (card && guard == GUARD_SET && !guardCard) { guardCard = card; guardSince = nowSec(); }
  return card != 0;
}

void look() {  // once per queue
  if (!looked) {
    looked = true;
    blocked = there(GUARD_FILE);
    if (blocked) logf("popups: off, the console went down while one was on the screen. Delete popups-guard to turn them on again");
  } else if (blocked && !there(GUARD_FILE)) blocked = false;
  off = blocked || there(OFF_FILE);
}
}  // namespace

void tick() {
  const double now = nowSec();
  if (now - lastTick < UPDATE_S * 0.9) return;
  lastTick = now;
  logLines();
#ifdef __SWITCH__
  if (goneAt && now >= goneAt) {  // once: that the popup's memory went back
    goneAt = 0;
    u64 used = 0; svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    logf("popups: off the screen, %u KB in use", (unsigned)(used >> 10));
  }
#endif
  // The first card came and went (or stayed 15 seconds): popups are safe here.
  if (guard == GUARD_SET && guardCard && (notifyGetState(guardCard) == NotifyState_Ended || now - guardSince > 15)) { remove(GUARD_FILE); guard = GUARD_DONE; }

  if (now < lingerUntil) {
    const double left = lingerUntil - now;
    if (left >= 1 && !put(lingering, (uint32_t)(std::min(left, 10.0) * 1000), false)) lingerUntil = 0;  // touched away
    else return;
  }
  if (lingerUntil) { lingerUntil = 0; card = 0; }

  const QueueInfo q = queueInfo();
  if (q.state == QueueInfo::NONE) return;
  if (q.id != queue) {
    queue = q.id;
    ended = dismissed = told = shown = false;
    look();
    // Over before this first look, some time ago (the plugin's first tick after a rest).
    if (q.state != QueueInfo::RUNNING && q.endedAgo > 10) ended = true;
  }
  if (!ended && !told && q.state == QueueInfo::FAILED) {
    told = true;
    logf("ERROR: %d of %d files could not be transferred. The reasons are in the lines above; if there are none, the computer or phone stopped answering",
         q.filesFailed, std::max(q.files, q.filesDone + q.filesFailed));
  }
  if (!ended && !told && q.state == QueueInfo::CANCELLED) {
    told = true;
    logf("WARNING: the transfer was cancelled: %d of %d files were transferred before cancellation", q.filesDone, std::max(q.files, q.filesDone));
  }
  if (off || ended) return;

  if (q.state != QueueInfo::RUNNING) {
    // Not at once: programs that send one file after the other start again within a moment.
    if (q.endedAgo < 1.5) return;
    ended = true;
    if (measured && !goneAt && !goneTold) { goneTold = true; goneAt = now + LOG_S + 3; }
    // Small things done in a moment need no word, unless they went wrong or were cancelled.
    // (seconds only go to the last byte: a queue can wait for the user much longer than that)
    if (q.seconds < 2 && q.state == QueueInfo::FINISHED && !shown) return;
    if (q.state == QueueInfo::FINISHED && q.done == 0 && q.filesDone == 0) { hide(); return; }  // every file was skipped
    if (q.state != QueueInfo::FINISHED) {
      if (put(q, 10000, true)) { lingering = q; lingerUntil = now + LOG_S; }
      return;
    }
    put(q, (uint32_t)(END_S * 1000), true);
    card = 0;  // it goes by itself
    return;
  }

  // A card that wasn't updated in time (the console slept) ended by itself; one
  // that ended earlier was touched away, or Ultrahand shows it.
  const bool lapsed = now - lastSent > LEASE_MS / 1000.0;
  const bool open = card != 0;
  // The first: once the speed has settled, and not when it is all but over.
  if (!open && (q.seconds < 3 || (q.eta >= 0 && q.eta < 6))) return;
  if (dismissed) return;
#ifdef __SWITCH__
  if (open && !measured && q.seconds > 8) {  // once: what the plugin uses with a popup up
    measured = true;
    u64 used = 0; svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    logf("popups: on the screen, %u KB in use, %s", (unsigned)(used >> 10), memoryReport().c_str());
  }
#endif
  if (put(q, LEASE_MS, !open || lapsed)) { lastSent = now; shown = true; }
  else if (open) dismissed = true;
}

void hide() {
  if (card) notifyClose(card);
  card = 0;
  lingerUntil = 0;
}

void stop() {
  if (started) {
    logf("leaving: popups");
    hide();
    notifyExit();
    started = false;
    logLines();
  }
  if (guard == GUARD_SET) { remove(GUARD_FILE); guard = GUARD_DONE; }
}
}  // namespace popups
