#include "screen.h"

#include <stdlib.h>
#include <string.h>

#include "card.h"
#include "clock.h"
#include "hen.h"
#include "image.h"
#include "leader.h"
#include "overlay.h"
#include "touch.h"
#include "trace.h"
#include "ultrahand.h"

/* Narrower, so that three cards at their maximum width fit side by side. */
#define CENTER_MAX_WIDTH_PX \
    (SCREEN_WIDTH_PX - 2 * (SCREEN_MARGIN_PX + CARD_MAX_WIDTH_PX + SCREEN_GAP_PX))
_Static_assert(CENTER_MAX_WIDTH_PX == 368, "documented in notify.h");
_Static_assert(SCREEN_MARGIN_PX % IMAGE_RUN_PX == 0 &&
                   CARD_WIDTH_STEP_PX % (2 * IMAGE_RUN_PX) == 0,
               "whole runs, even when centered");

#define MAX_AGE_MS 30000u
#define BUSY_RETRY_MS 500u

/* Close to Ultrahand's, which fades for 83 ms and slides for 150 ms. */
#define ENTER_MS 200u
#define LEAVE_MS 100u
#define MOVE_MS 180u
#define PROGRESS_MAX 256u

/* Asking HEN takes about 100 ms, too long to repeat for each notification. */
#define ULTRAHAND_CHECK_MS 2000u

static Overlay g_overlay;
static bool g_open;
static bool g_visible;

/* In the display's extra memory, while it is open. */
typedef struct {
    NotifyContent content;
    TouchBuffer touch;
    // A card is drawn once here, then copied into each frame.
    u32 card_pixels[];
} Workspace;
/* SW2Transfer: at the image's scale. */
#define DRAWN_STRIDE_PX imagePx(CARD_MAX_WIDTH_PX)
#define DRAWN_HEIGHT_PX imagePx(CARD_MAX_HEIGHT_PX)
#define DRAWN_BYTES ((size_t)DRAWN_STRIDE_PX * DRAWN_HEIGHT_PX * 4)
/* With one image, the console lends steps of 2 MiB (loan.c): five, or two for the small one. */
_Static_assert(1920 * 1088 * 4 + sizeof(Workspace) + 648 * 252 * 4 <= 0xA00000, "10 MiB");
_Static_assert(1280 * 720 * 4 + sizeof(Workspace) + 432 * 168 * 4 <= 0x400000, "4 MiB");
static bool g_small;  // The display refused the full size: not tried again.
static Workspace* g_workspace;

static u64 g_retry_ms;
static u64 g_ultrahand_until_ms;

/* The cards in the image. Those of the same position go from the oldest, on the edge of
 * the screen, to the newest. They match the Shown cards of the leader's stack, except
 * while an animation catches up with it. */
typedef struct {
    u64 owner_pid;
    u32 id;
    u32 position;
    u32 offset_px;  // From the edge of the stack, without the margin.
    u32 width_px;
    u32 height_px;
    bool ignore_touch;
    bool ended;
} VisibleCard;

#define VISIBLE_CAPACITY                                           \
    (STACK_COLUMN_COUNT * ((SCREEN_STACK_HEIGHT_PX + SCREEN_GAP_PX) / \
                           (CARD_MIN_HEIGHT_PX + SCREEN_GAP_PX)))

_Static_assert(VISIBLE_CAPACITY <= STACK_CAPACITY, "all visible cards are in the stack");

static VisibleCard g_cards[VISIBLE_CAPACITY];
static u32 g_card_count;

/* Placement */

/* Same order as NotifyPosition. */
typedef enum {
    Column_Right,
    Column_Left,
    Column_Center,
} Column;

static Column columnOf(const VisibleCard* card) {
    return (Column)(card->position % STACK_COLUMN_COUNT);
}

static bool isAtBottom(const VisibleCard* card) {
    return card->position >= STACK_COLUMN_COUNT;
}

