// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Host tests for which on-screen keyboard there is, and for when the touch keyboard is up. From onepluspad-2pro-macos 99d7077f,
// userland/osk/tests/osk_policy.cpp (../NOTICE).
// Origin: onepluspad-2pro-macos 5a77dded, userland/osk/tests/osk_policy.cpp (pen and typing descriptors).
#include "../OskPolicy.h"
#include "../PenPolicy.h"
#include "../TouchFocus.h"
#include "../TouchHands.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include <vector>

// The donor's #669 pen advertises Generic Desktop / Keyboard, with five slots for F21 alone.
constexpr uint8_t kPen[] = {0x05, 1, 0x09, 6, 0xa1, 1, 0x85, 2, 0x95, 5, 0x75, 8, 0x15, 0, 0x25, 0x70,
                            0x05, 7, 0x19, 0x70, 0x29, 0x70, 0x81, 0, 0xc0};

// A Bluetooth mouse (onepluspad-2pro-macos, issue 1364), shortened after the buttons: a keyboard with lock lights, and a mouse.
constexpr uint8_t kMouseWithKeys[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x02, 0x75, 0x01, 0x95, 0x08, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01,
    0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x03, 0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01,
    0x75, 0x03, 0x91, 0x03, 0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x26, 0xff, 0x00, 0x05, 0x07, 0x19, 0x00, 0x29, 0xff, 0x81, 0x00, 0xc0,
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x85, 0x01, 0x09, 0x01, 0xa1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x05, 0x15, 0x00, 0x25, 0x01,
    0x95, 0x05, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x03, 0x81, 0x01, 0xc0, 0xc0};

static void testLetters() {
    const auto types = [](std::initializer_list<uint8_t> d) { return osk_types_letters(d.begin(), d.size()); };
    assert(!osk_types_letters(kPen, sizeof(kPen)));
    // Boot keyboard: modifiers and LED outputs before the letter array.
    assert(types({0x05, 1, 0x09, 6, 0xa1, 1, 0x05, 7, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0, 0x25, 1, 0x75, 1, 0x95, 8, 0x81, 2,
                  0x95, 5, 0x05, 8, 0x19, 1, 0x29, 5, 0x91, 2, 0x95, 6, 0x75, 8, 0x25, 0x65, 0x05, 7, 0x19, 0, 0x29, 0x65, 0x81, 0, 0xc0}));
    assert(types({0x05, 7, 0x19, 4, 0x2a, 0xff, 0, 0x81, 2}));  // bitmap
    assert(types({0x05, 7, 0x09, 4, 0x81, 2}));
    assert(types({0x0b, 4, 0, 7, 0, 0x81, 2}));  // usage with its own page
    assert(!types({0x05, 9, 0x19, 1, 0x29, 5, 0x81, 2}));  // buttons
    assert(!types({0x05, 7, 0x09, 4, 0x81, 1}));          // constant padding
    for (uint8_t item : {0x91, 0xa1, 0xb1, 0xc0}) {
        assert(!types({0x05, 7, 0x09, 4, item, 0, 0x09, 0x70, 0x81, 2}));
    }
    assert(!types({0x05, 7, 0x19, 0, 0x2a, 0xff}));
    assert(!types({}));
    assert(!types({0xfe, 3}));
    assert(!types({0xfe, 6, 1, 0x05, 7, 0x09, 4, 0x81, 2}));  // opaque payload
    assert(types({0xfe, 1, 1, 0xff, 0x05, 7, 0x09, 4, 0x81, 2}));
    // Two mice that say they have keys 0 to 164 and 0 to 255: Logitech's M585 (#831), without lights, and the one of #1364, with them.
    // What they say of themselves is a keyboard; that they point too, and never type, is looked at elsewhere (osk_points, osk_typed).
    const std::vector<uint8_t> m585 = {
        5, 1, 9, 6, 0xa1, 1, 0x85, 1, 5, 7, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0, 0x25, 1, 0x75, 1,
        0x95, 8, 0x81, 2, 0x95, 6, 0x75, 8, 0x15, 0, 0x26, 0xa4, 0, 5, 7, 0x19, 0, 0x2a, 0xa4, 0,
        0x81, 0, 0xc0, 5, 1, 9, 2, 0xa1, 1, 0x85, 2, 9, 1, 0xa1, 0, 0x95, 0x10, 0x75, 1, 0x15,
        0, 0x25, 1, 5, 9, 0x19, 1, 0x29, 0x10, 0x81, 2, 5, 1, 0x16, 1, 0xf8, 0x26, 0xff, 7, 0x75,
        0x0c, 0x95, 2, 9, 0x30, 9, 0x31, 0x81, 6, 0x15, 0x81, 0x25, 0x7f, 0x75, 8, 0x95, 1, 9, 0x38, 0x81,
        6, 0x95, 1, 5, 0x0c, 0x0a, 0x38, 2, 0x81, 6, 0xc0, 0xc0, 6, 0x43, 0xff, 0x0a, 2, 2, 0xa1, 1,
        0x85, 0x11, 0x75, 8, 0x95, 0x13, 0x15, 0, 0x26, 0xff, 0, 9, 2, 0x81, 0, 9, 2, 0x91, 0, 0xc0};
    assert(osk_types_letters(m585.data(), m585.size()));
    assert(osk_types_letters(kMouseWithKeys, sizeof(kMouseWithKeys)));
}

