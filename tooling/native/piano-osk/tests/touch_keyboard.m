// SPDX-License-Identifier: BSD-2-Clause-Patent
// TouchKeyboard.m with fingers on it. Stand-ins take the place of the HID device, the menu bar, the input method server and the
// watch on other applications' touches; its window is made and never shown, the test only notes that it would be. So nothing here types, shows or listens on this Mac.
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <InputMethodKit/InputMethodKit.h>
#import <IOKit/hid/IOHIDKeys.h>
#import <IOKit/hidsystem/IOHIDUserDevice.h>
#import <objc/runtime.h>
#include <notify.h>
#define TOUCH_KEYBOARD_APP "/Library/Input Methods/PianoTouchKeyboard.app"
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
static int skyLightLevel;
static NSUInteger skyLightWindowCount;
static int hostSLSMainConnectionID(void) { return 7; }
static uint64_t hostSLSSpaceCreate(int c, int one, int zero) { assert(c == 7 && one == 1 && zero == 0); return 42; }
static CGError hostSLSSpaceSetAbsoluteLevel(int c, uint64_t s, int level) { assert(c == 7 && s == 42); skyLightLevel = level; return kCGErrorSuccess; }
static CGError hostSLSShowSpaces(int c, CFArrayRef spaces) { assert(c == 7 && CFArrayGetCount(spaces) == 1); return kCGErrorSuccess; }
static CGError hostSLSSpaceAddWindows(int c, uint64_t s, CFArrayRef windows, int kinds) {
    assert(c == 7 && s == 42 && kinds == 7);
    NSArray<NSNumber *> *nums = (__bridge NSArray *)windows;
    skyLightWindowCount = nums.count;
    for (NSNumber *n in nums) assert(n.integerValue > 0);
    return kCGErrorSuccess;
}
static CFArrayRef hostCreateInputSources(CFDictionaryRef filter, Boolean all) {
    NSDictionary *want = (__bridge NSDictionary *)filter;
    if (want[(__bridge id)kTISPropertyBundleID]) return CFBridgingRetain(@[@"mock-touch-im"]);
    return TISCreateInputSourceList(filter, all);
}
static OSStatus hostRegisterInputSource(CFURLRef url) { (void)url; return noErr; }
static OSStatus hostEnableInputSourceWithOptions(TISInputSourceRef s, uint32_t opt) { (void)s; assert(opt == 2); return noErr; }
static OSStatus hostSelectInputSource(TISInputSourceRef s) { (void)s; return noErr; }
static void (^hostTouchMonitor)(void);
static void (^hostMouseMonitor)(NSEvent *);
static void (^hostScreenshotMonitor)(void);
static void hostWatchScreenshotKeys(void (^block)(void)) { hostScreenshotMonitor = [block copy]; }
static uint64_t hostModeState, hostSeenState;
static unsigned hostSeenPosts;
static void (^hostModeBlock)(int);
static uint32_t hostNotifyCheck(const char *name, int *token) { (void)name; *token = 1; return 0; }
static uint32_t hostNotifyDispatch(const char *name, int *token, dispatch_queue_t q, notify_handler_t block) {
    (void)name, (void)q;
    *token = 2;
    hostModeBlock = [block copy];
    return 0;
}
static uint32_t hostNotifyGetState(int token, uint64_t *state) { *state = (token == 2) ? hostModeState : hostSeenState; return 0; }
static uint32_t hostNotifySetState(int token, uint64_t state) { assert(token == 1); hostSeenState = state; return 0; }
static uint32_t hostNotifyPost(const char *name) { (void)name; ++hostSeenPosts; return 0; }
static NSArray *hostWindows;
static CFArrayRef hostCopyWindowInfo(CGWindowListOption option, CGWindowID relativeTo) {
    (void)option, (void)relativeTo;
    return CFBridgingRetain(hostWindows ?: @[]);
}

