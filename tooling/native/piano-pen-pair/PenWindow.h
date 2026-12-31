// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The window of piano-pen-pair: what the run is doing, how far it got, and the user's yes, no and again. The question is part of the window.
// It is no NSAlert: the end of a modal session stops the run loop outside it too, and that ended the program at "Pair" (README.md).
#pragma once
#import <AppKit/AppKit.h>
#include "PenRun.h"

static NSString *penWords(PenText text) {
    static int chinese = -1;
    if (chinese < 0) chinese = [NSLocale.preferredLanguages.firstObject hasPrefix:@"zh"];
    return @(chinese ? text.zh : text.en);
}
#define WORDS(en, zh) penWords((PenText){en, zh})

@interface PenWindow : NSObject <NSApplicationDelegate, NSWindowDelegate>
@property (nonatomic, readonly) NSButton *primary, *secondary;
- (instancetype)initWithRun:(PenRun *)run;
@end

@implementation PenWindow {
    PenRun *run;
    NSWindow *window;
    NSTextField *title, *detail, *steps, *clock;
    NSProgressIndicator *spinner;
    unsigned ends;      // so that only the last end's timer closes the window
}

static NSTextField *penLabel(CGFloat size, NSFontWeight weight, NSColor *color) {
    NSTextField *label = [NSTextField wrappingLabelWithString:@""];
    label.font = [NSFont systemFontOfSize:size weight:weight];
    label.textColor = color;
    label.preferredMaxLayoutWidth = 420;
    [label.widthAnchor constraintEqualToConstant:420].active = YES;
    return label;
}

- (instancetype)initWithRun:(PenRun *)r {
    if (!(self = [super init])) return nil;
    run = r;
    window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 468, 380) styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                           backing:NSBackingStoreBuffered defer:NO];
    window.releasedWhenClosed = NO;
    window.title = WORDS("Pen Pairing", "手寫筆配對");
    window.delegate = self;
    title = penLabel(17, NSFontWeightSemibold, NSColor.labelColor);
    detail = penLabel(13, NSFontWeightRegular, NSColor.labelColor);
    steps = penLabel(13, NSFontWeightRegular, NSColor.labelColor);
    clock = penLabel(11, NSFontWeightRegular, NSColor.secondaryLabelColor);
    spinner = [NSProgressIndicator new];
    spinner.style = NSProgressIndicatorStyleBar;
    spinner.indeterminate = YES;
    [spinner.widthAnchor constraintEqualToConstant:420].active = YES;
    _primary = [NSButton buttonWithTitle:@"" target:self action:@selector(go:)];
    _primary.keyEquivalent = @"\r";
    _secondary = [NSButton buttonWithTitle:@"" target:self action:@selector(stop:)];
    NSButton *log = [NSButton buttonWithTitle:WORDS("Show Log", "顯示日誌") target:self action:@selector(showLog:)];
    NSStackView *buttons = [NSStackView stackViewWithViews:@[log, _secondary, _primary]];
    NSStackView *all = [NSStackView stackViewWithViews:@[title, detail, spinner, steps, clock, buttons]];
    all.orientation = NSUserInterfaceLayoutOrientationVertical;
    all.alignment = NSLayoutAttributeLeading;
    all.spacing = 14;
    all.edgeInsets = NSEdgeInsetsMake(24, 24, 24, 24);
    window.contentView = all;
    __weak PenWindow *weak = self;
    run.changed = ^{ [weak refresh]; };
    return self;
}

static void penSet(NSTextField *label, NSString *text) {
    if (![label.stringValue isEqualToString:text]) label.stringValue = text;
}

- (void)refresh {
    const PenPhase phase = run.phase;
    const PenStages s = run.stages;
    const bool ended = phase == kPhaseEnd, asking = phase == kPhaseAsk;
    const PenResult result = penResult(run.result);
    if (ended) {
        penSet(title, result.code == kExitDone ? WORDS("Done", "完成") : result.code == kExitCancelled ? WORDS("Not paired", "沒有配對")
                                                                                                      : WORDS("That did not work", "沒有成功"));
        penSet(detail, penWords(result.text));
    } else {
        penSet(title, penWords(penPhaseText(phase)));
        penSet(detail, penWords(penPhaseHint(phase)));
    }
    const struct { bool reached; PenText name; } rows[] = {
        {s.dock, {"Pen on the charger", "充電器已讀到筆"}}, {s.found || s.reports, {"Pen found", "已找到筆"}},
        {s.connected || s.reports, {"Connected", "已連接"}},
        {s.paired || s.reports, {"Paired", "已配對"}}, {s.hid || s.reports, {"Input device (HID)", "輸入裝置（HID）"}},
        {s.reports, {"Pen driver", "手寫筆驅動"}},
    };
    NSMutableArray<NSString *> *lines = [NSMutableArray array];
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; ++i)
        [lines addObject:[NSString stringWithFormat:@"%@  %@", rows[i].reached ? @"✓" : @"○", penWords(rows[i].name)]];
    penSet(steps, [lines componentsJoinedByString:@"\n"]);
    NSString *left = [NSString stringWithFormat:WORDS("%d s left", "剩餘 %d 秒"), (int)run.remaining];
    if (run.attempts) left = [left stringByAppendingFormat:WORDS(" · connection attempt %u of %u", " · 第 %u 次連接，最多 %u 次"), run.attempts, kPenAttempts];
    penSet(clock, ended ? [NSString stringWithFormat:WORDS("Log: %@", "日誌：%@"), penLogPath.stringByAbbreviatingWithTildeInPath] : left);
    spinner.hidden = ended || asking;
    if (spinner.hidden) [spinner stopAnimation:nil];
    else [spinner startAnimation:nil];
    _primary.hidden = !(asking || (ended && result.code != kExitDone));
    _primary.title = asking ? WORDS("Pair", "配對") : WORDS("Try Again", "重試");
    _secondary.title = ended ? WORDS("Close", "關閉") : WORDS("Cancel", "取消");
    // "scan" is a look for whoever started it: its result stays a moment, then goes to them.
    if (ended && run.verb == kScan) {
        const unsigned mine = ++ends;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            if (self->run.phase == kPhaseEnd && self->ends == mine) [self leave:@"scan ended"];
        });
    }
}

- (void)leave:(NSString *)why {
    [run cancel];       // nothing, once the run ended
    const PenResult result = penResult(run.result);
    penLeave(result.code, [NSString stringWithFormat:@"%s, %@", result.name, why]);
}

- (void)go:(id)sender {
    (void)sender;
    if (run.phase == kPhaseAsk) [run confirm];
    else [run start];
}

- (void)stop:(id)sender {
    (void)sender;
    if (run.phase == kPhaseEnd) {
        [self leave:@"closed"];
        return;
    }
    say(@"user: cancelled");
    [run cancel];
}

- (void)showLog:(id)sender {
    (void)sender;
    [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[[NSURL fileURLWithPath:penLogPath]]];
}

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    [run start];
    [self refresh];
    [window center];
    [window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

- (void)windowWillClose:(NSNotification *)note {
    (void)note;
    [self leave:@"window closed"];
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)app {
    (void)app;
    [self leave:@"told to quit"];
    return NSTerminateNow;
}
@end
