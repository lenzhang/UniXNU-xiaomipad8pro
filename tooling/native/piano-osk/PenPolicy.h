// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2027 Leo Zhang.
// What the pen means for the on-screen keyboard (W-620): a stroke nothing, a tap what a finger's tap does. Decided once, when the pen
// lifts. Plain C, so the host tests cover it.
#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Android's times, which HyperOS has too: a longer press is no tap (ViewConfiguration.java, DEFAULT_LONG_PRESS_TIMEOUT).
#define OSK_PEN_TAP 0.4
// A short mark this soon after a stroke belongs to the writing: the dot of an i, a comma.
#define OSK_PEN_WRITING 1.0

typedef struct {
    double down;    // seconds, when it touched the glass
    double stroke;  // when the last stroke ended
    bool touches, wrote;
} OskPen;

static inline void osk_pen_down(OskPen *pen, double now) {
    pen->down = now;
    pen->touches = true;
}

// WANDERED: the touch driver took the press for a stroke (PenEvents.h kTapSlop, 1.27 mm at any time of it). True for a tap.
static inline bool osk_pen_up(OskPen *pen, double now, bool wandered) {
    if (!pen->touches) return false;
    pen->touches = false;
    if (wandered || now - pen->down > OSK_PEN_TAP) {
        pen->stroke = now;
        pen->wrote = true;
        return false;
    }
    return !pen->wrote || pen->down - pen->stroke > OSK_PEN_WRITING;
}

// It came near or went out of range. The driver ends a press before that; one whose end did not arrive here is none.
static inline void osk_pen_ranged(OskPen *pen) { pen->touches = false; }

#ifdef __cplusplus
}
#endif