@interface NSEvent (NoMonitor)
+ (id)noMonitorWithHandler:(void (^)(void))handler;
+ (id)noMouseMonitorForMask:(NSEventMask)mask handler:(void (^)(NSEvent *))handler;
@end
@interface NSAppleEventDescriptor (NoSend)
- (NSAppleEventDescriptor *)noSendWithOptions:(NSAppleEventSendOptions)options timeout:(NSTimeInterval)timeout error:(NSError **)error;
@end

#define CGSessionCopyCurrentDictionary copySession
#define SLSMainConnectionID hostSLSMainConnectionID
#define SLSSpaceCreate hostSLSSpaceCreate
#define SLSSpaceSetAbsoluteLevel hostSLSSpaceSetAbsoluteLevel
#define SLSShowSpaces hostSLSShowSpaces
#define SLSSpaceAddWindowsAndRemoveFromSpaces hostSLSSpaceAddWindows
#define TISCreateInputSourceList hostCreateInputSources
#define TISRegisterInputSource hostRegisterInputSource
#define TISEnableInputSourceWithOptions hostEnableInputSourceWithOptions
#define TISSelectInputSource hostSelectInputSource
#define watchScreenshotKeys hostWatchScreenshotKeys
#define notify_register_check hostNotifyCheck
#define notify_register_dispatch hostNotifyDispatch
#define notify_get_state hostNotifyGetState
#define notify_set_state hostNotifySetState
#define notify_post hostNotifyPost
#define CGWindowListCopyWindowInfo hostCopyWindowInfo
#define NSStatusBar NoBar
#define IMKServer NoServer
#define NSUserDefaults NoDefaults
#define addBackgroundTouchMonitorWithHandler noMonitorWithHandler
#define addGlobalMonitorForEventsMatchingMask noMouseMonitorForMask
#define sendEventWithOptions noSendWithOptions
#define main keyboardMain
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type"  // its main is one no more
#ifndef PROGRAM
#define PROGRAM "../TouchKeyboard.m"
#endif
#import PROGRAM
#pragma clang diagnostic pop
#undef main
#undef TISCreateInputSourceList

@implementation NSEvent (NoMonitor)
+ (id)noMonitorWithHandler:(void (^)(void))handler { hostTouchMonitor = [handler copy]; return nil; }
+ (id)noMouseMonitorForMask:(NSEventMask)mask handler:(void (^)(NSEvent *))handler {
    (void)mask;
    hostMouseMonitor = [handler copy];
    return nil;
}
@end
@implementation NSAppleEventDescriptor (NoSend)
- (NSAppleEventDescriptor *)noSendWithOptions:(NSAppleEventSendOptions)options timeout:(NSTimeInterval)timeout error:(NSError **)error {
    (void)options, (void)timeout;
    if (error) *error = nil;
    return nil;
}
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
- (BOOL)isAtTop;
- (BOOL)isShown;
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
- (BOOL)isAtTop { return atTop; }
- (BOOL)isShown { return shown; }
@end