/* In pixels of the image. The rest of a card is in those of the layout. */
static ImageArea areaOf(const VisibleCard* card) {
    ImageArea area = {.width_px = card->width_px, .height_px = card->height_px};
    switch (columnOf(card)) {
    case Column_Right:
        area.left_px = SCREEN_WIDTH_PX - SCREEN_MARGIN_PX - card->width_px;
        break;
    case Column_Left:
        area.left_px = SCREEN_MARGIN_PX;
        break;
    case Column_Center:
        area.left_px = (SCREEN_WIDTH_PX - card->width_px) / 2;
        break;
    }
    area.top_px = SCREEN_MARGIN_PX + card->offset_px;
    if (isAtBottom(card)) {
        area.top_px = SCREEN_HEIGHT_PX - area.top_px - card->height_px;
    }
    area.left_px = imagePx(area.left_px) / IMAGE_RUN_PX * IMAGE_RUN_PX;
    area.top_px = imagePx(area.top_px);
    area.width_px = imagePx(area.width_px);
    area.height_px = imagePx(area.height_px);
    return area;
}

/* Returns the offset of a card that comes after the first count ones. */
static u32 findOffset(u32 position, u32 count) {
    u32 offset_px = 0;
    for (u32 i = 0; i < count; i++) {
        if (g_cards[i].position == position) {
            offset_px += g_cards[i].height_px + SCREEN_GAP_PX;
        }
    }
    return offset_px;
}

static VisibleCard* findVisible(u64 owner_pid, u32 id) {
    for (u32 i = 0; i < g_card_count; i++) {
        if (g_cards[i].owner_pid == owner_pid && g_cards[i].id == id) {
            return &g_cards[i];
        }
    }
    return NULL;
}

/* Drawing */

static void blendCardPixel(void* context, uint32_t x_px, uint32_t y_px, uint32_t rgba) {
    (void)context;
    if (x_px >= DRAWN_STRIDE_PX || y_px >= DRAWN_HEIGHT_PX) {
        return;
    }
    u8* pixel = (u8*)&g_workspace->card_pixels[y_px * DRAWN_STRIDE_PX + x_px];
    const u32 uncovered = 255 - (rgba >> 24);
    for (u32 i = 0; i < 4; i++) {
        // Rounding both terms can exceed 255 by one.
        const u32 value = (rgba >> (8 * i) & 0xFF) + (pixel[i] * uncovered + 127) / 255;
        pixel[i] = (u8)(value < 255 ? value : 255);
    }
}

static Result openFonts(void) {
    // The standard font first: the others repeat Latin letters in another style.
    static const PlSharedFontType font_types[] = {
        PlSharedFontType_Standard,          PlSharedFontType_NintendoExt,
        PlSharedFontType_ChineseSimplified, PlSharedFontType_ExtChineseSimplified,
        PlSharedFontType_ChineseTraditional, PlSharedFontType_KO,
    };
    Result rc = plInitialize(PlServiceType_User);
    if (R_FAILED(rc)) {
        logLine("notify: open fonts failed rc=0x%08x", (unsigned)rc);
        return rc;
    }
    for (size_t i = 0; i < sizeof(font_types) / sizeof(font_types[0]); i++) {
        PlFontData data;
        rc = plGetSharedFontByType(&data, font_types[i]);
        if (R_FAILED(rc) || !cardAddFont(data.address)) {
            logLine("notify: font %u unavailable rc=0x%08x", (unsigned)font_types[i],
                    (unsigned)rc);
        }
    }
    return 0;
}

static void closeFonts(void) {
    cardClearFonts();
    plExit();
}

/* Reads the card and chooses its size. layout points to notification and to the workspace.
 * Returns false when the card changed meanwhile or cannot be drawn. */
static bool layOutCard(const ReadyCard* card, Notification* notification, CardLayout* layout) {
    NotifyContent* content = &g_workspace->content;
    if (!leaderCopyContent(card, content)) {
        return false;
    }
    const NotifyLook* look = &content->look;
    const bool has_progress = look->progress != PROGRESS_NONE;
    *notification = (Notification){
        .title = content->title,
        .text = content->text,
        .icon_rgba = look->has_icon ? content->icon_rgba : NULL,
        .icon_size_px = CARD_ICON_SIZE_PX,
        .type = (NotifyType)look->type,
        .max_width_px = look->max_width_px,
        .progress = look->progress,
        .progress_total = has_progress ? PROGRESS_FULL : 0,
        .ignore_touch = look->ignore_touch,
        .colors = look->colors,
    };
    const bool centered = card->position % STACK_COLUMN_COUNT == Column_Center;
    if (centered && (notification->max_width_px == 0 ||
                     notification->max_width_px > CENTER_MAX_WIDTH_PX)) {
        notification->max_width_px = CENTER_MAX_WIDTH_PX;
    }
    if (!cardLayOut(notification, layout)) {
        logLine("notify: a card could not be drawn");
        leaderFinish(card);
        return false;
    }
    return true;
}

