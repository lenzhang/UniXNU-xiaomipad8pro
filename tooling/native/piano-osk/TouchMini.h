// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Portions adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release c35cf89582a94cb484649b448839ea98672d941d
// (tools/tablet/OPDTouchControl/Keyboard/, BSD-2-Clause-Patent, Copyright (c) 2026, UniXNU contributors and
// OPPO Pad Mini (OPD2515) Native macOS Port contributors).
//
// Floating pinch mini keyboard geometry, two-finger pinch gesture state machine, collapsed quick-restore pill
// layout, and com.unixnu.piano-osk.mode IPC command parser. Plain C so C/C++/ObjC/Swift host tests cover it.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "TouchKeys.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PIANO_OSK_SHARED_PREF_DOMAIN "com.piano.osk"
#define PIANO_OSK_PREF_DOMAIN "com.unixnu.piano-osk"
#define PIANO_OSK_SET_MODE_NOTIFY "com.piano.osk.setMode"
#define PIANO_OSK_MODE_NOTIFY "com.unixnu.piano-osk.mode"

typedef enum {
    TOUCH_DISPLAY_DOCKED = 0,
    TOUCH_DISPLAY_SPLIT = 1,
    TOUCH_DISPLAY_FLOATING = 2,
    TOUCH_DISPLAY_COLLAPSED = 3,
} TouchDisplayMode;

// Floating Mini Keyboard dimensions (points): ~380-440 pt wide with bottom drag bar + expand button.
#define kTouchMiniMinWidth 380.0f
#define kTouchMiniDefaultWidth 410.0f
#define kTouchMiniMaxWidth 440.0f
#define kTouchMiniBarHeight 24.0f
#define kTouchMiniExpandWidth 38.0f
#define kTouchMiniEdgeInset 8.0f
#define kTouchMiniCornerRadius 16.0f

// Collapsed Floating Quick Pill dimensions (points): Undo | Copy | Paste | Show Keyboard.
#define kTouchPillWidth 196.0f
#define kTouchPillHeight 42.0f
#define kTouchPillDotSize 42.0f
#define kTouchPillEdgeInset 10.0f

typedef enum {
    TOUCH_PILL_NONE = -1,
    TOUCH_PILL_UNDO = 0,
    TOUCH_PILL_COPY = 1,
    TOUCH_PILL_PASTE = 2,
    TOUCH_PILL_KEYBOARD = 3,
} TouchPillAction;

static inline float touch_clampf(float v, float lo, float hi) {
    if (hi < lo) return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}

// Height of the 5-row key area inside a floating mini keyboard of WIDTH.
static inline float touch_mini_keys_height(float width) {
    const float raw = roundf(width * 0.535f);
    return touch_clampf(raw, 195.0f, 245.0f);
}

// Total window size (keys + bottom drag bar) of the floating mini keyboard inside VISIBLE.
static inline TouchRect touch_mini_size(float visibleW, float visibleH) {
    const float maxAvailW = visibleW > 2 * kTouchMiniEdgeInset ? visibleW - 2 * kTouchMiniEdgeInset : visibleW;
    float w = kTouchMiniDefaultWidth;
    if (w > kTouchMiniMaxWidth) w = kTouchMiniMaxWidth;
    if (w < kTouchMiniMinWidth) w = kTouchMiniMinWidth;
    if (maxAvailW > 120.0f && w > maxAvailW) w = maxAvailW;
    float keysH = touch_mini_keys_height(w);
    const float maxAvailH = visibleH > 2 * kTouchMiniEdgeInset ? visibleH - 2 * kTouchMiniEdgeInset : visibleH;
    float totalH = keysH + kTouchMiniBarHeight;
    if (maxAvailH > 100.0f && totalH > maxAvailH) totalH = maxAvailH;
    TouchRect r = {0.0f, 0.0f, roundf(w), roundf(totalH)};
    return r;
}

// Clamps a floating rect (AppKit bottom-left coordinates) inside VISIBLE with EDGE inset.
static inline TouchRect touch_clamp_rect_in_visible(TouchRect frame, TouchRect visible, float inset) {
    if (visible.w <= 0.0f || visible.h <= 0.0f) return frame;
    const float effInsetX = (visible.w > frame.w + 2.0f * inset) ? inset : 0.0f;
    const float effInsetY = (visible.h > frame.h + 2.0f * inset) ? inset : 0.0f;
    const float minX = visible.x + effInsetX;
    const float maxX = visible.x + visible.w - frame.w - effInsetX;
    const float minY = visible.y + effInsetY;
    const float maxY = visible.y + visible.h - frame.h - effInsetY;
    frame.x = roundf(touch_clampf(frame.x, minX, maxX >= minX ? maxX : minX));
    frame.y = roundf(touch_clampf(frame.y, minY, maxY >= minY ? maxY : minY));
    return frame;
}

