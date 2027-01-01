#include "image.h"

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* A block is two GOBs high; a GOB is 64 bytes by 8 rows. Inside a GOB, 16 bytes of a
 * row (IMAGE_RUN_PX) follow each other. */
#define BYTES_PER_PIXEL 4u
#define GOB_HEIGHT_ROWS 8u
#define GOB_SIZE_BYTES 512u
#define BLOCK_HEIGHT_ROWS IMAGE_BLOCK_HEIGHT_PX
#define BLOCK_SIZE_BYTES IMAGE_BLOCK_BYTES
#define RUN_BYTES (IMAGE_RUN_PX * BYTES_PER_PIXEL)

uint32_t imageScale = IMAGE_SCALE_SMALL;
_Static_assert(SCREEN_WIDTH_PX / 2 * IMAGE_SCALE_SMALL * BYTES_PER_PIXEL % 256u == 0 &&
                   SCREEN_WIDTH_PX / 2 * IMAGE_SCALE_FULL * BYTES_PER_PIXEL % 256u == 0,
               "display pitch alignment");

static uint8_t* pixelAt(uint8_t* image, uint32_t x, uint32_t y) {
    const uint32_t x_bytes = x * BYTES_PER_PIXEL;
    const uint32_t block =
        (y / BLOCK_HEIGHT_ROWS) * (IMAGE_PITCH_BYTES / IMAGE_GOB_WIDTH_BYTES) +
        x_bytes / IMAGE_GOB_WIDTH_BYTES;
    const uint32_t gob = (y % BLOCK_HEIGHT_ROWS) / GOB_HEIGHT_ROWS;
    const uint32_t gob_x = x_bytes % IMAGE_GOB_WIDTH_BYTES;
    const uint32_t gob_y = y % GOB_HEIGHT_ROWS;
    // Same order inside a GOB as cpuwinPixelOffset in libounce.
    return image + block * BLOCK_SIZE_BYTES + gob * GOB_SIZE_BYTES + (gob_x / 32) * 0x100 +
           (gob_y / 4) * 0x80 + ((gob_x % 32) / 16) * 0x40 + (gob_y % 4) * 0x10 + gob_x % 16;
}

/* Premultiplied colors fade with their alpha. */
static uint32_t fadePixel(uint32_t pixel, uint32_t opacity) {
    const uint32_t red_blue = ((pixel & 0x00FF00FFu) * opacity >> 8) & 0x00FF00FFu;
    const uint32_t green_alpha = ((pixel >> 8) & 0x00FF00FFu) * opacity & 0xFF00FF00u;
    return red_blue | green_alpha;
}

void imageWrite(uint8_t* image, ImageArea area, const ImageSource* source, int32_t left_px,
                int32_t top_px, uint32_t opacity) {
    for (uint32_t y = area.top_px; y < area.top_px + area.height_px; y++) {
        // Positions before the source become too large, like those after it.
        const uint32_t source_y = y - (uint32_t)top_px;
        const bool row_covered = source_y < source->height_px;
        const uint32_t* row =
            row_covered ? source->pixels + (size_t)source_y * source->stride_px : NULL;
        for (uint32_t x = area.left_px; x < area.left_px + area.width_px; x += IMAGE_RUN_PX) {
            uint32_t run[IMAGE_RUN_PX];
            for (uint32_t i = 0; i < IMAGE_RUN_PX; i++) {
                const uint32_t source_x = x + i - (uint32_t)left_px;
                run[i] = row_covered && source_x < source->width_px
                             ? fadePixel(row[source_x], opacity)
                             : 0;
            }
            memcpy(pixelAt(image, x, y), run, RUN_BYTES);
        }
    }
}

void imageFade(uint8_t* image, ImageArea area, uint32_t opacity) {
    for (uint32_t y = area.top_px; y < area.top_px + area.height_px; y++) {
        for (uint32_t x = area.left_px; x < area.left_px + area.width_px; x += IMAGE_RUN_PX) {
            uint32_t run[IMAGE_RUN_PX];
            memcpy(run, pixelAt(image, x, y), RUN_BYTES);
            for (uint32_t i = 0; i < IMAGE_RUN_PX; i++) {
                run[i] = fadePixel(run[i], opacity);
            }
            memcpy(pixelAt(image, x, y), run, RUN_BYTES);
        }
    }
}

void imageMove(uint8_t* image, ImageArea area, int32_t distance_px) {
    for (uint32_t i = 0; i < area.height_px; i++) {
        // Start on the side it moves to, so that a row is read before it is replaced.
        const uint32_t y = area.top_px + (distance_px < 0 ? i : area.height_px - 1 - i);
        for (uint32_t x = area.left_px; x < area.left_px + area.width_px; x += IMAGE_RUN_PX) {
            memcpy(pixelAt(image, x, y + (uint32_t)distance_px), pixelAt(image, x, y),
                   RUN_BYTES);
        }
    }
    const uint32_t moved_px = (uint32_t)(distance_px < 0 ? -distance_px : distance_px);
    ImageArea left_behind = area;
    left_behind.height_px = area.height_px < moved_px ? area.height_px : moved_px;
    if (distance_px < 0) {
        left_behind.top_px += area.height_px - left_behind.height_px;
    }
    imageClear(image, left_behind);
}

void imageClear(uint8_t* image, ImageArea area) {
    for (uint32_t y = area.top_px; y < area.top_px + area.height_px; y++) {
        for (uint32_t x = area.left_px; x < area.left_px + area.width_px; x += IMAGE_RUN_PX) {
            memset(pixelAt(image, x, y), 0, RUN_BYTES);
        }
    }
}