static void testTyping() {
    assert(osk_points(1, 2) && osk_points(1, 1) && osk_points(13, 5));
    assert(!osk_points(1, 6) && !osk_points(12, 1) && !osk_points(13, 4) && !osk_points(13, 2));
    struct Key { uint32_t usage; int64_t value; };
    const auto typed = [](std::initializer_list<Key> keys) {
        OskTyping t = {};
        unsigned letters = 0;
        for (const Key &k : keys) letters += osk_typed(&t, 7, k.usage, k.value);
        return letters;
    };
    assert(typed({{0x04, 1}}) == 0 && typed({{0x04, 1}, {0x04, 0}}) == 1 && typed({{0x1d, 1}, {0x1d, 0}}) == 1);
    assert(typed({{0xe1, 1}, {0x04, 1}, {0x04, 0}, {0xe1, 0}}) == 1);  // a capital
    assert(typed({{0x04, 1}, {0x05, 1}, {0x04, 0}, {0x05, 0}}) == 1);  // two that overlap
    // Control C: key by key, and in one report whose values come in either order.
    assert(typed({{0xe0, 1}, {0x06, 1}, {0x06, 0}, {0xe0, 0}}) == 0);
    assert(typed({{0xe0, 1}, {0x06, 1}, {0xe0, 0}, {0x06, 0}}) == 0);
    assert(typed({{0x06, 1}, {0xe0, 1}, {0xe0, 0}, {0x06, 0}}) == 0);
    assert(typed({{0x06, 1}, {0xe0, 1}, {0x06, 0}, {0xe0, 0}, {0x06, 1}, {0x06, 0}}) == 1);  // and then a letter
    for (uint32_t modifier : {0xe2u, 0xe3u, 0xe4u, 0xe6u, 0xe7u}) assert(typed({{modifier, 1}, {0x07, 1}, {0x07, 0}}) == 0);
    // Digits, Return, Escape, arrows, media keys of the keyboard page, the fillers of an array.
    for (uint32_t usage : {0x1eu, 0x27u, 0x28u, 0x29u, 0x50u, 0x80u, 0u, 1u, 3u, 0xffffffffu}) assert(typed({{usage, 1}, {usage, 0}}) == 0);
    OskTyping t = {};
    assert(!osk_typed(&t, 9, 4, 1) && !osk_typed(&t, 9, 4, 0));  // the fourth button of a mouse
}

