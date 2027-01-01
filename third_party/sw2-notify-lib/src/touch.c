#include "touch.h"

#include "image.h"
#include "trace.h"

/* The space of the positions that HID reports. */
#define TOUCH_WIDTH 1280u
#define TOUCH_HEIGHT 720u

#define MAX_FINGERS 16

static bool g_open;
static bool g_capture;
static bool g_home;
static u64 g_last_sample;
static u32 g_fingers_down;  // One bit per finger ID, in the last sample.

/* As hidInitializeTouchScreen, which ends the process when it fails. */
static Result activate(void) {
    const u64 applet_id = appletGetAppletResourceUserId();
    return serviceDispatchIn(hidGetServiceSession(), 11, applet_id, .in_send_pid = true);
}

static u32 fingerBit(const HidTouchState* touch) {
    return 1u << (touch->finger_id % 32);
}

static u32 findFingers(const HidTouchScreenState* sample) {
    u32 fingers = 0;
    for (s32 i = 0; i < sample->count && i < MAX_FINGERS; i++) {
        fingers |= fingerBit(&sample->touches[i]);
    }
    return fingers;
}

bool touchOpen(void) {
    Result rc = hidInitialize();
    if (R_SUCCEEDED(rc)) {
        rc = activate();
        if (R_FAILED(rc)) {
            hidExit();
        }
    }
    if (R_FAILED(rc)) {
        logLine("notify: touch screen unavailable rc=0x%08x", (unsigned)rc);
        return false;
    }
    g_open = true;
    // SW2Transfer: without it, only screenshots fail while a card is on the screen.
    rc = hidsysInitialize();
    if (R_SUCCEEDED(rc)) {
        rc = hidsysActivateCaptureButton();
        const Result home_rc = hidsysActivateHomeButton();
        g_home = R_SUCCEEDED(home_rc);
        if (!g_home) {
            logLine("notify: HOME button unavailable rc=0x%08x", (unsigned)home_rc);
        }
        hidsysExit();
    }
    g_capture = R_SUCCEEDED(rc);
    if (!g_capture) {
        logLine("notify: screenshot button unavailable rc=0x%08x", (unsigned)rc);
    }
    g_last_sample = 0;
    // Until the first sample, which can show a finger that was already there.
    g_fingers_down = UINT32_MAX;
    return true;
}

void touchClose(void) {
    if (g_open) {
        hidExit();
        g_open = false;
    }
}

bool touchCaptureDown(void) {
    HidCaptureButtonState state = {0};
    return g_open && g_capture && hidGetCaptureButtonStates(&state, 1) == 1 && state.buttons != 0;
}

bool touchHomeDown(void) {
    HidHomeButtonState state = {0};
    return g_open && g_home && hidGetHomeButtonStates(&state, 1) == 1 && state.buttons != 0;
}

bool touchFindPress(TouchBuffer* buffer, u32* out_x_px, u32* out_y_px) {
    if (!g_open) {
        return false;
    }
    bool found = false;
    const size_t count = hidGetTouchScreenStates(buffer->samples, TOUCH_SAMPLE_COUNT);
    // The most recent sample comes first.
    for (size_t i = count; i-- > 0;) {
        const HidTouchScreenState* sample = &buffer->samples[i];
        if (sample->sampling_number <= g_last_sample) {
            continue;
        }
        if (g_last_sample != 0) {
            for (s32 j = 0; j < sample->count && j < MAX_FINGERS; j++) {
                const HidTouchState* touch = &sample->touches[j];
                if ((g_fingers_down & fingerBit(touch)) == 0) {
                    TRACE("notify: touch at %u, %u", (unsigned)touch->x, (unsigned)touch->y);
                    *out_x_px = touch->x * IMAGE_WIDTH_PX / TOUCH_WIDTH;
                    *out_y_px = touch->y * IMAGE_HEIGHT_PX / TOUCH_HEIGHT;
                    found = true;
                }
            }
        }
        g_last_sample = sample->sampling_number;
        g_fingers_down = findFingers(sample);
    }
    return found;
}
