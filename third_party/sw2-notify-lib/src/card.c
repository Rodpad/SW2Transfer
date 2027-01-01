#include "card.h"

#include <math.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

/* Static, so that a homebrew can link its own copy of stb_truetype. */
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include <stb_truetype.h>

#define MAX_FONTS 6u

#define PADDING_X_PX 16u
#define PADDING_Y_PX 13u
#define CORNER_RADIUS_PX 16.0f
#define BORDER_PX 1u
#define ICON_SIZE_PX CARD_ICON_SIZE_PX
#define ICON_MAX_TOP_PX 19u
#define ICON_GAP_PX 14u
#define SYMBOL_RADIUS_PX 2.0f
/* Close sizes: the title stands out by its weight and color, as in most systems. */
#define TITLE_FONT_PX 20.0f
#define TITLE_LINE_PX 26u
#define BOLD_OFFSET_PX 0.7f
#define ITALIC_SLANT 0.2f  // Horizontal shift for each unit of height.
#define TEXT_FONT_PX 19.0f
#define TEXT_LINE_PX 25u
#define TEXT_MAX_LINES CARD_TEXT_MAX_LINES
#define BAR_HEIGHT_PX 6u
#define BAR_GAP_PX 8u

#define DEFAULT_MAX_WIDTH_PX CARD_MAX_WIDTH_PX
#define SMALLEST_MAX_WIDTH_PX 160u
_Static_assert(2 * PADDING_Y_PX + TITLE_LINE_PX + TEXT_MAX_LINES * TEXT_LINE_PX +
                       BAR_GAP_PX + BAR_HEIGHT_PX <=
                   CARD_MAX_HEIGHT_PX,
               "tallest card");

#define ELLIPSIS 0x2026u
#define REPLACEMENT_CHARACTER 0xFFFDu

typedef struct {
    uint8_t red, green, blue, alpha;
} Color;

static const Color BACKGROUND_COLOR = {0x14, 0x18, 0x26, 0xFF};
static const Color BORDER_COLOR = {0x3A, 0x44, 0x66, 0xFF};
static const Color DISC_COLOR = {0x26, 0x2D, 0x45, 0xFF};
static const Color TEXT_COLOR = {0xC4, 0xCC, 0xE0, 0xFF};
static const Color WHITE = {0xFF, 0xFF, 0xFF, 0xFF};

/* Indexed by NotifyType. */
static const Color TYPE_COLORS[] = {
    [NotifyType_Plain] = {0x6A, 0x78, 0xA6, 0xFF},
    [NotifyType_Success] = {0x2E, 0xA0, 0x6B, 0xFF},
    [NotifyType_Error] = {0xD6, 0x45, 0x55, 0xFF},
    [NotifyType_Warning] = {0xDB, 0x8A, 0x25, 0xFF},
    [NotifyType_Info] = {0x3B, 0x82, 0xE6, 0xFF},
};

typedef struct {
    Color background;
    Color text;
    Color title;
    Color border;
    Color accent;
    Color disc;  // Behind a transparent icon, and the empty part of the progress bar.
} Palette;

typedef struct {
    CardBlendPixel blend;
    void* context;
} Canvas;

/* SW2Transfer: see cardSetScale. The layout stays the same: only cardDraw, and what it calls,
 * works in pixels of the image. */
static float g_scale = 1;
void cardSetScale(float scale) {
    g_scale = scale;
}
static uint32_t scaled(uint32_t layout_px) {
    return (uint32_t)((float)layout_px * g_scale);
}

static stbtt_fontinfo g_fonts[MAX_FONTS];
static size_t g_font_count;

/* Text */

typedef struct {
    bool bold;
    bool italic;
} Style;

/* Returns false for a character to draw. */
static bool applyMark(uint32_t codepoint, Style* style) {
    if (codepoint == CARD_BOLD_MARK) {
        style->bold = !style->bold;
    } else if (codepoint == CARD_ITALIC_MARK) {
        style->italic = !style->italic;
    } else {
        return false;
    }
    return true;
}

