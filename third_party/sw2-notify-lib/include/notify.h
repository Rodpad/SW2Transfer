#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Notifications of the same position pile up, starting from its edge of the screen. */
typedef enum {
    NotifyPosition_Default = 0,  // Top right, unless notifySetDefaults changes it.
    NotifyPosition_TopRight,
    NotifyPosition_TopLeft,
    NotifyPosition_TopCenter,
    NotifyPosition_BottomRight,
    NotifyPosition_BottomLeft,
    NotifyPosition_BottomCenter,
} NotifyPosition;

/* A type gives a notification its accent color, and a symbol if it has no icon_rgba. */
typedef enum {
    NotifyType_Plain = 0,
    NotifyType_Success,
    NotifyType_Error,
    NotifyType_Warning,
    NotifyType_Info,
} NotifyType;

/* An opaque color. Each component goes from 0 to 255. */
#define NOTIFY_RGB(red, green, blue) \
    (0xFF000000u | (uint32_t)(red) << 16 | (uint32_t)(green) << 8 | (uint32_t)(blue))

/* Made with NOTIFY_RGB. Colors left at zero suit the others: background and text are
 * enough for a whole theme. */
typedef struct {
    uint32_t background;
    uint32_t text;
    uint32_t title;
    uint32_t border;
    uint32_t accent;  // The progress bar and the disc behind the symbol.
} NotifyColors;

/* Texts are UTF-8. Only text is required: leave the other fields at zero. */
typedef struct {
    const char* title;         // One line.
    const char* text;          // Up to four lines; \n starts a new one.
    const uint8_t* icon_rgba;  // Square RGBA8 image, straight alpha, shown in a disc.
    uint32_t icon_size_px;     // Side of icon_rgba, at most 1024.
    uint32_t duration_ms;      // From 1000 to 10000; 0 means 3000.
    NotifyType type;
    NotifyPosition position;
    /* The card is as narrow as its content allows. Beyond this width, from 160 to 432,
     * lines wrap; 0 means 432. Pixels of a 1280x720 screen. Centered cards stop at 368. */
    uint32_t max_width_px;
    /* Shows a bar filled to progress / progress_total, unless progress_total is 0. Such
     * a card always has its maximum width. */
    uint64_t progress;
    uint64_t progress_total;
    bool ignore_touch;  // Touching the card does not close it.
    /* Shows **bold**, *italic* and ***both*** in text. Write \* for a star that could be
     * mistaken for a style. */
    bool markdown;
    NotifyColors colors;
} Notification;

/* Names a notification of this homebrew, to follow, change or close it. Never 0 for one
 * that notifyShow accepted. There is nothing to free, and an old one is harmless: it is not
 * given to another notification. */
typedef uint32_t NotifyId;

typedef enum {
    /* Timed out, closed, touched, dropped or handed to Ultrahand. Also for an unknown id. */
    NotifyState_Ended = 0,
    NotifyState_Waiting,    // Not on screen yet.
    NotifyState_Visible,
} NotifyState;

/* Starts the library's thread. In a kaiHEN plugin, call it after
 * pluginRuntimeInitialize. While notifications are on screen, the library borrows
 * 8 MiB (12 in an NRO) from the console, or from the heap if __nx_heap_size is 0. Returns false when
 * the thread cannot start. In an NRO, call it early: the thread first looks for a plugin
 * that draws notifications, which takes most of a second. */
bool notifyInitialize(void);

/* Sends a copy of the notification and returns at once. It appears after those that
 * already have its position. When there is no room, it waits, and is dropped after 30
 * seconds. Returns 0 when text is missing, when this homebrew already has six
 * notifications waiting or on screen, when memory is short, or when the library is not
 * running. Any thread can call it, as well as notifyUpdate, notifyGetState,
 * notifyClose and notifySetDefaults. */
NotifyId notifyShow(const Notification* notification);

/* Replaces everything in a notification except its position, and restarts its
 * duration. You can call it often: the card changes at most five times per second, and
 * always ends with the last update. Returns false when the notification is over, for
 * example because the user touched it or because Ultrahand shows it. */
bool notifyUpdate(NotifyId id, const Notification* notification);

/* Returns at once, up to a tenth of a second late. */
NotifyState notifyGetState(NotifyId id);

/* Ends a notification early. Does nothing if it is over. */
void notifyClose(NotifyId id);

/* Gives later notifications a value for what they leave at zero: title, icon,
 * duration_ms, position, max_width_px and each color. The other fields of defaults are
 * ignored. A notification with "" as its title has none, and one with a type keeps the
 * symbol and the accent color of its type. NULL restores the library's values. Returns
 * false, and changes nothing, without memory for the icon. */
bool notifySetDefaults(const Notification* defaults);

/* Makes this NRO's own icon the default one. Reads it from the SD card, so call it
 * once, after notifyInitialize and notifySetDefaults. Returns false when there is no
 * icon, and always in a plugin, which has no icon. */
bool notifyUseNroIcon(void);

/* Lets this plugin draw the notifications of all homebrew using the library. Call
 * it first in the handler given to pluginServiceStart, and return 0 from the
 * handler when it returns true: the command was the library's. */
bool notifyHandleCommand(uint32_t command_id, const void* input, size_t input_size, void* output,
                        size_t* output_size);

/* Receives one message, without a newline, possibly from the library's own thread. */
typedef void (*NotifyLogger)(const char* message);

/* Sends the library's failures to logger, and each successful step too if verbose. By
 * default, or with NULL, the library logs nothing. Call it before notifyInitialize. */
void notifySetLogger(NotifyLogger logger, bool verbose);

/* Drops the waiting notifications, stops the thread and forgets the defaults. Cards on
 * screen stay until their end if another homebrew draws them, and disappear otherwise.
 * Call it before pluginServiceStop and pluginRuntimeExit, and never
 * from the service handler, which the thread may be waiting for. */
void notifyExit(void);

#ifdef __cplusplus
}
#endif
