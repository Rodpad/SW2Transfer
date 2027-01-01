// Draws the plugin's popups with the notification library's own code, over a
// plain picture: popup_preview out.ppm font.ttf [1.5: as at 1920x1080]
#include "../plugin/popup_card.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
extern "C" {
#include "card.h"
#include "markdown.h"
}
enum { MAX_W = 1404, MAX_H = 780 };
static uint32_t W = 936, H = 520;
static uint8_t img[MAX_W * MAX_H * 3];
static void blend(void*, uint32_t x, uint32_t y, uint32_t c) {
  if (x >= W || y >= H) return;
  for (int i = 0; i < 3; i++) { uint8_t& p = img[(y * W + x) * 3 + i]; p = (uint8_t)((c >> 8 * i & 255) + p * (255 - (c >> 24)) / 255); }
}
int main(int argc, char** argv) {
  const float scale = argc > 3 ? (float)atof(argv[3]) : 1;
  W = 936 * scale; H = 520 * scale; if (W > MAX_W || H > MAX_H) return 1;
  cardSetScale(scale);
  FILE* f = fopen(argv[2], "rb"); std::vector<uint8_t> font(4 << 20); if (!f || !fread(font.data(), 1, font.size(), f)) return 1; fclose(f);
  if (!cardAddFont(font.data())) return 1;
  for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) { uint8_t* p = img + (y * W + x) * 3; p[0] = 70 + x / 14; p[1] = 125 - y / 8; p[2] = 140 + y / 10; }
  using N = PopupNumbers;
  N q[8];
  q[0] = {N::RECEIVING, 84.6e6, 4200000000, 18600000000, 7, 12, "2 min 50 s", 50, "3 min 50 s"};
  q[1] = {N::SENDING, 101.2e6, 640000000, 1210000000, 1, 1, "10 s", 7, "3 min 50 s"};
  q[2] = {N::BOTH, 92e6, 3100000000, 52400000000, 1840, 2100, "1 h 30 min", 60, "3 min 50 s"};
  q[3] = {N::RECEIVING, 41.3e6, 910000000, -1, -1, -1, "", 22, "3 min 50 s"};
  q[4] = {N::RECEIVING, 0, 18600000000, 18600000000, 0, 12, "", 224, "3 min 50 s", N::FINISHED, 12, 0};
  q[5] = {N::SENDING, 0, 9000000, 1000000000, 3, 5, "", 9, "3 min 50 s", N::CANCELLED, 2, 0};
  q[6] = {N::RECEIVING, 0, 9000000, 1000000000, 0, 12, "", 90, "3 min 50 s", N::FAILED, 10, 2};
  q[7] = {N::SENDING, 0, 1210000000, 1210000000, 0, 1, "", 12, "3 min 50 s", N::FINISHED, 1, 0};
  uint32_t top[2] = {24, 24};
  for (int i = 0; i < 8; i++) {
    static PopupCard c; popupFill(c, q[i]);
    printf("%s | %s\n", c.title, c.text);
    markdownConvert(c.text);
    CardLayout l; if (!cardLayOut(&c.n, &l)) return 1;
    int col = i >= 4; cardDraw(&l, (col ? 480 : 24) * scale, top[col] * scale, blend, nullptr); top[col] += l.height_px + 12;
  }
  f = fopen(argv[1], "wb"); fprintf(f, "P6 %d %d 255\n", W, H); fwrite(img, W * H * 3, 1, f); fclose(f);
}
