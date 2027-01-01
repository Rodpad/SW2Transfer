#pragma once

#include <switch.h>

#include "image.h"

/* Draws the stacks of leader.h. The library's thread calls these functions. */

#define SCREEN_MARGIN_PX 16u
#define SCREEN_GAP_PX 8u
#define SCREEN_STACK_HEIGHT_PX (SCREEN_HEIGHT_PX - 2 * SCREEN_MARGIN_PX)

/* Animates out the cards that ended and in those that are ready and fit, changes those
 * that were updated, then releases the display once no card is left. Blocks during the
 * animations. While Ultrahand holds the display, hands it the notifications, of which it
 * only shows the texts. Call it often while leaderIsActive(). */
void screenUpdate(void);

/* Returns whether another program held the display at the last attempt to open it. */
bool screenIsBusy(void);

/* Ends the card that the user touched, if any. Returns whether cards can be touched: call
 * it again within TOUCH_POLL_MS then. */
bool screenCheckTouch(void);
#define TOUCH_POLL_MS 33u

/* Hides everything. */
void screenClose(void);