static void testDeviceClassification() {
    // The tablet's own services: the cover's keyboard, the buttons, the USB debug keyboard, the touch keyboard.
    for (const char *transport : {"I2C", "SPMI", "USB", "Virtual", ""})
        assert(!osk_is_external_keyboard(true, transport, "Keyboard", 0, 0, 1, 6));
    // Live pad2 regression (piano-usb=2 plugged into Mac): IOHIDEventDriver / IOHIDDevice publishes
    // Product="Piano USB Keyboard", Transport="USB", PrimaryUsagePage=1, PrimaryUsage=6, ProductID=20565 (0x5055),
    // and NO "Built-In" key. Must never be classified as an external physical keyboard.
    assert(!osk_is_external_keyboard(false, "USB", "Piano USB Keyboard", 0, 20565, 1, 6));
    assert(!osk_is_external_keyboard(false, "USB", "Piano USB Keyboard", 6900, 20565, 1, 6));
    assert(!osk_is_external_keyboard(false, "USB", "", 0x1af4, 0x5055, 1, 6));
    // Cover IOHIDDevice stays published when detached (attachment is tracked via piano-keyboard-attached), and our own
    // virtual / touch HID devices must never hide the on-screen keyboard even if Built-In or Virtual transport is omitted.
    assert(!osk_is_external_keyboard(false, "I2C", "Piano Keyboard Cover", 0x1af4, 0x504b, 1, 6));
    assert(!osk_is_external_keyboard(false, "I2C", "Piano Keyboard Cover", 0, 0, 1, 6));
    assert(!osk_is_external_keyboard(false, "", "PianoTouchKeyboard", 0, 0, 1, 6));
    assert(!osk_is_external_keyboard(false, "USB", "Piano Virtual Keyboard", 0, 0, 1, 6));
    assert(!osk_is_external_keyboard(false, "SPI", "Piano Touch Screen (native)", 0, 0, 1, 6));
    // Even a complete typing descriptor must not let our own or a virtual HID suppress touch typing.
    assert(osk_types_letters(kTouchDescriptor, sizeof(kTouchDescriptor)));
    assert(!osk_is_external_keyboard(false, "Virtual", "Keyboard", 0, 0, 1, 6));
    // Composite devices with a keyboard collection beside their own usage.
    assert(!osk_is_external_keyboard(false, "Bluetooth Low Energy", "Stylus", 0, 0, 13, 2));  // stylus
    assert(!osk_is_external_keyboard(false, "USB", "Mouse", 0, 0, 1, 2));                     // mouse
    assert(!osk_is_external_keyboard(false, "Bluetooth", "Gamepad", 0, 0, 1, 5));             // gamepad
    assert(!osk_is_external_keyboard(false, "Bluetooth Low Energy", "Remote", 0, 0, 12, 1));  // remote
    // Real external USB and Bluetooth physical keyboards (including an unrelated vendor that happens to reuse PID 20565) still match.
    for (const char *transport : {"USB", "Bluetooth", "BluetoothLowEnergy"})
        assert(osk_is_external_keyboard(false, transport, "Magic Keyboard", 0x05ac, 0x029c, 1, 6));
    assert(osk_is_external_keyboard(false, "USB", "External USB Keyboard", 0x046d, 20565, 1, 6));
    // Karabiner's DriverKit keyboard: a program's, without a transport of its own or of a bus above it.
    assert(!osk_is_external_keyboard(false, "", "Karabiner DriverKit VirtualHIDKeyboard", 0x16c0, 0x27db, 1, 6));
    assert(!osk_is_external_keyboard(false, nullptr, nullptr, 0, 0, 1, 6));
}

static void testRules() {
    // Every row of docs/on-screen-keyboard.md, with each of the facts a row does not look at both ways.
    for (unsigned bits = 0; bits < 512; ++bits) {
        const OskFacts now = {bool(bits & 1), bool(bits & 2), bool(bits & 128), bool(bits & 4), bool(bits & 8), bool(bits & 16), bool(bits & 32), bool(bits & 64), bool(bits & 256)};
        OskMode want = now.loginOrLocked ? OSK_ALWAYS : now.byHand ? OSK_MANUAL : OSK_AUTO;
        if (now.loginOrLocked && (now.pad || !now.lockNeedsInput)) want = OSK_MANUAL;
        if (now.switchControl || now.displayOff || now.coverUnknown) want = OSK_MANUAL;
        // Beside a keyboard that is only connected the locked screen waits for a finger.
        if (now.keyboard) want = want == OSK_ALWAYS && !now.cover ? OSK_FINGER : OSK_HARDWARE;
        assert(osk_mode(now) == want);
        assert((unsigned(want) & OSK_MODE_BITS) == unsigned(want));
    }
}

// A locked screen beside an external keyboard that may be out of reach: a finger raises ours, a mouse does not, and the keyboard is down
// again when the next one comes or the screen is unlocked.
static void testFinger() {
    OskRise k = {};
    osk_set_mode(&k, OSK_FINGER);
    assert(!k.up);
    osk_pressed(&k, true);
    assert(!k.up);
    osk_pressed(&k, false);
    assert(k.up);
    k.up = false;   // its hide key
    osk_pressed(&k, false);
    assert(k.up);
    osk_set_mode(&k, OSK_HARDWARE);
    assert(!k.up);
    osk_set_mode(&k, OSK_ALWAYS);
    assert(k.up);
    osk_set_mode(&k, OSK_FINGER);
    assert(!k.up);
}