/* Invalid bytes become U+FFFD one at a time. */
static uint32_t nextCodepoint(const char** cursor) {
    const uint8_t* bytes = (const uint8_t*)*cursor;
    static const uint32_t smallest[] = {0, 0x80, 0x800, 0x10000};
    uint32_t extra_bytes = 0;
    uint32_t codepoint = bytes[0];
    if (bytes[0] >= 0xF0 && bytes[0] <= 0xF4) {
        extra_bytes = 3;
        codepoint = bytes[0] & 0x07;
    } else if (bytes[0] >= 0xE0 && bytes[0] < 0xF0) {
        extra_bytes = 2;
        codepoint = bytes[0] & 0x0F;
    } else if (bytes[0] >= 0xC0 && bytes[0] < 0xE0) {
        extra_bytes = 1;
        codepoint = bytes[0] & 0x1F;
    } else if (bytes[0] >= 0x80) {
        (*cursor)++;
        return REPLACEMENT_CHARACTER;
    }
    for (uint32_t i = 1; i <= extra_bytes; i++) {
        if ((bytes[i] & 0xC0) != 0x80) {  // Also stops at the final NUL.
            (*cursor)++;
            return REPLACEMENT_CHARACTER;
        }
        codepoint = codepoint << 6 | (bytes[i] & 0x3F);
    }
    if (codepoint < smallest[extra_bytes]) {
        codepoint = REPLACEMENT_CHARACTER;
    }
    *cursor += extra_bytes + 1;
    return codepoint;
}

static const stbtt_fontinfo* findGlyph(uint32_t codepoint,
                                       int* out_glyph) {
    for (size_t i = 0; i < g_font_count; i++) {
        *out_glyph = stbtt_FindGlyphIndex(&g_fonts[i], (int)codepoint);
        if (*out_glyph != 0) {
            return &g_fonts[i];
        }
    }
    return &g_fonts[0];
}

static float advanceWidth(uint32_t codepoint, float font_px) {
    if (codepoint == CARD_BOLD_MARK || codepoint == CARD_ITALIC_MARK) {
        return 0;
    }
    int glyph = 0;
    int advance = 0;
    int left_bearing = 0;
    const stbtt_fontinfo* font = findGlyph(codepoint, &glyph);
    stbtt_GetGlyphHMetrics(font, glyph, &advance, &left_bearing);
    return (float)advance * stbtt_ScaleForMappingEmToPixels(font, font_px);
}

/* Reads one line and returns where the next one starts. Breaks at the last space
 * that fits, or inside a word that is wider than the line. */
static const char* readLine(const char* text, float font_px, float max_width_px,
                            CardLine* out_line) {
    const char* cursor = text;
    const char* space = NULL;
    float width_px = 0;
    float width_at_space_px = 0;
    while (*cursor != '\0' && *cursor != '\n') {
        const char* character = cursor;
        const uint32_t codepoint = nextCodepoint(&cursor);
        const float advance_px = advanceWidth(codepoint, font_px);
        if (codepoint == ' ') {
            space = character;
            width_at_space_px = width_px;
        } else if (width_px + advance_px > max_width_px && character != text) {
            if (space != NULL && space != text) {
                *out_line = (CardLine){.start = text, .end = space, .width_px = width_at_space_px};
                return space + 1;
            }
            *out_line = (CardLine){.start = text, .end = character, .width_px = width_px};
            return character;
        }
        width_px += advance_px;
    }
    *out_line = (CardLine){.start = text, .end = cursor, .width_px = width_px};
    return *cursor == '\n' ? cursor + 1 : cursor;
}

static void addEllipsis(float font_px, float max_width_px, CardLine* line) {
    const float ellipsis_px = advanceWidth(ELLIPSIS, font_px);
    const char* cursor = line->start;
    const char* end = line->start;
    float width_px = 0;
    while (cursor < line->end) {
        const uint32_t codepoint = nextCodepoint(&cursor);
        const float advance_px = advanceWidth(codepoint, font_px);
        if (width_px + advance_px + ellipsis_px > max_width_px) {
            break;
        }
        width_px += advance_px;
        end = cursor;
    }
    line->end = end;
    line->width_px = width_px + ellipsis_px;
    line->has_ellipsis = true;
}

