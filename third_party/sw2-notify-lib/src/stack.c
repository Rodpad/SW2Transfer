#include "stack.h"

#include <stddef.h>

static bool isArriving(const StackCard* card) {
    return card->state == StackState_Receiving || card->state == StackState_Ready;
}

bool stackNeedsContent(const StackCard* card) {
    return card->state == StackState_Receiving ||
           (card->state == StackState_Shown && card->update == StackUpdate_Receiving);
}

bool stackIsPending(const StackCard* card) {
    return isArriving(card) ||
           (card->state == StackState_Shown && card->update != StackUpdate_None);
}

static bool isBefore(const StackCard* a, const StackCard* b) {
    if (a->arrival_ms != b->arrival_ms) {
        return a->arrival_ms < b->arrival_ms;
    }
    if (a->owner_pid != b->owner_pid) {
        return a->owner_pid < b->owner_pid;
    }
    return a->id < b->id;
}

/* A Ready or Shown card does not need its owner any more, so it stays. */
void stackForgetSilentOwners(Stack* stack, uint64_t now_ms) {
    for (uint32_t i = 0; i < STACK_CAPACITY; i++) {
        StackCard* card = &stack->cards[i];
        const bool needs_owner = card->state == StackState_Waiting ||
                                 card->state == StackState_Receiving ||
                                 card->state == StackState_Done;
        if (needs_owner && now_ms > card->last_seen_ms &&
            now_ms - card->last_seen_ms > STACK_LEASE_MS) {
            card->state = StackState_Unused;
        }
    }
}

static uint32_t countArriving(const Stack* stack, uint32_t position) {
    uint32_t count = 0;
    for (uint32_t i = 0; i < STACK_CAPACITY; i++) {
        count += isArriving(&stack->cards[i]) && stack->cards[i].position == position;
    }
    return count;
}

static bool isFirstWaiting(const Stack* stack, const StackCard* candidate) {
    for (uint32_t i = 0; i < STACK_CAPACITY; i++) {
        const StackCard* card = &stack->cards[i];
        if (card != candidate && card->state == StackState_Waiting &&
            card->position == candidate->position && isBefore(card, candidate)) {
            return false;
        }
    }
    return true;
}

StackCard* stackFind(Stack* stack, uint64_t owner_pid, uint32_t id) {
    for (uint32_t i = 0; i < STACK_CAPACITY; i++) {
        StackCard* card = &stack->cards[i];
        if (card->state != StackState_Unused && card->owner_pid == owner_pid && card->id == id) {
            return card;
        }
    }
    return NULL;
}

static StackCard* addCard(Stack* stack) {
    for (uint32_t i = 0; i < STACK_CAPACITY; i++) {
        if (stack->cards[i].state == StackState_Unused) {
            return &stack->cards[i];
        }
    }
    return NULL;
}

/* The owner changed the content: the card needs it again. */
static void startUpdate(StackCard* card, const StackRequest* request, uint64_t now_ms) {
    if (card->state == StackState_Shown && now_ms >= card->end_ms) {
        return;  // It is about to leave, perhaps because the user touched it.
    }
    card->revision = request->revision;
    card->remaining_ms = request->remaining_ms;
    card->wanted_px = 0;
    if (card->state == StackState_Shown) {
        card->update = StackUpdate_Receiving;
        card->end_ms = now_ms + request->remaining_ms;
    } else if (card->state == StackState_Ready) {
        card->state = StackState_Receiving;
    }
}

StackCard* stackAsk(Stack* stack, const StackRequest* request, uint64_t now_ms) {
    stackForgetSilentOwners(stack, now_ms);
    StackCard* card = stackFind(stack, request->owner_pid, request->id);
    if (card == NULL) {
        card = addCard(stack);
        if (card == NULL) {
            return NULL;
        }
        *card = (StackCard){
            .state = StackState_Waiting,
            .id = request->id,
            .revision = request->revision,
            .position = request->position % STACK_POSITION_COUNT,
            .owner_pid = request->owner_pid,
            .arrival_ms = request->arrival_ms,
            .remaining_ms = request->remaining_ms,
        };
    } else if (card->revision != request->revision) {
        startUpdate(card, request, now_ms);
    }
    card->last_seen_ms = now_ms;
    if (card->state == StackState_Waiting && isFirstWaiting(stack, card) &&
        countArriving(stack, card->position) < STACK_PENDING_LIMIT) {
        card->state = StackState_Receiving;
    }
    return card;
}

