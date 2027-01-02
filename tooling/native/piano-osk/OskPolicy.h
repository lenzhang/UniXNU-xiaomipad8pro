// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// When the on-screen keyboard is there: plain C, so the host tests cover it. From onepluspad-2pro-macos 99d7077f,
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
#define OSK_HID_USAGE_KEY_Z 0x1du
#define OSK_HID_USAGE_KEY_LEFT_CONTROL 0xe0u
#define OSK_HID_USAGE_KEY_LEFT_SHIFT 0xe1u
#define OSK_HID_USAGE_KEY_RIGHT_SHIFT 0xe5u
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
    // A real keyboard has the transport of its bus, its own or its parent's. A program's is "Virtual" (IOHIDUserDevice) or has none
    // (a DriverKit one below IOUserResources, as Karabiner's).
    return !builtIn && primaryUsagePage == OSK_HID_PAGE_GENERIC_DESKTOP && primaryUsage == OSK_HID_USAGE_GD_KEYBOARD &&
           transport && *transport && strcmp(transport, "Virtual") != 0 &&
           !osk_is_internal_keyboard_device(product, vendorId, productId);
}

// A pen can itself be a keyboard with just a function key. Look for an input for Keyboard A (page 7, usage 4) in an
// individual usage or a range. Local usages belong only to the next main item (HID 1.11, 6.2.2).
static inline bool osk_types_letters(const uint8_t *d, size_t length) {
    const uint32_t a = 0x00070004u;
    uint32_t page = 0, first = UINT32_MAX;
    bool letter = false;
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
            case 0x08: letter |= usage == a; break;
            case 0x18: first = usage; break;
            case 0x28: letter |= first <= a && usage >= a && (first >> 16) == (usage >> 16); break;
            case 0x80: if (letter && !(value & 1u)) return true; break;
            case 0x90: case 0xa0: case 0xb0: case 0xc0: break;
            default: continue;
        }
        if ((item & 0x0c) == 0) {  // Each main item consumes its local usages.
            letter = false;
            first = UINT32_MAX;
        }
    }
    return false;
}

// A mouse, or the receiver of one, can describe a whole keyboard with its lock lights and have no key at all (W-666, upstream's #831 and
// #1364). So what points too is a keyboard once it has typed.
static inline bool osk_points(uint32_t page, uint32_t usage) {
    return (page == OSK_HID_PAGE_GENERIC_DESKTOP && (usage == OSK_HID_USAGE_GD_POINTER || usage == OSK_HID_USAGE_GD_MOUSE)) ||
           (page == OSK_HID_PAGE_DIGITIZER && usage == OSK_HID_USAGE_DIG_TOUCH_PAD);
}

// Whether it has typed: a letter went down and up with no Control, Alt or Command in between. A mouse's buttons send shortcuts
// (Control C) and digits (the twelve at the thumb of some). At the release, because the letter and the modifier of a shortcut can come in
// one report, and then in either order.
typedef struct {
    uint8_t held;  // the modifiers that are down, without the shifts
    bool letter;   // a letter went down and no such modifier since
} OskTyping;

static inline bool osk_typed(OskTyping *t, uint32_t page, uint32_t usage, int64_t value) {
    if (page != OSK_HID_PAGE_KEYBOARD_OR_KEYPAD) return false;
    if (usage >= OSK_HID_USAGE_KEY_LEFT_CONTROL && usage <= OSK_HID_USAGE_KEY_RIGHT_GUI) {
        if (usage == OSK_HID_USAGE_KEY_LEFT_SHIFT || usage == OSK_HID_USAGE_KEY_RIGHT_SHIFT) return false;
        const uint8_t bit = (uint8_t)(1u << (usage - OSK_HID_USAGE_KEY_LEFT_CONTROL));
        t->held = (uint8_t)(value ? t->held | bit : t->held & ~bit);
        if (value) t->letter = false;
        return false;
    }
    if (usage < OSK_HID_USAGE_KEY_A || usage > OSK_HID_USAGE_KEY_Z) return false;
    const bool typed = !value && t->letter;
    t->letter = value && !t->held;
    return typed;
}

// What raises PianoTouchKeyboard: its menu bar icon alone, a finger in a text too, or nothing has to, where there is no focus to
// follow. OSK_HARDWARE is OSK_MANUAL because the cover's or an external keyboard is there: the unlock page asks which it is. Of an
// external one only the connection is known: it may be in the next room, or a receiver without its keyboard. A locked screen has
// no menu bar icon, and who cannot type there stays locked out: OSK_FINGER, down until a finger touches the screen.
enum OskMode { OSK_MANUAL, OSK_AUTO, OSK_ALWAYS, OSK_HARDWARE, OSK_FINGER };
enum { OSK_MODE_BITS = 7 };