static inline TouchRect touch_mini_clamp(TouchRect frame, TouchRect visible) {
    const TouchRect sz = touch_mini_size(visible.w, visible.h);
    frame.w = sz.w;
    frame.h = sz.h;
    return touch_clamp_rect_in_visible(frame, visible, kTouchMiniEdgeInset);
}

// Preserves normalized position across display rotation / resolution changes and clamps inside NEW_VISIBLE.
static inline TouchRect touch_mini_rotate(TouchRect oldFrame, TouchRect oldVisible, TouchRect newVisible) {
    const TouchRect sz = touch_mini_size(newVisible.w, newVisible.h);
    const float oldSlackX = oldVisible.w - oldFrame.w - 2.0f * kTouchMiniEdgeInset;
    const float oldSlackY = oldVisible.h - oldFrame.h - 2.0f * kTouchMiniEdgeInset;
    const float relX = oldSlackX > 1.0f ? touch_clampf((oldFrame.x - (oldVisible.x + kTouchMiniEdgeInset)) / oldSlackX, 0.0f, 1.0f) : 1.0f;
    const float relY = oldSlackY > 1.0f ? touch_clampf((oldFrame.y - (oldVisible.y + kTouchMiniEdgeInset)) / oldSlackY, 0.0f, 1.0f) : 0.0f;
    const float newSlackX = newVisible.w - sz.w - 2.0f * kTouchMiniEdgeInset;
    const float newSlackY = newVisible.h - sz.h - 2.0f * kTouchMiniEdgeInset;
    TouchRect next = {
        newVisible.x + kTouchMiniEdgeInset + (newSlackX > 0.0f ? relX * newSlackX : 0.0f),
        newVisible.y + kTouchMiniEdgeInset + (newSlackY > 0.0f ? relY * newSlackY : 0.0f),
        sz.w,
        sz.h,
    };
    return touch_mini_clamp(next, newVisible);
}

static inline float touch_rect_overlap_area(TouchRect a, TouchRect b) {
    const float x0 = a.x > b.x ? a.x : b.x;
    const float y0 = a.y > b.y ? a.y : b.y;
    const float x1 = (a.x + a.w) < (b.x + b.w) ? (a.x + a.w) : (b.x + b.w);
    const float y1 = (a.y + a.h) < (b.y + b.h) ? (a.y + a.h) : (b.y + b.h);
    if (x1 <= x0 || y1 <= y0) return 0.0f;
    return (x1 - x0) * (y1 - y0);
}

// Picks default floating mini frame (preferring bottom-right quadrant, avoiding CARET if non-empty).
static inline TouchRect touch_mini_default_frame(TouchRect visible, TouchRect caret) {
    const TouchRect sz = touch_mini_size(visible.w, visible.h);
    const float minX = visible.x + kTouchMiniEdgeInset;
    const float maxX = visible.x + visible.w - sz.w - kTouchMiniEdgeInset;
    const float minY = visible.y + kTouchMiniEdgeInset + 12.0f;
    const float maxY = visible.y + visible.h - sz.h - kTouchMiniEdgeInset;
    const float xs[4] = {maxX, minX, maxX, minX};
    const float ys[4] = {minY, minY, maxY, maxY};
    TouchRect best = {xs[0], ys[0], sz.w, sz.h};
    if (caret.w <= 0.0f && caret.h <= 0.0f) return touch_mini_clamp(best, visible);
    const TouchRect paddedCaret = {caret.x - 16.0f, caret.y - 16.0f, caret.w + 32.0f, caret.h + 32.0f};
    float bestArea = 1e30f;
    for (unsigned i = 0; i < 4; ++i) {
        TouchRect cand = touch_mini_clamp((TouchRect){xs[i], ys[i], sz.w, sz.h}, visible);
        const float area = touch_rect_overlap_area(cand, paddedCaret);
        if (area + 0.5f < bestArea) {
            bestArea = area;
            best = cand;
            if (area == 0.0f) break;
        }
    }
    return best;
}