static uint32_t readLines(const char* text, float font_px, float max_width_px, CardLine* lines,
                          uint32_t max_lines) {
    uint32_t count = 0;
    Style style = {0};
    while (*text != '\0' && count < max_lines) {
        CardLine* line = &lines[count];
        const char* cursor = text;
        text = readLine(text, font_px, max_width_px, line);
        line->starts_bold = style.bold;
        line->starts_italic = style.italic;
        while (cursor < text) {
            (void)applyMark(nextCodepoint(&cursor), &style);
        }
        count++;
    }
    if (*text != '\0') {
        addEllipsis(font_px, max_width_px, &lines[count - 1]);
    }
    return count;
}

/* Drawing */

static void blendColor(const Canvas* canvas, int32_t x_px, int32_t y_px, Color color,
                       float coverage) {
    if (x_px < 0 || y_px < 0 || coverage <= 0) {
        return;
    }
    const float alpha = (float)color.alpha / 255.0f * coverage;
    const uint32_t red = (uint32_t)((float)color.red * alpha + 0.5f);
    const uint32_t green = (uint32_t)((float)color.green * alpha + 0.5f);
    const uint32_t blue = (uint32_t)((float)color.blue * alpha + 0.5f);
    const uint32_t alpha_byte = (uint32_t)(255.0f * alpha + 0.5f);
    canvas->blend(canvas->context, (uint32_t)x_px, (uint32_t)y_px,
                  red | green << 8 | blue << 16 | alpha_byte << 24);
}

/* Distance from a point to the outline of a rounded rectangle, negative inside. */
static float outlineDistance(float x_px, float y_px, float width_px, float height_px,
                             float radius_px) {
    const float corner_x = fabsf(x_px - width_px / 2) - (width_px / 2 - radius_px);
    const float corner_y = fabsf(y_px - height_px / 2) - (height_px / 2 - radius_px);
    const float outside_x = fmaxf(corner_x, 0);
    const float outside_y = fmaxf(corner_y, 0);
    return sqrtf(outside_x * outside_x + outside_y * outside_y) +
           fminf(fmaxf(corner_x, corner_y), 0) - radius_px;
}

/* Pixels that an edge crosses get a partial coverage, which smooths the corners. */
static float coverageInside(float distance_px) {
    return fminf(fmaxf(0.5f - distance_px, 0), 1);
}

static void drawRoundedBox(const Canvas* canvas, int32_t left_px, int32_t top_px,
                           uint32_t width_px, uint32_t height_px, float radius_px, Color color) {
    for (uint32_t y = 0; y < height_px; y++) {
        for (uint32_t x = 0; x < width_px; x++) {
            const float distance_px = outlineDistance((float)x + 0.5f, (float)y + 0.5f,
                                                      (float)width_px, (float)height_px, radius_px);
            blendColor(canvas, left_px + (int32_t)x, top_px + (int32_t)y, color,
                       coverageInside(distance_px));
        }
    }
}

/* Distance from a point to a segment. */
static float segmentDistance(float x, float y, const float segment[4]) {
    const float along_x = segment[2] - segment[0], along_y = segment[3] - segment[1];
    const float from_x = x - segment[0], from_y = y - segment[1];
    const float length_squared = along_x * along_x + along_y * along_y;
    const float position =
        fminf(fmaxf((from_x * along_x + from_y * along_y) / length_squared, 0), 1);
    const float dx = from_x - position * along_x, dy = from_y - position * along_y;
    return sqrtf(dx * dx + dy * dy);
}

/* How much of a pixel the symbol of a type covers. Each one is two strokes, in an icon 48
 * units wide; a dot is a very short stroke. */
