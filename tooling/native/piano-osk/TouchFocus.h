// SPDX-License-Identifier: BSD-2-Clause-Patent
// When the touch keyboard is up, by what the text system tells it: plain C, so the host tests cover it. The rules are those of
// onepluspad-2pro-macos 99d7077f, userland/osk/TouchKeyboard.m (NOTICE).
#pragma once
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
    bool takesText;           // it does
    unsigned away;            // of enum TouchAway, more than one at a time
    enum TouchChoice choice;  // the user's, by the menu bar or the hide key, until the focus changes
} TouchFocus;

// Whether the client has a text to edit. Without a field in the focus the length is INT_MAX. The Finder's icons take text too, to
// select a file by its name; they ask for a window of the input method's own.
static inline bool touch_takes_text(bool noField, bool floatingInputWindow) { return !noField && !floatingInputWindow; }

static inline void touch_enter(TouchFocus *f, const void *client) { f->last = client; }

// What the client that entered last has said of itself. False: another one entered meanwhile, or this one has no field and one that
// has not left does. The first save panel of an application is such a pair: the field is the panel process's, the window around it
// the application's, and the window enters after the field.
static inline bool touch_learn(TouchFocus *f, const void *client, bool takesText) {
    if (f->last != client) return false;
    if (!takesText && f->takesText && f->client != client) {
        f->last = f->client;
        return false;
    }
    f->client = client;
    f->takesText = takesText;
    f->choice = TOUCH_NO_CHOICE;
    return true;
}

// False: another client has the focus, or entered before this one left.
static inline bool touch_leave(TouchFocus *f, const void *client) {
    if (f->client != client && f->last != client) return false;
    if (f->client == client) {
        f->client = 0;
        f->takesText = false;
    }
    if (f->last == client) f->last = f->client;
    return !f->last;
}

static inline bool touch_is_up(const TouchFocus *f) {
    return !f->away && (f->choice == TOUCH_NO_CHOICE ? f->takesText : f->choice == TOUCH_RAISE);
}

#ifdef __cplusplus
}
#endif
