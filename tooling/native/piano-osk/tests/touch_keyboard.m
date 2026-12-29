// SPDX-License-Identifier: BSD-2-Clause-Patent
// TouchKeyboard.m with fingers on it. Stand-ins take the place of the HID device, the menu bar, the input method server and the
// watch on other applications' touches; its window is made and never shown, the test only notes that it would be. So nothing here types, shows or listens on this Mac.
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <InputMethodKit/InputMethodKit.h>
#import <IOKit/hid/IOHIDKeys.h>
#import <IOKit/hidsystem/IOHIDUserDevice.h>
#import <objc/runtime.h>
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
static NSMutableDictionary<NSString *, NSNumber *> *hostDefaults;
@interface NoDefaults : NSObject
+ (instancetype)standardUserDefaults;
- (BOOL)boolForKey:(NSString *)key;
- (void)setBool:(BOOL)value forKey:(NSString *)key;
@end
@implementation NoDefaults
+ (instancetype)standardUserDefaults { return [self new]; }
- (BOOL)boolForKey:(NSString *)key { return [hostDefaults[key] boolValue]; }
- (void)setBool:(BOOL)value forKey:(NSString *)key {
    if (!hostDefaults) hostDefaults = [NSMutableDictionary new];
    hostDefaults[key] = @(value);
}
@end
static BOOL hostLocked;
static CFDictionaryRef copySession(void) { return CFBridgingRetain(@{@"CGSSessionScreenIsLocked": @(hostLocked)}); }
#define CGSessionCopyCurrentDictionary copySession
#define NSStatusBar NoBar
#define IMKServer NoServer
#define NSUserDefaults NoDefaults
#define addBackgroundTouchMonitorWithHandler noMonitorWithHandler
#define main keyboardMain
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type"  // its main is one no more
#ifndef PROGRAM
#define PROGRAM "../TouchKeyboard.m"
#endif
#import PROGRAM
#pragma clang diagnostic pop
#undef main

@implementation NSEvent (NoMonitor)
+ (id)noMonitorWithHandler:(void (^)(void))handler { (void)handler; return nil; }
@end

static BOOL onScreen, rightOnScreen;
static NSPanel *rightPanelRef;
@interface NotedPanel : NSPanel
@end
@implementation NotedPanel
- (void)orderFrontRegardless {
    if (self == rightPanelRef) rightOnScreen = YES;
    else onScreen = YES;
}
- (void)orderOut:(id)sender {
    (void)sender;
    if (self == rightPanelRef) rightOnScreen = NO;
    else onScreen = NO;
}
- (void)setFrame:(NSRect)frame display:(BOOL)display { (void)display; [super setFrame:frame display:NO]; }
@end

@interface TouchBoard (Test)
- (void)press:(id<NSCopying>)finger point:(NSPoint)p at:(NSTimeInterval)time;
- (void)lift:(id<NSCopying>)finger at:(NSTimeInterval)time;
@end

@interface Keyboard (Test)
- (void)useLayout:(NSData *)now composes:(BOOL)does;
- (TouchHands *)handsNow;
- (NSArray<NSString *> *)formsNow;
- (NSPanel *)window;
- (NSArray<NSPanel *> *)allWindows;
- (TouchBoard *)board;
- (NSArray<TouchBoard *> *)allBoards;
- (BOOL)isSplit;
@end
@implementation Keyboard (Test)
- (void)useLayout:(NSData *)now composes:(BOOL)does { layout = now, composes = does, strokes = nil; [self relabel]; }
- (TouchHands *)handsNow { return &hands; }
- (NSArray<NSString *> *)formsNow { return forms; }
- (NSPanel *)window { return panels[0]; }
- (NSArray<NSPanel *> *)allWindows { return panels; }
- (TouchBoard *)board { return boards[0]; }
- (NSArray<TouchBoard *> *)allBoards { return boards; }
- (BOOL)isSplit { return split; }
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

// A finger on a board, where the key is.
static void touchOn(TouchBoard *board, NSString *finger, unsigned key) {
    const NSSize size = board.bounds.size;
    const TouchRect r = touch_rect(key, board.part, (float)size.width, (float)size.height);
    assert(r.w > 0);
    [board press:finger point:NSMakePoint(r.x + r.w / 2, r.y + r.h / 2) at:20];
}
static void touch(Keyboard *k, NSString *finger, unsigned key) { touchOn(k.board, finger, key); }
static BOOL idle(Keyboard *k) { return !memcmp(&k.handsNow->state.now, &(TouchReport){0}, sizeof(TouchReport)); }
static BOOL slides(Keyboard *k) { return [k.board.superview.layer animationForKey:@"slide"] != nil; }