static void testRise() {
    OskRise k = {};
    // By the icon alone beside a real keyboard: neither the focus nor a finger does anything.
    osk_focused(&k, true);
    osk_pressed(&k, false);
    osk_looked(&k, false, true, true);
    assert(!k.up);
    k.up = true;
    osk_focused(&k, false);
    assert(k.up);
    // The cover comes off with the focus out of a text, and in one.
    osk_set_mode(&k, OSK_AUTO);
    assert(!k.up);
    osk_set_mode(&k, OSK_HARDWARE);
    osk_focused(&k, true);
    osk_pressed(&k, false);
    osk_looked(&k, false, true, true);
    assert(!k.up);
    osk_set_mode(&k, OSK_AUTO);
    assert(k.up);
    // From field to field, by a mouse as well once it is up, but a mouse alone does not raise it.
    osk_pressed(&k, true);
    osk_focused(&k, true);
    assert(k.up);
    osk_focused(&k, false);
    assert(!k.up);
    osk_focused(&k, true);
    assert(!k.up);
    osk_pressed(&k, false);
    osk_focused(&k, true);
    assert(k.up);
    // Hidden, then in the same text: a scroll, a selection, a tap elsewhere in it, a tap in an empty field.
    k.up = false;
    osk_looked(&k, false, false, false);
    osk_looked(&k, true, true, false);
    assert(!k.up);
    osk_looked(&k, false, true, false);
    assert(k.up);
    k.up = false;
    osk_looked(&k, false, false, true);
    assert(k.up);
    // A look that comes after the focus has gone.
    osk_focused(&k, false);
    osk_looked(&k, false, true, true);
    assert(!k.up);
    // Locked or at loginwindow: up whatever the focus, until hidden; then a finger brings it back, a mouse does not.
    osk_set_mode(&k, OSK_ALWAYS);
    osk_focused(&k, false);
    assert(k.up);
    k.up = false;
    osk_set_mode(&k, OSK_ALWAYS);
    osk_pressed(&k, true);
    assert(!k.up);
    osk_pressed(&k, false);
    assert(k.up);
    osk_set_mode(&k, OSK_AUTO);
    assert(!k.up);
}

// By the icon alone, as the user chose (W-657): the icon and the hide key are all that moves it, until a password has to be typed.
static void testByHand() {
    OskRise k = {};
    const auto everything = [&] {
        osk_focused(&k, false), osk_pressed(&k, false), osk_focused(&k, true);               // a finger in a text field
        osk_looked(&k, false, true, false), osk_looked(&k, false, false, true);              // in the field that has the focus
        osk_focused(&k, false), osk_pressed(&k, true), osk_focused(&k, true), osk_tapped(&k);  // the pen in one
        osk_focused(&k, false), osk_focused(&k, true);                                       // a new program, with the focus in a text
        osk_set_mode(&k, OSK_MANUAL);                                                        // dark and lit again
    };
    osk_set_mode(&k, OSK_MANUAL);
    everything();
    assert(!k.up);
    k.up = true;
    everything();
    assert(k.up);
    osk_focused(&k, false);
    assert(k.up);
    for (OskMode before : {OSK_HARDWARE, OSK_AUTO}) {  // the cover comes off, or the choice is made, with the focus in a text
        osk_set_mode(&k, before), k.up = true, osk_focused(&k, true);
        osk_set_mode(&k, OSK_MANUAL);
        assert(!k.up);
    }
    osk_set_mode(&k, OSK_ALWAYS);  // the lock screen
    assert(k.up);
    osk_set_mode(&k, OSK_MANUAL);
    assert(!k.up);
}

