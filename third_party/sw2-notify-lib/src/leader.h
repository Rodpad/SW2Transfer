#pragma once

#include <switch.h>

#include "protocol.h"
#include "stack.h"

/* The stacks that this homebrew holds when it leads. Requests come from the plugin
 * service's thread and from the library's own thread, which also draws the cards. */

/* Accepts requests. wake_event is signaled when there is something to draw. */
void leaderStart(u32 stack_height_px, u32 gap_px, UEvent* wake_event);

/* Forgets the cards of homebrew that crashed while sending them, and frees the
 * memory that no card needs. Call it from time to time while leaderIsActive(). */
void leaderUpdate(void);

/* Refuses requests from now on: the other homebrew then choose a new leader. */
void leaderStop(void);

/* Answers a request. Returns false when this homebrew does not lead. */
bool leaderHandle(const Request* request, Reply* out_reply);

/* A card with something to draw. */
typedef struct {
    u64 owner_pid;
    u32 id;
    u32 revision;
    u32 position;
    u32 remaining_ms;
    u64 arrival_ms;
    bool is_update;  // The card is on the screen, and its content changed.
} ReadyCard;

bool leaderGetReady(ReadyCard* out_card);

/* Copies what a ready card says. Returns false when its owner canceled or changed it. */
bool leaderCopyContent(const ReadyCard* card, NotifyContent* out_content);

typedef enum {
    PlaceResult_Placed,
    PlaceResult_NoRoom,
    PlaceResult_Gone,  // Its owner canceled or changed it meanwhile.
} PlaceResult;

/* Puts a ready card on its stack, after the others, or gives it a new height if it is
 * there already. */
PlaceResult leaderPlace(const ReadyCard* card, u32 height_px);

/* Ends a ready card without showing what is ready. */
void leaderFinish(const ReadyCard* card);

/* Makes a shown card end now. */
void leaderClose(u64 owner_pid, u32 id);

/* Ends one shown card whose time is over, if any. */
bool leaderRemoveEnded(StackCard* out_ended);

/* Ends all shown cards. */
void leaderFinishShown(void);

/* Returns whether cards are shown or about to be. */
bool leaderIsActive(void);
