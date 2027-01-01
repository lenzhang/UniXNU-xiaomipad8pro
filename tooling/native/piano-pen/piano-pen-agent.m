// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos commit 8ba1bacd308cd8c9f370867ffa0f331450a854c4, userland/stylus/ErhaiPen.m.
// The pen in the user's session: no scan while it lies on its charger, and the cursor on the panel when it comes near. Its Bluetooth is
// macOS's (bluetoothd connects it, PianoPenReports takes its reports), but a Focus Pen Pro writes only after a setup of its radio at each
// connection: piano-pen-pair keep does it, which may use Bluetooth, and lives as long as the pen is there. Runs as PianoHelper's Aqua task.
#import <AppKit/AppKit.h>
#include "PenSession.h"

// WindowServer moves the cursor with the pen on the display the cursor is on, not on the one the pen touches.
static void cursorToPanel(void) {
    CGDirectDisplayID ids[8];
    uint32_t n = 0;
    CGEventRef now = CGEventCreate(NULL);
    CGGetDisplaysWithPoint(CGEventGetLocation(now), 1, ids, &n);
    CFRelease(now);
    if (n && CGDisplayIsBuiltin(ids[0])) return;
    CGGetActiveDisplayList(8, ids, &n);
    for (uint32_t i = 0; i < n; ++i) {
        if (!CGDisplayIsBuiltin(ids[i])) continue;
        const CGRect panel = CGDisplayBounds(ids[i]);
        CGWarpMouseCursorPosition(CGPointMake(CGRectGetMidX(panel), CGRectGetMidY(panel)));
        CGAssociateMouseAndMouseCursorPosition(true);  // ends the pause in cursor events that follows a warp
    }
}

static io_service_t touch, charger;
static bool docked, dark;

// ---- the Focus Pen Pro's radio ----

static NSString *keeperTool = @"/usr/local/bin/piano-pen-pair";
static NSTask *keeper;
static NSFileHandle *keeperInput;

static void tellKeeper(void) {
    NSData *line = [[NSString stringWithFormat:@"lifted=%d screen=%d\n", !docked, !dark] dataUsingEncoding:NSUTF8StringEncoding];
    [keeperInput writeData:line error:NULL];    // it may have ended by itself: the pen's next connection starts it again
}

static bool radioPenThere(void) {
    io_iterator_t all = IO_OBJECT_NULL;
    bool there = false;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("PianoPenReports"), &all)) return false;
    for (io_service_t one; (one = IOIteratorNext(all)); IOObjectRelease(one)) {
        const int product = penProduct(one);
        there = there || (product >= 0 && penKindAt(penKindIndex((uint32_t)product))->radio);
    }
    IOObjectRelease(all);
    return there;
}

static void pensChanged(void *context, io_iterator_t changed) {
    (void)context;
    for (io_service_t one; (one = IOIteratorNext(changed)); IOObjectRelease(one)) {}   // the next change is told only then
    const bool there = radioPenThere();
    if (there == (keeper != nil)) return;
    if (!there) {
        [keeperInput closeAndReturnError:NULL];     // its end
        keeper = nil;
        keeperInput = nil;
        return;
    }
    NSPipe *input = [NSPipe pipe];
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:keeperTool];
    task.arguments = @[@"keep"];
    task.standardInput = input;
    task.standardOutput = task.standardError = NSFileHandle.fileHandleWithNullDevice;   // it has a log of its own
    if (![task launchAndReturnError:NULL]) return;
    keeper = task;
    keeperInput = input.fileHandleForWriting;
    tellKeeper();
}

// A pen on its charger is docked at once, and lifted once the magnets say so a second later too: they can lose it for a moment while it
// charges (public issue 37), and each time the scan and the panel's rate would go on and off with them.
static void chargerMessage(void *context, io_service_t service, natural_t type, void *argument) {
    (void)context, (void)service, (void)type, (void)argument;
    const bool now = penDocked(charger);
    if (now == docked) return;   // its battery and coil change without the pen being lifted
    docked = now;
    tellKeeper();
    if (now) penApply(touch, charger);
    else dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ penApply(touch, charger); });
}

static void watchDock(void) {
    touch = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoTouch"));
    charger = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PianoPenCharger"));
    IONotificationPortRef port = IONotificationPortCreate(kIOMainPortDefault);
    IONotificationPortSetDispatchQueue(port, dispatch_get_main_queue());
    static io_object_t interest;
    IOServiceAddInterestNotification(port, charger, kIOGeneralInterest, chargerMessage, NULL, &interest);
    docked = penDocked(charger);
    penApply(touch, charger);

    static io_iterator_t came, gone;
    signal(SIGPIPE, SIG_IGN);
    if (!IOServiceAddMatchingNotification(port, kIOFirstMatchNotification, IOServiceMatching("PianoPenReports"), pensChanged, NULL, &came))
        pensChanged(NULL, came);
    if (!IOServiceAddMatchingNotification(port, kIOTerminatedNotification, IOServiceMatching("PianoPenReports"), pensChanged, NULL, &gone))
        pensChanged(NULL, gone);
}

int main(void) {
    @autoreleasepool {
        watchDock();
        [NSApplication.sharedApplication setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSEvent addGlobalMonitorForEventsMatchingMask:NSEventMaskTabletProximity handler:^(NSEvent *event) {
            if (event.enteringProximity) cursorToPanel();
        }];
        NSNotificationCenter *displays = NSWorkspace.sharedWorkspace.notificationCenter;
        for (NSNotificationName name in @[NSWorkspaceScreensDidSleepNotification, NSWorkspaceScreensDidWakeNotification])
            [displays addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification *note) {
                dark = [note.name isEqual:NSWorkspaceScreensDidSleepNotification];
                tellKeeper();
            }];
        [NSApp run];
    }
    return 0;
}
