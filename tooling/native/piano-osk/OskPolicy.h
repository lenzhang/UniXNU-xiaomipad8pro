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

// USB HID Usage Tables 1.4: Generic Desktop (0x01), Keyboard/Keypad (0x07), Button (0x09), Consumer (0x0C), Digitizer (0x0D).
#define OSK_HID_PAGE_GENERIC_DESKTOP 0x01u
#define OSK_HID_USAGE_GD_POINTER 0x01u
#define OSK_HID_USAGE_GD_MOUSE 0x02u
#define OSK_HID_USAGE_GD_KEYBOARD 0x06u
#define OSK_HID_USAGE_GD_KEYPAD 0x07u
#define OSK_HID_USAGE_GD_X 0x30u
#define OSK_HID_USAGE_GD_Y 0x31u
#define OSK_HID_USAGE_GD_WHEEL 0x38u

#define OSK_HID_PAGE_KEYBOARD_OR_KEYPAD 0x07u
#define OSK_HID_USAGE_KEY_A 0x04u
#define OSK_HID_USAGE_KEY_RIGHT_GUI 0xe7u

#define OSK_HID_PAGE_BUTTON 0x09u

#define OSK_HID_PAGE_CONSUMER 0x0cu
#define OSK_HID_USAGE_CSMR_CONTROL 0x01u
#define OSK_HID_USAGE_CSMR_POWER 0x30u
#define OSK_HID_USAGE_CSMR_RESET 0x31u
#define OSK_HID_USAGE_CSMR_SLEEP 0x32u
#define OSK_HID_USAGE_CSMR_MENU 0x40u
#define OSK_HID_USAGE_CSMR_LOCK 0x019eu
#define OSK_HID_USAGE_CSMR_AC_PAN 0x0238u

#define OSK_HID_PAGE_DIGITIZER 0x0du
#define OSK_HID_USAGE_DIG_TOUCH_SCREEN 0x04u
#define OSK_HID_USAGE_DIG_TOUCH_PAD 0x05u
#define OSK_HID_USAGE_DIG_TIP_SWITCH 0x42u

#define OSK_HID_PAGE_APPLE_VENDOR_TOP_CASE 0x00ffu
#define OSK_HID_USAGE_AV_TOP_CASE_KEYBOARD_FN 0x03u

// One cooldown for all local wake inputs, including failed attempts. Subtract unsigned monotonic
// samples so the one-second interval still works across wrap and at time zero.
typedef struct {
    uint64_t lastNs;
    bool attempted;
} OskWake;

static inline bool osk_wake_try(OskWake *wake, bool allowed, uint64_t nowNs) {
    if (!allowed) return false;
    if (wake->attempted && nowNs - wake->lastNs < UINT64_C(1000000000)) return false;
    wake->attempted = true;
    wake->lastNs = nowNs;
    return true;
}

static inline bool osk_wake_on_tip(OskWake *wake, bool wakeActive, bool wasDown, bool down, uint64_t nowNs) {
    if (!wakeActive || wasDown || !down) return false;
    return osk_wake_try(wake, true, nowNs);
}

enum OskWakeDevice {
    OSK_WAKE_NONE = 0,
    OSK_WAKE_SCREEN,    // direct-touch digitizer (watched continuously for Tip Switch press edges)
    OSK_WAKE_KEYBOARD,  // cover or external keyboard/keypad (opened only while locked, at login, or display-off)
    OSK_WAKE_POINTER,   // cover touchpad, multitouch trackpad, or external mouse/pointer/trackpad (gated likewise)
    OSK_WAKE_CONSUMER,  // physical power/wake buttons or standalone consumer control (gated likewise)
};

