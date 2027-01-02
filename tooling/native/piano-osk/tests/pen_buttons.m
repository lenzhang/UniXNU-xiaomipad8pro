// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2027 Leo Zhang.
// PenButtonWatch.h over stand-ins for the preferences and the HID devices: what is opened, for whom, and what each key of each pen does.
#import <Foundation/Foundation.h>
#include <IOKit/hid/IOHIDLib.h>
#include <notify.h>
#include "../../../../package/PianoTouch/tests/PenMaps.h"
#undef assert
#define assert(e) ((e) ? (void)0 : (fprintf(stderr, "pen_buttons.m:%d: %s\n", __LINE__, #e), exit(1)))

@interface Device : NSObject
@property int product;
@property NSData *map;
@property BOOL refuses, opened, scheduled;
@property IOHIDValueCallback callback;
@property NSDictionary *wanted;
@end
@implementation Device
@end
static Device *standIn(IOHIDDeviceRef d) { return (__bridge Device *)(void *)d; }

static NSMutableDictionary *chosen;
static void (^told)(int);
static NSMutableArray<Device *> *there;
static int managers;
static IOHIDDeviceCallback came, went;
static Device *from;    // of the value, which is its usage and whether it is down
static struct { uint32_t usage; CFIndex down; } now;

static CFTypeRef copyChoice(CFStringRef key, CFStringRef app) {
    assert(CFEqual(app, CFSTR("com.unixnu.piano.pen")));
    id v = chosen[(__bridge NSString *)key];
    return v ? CFBridgingRetain(v) : NULL;
}
static uint32_t listen(const char *name, int *token, dispatch_queue_t q, void (^block)(int)) {
    assert(!strcmp(name, "com.unixnu.piano.pen.buttons") && q == dispatch_get_main_queue());
    *token = 1, told = [block copy];
    return 0;
}
static CFTypeRef property(IOHIDDeviceRef d, CFStringRef key) {
    static id kept;
    if (CFEqual(key, CFSTR("ProductID"))) kept = @(standIn(d).product);
    else assert(CFEqual(key, CFSTR("ReportDescriptor"))), kept = standIn(d).map;
    return (__bridge CFTypeRef)kept;
}
static IOHIDManagerRef makeManager(void) { ++managers; return (IOHIDManagerRef)CFBridgingRetain([NSObject new]); }
static void match(CFDictionaryRef want) { assert([(__bridge NSDictionary *)want isEqual:@{@"VendorID": @0x22}]); }
static void schedule(void) { for (Device *d in there) came(NULL, 0, NULL, (__bridge void *)d); }
static IOReturn openDevice(Device *d) { assert(!d.opened); d.opened = !d.refuses; return d.refuses ? kIOReturnNotPermitted : 0; }

#define CFPreferencesAppSynchronize(app) ((void)(app))
#define CFPreferencesCopyAppValue copyChoice
#define notify_register_dispatch listen
#define IOHIDDeviceGetProperty property
#define IOHIDManagerCreate(a, o) makeManager()
#define IOHIDManagerSetDeviceMatching(m, d) match(d)
#define IOHIDManagerRegisterDeviceMatchingCallback(m, c, x) ((void)(came = (c)))
#define IOHIDManagerRegisterDeviceRemovalCallback(m, c, x) ((void)(went = (c)))
#define IOHIDManagerScheduleWithRunLoop(m, l, o) schedule()
#define IOHIDManagerUnscheduleFromRunLoop(m, l, o) ((void)--managers)
#define IOHIDDeviceOpen(d, o) openDevice(standIn(d))
#define IOHIDDeviceClose(d, o) ((void)(standIn(d).opened = NO))
#define IOHIDDeviceSetInputValueMatching(d, w) ((void)(standIn(d).wanted = (__bridge NSDictionary *)(w)))
#define IOHIDDeviceRegisterInputValueCallback(d, c, x) ((void)(standIn(d).callback = (c)))
#define IOHIDDeviceScheduleWithRunLoop(d, l, o) ((void)(standIn(d).scheduled = YES))
#define IOHIDDeviceUnscheduleFromRunLoop(d, l, o) ((void)(standIn(d).scheduled = NO))
#define IOHIDValueGetElement(v) ((void)(v), (IOHIDElementRef)(v))
#define IOHIDValueGetIntegerValue(v) ((void)(v), now.down)
#define IOHIDElementGetDevice(e) ((void)(e), (__bridge IOHIDDeviceRef)from)
#define IOHIDElementGetUsage(e) ((void)(e), now.usage)
#import "PenButtonWatch.h"

