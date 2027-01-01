// Runs plugin/popups.cpp with a clock, a queue and a notification library made
// up here, and prints when popups come and go. Build with
// source/, third_party/sw2-notify-lib/include, plugin/popups.cpp and plugin/popup_card.cpp.
#include "../source/net.h"
#include "../plugin/popups.h"
#include "../plugin/popup_card.h"
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <string>
#include <vector>

static double T = 0;
static QueueInfo Q;
double nowSec() { return T; }
void logf(const char*, ...) {}
void etaText(double, char* out, size_t n) { snprintf(out, n, "3 min"); }
QueueInfo queueInfo() noexcept { return Q; }

struct Ev { double at; bool result; double until; };
static std::vector<Ev> cards;
static bool ultrahand = false;
static bool on() { return !cards.empty() && T < cards.back().until; }
extern "C" {
bool notifyInitialize(void) { return true; }
void notifyExit(void) {}
void notifySetLogger(NotifyLogger, bool) {}
NotifyId notifyShow(const Notification* n) {
  assert(!on());  // never two at once
  cards.push_back({T, n->type != NotifyType_Plain, ultrahand ? T : T + n->duration_ms / 1000.0});
  return (NotifyId)cards.size();
}
bool notifyUpdate(NotifyId id, const Notification* n) {
  if (id != cards.size() || !on()) return false;
  cards.back().until = T + n->duration_ms / 1000.0;
  cards.back().result = n->type != NotifyType_Plain;
  return true;
}
NotifyState notifyGetState(NotifyId id) { return id == cards.size() && on() ? NotifyState_Visible : NotifyState_Ended; }
void notifyClose(NotifyId id) { if (id == cards.size() && on()) cards.back().until = T; }
}

static uint64_t ids = 0;
// A queue of so many seconds; what happens at each quarter second goes in "each".
static void run(double secs, bool known, std::function<void(double)> each = nullptr, QueueInfo::State end = QueueInfo::FINISHED, double after = 10, double moved = -1) {
  Q = {}; Q.id = ++ids; Q.state = QueueInfo::RUNNING; Q.receiving = true; Q.speed = 80e6;
  const double t0 = T; const int64_t total = (int64_t)(secs * 80e6);
  for (; T - t0 < secs; T += 0.25) {
    Q.seconds = T - t0; Q.done = (int64_t)(Q.seconds * 80e6);
    if (known) { Q.total = total; Q.eta = secs - Q.seconds; Q.files = 4; Q.filesLeft = 2; }
    if (each) each(Q.seconds);
    popups::tick();
  }
  Q.state = end; Q.seconds = moved < 0 ? secs : moved; Q.done = total; Q.eta = -1;
  for (const double e = T; T - e < after; T += 0.25) { Q.endedAgo = T - e; popups::tick(); }
}
static void show(const char* what, double t0, size_t want) {
  printf("%-34s", what);
  for (auto& c : cards) printf(" %s%.0f-%.0f", c.result ? "result " : "", c.at - t0, c.until - t0);
  printf("\n");
  if (cards.size() != want) { printf("  expected %zu popups, got %zu\n", want, cards.size()); exit(1); }
  cards.clear(); T += 100;
}

int main(int argc, char** argv) {
  const bool off = argc > 1;  // with a file that turns popups off, any argument
  T = 1000; double t = T;
  run(400, true); show("400 s", t, off ? 0 : 1);
  t = T; run(400, false); show("400 s, total unknown (FTP)", t, off ? 0 : 1);
  t = T; run(8, true); show("8 s", t, off ? 0 : 1);
  t = T; run(1, true); show("1 s", t, 0);
  t = T; run(1, true, nullptr, QueueInfo::FAILED, 40); show("1 s, failed", t, off ? 0 : 1);
  t = T; run(30, true, nullptr, QueueInfo::FAILED, 40); if (!off && cards.back().until - t < 50) { printf("the failed popup went too soon\n"); return 1; } show("30 s, failed", t, off ? 0 : 1);
  t = T; run(30, true, nullptr, QueueInfo::CANCELLED, 40); if (!off && cards.back().until - t < 50) { printf("the cancelled popup went too soon\n"); return 1; } show("30 s, cancelled", t, off ? 0 : 1);
  // Small files, and most of the time spent on a question to the user.
  t = T; run(30, true, nullptr, QueueInfo::CANCELLED, 40, 1); if (!off && cards.back().until - t < 50) { printf("no popup for a cancelled queue of small files\n"); return 1; } show("small files, cancelled at 30 s", t, off ? 0 : 1);
  t = T; run(30, true, nullptr, QueueInfo::FINISHED, 40, 1); if (!off && !cards.back().result) { printf("no result popup\n"); return 1; } show("small files, finished at 30 s", t, off ? 0 : 1);
  t = T; run(1, true, nullptr, QueueInfo::CANCELLED, 40); show("1 s, cancelled", t, off ? 0 : 1);
  t = T; run(400, true, [](double s) { if (s == 6) popups::hide(); }); show("sleep at 6 s", t, off ? 0 : 2);
  t = T; run(400, true, [](double s) { if (s == 5 && on()) cards.back().until = T; }); show("touched away at 5 s", t, off ? 0 : 2);
  t = T; run(0.5, true); Q.id = ++ids; Q.done = 0; Q.seconds = 5; for (int i = 0; i < 8; i++, T++) popups::tick(); show("every file skipped", t, 0);
  ultrahand = true; t = T; run(400, true); show("Ultrahand", t, off ? 0 : 2); ultrahand = false;
}
