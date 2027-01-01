// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The menu bar item beside macOS's Dynamic Island (docs/island.md): it always has room between the pill and macOS's own items, and a
// shorter room costs readings in the one order, never the item. No status item and no window is made.
#import "MenuBarRenderer.h"
#import "BarPlace.h"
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

static double first_room(double w, double h, double right) {
    PianoBarPlace place = { 0 };
    return piano_bar_room(&place, w, h, right, 0);
}

static const double kAdded = 16;   // what macOS adds to the length, as measured; the rule has its own number for it

// macOS in short: the item ends at RIGHT, and it is shown while it starts at FREE or right of it. One look after the other, as the app
// takes them. Returns the width it comes to rest at, and in CHANGES how often the width changed.
static CGFloat rest(ErhaiMenuBarRenderer *bar, PianoBarPlace *place, CGFloat *length, ErhaiPrefs wanted, ErhaiPowerSample power,
                    double w, double h, double right, double free, unsigned *changes) {
    *changes = 0;
    const CGFloat least = [bar reservedWidthForPrefs:(ErhaiPrefs){ 0 } power:power pianoWidths:@""];
    CGFloat refused = INFINITY;
    for (unsigned look = 0; look < 16; ++look) {
        const double window = *length + kAdded;
        const bool shown = right - window >= free;
        if (*length > 0 && !shown) refused = MIN(refused, *length);
        const double room = piano_bar_room(place, w, h, *length > 0 && shown ? right : 0, *length > 0 && !shown ? window : 0);
        const ErhaiPrefs fitted = [bar fitPrefs:wanted power:power room:room pianoWidths:^NSString *(ErhaiPrefs p) { return widths(p); }];
        const CGFloat next = [bar reservedWidthForPrefs:fitted power:power pianoWidths:widths(fitted)];
        if (next != *length) {
            if (place->right == right) assert(next < refused || next == least);   // no width is tried again once it was refused
            *length = next;
            ++*changes;
            assert(look < 10);
        }
    }
    return *length;
}

static void hidden(ErhaiMenuBarRenderer *bar, ErhaiPrefs all, ErhaiPowerSample power, CGFloat full, CGFloat least) {
    // Tablet 1, 01-01 23:14: the item ended at 1223, 318 points and macOS's 16 were a window from 889 on, and the rule had 333.
    assert([bar reservedWidthForPrefs:all power:power pianoWidths:widths(all)] == full);
    assert(1223 - (first_room(1600, 1068, 1223) + kAdded) == 890);
    unsigned changes;
    PianoBarPlace place = { 0 };
    CGFloat length = 0;
    const CGFloat usual = rest(bar, &place, &length, all, power, 1600, 1068, 1223, 889.5, &changes);
    assert(usual > 200 && changes <= 2 && place.edge == 0);   // it fits at once, and has grown once its right edge was known
    // Nothing changes for an item that fits.
    rest(bar, &place, &length, all, power, 1600, 1068, 1223, 889.5, &changes);
    assert(changes == 0 && length == usual);

    // The island takes more: narrower until it is shown. Less again: it stays as it is, and after a lock there is one new try.
    for (double free = 900; free < 1250; free += 7) {
        PianoBarPlace p = place;
        CGFloat l = length;
        rest(bar, &p, &l, all, power, 1600, 1068, 1223, free, &changes);
        assert(changes <= kPianoBarGivesWayCount && (1223 - l - kAdded >= free || l == least));
        const CGFloat small = l;
        rest(bar, &p, &l, all, power, 1600, 1068, 1223, free, &changes);
        assert(changes == 0 && l == small);
        rest(bar, &p, &l, all, power, 1600, 1068, 1223, 889.5, &changes);
        assert(changes == 0 && l == small);
        piano_bar_forget(&p);
        assert(rest(bar, &p, &l, all, power, 1600, 1068, 1223, 889.5, &changes) == usual && changes <= 1);
    }

    // Another item comes and goes: narrower and back, without a width macOS refuses.
    PianoBarPlace p = place;
    CGFloat l = length;
    rest(bar, &p, &l, all, power, 1600, 1068, 1123, 889.5, &changes);
    assert(l < usual && p.refused == 0);
    assert(rest(bar, &p, &l, all, power, 1600, 1068, 1223, 889.5, &changes) == usual);

    // On a screen of another size nothing of the old one counts.
    assert(rest(bar, &p, &l, all, power, 1600, 1068, 1223, 1000, &changes) < usual && p.edge > 0);
    assert(rest(bar, &p, &l, all, power, 1800, 1202, 1423, 1000, &changes) >= usual && p.edge == 0);
    puts("PASS menu bar item behind «: narrower until macOS shows it, no width twice, wide again after a real change");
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
            const double w = screens[i].w, h = screens[i].h, right = screens[i].right, room = first_room(w, h, right);
            ErhaiPrefs p = [bar fitPrefs:all power:charger room:room pianoWidths:block];
            const CGFloat width = drawn(bar, p, charger);
            printf("  %-24s room %3.0f: %3.0f points, %s\n", screens[i].name, room, width, names(p).UTF8String);
            assert(width <= room + 1 || width == least);
            if (w > h) assert(p.flags[ErhaiFlagBarCpu] && p.flags[ErhaiFlagBarPower]);    // upright only the gauge has room
            if (w > h && right > 0) assert(right - width - kAdded >= w / 2 + 73.5 * w / 1600 + 15);     // right of the pill as it is with something playing
        }
        assert(piano_island_strip(1600, 1068) == 45 && piano_island_strip(1068, 1600) == 45 && piano_island_strip(1800, 1202) == 51);
        assert(first_room(1600, 1068, 100) == first_room(1600, 1068, 0));       // an item macOS put away tells nothing
        assert(first_room(1600, 1068, 1590) == first_room(1600, 1068, 1300));   // nor one that stands on the clock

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
        hidden(bar, all, charger, full, least);
        puts("PASS menu bar item: fits beside the island at each display size, gives way in one order, never goes");
    }
}