static float symbolCoverage(NotifyType type, float x_px, float y_px) {
    const float unit_px = (float)ICON_SIZE_PX * g_scale / 48;
    const float x = x_px / unit_px, y = y_px / unit_px;
    static const float strokes[][2][4] = {
        [NotifyType_Success] = {{15.5f, 25, 21.5f, 31}, {21.5f, 31, 33, 18.5f}},
        [NotifyType_Error] = {{17.5f, 17.5f, 30.5f, 30.5f}, {30.5f, 17.5f, 17.5f, 30.5f}},
        [NotifyType_Warning] = {{24, 14, 24, 26}, {24, 33.5f, 24, 33.6f}},
        [NotifyType_Info] = {{24, 22, 24, 34}, {24, 14.4f, 24, 14.5f}},
    };
    const float distance = fminf(segmentDistance(x, y, strokes[type][0]),
                                 segmentDistance(x, y, strokes[type][1]));
    return coverageInside(distance * unit_px - SYMBOL_RADIUS_PX * g_scale);
}

/* SW2Transfer: the icon's color at a point, mixed from the four pixels around it. In the
 * middle of a pixel, as without a scale, that is its own color. */
static Color iconColor(const uint8_t* rgba, float x, float y) {
    const float last = (float)ICON_SIZE_PX - 1;
    const float from_x = fminf(fmaxf(x - 0.5f, 0), last), from_y = fminf(fmaxf(y - 0.5f, 0), last);
    const uint32_t left = (uint32_t)from_x, top = (uint32_t)from_y;
    const float part_x = from_x - (float)left, part_y = from_y - (float)top;
    float sum[4] = {0};
    for (uint32_t i = 0; i < 4; i++) {
        const uint32_t column = left + (i & 1), row = top + (i >> 1);
        const float weight = ((i & 1) ? part_x : 1 - part_x) * ((i >> 1) ? part_y : 1 - part_y);
        if (weight <= 0) {
            continue;  // Also when there is no such pixel.
        }
        const uint8_t* pixel = rgba + (row * ICON_SIZE_PX + column) * 4;
        // Weighted by alpha, so that hidden colors do not bleed.
        const float alpha = weight * (float)pixel[3];
        for (uint32_t j = 0; j < 3; j++) {
            sum[j] += alpha * (float)pixel[j];
        }
        sum[3] += alpha;
    }
    if (sum[3] <= 0) {
        return (Color){0};
    }
    return (Color){(uint8_t)(sum[0] / sum[3] + 0.5f), (uint8_t)(sum[1] / sum[3] + 0.5f),
                   (uint8_t)(sum[2] / sum[3] + 0.5f), (uint8_t)(sum[3] + 0.5f)};
}

/* Draws the icon cropped to a disc, or the symbol of a type. */
static void drawIcon(const Canvas* canvas, const uint8_t* rgba, NotifyType type,
                     const Palette* palette, int32_t left_px, int32_t top_px) {
    const uint32_t size = scaled(ICON_SIZE_PX);
    const float size_px = (float)size;
    for (uint32_t y = 0; y < size; y++) {
        for (uint32_t x = 0; x < size; x++) {
            const float center_x = (float)x + 0.5f, center_y = (float)y + 0.5f;
            const float distance_px =
                outlineDistance(center_x, center_y, size_px, size_px, size_px / 2);
            const int32_t x_px = left_px + (int32_t)x;
            const int32_t y_px = top_px + (int32_t)y;
            const float inside_disc = coverageInside(distance_px);
            if (rgba == NULL) {
                blendColor(canvas, x_px, y_px, palette->accent, inside_disc);
                blendColor(canvas, x_px, y_px, WHITE, symbolCoverage(type, center_x, center_y));
                continue;
            }
            const Color color = iconColor(rgba, center_x / g_scale, center_y / g_scale);
            blendColor(canvas, x_px, y_px, palette->disc, inside_disc);
            blendColor(canvas, x_px, y_px, color, inside_disc);
        }
    }
}

