// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The menu bar item beside macOS's Dynamic Island (docs/island.md): it always has room between the pill and macOS's own items, and a
// shorter room costs readings in the one order, never the item. No status item and no window is made.
#import "MenuBarRenderer.h"
#import "../../piano-island/IslandStrip.h"
#include <assert.h>

static NSString *widths(ErhaiPrefs p) {   // as MenuLabel makes them (MonitorCore.swift)
    NSMutableArray *parts = [NSMutableArray array];
    if (p.flags[PianoBarClock]) [parts addObject:@"CPU 888 MHz"];
    if (p.flags[PianoBarGPU]) [parts addObject:@"GPU 888 MHz"];
    if (p.flags[PianoBarSkin]) [parts addObject:@"88°C"];
    return [parts componentsJoinedByString:@" · "];
}

static NSString *names(ErhaiPrefs p) {
    NSString *const all[] = { @"CPU", @"CPU-clock", @"GPU-clock", @"temperature", @"memory", @"network", @"power" };
    NSMutableArray *shown = [NSMutableArray array];
    for (int i = ErhaiFlagBarCpu; i <= ErhaiFlagBarPower; ++i) if (p.flags[i]) [shown addObject:all[i]];
    return shown.count ? [shown componentsJoinedByString:@" "] : @"the gauge alone";
}

static CGFloat drawn(ErhaiMenuBarRenderer *bar, ErhaiPrefs p, ErhaiPowerSample power) {
    ErhaiCpuSample cpu = { .valid = true, .totalPercent = 18 };
    ErhaiMemSample memory = { .valid = true, .usedPercent = 55 };
    ErhaiNetSample network = { .valid = true, .rxBytesPerSec = 2 << 20 };
    bar.pianoText = bar.pianoWidthSample = widths(p);
    CGFloat width = 0;
    CGImageRef image = [bar createBarCGImageForPrefs:p cpu:cpu memory:memory network:network power:power appearance:nil scale:2 outWidth:&width];
    assert(image);
    CGImageRelease(image);
    return width;
}

int main(void) {
    @autoreleasepool {
        ErhaiMenuBarRenderer *bar = [[ErhaiMenuBarRenderer alloc] init];
        NSString *(^block)(ErhaiPrefs) = ^(ErhaiPrefs p) { return widths(p); };
        ErhaiPrefs all = { .refreshSec = 2 };
        for (int i = ErhaiFlagBarCpu; i <= ErhaiFlagBarPower; ++i) all.flags[i] = YES;
        ErhaiPowerSample charger = { .valid = true, .batteryInstalled = true, .online = true, .batteryW = 21.4 }, battery = charger;
        battery.online = false;

        // What is decided with is what is drawn, for every set of readings.
        for (unsigned set = 0; set < 128; ++set) {
            ErhaiPrefs p = all;
            for (int i = 0; i < 7; ++i) p.flags[i] = set >> i & 1;
            for (int dual = 0; dual < 2; ++dual) {
                p.flags[ErhaiFlagBarNetDualStacked] = dual;
                assert(fabs([bar reservedWidthForPrefs:p power:charger pianoWidths:widths(p)] - drawn(bar, p, charger)) <= 1);
                assert(fabs([bar reservedWidthForPrefs:p power:battery pianoWidths:widths(p)] - drawn(bar, p, battery)) <= 1);
            }
        }
        const CGFloat full = drawn(bar, all, charger), least = drawn(bar, (ErhaiPrefs){ 0 }, charger);
        assert(full > 480 && least > 10 && least < 30);

        // The screens: the size, and the item's right edge (0: not known yet). 1180 was measured with a Chinese clock; an English one is longer.
        const struct { const char *name; double w, h, right; } screens[] = {
            { "landscape, Chinese", 1600, 1068, 1180 }, { "landscape, English", 1600, 1068, 1150 }, { "landscape, at the start", 1600, 1068, 0 },
            { "More Space", 1800, 1202, 1380 }, { "Larger Text", 1400, 935, 980 }, { "portrait", 1068, 1600, 648 }, { "portrait, at the start", 1068, 1600, 0 },
        };
        for (size_t i = 0; i < sizeof screens / sizeof *screens; ++i) {
            const double w = screens[i].w, h = screens[i].h, right = screens[i].right, room = piano_island_bar_room(w, h, right);
            ErhaiPrefs p = [bar fitPrefs:all power:charger room:room pianoWidths:block];
            const CGFloat width = drawn(bar, p, charger);
            printf("  %-24s room %3.0f: %3.0f points, %s\n", screens[i].name, room, width, names(p).UTF8String);
            assert(width <= room + 1 || width == least);
            if (w > h) assert(p.flags[ErhaiFlagBarCpu] && p.flags[ErhaiFlagBarPower]);    // upright only the gauge has room
            if (w > h && right > 0) assert(right - width >= w / 2 + 73.5 * w / 1600);     // right of the pill as it is with something playing
        }
        assert(piano_island_strip(1600, 1068) == 45 && piano_island_strip(1068, 1600) == 45 && piano_island_strip(1800, 1202) == 51);
        assert(piano_island_bar_room(1600, 1068, 100) == piano_island_bar_room(1600, 1068, 0));       // an item macOS put away tells nothing
        assert(piano_island_bar_room(1600, 1068, 1590) == piano_island_bar_room(1600, 1068, 1300));   // nor one that stands on the clock

        // Less room: one reading after the other, in the order of the table, and the user's own choice is never turned on.
        ErhaiPrefs before = all;
        for (CGFloat room = full; room >= 0; --room) {
            ErhaiPrefs p = [bar fitPrefs:all power:charger room:room pianoWidths:block];
            for (size_t k = 0; k < kPianoBarGivesWayCount; ++k) {
                const ErhaiFlag f = PianoBarGivesWay[k];
                assert(!p.flags[f] || before.flags[f]);
                if (p.flags[f]) for (size_t j = k; j < kPianoBarGivesWayCount; ++j) assert(p.flags[PianoBarGivesWay[j]]);
            }
            before = p;
        }
        assert([names(before) isEqualToString:@"the gauge alone"] && drawn(bar, before, charger) == least);
        ErhaiPrefs few = all;
        few.flags[PianoBarGPU] = few.flags[ErhaiFlagBarNetwork] = NO;
        ErhaiPrefs fitted = [bar fitPrefs:few power:charger room:10000 pianoWidths:block];
        assert(!memcmp(&fitted, &few, sizeof few));

        // The cover's warning is no reading: it stays.
        ErhaiPrefs warned = [bar fitPrefs:all power:charger room:60 pianoWidths:^NSString *(ErhaiPrefs p) {
            NSString *rest = widths(p);
            return rest.length ? [@"⌨⚠ · " stringByAppendingString:rest] : @"⌨⚠";
        }];
        assert([names(warned) isEqualToString:@"the gauge alone"]);
        puts("PASS menu bar item: fits beside the island at each display size, gives way in one order, never goes");
    }
}
