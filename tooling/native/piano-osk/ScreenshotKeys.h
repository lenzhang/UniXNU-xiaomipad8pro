// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. Adapted from onepluspad-2pro-macos 99d2b9a1c38a434be5ad628b9edae93be050b299.
// The power key and the volume key beside it, pressed together. PianoInput messages one property change for each time.
#pragma once
#import <Foundation/Foundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>

#ifndef watchScreenshotKeys
static inline void screenshotKeysMessage(void *block, io_service_t service, natural_t type, void *argument) {
    (void)service, (void)argument;
    if (type == kIOMessageServicePropertyChange) ((__bridge void (^)(void))block)();
}

static inline void screenshotKeysMatched(void *ctx, io_iterator_t iterator) {
    NSDictionary *state = (__bridge NSDictionary *)ctx;
    IONotificationPortRef port = (IONotificationPortRef)[state[@"port"] pointerValue];
    void *block = [state[@"block"] pointerValue];
    for (io_service_t buttons; (buttons = IOIteratorNext(iterator));) {
        io_object_t interest = 0;
        IOServiceAddInterestNotification(port, buttons, kIOGeneralInterest, screenshotKeysMessage, block, &interest);
        IOObjectRelease(buttons);
    }
}

// Calls BLOCK on the main queue, for as long as the process lives.
static inline void watchScreenshotKeys(void (^block)(void)) {
    IONotificationPortRef port = IONotificationPortCreate(kIOMainPortDefault);
    if (!port) return;
    IONotificationPortSetDispatchQueue(port, dispatch_get_main_queue());
    void *retainedBlock = (void *)CFBridgingRetain([block copy]);
    void *ctx = (void *)CFBridgingRetain(@{
        @"port": [NSValue valueWithPointer:port],
        @"block": [NSValue valueWithPointer:retainedBlock],
    });
    io_iterator_t iterator = 0;
    if (IOServiceAddMatchingNotification(port, kIOFirstMatchNotification, IOServiceMatching("PianoInput"),
                                         screenshotKeysMatched, ctx, &iterator) == KERN_SUCCESS) {
        screenshotKeysMatched(ctx, iterator);
    }
}
#endif
