// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2027 Leo Zhang.
// The pen's buttons for the user's own use (W-621, ../piano-pen/PenButtons.h). They are read where they come from, the pen's Bluetooth
// reports: the touch driver knows nothing of the third one, and tells of the upper one only in the events of a pen over the glass.
// The pen is opened only once a button has something to do, and only its key usages are asked for, so its force wakes nobody.
#pragma once
#import <Foundation/Foundation.h>
#include <IOKit/hid/IOHIDLib.h>
#include <notify.h>
#include "PenButtons.h"

#ifndef watchPenButtons
static void (^penAct)(PenAction);
static PenAction penActions[kPenButtonCount];
static IOHIDManagerRef penManager;
static NSMutableArray *openPens;

static uint32_t penNumber(IOHIDDeviceRef device, CFStringRef key) {
    return [(__bridge id)IOHIDDeviceGetProperty(device, key) unsignedIntValue];
}

static void penKey(void *context, IOReturn result, void *sender, IOHIDValueRef value) {
    (void)context, (void)sender;
    IOHIDElementRef element = IOHIDValueGetElement(value);
    if (result != kIOReturnSuccess || IOHIDValueGetIntegerValue(value) != 1) return;   // it came up
    const PenButton button = penButtonOf(penNumber(IOHIDElementGetDevice(element), CFSTR(kIOHIDProductIDKey)), IOHIDElementGetUsage(element));
    if (button != kPenButtonCount && penActions[button] != kPenActionNone) penAct(penActions[button]);
}

static void penCame(void *context, IOReturn result, void *sender, IOHIDDeviceRef device) {
    (void)context, (void)result, (void)sender;
    // Another device of the vendor's may be a keyboard.
    NSData *map = (__bridge NSData *)IOHIDDeviceGetProperty(device, CFSTR(kIOHIDReportDescriptorKey));
    if (!penAccepted(kPenVendor, penNumber(device, CFSTR(kIOHIDProductIDKey)), map.bytes, map.length)) return;
    const IOReturn error = IOHIDDeviceOpen(device, kIOHIDOptionsTypeNone);
    if (error) {
        NSLog(@"the pen's buttons: not opened, %#x", error);
        return;
    }
    IOHIDDeviceSetInputValueMatching(device, (__bridge CFDictionaryRef)@{@kIOHIDElementUsagePageKey: @(kHIDPage_KeyboardOrKeypad)});
    IOHIDDeviceRegisterInputValueCallback(device, penKey, NULL);
    IOHIDDeviceScheduleWithRunLoop(device, CFRunLoopGetMain(), kCFRunLoopCommonModes);
    [openPens addObject:(__bridge id)device];
}

static void penWent(void *context, IOReturn result, void *sender, IOHIDDeviceRef device) {
    (void)context, (void)result, (void)sender;
    [openPens removeObject:(__bridge id)device];
}

static void readPenActions(void) {
    bool any = false;
    for (int i = 0; i < kPenButtonCount; ++i) any |= (penActions[i] = penActionChosen((PenButton)i)) != kPenActionNone;
    if (any == (penManager != NULL)) return;
    if (any) {
        openPens = [NSMutableArray new];
        penManager = IOHIDManagerCreate(NULL, kIOHIDOptionsTypeNone);
        IOHIDManagerSetDeviceMatching(penManager, (__bridge CFDictionaryRef)@{@kIOHIDVendorIDKey: @(kPenVendor)});
        IOHIDManagerRegisterDeviceMatchingCallback(penManager, penCame, NULL);
        IOHIDManagerRegisterDeviceRemovalCallback(penManager, penWent, NULL);
        IOHIDManagerScheduleWithRunLoop(penManager, CFRunLoopGetMain(), kCFRunLoopCommonModes);
        return;
    }
    for (id one in openPens) {
        IOHIDDeviceRef device = (__bridge IOHIDDeviceRef)one;
        IOHIDDeviceRegisterInputValueCallback(device, NULL, NULL);
        IOHIDDeviceUnscheduleFromRunLoop(device, CFRunLoopGetMain(), kCFRunLoopCommonModes);
        IOHIDDeviceClose(device, kIOHIDOptionsTypeNone);
    }
    openPens = nil;
    IOHIDManagerUnscheduleFromRunLoop(penManager, CFRunLoopGetMain(), kCFRunLoopCommonModes);
    CFRelease(penManager);
    penManager = NULL;
}

// Calls ACT on the main queue when a button with something to do goes down, for as long as the process lives.
static inline void watchPenButtons(void (^act)(PenAction)) {
    penAct = [act copy];
    static int token;
    notify_register_dispatch(PIANO_PEN_BUTTONS_NOTIFY, &token, dispatch_get_main_queue(), ^(int t) {
        (void)t;
        readPenActions();
    });
    readPenActions();
}
#endif
