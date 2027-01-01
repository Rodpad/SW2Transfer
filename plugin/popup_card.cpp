#include "popup_card.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

namespace {
const uint32_t RECEIVE_COLOR = NOTIFY_RGB(0x4f, 0xa3, 0xff), SEND_COLOR = NOTIFY_RGB(0x5b, 0xd1, 0x7a);  // as on the app's screen
enum { ICON = 40 };

// How much of a pixel lies inside a shape, from the distance to its edge.
float cover(float d) { return d <= -0.5f ? 1 : d >= 0.5f ? 0 : 0.5f - d; }
// Distance to a line from a to b with round ends.
float line(float x, float y, float ax, float ay, float bx, float by, float half) {
  const float vx = bx - ax, vy = by - ay;
  float t = ((x - ax) * vx + (y - ay) * vy) / (vx * vx + vy * vy);
  t = t < 0 ? 0 : t > 1 ? 1 : t;
  return hypotf(x - ax - t * vx, y - ay - t * vy) - half;
}
float arrow(float x, float y, float cx, bool down, float size) {
  if (!down) y = ICON - y;
  const float tip = 20 + size, tail = 20 - size, wing = size * 0.72f;
  return fminf(line(x, y, cx, tail, cx, tip, 1.7f),
               fminf(line(x, y, cx - wing, tip - wing, cx, tip, 1.7f), line(x, y, cx + wing, tip - wing, cx, tip, 1.7f)));
}
// A disc in the direction's colour with an arrow: down into the Switch, up out
// of it, or both. Drawn once each.
const uint8_t* picture(PopupNumbers::Direction dir) {
  static uint8_t pixels[3][ICON * ICON * 4];
  static bool drawn[3];
  uint8_t* out = pixels[dir];
  if (drawn[dir]) return out;
  const uint32_t color = dir == PopupNumbers::SENDING ? SEND_COLOR : RECEIVE_COLOR;
  for (int i = 0; i < ICON * ICON; i++) {
    const float x = i % ICON + 0.5f, y = i / ICON + 0.5f;
    const float d = dir == PopupNumbers::BOTH ? fminf(arrow(x, y, 13.5f, true, 7), arrow(x, y, 26.5f, false, 7))
                                              : arrow(x, y, 20, dir == PopupNumbers::RECEIVING, 9);
    const float a = cover(d);
    // Dark on the bright colours: easier to read than white.
    const uint8_t ink[3] = {0x10, 0x16, 0x24};
    for (int c = 0; c < 3; c++) out[i * 4 + c] = (uint8_t)((color >> (16 - 8 * c) & 0xFF) * (1 - a) + ink[c] * a + 0.5f);
    out[i * 4 + 3] = (uint8_t)(255 * cover(hypotf(x - 20, y - 20) - 19.5f) + 0.5f);
  }
  drawn[dir] = true;
  return out;
}

void add(PopupCard& c, const char* s) {
  const size_t n = strlen(c.text);
  snprintf(c.text + n, sizeof c.text - n, "%s", s);
}
// "1 file", "1,840 files".
// (with a line above it, four lines even when a wide font breaks the path in two: all a card has)
const char* LOG = "Check the log for further info:\n" POPUP_LOG_PATH;
const char* files(char (&out)[24], int n) {
  if (n < 1000) snprintf(out, sizeof out, "%d %s", n, n == 1 ? "file" : "files");
  else if (n < 1000000) snprintf(out, sizeof out, "%d,%03d files", n / 1000, n % 1000);
  else snprintf(out, sizeof out, "%d files", n);
  return out;
}
}  // namespace

void popupBytes(char* out, size_t size, int64_t bytes) {
  static const char* units[] = {"KB", "MB", "GB", "TB"};
  double v = (bytes < 0 ? 0 : bytes) / 1000.0;
  int u = 0;
  while (v >= 999.5 && u < 3) { v /= 1000; u++; }
  // One decimal only where it says something: 4.2 GB, 640 MB.
  snprintf(out, size, u >= 1 && v < 99.95 ? "%.1f %s" : "%.0f %s", v, units[u]);
}

