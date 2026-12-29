// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Which on-screen keyboard there is: plain C, so the host tests cover it. From onepluspad-2pro-macos 99d7077f,
// userland/osk/OskPolicy.h (NOTICE).
// Origin: onepluspad-2pro-macos 5a77dded, userland/osk/OskPolicy.h (letter input in a report descriptor).
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// USB HID Usage Tables 1.4: Generic Desktop Page (0x01), Keyboard (0x06).
#define OSK_HID_PAGE_GENERIC_DESKTOP 0x01u
#define OSK_HID_USAGE_GD_KEYBOARD 0x06u

// One cooldown for all fingers, including failed attempts. Subtract unsigned monotonic
// samples so the one-second interval still works across wrap and at time zero.
typedef struct {
    uint64_t lastNs;
    bool attempted;
} OskWake;

static inline bool osk_wake_on_tip(OskWake *wake, bool loginOrLocked, bool wasDown, bool down, uint64_t nowNs) {
    if (!loginOrLocked || wasDown || !down) return false;
    if (wake->attempted && nowNs - wake->lastNs < UINT64_C(1000000000)) return false;
    wake->attempted = true;
    wake->lastNs = nowNs;
    return true;
}

// First check whether an IOHIDDevice could be an external keyboard. The tablet's own HID services publish Built-In: the cover's keyboard
// (tracked through PianoKeyboard's piano-keyboard-attached instead), the buttons, the touch screen, the USB debug keyboard and the
// touch keyboard. Software keyboards must not hide the on-screen keyboard, and composite HID devices (BLE styluses, mice, gamepads,
// consumer remotes) must not only because they expose a secondary keyboard collection in DeviceUsagePairs.
static inline bool osk_is_external_keyboard(bool builtIn, const char *transport, uint32_t primaryUsagePage, uint32_t primaryUsage) {
    return !builtIn && primaryUsagePage == OSK_HID_PAGE_GENERIC_DESKTOP && primaryUsage == OSK_HID_USAGE_GD_KEYBOARD &&
           !(transport && strcmp(transport, "Virtual") == 0);
}

// A pen can itself be a keyboard with just a function key. Look for an input for Keyboard A (page 7, usage 4) in an
// individual usage or a range. Local usages belong only to the next main item (HID 1.11, 6.2.2).
static inline bool osk_types_letters(const uint8_t *d, size_t length) {
    const uint32_t a = 0x00070004u;
    uint32_t page = 0, first = UINT32_MAX;
    // A mouse can advertise a full set of keys for its programmable buttons. Look through all collections
    // for a mouse and for lock LED outputs, including those that follow the letter input.
    bool letter = false, mouseUsage = false, letters = false, mouse = false, lights = false;
    for (size_t i = 0; i < length;) {
        const uint8_t item = d[i++];
        if (item == 0xfe) {  // long item: length, tag, payload
            if (length - i < 2 || d[i] > length - i - 2) return false;
            i += 2 + d[i];
            continue;
        }
        const size_t size = (item & 3u) == 3u ? 4u : item & 3u;
        if (size > length - i) return false;
        uint32_t value = 0;
        for (size_t k = 0; k < size; ++k) value |= (uint32_t)d[i + k] << (8 * k);
        i += size;
        const uint32_t usage = size == 4 ? value : (page << 16) | value;
        switch (item & 0xfcu) {
            case 0x04: page = value; break;
            case 0x08: letter |= usage == a; mouseUsage |= usage == 0x00010002u; break;
            case 0x18: first = usage; break;
            case 0x28: letter |= first <= a && usage >= a && (first >> 16) == (usage >> 16); break;
            case 0x80: letters |= letter && !(value & 1u); break;
            case 0x90: lights |= page == 8 && !(value & 1u); break;
            case 0xa0: mouse |= mouseUsage; break;
            case 0xb0: case 0xc0: break;
            default: continue;
        }
        if ((item & 0x0c) == 0) {  // Each main item consumes its local usages.
            letter = mouseUsage = false;
            first = UINT32_MAX;
        }
    }
    return letters && (!mouse || lights);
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
    bool coverUnknown;   // waiting for the first WN8030 report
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
    if (now.switchControl || (now.coverUnknown && !now.keyboard)) return target;
    if (now.keyboard) {
        target.touch = target.system = OSK_OFF;
    } else {
        if (!now.loginOrLocked) target.touch = OSK_ON;
        // Not while ours is starting: the system's would stand on the desktop after every login.
        target.system = now.loginOrLocked || now.touchKeyboard == OSK_TOUCH_FAILED ? OSK_ON : OSK_OFF;
    }
    return target;
}

// The menu bar belongs to the application. Input source selection controls automatic raising separately.
static inline bool osk_wants_touch_app(OskFacts now) {
    return !now.switchControl && !now.loginOrLocked;
}

enum OskTouchStep { OSK_NO_STEP, OSK_START, OSK_STOP };

// On the lock screen with a physical keyboard, keep the existing orderly shutdown and wait for process exit.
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
