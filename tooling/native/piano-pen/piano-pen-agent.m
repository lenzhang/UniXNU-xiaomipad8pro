// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos commit 8ba1bacd308cd8c9f370867ffa0f331450a854c4, userland/stylus/ErhaiPen.m.
// The pen in the user's session: no scan while it lies on its charger, and the cursor on the panel when it comes near. Its Bluetooth is
// macOS's (System Settings pairs it, bluetoothd connects it, PianoPenReports takes its reports). Runs as PianoHelper's Aqua task.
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
static bool docked;

// A pen on its charger is docked at once, and lifted once the magnets say so a second later too: they can lose it for a moment while it
// charges (public issue 37), and each time the scan and the panel's rate would go on and off with them.
static void chargerMessage(void *context, io_service_t service, natural_t type, void *argument) {
    (void)context, (void)service, (void)type, (void)argument;
    const bool now = penDocked(charger);
    if (now == docked) return;   // its battery and coil change without the pen being lifted
    docked = now;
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
}

int main(void) {
    @autoreleasepool {
        watchDock();
        [NSApplication.sharedApplication setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSEvent addGlobalMonitorForEventsMatchingMask:NSEventMaskTabletProximity handler:^(NSEvent *event) {
            if (event.enteringProximity) cursorToPanel();
        }];
        [NSApp run];
    }
    return 0;
}
