#include "nro_icon.h"

#include <stdio.h>
#include <stdlib.h>
#include <switch.h>

/* NRO icons are JPEG files, 256 pixels wide in practice. The Makefile hides these
 * functions, so a homebrew can link its own copy of stb_image. */
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_JPEG
#define STBI_NO_STDIO
#define STBI_NO_FAILURE_STRINGS
#define STBI_MAX_DIMENSIONS 1024
#include <stb_image.h>

#define MAX_JPEG_BYTES 0x100000u

static bool readAt(FILE* file, uint64_t offset, void* data, size_t size) {
    return offset <= INT32_MAX && fseek(file, (long)offset, SEEK_SET) == 0 &&
           fread(data, size, 1, file) == 1;
}

/* Returns the JPEG data, to free, or NULL. */
static uint8_t* readJpeg(FILE* file, size_t* out_size) {
    NroHeader header;
    NroAssetHeader assets;
    if (!readAt(file, sizeof(NroStart), &header, sizeof(header)) ||
        header.magic != NROHEADER_MAGIC || !readAt(file, header.size, &assets, sizeof(assets)) ||
        assets.magic != NROASSETHEADER_MAGIC || assets.version > NROASSETHEADER_VERSION ||
        assets.icon.size == 0 || assets.icon.size > MAX_JPEG_BYTES ||
        assets.icon.offset > INT32_MAX) {
        return NULL;
    }
    uint8_t* jpeg = malloc(assets.icon.size);
    if (jpeg != NULL && !readAt(file, header.size + assets.icon.offset, jpeg, assets.icon.size)) {
        free(jpeg);
        return NULL;
    }
    *out_size = assets.icon.size;
    return jpeg;
}

bool nroIconLoad(const char* path, uint8_t scaled_rgba[CARD_ICON_BYTES]) {
    FILE* file = fopen(path, "rb");
    if (file == NULL) {
        return false;
    }
    size_t size = 0;
    uint8_t* jpeg = readJpeg(file, &size);
    (void)fclose(file);
    if (jpeg == NULL) {
        return false;
    }
    int width = 0, height = 0, channels = 0;
    uint8_t* rgba = stbi_load_from_memory(jpeg, (int)size, &width, &height, &channels, 4);
    free(jpeg);
    const bool square = rgba != NULL && width == height;
    if (square) {
        cardScaleIcon(rgba, (uint32_t)width, scaled_rgba);
    }
    stbi_image_free(rgba);
    return square;
}
