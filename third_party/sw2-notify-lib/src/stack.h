#pragma once

#include <stdbool.h>
#include <stdint.h>

/* The rules of the stacks of cards that all homebrew share, without any console API
 * so that they can be tested on a PC. One homebrew, the leader, holds the stacks and
 * draws them. Each homebrew keeps its own notifications until they end, and asks the
 * leader about them again and again. This lets a new leader rebuild the stacks when
 * the previous one exits. */

/* Shown or not. The others ask again until there is a place. */
#define STACK_CAPACITY 32u
/* Cards of one position whose content is arriving or waits for room on the screen. */
#define STACK_PENDING_LIMIT 2u
/* An unshown notification is forgotten when its owner is silent for this long. */
#define STACK_LEASE_MS 3000u

/* Positions 0 to 2 pile up from the top of the screen, and 3 to 5 from the bottom of the
 * same columns. */
#define STACK_COLUMN_COUNT 3u
#define STACK_POSITION_COUNT (2u * STACK_COLUMN_COUNT)

typedef enum {
    StackState_Unused = 0,
    StackState_Waiting,    // Until its position has fewer pending cards.
    StackState_Receiving,  // Its owner must send the content.
    StackState_Ready,      // Its content is complete.
    StackState_Shown,
    StackState_Done,       // Shown long enough, closed, dropped or shown elsewhere.
} StackState;

/* A new content for a card that is Shown. */
typedef enum {
    StackUpdate_None = 0,
    StackUpdate_Receiving,
    StackUpdate_Ready,
} StackUpdate;

typedef struct {
    StackState state;
    StackUpdate update;
    uint32_t id;  // Unique for its owner.
    uint32_t revision;  // Of the content that its owner sent or must send.
    uint32_t position;
    uint64_t owner_pid;
    uint64_t arrival_ms;  // On the clock that all processes share.
    uint64_t last_seen_ms;
    uint64_t end_ms;        // When Shown.
    uint32_t remaining_ms;  // Before it is Shown.
    uint32_t height_px;     // When Shown.
    uint32_t wanted_px;     // The height of a pending content that had no room, or 0.
} StackCard;

/* Zero-initialize it, then set height_px, the height available to a column. */
typedef struct {
    StackCard cards[STACK_CAPACITY];
    uint32_t height_px;
    uint32_t gap_px;
} Stack;

/* What an owner says about its notification. */
typedef struct {
    uint64_t owner_pid;
    uint32_t id;
    uint32_t revision;  // Grows when the content changes.
    uint32_t position;
    uint64_t arrival_ms;
    uint32_t remaining_ms;  // On the screen, counted from when it is Shown.
} StackRequest;

/* Forgets the notifications whose owner has been silent for STACK_LEASE_MS. */
void stackForgetSilentOwners(Stack* stack, uint64_t now_ms);

/* Tells the stack that a notification still exists, adding it if needed. Returns its
 * card, or NULL when the stack is full. */
StackCard* stackAsk(Stack* stack, const StackRequest* request, uint64_t now_ms);

/* Returns the card of a notification, or NULL. */
StackCard* stackFind(Stack* stack, uint64_t owner_pid, uint32_t id);

/* Returns whether the owner of a card must send its content. */
bool stackNeedsContent(const StackCard* card);

/* Returns whether a complete or partial content waits to be drawn. */
bool stackIsPending(const StackCard* card);

/* Marks the content that a card needs as complete. */
void stackSetReady(StackCard* card);

/* Returns a card whose content can be drawn, or NULL. New cards of a position appear in
 * order of arrival, so one whose content is still arriving holds back the later ones.
 * Skips the cards that stackPlace and stackResize refused, until there is room. */
StackCard* stackNextReady(Stack* stack);

/* Shows a Ready card after the others of its position. Returns false when there is no
 * room yet. */
bool stackPlace(Stack* stack, StackCard* card, uint32_t height_px, uint64_t now_ms);

/* Gives a Shown card the height of its new content, which is then no longer pending.
 * Returns false when there is no room yet. */
bool stackResize(Stack* stack, StackCard* card, uint32_t height_px);

/* Ends one card whose time is over, and copies it as it was. Returns false when there
 * is none. */
bool stackRemoveEnded(Stack* stack, uint64_t now_ms, StackCard* out_ended);

/* Ends a card that will not be shown. */
void stackSetDone(StackCard* card, uint64_t now_ms);

/* Forgets a notification that is not Shown yet. */
void stackCancel(Stack* stack, uint64_t owner_pid, uint32_t id);

/* Returns whether cards are shown or about to be. */
bool stackIsActive(const Stack* stack);
