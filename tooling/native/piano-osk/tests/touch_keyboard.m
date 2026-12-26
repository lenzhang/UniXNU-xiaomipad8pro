// SPDX-License-Identifier: BSD-2-Clause-Patent
// TouchKeyboard.m with fingers on it. Stand-ins take the place of the HID device, the menu bar, the input method server and the
// watch on other applications' touches; its window is made and never shown. So nothing here types, shows or listens on this Mac.
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <InputMethodKit/InputMethodKit.h>
#import <IOKit/hid/IOHIDKeys.h>
#import <IOKit/hidsystem/IOHIDUserDevice.h>
#undef assert
#define assert(e) ((e) ? (void)0 : (fprintf(stderr, "touch_keyboard.m:%d: %s\n", __LINE__, #e), exit(1)))

static NSMutableArray<NSData *> *sent;
static int device;
static IOHIDUserDeviceRef makeDevice(void) { return (IOHIDUserDeviceRef)&device; }
static IOReturn takeReport(const uint8_t *report, CFIndex length) {
    [sent addObject:[NSData dataWithBytes:report length:(NSUInteger)length]];
    return kIOReturnSuccess;
}
#define IOHIDUserDeviceCreateWithProperties(allocator, properties, options) ((void)(properties), makeDevice())
#define IOHIDUserDeviceRegisterSetReportBlock(d, ...) ((void)(d), (void)(__VA_ARGS__))
#define IOHIDUserDeviceSetDispatchQueue(d, queue) ((void)(d), (void)(queue))
#define IOHIDUserDeviceActivate(d) ((void)(d))
#define IOHIDUserDeviceHandleReportWithTimeStamp(d, time, report, length) ((void)(d), (void)(time), takeReport(report, length))

@interface NoBar : NSObject
+ (instancetype)systemStatusBar;
- (NSStatusItem *)statusItemWithLength:(CGFloat)length;
@end
@implementation NoBar
+ (instancetype)systemStatusBar { return [self new]; }
- (NSStatusItem *)statusItemWithLength:(CGFloat)length { (void)length; return nil; }
@end
@interface NoServer : NSObject
- (instancetype)initWithName:(NSString *)name bundleIdentifier:(NSString *)identifier;
@end
@implementation NoServer
- (instancetype)initWithName:(NSString *)name bundleIdentifier:(NSString *)identifier { (void)name, (void)identifier; return [self init]; }
@end
#define NSStatusBar NoBar
#define IMKServer NoServer
#define addBackgroundTouchMonitorWithHandler noMonitorWithHandler
#define main keyboardMain
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type"  // its main is one no more
#import "../TouchKeyboard.m"
#pragma clang diagnostic pop
#undef main

@implementation NSEvent (NoMonitor)
+ (id)noMonitorWithHandler:(void (^)(void))handler { (void)handler; return nil; }
@end

@interface Keyboard (Test)
- (void)useLayout:(NSData *)now composes:(BOOL)does;
- (TouchHands *)handsNow;
- (NSArray<NSString *> *)formsNow;
- (NSPanel *)window;
@end
@implementation Keyboard (Test)
- (void)useLayout:(NSData *)now composes:(BOOL)does { layout = now, composes = does, strokes = nil; [self relabel]; }
- (TouchHands *)handsNow { return &hands; }
- (NSArray<NSString *> *)formsNow { return forms; }
- (NSPanel *)window { return panel; }
@end

static unsigned keyOf(unsigned usage) {
    unsigned key = 0;
    while (kTouchKeys[key].usage != usage) ++key;
    return key;
}

static void pass(NSTimeInterval seconds) { [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:seconds]]; }

// The text the reports since the last call give on the layout; < for delete, arrows as ( and ).
static NSString *typed(NSData *layout) {
    static TouchReport last;
    static UInt32 dead;
    NSMutableString *text = [NSMutableString new];
    for (NSData *one in sent) {
        const TouchReport *r = one.bytes;
        for (unsigned key = 0; key < kTouchKeyCount; ++key) {
            const uint8_t usage = kTouchKeys[key].usage;
            if (usage >= 88 || !(r->keys[usage / 8] >> usage % 8 & 1) || last.keys[usage / 8] >> usage % 8 & 1) continue;
            if (usage == kTouchSpace) [text appendString:@" "];
            else if (kTouchKeys[key].mac == kTouchNoCode) [text appendString:usage == kTouchDelete ? @"<" : usage == kTouchLeft ? @"(" : @")"];
            else [text appendString:touchText(layout, key, (r->modifiers & 0x22 ? shiftKey : 0) | (r->modifiers & 0x44 ? optionKey : 0), &dead)];
        }
        last = *r;
    }
    [sent removeAllObjects];
    return text;
}