// Centers the floating mini keyboard around a pinch center (in screen AppKit coords), clamped to VISIBLE.
static inline TouchRect touch_mini_frame_around(float centerX, float centerY, TouchRect visible) {
    const TouchRect sz = touch_mini_size(visible.w, visible.h);
    TouchRect r = {centerX - sz.w * 0.5f, centerY - sz.h * 0.5f, sz.w, sz.h};
    return touch_mini_clamp(r, visible);
}

// Hit testing in TouchBoard's top-left local coordinates when floating == true.
static inline bool touch_mini_in_bottom_bar(float localX, float localY, float width, float height) {
    const float keysH = height > kTouchMiniBarHeight ? height - kTouchMiniBarHeight : height;
    return localX >= 0.0f && localX <= width && localY >= keysH && localY <= height;
}

static inline bool touch_mini_in_expand_button(float localX, float localY, float width, float height) {
    if (!touch_mini_in_bottom_bar(localX, localY, width, height)) return false;
    return localX >= width - kTouchMiniExpandWidth;
}

static inline bool touch_mini_in_drag_bar(float localX, float localY, float width, float height) {
    return touch_mini_in_bottom_bar(localX, localY, width, height) &&
           !touch_mini_in_expand_button(localX, localY, width, height);
}

// Collapsed Floating Quick Pill helpers.
static inline TouchRect touch_pill_clamp(TouchRect frame, TouchRect visible, bool dotMode) {
    frame.w = dotMode ? kTouchPillDotSize : kTouchPillWidth;
    frame.h = dotMode ? kTouchPillDotSize : kTouchPillHeight;
    return touch_clamp_rect_in_visible(frame, visible, kTouchPillEdgeInset);
}

static inline TouchRect touch_pill_default_frame(TouchRect visible, bool dotMode) {
    const float w = dotMode ? kTouchPillDotSize : kTouchPillWidth;
    const float h = dotMode ? kTouchPillDotSize : kTouchPillHeight;
    TouchRect r = {
        visible.x + visible.w - w - kTouchPillEdgeInset - 6.0f,
        visible.y + kTouchPillEdgeInset + 10.0f,
        w,
        h,
    };
    return touch_pill_clamp(r, visible, dotMode);
}

static inline TouchRect touch_pill_rotate(TouchRect oldFrame, TouchRect oldVisible, TouchRect newVisible, bool dotMode) {
    const float w = dotMode ? kTouchPillDotSize : kTouchPillWidth;
    const float h = dotMode ? kTouchPillDotSize : kTouchPillHeight;
    const float oldSlackX = oldVisible.w - oldFrame.w - 2.0f * kTouchPillEdgeInset;
    const float oldSlackY = oldVisible.h - oldFrame.h - 2.0f * kTouchPillEdgeInset;
    const float relX = oldSlackX > 1.0f ? touch_clampf((oldFrame.x - (oldVisible.x + kTouchPillEdgeInset)) / oldSlackX, 0.0f, 1.0f) : 1.0f;
    const float relY = oldSlackY > 1.0f ? touch_clampf((oldFrame.y - (oldVisible.y + kTouchPillEdgeInset)) / oldSlackY, 0.0f, 1.0f) : 0.0f;
    const float newSlackX = newVisible.w - w - 2.0f * kTouchPillEdgeInset;
    const float newSlackY = newVisible.h - h - 2.0f * kTouchPillEdgeInset;
    TouchRect next = {
        newVisible.x + kTouchPillEdgeInset + (newSlackX > 0.0f ? relX * newSlackX : 0.0f),
        newVisible.y + kTouchPillEdgeInset + (newSlackY > 0.0f ? relY * newSlackY : 0.0f),
        w,
        h,
    };
    return touch_pill_clamp(next, newVisible, dotMode);
}

static inline TouchPillAction touch_pill_hit(float localX, float localY, float width, float height, bool dotMode) {
    if (localX < 0.0f || localY < 0.0f || localX > width || localY > height || width <= 0.0f) return TOUCH_PILL_NONE;
    if (dotMode) return TOUCH_PILL_KEYBOARD;
    const int idx = (int)((localX / width) * 4.0f);
    if (idx < 0) return TOUCH_PILL_UNDO;
    if (idx > 3) return TOUCH_PILL_KEYBOARD;
    return (TouchPillAction)idx;
}

