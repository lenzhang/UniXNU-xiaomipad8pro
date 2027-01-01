// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026-2027 Leo Zhang.
// The event stream (touch_swipe_event) is written after theofanisv/touch-bridge b5b82dcc761f (rust/crates/touchplatform/src/event.rs,
// MIT, Copyright (c) 2026 theofanisv; NOTICE).
//
// Two fingers sideways on the glass = the trackpad's swipe between pages (W-524). AppKit makes no swipe of a touch: its article "Adopting
// gesture recognizers in your app" leaves that to each application. WebKit has done it, for one finger; an application that follows the
// trackpad's swipe (-[NSEvent trackSwipeEventWithOptions:...]) gets nothing. It gets here what a trackpad sends: a scroll with its phases
// and the gesture stream beside it, from which AppKit reads how far the swipe is. The application and AppKit decide the rest.
#pragma once
#include <ApplicationServices/ApplicationServices.h>
#include <math.h>
#include <stdbool.h>
#include <string.h>
#include "TouchAssist.h"

// How far both fingers have gone before they say which way: as the three-finger pull.
#define kTouchSwipeEngage kTouchFsEngageDy

typedef enum {
    TOUCH_SWIPE_NONE = 0,
    TOUCH_SWIPE_ASK,   // two fingers go sideways: is there something below them that wants it?
    TOUCH_SWIPE_MOVE,  // they went on, by dx
    TOUCH_SWIPE_END,   // lifted
    TOUCH_SWIPE_CANCEL,
} TouchSwipeEvent;

typedef struct {
    bool two;        // two fingers are followed
    bool sideways;   // and have said so
    bool over;       // nothing more until the glass is clear
    TouchContactPoint from[2];
    float x;         // the fingers' middle at the last event
} TouchSwipe;

static inline TouchSwipeEvent touch_swipe_update(TouchSwipe *s, const TouchContactPoint *pts, unsigned count, float *dx) {
    *dx = 0;
    if (!count) {
        const bool was = s->sideways;
        memset(s, 0, sizeof(*s));
        return was ? TOUCH_SWIPE_END : TOUCH_SWIPE_NONE;
    }
    if (s->over) return TOUCH_SWIPE_NONE;
    const bool same = s->two && count == 2 && ((pts[0].id == s->from[0].id && pts[1].id == s->from[1].id) ||
                                               (pts[0].id == s->from[1].id && pts[1].id == s->from[0].id));
    if (s->two && !same) {
        // A finger lifted is the end of the swipe, another one on the glass is something else.
        const bool was = s->sideways;
        s->over = true, s->sideways = false;
        return !was ? TOUCH_SWIPE_NONE : count < 2 ? TOUCH_SWIPE_END : TOUCH_SWIPE_CANCEL;
    }
    if (count > 2) s->over = true;
    if (count != 2) return TOUCH_SWIPE_NONE;
    const float x = (pts[0].x + pts[1].x) / 2;
    if (!s->two) {
        s->two = true, s->x = x;
        memcpy(s->from, pts, sizeof(s->from));
        return TOUCH_SWIPE_NONE;
    }
    if (!s->sideways) {
        const unsigned first = pts[0].id == s->from[0].id ? 0 : 1;
        const float ax = pts[first].x - s->from[0].x, ay = pts[first].y - s->from[0].y;
        const float bx = pts[!first].x - s->from[1].x, by = pts[!first].y - s->from[1].y;
        if (hypotf(ax, ay) < kTouchSwipeEngage && hypotf(bx, by) < kTouchSwipeEngage) return TOUCH_SWIPE_NONE;
        // Both the same way and more across than up or down; else a scroll, a pinch or a turn. One may still be on its first points.
        if (ax * bx < 0 || fabsf(ax + bx) <= 2 * fabsf(ay + by)) {
            s->over = true;
            return TOUCH_SWIPE_NONE;
        }
        if (fabsf(ax + bx) / 2 < kTouchSwipeEngage) return TOUCH_SWIPE_NONE;
        s->sideways = true;
        *dx = x - s->x, s->x = x;
        return TOUCH_SWIPE_ASK;
    }
    *dx = x - s->x, s->x = x;
    return *dx ? TOUCH_SWIPE_MOVE : TOUCH_SWIPE_NONE;
}

// The parts of a trackpad's swipe, in their order: each scroll has its gesture after it.
typedef enum { TOUCH_SCROLL_BEGAN, TOUCH_GESTURE_BEGAN, TOUCH_SCROLL_MOVED, TOUCH_GESTURE_MOVED, TOUCH_SCROLL_ENDED, TOUCH_GESTURE_STILL, TOUCH_GESTURE_ENDED } TouchSwipePart;

// The event's private fields, as read from a built-in trackpad's events by touch-bridge: 55 the type (29 a gesture), 99 and 132 the phase
// (1 began, 2 changed, 4 ended), 110 the kind (61 begins, 6 a scroll, 62 ends), the way across as a number and as the bits of a float.
static inline CGEventRef touch_swipe_event(TouchSwipePart part, double dx, CGPoint at) CF_RETURNS_RETAINED {
    const bool scroll = part == TOUCH_SCROLL_BEGAN || part == TOUCH_SCROLL_MOVED || part == TOUCH_SCROLL_ENDED;
    CGEventRef e = scroll ? CGEventCreateScrollWheelEvent2(NULL, kCGScrollEventUnitPixel, 2, 0, (int32_t)lround(dx), 0) : CGEventCreate(NULL);
    if (!e) return NULL;
    CGEventSetLocation(e, at);
    CGEventSetFlags(e, 0);
    if (scroll) {
        CGEventSetIntegerValueField(e, kCGScrollWheelEventIsContinuous, 1);
        CGEventSetDoubleValueField(e, kCGScrollWheelEventPointDeltaAxis2, dx);
        CGEventSetDoubleValueField(e, kCGScrollWheelEventFixedPtDeltaAxis2, dx);
        CGEventSetIntegerValueField(e, (CGEventField)99, part == TOUCH_SCROLL_BEGAN ? 1 : part == TOUCH_SCROLL_MOVED ? 2 : 4);
        return e;
    }
    CGEventSetIntegerValueField(e, (CGEventField)55, 29);
    const bool move = part == TOUCH_GESTURE_MOVED || part == TOUCH_GESTURE_STILL;
    CGEventSetIntegerValueField(e, (CGEventField)110, move ? 6 : part == TOUCH_GESTURE_BEGAN ? 61 : 62);
    union { float number; int32_t bits; } way = {.number = (float)dx}, one = {.bits = 1};
    if (!move) way.bits = 6;
    static const int kNumbers[] = {113, 114, 116, 118}, kBits[] = {115, 117, 164};
    for (unsigned i = 0; i < 4; ++i) CGEventSetDoubleValueField(e, (CGEventField)kNumbers[i], (double)way.number);
    for (unsigned i = 0; i < 3; ++i) CGEventSetIntegerValueField(e, (CGEventField)kBits[i], way.bits);
    if (move) {
        CGEventSetDoubleValueField(e, (CGEventField)124, (double)one.number);
        CGEventSetIntegerValueField(e, (CGEventField)135, 1);
        CGEventSetIntegerValueField(e, (CGEventField)132, part == TOUCH_GESTURE_MOVED ? 2 : 4);
    }
    return e;
}
