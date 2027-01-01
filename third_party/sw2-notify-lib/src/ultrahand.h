#pragma once

#include <switch.h>

#include "protocol.h"

/* Asks Ultrahand to show a notification by writing one of its .notify files.
 * It has no colors, position or progress bar, so only the texts and the type, as a symbol
 * before them, are kept.
 *
 * Success means that the file was written, not that it was shown: Ultrahand must
 * be running, and its user can mute notifications. Fails without writing
 * anything when Ultrahand is not installed or when there is no text.
 * Call it from one thread only. */
Result ultrahandNotify(const NotifyContent* content, u32 duration_ms);