static inline enum OskWakeDevice osk_wake_device(const char *transport,
                                                 const char *product,
                                                 const char *touchProduct,
                                                 uint32_t primaryUsagePage,
                                                 uint32_t primaryUsage) {
    if (primaryUsagePage == OSK_HID_PAGE_DIGITIZER && primaryUsage == OSK_HID_USAGE_DIG_TOUCH_SCREEN)
        return product && strcmp(product, "Piano Touch Screen (native)") == 0 ? OSK_WAKE_SCREEN : OSK_WAKE_NONE;
    if ((transport && strcmp(transport, "Virtual") == 0) ||
        (product && touchProduct && strcmp(product, touchProduct) == 0))
        return OSK_WAKE_NONE;
    if (primaryUsagePage == OSK_HID_PAGE_GENERIC_DESKTOP &&
        (primaryUsage == OSK_HID_USAGE_GD_KEYBOARD || primaryUsage == OSK_HID_USAGE_GD_KEYPAD))
        return OSK_WAKE_KEYBOARD;
    if ((primaryUsagePage == OSK_HID_PAGE_GENERIC_DESKTOP &&
         (primaryUsage == OSK_HID_USAGE_GD_MOUSE || primaryUsage == OSK_HID_USAGE_GD_POINTER)) ||
        (primaryUsagePage == OSK_HID_PAGE_DIGITIZER && primaryUsage == OSK_HID_USAGE_DIG_TOUCH_PAD))
        return OSK_WAKE_POINTER;
    if (primaryUsagePage == OSK_HID_PAGE_CONSUMER && primaryUsage == OSK_HID_USAGE_CSMR_CONTROL)
        return OSK_WAKE_CONSUMER;
    return OSK_WAKE_NONE;
}

// Key press, pointer movement/scroll/click, or Consumer power/wake press. Releases and zero relative deltas
// are ignored, as are HID array null/rollover usages (0..3). Power/Sleep/Lock buttons wake only when the
// display is already off, so pressing the power button on a lit screen still puts it to sleep cleanly.
static inline bool osk_wake_on_hid_value(OskWake *wake,
                                         bool displayOff,
                                         bool loginOrLocked,
                                         uint32_t page,
                                         uint32_t usage,
                                         int64_t value,
                                         uint64_t nowNs) {
    if (value == 0) return false;
    const bool wakeGeneral = displayOff || loginOrLocked;
    switch (page) {
        case OSK_HID_PAGE_KEYBOARD_OR_KEYPAD:
            return usage >= OSK_HID_USAGE_KEY_A && usage <= OSK_HID_USAGE_KEY_RIGHT_GUI &&
                   osk_wake_try(wake, wakeGeneral, nowNs);
        case OSK_HID_PAGE_APPLE_VENDOR_TOP_CASE:
            return usage == OSK_HID_USAGE_AV_TOP_CASE_KEYBOARD_FN &&
                   osk_wake_try(wake, wakeGeneral, nowNs);
        case OSK_HID_PAGE_GENERIC_DESKTOP:
            return (usage == OSK_HID_USAGE_GD_X || usage == OSK_HID_USAGE_GD_Y || usage == OSK_HID_USAGE_GD_WHEEL) &&
                   osk_wake_try(wake, wakeGeneral, nowNs);
        case OSK_HID_PAGE_BUTTON:
            return usage >= 1 && osk_wake_try(wake, wakeGeneral, nowNs);
        case OSK_HID_PAGE_DIGITIZER:
            return usage == OSK_HID_USAGE_DIG_TIP_SWITCH && osk_wake_try(wake, wakeGeneral, nowNs);
        case OSK_HID_PAGE_CONSUMER:
            if (usage == OSK_HID_USAGE_CSMR_POWER || usage == OSK_HID_USAGE_CSMR_RESET ||
                usage == OSK_HID_USAGE_CSMR_SLEEP || usage == OSK_HID_USAGE_CSMR_LOCK)
                return osk_wake_try(wake, displayOff, nowNs);
            return usage >= OSK_HID_USAGE_CSMR_POWER && osk_wake_try(wake, wakeGeneral, nowNs);
        default:
            return false;
    }
}

// Piano Keyboard Cover Multitouch report 0x02 (MtHid.h): 12-byte header (byte 1 buttons, byte 7 TouchActive == 3
// while active) followed by 9-byte finger records (state in top 3 bits of byte +3: 3 start, 4 touching).
static inline bool osk_wake_on_mt_report(OskWake *wake,
                                         bool displayOff,
                                         bool loginOrLocked,
                                         const uint8_t *report,
                                         size_t length,
                                         uint64_t nowNs) {
    if (!report || length < 12 || report[0] != 0x02 || report[7] != 0x03) return false;
    bool active = report[1] != 0;
    for (size_t off = 12; !active && off + 9 <= length; off += 9) {
        const uint8_t state = report[off + 3] >> 5;
        active = state == 3 || state == 4;
    }
    return active && osk_wake_try(wake, displayOff || loginOrLocked, nowNs);
}

