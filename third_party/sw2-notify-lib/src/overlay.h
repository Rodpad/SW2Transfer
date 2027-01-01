#pragma once

#include <switch.h>

#include "image.h"

/* overlayOpen returns this when VI2 has no session left for another overlay, for
 * example while Ultrahand runs. */
#define OVERLAY_RESULT_BUSY MAKERESULT(114, 12)

/* A transparent image that VI2 shows above HOME or a game, scaled to the screen. It
 * has several copies: one on the screen, another to draw the next frame in.
 * Zero-initialize it before overlayOpen. */
typedef struct {
    TipcService display_root;  // vi2:v
    TipcService display_admin;
    TipcService client;
    TipcService routing_root;  // vi2:m2
    TipcService routing;
    Handle notification_event;
    u64 client_id;
    u32 client_slot;
    u32 memory_handle;
    u8* images;  // The copies, one after the other.
    u8* extra;   // Memory for the caller, see overlayOpen.
    u8* pixels;  // The copy to change with image.h, between overlayBeginFrame and
                 // overlayUpdate.
    u32 drawn_left_px;  // See overlayDrawOn.
    u32 drawn_right_px;
    u8 image_count;
    u8 slot_count;  // Of the layer. More than the copies when there is only one.
    u8 next_image;  // The slot of the next frame, and the index of its copy.
    bool stays;     // The only copy stays in its slot, and is changed there.
    bool presented;
    bool process_bound;
    bool memory_mapped;
    bool display_open;
    bool layer_created;
    bool layer_attached;
    bool layer_selected;
    bool routed;
    // SW2Transfer: see overlayFollow.
    u64 background_pid;
    u64 followed_ms;
    u64 home_ms;
    u64 away_until_ms;
    bool home_was_down;
    bool panel;
} Overlay;

/* Prepares a fully transparent image without showing it. Also provides extra_size
 * bytes in overlay->extra until overlayClose: the images leave almost 1 MiB unused in
 * what loan.h borrows. On failure, everything opened so far is closed. */
Result overlayOpen(Overlay* overlay, size_t extra_size);

/* Shows the image above the running game or, without one, above HOME. */
Result overlayShow(Overlay* overlay);

/* Declares that the next frames change pixels between left_px and right_px, until
 * overlayClose. The others stay transparent, so that frames neither copy nor flush
 * them. Call it before overlayBeginFrame. */
void overlayDrawOn(Overlay* overlay, u32 left_px, u32 right_px);

/* Makes overlay->pixels a copy of the last frame, ready to be changed. First waits
 * until the screen no longer reads it, which paces an animation at the refresh rate.
 * Gives up waiting after a few refreshes, for example when the screen is off. */
void overlayBeginFrame(Overlay* overlay);

/* Sends the frame in overlay->pixels to the screen. Call overlayBeginFrame before
 * changing pixels again. */
Result overlayUpdate(Overlay* overlay);

/* SW2Transfer: takes the image off the screen while wanted() says so and for half a second
 * more, so that the console can take a screenshot. Blocks until the image is back. */
Result overlayStepAside(Overlay* overlay, bool (*wanted)(void));

/* SW2Transfer: keeps what is behind the image right while it is shown. Call it often. */
void overlayFollow(Overlay* overlay, bool home_down);

/* Hides the image if needed and releases everything. Returns the first failure,
 * but always tries every step. */
Result overlayClose(Overlay* overlay);