// Two-finger pinch gesture recognizer on the keyboard plane.
typedef enum {
    TOUCH_PINCH_NONE = 0,
    TOUCH_PINCH_IN = 1,   // shrink into Floating Mini Keyboard
    TOUCH_PINCH_OUT = 2,  // expand back into Docked Keyboard
} TouchPinchAction;

typedef struct {
    bool active;
    bool committed;
    float startX1, startY1;
    float startX2, startY2;
    float curX1, curY1;
    float curX2, curY2;
    float startDistance;
    double firstDownTime;
    double secondDownTime;
} TouchPinch;

static inline void touch_pinch_reset(TouchPinch *p) {
    memset(p, 0, sizeof(*p));
}

// Begins tracking a potential 2-finger pinch when two contacts land within 0.45 s and >= 28 pt apart.
static inline bool touch_pinch_begin(TouchPinch *p,
                                     float x1, float y1, double t1,
                                     float x2, float y2, double t2) {
    touch_pinch_reset(p);
    const double dt = t2 >= t1 ? (t2 - t1) : (t1 - t2);
    if (dt > 0.45) return false;
    const float dist = hypotf(x2 - x1, y2 - y1);
    if (dist < 28.0f) return false;
    p->active = true;
    p->committed = false;
    p->startX1 = p->curX1 = x1;
    p->startY1 = p->curY1 = y1;
    p->startX2 = p->curX2 = x2;
    p->startY2 = p->curY2 = y2;
    p->startDistance = dist;
    p->firstDownTime = t1;
    p->secondDownTime = t2;
    return true;
}

static inline TouchPinchAction touch_pinch_update(TouchPinch *p,
                                                  float x1, float y1,
                                                  float x2, float y2,
                                                  bool currentlyFloating,
                                                  float *outCenterX,
                                                  float *outCenterY) {
    if (!p->active || p->committed) return TOUCH_PINCH_NONE;
    p->curX1 = x1;
    p->curY1 = y1;
    p->curX2 = x2;
    p->curY2 = y2;
    if (outCenterX) *outCenterX = (x1 + x2) * 0.5f;
    if (outCenterY) *outCenterY = (y1 + y2) * 0.5f;

    const float dist = hypotf(x2 - x1, y2 - y1);
    const float radialDelta = dist - p->startDistance;  // negative = pinch in, positive = pinch out
    const float startMidX = (p->startX1 + p->startX2) * 0.5f;
    const float startMidY = (p->startY1 + p->startY2) * 0.5f;
    const float curMidX = (x1 + x2) * 0.5f;
    const float curMidY = (y1 + y2) * 0.5f;
    const float centerDrift = hypotf(curMidX - startMidX, curMidY - startMidY);

    // Reject true parallel two-finger pan while forgiving asymmetric one-thumb-anchored or curved human pinches.
    if (fabsf(radialDelta) < centerDrift * 0.45f) {
        if (centerDrift > 65.0f && fabsf(radialDelta) < 16.0f) p->active = false;
        return TOUCH_PINCH_NONE;
    }

    if (!currentlyFloating) {
        // Pinch-in: distance shrinks by >= 24 pt and scale <= 0.84.
        if (p->startDistance >= 36.0f && radialDelta <= -24.0f && dist <= p->startDistance * 0.84f) {
            p->committed = true;
            p->active = false;
            return TOUCH_PINCH_IN;
        }
    } else {
        // Pinch-out on floating mini: distance grows by >= 22 pt and scale >= 1.20.
        if (radialDelta >= 22.0f && dist >= p->startDistance * 1.20f) {
            p->committed = true;
            p->active = false;
            return TOUCH_PINCH_OUT;
        }
    }
    return TOUCH_PINCH_NONE;
}

static inline TouchPinchAction touch_pinch_magnify(float accumMagnification, bool currentlyFloating) {
    if (!currentlyFloating && accumMagnification <= -0.18f) return TOUCH_PINCH_IN;
    if (currentlyFloating && accumMagnification >= 0.18f) return TOUCH_PINCH_OUT;
    return TOUCH_PINCH_NONE;
}

