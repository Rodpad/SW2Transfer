#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "card.h"

/* Reads the icon embedded in an NRO file and scales it for a card. Returns false when
 * the file has no icon that can be read. */
bool nroIconLoad(const char* path, uint8_t scaled_rgba[CARD_ICON_BYTES]);