static void drawProgress(const Canvas* canvas, const Notification* notification,
                         const Palette* palette, int32_t left_px, int32_t top_px,
                         uint32_t width_px) {
    const uint32_t bar_px = scaled(BAR_HEIGHT_PX);
    const float radius_px = (float)bar_px / 2;
    const double part = (double)notification->progress / (double)notification->progress_total;
    drawRoundedBox(canvas, left_px, top_px, width_px, bar_px, radius_px, palette->disc);
    const uint32_t filled_px = part < 1 ? (uint32_t)(part * width_px) : width_px;
    if (filled_px != 0) {
        // Shorter than its own height, the bar could not have round ends.
        drawRoundedBox(canvas, left_px, top_px,
                       filled_px > bar_px ? filled_px : bar_px, bar_px,
                       radius_px, palette->accent);
    }
}

/* Like stbtt_GetGlyphBitmapSubpixel, but leaning to the right. */
static uint8_t* rasterizeSlanted(const stbtt_fontinfo* font, float scale, float shift_x_px,
                                 int glyph, int* out_width, int* out_height, int* out_offset_x,
                                 int* out_offset_y) {
    int left = 0, bottom = 0, right = 0, top = 0;
    stbtt_vertex* vertices = NULL;
    const int count = stbtt_GetGlyphShape(font, glyph, &vertices);
    uint8_t* coverage = NULL;
    if (count > 0 && stbtt_GetGlyphBox(font, glyph, &left, &bottom, &right, &top)) {
        for (int i = 0; i < count; i++) {
            stbtt_vertex* vertex = &vertices[i];
            vertex->x += (stbtt_vertex_type)(ITALIC_SLANT * vertex->y);
            vertex->cx += (stbtt_vertex_type)(ITALIC_SLANT * vertex->cy);
            if (vertex->type == STBTT_vcubic) {  // Not set in the others.
                vertex->cx1 += (stbtt_vertex_type)(ITALIC_SLANT * vertex->cy1);
            }
        }
        // One more pixel on each side, for what the conversions above round.
        const int first_x =
            (int)floorf(((float)left + ITALIC_SLANT * (float)bottom) * scale + shift_x_px) - 1;
        const int end_x =
            (int)ceilf(((float)right + ITALIC_SLANT * (float)top) * scale + shift_x_px) + 1;
        const int first_y = (int)floorf((float)-top * scale);
        const int end_y = (int)ceilf((float)-bottom * scale);
        stbtt__bitmap bitmap = {.w = end_x - first_x, .h = end_y - first_y};
        bitmap.stride = bitmap.w;
        coverage = calloc((size_t)bitmap.w, (size_t)bitmap.h);
        if (coverage != NULL) {
            bitmap.pixels = coverage;
            stbtt_Rasterize(&bitmap, 0.35f, vertices, count, scale, scale, shift_x_px, 0, first_x,
                            first_y, 1, NULL);
        }
        *out_width = bitmap.w;
        *out_height = bitmap.h;
        *out_offset_x = first_x;
        *out_offset_y = first_y;
    }
    stbtt_FreeShape(font, vertices);
    return coverage;
}

static void drawGlyph(const Canvas* canvas, uint32_t codepoint, bool italic, float font_px,
                      float pen_x_px, int32_t baseline_px, Color color) {
    int glyph = 0;
    const stbtt_fontinfo* font = findGlyph(codepoint, &glyph);
    const float scale = stbtt_ScaleForMappingEmToPixels(font, font_px);
    const float whole_x_px = floorf(pen_x_px);
    int width = 0, height = 0, offset_x = 0, offset_y = 0;
    const float shift_x_px = pen_x_px - whole_x_px;
    uint8_t* coverage =
        italic ? rasterizeSlanted(font, scale, shift_x_px, glyph, &width, &height, &offset_x,
                                  &offset_y)
               : stbtt_GetGlyphBitmapSubpixel(font, scale, scale, shift_x_px, 0, glyph, &width,
                                              &height, &offset_x, &offset_y);
    // NULL for a blank character, or without memory: the text then has a gap.
    if (coverage != NULL) {
        for (int y = 0; y < height; y++) {
            for (int x = 0; x < width; x++) {
                blendColor(canvas, (int32_t)whole_x_px + offset_x + x, baseline_px + offset_y + y,
                           color, (float)coverage[y * width + x] / 255.0f);
            }
        }
        stbtt_FreeBitmap(coverage, NULL);
    }
}

