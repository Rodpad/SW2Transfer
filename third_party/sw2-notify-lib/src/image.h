#pragma once

#include <stdint.h>

/* Changes an RGBA8 image in the block-linear layout that the display reads. Uses
 * no console API, so that it can be tested on a PC. */

/* SW2Transfer: the image is 1920x1080, or 1280x720 when the console can't lend the memory
 * for that. Cards are laid out for 1280x720 (SCREEN_...), and drawn at imageScale: the image's
 * pixels for two of the layout's, 3 or 2. It only changes while no image is open. */
extern uint32_t imageScale;
#define IMAGE_SCALE_FULL 3u
#define IMAGE_SCALE_SMALL 2u
#define SCREEN_WIDTH_PX 1280u
#define SCREEN_HEIGHT_PX 720u
static inline uint32_t imagePx(uint32_t layout_px) {
    return layout_px * imageScale / 2;
}
#define IMAGE_WIDTH_PX (SCREEN_WIDTH_PX / 2 * imageScale)
#define IMAGE_HEIGHT_PX (SCREEN_HEIGHT_PX / 2 * imageScale)
#define IMAGE_PITCH_BYTES (IMAGE_WIDTH_PX * 4u)
#define IMAGE_GOB_WIDTH_BYTES 64u
/* In memory, whole blocks: 1088 rows for 1080. */
#define IMAGE_SIZE_BYTES \
    (IMAGE_PITCH_BYTES * ((IMAGE_HEIGHT_PX + IMAGE_BLOCK_HEIGHT_PX - 1) / IMAGE_BLOCK_HEIGHT_PX * IMAGE_BLOCK_HEIGHT_PX))

/* Pixels that follow each other in memory. */
#define IMAGE_RUN_PX 4u

/* The image is a grid of blocks, stored row by row. */
#define IMAGE_BLOCK_WIDTH_PX 16u
#define IMAGE_BLOCK_HEIGHT_PX 16u
#define IMAGE_BLOCK_BYTES (IMAGE_BLOCK_WIDTH_PX * IMAGE_BLOCK_HEIGHT_PX * 4u)

/* Opacity goes from 0, transparent, to this. */
#define IMAGE_OPAQUE 256u

/* A rectangle inside the image. left_px and width_px are multiples of IMAGE_RUN_PX. */
typedef struct {
    uint32_t left_px;
    uint32_t top_px;
    uint32_t width_px;
    uint32_t height_px;
} ImageArea;

/* Premultiplied RGBA8 pixels, stored row by row. */
typedef struct {
    const uint32_t* pixels;
    uint32_t stride_px;  // From one row to the next.
    uint32_t width_px;
    uint32_t height_px;
} ImageSource;

/* Fills an area with a source placed at left_px and top_px of the image, with some
 * opacity. The rest of the area becomes transparent, and what the source has outside
 * the area is ignored: its position can even be outside the image. */
void imageWrite(uint8_t* image, ImageArea area, const ImageSource* source, int32_t left_px,
                int32_t top_px, uint32_t opacity);

/* Multiplies the opacity of an area by opacity / IMAGE_OPAQUE. */
void imageFade(uint8_t* image, ImageArea area, uint32_t opacity);

/* Moves an area down by distance_px, or up when it is negative, and clears what it
 * leaves behind. */
void imageMove(uint8_t* image, ImageArea area, int32_t distance_px);

void imageClear(uint8_t* image, ImageArea area);
