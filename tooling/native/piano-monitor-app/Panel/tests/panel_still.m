// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// On a tablet, in the user's session: watch Piano Monitor's open panel and fail when it moves (W-554). It needs no permission: the window
// server tells every program the owner, the layer and the bounds of a window.
//   xcrun clang -arch arm64 -mmacosx-version-min=26.0 -fobjc-arc -framework AppKit panel_still.m -o panel_still
//   panel_still [SECONDS [OWNER]]     0: it stayed; 1: it moved; 2: no panel was open
#import <AppKit/AppKit.h>

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        NSString *owner = argc > 2 ? @(argv[2]) : @"Piano Monitor";   // the name the window server gives on the tablet
        NSDate *end = [NSDate dateWithTimeIntervalSinceNow:argc > 1 ? atof(argv[1]) : 30];
        NSRect seen = NSZeroRect, place = NSZeroRect;   // in the last look; where the open panel rests
        unsigned openings = 0, moves = 0, still = 0;
        while (end.timeIntervalSinceNow > 0) {
            @autoreleasepool {
                CGRect now = CGRectZero;
                for (NSDictionary *w in CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID))) {
                    CGRect r;
                    if (![w[(id)kCGWindowOwnerName] isEqual:owner] || [w[(id)kCGWindowLayer] intValue] != NSStatusWindowLevel) continue;
                    if (!CGRectMakeWithDictionaryRepresentation((CFDictionaryRef)w[(id)kCGWindowBounds], &r)) continue;
                    if (r.size.width >= 440 && r.size.width <= 560 && r.size.height >= 240) now = r;   // neither the item nor the anchor
                }
                // macOS zooms the panel while it opens and closes: a place counts when it is held for 0.3 s.
                still = NSEqualRects(now, seen) ? still + 1 : 0;
                seen = now;
                if (NSIsEmptyRect(now)) place = NSZeroRect;
                else if (still >= 6 && !NSEqualRects(now, place)) {
                    const BOOL first = NSIsEmptyRect(place), moved = !first && !NSEqualPoints(now.origin, place.origin);
                    openings += first;
                    moves += moved;
                    printf("%s: x %.0f to %.0f, y %.0f to %.0f\n", first ? "open" : moved ? "MOVED" : "height", NSMinX(now), NSMaxX(now), NSMinY(now), NSMaxY(now));
                    place = now;
                }
                usleep(50000);
            }
        }
        printf("%s: %u openings, %u moves\n", !openings ? "VOID" : moves ? "FAIL" : "PASS", openings, moves);
        return !openings ? 2 : moves ? 1 : 0;
    }
}