/* Returns where the next character goes. */
static float drawCharacter(const Canvas* canvas, uint32_t codepoint, Style style, float font_px,
                           float pen_x_px, int32_t baseline_px, Color color) {
    drawGlyph(canvas, codepoint, style.italic, font_px, pen_x_px, baseline_px, color);
    if (style.bold) {
        // The console has no bold font: drawing twice thickens the strokes.
        drawGlyph(canvas, codepoint, style.italic, font_px, pen_x_px + BOLD_OFFSET_PX * g_scale,
                  baseline_px, color);
    }
    return pen_x_px + advanceWidth(codepoint, font_px);
}

static void drawLine(const Canvas* canvas, const CardLine* line, float font_px, uint32_t line_px,
                     float left_px, int32_t top_px, Color color) {
    const stbtt_fontinfo* font = &g_fonts[0];
    const float scale = stbtt_ScaleForMappingEmToPixels(font, font_px);
    int ascent = 0, descent = 0, line_gap = 0;
    stbtt_GetFontVMetrics(font, &ascent, &descent, &line_gap);
    const float text_px = (float)(ascent - descent) * scale;
    const int32_t baseline_px =
        top_px + (int32_t)lroundf(((float)line_px - text_px) / 2 + (float)ascent * scale);

    float pen_x_px = left_px;
    const char* cursor = line->start;
    Style style = {line->starts_bold, line->starts_italic};
    while (cursor < line->end) {
        const uint32_t codepoint = nextCodepoint(&cursor);
        if (!applyMark(codepoint, &style)) {
            pen_x_px = drawCharacter(canvas, codepoint, style, font_px, pen_x_px, baseline_px,
                                     color);
        }
    }
    if (line->has_ellipsis) {
        (void)drawCharacter(canvas, ELLIPSIS, style, font_px, pen_x_px, baseline_px, color);
    }
}

void cardClearFonts(void) {
    g_font_count = 0;
}

bool cardAddFont(const uint8_t* data) {
    if (g_font_count >= MAX_FONTS) {
        return false;
    }
    const int offset = stbtt_GetFontOffsetForIndex(data, 0);
    if (offset < 0 || !stbtt_InitFont(&g_fonts[g_font_count], data, offset)) {
        return false;
    }
    g_font_count++;
    return true;
}

/* Averages the source pixels under each scaled pixel, which keeps a large icon
 * smooth. Colors are weighted by alpha so that hidden colors do not bleed. */
void cardScaleIcon(const uint8_t* source_rgba, uint32_t source_size_px,
                   uint8_t scaled_rgba[CARD_ICON_BYTES]) {
    const uint32_t size = source_size_px;
    for (uint32_t y = 0; y < ICON_SIZE_PX; y++) {
        const uint32_t first_row = y * size / ICON_SIZE_PX;
        const uint32_t end_row = (y + 1) * size / ICON_SIZE_PX;
        for (uint32_t x = 0; x < ICON_SIZE_PX; x++, scaled_rgba += 4) {
            const uint32_t first_column = x * size / ICON_SIZE_PX;
            const uint32_t end_column = (x + 1) * size / ICON_SIZE_PX;
            uint32_t red = 0, green = 0, blue = 0, alpha = 0, count = 0;
            uint32_t row = first_row;
            do {
                uint32_t column = first_column;
                do {
                    const uint8_t* pixel = source_rgba + ((size_t)row * size + column) * 4;
                    red += (uint32_t)pixel[0] * pixel[3];
                    green += (uint32_t)pixel[1] * pixel[3];
                    blue += (uint32_t)pixel[2] * pixel[3];
                    alpha += pixel[3];
                    count++;
                } while (++column < end_column);
            } while (++row < end_row);
            scaled_rgba[0] = (uint8_t)(alpha != 0 ? red / alpha : 0);
            scaled_rgba[1] = (uint8_t)(alpha != 0 ? green / alpha : 0);
            scaled_rgba[2] = (uint8_t)(alpha != 0 ? blue / alpha : 0);
            scaled_rgba[3] = (uint8_t)(alpha / count);
        }
    }
}

