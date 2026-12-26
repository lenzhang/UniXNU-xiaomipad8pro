// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for which on-screen keyboard there is, and for when the touch keyboard is up. From onepluspad-2pro-macos 99d7077f,
// userland/osk/tests/osk_policy.cpp (../NOTICE).
#include "../OskPolicy.h"
#include "../TouchFocus.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

static void testDeviceClassification() {
    // The tablet's own services: the cover's keyboard, the buttons, the USB debug keyboard, the touch keyboard.
    for (const char *transport : {"I2C", "SPMI", "USB", "Virtual", ""}) assert(!osk_is_external_keyboard(true, transport, 1, 6));
    assert(!osk_is_external_keyboard(false, "Virtual", 1, 6));
    // Composite devices with a keyboard collection beside their own usage.
    assert(!osk_is_external_keyboard(false, "Bluetooth Low Energy", 13, 2));  // stylus
    assert(!osk_is_external_keyboard(false, "USB", 1, 2));                    // mouse
    assert(!osk_is_external_keyboard(false, "Bluetooth", 1, 5));              // gamepad
    assert(!osk_is_external_keyboard(false, "Bluetooth Low Energy", 12, 1));  // remote
    for (const char *transport : {"USB", "Bluetooth", "BluetoothLowEnergy", ""}) assert(osk_is_external_keyboard(false, transport, 1, 6));
    assert(osk_is_external_keyboard(false, nullptr, 1, 6));
}

constexpr OskTouch kStates[] = {OSK_TOUCH_ABSENT, OSK_TOUCH_STARTING, OSK_TOUCH_THERE, OSK_TOUCH_STOPPING, OSK_TOUCH_FAILED};

static void testRules() {
    // Every row of the rules, with each of the facts a row does not look at both ways.
    for (unsigned bits = 0; bits < 8; ++bits) {
        for (const OskTouch touch : kStates) {
            const bool switchControl = bits & 1, keyboard = bits & 2, loginOrLocked = bits & 4;
            OskTarget want;
            if (switchControl) want = {OSK_LEAVE, OSK_LEAVE};
            else if (keyboard) want = {OSK_OFF, OSK_OFF};
            else if (loginOrLocked) want = {OSK_LEAVE, OSK_ON};
            else if (touch == OSK_TOUCH_FAILED) want = {OSK_ON, OSK_ON};
            else want = {OSK_ON, OSK_OFF};
            const OskTarget target = osk_target({switchControl, keyboard, loginOrLocked, touch});
            assert(target.touch == want.touch && target.system == want.system);
        }
    }
}

static void testTouchLife() {
    // At the login window and on the lock screen it is left as it is.
    for (const OskTouch state : kStates) {
        OskTouch touch = state;
        assert(osk_touch_step(&touch, OSK_LEAVE) == OSK_NO_STEP && touch == state);
    }
    // It is started once; after a failure the system's keyboard is there.
    OskTouch touch = OSK_TOUCH_ABSENT;
    assert(osk_touch_step(&touch, OSK_ON) == OSK_START && touch == OSK_TOUCH_STARTING);
    for (const OskTouch state : {OSK_TOUCH_STARTING, OSK_TOUCH_THERE, OSK_TOUCH_STOPPING, OSK_TOUCH_FAILED}) {
        touch = state;
        assert(osk_touch_step(&touch, OSK_ON) == OSK_NO_STEP && touch == state);
    }
    // Beside a physical keyboard it ends, and is over with its process, not with its device.
    touch = OSK_TOUCH_THERE;
    assert(osk_touch_step(&touch, OSK_OFF) == OSK_STOP && touch == OSK_TOUCH_STOPPING);
    osk_touch_gone(&touch);
    assert(touch == OSK_TOUCH_STOPPING && osk_touch_step(&touch, OSK_ON) == OSK_NO_STEP);
    osk_touch_exited(&touch);
    assert(touch == OSK_TOUCH_ABSENT && osk_touch_step(&touch, OSK_ON) == OSK_START);
    // A keyboard that comes while it starts waits for its device.
    assert(osk_touch_step(&touch, OSK_OFF) == OSK_NO_STEP && touch == OSK_TOUCH_STARTING);
    // One that ends before its device, or dies.
    osk_touch_exited(&touch);
    assert(touch == OSK_TOUCH_FAILED);
    touch = OSK_TOUCH_THERE;
    osk_touch_gone(&touch);
    assert(touch == OSK_TOUCH_FAILED);
    // A physical keyboard's visit gives it another chance.
    assert(osk_touch_step(&touch, OSK_OFF) == OSK_NO_STEP && touch == OSK_TOUCH_ABSENT);
}

// The system's keyboard through SEQUENCE: what is wanted, whether the keyboard is on, whether that is as it should be.
static void testSystemKeyboard() {
    const struct { OskState wanted; bool enabled, applied; } sequence[] = {
        {OSK_OFF, true, false},    // at startup with a keyboard attached, still on from the last session
        {OSK_OFF, true, false},    // the write did not take
        {OSK_OFF, false, true},    // it did
        {OSK_OFF, true, true},     // the user opened it
        {OSK_OFF, false, true},    // and closed it
        {OSK_ON, false, false},    // the only way to type
        {OSK_ON, false, false},    // the write did not take
        {OSK_ON, true, true},
        {OSK_ON, false, false},    // the user closed it: it comes back
        {OSK_ON, true, true},
        {OSK_OFF, true, false},    // the touch keyboard or a real one is there
        {OSK_LEAVE, true, true},   // Switch Control is on
        {OSK_LEAVE, false, true},
        {OSK_ON, false, false},
        {OSK_OFF, false, true},    // no longer wanted before it was there
        {OSK_ON, false, false},
    };
    OskSystem system = {OSK_LEAVE, true};
    for (const auto &step : sequence) assert(osk_applied(&system, step.wanted, true, step.enabled) == step.applied);

    // A reading the preferences' server did not give confirms nothing, and does not take back what the user may do.
    system = {OSK_LEAVE, true};
    assert(!osk_applied(&system, OSK_ON, false, true) && osk_applied(&system, OSK_ON, true, true));
    assert(!osk_applied(&system, OSK_OFF, false, false) && osk_applied(&system, OSK_OFF, true, false));
    assert(osk_applied(&system, OSK_OFF, false, true) && !osk_applied(&system, OSK_ON, false, true));
}

static void testFocus() {
    int note = 0, search = 0, finder = 0;
    TouchFocus f = {};
    assert(!touch_is_up(&f));
    const auto enter = [&](int *client, bool noField, bool floating) {
        touch_enter(&f, client);
        assert(touch_learn(&f, client, touch_takes_text(noField, floating)));
    };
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

    // Sent away by its key, it stays away until the focus changes; so does one raised by the menu bar stay up.
    f.choice = TOUCH_LOWER;
    assert(!touch_is_up(&f));
    enter(&note, false, false);
    assert(touch_is_up(&f));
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

int main() {
    testDeviceClassification();
    testRules();
    testTouchLife();
    testSystemKeyboard();
    testFocus();
    std::puts("osk policy PASS");
    return 0;
}
