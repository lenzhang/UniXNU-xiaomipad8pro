// SPDX-License-Identifier: BSD-2-Clause-Patent
// Geometry from StatusPopoverView.m, shared by the live panel and the headless renderer.
#pragma once
#include <math.h>
#include <stdbool.h>
#include <stddef.h>

// Sizes, from the popover's width down.
enum {
    kPopoverWidth = 360,
    kPadX = 12,
    kGap = 8,
    kInnerWidth = kPopoverWidth - 2 * kPadX,
    kTileWidth = (kInnerWidth - kGap) / 2,
    kInset = 12,
    kTitleX = 30,
    kHeaderTop = 12,
    kContentTop = 60,
    kRowPitch = 17,
    kListBottom = 4,
    kTileHeight = 88,
    kNetHeight = 78,
    kHardwareHeader = 33,
    kToggleHeight = 28,
    kControlDiameter = 38,
    kControlHeight = 56,
    kControlsPerRow = 4,
    kBootButtonHeight = 30,
};

typedef struct { double height, clip, document, offset; } PanelViewport;
typedef struct { double x, y, w, h; } PanelBox;

// NSScreen.visibleFrame is already in logical points. Only the bar bitmap uses pixels.
static inline PanelViewport panelViewport(double body, double available, double origin) {
    double document = body + kPadX;
    double clip = fmin(document, fmax(0, available - kContentTop));
    return (PanelViewport){kContentTop + clip, clip, document, fmin(fmax(0, origin), document - clip)};
}

static inline double panelStack(double *bottom, double height) {
    if (height <= 0) return *bottom;
    double top = *bottom > 0 ? *bottom + kGap : 0;
    *bottom = top + height;
    return top;
}

static inline double panelSwitchTop(bool pending) { return pending ? 41 : 9; }

static inline PanelBox panelSwitchButton(size_t i, size_t count, bool pending) {
    double width = kInnerWidth - 2 * kInset;
    double half = floor((width - kGap) / 2.0);
    bool alone = i % 2 == 0 && i + 1 == count;
    return (PanelBox){kInset + (i % 2) * (width - half),
                      panelSwitchTop(pending) + (i / 2) * (kBootButtonHeight + kGap),
                      alone ? width : half, kBootButtonHeight};
}

static inline double panelSwitchHeight(size_t count, bool pending) {
    if (!pending && count == 0) return 0;
    size_t rows = (count + 1) / 2;
    return panelSwitchTop(pending) + rows * (kBootButtonHeight + kGap) - kGap + 9;
}