// Clearing the local state alone would leave the last key repeating at the receiver.
static void checkRelease(Keyboard *k) {
    const TouchReport up = {0};
    assert(sent.count == 1 && sent.firstObject.length == sizeof(up) && !memcmp(sent.firstObject.bytes, &up, sizeof(up)));
    assert(idle(k) && k.handsNow->kind == TOUCH_NO_HOLD && !k.formsNow);
}

// A lock, sleep and another session, each while the window slides and a finger is on a key.
static void testAway(Keyboard *k, NSData *abc) {
    const unsigned a = keyOf(0x04), b = keyOf(0x05);
    NSNotificationCenter *workspace = NSWorkspace.sharedWorkspace.notificationCenter;
    void (^const tell)(NSNotificationName) = ^(NSNotificationName name) { [workspace postNotificationName:name object:NSWorkspace.sharedWorkspace]; };
    void (^const go[])(void) = {^{ [k lock]; }, ^{ tell(NSWorkspaceWillSleepNotification); }, ^{ tell(NSWorkspaceSessionDidResignActiveNotification); }};
    void (^const back[])(void) = {^{ [k unlock]; }, ^{ tell(NSWorkspaceDidWakeNotification); }, ^{ tell(NSWorkspaceSessionDidBecomeActiveNotification); }};
    rightPanelRef = k.allWindows[1];
    for (NSPanel *p in k.allWindows) object_setClass(p, NotedPanel.class);
    [k toggle];
    for (int way = 0; way < 3; ++way) {
        for (int down = 0; down < 2; ++down) {
            assert(onScreen && slides(k));
            pass(0.05);
            touch(k, @"one", a);
            assert([typed(abc) isEqual:@"a"]);
            if (down) [k toggle], assert(onScreen);  // on its way down it is still there
            go[way]();
            checkRelease(k);
            assert(![typed(abc) length]);
            touch(k, @"two", b), [k.board lift:@"two" at:20.05], [k.board lift:@"one" at:20.1];
            assert(!sent.count);
            assert(!onScreen && !slides(k));
            pass(kSlide + 0.1);
            assert(!sent.count && !onScreen);
            touch(k, @"three", b);
            back[way]();
            [k.board lift:@"three" at:20.2];
            assert(!sent.count && onScreen == !down);  // the user's own choice stays
            if (down) [k toggle];
        }
    }
    // Asleep, locked and awake again, the word of the lock before the waking or after it: up with the unlock.
    for (int late = 0; late < 2; ++late) {
        assert(onScreen);
        go[1]();
        if (!late) go[0]();
        hostLocked = late;
        back[1]();
        assert(!onScreen);
        touch(k, @"one", a), [k.board lift:@"one" at:21];
        assert(!sent.count);
        if (late) go[0]();
        hostLocked = NO;
        back[0]();
        assert(onScreen);
    }
    touch(k, @"one", a), [k.board lift:@"one" at:22];
    assert([typed(abc) isEqual:@"a"]);

    // Rotation and the daemon ending the app on lock must also release a held chord. Late lifts do nothing.
    void (^const interrupt[])(void) = {^{ [k screenChanged]; }, ^{ [k letGo]; }};
    for (int i = 0; i < 2; ++i) {
        touch(k, @"shift", keyOf(0xe1)), touch(k, @"letter", a);
        assert([typed(abc) isEqual:@"A"]);
        interrupt[i]();
        checkRelease(k);
        assert(![typed(abc) length]);
        [k.board lift:@"letter" at:22], [k.board lift:@"shift" at:22];
        assert(!sent.count);
    }
}