// The pen: what its contacts are, and what becomes of the keyboard. TEXT: the press brings the focus to one before the pen lifts.
static void testPen() {
    OskPen pen = {};
    const auto contact = [&](double at, double length, bool wandered = false) {
        osk_pen_down(&pen, at);
        return osk_pen_up(&pen, at + length, wandered);
    };
    // Soon after the start of the system as well: no stroke has been.
    assert(contact(0.1, 0.1));
    assert(contact(0.4, 0.1));          // the second of a double tap
    assert(!contact(10, 0.5, true));    // a stroke
    assert(!contact(10.6, 0.05));       // the dot of its i
    assert(!contact(11.2, 0.05));       // and a comma
    assert(contact(11.6, 0.1));         // a second after the stroke: the two marks between were none
    assert(!contact(20, 0.1, true));    // a quick one, which came back to where it began
    assert(!contact(20.9, 0.1));        // a tap right after it
    assert(contact(21.3, 0.1));
    assert(!contact(30, 0.6));          // rested on the glass
    assert(!contact(31, 0.1));
    assert(contact(32, 0.3));
    // Out of range with the end of the press lost; and an end whose press was in another session.
    osk_pen_down(&pen, 40);
    osk_pen_ranged(&pen);
    assert(!osk_pen_up(&pen, 40.1, false));
    assert(!osk_pen_up(&pen, 41, false));
    assert(contact(42, 0.1));

    OskRise k = {};
    const auto stroke = [&] { osk_pressed(&k, true); };
    osk_set_mode(&k, OSK_AUTO);
    osk_pressed(&k, false);  // the finger that opened the program
    // A stroke on a canvas brings the focus to the program's text, while it lasts and after it.
    stroke(), osk_focused(&k, true);
    assert(!k.up);
    osk_focused(&k, false), osk_focused(&k, true);
    assert(!k.up);
    // A finger in the same text, as ever.
    osk_pressed(&k, false), osk_looked(&k, false, true, false);
    assert(k.up);
    // The keyboard is up, by hand or by a finger: strokes leave it there.
    stroke(), stroke();
    assert(k.up);
    k.up = false;
    // A tap in another field, whose focus comes before the pen lifts, or after that.
    osk_focused(&k, false), osk_pressed(&k, true), osk_focused(&k, true);
    assert(!k.up);
    osk_tapped(&k);
    assert(k.up);
    osk_focused(&k, false), osk_pressed(&k, true), osk_tapped(&k);
    assert(!k.up);
    osk_focused(&k, true);
    assert(k.up);
    // A tap in the text that has the focus already raises nothing by itself: the caret has to tell. The mouse's click before it is no part of it.
    k.up = false;
    osk_focused(&k, false), osk_pressed(&k, true), osk_focused(&k, true);
    osk_pressed(&k, true), osk_tapped(&k);
    assert(!k.up);
    osk_looked(&k, false, true, false);
    assert(k.up);
    // Beside a real keyboard it does nothing. On the lock screen it brings back what was hidden, when it lifts.
    osk_set_mode(&k, OSK_HARDWARE), k.up = false;
    osk_focused(&k, false), osk_pressed(&k, true), osk_focused(&k, true), osk_tapped(&k);
    assert(!k.up);
    k.up = true;
    stroke(), osk_focused(&k, false);
    assert(k.up);
    osk_set_mode(&k, OSK_ALWAYS), k.up = false;
    osk_pressed(&k, true);
    assert(!k.up);
    osk_tapped(&k);
    assert(k.up);
}