static void drawCard(const CardLayout* layout) {
    memset(g_workspace->card_pixels, 0, DRAWN_BYTES);
    cardDraw(layout, 0, 0, blendCardPixel, NULL);
}

/* The pixels that drawCard left, for a card of this size. */
static ImageSource drawnCard(const VisibleCard* card) {
    return (ImageSource){
        .pixels = g_workspace->card_pixels,
        .stride_px = DRAWN_STRIDE_PX,
        .width_px = imagePx(card->width_px),
        .height_px = imagePx(card->height_px),
    };
}

/* Display */

static Result openDisplay(void) {
    // SW2Transfer: 1920x1080 in a plugin. An NRO has three images, too much for that.
    imageScale = envIsNso() && !g_small ? IMAGE_SCALE_FULL : IMAGE_SCALE_SMALL;
    cardSetScale((float)imageScale / 2);
    Result rc = overlayOpen(&g_overlay, sizeof(Workspace) + DRAWN_BYTES);
    if (R_FAILED(rc) && rc != OVERLAY_RESULT_BUSY && imageScale != IMAGE_SCALE_SMALL) {
        logLine("notify: no room for 1920x1080, so 1280x720");
        imageScale = IMAGE_SCALE_SMALL;
        cardSetScale(1);
        rc = overlayOpen(&g_overlay, sizeof(Workspace) + DRAWN_BYTES);
    }
    if (R_FAILED(rc)) {
        return rc;
    }
    g_workspace = (Workspace*)g_overlay.extra;
    const u64 start_ms = clockNowMs();
    rc = openFonts();
    TRACE("notify: fonts opened in %llu ms", (unsigned long long)clockMsSince(start_ms));
    if (R_FAILED(rc)) {
        (void)overlayClose(&g_overlay);
        return rc;
    }
    // Without it, cards still end by themselves.
    (void)touchOpen();
    g_open = true;
    return 0;
}

void screenClose(void) {
    if (!g_open) {
        return;
    }
    touchClose();
    // Failures are logged, and there is nothing left to do about them.
    (void)overlayClose(&g_overlay);
    closeFonts();
    g_workspace = NULL;
    g_open = false;
    g_visible = false;
    g_card_count = 0;
    TRACE("notify: display released");
}

static void relayToUltrahand(const ReadyCard* card) {
    NotifyContent* content = malloc(sizeof(*content));
    if (content != NULL && leaderCopyContent(card, content)) {
        const Result rc = ultrahandNotify(content, card->remaining_ms);
        if (R_SUCCEEDED(rc)) {
            TRACE("notify: handed to Ultrahand");
        } else {
            logLine("notify: Ultrahand relay failed rc=0x%08x", (unsigned)rc);
        }
    }
    free(content);
}

bool screenIsBusy(void) {
    return clockNowMs() < g_retry_ms;
}

/* Opens the display for a card. Returns false when the card cannot be shown now; it
 * is finished if it never will be. */
static bool prepareDisplay(const ReadyCard* card) {
    const u64 now_ms = clockNowMs();
    if (g_open) {
        return true;
    }
    if (now_ms < g_retry_ms) {
        return false;
    }
    if (now_ms >= g_ultrahand_until_ms) {
        const Result rc = openDisplay();
        if (R_SUCCEEDED(rc)) {
            return true;
        }
        // Ultrahand can also help when the display fails for another reason.
        if (henIsUltrahandRunning()) {
            g_ultrahand_until_ms = clockNowMs() + ULTRAHAND_CHECK_MS;
        } else if (rc != OVERLAY_RESULT_BUSY) {
            leaderFinish(card);
            return false;
        }
    }
    if (now_ms < g_ultrahand_until_ms) {
        relayToUltrahand(card);
        leaderFinish(card);
    } else if (now_ms - card->arrival_ms > MAX_AGE_MS) {
        logLine("notify: dropped, the display stayed busy");
        leaderFinish(card);
    } else {
        // Another homebrew is showing outside this stack: it will finish.
        TRACE("notify: display busy");
        g_retry_ms = now_ms + BUSY_RETRY_MS;
    }
    return false;
}