void popupFill(PopupCard& c, const PopupNumbers& q) {
  static const char* DOT = "  \xC2\xB7  ";
  char a[32], b[32], f[24], line[96];
  c.text[0] = 0;
  c.n = Notification{};
  c.n.title = c.title;
  c.n.text = c.text;
  c.n.markdown = true;
  c.n.max_width_px = 432;
  c.n.icon_rgba = picture(q.direction);
  c.n.icon_size_px = ICON;
  c.n.colors.accent = q.direction == PopupNumbers::SENDING ? SEND_COLOR : RECEIVE_COLOR;
  const bool rx = q.direction == PopupNumbers::RECEIVING, tx = q.direction == PopupNumbers::SENDING;

  if (q.end != PopupNumbers::RUNNING) {
    const char* verb = rx ? "received" : tx ? "sent" : "transferred";
    popupBytes(a, sizeof a, q.done);
    c.n.icon_rgba = nullptr;  // the type's own symbol
    c.n.colors.accent = 0;
    if (q.end == PopupNumbers::FINISHED) {
      c.n.type = NotifyType_Success;
      if (q.filesDone > 0) snprintf(c.title, sizeof c.title, "%s %s", files(f, q.filesDone), verb);
      else snprintf(c.title, sizeof c.title, "Transfer finished");
      snprintf(c.text, sizeof c.text, "**%s** in %s", a, q.took);
      if (q.elapsed >= 1) {
        popupBytes(b, sizeof b, (int64_t)(q.done / q.elapsed));
        snprintf(line, sizeof line, "%s%s/s", DOT, b);
        add(c, line);
      }
    } else if (q.end == PopupNumbers::CANCELLED) {
      c.n.type = NotifyType_Warning;
      snprintf(c.title, sizeof c.title, "Transfer cancelled");
      if (q.filesDone > 0) snprintf(c.text, sizeof c.text, "%s %s before cancellation", files(f, q.filesDone), verb);
      else snprintf(c.text, sizeof c.text, "No files %s before cancellation", verb);
      add(c, "\n");
      add(c, LOG);
    } else {
      c.n.type = NotifyType_Error;
      const int all = q.filesTotal > 0 ? q.filesTotal : q.filesDone + q.filesFailed;
      if (q.filesFailed > 0 && all > q.filesFailed) snprintf(c.title, sizeof c.title, "%d of %s not %s", q.filesFailed, files(f, all), verb);
      else if (q.filesFailed > 0) snprintf(c.title, sizeof c.title, "%s not %s", files(f, q.filesFailed), verb);
      else snprintf(c.title, sizeof c.title, "Transfer stopped");
      add(c, LOG);
    }
    return;
  }

  const char* verb = rx ? "Receiving" : tx ? "Sending" : "Receiving and sending";
  if (q.filesTotal > 0) snprintf(c.title, sizeof c.title, "%s %s", verb, files(f, q.filesTotal));
  else snprintf(c.title, sizeof c.title, "%s files", verb);
  // First line: how fast, how much. Second: how many files, how long.
  popupBytes(a, sizeof a, (int64_t)q.speed);
  if (q.speed >= 1000) snprintf(c.text, sizeof c.text, "**%s/s**%s", a, DOT);
  popupBytes(a, sizeof a, q.done);
  if (q.total > 0) { popupBytes(b, sizeof b, q.total); snprintf(line, sizeof line, "%s of %s", a, b); }
  else snprintf(line, sizeof line, "%s so far", a);
  add(c, line);
  // "7 files, 3 min 10 s left"
  if (q.filesLeft >= 0 || q.eta[0]) add(c, "\n");
  if (q.filesLeft >= 0) add(c, files(f, q.filesLeft));
  if (q.filesLeft >= 0 && q.eta[0]) add(c, ", ");
  if (q.eta[0]) { snprintf(line, sizeof line, "**%s**", q.eta); add(c, line); }
  if (q.filesLeft >= 0 || q.eta[0]) add(c, " left");
  if (q.total > 0) { c.n.progress = (uint64_t)(q.done < 0 ? 0 : q.done); c.n.progress_total = (uint64_t)q.total; }
}