static void testFocus() {
    int note = 0, search = 0, finder = 0;
    TouchFocus f = {};
    assert(!touch_is_up(&f));
    const auto enter = [&](int *client, bool noField, bool floating) {
        touch_enter(&f, client);
        assert(touch_learn(&f, client, touch_takes_text(noField ? INT_MAX : 0, true, true, floating)));
    };
    // A UIKit program's window without a field; an empty field, by its selection or its caret; a text that tells neither.
    // A finger beside the field in the focus: 8 points are still the field's, and a field too narrow for a finger tells nothing.
    assert(!touch_missed_field(150, 90, 100, 80, 200, 28) && !touch_missed_field(92, 72, 100, 80, 200, 28) && !touch_missed_field(308, 116, 100, 80, 200, 28));
    assert(touch_missed_field(91, 90, 100, 80, 200, 28) && touch_missed_field(309, 90, 100, 80, 200, 28));
    assert(touch_missed_field(150, 71, 100, 80, 200, 28) && touch_missed_field(150, 117, 100, 80, 200, 28));
    assert(!touch_missed_field(900, 900, 100, 80, 23, 28) && !touch_missed_field(900, 900, 100, 80, 200, 0) && touch_missed_field(900, 900, 100, 80, 24, 28));
    assert(!touch_takes_text(0, false, false, false));
    assert(touch_takes_text(0, true, false, false) && touch_takes_text(0, false, true, false) && touch_takes_text(5, false, false, false));
    assert(!touch_takes_text(INT_MAX, true, true, false) && !touch_takes_text(0, true, true, true));  // no client; the Finder's icons
    enter(&note, false, false);
    assert(touch_is_up(&f));  // a text field
    assert(touch_leave(&f, &note) && !touch_is_up(&f));
    enter(&note, true, false);
    assert(!touch_is_up(&f));  // a window without a field
    enter(&finder, false, true);
    assert(!touch_is_up(&f));  // the Finder's icons

    // From one field to the next: the second enters before the first leaves, and what the first says of itself comes too late.
    enter(&note, false, false);
    touch_enter(&f, &search);
    assert(!touch_learn(&f, &note, false) && !touch_leave(&f, &note) && touch_learn(&f, &search, true) && touch_is_up(&f));

    // The first save panel of an application, as on the tablet: the panel's name field enters from the system's panel process, and 0.18 s
    // later the application's own window, which has no field. The name field has not left.
    int window = 0;
    assert(touch_leave(&f, &search));
    enter(&note, false, false);
    touch_enter(&f, &window);
    touch_learn(&f, &window, false);
    assert(touch_is_up(&f));
    // The window has the focus after the field, until it leaves too: in a UIKit program a finger may find a field in it.
    assert(touch_leave(&f, &note) && !touch_is_up(&f) && f.client == &window);
    assert(touch_leave(&f, &window) && !f.client && !f.last);
    // Or it leaves first.
    enter(&note, false, false);
    touch_enter(&f, &window);
    touch_learn(&f, &window, false);
    assert(!touch_leave(&f, &window) && touch_is_up(&f) && touch_leave(&f, &note) && !f.client && !f.last);
    // Another field enters before the first one leaves: the focus is that one's.
    enter(&note, false, false);
    touch_enter(&f, &window);
    touch_learn(&f, &window, false);
    touch_enter(&f, &search);
    assert(!touch_leave(&f, &note) && touch_learn(&f, &search, true) && touch_is_up(&f));
    assert(touch_leave(&f, &search) && !f.client && !f.last && !touch_leave(&f, &window));
    // The next ones: the window first.
    enter(&window, true, false);
    enter(&note, false, false);
    assert(touch_leave(&f, &note) && !touch_leave(&f, &window) && !touch_is_up(&f));
    // The field leaves before the window has said that it has none, or the window leaves without a word.
    enter(&note, false, false);
    touch_enter(&f, &window);
    assert(!touch_leave(&f, &note) && touch_learn(&f, &window, false) && !touch_is_up(&f) && touch_leave(&f, &window));
    enter(&note, false, false);
    touch_enter(&f, &window);
    assert(!touch_leave(&f, &window) && touch_is_up(&f));
    touch_enter(&f, &window);
    assert(!touch_leave(&f, &note) && touch_leave(&f, &window) && !touch_is_up(&f));

    // Sent away by its key, it stays away until the focus changes; so does one raised by the menu bar stay up.
    f.choice = TOUCH_LOWER;
    assert(!touch_is_up(&f));
    enter(&note, false, false);
    assert(touch_is_up(&f) && touch_leave(&f, &note));
    enter(&finder, false, true);
    f.choice = TOUCH_RAISE;
    assert(touch_is_up(&f));

    // Never on the lock screen; after it as before.
    f.away = TOUCH_LOCKED;
    assert(!touch_is_up(&f));
    // Asleep too, and awake again: still locked.
    f.away |= TOUCH_ASLEEP;
    f.away &= ~unsigned(TOUCH_ASLEEP);
    assert(!touch_is_up(&f));
    f.away = 0;
    assert(touch_is_up(&f));
}

