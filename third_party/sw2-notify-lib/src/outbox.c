#include "outbox.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "clock.h"
#include "hen.h"
#include "leader.h"
#include "markdown.h"
#include "protocol.h"
#include "trace.h"

#define CAPACITY 6u
#define MAX_AGE_MS 30000u
#define MAX_ICON_SIZE_PX 1024u

#define DEFAULT_DURATION_MS 3000u
#define MIN_DURATION_MS 1000u
#define MAX_DURATION_MS 10000u

/* Between two contents of the same notification: sending and drawing one takes a few
 * milliseconds. */
#define UPDATE_INTERVAL_MS 200u

typedef struct {
    NotifyContent* content;       // NULL when the message is unused.
    NotifyContent* next_content;  // From notifyUpdate, or NULL.
    u32 next_duration_ms;
    bool closing;
    u32 id;
    u32 revision;  // Of content.
    u32 position;  // For stack.h.
    u32 duration_ms;
    u64 arrival_ms;
    u64 changed_ms;  // When content was set.
    u64 end_ms;      // Zero until it is shown.
} Message;

/* What notifySetDefaults received. Its texts and icon are in the other variables. */
typedef struct {
    Notification notification;
    char title[sizeof(((NotifyContent*)NULL)->title)];
} Defaults;

/* Protects the variables below, except the content of a used message and what describes it,
 * which only the library's thread uses. Its end is the exception: notifyGetState reads it,
 * so the thread writes it with the lock. Other threads only write to an unused message, or
 * to the next content and closing of a used one. */
static Mutex g_lock;
static Message g_messages[CAPACITY];
static u32 g_next_id;
static Defaults g_defaults;
static u8* g_default_icon;  // CARD_ICON_BYTES, or NULL.

/* The connection to the leader, opened for a first message and closed once none is left. */
typedef enum {
    Link_None,
    Link_Remote,
    Link_Local,  // This homebrew leads, or nobody can.
} LinkState;
static LinkState g_link;
static Service g_leader;

/* What the last search found, for the next connection. Only in an NRO, where searching
 * takes most of a second: a plugin searches again each time, which is fast, because a
 * wrong answer would make it lead next to another one. */
static bool g_search_done;
static HenPlugin g_found;          // The pid is zero when nobody leads.
static bool g_link_from_memory;    // g_link comes from there.

/* Messages */

static bool isContinuationByte(char byte) {
    return ((unsigned char)byte & 0xC0) == 0x80;
}

/* Cuts a long text between two characters. */
static void copyText(char* destination, size_t size, const char* source) {
    size_t length = source != NULL ? strnlen(source, size) : 0;
    if (length == size) {
        length--;
        while (length > 0 && isContinuationByte(source[length])) {
            length--;
        }
    }
    if (length > 0) {
        memcpy(destination, source, length);
    }
    destination[length] = '\0';
}

static u32 clampDuration(u32 duration_ms) {
    if (duration_ms == 0) {
        return DEFAULT_DURATION_MS;
    }
    if (duration_ms < MIN_DURATION_MS) {
        return MIN_DURATION_MS;
    }
    return duration_ms < MAX_DURATION_MS ? duration_ms : MAX_DURATION_MS;
}

static bool hasIcon(const Notification* notification) {
    return notification->icon_rgba != NULL && notification->icon_size_px != 0 &&
           notification->icon_size_px <= MAX_ICON_SIZE_PX;
}

static u16 scaleProgress(const Notification* notification) {
    if (notification->progress_total == 0) {
        return PROGRESS_NONE;
    }
    if (notification->progress >= notification->progress_total) {
        return PROGRESS_FULL;
    }
    return (u16)((double)notification->progress * PROGRESS_FULL /
                 (double)notification->progress_total);
}

static u32 firstNonZero(u32 value, u32 fallback) {
    return value != 0 ? value : fallback;
}

/* Fills content from the notification, and the rest from the defaults. Returns the duration. */
static u32 applyDefaults(const Notification* notification, NotifyContent* content) {
    mutexLock(&g_lock);
    const Notification* defaults = &g_defaults.notification;
    if (notification->title == NULL) {
        memcpy(content->title, g_defaults.title, sizeof(content->title));
    }
    // The symbol of a type says more than an icon that never changes.
    if (!content->look.has_icon && notification->type == NotifyType_Plain &&
        g_default_icon != NULL) {
        memcpy(content->icon_rgba, g_default_icon, CARD_ICON_BYTES);
        content->look.has_icon = true;
    }
    const NotifyColors* chosen = &notification->colors;
    const NotifyColors* others = &defaults->colors;
    content->look.colors = (NotifyColors){
        .background = firstNonZero(chosen->background, others->background),
        .text = firstNonZero(chosen->text, others->text),
        .title = firstNonZero(chosen->title, others->title),
        .border = firstNonZero(chosen->border, others->border),
        // A default accent would hide the difference between types.
        .accent = firstNonZero(chosen->accent,
                               notification->type == NotifyType_Plain ? others->accent : 0),
    };
    const u32 max_width_px = firstNonZero(notification->max_width_px, defaults->max_width_px);
    content->look.max_width_px =
        (u16)(max_width_px < CARD_MAX_WIDTH_PX ? max_width_px : CARD_MAX_WIDTH_PX);
    const u32 duration_ms =
        clampDuration(firstNonZero(notification->duration_ms, defaults->duration_ms));
    mutexUnlock(&g_lock);
    return duration_ms;
}