static void testSplit(Keyboard *k, NSData *abc) {
    const unsigned hide = keyOf(kTouchHide), a = keyOf(0x04), n = keyOf(0x11), space = keyOf(kTouchSpace);
    assert(onScreen && !rightOnScreen && !k.isSplit && k.allBoards[0].part == kTouchWhole);
    // Holding the hide key splits the keyboard into two halves and remembers the preference.
    touchOn(k.allBoards[0], @"thumb", hide);
    [k.allBoards[0] lift:@"thumb" at:20 + NSEvent.doubleClickInterval + 0.1];
    assert(k.isSplit && [hostDefaults[@"split"] boolValue]);
    if (NSScreen.screens.firstObject.frame.size.width > NSScreen.screens.firstObject.frame.size.height) {
        assert(onScreen && rightOnScreen);
        assert(k.allBoards[0].part == kTouchLeftHalf && k.allBoards[1].part == kTouchRightHalf);
        assert(NSMaxX(k.allWindows[0].frame) < NSMinX(k.allWindows[1].frame));
        touchOn(k.allBoards[0], @"left", a), [k.allBoards[0] lift:@"left" at:20.05];
        touchOn(k.allBoards[1], @"right", n), [k.allBoards[1] lift:@"right" at:20.05];
        touchOn(k.allBoards[1], @"space", space), [k.allBoards[1] lift:@"space" at:20.05];
        assert([typed(abc) isEqual:@"an "]);
        // Holding the hide key on the right half joins the keyboard back into one window.
        touchOn(k.allBoards[1], @"thumb", hide);
        [k.allBoards[1] lift:@"thumb" at:20 + NSEvent.doubleClickInterval + 0.1];
        assert(!k.isSplit && ![hostDefaults[@"split"] boolValue]);
        assert(onScreen && !rightOnScreen && k.allBoards[0].part == kTouchWhole);
    }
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

        [k press:a on:k.board point:NSZeroPoint at:1], [k lift:a at:1.05];
        [k press:space on:k.board point:NSZeroPoint at:1.1], [k press:b on:k.board point:NSZeroPoint at:1.15], [k lift:space at:1.2], [k lift:b at:1.25];
        assert([typed(abc) isEqual:@"a b"]);
        pass(hold);
        assert(k.handsNow->kind == TOUCH_NO_HOLD && !sent.count);

        // Shift tapped, then an E held: its forms are capitals. The finger goes to the third.
        [k press:shift on:k.board point:NSZeroPoint at:2], [k lift:shift at:2.05], [k press:e on:k.board point:NSZeroPoint at:2.1];
        pass(hold);
        assert([k.formsNow isEqual:(@[@"E", @"È", @"É", @"Ê", @"Ë"])]);
        const TouchRect third = touch_form_rect(e, 2, 5, kTouchWhole, 1600, 427);
        [k move:e on:k.board point:NSMakePoint(third.x + 5, third.y + 5)], [k lift:e at:3];
        assert([typed(abc) isEqual:@"E<É"] && !k.formsNow && k.handsNow->kind == TOUCH_NO_HOLD);
        // A letter without forms stays down, to repeat.
        [k press:b on:k.board point:NSZeroPoint at:4];
        pass(hold);
        assert(k.handsNow->state.now.keys[0] && !k.formsNow);
        [k lift:b at:5];
        assert([typed(abc) isEqual:@"b"]);
        // With Pinyin a held e is the input method's.
        [k useLayout:abc composes:YES];
        [k press:e on:k.board point:NSZeroPoint at:6];
        pass(hold);
        assert(!k.formsNow && k.handsNow->state.fingers[e]);
        [k lift:e at:7];
        assert([typed(abc) isEqual:@"e"]);
        // The space bar held: the cursor, two to the left, and no space.
        [k press:space on:k.board point:NSMakePoint(800, 400) at:8];
        pass(hold);
        [k move:space on:k.board point:NSMakePoint(800 - 427.0 / 5 / 7 * 2.5, 400)], [k lift:space at:9];
        assert([typed(abc) isEqual:@"(("]);
        // Sleep, a lock or a change of session while a key is held: it lifts, and the wait does nothing more.
        [k useLayout:abc composes:NO];
        [k press:e on:k.board point:NSZeroPoint at:10], [k letGo];
        pass(hold);
        assert([typed(abc) isEqual:@"e"] && !k.formsNow && !memcmp(&k.handsNow->state.now, &(TouchReport){0}, sizeof(TouchReport)));
        [k lift:e at:11];
        assert(!sent.count && !k.window.visible);
        testAway(k, abc);
        testSplit(k, abc);
        puts("touch keyboard PASS");
    }
    return 0;
}
