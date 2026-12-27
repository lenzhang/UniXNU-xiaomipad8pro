// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PanelLayout.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

// Render a vertical scanline through the last occupied column. The document is
// clipped below the header, translated only by the scroll origin, then scaled.
static void render(PanelViewport v, unsigned scale, double lastTop, double lastBottom) {
    unsigned char line[3200] = {0};
    unsigned header = kContentTop * scale;
    unsigned height = (unsigned)(v.height * scale);
    assert(height <= sizeof(line));
    memset(line, 'T', header);
    double start = fmax(lastTop - v.offset, 0);
    double end = fmin(lastBottom - v.offset, v.clip);
    if (end > start) {
        unsigned first = header + (unsigned)(start * scale);
        unsigned bottom = header + (unsigned)(end * scale);
        assert(first >= header && bottom <= height);
        memset(line + first, 'B', bottom - first);
        assert(line[bottom - 1] == 'B');
    }
    assert(line[0] == 'T' && line[header - 1] == 'T');
    if (v.offset + v.clip == v.document) assert(end > start && end == lastBottom - v.offset);
}

int main(void) {
    unsigned cases = 0;
    // NativeGopDisplay, both orientations and every shorter logical viewport,
    // including the 1600 x 1068 HiDPI desktop. Sizes below are test inputs.
    for (unsigned scale = 1; scale <= 2; scale++) {
        for (unsigned height = kContentTop + kBootButtonHeight + kPadX;
             height <= 3200 / scale; height++) {
            for (unsigned count = 0; count <= 4; count++) {
                for (unsigned pending = 0; pending <= 1; pending++) {
                    double card = panelSwitchHeight(count, pending);
                    assert((card == 0) == (!pending && !count));
                    for (unsigned i = 0; i < count; i++) {
                        PanelBox b = panelSwitchButton(i, count, pending);
                        assert(b.x >= kInset && b.x + b.w <= kInnerWidth - kInset);
                        assert(b.y + b.h <= card);
                        if (i % 2) assert(b.x == panelSwitchButton(i-1,count,pending).x + b.w + kGap);
                        if (i == count-1 && count % 2) assert(b.w == kInnerWidth - 2*kInset);
                    }
                    double y = 0;
                    assert(panelStack(&y,0) == 0 && y == 0);
                    panelStack(&y,kTileHeight);
                    panelStack(&y,kNetHeight);
                    double closed = y;
                    panelStack(&y,1024); // synthetic expanded details
                    double last = panelStack(&y,card);
                    PanelViewport v = panelViewport(y,height,0);
                    assert(v.offset == 0 && v.height <= height);
                    assert(v.height == fmin(height,kContentTop+y+kPadX));
                    assert(v.document == y + kPadX && v.clip + kContentTop == v.height);
                    PanelViewport end = panelViewport(y,height,v.document);
                    assert(end.offset >= 0 && end.offset + end.clip == end.document);
                    // Last switch button, pending-only card, or end of expanded details.
                    double top = card ? last : y - kToggleHeight;
                    double bottom = y;
                    if (count) {
                        PanelBox b = panelSwitchButton(count-1,count,pending);
                        top = last + b.y;
                        bottom = top + b.h;
                    }
                    render(v, scale, top, bottom);
                    render(end, scale, top, bottom);
                    // The bottom action of Customize has the same document and independent origin.
                    render(panelViewport(y,height,y+kPadX), scale, y-kToggleHeight, y);
                    PanelViewport shrink = panelViewport(closed,height,end.offset);
                    assert(shrink.offset + shrink.clip <= shrink.document);
                    assert(panelViewport(y,height,end.offset).offset == end.offset);
                    cases++;
                }
            }
        }
    }
    printf("PASS %u layout models (three scanlines per case)\n", cases);
}
