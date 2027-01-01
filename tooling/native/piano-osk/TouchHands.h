// SPDX-License-Identifier: BSD-2-Clause-Patent
// What a finger that stays does, on top of TouchKeys.h: a letter shows its accented forms, the space bar becomes a trackpad that
// moves the text cursor. Plain C, so the host tests cover it.
#pragma once
#include "TouchKeys.h"

#ifdef __cplusplus
extern "C" {
#endif

enum TouchHoldKind {
    TOUCH_NO_HOLD,
    TOUCH_WAITS,       // on a key that does something when held or flicked
    TOUCH_ALTERNATES,  // the letter's other forms are up; the letter itself is typed and lifted
    TOUCH_CURSOR,      // the space bar moves the cursor; no space is typed
    TOUCH_FLICK,       // the finger flicked downward onto the key's secondary digit or symbol
};

typedef struct {
    TouchState state;
    enum TouchHoldKind kind;
    unsigned key;
    float x, y;           // of its finger; in TOUCH_CURSOR where the last arrow key was sent
    float startX, startY; // where the press started, for downward key flick detection
    bool canFlick;        // whether this press has a downward flick stroke on the active layout
    unsigned count;       // of the forms, the letter itself among them, which is the first
    unsigned chosen;
} TouchHands;

enum { kTouchCursorSteps = 6 };  // in one event; the rest comes with the next

typedef struct {
    TouchReport report[2 * kTouchCursorSteps + 8];
    unsigned count;
} TouchQueue;

static inline void touch_add(TouchQueue *q, TouchReports more) {
    for (unsigned i = 0; i < more.count; ++i) q->report[q->count++] = more.report[i];
}

static inline bool touch_space_waits(const TouchHands *h) {
    return h->kind == TOUCH_WAITS && kTouchKeys[h->key].usage == kTouchSpace;
}

// The space goes out when its finger lifts or anything else happens: in fast typing it stays before the next letter.
static inline void touch_flush(TouchHands *h, TouchQueue *q) {
    if (!touch_space_waits(h)) return;
    h->kind = TOUCH_NO_HOLD;
    touch_add(q, touch_down(&h->state, h->key));
    touch_add(q, touch_up(&h->state, h->key, true));
}

// HOLDS: the key does something when held.
static inline TouchQueue touch_press(TouchHands *h, unsigned key, float x, float y, bool holds) {
    TouchQueue q = {{{0, 0, {0}}}, 0};
    if (h->kind == TOUCH_CURSOR) return q;  // a hand that rests on the keys meanwhile types nothing
    touch_flush(h, &q);
    h->kind = holds ? TOUCH_WAITS : TOUCH_NO_HOLD;
    h->key = key, h->x = x, h->y = y;
    h->startX = x, h->startY = y;
    h->canFlick = false;
    if (!touch_space_waits(h)) touch_add(&q, touch_down(&h->state, key));
    return q;
}

static inline void touch_arm_flick(TouchHands *h, bool canFlick) {
    if (h->kind == TOUCH_WAITS && !touch_space_waits(h)) h->canFlick = canFlick;
}

// How far down a finger goes for the key's second character, in points. A finger that types also moves: it rolls while it lifts, and
// a fast one is on its way to the next key before it is up, by our estimate 2 to 3 mm in all. So this is a pull a tap does not make: three fifths of
// the key, 7.6 mm on the whole keyboard in landscape. An iPad asks for 45 points, 8.7 mm, and for three fifths of the key for
// one of its kinds of key (UIKitCore 27.2.1, -[UIKeyboardLayoutStar updatePanAlternativesForTouchInfo:]). The floating keyboard's
// keys are so small that three fifths of one come close to a tap's own movement: at least 30 points, 4.4 mm.
static inline float touch_flick_way(float rowHeight) {
    const float way = rowHeight * 0.6f;
    return way > 30.0f ? way : 30.0f;
}

// +y is downward. More down than sideways, with room for the slant of a thumb.
static inline bool touch_flick_test(float dx, float dy, float rowHeight) {
    const float adx = dx < 0.0f ? -dx : dx;
    return dy >= touch_flick_way(rowHeight) && dy >= adx * 0.72f;
}

// The finger has stayed. COUNT: how many forms the letter has with itself; one is none to choose from, and the key goes on repeating.
static inline TouchQueue touch_held(TouchHands *h, unsigned count) {
    TouchQueue q = {{{0, 0, {0}}}, 0};
    if (h->kind != TOUCH_WAITS) return q;
    if (touch_space_waits(h)) {
        h->kind = TOUCH_CURSOR;
        return q;
    }
    h->kind = count > 1 ? TOUCH_ALTERNATES : TOUCH_NO_HOLD;
    h->count = count, h->chosen = 0;
    if (count > 1) touch_add(&q, touch_up(&h->state, h->key, false));
    return q;
}

static inline unsigned touch_before(unsigned key) {
    unsigned before = 0;
    while (key-- > 0 && kTouchKeys[key].row == kTouchKeys[key + 1].row) before += kTouchKeys[key].quarters;
    return before;
}

// How many forms have room to one side of the letter inside PART, itself among them.
static inline unsigned touch_form_room(unsigned key, TouchPart part) {
    const unsigned start = kTouchPartStart[part], span = kTouchPartQuarters[part];
    const unsigned before = touch_before(key) >= start ? touch_before(key) - start : 0;
    const unsigned right = before <= span ? (span - before) / 4 : 0, left = (before + 4) / 4;
    return right > left ? right : left;
}

// The forms stand in the row above the letter, each as wide as a letter key, the letter over itself and the others to the side where
// there is room.
static inline TouchRect touch_form_rect(unsigned key, unsigned form, unsigned count, TouchPart part, float width, float height) {
    TouchRect r = touch_rect(key, part, width, height);
    const unsigned start = kTouchPartStart[part], span = kTouchPartQuarters[part];
    const unsigned before = touch_before(key) >= start ? touch_before(key) - start : 0;
    const float cell = width * 4 / span;
    const bool right = before + 4 * count <= span;
    r.x += right ? cell * form : -cell * form;
    r.y -= r.h;
    r.w = cell;
    return r;
}

static inline TouchQueue touch_move(TouchHands *h, unsigned key, TouchPart part, float x, float y, float width, float height) {
    TouchQueue q = {{{0, 0, {0}}}, 0};
    if (h->kind == TOUCH_NO_HOLD || key != h->key) return q;
    if (h->kind == TOUCH_WAITS) {
        h->x = x, h->y = y;
        if (h->canFlick && touch_flick_test(x - h->startX, y - h->startY, height / kTouchRows)) {
            h->kind = TOUCH_FLICK;
            touch_add(&q, touch_up(&h->state, h->key, false));
        }
    } else if (h->kind == TOUCH_FLICK) {
        h->x = x, h->y = y;
        // Back more than half the way: the finger has changed its mind, and the letter stays.
        if (y - h->startY < touch_flick_way(height / kTouchRows) / 2) h->kind = TOUCH_NO_HOLD;
    } else if (h->kind == TOUCH_ALTERNATES) {
        if (h->canFlick && h->chosen == 0 && touch_flick_test(x - h->startX, y - h->startY, height / kTouchRows)) {
            h->kind = TOUCH_FLICK;
            return q;
        }
        const TouchRect first = touch_form_rect(key, 0, h->count, part, width, height);
        const TouchRect next = touch_form_rect(key, 1, h->count, part, width, height);
        const float along = next.x > first.x ? x - first.x : first.x + first.w - x;
        const int form = along < 0 ? 0 : (int)(along / first.w);
        h->chosen = form < (int)h->count ? (unsigned)form : h->count - 1;
    } else {
        // About a letter's width sideways; a line needs more, so that a finger that goes along one stays in it.
        const float row = height / kTouchRows, across = row / 7, down = row / 3;
        for (unsigned i = 0; i < kTouchCursorSteps; ++i) {
            const float dx = x - h->x, dy = y - h->y;
            TouchStroke arrow = {0, h->state.now.modifiers};
            if (dx >= across) arrow.usage = kTouchRight, h->x += across;
            else if (-dx >= across) arrow.usage = kTouchLeft, h->x -= across;
            else if (dy >= down) arrow.usage = kTouchDown, h->y += down;
            else if (-dy >= down) arrow.usage = kTouchUp, h->y -= down;
            else break;
            q.count += touch_type(&h->state, &arrow, 1, q.report + q.count);
        }
    }
    return q;
}

// STROKES type the chosen form, COUNT of them, at most two.
static inline TouchQueue touch_lift(TouchHands *h, unsigned key, bool tapped, const TouchStroke *strokes, unsigned count) {
    TouchQueue q = {{{0, 0, {0}}}, 0};
    const enum TouchHoldKind kind = h->kind;
    if (kind == TOUCH_CURSOR) {
        // A modifier's finger may lift: it is down since before the cursor moved.
        if (key != h->key) touch_add(&q, touch_up(&h->state, key, false));
        else {
            TouchReports out = {{{0, 0, {0}}}, 0};
            h->kind = TOUCH_NO_HOLD;
            touch_unlatch(&h->state, &out);
            touch_add(&q, out);
        }
        return q;
    }
    if (kind != TOUCH_NO_HOLD && key == h->key && !touch_space_waits(h)) h->kind = TOUCH_NO_HOLD;
    if ((kind == TOUCH_ALTERNATES || kind == TOUCH_FLICK) && key == h->key) {
        if ((kind == TOUCH_ALTERNATES && !h->chosen) || !count) return q;
        TouchStroke all[3] = {{kTouchDelete, 0}};
        for (unsigned i = 0; i < count; ++i) all[1 + i] = strokes[i];
        q.count = touch_type(&h->state, all, 1 + count, q.report);
        return q;
    }
    touch_flush(h, &q);
    touch_add(&q, touch_up(&h->state, key, tapped));
    return q;
}

static inline TouchQueue touch_let_go(TouchHands *h) {
    TouchQueue q = {{{0, 0, {0}}}, 0};
    h->kind = TOUCH_NO_HOLD;
    touch_add(&q, touch_release(&h->state));
    return q;
}

static inline bool touch_is_on(const TouchHands *h, unsigned key) {
    return h->state.fingers[key] || h->state.now.modifiers & touch_modifier(key) || (h->kind != TOUCH_NO_HOLD && key == h->key);
}

#ifdef __cplusplus
}
#endif