static Color chooseColor(uint32_t rgb, Color fallback) {
    if (rgb == 0) {
        return fallback;
    }
    return (Color){(uint8_t)(rgb >> 16), (uint8_t)(rgb >> 8), (uint8_t)rgb, 0xFF};
}

/* Goes from one color, at 0 percent, to another. */
static Color mixColors(Color from, Color to, uint32_t percent) {
    return (Color){
        (uint8_t)((from.red * (100 - percent) + to.red * percent) / 100),
        (uint8_t)((from.green * (100 - percent) + to.green * percent) / 100),
        (uint8_t)((from.blue * (100 - percent) + to.blue * percent) / 100),
        0xFF,
    };
}

static Palette choosePalette(const NotifyColors* colors, NotifyType type, bool has_title) {
    const Color background = chooseColor(colors->background, BACKGROUND_COLOR);
    // Alone, the text is what a title would be.
    const Color text = chooseColor(colors->text, has_title ? TEXT_COLOR : WHITE);
    // The library's blue shades only suit its own background and text.
    const bool custom = colors->background != 0 || colors->text != 0;
    return (Palette){
        .background = background,
        .text = text,
        .title = chooseColor(colors->title, custom ? text : WHITE),
        .border =
            chooseColor(colors->border, custom ? mixColors(background, text, 20) : BORDER_COLOR),
        .accent = chooseColor(colors->accent, custom && type == NotifyType_Plain
                                                  ? mixColors(background, text, 50)
                                                  : TYPE_COLORS[type]),
        .disc = custom ? mixColors(background, text, 12) : DISC_COLOR,
    };
}

/* Another version of the library may know more types. */
static NotifyType knownType(NotifyType type) {
    return (uint32_t)type <= NotifyType_Info ? type : NotifyType_Plain;
}

static uint32_t clamp(uint32_t value, uint32_t smallest, uint32_t largest) {
    return value < smallest ? smallest : value > largest ? largest : value;
}

static float textFont(const CardLayout* layout) {
    return layout->has_title ? TEXT_FONT_PX : TITLE_FONT_PX;
}

static uint32_t textLine(const CardLayout* layout) {
    return layout->has_title ? TEXT_LINE_PX : TITLE_LINE_PX;
}

static uint32_t iconWidth(const CardLayout* layout) {
    return layout->has_icon ? ICON_SIZE_PX + ICON_GAP_PX : 0;
}

/* Returns the width of a card whose widest line has this width. */
static uint32_t fitWidth(const CardLayout* layout, float line_px, uint32_t max_width_px) {
    const uint32_t width_px = 2 * PADDING_X_PX + iconWidth(layout) + (uint32_t)ceilf(line_px);
    const uint32_t rounded_px =
        (width_px + CARD_WIDTH_STEP_PX - 1) / CARD_WIDTH_STEP_PX * CARD_WIDTH_STEP_PX;
    return clamp(rounded_px, CARD_MIN_WIDTH_PX, max_width_px);
}