/* Animations */

/* Draws one frame. Progress goes from 0 to PROGRESS_MAX. */
typedef void (*DrawFrame)(void* context, u32 progress);

/* Hides everything after a failure, which is already logged. */
static void giveUp(void) {
    if (imageScale != IMAGE_SCALE_SMALL && !g_visible) {
        g_small = true;
        logLine("notify: 1920x1080 could not be shown, the next in 1280x720");
    }
    leaderFinishShown();
    screenClose();
}

/* Blocks for duration_ms, or for one frame when it is 0. The last frame always has
 * PROGRESS_MAX. Returns false, with the display closed, when it refuses a frame. */
static bool animate(const char* name, u32 duration_ms, DrawFrame draw, void* context) {
    const u64 start_ms = clockNowMs();
    u32 frame_count = 0;
    u64 slowest_ns = 0;
    u64 waiting_ticks = 0;
    u64 touch_ticks = 0;
    u32 progress = 0;
    while (progress < PROGRESS_MAX) {
        const u64 wait_start = armGetSystemTick();
        overlayBeginFrame(&g_overlay);
        const u64 touch_start = armGetSystemTick();
        (void)screenCheckTouch();
        waiting_ticks += touch_start - wait_start;
        touch_ticks += armGetSystemTick() - touch_start;
        const u64 elapsed_ms = clockNowMs() - start_ms;
        progress = elapsed_ms < duration_ms ? (u32)(elapsed_ms * PROGRESS_MAX / duration_ms)
                                            : PROGRESS_MAX;
        const u64 frame_start = armGetSystemTick();
        draw(context, progress);
        const Result rc = g_visible ? overlayUpdate(&g_overlay) : overlayShow(&g_overlay);
        if (R_FAILED(rc)) {
            giveUp();
            return false;
        }
        g_visible = true;
        const u64 frame_ns = armTicksToNs(armGetSystemTick() - frame_start);
        slowest_ns = frame_ns > slowest_ns ? frame_ns : slowest_ns;
        frame_count++;
    }
    TRACE("notify: %s took %u frames in %llu ms, slowest drawn in %llu us, %llu us waiting, "
          "%llu us for touch",
          name, (unsigned)frame_count, (unsigned long long)(clockNowMs() - start_ms),
          (unsigned long long)(slowest_ns / 1000),
          (unsigned long long)(armTicksToNs(waiting_ticks) / 1000),
          (unsigned long long)(armTicksToNs(touch_ticks) / 1000));
    return true;
}

/* Starts fast and slows down at the end. */
static u32 easeOut(u32 progress) {
    const u32 left = PROGRESS_MAX - progress;
    return PROGRESS_MAX - left * left / PROGRESS_MAX;
}

/* The card in card_pixels slides in from the side of the screen. A centered one, which has
 * no side, only moves by the gap that separates it from the next. */
static void drawEntering(void* context, u32 progress) {
    const VisibleCard* card = context;
    const u32 eased = easeOut(progress);
    const ImageArea place = areaOf(card);
    const ImageSource source = drawnCard(card);
    ImageArea path = place;
    s32 left_px = (s32)place.left_px;
    s32 top_px = (s32)place.top_px;
    const s32 side_px =
        (s32)(imagePx(card->width_px + SCREEN_MARGIN_PX) * (PROGRESS_MAX - eased) / PROGRESS_MAX);
    const s32 gap_px = (s32)(imagePx(SCREEN_GAP_PX) * (PROGRESS_MAX - eased) / PROGRESS_MAX);
    switch (columnOf(card)) {
    case Column_Right:
        left_px += side_px;
        path.width_px = IMAGE_WIDTH_PX - path.left_px;
        break;
    case Column_Left:
        left_px -= side_px;
        path.width_px += path.left_px;
        path.left_px = 0;
        break;
    case Column_Center:
        path.height_px += imagePx(SCREEN_GAP_PX);
        if (isAtBottom(card)) {
            top_px -= gap_px;
            path.top_px -= imagePx(SCREEN_GAP_PX);
        } else {
            top_px += gap_px;
        }
        break;
    }
    imageWrite(g_overlay.pixels, path, &source, left_px, top_px,
               eased * IMAGE_OPAQUE / PROGRESS_MAX);
}

