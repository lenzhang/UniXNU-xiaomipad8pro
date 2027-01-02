// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2027 Leo Zhang.
// What the pen's upper and third button do besides what the touch driver makes of them (W-621): Piano Monitor keeps the user's choice,
// PianoTouchKeyboard (tooling/native/piano-osk/PenButtonWatch.h) does it. The lower one is the right click, always.
#pragma once
#include <CoreFoundation/CoreFoundation.h>
#include "../../../package/PianoTouch/PenKind.h"

#define PIANO_PEN_BUTTONS_APP CFSTR("com.unixnu.piano.pen")   // PenSession.h kPenApp, which has the scan's switch
#define PIANO_PEN_BUTTONS_NOTIFY "com.unixnu.piano.pen.buttons"

typedef enum { kPenActionNone, kPenActionUndo, kPenActionScreenshot, kPenActionKeyboard, kPenActionCount } PenAction;
typedef enum { kPenButtonUpper, kPenButtonThird, kPenButtonCount } PenButton;

static inline CFStringRef penActionName(PenAction action) {
    const CFStringRef names[kPenActionCount] = {CFSTR("none"), CFSTR("undo"), CFSTR("screenshot"), CFSTR("keyboard")};
    return names[action];
}

static inline CFStringRef penButtonKey(PenButton button) { return button == kPenButtonUpper ? CFSTR("UpperButton") : CFSTR("ThirdButton"); }

// Nothing was chosen, or a later version's choice: none.
static inline PenAction penActionChosen(PenButton button) {
    CFPreferencesAppSynchronize(PIANO_PEN_BUTTONS_APP);
    CFTypeRef value = CFPreferencesCopyAppValue(penButtonKey(button), PIANO_PEN_BUTTONS_APP);
    PenAction action = kPenActionNone;
    for (int i = 0; value && i < kPenActionCount; ++i)
        if (CFEqual(value, penActionName((PenAction)i))) action = (PenAction)i;
    if (value) CFRelease(value);
    return action;
}

// The button that a key usage of the pen's report 2 is, or kPenButtonCount. The Pro's double tap is its upper button; its squeeze sends
// the usage of the M80p's third key and is the right click.
static inline PenButton penButtonOf(uint32_t product, uint32_t usage) {
    const PenKind *kind = penKindAt(penKindIndex(product));
    if (!usage) return kPenButtonCount;
    if (usage == kind->upper[0] || usage == kind->upper[1]) return kPenButtonUpper;
    return usage == 0x6e && usage != kind->lower[0] && usage != kind->lower[1] ? kPenButtonThird : kPenButtonCount;
}