@interface FakeTextClient : NSObject <IMKTextInput>
@property NSInteger textLength;
@end
@implementation FakeTextClient
- (NSInteger)length { return self.textLength; }
- (NSArray<NSString *> *)validAttributesForMarkedText { return @[]; }
- (NSDictionary *)attributesForCharacterIndex:(NSUInteger)index lineHeightRectangle:(NSRect *)lineRect {
    (void)index;
    *lineRect = NSMakeRect(100, 600, 10, 20);
    return @{};
}
- (NSRange)selectedRange { return NSMakeRange(0, 0); }
- (void)insertText:(id)string replacementRange:(NSRange)replacementRange { (void)string, (void)replacementRange; }
- (void)setMarkedText:(id)string selectionRange:(NSRange)selectionRange replacementRange:(NSRange)replacementRange {
    (void)string, (void)selectionRange, (void)replacementRange;
}
- (NSRange)markedRange { return NSMakeRange(NSNotFound, 0); }
- (NSAttributedString *)attributedSubstringFromRange:(NSRange)range { (void)range; return nil; }
- (CGWindowLevel)windowLevel { return 0; }
- (NSRect)firstRectForCharacterRange:(NSRange)aRange actualRange:(NSRangePointer)actualRange {
    (void)aRange, (void)actualRange;
    return NSZeroRect;
}
- (NSUInteger)characterIndexForPoint:(NSPoint)aPoint { (void)aPoint; return 0; }
- (NSInteger)characterIndexForPoint:(NSPoint)point
                           tracking:(IMKLocationToOffsetMappingMode)mappingMode
                      inMarkedRange:(BOOL *)inMarkedRange {
    (void)point, (void)mappingMode;
    if (inMarkedRange) *inMarkedRange = NO;
    return 0;
}
- (NSString *)bundleIdentifier { return @"com.test.fake"; }
- (NSString *)stringFromRange:(NSRange)range actualRange:(NSRangePointer)actualRange {
    (void)range;
    if (actualRange) *actualRange = NSMakeRange(0, 0);
    return @"";
}
- (void)overrideKeyboardWithKeyboardNamed:(NSString *)keyboardUniqueName { (void)keyboardUniqueName; }
- (void)selectInputMode:(NSString *)modeIdentifier { (void)modeIdentifier; }
- (BOOL)supportsUnicode { return YES; }
- (TISInputSourceRef)bundleId { return NULL; }
- (NSString *)uniqueClientIdentifierString { return @"fake"; }
- (BOOL)supportsProperty:(TSMDocumentPropertyTag)property { (void)property; return NO; }
- (int)validEvents { return 0; }
@end

static void sendMode(enum OskMode mode) {
    static uint64_t stamp = 100;
    stamp += 4;
    hostModeState = stamp | mode;
    if (hostModeBlock) hostModeBlock(2);
}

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
static void finishSlide(Keyboard *k) {
    CAAnimation *slide = [k.board.superview.layer animationForKey:@"slide"];
    if (slide) [k animationDidStop:slide finished:YES];
}

// Clearing the local state alone would leave the last key repeating at the receiver.
static void checkRelease(Keyboard *k) {
    const TouchReport up = {0};
    assert(sent.count == 1 && sent.firstObject.length == sizeof(up) && !memcmp(sent.firstObject.bytes, &up, sizeof(up)));
    assert(idle(k) && k.handsNow->kind == TOUCH_NO_HOLD && !k.formsNow);
}