static void drawLeaving(void* context, u32 progress) {
    // The image only has the faded pixels, so each frame fades them a bit more.
    u32* previous_opacity = context;
    const u32 opacity = (PROGRESS_MAX - progress) * IMAGE_OPAQUE / PROGRESS_MAX;
    for (u32 i = 0; i < g_card_count; i++) {
        if (g_cards[i].ended) {
            imageFade(g_overlay.pixels, areaOf(&g_cards[i]),
                      opacity * IMAGE_OPAQUE / *previous_opacity);
        }
    }
    *previous_opacity = opacity;
}

typedef struct {
    u32 start_px[VISIBLE_CAPACITY];
    u32 target_px[VISIBLE_CAPACITY];
} Moves;

static void moveCard(VisibleCard* card, u32 offset_px) {
    if (offset_px == card->offset_px) {
        return;
    }
    const ImageArea area = areaOf(card);
    card->offset_px = offset_px;
    imageMove(g_overlay.pixels, area, (s32)areaOf(card).top_px - (s32)area.top_px);
}

static void drawMoving(void* context, u32 progress) {
    const Moves* moves = context;
    const u32 eased = easeOut(progress);
    // Each card must move into space that is already free. So those that go toward their
    // edge start with the nearest, and those that go away with the farthest.
    for (u32 i = 0; i < g_card_count; i++) {
        if (moves->target_px[i] < moves->start_px[i]) {
            const u32 distance_px = moves->start_px[i] - moves->target_px[i];
            moveCard(&g_cards[i], moves->start_px[i] - distance_px * eased / PROGRESS_MAX);
        }
    }
    for (u32 i = g_card_count; i-- > 0;) {
        if (moves->target_px[i] > moves->start_px[i]) {
            const u32 distance_px = moves->target_px[i] - moves->start_px[i];
            moveCard(&g_cards[i], moves->start_px[i] + distance_px * eased / PROGRESS_MAX);
        }
    }
}

/* Moves the cards that follow others which left or changed their height. Returns false
 * when the display is closed. */
static bool closeGaps(void) {
    Moves moves;
    bool any = false;
    for (u32 i = 0; i < g_card_count; i++) {
        moves.start_px[i] = g_cards[i].offset_px;
        moves.target_px[i] = findOffset(g_cards[i].position, i);
        any = any || moves.start_px[i] != moves.target_px[i];
    }
    return !any || animate("moving", MOVE_MS, drawMoving, &moves);
}

/* Stacks */

static bool markEndedCards(void) {
    bool any = false;
    StackCard ended;
    while (leaderRemoveEnded(&ended)) {
        VisibleCard* card = findVisible(ended.owner_pid, ended.id);
        if (card != NULL) {
            card->ended = true;
            any = true;
        }
    }
    return any;
}

/* Fades out the cards that ended, then closes the gaps they leave. */
static void removeEndedCards(void) {
    if (!markEndedCards()) {
        return;
    }
    u32 opacity = IMAGE_OPAQUE;
    if (!animate("leaving", LEAVE_MS, drawLeaving, &opacity)) {
        return;
    }
    u32 kept = 0;
    for (u32 i = 0; i < g_card_count; i++) {
        if (!g_cards[i].ended) {
            g_cards[kept++] = g_cards[i];
        }
    }
    g_card_count = kept;
    (void)closeGaps();
}

static void enterCard(const ReadyCard* ready, const CardLayout* layout) {
    VisibleCard* card = &g_cards[g_card_count];
    *card = (VisibleCard){
        .owner_pid = ready->owner_pid,
        .id = ready->id,
        .position = ready->position,
        .offset_px = findOffset(ready->position, g_card_count),
        .width_px = layout->width_px,
        .height_px = layout->height_px,
        .ignore_touch = layout->notification->ignore_touch,
    };
    g_card_count++;
    const ImageArea area = areaOf(card);
    TRACE("notify: card %u of pid %llu enters at %u, %u px after %llu ms", (unsigned)ready->id,
          (unsigned long long)ready->owner_pid, (unsigned)area.left_px, (unsigned)area.top_px,
          (unsigned long long)(clockNowMs() - ready->arrival_ms));
    const Column column = columnOf(card);
    overlayDrawOn(&g_overlay, column == Column_Left ? 0 : area.left_px,
                  column == Column_Right ? IMAGE_WIDTH_PX : area.left_px + area.width_px);
    (void)animate("entering", ENTER_MS, drawEntering, card);
}

