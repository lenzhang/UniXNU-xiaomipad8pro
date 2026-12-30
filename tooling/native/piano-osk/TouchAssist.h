// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Portions adapted from GuangYiDing/OPPO-Pad-Mini-macOS-Release c35cf89582a94cb484649b448839ea98672d941d
// (tools/tablet/OPDTouchControl/TouchEnhancements/ and OPDInteractionCore.swift, BSD-2-Clause-Patent,
// Copyright (c) 2026, UniXNU contributors and OPPO Pad Mini (OPD2515) Native macOS Port contributors).
//
// Pure-C geometry and state machines for:
//   - Piano native 61-byte Touch Screen HID Report ID 1 parsing (TouchScreenHid.h)
//   - Direct-touch vs mouse/trackpad takeover & scroll/typing auto-hide (TouchSelectionTracker)
//   - Ergonomic teardrop selection handles & Liquid Glass action bar placement
//   - 3-finger top-quarter downward pull fullscreen exit / split tiling state machine
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "TouchMini.h"

#ifdef __cplusplus
extern "C" {
#endif

// Piano Touch Screen HID Report ID 1 constants (package/PianoTouch/TouchScreenHid.h).
#define kTouchHidScreenVendorId 0x1af4u
#define kTouchHidScreenProductIdTs 0x5453u
#define kTouchHidScreenProductIdPt 0x5054u
#define kTouchHidScreenReportId 1u
#define kTouchHidScreenSlots 10u
#define kTouchHidScreenSlotBytes 6u
#define kTouchHidScreenReportBytes (1u + kTouchHidScreenSlots * kTouchHidScreenSlotBytes)
#define kTouchHidScreenMax 32767.0f
#define kTouchHidSlotTip 0x01u
#define kTouchHidSlotUntouch 0x08u

typedef struct {
    uint8_t id;
    float x;  // AppKit/Cocoa screen X (left-to-right)
    float y;  // AppKit/Cocoa screen Y (bottom-to-top)
} TouchContactPoint;

static inline bool touch_is_piano_screen_hid(uint32_t vendorId,
                                             uint32_t productId,
                                             const char *product,
                                             uint32_t primaryPage,
                                             uint32_t primaryUsage) {
    if (primaryPage != 0x0du || primaryUsage != 0x04u) return false;
    if (vendorId == kTouchHidScreenVendorId &&
        (productId == kTouchHidScreenProductIdTs || productId == kTouchHidScreenProductIdPt))
        return true;
    return product && strcmp(product, "Piano Touch Screen (native)") == 0;
}

static inline bool touch_is_external_or_cover_pointer_hid(uint32_t vendorId,
                                                          uint32_t productId,
                                                          const char *product,
                                                          const char *transport,
                                                          uint32_t primaryPage,
                                                          uint32_t primaryUsage) {
    if (touch_is_piano_screen_hid(vendorId, productId, product, primaryPage, primaryUsage)) return false;
    // PianoTouch's virtual trackpad (machdep.piano_touch_mode = 1) moves the cursor: a pointer like the cover's.
    if (product && strcmp(product, "Piano Touch Multitouch") == 0) return primaryPage == 0x01u && primaryUsage == 0x02u;
    if (product && (strcmp(product, "PianoTouchKeyboard") == 0 || strncmp(product, "Piano Touch", 11) == 0))
        return false;
    if (transport && strcmp(transport, "Virtual") == 0) return false;
    if (primaryPage == 0x01u && (primaryUsage == 0x02u || primaryUsage == 0x01u)) return true;
    if (primaryPage == 0x0du && primaryUsage == 0x05u) return true;
    return false;
}

// What the assist's own UI needs: a user's desktop (the login window's keyboard runs as root), not locked, asleep or behind another
// session, no secure input, and the glass a touch screen (machdep.piano_touch_mode: 0 direct touch, 1 virtual trackpad).
#define kTouchFirstUserId 500u
static inline bool touch_assist_allowed(uint32_t uid, bool away, bool secureInput, uint32_t touchMode) {
    return uid >= kTouchFirstUserId && !away && !secureInput && touchMode == 0;
}

// The report's positions are the panel's own (piano-touch-native-axes=1, the default): WindowServer applies the display's rotation
// itself, and so does this. degrees is CGDisplayRotation's; x and y are 0..1 from the top left (PianoAuto/TouchRotation.h, pat_rotate).
static inline void touch_rotate_unit(unsigned degrees, float *x, float *y) {
    const float px = *x, py = *y;
    switch (degrees) {
        case 90: *x = 1.0f - py; *y = px; break;
        case 180: *x = 1.0f - px; *y = 1.0f - py; break;
        case 270: *x = py; *y = 1.0f - px; break;
        default: break;
    }
}

// Parses Piano's 61-byte Touch Screen HID Report ID 1 into AppKit screen coordinates.
static inline unsigned touch_parse_screen_report(const uint8_t *report,
                                                 size_t length,
                                                 TouchRect screenFrame,
                                                 unsigned rotation,
                                                 TouchContactPoint outPoints[kTouchHidScreenSlots],
                                                 bool *outCancelled) {
    if (outCancelled) *outCancelled = false;
    if (!report || length < kTouchHidScreenReportBytes || report[0] != kTouchHidScreenReportId) return 0;
    unsigned n = 0;
    bool cancelled = false;
    for (unsigned s = 0; s < kTouchHidScreenSlots; ++s) {
        const uint8_t *p = report + 1 + s * kTouchHidScreenSlotBytes;
        const uint8_t flags = p[0] & 0x0fu;
        const uint8_t cid = p[1];
        if ((flags & (kTouchHidSlotTip | kTouchHidSlotUntouch)) == (kTouchHidSlotTip | kTouchHidSlotUntouch)) {
            cancelled = true;
            continue;
        }
        if ((flags & (kTouchHidSlotTip | kTouchHidSlotUntouch)) == kTouchHidSlotTip && cid != 0) {
            const uint16_t rx = (uint16_t)p[2] | ((uint16_t)p[3] << 8);
            const uint16_t ry = (uint16_t)p[4] | ((uint16_t)p[5] << 8);
            float normX = touch_clampf((float)rx / kTouchHidScreenMax, 0.0f, 1.0f);
            float normY = touch_clampf((float)ry / kTouchHidScreenMax, 0.0f, 1.0f);
            touch_rotate_unit(rotation, &normX, &normY);
            outPoints[n].id = cid;
            outPoints[n].x = screenFrame.x + normX * screenFrame.w;
            outPoints[n].y = (screenFrame.y + screenFrame.h) - normY * screenFrame.h;
            ++n;
        }
    }
    if (outCancelled) *outCancelled = cancelled;
    return n;
}

// Quartz (top-left) <-> Cocoa/AppKit (bottom-left) coordinate helpers.
static inline TouchRect touch_quartz_to_cocoa_rect(TouchRect q, float primaryMaxY) {
    TouchRect c = {q.x, primaryMaxY - q.y - q.h, q.w, q.h};
    return c;
}

static inline TouchRect touch_cocoa_to_quartz_rect(TouchRect c, float primaryMaxY) {
    TouchRect q = {c.x, primaryMaxY - c.y - c.h, c.w, c.h};
    return q;
}

// Teardrop selection handle geometry (44 x 58 pt touch target, stem + teardrop droplet).
#define kTouchHandlePanelW 44.0f
#define kTouchHandlePanelH 58.0f
#define kTouchHandleStemW 2.4f
#define kTouchHandleBulbRadius 6.2f

typedef struct {
    TouchRect panelFrame;  // in AppKit screen coordinates
    float localStemX;      // X center of vertical stem inside panel (0..panelW)
    float localStemBottom; // Y bottom of stem inside panel (0..panelH, bottom-left)
    float localStemHeight; // clamped caret height [14..32]
    float localApexY;      // pointed tip of teardrop meeting the stem
    float localBulbCenterY;// circular bulb center (above stem for start, below stem for end)
    float bulbRadius;
    bool isStart;
} TouchTeardropLayout;

static inline TouchTeardropLayout touch_teardrop_layout(TouchRect caretCocoa, bool isStart) {
    TouchTeardropLayout g;
    memset(&g, 0, sizeof(g));
    g.isStart = isStart;
    g.bulbRadius = kTouchHandleBulbRadius;
    const float stemH = touch_clampf(caretCocoa.h, 14.0f, 32.0f);
    g.localStemHeight = stemH;
    g.localStemX = isStart ? (kTouchHandlePanelW - 10.0f) : 10.0f;
    const float localStemMidY = isStart ? 22.0f : (kTouchHandlePanelH - 22.0f);
    g.localStemBottom = localStemMidY - stemH * 0.5f;
    if (isStart) {
        const float stemTop = g.localStemBottom + stemH;
        g.localApexY = stemTop - 0.5f;
        g.localBulbCenterY = stemTop + kTouchHandleBulbRadius + 2.2f;
    } else {
        g.localApexY = g.localStemBottom + 0.5f;
        g.localBulbCenterY = g.localStemBottom - kTouchHandleBulbRadius - 2.2f;
    }
    const float anchorX = isStart ? caretCocoa.x : (caretCocoa.x + caretCocoa.w);
    const float anchorMidY = caretCocoa.y + caretCocoa.h * 0.5f;
    g.panelFrame.x = roundf(anchorX - g.localStemX);
    g.panelFrame.y = roundf(anchorMidY - localStemMidY);
    g.panelFrame.w = kTouchHandlePanelW;
    g.panelFrame.h = kTouchHandlePanelH;
    return g;
}

// Liquid Glass Floating Selection Action Bar placement (剪切 | 复制 | 粘贴 | 全选).
#define kTouchActionBarHeight 42.0f
#define kTouchActionBarMinWidth 112.0f

static inline TouchRect touch_avoid_keyboard_rect(TouchRect bar,
                                                  TouchRect keyboard,
                                                  TouchRect visible) {
    if (keyboard.w <= 0.0f || keyboard.h <= 0.0f || touch_rect_overlap_area(bar, keyboard) <= 0.0f)
        return bar;
    const float gap = 8.0f;
    const TouchRect candidates[4] = {
        {bar.x, keyboard.y + keyboard.h + gap, bar.w, bar.h},
        {bar.x, keyboard.y - gap - bar.h, bar.w, bar.h},
        {keyboard.x - gap - bar.w, bar.y, bar.w, bar.h},
        {keyboard.x + keyboard.w + gap, bar.y, bar.w, bar.h},
    };
    TouchRect best = bar;
    float bestDist = 1e30f;
    for (unsigned i = 0; i < 4; ++i) {
        const TouchRect c = candidates[i];
        if (c.x < visible.x + gap || c.x + c.w > visible.x + visible.w - gap ||
            c.y < visible.y + gap || c.y + c.h > visible.y + visible.h - gap)
            continue;
        if (touch_rect_overlap_area(c, keyboard) > 0.0f) continue;
        const float d = fabsf(c.x - bar.x) + fabsf(c.y - bar.y);
        if (d < bestDist) {
            bestDist = d;
            best = c;
        }
    }
    best.x = roundf(best.x);
    best.y = roundf(best.y);
    return best;
}

static inline TouchRect touch_selection_bar_frame(float anchorCenterX,
                                                  float selectionMinY,
                                                  float selectionMaxY,
                                                  float barWidth,
                                                  float barHeight,
                                                  bool handlesShown,
                                                  TouchRect visible,
                                                  TouchRect keyboard,
                                                  bool hasKeyboard) {
    const float w = barWidth < kTouchActionBarMinWidth ? kTouchActionBarMinWidth : ceilf(barWidth);
    const float h = barHeight > 0.0f ? ceilf(barHeight) : kTouchActionBarHeight;
    const float clearance = handlesShown ? 22.0f : 14.0f;
    float x = anchorCenterX - w * 0.5f;
    float y = selectionMaxY + clearance;
    if (y + h > visible.y + visible.h - 10.0f) {
        y = selectionMinY - h - clearance;
    }
    TouchRect proposed = {x, y, w, h};
    proposed = touch_clamp_rect_in_visible(proposed, visible, 10.0f);
    if (hasKeyboard) {
        proposed = touch_avoid_keyboard_rect(proposed, keyboard, visible);
    }
    return proposed;
}

// Direct-touch vs mouse/trackpad takeover & 1-finger selection gesture tracker.
typedef enum {
    TOUCH_INPUT_UNKNOWN = 0,
    TOUCH_INPUT_DIRECT = 1,
    TOUCH_INPUT_POINTER = 2,
} TouchInputSource;

typedef enum {
    TOUCH_SEL_EVENT_NONE = 0,
    TOUCH_SEL_EVENT_DISMISS = 1,       // scroll, 2+ fingers, typing, or mouse/trackpad takeover
    TOUCH_SEL_EVENT_INSPECT_LIFT = 2,  // 1-finger drag / long-press / double-tap lifted -> inspect AX selection
} TouchSelectionEvent;

typedef struct {
    TouchInputSource source;
    unsigned prevCount;
    bool singleActive;
    bool singleScrolled;
    bool fingerDown;
    float startX, startY;
    float curX, curY;
    double startTime;
    double lastTouchTime;
    float lastLiftX, lastLiftY;
    double lastLiftTime;
    bool lastLiftWasRapidTap;
    float anchorX, anchorY;
    bool pointerOriginValid;
    float pointerOriginX, pointerOriginY;
    double lastPointerSampleTime;
} TouchSelectionTracker;

static inline void touch_sel_tracker_init(TouchSelectionTracker *t) {
    memset(t, 0, sizeof(*t));
    t->source = TOUCH_INPUT_UNKNOWN;
}

static inline TouchSelectionEvent touch_sel_tracker_on_touch(TouchSelectionTracker *t,
                                                             const TouchContactPoint *pts,
                                                             unsigned count,
                                                             double now) {
    TouchSelectionEvent ev = TOUCH_SEL_EVENT_NONE;
    t->fingerDown = count > 0;
    if (count > 0 || t->prevCount > 0) t->lastTouchTime = now;

    if (count > 0 && t->prevCount == 0) {
        t->source = TOUCH_INPUT_DIRECT;
        t->pointerOriginValid = false;
    }

    if (count == 1) {
        const float px = pts[0].x, py = pts[0].y;
        if (t->prevCount == 0) {
            t->singleActive = true;
            t->singleScrolled = false;
            t->startX = t->curX = px;
            t->startY = t->curY = py;
            t->startTime = now;
        } else if (t->singleActive) {
            t->curX = px;
            t->curY = py;
            if (!t->singleScrolled) {
                const float dx = px - t->startX;
                const float dy = py - t->startY;
                const double elapsed = now - t->startTime;
                // Fast vertical swipe (< 0.45 s, >= 28 pt, vertical dominant) = 1-finger scroll -> auto-hide immediately!
                if (elapsed < 0.45 && fabsf(dy) >= 28.0f && fabsf(dy) > fabsf(dx) * 1.5f) {
                    t->singleScrolled = true;
                    ev = TOUCH_SEL_EVENT_DISMISS;
                }
            }
        }
        t->anchorX = px;
        t->anchorY = py;
    } else if (count >= 2) {
        if (t->prevCount < 2) ev = TOUCH_SEL_EVENT_DISMISS;
        t->singleActive = false;
        t->singleScrolled = false;
    } else if (count == 0 && t->singleActive) {
        t->singleActive = false;
        const float dx = t->curX - t->startX;
        const float dy = t->curY - t->startY;
        const float dist = hypotf(dx, dy);
        const double dur = now - t->startTime;
        const bool wasScroll = t->singleScrolled ||
                               (fabsf(dy) >= 26.0f && fabsf(dy) > fabsf(dx) * 1.5f && dur < 0.75);
        t->singleScrolled = false;

        const bool rapidTap = !wasScroll && t->lastLiftTime > 0.0 && (now - t->lastLiftTime) < 0.45 &&
                              hypotf(t->curX - t->lastLiftX, t->curY - t->lastLiftY) < 48.0f;
        t->lastLiftX = t->curX;
        t->lastLiftY = t->curY;
        t->lastLiftTime = wasScroll ? 0.0 : now;
        t->lastLiftWasRapidTap = rapidTap;

        if (dist >= 10.0f) {
            t->anchorX = (t->startX + t->curX) * 0.5f;
            t->anchorY = t->startY > t->curY ? t->startY : t->curY;
        } else {
            t->anchorX = t->curX;
            t->anchorY = t->curY;
        }

        if (wasScroll) {
            ev = TOUCH_SEL_EVENT_DISMISS;
        } else if (dist >= 8.0f || rapidTap || dur >= 0.35) {
            ev = TOUCH_SEL_EVENT_INSPECT_LIFT;
        } else {
            // Single plain tap clears an existing selection bar.
            ev = TOUCH_SEL_EVENT_DISMISS;
        }
    }

    t->prevCount = count;
    return ev;
}

// A finger on a selection handle belongs to the handle: follow it down and up without a gesture, or its lift would never be seen.
static inline void touch_sel_tracker_follow(TouchSelectionTracker *t, unsigned count, double now) {
    if (count > 0 || t->prevCount > 0) t->lastTouchTime = now;
    t->fingerDown = count > 0;
    t->prevCount = count;
    t->singleActive = false;
    t->singleScrolled = false;
}

// Physical mouse or trackpad motion / button / wheel takeover: switches to TOUCH_INPUT_POINTER and hides immediately.
static inline TouchSelectionEvent touch_sel_tracker_on_pointer(TouchSelectionTracker *t,
                                                               float cursorX,
                                                               float cursorY,
                                                               bool buttonOrWheel,
                                                               double now) {
    if (t->fingerDown || (t->lastTouchTime > 0.0 && (now - t->lastTouchTime) < 0.32))
        return TOUCH_SEL_EVENT_NONE;
    if (buttonOrWheel) {
        t->source = TOUCH_INPUT_POINTER;
        t->pointerOriginValid = false;
        return TOUCH_SEL_EVENT_DISMISS;
    }
    if (!t->pointerOriginValid || (now - t->lastPointerSampleTime) > 0.35) {
        t->pointerOriginValid = true;
        t->pointerOriginX = cursorX;
        t->pointerOriginY = cursorY;
    }
    t->lastPointerSampleTime = now;
    if (hypotf(cursorX - t->pointerOriginX, cursorY - t->pointerOriginY) >= 5.0f) {
        t->source = TOUCH_INPUT_POINTER;
        t->pointerOriginValid = false;
        return TOUCH_SEL_EVENT_DISMISS;
    }
    return TOUCH_SEL_EVENT_NONE;
}

static inline TouchSelectionEvent touch_sel_tracker_on_scroll_or_key(TouchSelectionTracker *t) {
    t->singleActive = false;
    t->singleScrolled = false;
    return TOUCH_SEL_EVENT_DISMISS;
}

// 3-Finger Top-Quarter Swipe-Down Fullscreen Exit / Split State Machine.
#define kTouchFsTopQuarterRatio 0.25f
#define kTouchFsPerFingerTopRatio 0.36f
#define kTouchFsEngageDy 16.0f
#define kTouchFsCardThreshold 24.0f
#define kTouchFsExitThreshold 82.0f

typedef enum {
    TOUCH_FS_NONE = 0,
    TOUCH_FS_PROGRESS = 1,
    TOUCH_FS_SHOW_SPLIT_CARD = 2,
    TOUCH_FS_EXIT_NOW = 3,
    TOUCH_FS_CANCEL = 4,
} TouchFsEvent;

typedef enum {
    TOUCH_TILE_EXIT_ONLY = 0,
    TOUCH_TILE_LEFT_HALF = 1,
    TOUCH_TILE_RIGHT_HALF = 2,
    TOUCH_TILE_FILL = 3,
} TouchFsTileKind;

typedef struct {
    bool tracking3;
    bool engaged;
    bool lockedOut;
    TouchContactPoint origins[3];
    float distance;
    double cooldownUntil;
} TouchFsPull;

static inline void touch_fs_pull_reset(TouchFsPull *p) {
    const double cd = p->cooldownUntil;
    memset(p, 0, sizeof(*p));
    p->cooldownUntil = cd;
}

static inline float touch_fs_rubber_band(float rawDy) {
    if (rawDy <= 0.0f) return 0.0f;
    const float linearLimit = 52.0f;
    const float maxTravel = 76.0f;
    if (rawDy <= linearLimit) return rawDy * 0.78f;
    const float extra = rawDy - linearLimit;
    const float damped = (maxTravel - linearLimit * 0.78f) * (1.0f - expf(-extra / 56.0f));
    return linearLimit * 0.78f + damped;
}

static inline TouchFsEvent touch_fs_pull_update(TouchFsPull *p,
                                                const TouchContactPoint *pts,
                                                unsigned count,
                                                TouchRect screenFrame,
                                                bool isFullScreen,
                                                double now,
                                                float *outDy,
                                                bool *outReadyToExit) {
    if (outDy) *outDy = 0.0f;
    if (outReadyToExit) *outReadyToExit = false;

    if (!isFullScreen || screenFrame.w <= 0.0f || screenFrame.h <= 0.0f) {
        const bool wasEngaged = p->engaged;
        touch_fs_pull_reset(p);
        return wasEngaged ? TOUCH_FS_CANCEL : TOUCH_FS_NONE;
    }

    if (count > 3) {
        const bool wasEngaged = p->engaged;
        touch_fs_pull_reset(p);
        p->lockedOut = true;
        return wasEngaged ? TOUCH_FS_CANCEL : TOUCH_FS_NONE;
    }

    if (count < 3) {
        const bool wasEngaged = p->engaged;
        const float finalDist = p->distance;
        const bool hadTracking = p->tracking3 || p->lockedOut;
        touch_fs_pull_reset(p);
        p->lockedOut = hadTracking && count > 0;
        if (!wasEngaged) return TOUCH_FS_NONE;
        p->cooldownUntil = now + 0.40;
        if (finalDist >= kTouchFsExitThreshold) return TOUCH_FS_EXIT_NOW;
        if (finalDist >= kTouchFsCardThreshold) return TOUCH_FS_SHOW_SPLIT_CARD;
        return TOUCH_FS_CANCEL;
    }

    // Exactly 3 fingers down.
    if (p->lockedOut || now < p->cooldownUntil) return TOUCH_FS_NONE;

    if (!p->tracking3) {
        const float screenTop = screenFrame.y + screenFrame.h;
        const float minCentroidY = screenTop - screenFrame.h * kTouchFsTopQuarterRatio;
        const float minFingerY = screenTop - screenFrame.h * kTouchFsPerFingerTopRatio;
        const float avgY = (pts[0].y + pts[1].y + pts[2].y) / 3.0f;
        if (avgY < minCentroidY ||
            pts[0].y < minFingerY || pts[1].y < minFingerY || pts[2].y < minFingerY) {
            p->lockedOut = true;
            return TOUCH_FS_NONE;
        }
        for (unsigned i = 0; i < 3; ++i) p->origins[i] = pts[i];
        p->tracking3 = true;
        return TOUCH_FS_NONE;
    }

    float dx = 0.0f, dy = 0.0f;
    unsigned movingDown = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const TouchContactPoint *orig = NULL;
        for (unsigned k = 0; k < 3; ++k) {
            if (p->origins[k].id == pts[i].id) {
                orig = &p->origins[k];
                break;
            }
        }
        if (!orig) {
            const bool wasEngaged = p->engaged;
            touch_fs_pull_reset(p);
            p->lockedOut = true;
            return wasEngaged ? TOUCH_FS_CANCEL : TOUCH_FS_NONE;
        }
        dx += pts[i].x - orig->x;
        const float fingerDown = orig->y - pts[i].y;  // positive when moving downward
        dy += fingerDown;
        if (fingerDown >= 10.0f) ++movingDown;
    }
    dx /= 3.0f;
    dy /= 3.0f;

    if (!p->engaged) {
        if (dy >= kTouchFsEngageDy && dy >= fabsf(dx) * 0.75f && movingDown >= 2) {
            p->engaged = true;
        } else {
            if ((fabsf(dx) >= 48.0f && dy < 14.0f) || dy <= -26.0f) p->lockedOut = true;
            return TOUCH_FS_NONE;
        }
    }

    p->distance = dy > 0.0f ? dy : 0.0f;
    if (outDy) *outDy = p->distance;
    if (outReadyToExit) *outReadyToExit = p->distance >= kTouchFsExitThreshold;
    return TOUCH_FS_PROGRESS;
}

// Target Quartz window rect (top-left global coordinates) for post-fullscreen split tiling.
static inline TouchRect touch_fs_tile_quartz_rect(TouchFsTileKind kind, TouchRect visibleCocoa, float primaryMaxY) {
    const float x0 = roundf(visibleCocoa.x);
    const float y0 = roundf(primaryMaxY - (visibleCocoa.y + visibleCocoa.h));
    const float w = roundf(visibleCocoa.w);
    const float h = roundf(visibleCocoa.h);
    const float leftW = floorf(w * 0.5f);
    const float rightW = w - leftW;
    switch (kind) {
        case TOUCH_TILE_LEFT_HALF:
            return (TouchRect){x0, y0, leftW, h};
        case TOUCH_TILE_RIGHT_HALF:
            return (TouchRect){x0 + leftW, y0, rightW, h};
        case TOUCH_TILE_FILL:
        case TOUCH_TILE_EXIT_ONLY:
        default:
            return (TouchRect){x0, y0, w, h};
    }
}

#ifdef __cplusplus
}
#endif