void stackSetReady(StackCard* card) {
    if (card->state == StackState_Receiving) {
        card->state = StackState_Ready;
    } else if (card->state == StackState_Shown && card->update == StackUpdate_Receiving) {
        card->update = StackUpdate_Ready;
    }
}

/* Returns whether a card can have this height, with all those of its column. */
static bool hasRoom(const Stack* stack, const StackCard* candidate, uint32_t height_px) {
    uint32_t used_px = height_px;
    for (uint32_t i = 0; i < STACK_CAPACITY; i++) {
        const StackCard* card = &stack->cards[i];
        if (card != candidate && card->state == StackState_Shown &&
            card->position % STACK_COLUMN_COUNT == candidate->position % STACK_COLUMN_COUNT) {
            used_px += stack->gap_px + card->height_px;
        }
    }
    return used_px <= stack->height_px;
}

static bool isFirstArriving(const Stack* stack, const StackCard* candidate) {
    for (uint32_t i = 0; i < STACK_CAPACITY; i++) {
        const StackCard* card = &stack->cards[i];
        if (card != candidate && isArriving(card) && card->position == candidate->position &&
            isBefore(card, candidate)) {
            return false;
        }
    }
    return true;
}

StackCard* stackNextReady(Stack* stack) {
    StackCard* first = NULL;
    for (uint32_t i = 0; i < STACK_CAPACITY; i++) {
        StackCard* card = &stack->cards[i];
        const bool ready =
            (card->state == StackState_Ready && isFirstArriving(stack, card)) ||
            (card->state == StackState_Shown && card->update == StackUpdate_Ready);
        if (ready && (card->wanted_px == 0 || hasRoom(stack, card, card->wanted_px)) &&
            (first == NULL || isBefore(card, first))) {
            first = card;
        }
    }
    return first;
}

bool stackPlace(Stack* stack, StackCard* card, uint32_t height_px, uint64_t now_ms) {
    if (!hasRoom(stack, card, height_px)) {
        card->wanted_px = height_px;
        return false;
    }
    card->state = StackState_Shown;
    card->update = StackUpdate_None;
    card->height_px = height_px;
    card->wanted_px = 0;
    card->end_ms = now_ms + card->remaining_ms;
    return true;
}

bool stackResize(Stack* stack, StackCard* card, uint32_t height_px) {
    if (!hasRoom(stack, card, height_px)) {
        card->wanted_px = height_px;
        return false;
    }
    card->update = StackUpdate_None;
    card->height_px = height_px;
    card->wanted_px = 0;
    return true;
}

bool stackRemoveEnded(Stack* stack, uint64_t now_ms, StackCard* out_ended) {
    for (uint32_t i = 0; i < STACK_CAPACITY; i++) {
        StackCard* card = &stack->cards[i];
        if (card->state == StackState_Shown && now_ms >= card->end_ms) {
            *out_ended = *card;
            stackSetDone(card, now_ms);
            return true;
        }
    }
    return false;
}

void stackSetDone(StackCard* card, uint64_t now_ms) {
    card->state = StackState_Done;
    card->last_seen_ms = now_ms;
}

void stackCancel(Stack* stack, uint64_t owner_pid, uint32_t id) {
    StackCard* card = stackFind(stack, owner_pid, id);
    if (card != NULL && card->state != StackState_Shown) {
        card->state = StackState_Unused;
    }
}

bool stackIsActive(const Stack* stack) {
    for (uint32_t i = 0; i < STACK_CAPACITY; i++) {
        if (isArriving(&stack->cards[i]) || stack->cards[i].state == StackState_Shown) {
            return true;
        }
    }
    return false;
}
