#pragma once

#include <stddef.h>

/* Memory that the console lends while notifications are on screen, so that homebrew
 * need not reserve it from their start. Only one loan at a time. */

/* Returns page-aligned memory that the display can map, or NULL. Grows the process
 * heap beyond the part that malloc uses. When the console refuses, for example
 * because malloc already has all the memory, takes it from malloc. */
void* loanOpen(size_t size);

/* Gives the memory back. The display must have unmapped it. */
void loanClose(void* memory);