// IPC mode commands for com.piano.osk.setMode & com.unixnu.piano-osk.mode (0=docked, 1=split, 2=floating, 3=collapsed).
typedef enum {
    TOUCH_CMD_DOCKED = 0,
    TOUCH_CMD_SPLIT = 1,
    TOUCH_CMD_FLOATING = 2,
    TOUCH_CMD_MINIMIZE_TO_PILL = 3,
    TOUCH_CMD_TOGGLE_FLOATING = 4,
    TOUCH_CMD_RESTORE_KEYBOARD = 5,
    TOUCH_CMD_PILL_ENABLE = 6,
    TOUCH_CMD_PILL_DISABLE = 7,
    TOUCH_CMD_SYNC_PREFS = 8,
} TouchModeCmd;

static inline const char *touch_mode_name(bool isFloating, bool isSplit) {
    if (isFloating) return "floating";
    if (isSplit) return "split";
    return "docked";
}

static inline TouchDisplayMode touch_display_mode(bool isFloating, bool isSplit) {
    if (isFloating) return TOUCH_DISPLAY_FLOATING;
    if (isSplit) return TOUCH_DISPLAY_SPLIT;
    return TOUCH_DISPLAY_DOCKED;
}

static inline bool touch_ascii_ieq(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb) return false;
    }
    return *a == '\0' && *b == '\0';
}

static inline bool touch_parse_mode_string(const char *s, TouchModeCmd *outCmd) {
    if (!s || !s[0]) return false;
    TouchModeCmd cmd = TOUCH_CMD_SYNC_PREFS;
    if (touch_ascii_ieq(s, "docked") || touch_ascii_ieq(s, "full") ||
        touch_ascii_ieq(s, "fullwidth") || touch_ascii_ieq(s, "full-width") || !strcmp(s, "0")) {
        cmd = TOUCH_CMD_DOCKED;
    } else if (touch_ascii_ieq(s, "split") || touch_ascii_ieq(s, "halves") ||
               touch_ascii_ieq(s, "thumb") || !strcmp(s, "1")) {
        cmd = TOUCH_CMD_SPLIT;
    } else if (touch_ascii_ieq(s, "floating") || touch_ascii_ieq(s, "mini") ||
               touch_ascii_ieq(s, "float") || !strcmp(s, "2")) {
        cmd = TOUCH_CMD_FLOATING;
    } else if (touch_ascii_ieq(s, "collapsed") || touch_ascii_ieq(s, "pill") ||
               touch_ascii_ieq(s, "minimize") || touch_ascii_ieq(s, "minimized") ||
               touch_ascii_ieq(s, "hide") || !strcmp(s, "3")) {
        cmd = TOUCH_CMD_MINIMIZE_TO_PILL;
    } else if (touch_ascii_ieq(s, "toggle") || touch_ascii_ieq(s, "toggle-floating")) {
        cmd = TOUCH_CMD_TOGGLE_FLOATING;
    } else if (touch_ascii_ieq(s, "show") || touch_ascii_ieq(s, "expand") || touch_ascii_ieq(s, "restore")) {
        cmd = TOUCH_CMD_RESTORE_KEYBOARD;
    } else if (touch_ascii_ieq(s, "pill-on") || touch_ascii_ieq(s, "enable-pill")) {
        cmd = TOUCH_CMD_PILL_ENABLE;
    } else if (touch_ascii_ieq(s, "pill-off") || touch_ascii_ieq(s, "disable-pill")) {
        cmd = TOUCH_CMD_PILL_DISABLE;
    } else if (touch_ascii_ieq(s, "prefs") || touch_ascii_ieq(s, "sync")) {
        cmd = TOUCH_CMD_SYNC_PREFS;
    } else {
        return false;
    }
    if (outCmd) *outCmd = cmd;
    return true;
}

static inline TouchModeCmd touch_parse_mode_cmd(const char *s) {
    if (!s || !s[0]) return TOUCH_CMD_TOGGLE_FLOATING;
    TouchModeCmd cmd = TOUCH_CMD_SYNC_PREFS;
    return touch_parse_mode_string(s, &cmd) ? cmd : TOUCH_CMD_SYNC_PREFS;
}

static inline bool touch_parse_mode_code(long code, TouchModeCmd *outCmd) {
    if (code < 0 || code > (long)TOUCH_CMD_SYNC_PREFS) return false;
    if (outCmd) *outCmd = (TouchModeCmd)code;
    return true;
}

static inline TouchModeCmd touch_parse_mode_state(uint64_t state) {
    const uint64_t code = state & 0xfu;
    if (code <= TOUCH_CMD_SYNC_PREFS) return (TouchModeCmd)code;
    return TOUCH_CMD_SYNC_PREFS;
}

#ifdef __cplusplus
}
#endif
