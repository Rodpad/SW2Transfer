#pragma once

#include <switch.h>

/* Watches the touch screen without taking its input from the game. */

#define TOUCH_SAMPLE_COUNT 17u  // All that the console keeps.

/* Large, so the caller provides it. */
typedef struct {
    HidTouchScreenState samples[TOUCH_SAMPLE_COUNT];
} TouchBuffer;

/* Returns false when the touch screen is unavailable, which is already logged. */
bool touchOpen(void);

void touchClose(void);

/* SW2Transfer: whether the screenshot button is down. False when it can't be read. */
bool touchCaptureDown(void);

/* SW2Transfer: true while the HOME button is down. False when that can't be told. */
bool touchHomeDown(void);

/* Finds a finger that came down since the last call, or since touchOpen. The position is
 * in pixels of the overlay's image. Call it at least every 50 ms, or it can miss a short
 * touch. Always returns false when the touch screen is not open. */
bool touchFindPress(TouchBuffer* buffer, u32* out_x_px, u32* out_y_px);