/* Returns a copy that the caller frees, or NULL without memory. */
static NotifyContent* copyNotification(const Notification* notification, u32* out_duration_ms) {
    NotifyContent* content = malloc(sizeof(*content));
    if (content == NULL) {
        return NULL;
    }
    copyText(content->title, sizeof(content->title), notification->title);
    copyText(content->text, sizeof(content->text), notification->text);
    if (notification->markdown) {
        markdownConvert(content->text);
    }
    content->look = (NotifyLook){
        .progress = scaleProgress(notification),
        .type = (u8)notification->type,
        .has_icon = hasIcon(notification),
        .ignore_touch = notification->ignore_touch,
    };
    if (content->look.has_icon) {
        cardScaleIcon(notification->icon_rgba, notification->icon_size_px, content->icon_rgba);
    }
    *out_duration_ms = applyDefaults(notification, content);
    return content;
}

/* Returns a position of stack.h, which has the same order as NotifyPosition. */
static u32 choosePosition(NotifyPosition position) {
    if (position == NotifyPosition_Default) {
        position = g_defaults.notification.position;
    }
    const u32 index = (u32)position - NotifyPosition_TopRight;
    return index < STACK_POSITION_COUNT ? index : 0;
}

NotifyId outboxShow(const Notification* notification) {
    u32 duration_ms = 0;
    NotifyContent* content = copyNotification(notification, &duration_ms);
    if (content == NULL) {
        return 0;
    }
    NotifyId id = 0;
    mutexLock(&g_lock);
    for (u32 i = 0; i < CAPACITY && id == 0; i++) {
        if (g_messages[i].content == NULL) {
            const u64 now_ms = clockNowMs();
            id = ++g_next_id;
            g_messages[i] = (Message){
                .content = content,
                .id = id,
                .position = choosePosition(notification->position),
                .duration_ms = duration_ms,
                .arrival_ms = now_ms,
                .changed_ms = now_ms,
            };
        }
    }
    mutexUnlock(&g_lock);
    if (id == 0) {
        free(content);
    }
    return id;
}

/* Returns NULL for a notification that is over. The caller holds the lock. */
static Message* findOpen(NotifyId id) {
    for (u32 i = 0; i < CAPACITY; i++) {
        Message* message = &g_messages[i];
        if (message->content != NULL && message->id == id && !message->closing) {
            return message;
        }
    }
    return NULL;
}

bool outboxChange(NotifyId id, const Notification* notification) {
    u32 duration_ms = 0;
    NotifyContent* unused = copyNotification(notification, &duration_ms);
    if (unused == NULL) {
        return false;
    }
    mutexLock(&g_lock);
    Message* message = findOpen(id);
    if (message != NULL) {
        NotifyContent* replaced = message->next_content;
        message->next_content = unused;
        message->next_duration_ms = duration_ms;
        unused = replaced;
    }
    mutexUnlock(&g_lock);
    free(unused);
    return message != NULL;
}

NotifyState outboxGetState(NotifyId id) {
    NotifyState state = NotifyState_Ended;
    mutexLock(&g_lock);
    const Message* message = findOpen(id);
    if (message != NULL && message->end_ms == 0) {
        state = NotifyState_Waiting;
    } else if (message != NULL && clockNowMs() < message->end_ms) {
        state = NotifyState_Visible;
    }
    mutexUnlock(&g_lock);
    return state;
}

void outboxClose(NotifyId id) {
    mutexLock(&g_lock);
    Message* message = findOpen(id);
    if (message != NULL) {
        message->closing = true;
    }
    mutexUnlock(&g_lock);
}

