#include "leader.h"

#include <stdlib.h>
#include <string.h>

#include "clock.h"

static Mutex g_lock;
static Stack g_stack;
/* The pending content of each card of the stack, or NULL. */
static NotifyContent* g_contents[STACK_CAPACITY];
static UEvent* g_wake_event;
static bool g_serving;

void leaderStart(u32 stack_height_px, u32 gap_px, UEvent* wake_event) {
    mutexLock(&g_lock);
    g_stack = (Stack){.height_px = stack_height_px, .gap_px = gap_px};
    g_wake_event = wake_event;
    g_serving = true;
    mutexUnlock(&g_lock);
}

static void freeContents(bool all) {
    for (u32 i = 0; i < STACK_CAPACITY; i++) {
        if (all || !stackIsPending(&g_stack.cards[i])) {
            free(g_contents[i]);
            g_contents[i] = NULL;
        }
    }
}

void leaderUpdate(void) {
    mutexLock(&g_lock);
    stackForgetSilentOwners(&g_stack, clockNowMs());
    freeContents(false);
    mutexUnlock(&g_lock);
}

void leaderStop(void) {
    mutexLock(&g_lock);
    freeContents(true);
    g_stack = (Stack){0};
    g_wake_event = NULL;
    g_serving = false;
    mutexUnlock(&g_lock);
}

static NotifyContent** contentOf(const StackCard* card) {
    return &g_contents[card - g_stack.cards];
}

static bool allocateContent(const StackCard* card) {
    NotifyContent** content = contentOf(card);
    if (*content == NULL) {
        *content = calloc(1, sizeof(**content));
    }
    return *content != NULL;
}

static void copyPart(const StackCard* card, const Request* request) {
    const u32 offset = request->part.offset;
    const u32 size = request->part.size;
    if (size <= PROTOCOL_PART_BYTES && offset <= sizeof(NotifyContent) &&
        size <= sizeof(NotifyContent) - offset) {
        memcpy((u8*)*contentOf(card) + offset, request->part.data, size);
    }
}

static void finishContent(StackCard* card) {
    NotifyContent* content = *contentOf(card);
    content->title[sizeof(content->title) - 1] = '\0';
    content->text[sizeof(content->text) - 1] = '\0';
    stackSetReady(card);
    ueventSignal(g_wake_event);
}

static void describeCard(const StackCard* card, u64 now_ms, Reply* out_reply) {
    if (card == NULL) {
        return;
    }
    out_reply->state = stackNeedsContent(card) ? StackState_Receiving : card->state;
    if (card->state == StackState_Shown && card->end_ms > now_ms) {
        out_reply->remaining_ms = (u32)(card->end_ms - now_ms);
    }
}

static void handleAsk(const Request* request, u64 now_ms, Reply* out_reply) {
    const StackRequest asked = {
        .owner_pid = request->owner_pid,
        .id = request->id,
        .revision = request->ask.revision,
        .position = request->ask.position,
        .arrival_ms = request->ask.arrival_ms,
        .remaining_ms = request->ask.remaining_ms,
    };
    const StackCard* card = stackAsk(&g_stack, &asked, now_ms);
    describeCard(card, now_ms, out_reply);
    if (out_reply->state == StackState_Receiving && !allocateContent(card)) {
        out_reply->state = StackState_Waiting;  // Its owner asks again later.
    }
}

/* Ends a card at the next leaderRemoveEnded, so that it still leaves with an animation. */
static void endNow(StackCard* card) {
    if (card != NULL && card->state == StackState_Shown) {
        card->end_ms = 0;
        ueventSignal(g_wake_event);
    }
}