// With only the pen connected, the field keeps focus through a lock and a change of orientation.
static void testPenFocus() {
    const bool pen = osk_is_external_keyboard(false, "Bluetooth Low Energy", "Pen", 0, 0, 1, 6) && osk_types_letters(kPen, sizeof(kPen));
    OskFacts now = {};
    now.keyboard = pen, now.lockNeedsInput = true;
    assert(osk_mode(now) == OSK_AUTO);
    int field = 0, next = 0;
    TouchFocus f = {};
    touch_enter(&f, &field);
    assert(touch_learn(&f, &field, true) && touch_is_up(&f));

    TouchHands hands = {};
    const TouchReport empty = {};
    unsigned a = 0;
    while (a < kTouchKeyCount && kTouchKeys[a].usage != 4) ++a;
    assert(a < kTouchKeyCount);
    for (float w : {1600.f, 1068.f}) {
        const float h = touch_height(w, w == 1600 ? 1068 : 1600);
        const TouchRect r = touch_rect(a, kTouchWhole, w, h);
        const float x = r.x + r.w / 2, y = r.y + r.h / 2;
        assert(touch_hit(x, y, kTouchWhole, w, h) == a);
        const TouchQueue down = touch_press(&hands, a, x, y, true);
        assert(down.count == 1 && down.report[0].keys[0] == (1u << 4));

        now.loginOrLocked = true;
        f.away = TOUCH_ASLEEP;
        const TouchQueue up = touch_let_go(&hands);
        assert(up.count == 1 && !memcmp(&up.report[0], &empty, sizeof(empty)));
        f.away &= ~unsigned(TOUCH_ASLEEP);
        assert(osk_mode(now) == OSK_ALWAYS);
        assert(!touch_held(&hands, 5).count && hands.kind == TOUCH_NO_HOLD);
        now.loginOrLocked = false;
        assert(f.client == &field && touch_is_up(&f) && osk_mode(now) == OSK_AUTO);
        assert(!touch_lift(&hands, a, true, nullptr, 0).count);
    }
    f.choice = TOUCH_LOWER;
    f.away = TOUCH_ASLEEP;
    assert(!touch_is_up(&f));
    f.away = 0;
    assert(!touch_is_up(&f));
    touch_enter(&f, &next);
    assert(!touch_leave(&f, &field) && touch_learn(&f, &next, true) && touch_is_up(&f));
}