bool outboxSetDefaults(const Notification* defaults) {
    static const Notification none;
    const Notification* notification = defaults != NULL ? defaults : &none;
    u8* icon = NULL;
    if (hasIcon(notification)) {
        icon = malloc(CARD_ICON_BYTES);
        if (icon == NULL) {
            return false;
        }
        cardScaleIcon(notification->icon_rgba, notification->icon_size_px, icon);
    }
    mutexLock(&g_lock);
    g_defaults.notification = *notification;
    copyText(g_defaults.title, sizeof(g_defaults.title), notification->title);
    free(g_default_icon);
    g_default_icon = icon;
    mutexUnlock(&g_lock);
    return true;
}

bool outboxSetDefaultIcon(const u8* scaled_rgba) {
    u8* icon = NULL;
    if (scaled_rgba != NULL) {
        icon = malloc(CARD_ICON_BYTES);
        if (icon == NULL) {
            return false;
        }
        memcpy(icon, scaled_rgba, CARD_ICON_BYTES);
    }
    mutexLock(&g_lock);
    free(g_default_icon);
    g_default_icon = icon;
    mutexUnlock(&g_lock);
    return true;
}

static bool isUsed(const Message* message) {
    mutexLock(&g_lock);
    const bool used = message->content != NULL;
    mutexUnlock(&g_lock);
    return used;
}

static void forgetMessage(Message* message) {
    mutexLock(&g_lock);
    free(message->content);
    free(message->next_content);
    message->content = NULL;
    message->next_content = NULL;
    mutexUnlock(&g_lock);
}

bool outboxIsEmpty(void) {
    for (u32 i = 0; i < CAPACITY; i++) {
        if (isUsed(&g_messages[i])) {
            return false;
        }
    }
    return true;
}

/* Leader */

static u64 ownPid(void) {
    static u64 pid;
    if (pid == 0) {
        (void)svcGetProcessId(&pid, CUR_PROCESS_HANDLE);
    }
    return pid;
}

static bool sendToPlugin(Service* plugin, const Request* request, Reply* out_reply) {
    const Result rc = serviceDispatchInOut(plugin, PROTOCOL_COMMAND, *request, *out_reply);
    return R_SUCCEEDED(rc) && out_reply->magic == PROTOCOL_REPLY_MAGIC;
}

static bool acceptsHello(Service* plugin) {
    const Request hello = {.action = Action_Hello};
    Reply reply = {0};
    return sendToPlugin(plugin, &hello, &reply);
}

static void disconnect(void) {
    if (g_link == Link_Remote) {
        serviceClose(&g_leader);
    }
    g_link = Link_None;
}

/* Returns false when only a search can tell who leads. */
static bool connectFromMemory(void) {
    if (!g_search_done) {
        return false;
    }
    if (g_found.pid == 0) {
        g_link = Link_Local;
    } else if (R_SUCCEEDED(henReopenPlugin(&g_found, acceptsHello, &g_leader))) {
        g_link = Link_Remote;
    } else {
        g_search_done = false;
        return false;
    }
    g_link_from_memory = true;
    return true;
}

static void connectToLeader(void) {
    if (connectFromMemory()) {
        return;
    }
    g_link_from_memory = false;
    HenPlugin found = {0};
    const u64 start_ms = clockNowMs();
    const Result rc = henFindFirstPlugin(acceptsHello, &g_leader, &found);
    if (R_SUCCEEDED(rc) && found.pid != ownPid()) {
        g_link = Link_Remote;
    } else {
        if (R_SUCCEEDED(rc)) {
            serviceClose(&g_leader);
        }
        g_link = Link_Local;
    }
    if (!envIsNso()) {
        g_found = found;
        g_search_done = true;
    }
    TRACE("notify: leader is pid %llu, own pid %llu, rc=0x%08x, found in %llu ms",
          (unsigned long long)found.pid, (unsigned long long)ownPid(), (unsigned)rc,
          (unsigned long long)clockMsSince(start_ms));
}

void outboxPrepare(void) {
    if (!envIsNso()) {
        connectToLeader();
        disconnect();
    }
}

void outboxDisplayBusy(void) {
    if (g_link != Link_Local || !g_link_from_memory) {
        return;
    }
    // A leader started since the search. Take the messages back: it will show them.
    for (u32 i = 0; i < CAPACITY; i++) {
        if (isUsed(&g_messages[i])) {
            const Request cancel = {
                .action = Action_Cancel, .owner_pid = ownPid(), .id = g_messages[i].id};
            Reply reply;
            (void)leaderHandle(&cancel, &reply);
        }
    }
    g_search_done = false;
    disconnect();
}

/* Fails only when no leader answers, not even this homebrew. */
static bool sendRequest(Request request, Reply* out_reply) {
    request.owner_pid = ownPid();
    // The second attempt is for a leader that has just exited.
    for (u32 attempt = 0; attempt < 2; attempt++) {
        if (g_link == Link_None) {
            connectToLeader();
        }
        if (g_link == Link_Local) {
            return leaderHandle(&request, out_reply);
        }
        if (sendToPlugin(&g_leader, &request, out_reply)) {
            return true;
        }
        TRACE("notify: leader lost");
        g_search_done = false;
        disconnect();
    }
    return false;
}

