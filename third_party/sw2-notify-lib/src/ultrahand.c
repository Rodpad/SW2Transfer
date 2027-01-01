/* The file format is described in libultrahand's NOTIFICATIONS.md. */
#include "ultrahand.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "format.h"

/* Large enough for any content: a character takes at most 6 bytes once escaped. */
#define JSON_SIZE_BYTES 8192u
_Static_assert(6 * offsetof(NotifyContent, look) + 256 <= JSON_SIZE_BYTES, "all texts fit");

/* Ultrahand's limits. It keeps a notification of 0 ms until the user closes it. */
#define MIN_DURATION_MS 500u
#define MAX_DURATION_MS 30000u
/* Ultrahand reads the application name up to the first dash. */
#define APPLICATION_NAME "sw2notify"
#define NOTIFICATION_FOLDER "/config/ultrahand/notifications"

#define RESULT_NO_TEXT MAKERESULT(Module_Libnx, LibnxError_BadInput)

typedef struct {
    char data[JSON_SIZE_BYTES];
    size_t length;
} JsonText;

/* Allocated only while a notification is written: most users do not have Ultrahand. */
typedef struct {
    JsonText json;
    char temporary_path[FS_MAX_PATH];
    char final_path[FS_MAX_PATH];
} Buffers;

static void appendCharacter(JsonText* json, char character) {
    if (json->length < sizeof(json->data)) {
        json->data[json->length++] = character;
    }
}

static void appendRaw(JsonText* json, const char* raw) {
    for (; *raw != '\0'; raw++) {
        appendCharacter(json, *raw);
    }
}

/* prefix needs no escape. */
static void appendString(JsonText* json, const char* prefix, const char* string) {
    appendCharacter(json, '"');
    appendRaw(json, prefix);
    for (; *string != '\0'; string++) {
        const unsigned char character = (unsigned char)*string;
        if (character == CARD_BOLD_MARK || character == CARD_ITALIC_MARK) {
            continue;  // Ultrahand has no styles.
        }
        if (character == '"' || character == '\\') {
            appendCharacter(json, '\\');
            appendCharacter(json, (char)character);
        } else if (character < 0x20) {
            char escape[8];
            (void)formatText(escape, sizeof(escape), "\\u%04x", character);
            appendRaw(json, escape);
        } else {
            appendCharacter(json, (char)character);
        }
    }
    appendCharacter(json, '"');
}

/* From the console's Nintendo font: it has no usual check mark, cross or warning sign. */
static const char* symbolOf(u8 type) {
    switch (type) {
    case NotifyType_Success:
        return "\uE14B ";
    case NotifyType_Error:
        return "\uE14C ";
    case NotifyType_Warning:
        return "\uE140 ";
    case NotifyType_Info:
        return "\uE14D ";
    default:
        return "";
    }
}

static u32 clampDuration(u32 duration_ms) {
    if (duration_ms < MIN_DURATION_MS) {
        return MIN_DURATION_MS;
    }
    return duration_ms < MAX_DURATION_MS ? duration_ms : MAX_DURATION_MS;
}

static void buildJson(JsonText* json, const NotifyContent* content, u32 duration_ms) {
    const char* symbol = symbolOf(content->look.type);
    const bool has_title = content->title[0] != '\0';
    appendCharacter(json, '{');
    if (has_title) {
        appendRaw(json, "\"title\":");
        appendString(json, symbol, content->title);
        appendCharacter(json, ',');
    }
    appendRaw(json, "\"text\":");
    appendString(json, has_title ? "" : symbol, content->text);
    char duration[32];
    (void)formatText(duration, sizeof(duration), ",\"duration\":%u}",
                   (unsigned)clampDuration(duration_ms));
    appendRaw(json, duration);
}

/* The console reads the whole buffer, so what follows the path must be zero. */
__attribute__((format(printf, 2, 3))) static void setPath(char path[FS_MAX_PATH],
                                                          const char* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    memset(path, 0, FS_MAX_PATH);
    (void)formatTextList(path, FS_MAX_PATH, format, arguments);
    va_end(arguments);
}

static Result ensureNotificationFolder(FsFileSystem* sd, char path[FS_MAX_PATH]) {
    FsDirEntryType type;
    setPath(path, "/config/ultrahand");
    Result rc = fsFsGetEntryType(sd, path, &type);
    setPath(path, NOTIFICATION_FOLDER);
    if (R_SUCCEEDED(rc) && R_FAILED(fsFsGetEntryType(sd, path, &type))) {
        rc = fsFsCreateDirectory(sd, path);
    }
    return rc;
}

static Result writeNewFile(FsFileSystem* sd, const char* path, const JsonText* json) {
    Result rc = fsFsCreateFile(sd, path, (s64)json->length, 0);
    if (R_FAILED(rc)) {
        return rc;
    }
    FsFile file;
    rc = fsFsOpenFile(sd, path, FsOpenMode_Write, &file);
    if (R_SUCCEEDED(rc)) {
        rc = fsFileWrite(&file, 0, json->data, json->length, FsWriteOption_Flush);
        fsFileClose(&file);
    }
    if (R_FAILED(rc)) {
        (void)fsFsDeleteFile(sd, path);
    }
    return rc;
}

static Result publish(FsFileSystem* sd, Buffers* buffers) {
    // Ultrahand compares this tick with its own start to drop stale files.
    const unsigned long long tick = armGetSystemTick();
    char* temporary_path = buffers->temporary_path;
    char* final_path = buffers->final_path;
    setPath(temporary_path, NOTIFICATION_FOLDER "/" APPLICATION_NAME "-%llu.tmp", tick);
    setPath(final_path, NOTIFICATION_FOLDER "/" APPLICATION_NAME "-%llu.notify", tick);

    // Ultrahand polls the folder, so the file must be complete once it is visible.
    Result rc = writeNewFile(sd, temporary_path, &buffers->json);
    if (R_SUCCEEDED(rc)) {
        rc = fsFsRenameFile(sd, temporary_path, final_path);
        if (R_FAILED(rc)) {
            (void)fsFsDeleteFile(sd, temporary_path);
        }
    }
    if (R_SUCCEEDED(rc)) {
        rc = fsFsCommit(sd);
    }
    return rc;
}

static Result writeNotification(Buffers* buffers) {
    Result rc = fsInitialize();
    if (R_FAILED(rc)) {
        return rc;
    }
    FsFileSystem sd;
    rc = fsOpenSdCardFileSystem(&sd);
    if (R_SUCCEEDED(rc)) {
        rc = ensureNotificationFolder(&sd, buffers->temporary_path);
        if (R_SUCCEEDED(rc)) {
            rc = publish(&sd, buffers);
        }
        fsFsClose(&sd);
    }
    fsExit();
    return rc;
}

Result ultrahandNotify(const NotifyContent* content, u32 duration_ms) {
    // Ultrahand would ignore the file and never delete it.
    if (content->text[0] == '\0') {
        return RESULT_NO_TEXT;
    }
    Buffers* buffers = calloc(1, sizeof(*buffers));
    if (buffers == NULL) {
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    }
    buildJson(&buffers->json, content, duration_ms);
    const Result rc = writeNotification(buffers);
    free(buffers);
    return rc;
}