// First check whether an IOHIDDevice could be an external keyboard. The tablet's own HID services are never external keyboards:
// the cover's keyboard (tracked through PianoKeyboard's piano-keyboard-attached instead, because its IOHIDDevice stays published
// while detached), the buttons, the touch screen, PianoDwc3's USB debug keyboard ("Piano USB Keyboard", VID 0x1AF4 / PID 0x5055,
// whose USB transport omits Built-In unless re-asserted in publishProperties), and PianoTouchKeyboard / virtual HID devices.
// Software keyboards must not hide the on-screen keyboard, and composite HID devices (BLE styluses, mice, gamepads, consumer
// remotes) must not only because they expose a secondary keyboard collection in DeviceUsagePairs.
#define OSK_PIANO_HID_VENDOR_ID 0x1af4u
#define OSK_PIANO_BUTTONS_PRODUCT_ID 0x5042u    // 'PB' (20546): PianoInput buttons
#define OSK_PIANO_COVER_PRODUCT_ID 0x504bu      // 'PK' (20555): PianoKeyboardHID (attachment comes from piano-keyboard-attached)
#define OSK_PIANO_TOUCH_PRODUCT_ID 0x5054u      // 'PT' (20564): PianoInput / PianoTouch digitizer
#define OSK_PIANO_USB_DEBUG_PRODUCT_ID 0x5055u  // 'PU' (20565): PianoDwc3 PianoUsbHID debug keyboard/pointer

#define OSK_USB_DEBUG_KEYBOARD_PRODUCT "Piano USB Keyboard"
#define OSK_COVER_KEYBOARD_PRODUCT "Piano Keyboard Cover"
#define OSK_TOUCH_KEYBOARD_PRODUCT "PianoTouchKeyboard"

static inline bool osk_is_internal_keyboard_device(const char *product, uint32_t vendorId, uint32_t productId) {
    if (vendorId == OSK_PIANO_HID_VENDOR_ID &&
        (productId == OSK_PIANO_USB_DEBUG_PRODUCT_ID ||
         productId == OSK_PIANO_COVER_PRODUCT_ID ||
         productId == OSK_PIANO_TOUCH_PRODUCT_ID ||
         productId == OSK_PIANO_BUTTONS_PRODUCT_ID))
        return true;
    if (!product) return false;
    return strcmp(product, OSK_USB_DEBUG_KEYBOARD_PRODUCT) == 0 ||
           strcmp(product, OSK_COVER_KEYBOARD_PRODUCT) == 0 ||
           strcmp(product, OSK_TOUCH_KEYBOARD_PRODUCT) == 0 ||
           strncmp(product, "Piano Virtual", 13) == 0 ||
           strncmp(product, "Piano Touch", 11) == 0;
}

static inline bool osk_is_external_keyboard(bool builtIn,
                                            const char *transport,
                                            const char *product,
                                            uint32_t vendorId,
                                            uint32_t productId,
                                            uint32_t primaryUsagePage,
                                            uint32_t primaryUsage) {
    return !builtIn && primaryUsagePage == OSK_HID_PAGE_GENERIC_DESKTOP && primaryUsage == OSK_HID_USAGE_GD_KEYBOARD &&
           !(transport && strcmp(transport, "Virtual") == 0) &&
           !osk_is_internal_keyboard_device(product, vendorId, productId);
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
    bool displayOff;     // never launch or keep Assistive Control behind a dark panel
    bool lockNeedsInput; // at loginwindow, or keybag is locked so a password prompt will stand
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
        const bool lockSystem = now.loginOrLocked && now.lockNeedsInput;
        // Not while ours is starting, nor while dark or in a grace-period dim without a password prompt.
        target.system = !now.displayOff && (lockSystem || (!now.loginOrLocked && now.touchKeyboard == OSK_TOUCH_FAILED))
            ? OSK_ON
            : OSK_OFF;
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