static void handleLocked(const Request* request, Reply* out_reply) {
    const u64 now_ms = clockNowMs();
    if (request->action == Action_Ask) {
        handleAsk(request, now_ms, out_reply);
        return;
    }
    StackCard* card = stackFind(&g_stack, request->owner_pid, request->id);
    if (request->action == Action_Close) {
        endNow(card);
    }
    if (request->action == Action_Cancel || request->action == Action_Close) {
        stackCancel(&g_stack, request->owner_pid, request->id);
        return;
    }
    if (card != NULL && stackNeedsContent(card) && *contentOf(card) != NULL) {
        if (request->action == Action_Part) {
            copyPart(card, request);
        } else if (request->action == Action_Finish) {
            finishContent(card);
        }
    }
    describeCard(card, now_ms, out_reply);
}

bool leaderHandle(const Request* request, Reply* out_reply) {
    *out_reply = (Reply){.magic = PROTOCOL_REPLY_MAGIC};
    mutexLock(&g_lock);
    const bool serving = g_serving;
    if (serving && request->action != Action_Hello) {
        handleLocked(request, out_reply);
    }
    mutexUnlock(&g_lock);
    return serving;
}

bool leaderGetReady(ReadyCard* out_card) {
    mutexLock(&g_lock);
    const StackCard* card = stackNextReady(&g_stack);
    if (card != NULL) {
        *out_card = (ReadyCard){
            .owner_pid = card->owner_pid,
            .id = card->id,
            .revision = card->revision,
            .position = card->position,
            .remaining_ms = card->remaining_ms,
            .arrival_ms = card->arrival_ms,
            .is_update = card->state == StackState_Shown,
        };
    }
    mutexUnlock(&g_lock);
    return card != NULL;
}

/* Finds the card again, which its owner can cancel or change at any time. */
static StackCard* findReady(const ReadyCard* ready) {
    StackCard* card = stackFind(&g_stack, ready->owner_pid, ready->id);
    if (card == NULL || card->revision != ready->revision || !stackIsPending(card) ||
        stackNeedsContent(card)) {
        return NULL;
    }
    return card;
}

bool leaderCopyContent(const ReadyCard* ready, NotifyContent* out_content) {
    mutexLock(&g_lock);
    const StackCard* card = findReady(ready);
    if (card != NULL) {
        *out_content = **contentOf(card);
    }
    mutexUnlock(&g_lock);
    return card != NULL;
}

PlaceResult leaderPlace(const ReadyCard* ready, u32 height_px) {
    PlaceResult result = PlaceResult_Gone;
    mutexLock(&g_lock);
    StackCard* card = findReady(ready);
    if (card != NULL) {
        const bool placed = ready->is_update
                                ? stackResize(&g_stack, card, height_px)
                                : stackPlace(&g_stack, card, height_px, clockNowMs());
        result = placed ? PlaceResult_Placed : PlaceResult_NoRoom;
    }
    mutexUnlock(&g_lock);
    return result;
}

void leaderFinish(const ReadyCard* ready) {
    mutexLock(&g_lock);
    StackCard* card = findReady(ready);
    if (card != NULL && ready->is_update) {
        endNow(card);
    } else if (card != NULL) {
        stackSetDone(card, clockNowMs());
    }
    mutexUnlock(&g_lock);
}

void leaderClose(u64 owner_pid, u32 id) {
    mutexLock(&g_lock);
    endNow(stackFind(&g_stack, owner_pid, id));
    mutexUnlock(&g_lock);
}

bool leaderRemoveEnded(StackCard* out_ended) {
    mutexLock(&g_lock);
    const bool removed = stackRemoveEnded(&g_stack, clockNowMs(), out_ended);
    mutexUnlock(&g_lock);
    return removed;
}

void leaderFinishShown(void) {
    StackCard ended;
    mutexLock(&g_lock);
    while (stackRemoveEnded(&g_stack, UINT64_MAX, &ended)) {
    }
    mutexUnlock(&g_lock);
}

bool leaderIsActive(void) {
    mutexLock(&g_lock);
    const bool active = stackIsActive(&g_stack);
    mutexUnlock(&g_lock);
    return active;
}
