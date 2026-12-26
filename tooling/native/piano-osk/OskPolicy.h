// SPDX-License-Identifier: BSD-2-Clause-Patent
// Which on-screen keyboard there is: plain C, so the host tests cover it. From onepluspad-2pro-macos 99d7077f,
// userland/osk/OskPolicy.h (NOTICE).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// USB HID Usage Tables 1.4: Generic Desktop Page (0x01), Keyboard (0x06).
#define OSK_HID_PAGE_GENERIC_DESKTOP 0x01u
#define OSK_HID_USAGE_GD_KEYBOARD 0x06u

// Classify an IOHIDDevice as an external physical keyboard. The tablet's own HID services publish Built-In: the cover's keyboard
// (tracked through PianoKeyboard's piano-keyboard-attached instead), the buttons, the touch screen, the USB debug keyboard and the
// touch keyboard. Software keyboards must not hide the on-screen keyboard, and composite HID devices (BLE styluses, mice, gamepads,
// consumer remotes) must not only because they expose a secondary keyboard collection in DeviceUsagePairs.
static inline bool osk_is_external_keyboard(bool builtIn, const char *transport, uint32_t primaryUsagePage, uint32_t primaryUsage) {
    return !builtIn && primaryUsagePage == OSK_HID_PAGE_GENERIC_DESKTOP && primaryUsage == OSK_HID_USAGE_GD_KEYBOARD &&
           !(transport && strcmp(transport, "Virtual") == 0);
}

// PianoTouchKeyboard's application, as far as it has been heard of.
enum OskTouch {
    OSK_TOUCH_ABSENT,    // the system starts it only when a text first has the focus, so the daemon does
    OSK_TOUCH_STARTING,
    OSK_TOUCH_THERE,     // its HID device is
    OSK_TOUCH_STOPPING,  // it was told to end: a physical keyboard is there
    OSK_TOUCH_FAILED,    // until its device is there after all, or a physical keyboard was
};

typedef struct {
    bool switchControl;  // it draws a keyboard of its own
    bool keyboard;       // the cover's or an external one
    bool loginOrLocked;  // no input method runs there, the system's keyboard does
    enum OskTouch touchKeyboard;
} OskFacts;

enum OskState { OSK_LEAVE, OSK_ON, OSK_OFF };

typedef struct {
    enum OskState touch;   // PianoTouchKeyboard
    enum OskState system;  // the Accessibility Keyboard
} OskTarget;

static inline OskTarget osk_target(OskFacts now) {
    OskTarget target = {OSK_LEAVE, OSK_LEAVE};
    if (now.switchControl) return target;
    if (now.keyboard) {
        target.touch = target.system = OSK_OFF;
    } else {
        if (!now.loginOrLocked) target.touch = OSK_ON;
        // Not while ours is starting: the system's would stand on the desktop after every login.
        target.system = now.loginOrLocked || now.touchKeyboard == OSK_TOUCH_FAILED ? OSK_ON : OSK_OFF;
    }
    return target;
}

enum OskTouchStep { OSK_NO_STEP, OSK_START, OSK_STOP };

// Beside a physical keyboard the application ends, with its menu bar item, its touch monitor and whatever the user had raised; when
// that keyboard goes it starts as it does at login.
static inline enum OskTouchStep osk_touch_step(enum OskTouch *touch, enum OskState wanted) {
    if (wanted == OSK_ON && *touch == OSK_TOUCH_ABSENT) {
        *touch = OSK_TOUCH_STARTING;
        return OSK_START;
    }
    if (wanted == OSK_OFF && (*touch == OSK_TOUCH_THERE || *touch == OSK_TOUCH_STOPPING)) {
        *touch = OSK_TOUCH_STOPPING;
        return OSK_STOP;
    }
    if (wanted == OSK_OFF && *touch == OSK_TOUCH_FAILED) *touch = OSK_TOUCH_ABSENT;
    return OSK_NO_STEP;
}

// Its HID device has gone. One that was told to end is over only with its process: until then the system would hand out the old one.
static inline void osk_touch_gone(enum OskTouch *touch) {
    if (*touch == OSK_TOUCH_THERE) *touch = OSK_TOUCH_FAILED;
}

static inline void osk_touch_exited(enum OskTouch *touch) {
    if (*touch == OSK_TOUCH_STOPPING) *touch = OSK_TOUCH_ABSENT;
    else if (*touch == OSK_TOUCH_STARTING) *touch = OSK_TOUCH_FAILED;
}

// The system's keyboard: what was wanted of it last, and whether that has been seen since.
typedef struct {
    enum OskState wanted;
    bool applied;
} OskSystem;

// With what is wanted now and the switch as it reads, before a write and after it: false, it is not as it should be. KNOWN: the
// preferences' server gave the reading; without that nothing is confirmed. Where it is
// the only way to type it comes back whenever it is closed; otherwise it is closed once and is then the user's to open.
static inline bool osk_applied(OskSystem *system, enum OskState wanted, bool known, bool enabled) {
    if (wanted == OSK_LEAVE || (known && enabled == (wanted == OSK_ON))) system->applied = true;
    else if (wanted == OSK_ON || wanted != system->wanted) system->applied = false;
    system->wanted = wanted;
    return system->applied;
}

#ifdef __cplusplus
}
#endif
