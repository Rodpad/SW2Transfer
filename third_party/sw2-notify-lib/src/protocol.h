#pragma once

#include <switch.h>

#include "card.h"
#include "stack.h"

/* What homebrew send to the leader. Homebrew built with different versions of the
 * library must understand each other: change the number that ends PROTOCOL_COMMAND
 * when a message or a rule of the stack changes. Each version then has its own
 * leader, and they take turns on the display. */
#define PROTOCOL_COMMAND 0x54535004u  // "TSP", then the version.
#define PROTOCOL_REPLY_MAGIC 0x54535450u
#define PROTOCOL_PART_BYTES 40u

#define PROGRESS_FULL 1000u
#define PROGRESS_NONE 0xFFFFu

/* The fields of Notification with the same names. */
typedef struct {
    NotifyColors colors;
    u16 max_width_px;
    u16 progress;  // Out of PROGRESS_FULL, or PROGRESS_NONE.
    u8 type;
    u8 has_icon;
    u8 ignore_touch;
    u8 reserved;
} NotifyLook;
_Static_assert(sizeof(NotifyLook) == 28 && sizeof(NotifyLook) <= PROTOCOL_PART_BYTES, "one part");

/* A notification as the leader draws it. Texts end with a NUL. */
typedef struct {
    char title[256];
    char text[1024];  // More than a card can show, even in Japanese.
    NotifyLook look;
    u8 icon_rgba[CARD_ICON_BYTES];
} NotifyContent;

typedef enum {
    Action_Hello = 0,   // Can you lead?
    Action_Ask = 1,     // Here is a notification: what is its state?
    Action_Part = 2,    // A part of its content, when the reply was Receiving.
    Action_Finish = 3,  // Its content is complete.
    Action_Cancel = 4,  // Forget it unless it is Shown.
    Action_Close = 5,   // Forget it, and end it if it is Shown.
} Action;

/* A plugin command carries at most 64 bytes, so the content goes in parts. */
typedef struct {
    u32 action;
    u32 id;
    u64 owner_pid;
    union {
        struct {
            u64 arrival_ms;
            u32 remaining_ms;
            u32 revision;  // Grows when the content changes.
            u32 position;  // For stack.h.
        } ask;
        struct {
            u32 offset;  // In NotifyContent.
            u32 size;
            u8 data[PROTOCOL_PART_BYTES];
        } part;
    };
} Request;
_Static_assert(sizeof(Request) == 64, "request layout");

typedef struct {
    u32 magic;
    u32 state;         // StackState: Unused when the stack is full, and Receiving also
                       // when a card on screen needs its new content.
    u32 remaining_ms;  // When Shown.
    u32 reserved;
} Reply;
_Static_assert(sizeof(Reply) == 16, "reply layout");