typedef struct {
    ImageArea previous;
    const VisibleCard* card;
} Change;

static void drawChanged(void* context, u32 progress) {
    (void)progress;
    const Change* change = context;
    const ImageArea area = areaOf(change->card);
    const ImageSource source = drawnCard(change->card);
    // SW2Transfer: with one image, clearing it first would blink on the screen.
    if (memcmp(&change->previous, &area, sizeof(area)) != 0) {
        imageClear(g_overlay.pixels, change->previous);
    }
    imageWrite(g_overlay.pixels, area, &source, (s32)area.left_px, (s32)area.top_px,
               IMAGE_OPAQUE);
}

static void changeCard(const ReadyCard* ready, const CardLayout* layout) {
    VisibleCard* card = findVisible(ready->owner_pid, ready->id);
    if (card == NULL) {
        return;
    }
    const Change change = {.previous = areaOf(card), .card = card};
    const bool grows = layout->height_px > card->height_px;
    const u32 previous_width_px = card->width_px;
    const u32 previous_height_px = card->height_px;
    if (grows) {
        // Make room first. The card itself stays: only those after it use its height.
        card->height_px = layout->height_px;
        const bool open = closeGaps();
        card->height_px = previous_height_px;
        if (!open) {
            return;
        }
    }
    card->width_px = layout->width_px;
    card->height_px = layout->height_px;
    card->ignore_touch = layout->notification->ignore_touch;
    if (card->width_px > previous_width_px) {
        const ImageArea area = areaOf(card);
        overlayDrawOn(&g_overlay, area.left_px, area.left_px + area.width_px);
    }
    if (animate("changing", 0, drawChanged, (void*)&change) && !grows) {
        (void)closeGaps();
    }
}

/* Returns false when no card can be shown for now. */
static bool showNextCard(void) {
    ReadyCard card;
    if (!leaderGetReady(&card)) {
        return false;
    }
    if (!prepareDisplay(&card)) {
        // Finished cards let the next one try.
        return clockNowMs() < g_ultrahand_until_ms;
    }
    Notification notification;
    CardLayout layout;
    if (!layOutCard(&card, &notification, &layout)) {
        return true;
    }
    const PlaceResult result = leaderPlace(&card, layout.height_px);
    if (result == PlaceResult_Placed) {
        drawCard(&layout);
        if (card.is_update) {
            changeCard(&card, &layout);
        } else {
            enterCard(&card, &layout);
        }
    }
    // Without room for this one, another position can have some.
    return true;
}

bool screenCheckTouch(void) {
    u32 x_px = 0;
    u32 y_px = 0;
    if (!g_open) {
        return false;
    }
    if (g_visible && touchCaptureDown()) {
        // SW2Transfer: for a screenshot, of what is behind the cards. When they can't come
        // back, the next frame fails or they end by themselves.
        (void)overlayStepAside(&g_overlay, touchCaptureDown);
    }
    if (g_visible) {
        overlayFollow(&g_overlay, touchHomeDown());
    }
    if (touchFindPress(&g_workspace->touch, &x_px, &y_px)) {
        for (u32 i = 0; i < g_card_count; i++) {
            const ImageArea area = areaOf(&g_cards[i]);
            // Positions before the area become too large, like those after it.
            if (!g_cards[i].ignore_touch && x_px - area.left_px < area.width_px &&
                y_px - area.top_px < area.height_px) {
                TRACE("notify: card %u of pid %llu touched", (unsigned)g_cards[i].id,
                      (unsigned long long)g_cards[i].owner_pid);
                leaderClose(g_cards[i].owner_pid, g_cards[i].id);
            }
        }
    }
    return true;
}

void screenUpdate(void) {
    // Entering takes time, during which other cards can end.
    do {
        removeEndedCards();
    } while (showNextCard());
    if (g_open && g_card_count == 0) {
        screenClose();
    }
}