// The screen is locked, or nobody has logged in, and a password is typed there.
static inline bool osk_locked_mode(enum OskMode mode) { return mode == OSK_ALWAYS || mode == OSK_FINGER; }

// The user's choice for the desktop, which Piano Monitor writes: true, and the menu bar icon alone raises the keyboard (W-657). None or
// false: a finger in a text too. The name is posted after each change.
#define OSK_BY_HAND_DOMAIN "com.unixnu.piano-osk"
#define OSK_BY_HAND_KEY "byHand"
#define OSK_BY_HAND_NAME "com.unixnu.piano-osk.by-hand"

// From piano-osk to PianoTouchKeyboard, in one login session: the state of this notification is the mode. piano-osk alone writes it.
#define OSK_MODE_FORMAT "user.uid.%u.com.unixnu.piano.osk.mode"

// From piano-unlockd to the login window's piano-osk: the page for the PIN or the pattern that stands on the login window. piano-unlockd
// alone writes it and holds it for as long as it runs, so it is there for a piano-osk that starts after the page.
#define OSK_PAGE_NAME "user.uid.0.com.unixnu.piano.unlock.page"
enum OskPage {
    OSK_PAGE_NONE,      // Apple's own login window
    OSK_PAGE_PAD,       // the PIN or the pattern: no keyboard on it
    OSK_PAGE_PASSWORD,  // its field for the system password
};

typedef struct {
    bool switchControl;   // it draws a keyboard of its own
    bool keyboard;        // the cover's or an external one
    bool cover;           // the cover's: it is attached, so one can type on it
    bool coverUnknown;    // waiting for the first WN8030 report
    bool loginOrLocked;   // no input method runs there
    bool displayOff;      // never raise a keyboard behind a dark panel
    bool lockNeedsInput;  // at loginwindow, or keybag is locked so a password prompt will stand
    bool pad;             // OSK_PAGE_PAD
    bool byHand;          // OSK_BY_HAND_KEY: for the desktop alone, a password has to be typed somewhere
} OskFacts;

static inline enum OskMode osk_mode(OskFacts now) {
    enum OskMode mode = now.lockNeedsInput && !now.pad ? OSK_ALWAYS : OSK_MANUAL;
    if (!now.loginOrLocked) mode = now.byHand ? OSK_MANUAL : OSK_AUTO;
    if (now.switchControl || now.coverUnknown || now.displayOff) mode = OSK_MANUAL;
    if (!now.keyboard) return mode;
    return mode == OSK_ALWAYS && !now.cover ? OSK_FINGER : OSK_HARDWARE;
}

// When PianoTouchKeyboard is up: a finger or a tap of the pen raises it, the focus only says where the text goes.
typedef struct {
    enum OskMode mode;
    bool up;
    bool text;     // the focus is where text can go
    bool pointer;  // the last press was a mouse's, or the pen's, which is a stroke until it lifts
    bool passed;   // that press brought the focus to a text, and the keyboard stayed down
} OskRise;

static inline void osk_set_mode(OskRise *k, enum OskMode mode) {
    if (mode != k->mode) k->up = mode == OSK_ALWAYS || (mode == OSK_AUTO && k->text);
    k->mode = mode;
}

static inline void osk_pressed(OskRise *k, bool pointer) {
    k->pointer = pointer;
    k->passed = false;
    if (!pointer && osk_locked_mode(k->mode)) k->up = true;
}

static inline void osk_focused(OskRise *k, bool text) {
    k->text = text;
    if (k->mode == OSK_AUTO) k->up = text && (k->up || !k->pointer);
    k->passed = text && !k->up && k->pointer;
}

// The pen lifted, and it was a tap (PenPolicy.h): from now on as if a finger had come down where the pen did.
static inline void osk_tapped(OskRise *k) {
    const bool found = k->passed;
    osk_pressed(k, false);
    if (found && k->mode == OSK_AUTO) k->up = true;
}

// The focus is where it was before a finger came down: a tap in the text puts the caret somewhere or finds an empty field, a
// scroll does neither, and a selection is made to be copied.
static inline void osk_looked(OskRise *k, bool selection, bool moved, bool blank) {
    if (k->mode == OSK_AUTO && k->text && !selection && (moved || blank)) k->up = true;
}

#ifdef __cplusplus
}
#endif