static bool sendParts(const Message* message, size_t offset, size_t size) {
    while (size > 0) {
        Request request = {.action = Action_Part, .id = message->id};
        const size_t part_size = size < PROTOCOL_PART_BYTES ? size : PROTOCOL_PART_BYTES;
        request.part.offset = (u32)offset;
        request.part.size = (u32)part_size;
        memcpy(request.part.data, (const u8*)message->content + offset, part_size);
        Reply reply;
        // Another state means that the leader changed: it will ask again.
        if (!sendRequest(request, &reply) || reply.state != StackState_Receiving) {
            return false;
        }
        offset += part_size;
        size -= part_size;
    }
    return true;
}

static void sendContent(const Message* message) {
    const NotifyContent* content = message->content;
    bool sent = sendParts(message, offsetof(NotifyContent, title), strlen(content->title) + 1) &&
                sendParts(message, offsetof(NotifyContent, text), strlen(content->text) + 1) &&
                sendParts(message, offsetof(NotifyContent, look), sizeof(content->look));
    if (sent && content->look.has_icon) {
        sent = sendParts(message, offsetof(NotifyContent, icon_rgba), sizeof(content->icon_rgba));
    }
    if (sent) {
        Reply reply;
        (void)sendRequest((Request){.action = Action_Finish, .id = message->id}, &reply);
    }
}

/* Forgets the message here and, with this action, in the stack. */
static void dropMessage(Message* message, Action action) {
    // Without a leader, no stack has it.
    if (g_link != Link_None) {
        Reply reply;
        (void)sendRequest((Request){.action = action, .id = message->id}, &reply);
    }
    forgetMessage(message);
}

/* Takes what notifyUpdate and notifyClose asked for. Returns whether to close. */
static bool takeChanges(Message* message, u64 now_ms) {
    NotifyContent* replaced = NULL;
    mutexLock(&g_lock);
    if (message->next_content != NULL && now_ms - message->changed_ms >= UPDATE_INTERVAL_MS) {
        replaced = message->content;
        message->content = message->next_content;
        message->next_content = NULL;
        message->duration_ms = message->next_duration_ms;
        message->changed_ms = now_ms;
        message->revision++;
        if (message->end_ms != 0) {
            message->end_ms = now_ms + message->duration_ms;
        }
    }
    const bool closing = message->closing;
    mutexUnlock(&g_lock);
    free(replaced);
    return closing;
}

static void updateMessage(Message* message) {
    const u64 now_ms = clockNowMs();
    if (takeChanges(message, now_ms)) {
        dropMessage(message, Action_Close);
        return;
    }
    if (message->end_ms != 0 && now_ms >= message->end_ms) {
        forgetMessage(message);
        return;
    }
    if (message->end_ms == 0 && now_ms - message->arrival_ms > MAX_AGE_MS) {
        logLine("notify: dropped after waiting for %u ms", MAX_AGE_MS);
        dropMessage(message, Action_Cancel);
        return;
    }

    Request request = {.action = Action_Ask, .id = message->id};
    request.ask.arrival_ms = message->arrival_ms;
    request.ask.revision = message->revision;
    request.ask.position = message->position;
    // After a change of leader, a card that was on screen comes back for the rest of
    // its time.
    request.ask.remaining_ms =
        message->end_ms != 0 ? (u32)(message->end_ms - now_ms) : message->duration_ms;
    Reply reply;
    if (!sendRequest(request, &reply)) {
        return;
    }
    if (reply.state == StackState_Receiving) {
        sendContent(message);
    } else if (reply.state == StackState_Shown) {
        mutexLock(&g_lock);
        message->end_ms = clockNowMs() + reply.remaining_ms;
        mutexUnlock(&g_lock);
    } else if (reply.state == StackState_Done) {
        forgetMessage(message);
    }
}

void outboxUpdate(void) {
    for (u32 i = 0; i < CAPACITY; i++) {
        if (isUsed(&g_messages[i])) {
            updateMessage(&g_messages[i]);
        }
    }
    // The leader serves few sessions, so do not keep one while idle.
    if (outboxIsEmpty()) {
        disconnect();
    }
}

void outboxClear(void) {
    for (u32 i = 0; i < CAPACITY; i++) {
        if (isUsed(&g_messages[i])) {
            dropMessage(&g_messages[i], Action_Cancel);
        }
    }
    disconnect();
}