bool cardLayOut(const Notification* notification, CardLayout* out_layout) {
    if (notification->text == NULL || notification->text[0] == '\0' || g_font_count == 0) {
        return false;
    }
    CardLayout layout = {
        .notification = notification,
        .has_title = notification->title != NULL && notification->title[0] != '\0',
        .has_icon = notification->icon_rgba != NULL ||
                    knownType(notification->type) != NotifyType_Plain,
    };
    const uint32_t max_width_px =
        notification->max_width_px == 0
            ? DEFAULT_MAX_WIDTH_PX
            : clamp(notification->max_width_px, SMALLEST_MAX_WIDTH_PX, CARD_MAX_WIDTH_PX) /
                  CARD_WIDTH_STEP_PX * CARD_WIDTH_STEP_PX;
    const float max_line_px = (float)(max_width_px - 2 * PADDING_X_PX - iconWidth(&layout));

    float widest_px = 0;
    if (layout.has_title) {
        // Bold is slightly wider.
        (void)readLines(notification->title, TITLE_FONT_PX, max_line_px - BOLD_OFFSET_PX,
                        &layout.title, 1);
        layout.title.starts_bold = true;
        widest_px = layout.title.width_px + BOLD_OFFSET_PX;
        layout.text_height_px += TITLE_LINE_PX;
    }
    layout.line_count =
        readLines(notification->text, textFont(&layout), max_line_px, layout.lines, TEXT_MAX_LINES);
    layout.text_height_px += layout.line_count * textLine(&layout);
    for (uint32_t i = 0; i < layout.line_count; i++) {
        widest_px = fmaxf(widest_px, layout.lines[i].width_px);
    }
    if (notification->progress_total != 0) {
        // A percentage in the text would otherwise change the width at each update.
        widest_px = max_line_px;
        layout.text_height_px += BAR_GAP_PX + BAR_HEIGHT_PX;
    }

    const uint32_t content_px = layout.has_icon && layout.text_height_px < ICON_SIZE_PX
                                    ? ICON_SIZE_PX
                                    : layout.text_height_px;
    layout.width_px = fitWidth(&layout, widest_px, max_width_px);
    layout.height_px =
        clamp(2 * PADDING_Y_PX + content_px, CARD_MIN_HEIGHT_PX, CARD_MAX_HEIGHT_PX);
    *out_layout = layout;
    return true;
}

void cardDraw(const CardLayout* layout, uint32_t left_px, uint32_t top_px, CardBlendPixel blend,
              void* context) {
    const Notification* notification = layout->notification;
    const NotifyType type = knownType(notification->type);
    const Palette palette = choosePalette(&notification->colors, type, layout->has_title);
    const Canvas canvas = {blend, context};
    const int32_t left = (int32_t)left_px;
    const int32_t top = (int32_t)top_px;
    const uint32_t width_px = scaled(layout->width_px);
    const uint32_t height_px = scaled(layout->height_px);
    const uint32_t border_px = BORDER_PX;  // As thin as it can be.
    const uint32_t padding_px = scaled(PADDING_X_PX);
    const uint32_t icon_px = scaled(ICON_SIZE_PX);
    const uint32_t icon_width_px = scaled(iconWidth(layout));

    drawRoundedBox(&canvas, left, top, width_px, height_px, CORNER_RADIUS_PX * g_scale,
                   palette.border);
    drawRoundedBox(&canvas, left + (int32_t)border_px, top + (int32_t)border_px,
                   width_px - 2 * border_px, height_px - 2 * border_px,
                   CORNER_RADIUS_PX * g_scale - (float)border_px, palette.background);
    if (layout->has_icon) {
        // Next to the first lines of a long text rather than halfway down.
        const uint32_t centered_px = (height_px - icon_px) / 2;
        const uint32_t max_top_px = scaled(ICON_MAX_TOP_PX);
        drawIcon(&canvas, notification->icon_rgba, type, &palette, left + (int32_t)padding_px,
                 top + (int32_t)(centered_px < max_top_px ? centered_px : max_top_px));
    }

    const int32_t text_left_px = left + (int32_t)(padding_px + icon_width_px);
    const uint32_t text_width_px = width_px - 2 * padding_px - icon_width_px;
    const uint32_t text_line_px = scaled(textLine(layout));
    int32_t line_top_px = top + (int32_t)(height_px - scaled(layout->text_height_px)) / 2;
    if (layout->has_title) {
        drawLine(&canvas, &layout->title, TITLE_FONT_PX * g_scale, scaled(TITLE_LINE_PX),
                 (float)text_left_px, line_top_px, palette.title);
        line_top_px += (int32_t)scaled(TITLE_LINE_PX);
    }
    for (uint32_t i = 0; i < layout->line_count; i++) {
        drawLine(&canvas, &layout->lines[i], textFont(layout) * g_scale, text_line_px,
                 (float)text_left_px, line_top_px, palette.text);
        line_top_px += (int32_t)text_line_px;
    }
    if (notification->progress_total != 0) {
        drawProgress(&canvas, notification, &palette, text_left_px,
                     line_top_px + (int32_t)scaled(BAR_GAP_PX), text_width_px);
    }
}