// A lock (beside a physical keyboard in OSK_MANUAL), sleep and another session, each while the window slides and a finger is on a key.
static void testAway(Keyboard *k, NSData *abc) {
    const unsigned a = keyOf(0x04), b = keyOf(0x05);
    NSNotificationCenter *workspace = NSWorkspace.sharedWorkspace.notificationCenter;
    void (^const tell)(NSNotificationName) = ^(NSNotificationName name) { [workspace postNotificationName:name object:NSWorkspace.sharedWorkspace]; };
    void (^const go[])(void) = {^{ tell(NSWorkspaceWillSleepNotification); }, ^{ tell(NSWorkspaceSessionDidResignActiveNotification); }};
    void (^const back[])(void) = {^{ tell(NSWorkspaceDidWakeNotification); }, ^{ tell(NSWorkspaceSessionDidBecomeActiveNotification); }};
    rightPanelRef = k.allWindows[1];
    for (NSPanel *p in k.allWindows) object_setClass(p, NotedPanel.class);
    sendMode(OSK_MANUAL);
    [k toggle];
    for (int way = 0; way < 2; ++way) {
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
    // In OSK_MANUAL (physical keyboard attached), locking or waking onto a locked screen drops a manually-raised keyboard immediately.
    assert(onScreen);
    [k lock];
    assert(!onScreen && !slides(k));
    [k unlock];
    [k toggle];
    assert(onScreen);
    go[0]();
    hostLocked = YES;
    back[0]();
    assert(!onScreen);
    hostLocked = NO;
    [k unlock];
    [k toggle];
    assert(onScreen);

    touch(k, @"one", a), [k.board lift:@"one" at:22];
    assert([typed(abc) isEqual:@"a"]);

    // Rotation and letGo must also release a held chord. Late lifts do nothing.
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

static void testModesFocusAndScreenshot(Keyboard *k, NSData *abc) {
    // SkyLight space level 400 (> loginwindow lock screen 300) was configured for both panels at startup.
    assert(skyLightLevel == 400 && skyLightWindowCount == 2);

    // 1. OSK_ALWAYS (login window / lock screen): rises automatically at the TOP of the screen, and confirms via OSK_SEEN_FORMAT
    //    only when panels[0] stands in front of "loginwindow".
    hostWindows = @[@{(__bridge id)kCGWindowOwnerName: @"loginwindow", (__bridge id)kCGWindowNumber: @999999},
                    @{(__bridge id)kCGWindowOwnerName: @"PianoTouchKeyboard", (__bridge id)kCGWindowNumber: @(k.window.windowNumber)}];
    hostSeenPosts = 0;
    sendMode(OSK_ALWAYS);
    assert(onScreen && k.isAtTop);
    [k tellSeen];
    assert(hostSeenPosts == 0);  // behind loginwindow: does NOT claim to be seen
    hostWindows = @[@{(__bridge id)kCGWindowOwnerName: @"PianoTouchKeyboard", (__bridge id)kCGWindowNumber: @(k.window.windowNumber)},
                    @{(__bridge id)kCGWindowOwnerName: @"loginwindow", (__bridge id)kCGWindowNumber: @999999}];
    [k tellSeen];
    assert(hostSeenPosts == 1 && hostSeenState == hostModeState);

    // 2. OSK_AUTO (desktop): a mouse click on a text field does NOT raise the keyboard, a finger tap DOES.
    sendMode(OSK_AUTO);
    assert(!k.isShown && slides(k));
    finishSlide(k);
    assert(!onScreen && !slides(k));
    NSEvent *mouseClick = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:NSZeroPoint modifierFlags:0
                                            timestamp:30 windowNumber:0 context:nil eventNumber:1 clickCount:1 pressure:1];
    assert(hostMouseMonitor != nil && hostTouchMonitor != nil);
    hostMouseMonitor(mouseClick);
    NSObject *controller = [NSObject new];
    FakeTextClient *field = [FakeTextClient new];
    field.textLength = 12;
    [k enter:controller client:field];
    pass(0.05);
    assert(!onScreen && !k.isShown);  // mouse focus entry alone kept it down
    [k leave:controller];

    hostTouchMonitor();  // finger tap before focus enters
    [k enter:controller client:field];
    pass(0.05);
    assert(onScreen && k.isShown && !k.isAtTop);
    finishSlide(k);
    assert(onScreen);  // finishing an upward slide leaves the window on screen
    [k leave:controller];
    assert(!k.isShown && slides(k));
    finishSlide(k);
    assert(!onScreen && !slides(k));
    pass(NSEvent.doubleClickInterval + 0.15);

    // 3. Power + Volume-Down screenshot keys: unlocked types Shift+Command+3 (4 reports), locked types nothing.
    assert(hostScreenshotMonitor != nil);
    [sent removeAllObjects];
    hostLocked = YES;
    hostScreenshotMonitor();
    assert(sent.count == 0);
    hostLocked = NO;
    hostScreenshotMonitor();
    assert(sent.count == 4);
    const TouchReport *r0 = sent[0].bytes, *r1 = sent[1].bytes, *r2 = sent[2].bytes, *r3 = sent[3].bytes;
    assert(r0->modifiers == 0x0a && r1->modifiers == 0x0a && (r1->keys[0x20 / 8] & (1u << (0x20 % 8))) && r2->modifiers == 0x0a && r3->modifiers == 0);
    [sent removeAllObjects];
    (void)abc;

    // Leave the keyboard raised in OSK_MANUAL for testSplit.
    sendMode(OSK_MANUAL);
    [k toggle];
    assert(onScreen);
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
        testModesFocusAndScreenshot(k, abc);
        testSplit(k, abc);
        puts("touch keyboard PASS");
    }
    return 0;
}