static PenAction did;
// What a key of the pen does when it goes down; when it comes up nothing more.
static PenAction key(Device *d, uint32_t usage) {
    did = kPenActionNone, from = d;
    const IOHIDValueRef any = (IOHIDValueRef)(void *)&now;
    if (!d.callback || !d.opened || !d.scheduled) return did;
    now.usage = usage, now.down = 1;
    d.callback(NULL, 0, NULL, any);
    const PenAction first = did;
    did = kPenActionNone, now.down = 0;
    d.callback(NULL, 0, NULL, any);
    assert(did == kPenActionNone);
    return first;
}
static void choose(NSDictionary *what) { chosen = [what mutableCopy]; told(1); }
static Device *pen(int product, const uint8_t *map, size_t bytes) {
    Device *d = [Device new];
    d.product = product, d.map = [NSData dataWithBytes:map length:bytes];
    return d;
}

int main(void) {
    @autoreleasepool {
        Device *m80p = pen(0x4d80, kProMap, sizeof(kProMap)), *pro = pen(0x5081, kProMap, sizeof(kProMap)),
               *other = pen(0x1234, kProMap, sizeof(kProMap)), *keyboard = pen(0x1235, kKeyboardMap, sizeof(kKeyboardMap));
        there = [@[m80p, pro, other, keyboard] mutableCopy];
        // Nothing chosen, as on every tablet up to now: no device is as much as looked for. Nor with a choice nobody knows.
        watchPenButtons(^(PenAction action) { did = action; });
        assert(!managers);
        choose(@{@"UpperButton": @"none", @"ThirdButton": @"laser"});
        choose(@{@"UpperButton": @7});
        assert(!managers && !m80p.opened);

        choose(@{@"UpperButton": @"undo", @"ThirdButton": @"keyboard"});
        assert(managers == 1 && m80p.opened && pro.opened && other.opened && !keyboard.opened);
        assert([m80p.wanted isEqual:@{@"UsagePage": @7}]);   // the force is on another page
        assert(key(m80p, 0x4b) == kPenActionUndo && key(m80p, 0x6e) == kPenActionKeyboard && key(m80p, 0x4e) == kPenActionNone);
        // The Pro's double tap; its squeeze is the right click, and its slides are nothing.
        assert(key(pro, 0x58) == kPenActionUndo && key(pro, 0x6e) == kPenActionNone && key(pro, 0x4b) == kPenActionNone);
        assert(key(pro, 0x61) == kPenActionNone && key(pro, 0x5b) == kPenActionNone);
        assert(key(other, 0x4b) == kPenActionUndo && key(other, 0x58) == kPenActionUndo && key(other, 0x6e) == kPenActionNone);
        assert(key(m80p, 0) == kPenActionNone && key(m80p, UINT32_MAX) == kPenActionNone);   // the whole field's own element

        // Another choice needs no new connection; a button without one does nothing.
        choose(@{@"ThirdButton": @"screenshot"});
        assert(managers == 1 && key(m80p, 0x6e) == kPenActionScreenshot && key(m80p, 0x4b) == kPenActionNone);
        // The pen goes and comes back.
        went(NULL, 0, NULL, (__bridge void *)m80p);
        assert(openPens.count == 2);
        Device *again = pen(0x4d80, kProMap, sizeof(kProMap));
        came(NULL, 0, NULL, (__bridge void *)again);
        assert(key(again, 0x6e) == kPenActionScreenshot);
        // One that macOS does not let us open.
        Device *shut = pen(0x4d80, kProMap, sizeof(kProMap));
        shut.refuses = YES;
        came(NULL, 0, NULL, (__bridge void *)shut);
        assert(!shut.scheduled && openPens.count == 3);

        // Back to nothing: everything is let go, and can be taken again.
        choose(@{});
        assert(!managers && !again.opened && !again.scheduled && !again.callback && !pro.opened && !other.opened);
        there = [@[pro] mutableCopy];
        choose(@{@"UpperButton": @"keyboard"});
        assert(managers == 1 && key(pro, 0x58) == kPenActionKeyboard);
        puts("pen buttons PASS");
    }
    return 0;
}
