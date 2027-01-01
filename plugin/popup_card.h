// What a popup says: turns the queue's numbers into the title, the text, the
// bar and the picture of a card. No console calls and no memory of its own,
// so the host build can test it and tests/popup_preview.cpp can draw it.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <notify.h>

// The plugin's log (plugin_main.cpp), as the user finds it on the SD card.
#define POPUP_LOG_PATH "/switch/sw2transfer/plugin-log.txt"

struct PopupNumbers {
  enum Direction { RECEIVING, SENDING, BOTH } direction = RECEIVING;  // from the Switch's side
  double speed = 0;                         // bytes per second, all transfers together
  int64_t done = 0, total = -1;             // the whole queue's bytes (total -1: not known)
  int filesLeft = -1, filesTotal = -1;      // (-1: not known)
  char eta[32] = "";                        // "3 min 10 s", from etaText() ("": not known)
  double elapsed = 0;                       // seconds since the queue started
  char took[32] = "";                       // the same in words, once it has ended
  enum End { RUNNING, FINISHED, CANCELLED, FAILED } end = RUNNING;
  int filesDone = 0, filesFailed = 0;       // once it has ended
};

struct PopupCard {
  char title[64];
  char text[160];
  Notification n;  // points at the two above and at a picture: use it before the card goes away
};

void popupFill(PopupCard& c, const PopupNumbers& q);
void popupBytes(char* out, size_t size, int64_t bytes);   // "18.6 GB"