int main(void) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        NSApp.activationPolicy = NSApplicationActivationPolicyProhibited;
        sent = [NSMutableArray new];
        NSArray *all = CFBridgingRelease(TISCreateInputSourceList((__bridge CFDictionaryRef)@{(__bridge id)kTISPropertyInputSourceID: @"com.apple.keylayout.ABC"}, true));
        NSData *abc = (__bridge NSData *)TISGetInputSourceProperty((__bridge TISInputSourceRef)all[0], kTISPropertyUnicodeKeyLayoutData);
        Keyboard *k = keyboard = [Keyboard new];
        [k useLayout:abc composes:NO];
        [k.window setFrame:NSMakeRect(0, 0, 1600, 427) display:NO];
        const NSTimeInterval hold = holdDelay() + 0.1;
        assert(holdDelay() < NSEvent.keyRepeatDelay || NSEvent.keyRepeatDelay < 0.19);
        const unsigned e = keyOf(0x08), a = keyOf(0x04), b = keyOf(0x05), shift = keyOf(0xe1), space = keyOf(kTouchSpace);

        [k press:a point:NSZeroPoint at:1], [k lift:a at:1.05];
        [k press:space point:NSZeroPoint at:1.1], [k press:b point:NSZeroPoint at:1.15], [k lift:space at:1.2], [k lift:b at:1.25];
        assert([typed(abc) isEqual:@"a b"]);
        pass(hold);
        assert(k.handsNow->kind == TOUCH_NO_HOLD && !sent.count);

        // Shift tapped, then an E held: its forms are capitals. The finger goes to the third.
        [k press:shift point:NSZeroPoint at:2], [k lift:shift at:2.05], [k press:e point:NSZeroPoint at:2.1];
        pass(hold);
        assert([k.formsNow isEqual:(@[@"E", @"È", @"É", @"Ê", @"Ë"])]);
        const TouchRect third = touch_form_rect(e, 2, 5, 1600, 427);
        [k move:e point:NSMakePoint(third.x + 5, third.y + 5)], [k lift:e at:3];
        assert([typed(abc) isEqual:@"E<É"] && !k.formsNow && k.handsNow->kind == TOUCH_NO_HOLD);
        // A letter without forms stays down, to repeat.
        [k press:b point:NSZeroPoint at:4];
        pass(hold);
        assert(k.handsNow->state.now.keys[0] && !k.formsNow);
        [k lift:b at:5];
        assert([typed(abc) isEqual:@"b"]);
        // With Pinyin a held e is the input method's.
        [k useLayout:abc composes:YES];
        [k press:e point:NSZeroPoint at:6];
        pass(hold);
        assert(!k.formsNow && k.handsNow->state.fingers[e]);
        [k lift:e at:7];
        assert([typed(abc) isEqual:@"e"]);
        // The space bar held: the cursor, two to the left, and no space.
        [k press:space point:NSMakePoint(800, 400) at:8];
        pass(hold);
        [k move:space point:NSMakePoint(800 - 427.0 / 5 / 7 * 2.5, 400)], [k lift:space at:9];
        assert([typed(abc) isEqual:@"(("]);
        // Sleep, a lock or a change of session while a key is held: it lifts, and the wait does nothing more.
        [k useLayout:abc composes:NO];
        [k press:e point:NSZeroPoint at:10], [k letGo];
        pass(hold);
        assert([typed(abc) isEqual:@"e"] && !k.formsNow && !memcmp(&k.handsNow->state.now, &(TouchReport){0}, sizeof(TouchReport)));
        [k lift:e at:11];
        assert(!sent.count && !k.window.visible);
        puts("touch keyboard PASS");
    }
    return 0;
}
