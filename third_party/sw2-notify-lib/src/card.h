#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "notify.h"

/* Lays out and draws a notification card. Uses no console API, so that
 * `make preview` can run it on a PC. Use it from one thread. */

#define CARD_MAX_WIDTH_PX 432u
#define CARD_MIN_WIDTH_PX 80u
#define CARD_MIN_HEIGHT_PX 56u
#define CARD_MAX_HEIGHT_PX 168u
/* Card widths are multiples of this, so that a centered card starts on a whole run of
 * image.h. */
#define CARD_WIDTH_STEP_PX 8u
#define CARD_TEXT_MAX_LINES 4u
#define CARD_ICON_SIZE_PX 40u
#define CARD_ICON_BYTES (CARD_ICON_SIZE_PX * CARD_ICON_SIZE_PX * 4u)

/* In a text, each one starts or ends a style and takes no room. */
#define CARD_BOLD_MARK '\x01'
#define CARD_ITALIC_MARK '\x02'

/* Blends one premultiplied RGBA8 color (R in the low byte) over a pixel. It must
 * ignore coordinates outside the image. */
typedef void (*CardBlendPixel)(void* context, uint32_t x_px, uint32_t y_px, uint32_t rgba);

typedef struct {
    const char* start;
    const char* end;
    float width_px;
    bool has_ellipsis;
    /* The styles that a previous line left open. */
    bool starts_bold;
    bool starts_italic;
} CardLine;

/* Points to the texts and the icon of the notification it was made from. */
typedef struct {
    const Notification* notification;
    uint32_t width_px;
    uint32_t height_px;
    uint32_t text_height_px;  // Title, text and progress bar.
    CardLine title;
    CardLine lines[CARD_TEXT_MAX_LINES];
    uint32_t line_count;
    bool has_title;
    bool has_icon;  // An image, or the symbol of a type.
} CardLayout;

/* Forgets the fonts, whose data can then be released. */
void cardClearFonts(void);

/* Adds a TrueType or OpenType font, whose data must stay valid until
 * cardClearFonts. A character comes from the first added font that has it. */
bool cardAddFont(const uint8_t* data);

/* Scales a square RGBA8 image to the size that cardDraw expects. */
void cardScaleIcon(const uint8_t* source_rgba, uint32_t source_size_px,
                   uint8_t scaled_rgba[CARD_ICON_BYTES]);

/* Chooses the size of a card, from its content and max_width_px: long lines wrap, and
 * an ellipsis ends the last one if text remains. An icon must have CARD_ICON_SIZE_PX.
 * Returns false when there is no text or no font. */
bool cardLayOut(const Notification* notification, CardLayout* out_layout);

/* SW2Transfer: how many pixels cardDraw makes of one of the layout, 1 or 1.5. */
void cardSetScale(float scale);

/* left_px and top_px are pixels of the image. */
void cardDraw(const CardLayout* layout, uint32_t left_px, uint32_t top_px, CardBlendPixel blend,
              void* context);