static void testTouchWake() {
    constexpr uint64_t ms = 1000000;
    OskWake wake = {};
    assert(!osk_wake_on_tip(&wake, false, false, true, 0));  // desktop
    assert(osk_wake_on_tip(&wake, true, false, true, 0));
    assert(!osk_wake_on_tip(&wake, true, false, true, 1000 * ms - 1));
    assert(!osk_wake_on_tip(&wake, true, true, true, 1000 * ms));  // held
    assert(!osk_wake_on_tip(&wake, true, true, false, 1000 * ms)); // lifted
    assert(osk_wake_on_tip(&wake, true, false, true, 1000 * ms));
    assert(osk_wake_on_tip(&wake, true, false, true, UINT64_MAX - 500 * ms));
    assert(!osk_wake_on_tip(&wake, true, false, true, 500 * ms - 2));
    assert(osk_wake_on_tip(&wake, true, false, true, 500 * ms - 1));

    // Device classification for display-wake listeners.
    assert(osk_wake_device("SPI", "Piano Touch Screen (native)", "PianoTouchKeyboard", 13, 4) == OSK_WAKE_SCREEN);
    assert(osk_wake_device("SPI", "Other screen", "PianoTouchKeyboard", 13, 4) == OSK_WAKE_NONE);
    assert(osk_wake_device("I2C", "Piano Keyboard Cover", "PianoTouchKeyboard", 1, 6) == OSK_WAKE_KEYBOARD);
    assert(osk_wake_device("Bluetooth Low Energy", "External Keyboard", "PianoTouchKeyboard", 1, 6) == OSK_WAKE_KEYBOARD);
    assert(osk_wake_device("USB", "External Keypad", "PianoTouchKeyboard", 1, 7) == OSK_WAKE_KEYBOARD);
    assert(osk_wake_device("I2C", "PianoTouchKeyboard", "PianoTouchKeyboard", 1, 6) == OSK_WAKE_NONE);
    assert(osk_wake_device("Virtual", "Software Keyboard", "PianoTouchKeyboard", 1, 6) == OSK_WAKE_NONE);
    assert(osk_wake_device("I2C", "Piano Keyboard Touchpad", "PianoTouchKeyboard", 1, 2) == OSK_WAKE_POINTER);
    assert(osk_wake_device("I2C", "Piano Keyboard Cover Multitouch", "PianoTouchKeyboard", 1, 2) == OSK_WAKE_POINTER);
    assert(osk_wake_device("USB", "USB Pointer", "PianoTouchKeyboard", 1, 1) == OSK_WAKE_POINTER);
    assert(osk_wake_device("Bluetooth", "Magic Trackpad", "PianoTouchKeyboard", 13, 5) == OSK_WAKE_POINTER);
    assert(osk_wake_device("Virtual", "Virtual Mouse", "PianoTouchKeyboard", 1, 2) == OSK_WAKE_NONE);
    assert(osk_wake_device("SPMI", "Piano Buttons", "PianoTouchKeyboard", 12, 1) == OSK_WAKE_CONSUMER);
    assert(osk_wake_device("Bluetooth Low Energy", "Stylus", "PianoTouchKeyboard", 13, 2) == OSK_WAKE_NONE);

    // Keyboard, pointer and Consumer power/wake events share the 1 s throttle and ignore releases and array-null usages.
    wake = {};
    assert(!osk_wake_on_hid_value(&wake, false, false, 7, 4, 1, 0));     // lit unlocked desktop
    assert(!osk_wake_on_hid_value(&wake, true, true, 7, 0, 1, 0));       // array usage 0 (key release)
    assert(!osk_wake_on_hid_value(&wake, true, true, 7, 3, 1, 0));       // rollover usage
    assert(!osk_wake_on_hid_value(&wake, true, true, 7, 4, 0, 0));       // key release (value 0)
    assert(osk_wake_on_hid_value(&wake, true, false, 7, 4, 1, 0));       // dark unlocked desktop: 'a' press wakes
    assert(!osk_wake_on_hid_value(&wake, true, true, 1, 0x30, -5, 999 * ms));  // throttled < 1 s
    assert(osk_wake_on_hid_value(&wake, false, true, 1, 0x30, -5, 1000 * ms)); // locked screen: pointer X delta wakes
    assert(osk_wake_on_hid_value(&wake, false, true, 9, 1, 1, 2000 * ms));     // mouse button press wakes
    assert(osk_wake_on_hid_value(&wake, false, true, 0xff, 3, 1, 3000 * ms));  // cover Fn/Globe wakes
    assert(osk_wake_on_hid_value(&wake, false, true, 7, 0xe1, 1, 4000 * ms));  // Left Shift wakes
    assert(osk_wake_on_hid_value(&wake, false, true, 12, 0x238, 3, 5000 * ms));// AC Pan horizontal scroll wakes

    // Power / Sleep / Lock keys wake ONLY when displayOff is true, never when already lit.
    assert(!osk_wake_on_hid_value(&wake, false, false, 12, 0x30, 1, 6000 * ms));
    assert(!osk_wake_on_hid_value(&wake, false, true, 12, 0x30, 1, 6000 * ms));
    assert(!osk_wake_on_hid_value(&wake, true, true, 12, 0x30, 0, 6000 * ms)); // power key release
    assert(!osk_wake_on_hid_value(&wake, true, true, 12, 0, 1, 6000 * ms));    // consumer array usage 0 release
    assert(osk_wake_on_hid_value(&wake, true, false, 12, 0x30, 1, 6000 * ms)); // dark display: power key wakes
    assert(!osk_wake_on_hid_value(&wake, false, true, 12, 0x32, 1, 7000 * ms));
    assert(osk_wake_on_hid_value(&wake, true, true, 12, 0x32, 1, 7000 * ms));  // dark display: sleep/wake key wakes
    assert(osk_wake_on_hid_value(&wake, false, true, 12, 0x40, 1, 8000 * ms)); // Consumer Menu wakes lock screen

    // Multitouch cover trackpad report 0x02 (MtHid.h).
    uint8_t mt[21] = {0x02, 0x00, 0, 0, 0, 0, 0, 0x02, 0x31, 0, 0, 0};
    mt[15] = uint8_t(7u << 5);  // lift with TouchActive 2: idle
    assert(!osk_wake_on_mt_report(&wake, true, true, mt, sizeof(mt), 9000 * ms));
    mt[7] = 0x03;               // TouchActive 3, but finger state is still 7 (lift)
    assert(!osk_wake_on_mt_report(&wake, true, true, mt, sizeof(mt), 9000 * ms));
    mt[15] = uint8_t(3u << 5);  // finger state 3 (start)
    assert(osk_wake_on_mt_report(&wake, true, false, mt, sizeof(mt), 9000 * ms));
}

int main() {
    testTouchWake();
    testLetters();
    testTyping();
    testDeviceClassification();
    testRules();
    testFinger();
    testRise();
    testByHand();
    testPen();
    testFocus();
    testPenFocus();
    std::puts("osk policy PASS");
    return 0;
}
