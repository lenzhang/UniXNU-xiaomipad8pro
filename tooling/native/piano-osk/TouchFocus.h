// SPDX-License-Identifier: BSD-2-Clause-Patent
// When the touch keyboard is up, by what the text system tells it: plain C, so the host tests cover it. The rules are those of
// onepluspad-2pro-macos 99d7077f, userland/osk/TouchKeyboard.m (NOTICE).
#pragma once
#include <limits.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Why the screen is not this desktop's: no input method runs there, and the keyboard's window would stand above it.
enum TouchAway { TOUCH_LOCKED = 1, TOUCH_ASLEEP = 2, TOUCH_OTHER_SESSION = 4 };

enum TouchChoice { TOUCH_NO_CHOICE, TOUCH_RAISE, TOUCH_LOWER };

typedef struct {
    const void *client;       // the text client in the focus, NULL without one
    const void *last;         // the one that entered last: the same, until it has said whether it takes text
    const void *behind;       // one without a field that entered while the client, which has one, had not left
    bool takesText;           // it does
    unsigned away;            // of enum TouchAway, more than one at a time
    enum TouchChoice choice;  // the user's, by the menu bar or the hide key, until the focus changes
} TouchFocus;

// Whether the client has a text to edit. Without a client the length is INT_MAX. A UIKit program (Maps, Weather) is one client for its
// whole window, also without a field: it tells no length then, which the system turns into 0 (IMKInputSession length), the length of an
// empty field. But an empty field has a selection, if without a character, or a caret. The Finder's icons take text too, to select a
// file by its name; they ask for a window of the input method's own.
static inline bool touch_takes_text(long length, bool selection, bool caret, bool floatingInputWindow) {
    return length != INT_MAX && (length || selection || caret) && !floatingInputWindow;
}

// Whether a finger at (x, y) missed the field in the focus (x, y, width, height of it, the same axes): then the field keeps the focus, but
// nobody asked for a keyboard (W-647). As far beside it as Android lets a finger be and still takes it for the view's (View.pointInView
// with the touch slop, 8 dp: 1.3 mm). Terminals and editors made of web pages type into a field too narrow to be touched, somewhere
// behind what they draw: of those nothing is known.
#define TOUCH_BESIDE_FIELD 8
#define TOUCH_LEAST_FIELD 24
static inline bool touch_missed_field(double x, double y, double fieldX, double fieldY, double width, double height) {
    if (width < TOUCH_LEAST_FIELD || height <= 0) return false;
    return x < fieldX - TOUCH_BESIDE_FIELD || x > fieldX + width + TOUCH_BESIDE_FIELD || y < fieldY - TOUCH_BESIDE_FIELD ||
           y > fieldY + height + TOUCH_BESIDE_FIELD;
}

static inline void touch_enter(TouchFocus *f, const void *client) { f->last = client; }

// What the client that entered last has said of itself. False: another one entered meanwhile, or this one has no field and one that
// has not left does. The first save panel of an application is such a pair: the field is the panel process's, the window around it
// the application's, and the window enters after the field.
static inline bool touch_learn(TouchFocus *f, const void *client, bool takesText) {
    if (f->last != client) return false;
    if (!takesText && f->takesText && f->client != client) {
        f->last = f->client;
        f->behind = client;
        return false;
    }
    f->client = client;
    f->behind = 0;
    f->takesText = takesText;
    f->choice = TOUCH_NO_CHOICE;
    return true;
}

// False: another client has the focus, or entered before this one left. The one behind has it after this one.
static inline bool touch_leave(TouchFocus *f, const void *client) {
    if (f->behind == client) f->behind = 0;
    if (f->client != client && f->last != client) return false;
    const bool focused = f->client == client;
    if (focused) {
        f->client = f->behind;
        f->behind = 0;
        f->takesText = false;
    }
    if (f->last == client) f->last = f->client;
    return f->last == f->client && (focused || !f->last);
}

static inline bool touch_is_up(const TouchFocus *f) {
    return !f->away && (f->choice == TOUCH_NO_CHOICE ? f->takesText : f->choice == TOUCH_RAISE);
}

#ifdef __cplusplus
}
#endif
