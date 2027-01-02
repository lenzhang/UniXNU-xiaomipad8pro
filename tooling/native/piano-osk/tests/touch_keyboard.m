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
#include "PenButtons.h"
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

@interface NoItem : NSObject
@property CGFloat length;
@property(readonly) NSStatusBarButton *button;
@end
@implementation NoItem
- (NSStatusBarButton *)button { return nil; }
@end
static NoItem *barItem;  // the one made last
@interface NoBar : NSObject
+ (instancetype)systemStatusBar;
- (NSStatusItem *)statusItemWithLength:(CGFloat)length;
@end
@implementation NoBar
+ (instancetype)systemStatusBar { return [self new]; }
- (NSStatusItem *)statusItemWithLength:(CGFloat)length {
    barItem = [NoItem new];
    barItem.length = length;
    return (NSStatusItem *)barItem;
}
@end
@interface NoServer : NSObject
- (instancetype)initWithName:(NSString *)name bundleIdentifier:(NSString *)identifier;
@end
@implementation NoServer
- (instancetype)initWithName:(NSString *)name bundleIdentifier:(NSString *)identifier { (void)name, (void)identifier; return [self init]; }
@end
static NSMutableDictionary<NSString *, id> *hostDefaults;
static NSMutableDictionary<NSString *, NSMutableDictionary<NSString *, id> *> *hostCfPrefs;
static void hostCFPrefsSet(CFStringRef key, CFPropertyListRef value, CFStringRef appID) {
    if (!key || !appID) return;
    if (!hostCfPrefs) hostCfPrefs = [NSMutableDictionary new];
    NSString *dom = (__bridge NSString *)appID;
    if (!hostCfPrefs[dom]) hostCfPrefs[dom] = [NSMutableDictionary new];
    if (value) hostCfPrefs[dom][(__bridge NSString *)key] = (__bridge id)value;
    else [hostCfPrefs[dom] removeObjectForKey:(__bridge NSString *)key];
}
static CFPropertyListRef hostCFPrefsCopy(CFStringRef key, CFStringRef appID) {
    if (!key || !appID) return NULL;
    id val = hostCfPrefs[(__bridge NSString *)appID][(__bridge NSString *)key];
    return val ? CFBridgingRetain(val) : NULL;
}
static Boolean hostCFPrefsGetBool(CFStringRef key, CFStringRef appID, Boolean *exists) {
    id val = (key && appID) ? hostCfPrefs[(__bridge NSString *)appID][(__bridge NSString *)key] : nil;
    if ([val isKindOfClass:NSNumber.class]) {
        if (exists) *exists = true;
        return [(NSNumber *)val boolValue] ? true : false;
    }
    if (exists) *exists = false;
    return false;
}
static Boolean hostCFPrefsSync(CFStringRef appID) { (void)appID; return true; }
@interface NoDefaults : NSObject
+ (instancetype)standardUserDefaults;
- (BOOL)boolForKey:(NSString *)key;
- (void)setBool:(BOOL)value forKey:(NSString *)key;
- (NSString *)stringForKey:(NSString *)key;
- (void)setObject:(id)value forKey:(NSString *)key;
@end
@implementation NoDefaults
+ (instancetype)standardUserDefaults { return [self new]; }
- (BOOL)boolForKey:(NSString *)key { return [hostDefaults[key] boolValue]; }
- (NSString *)stringForKey:(NSString *)key { return hostDefaults[key]; }
- (void)setBool:(BOOL)value forKey:(NSString *)key { [self setObject:@(value) forKey:key]; }
- (void)setObject:(id)value forKey:(NSString *)key {
    if (!hostDefaults) hostDefaults = [NSMutableDictionary new];
    hostDefaults[key] = value;
}
@end
static BOOL hostLocked;
static CFDictionaryRef copySession(void) { return CFBridgingRetain(@{@"CGSSessionScreenIsLocked": @(hostLocked)}); }
static uid_t hostUser = 501;
static uid_t hostGetuid(void) { return hostUser; }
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
static unsigned emptyEvents;  // what the front application was sent to make it look for its text
static void (^hostMouseMonitor)(NSEvent *);
static void (^hostScreenshotMonitor)(void);
static void hostWatchScreenshotKeys(void (^block)(void)) { hostScreenshotMonitor = [block copy]; }
static void (^hostPenButtons)(PenAction);
static void hostWatchPenButtons(void (^block)(PenAction)) { hostPenButtons = [block copy]; }
static uint64_t hostModeState, hostUserModeState, hostSetModeState, hostPageState;
static void (^hostModeBlock)(int);
static void (^hostPageBlock)(int);
static void (^hostUserModeBlock)(int);
static void (^hostSetModeBlock)(int);
static uint32_t hostNotifyDispatch(const char *name, int *token, dispatch_queue_t q, notify_handler_t block) {
    (void)q;
    if (name && strcmp(name, "com.unixnu.piano-osk.mode") == 0) {
        *token = 3;
        hostUserModeBlock = [block copy];
        return 0;
    }
    if (name && strcmp(name, "com.piano.osk.setMode") == 0) {
        *token = 4;
        hostSetModeBlock = [block copy];
        return 0;
    }
    if (name && strcmp(name, "user.uid.0.com.unixnu.piano.unlock.page") == 0) {
        *token = 5;
        hostPageBlock = [block copy];
        return 0;
    }
    *token = 2;
    hostModeBlock = [block copy];
    return 0;
}
static uint32_t hostNotifyGetState(int token, uint64_t *state) {
    *state = (token == 2) ? hostModeState : token == 3 ? hostUserModeState : token == 5 ? hostPageState : hostSetModeState;
    return 0;
}
static CFArrayRef hostCopyWindowInfo(CGWindowListOption option, CGWindowID relativeTo) {
    (void)option, (void)relativeTo;
    return CFBridgingRetain(@[]);
}

// The element in the focus of the program in front, as accessibility tells it; empty: it tells nothing.
static CGRect hostFocused;
static unsigned hostFocusAsked;
static AXUIElementRef hostAXApplication(pid_t pid) { (void)pid; return AXUIElementCreateSystemWide(); }
static AXError hostAXTimeout(AXUIElementRef of, float seconds) { (void)of; assert(seconds > 0 && seconds < 0.2f); return kAXErrorSuccess; }
static AXError hostAXCopy(AXUIElementRef of, CFStringRef name, CFTypeRef *value) {
    (void)of;
    ++hostFocusAsked;
    if (CGRectIsEmpty(hostFocused)) return kAXErrorCannotComplete;
    if (CFEqual(name, kAXFocusedUIElementAttribute)) *value = AXUIElementCreateSystemWide();
    else if (CFEqual(name, kAXPositionAttribute)) *value = AXValueCreate(kAXValueTypeCGPoint, &hostFocused.origin);
    else if (CFEqual(name, kAXSizeAttribute)) *value = AXValueCreate(kAXValueTypeCGSize, &hostFocused.size);
    else assert(!"another attribute");
    return kAXErrorSuccess;
}

@interface NSEvent (NoMonitor)
+ (id)noMonitorWithHandler:(void (^)(void))handler;
+ (id)noMouseMonitorForMask:(NSEventMask)mask handler:(void (^)(NSEvent *))handler;
@end
@interface NSAppleEventDescriptor (NoSend)
- (NSAppleEventDescriptor *)noSendWithOptions:(NSAppleEventSendOptions)options timeout:(NSTimeInterval)timeout error:(NSError **)error;
@end

#define CGSessionCopyCurrentDictionary copySession
#define getuid hostGetuid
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
#define watchPenButtons hostWatchPenButtons
#define notify_register_dispatch hostNotifyDispatch
#define notify_get_state hostNotifyGetState
#define CFPreferencesSetAppValue hostCFPrefsSet
#define CFPreferencesCopyAppValue hostCFPrefsCopy
#define CFPreferencesGetAppBooleanValue hostCFPrefsGetBool
#define CFPreferencesAppSynchronize hostCFPrefsSync
#define CGWindowListCopyWindowInfo hostCopyWindowInfo
#define AXUIElementCreateApplication hostAXApplication
#define AXUIElementSetMessagingTimeout hostAXTimeout
#define AXUIElementCopyAttributeValue hostAXCopy
#define NSStatusBar NoBar
#define IMKServer NoServer
#define NSUserDefaults NoDefaults
#define addBackgroundTouchMonitorWithHandler noMonitorWithHandler
#define addGlobalMonitorForEventsMatchingMask noMouseMonitorForMask
#define sendEventWithOptions noSendWithOptions
#define main keyboardMain
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type"  // its main is one no more
bool piano_island_host_shown;   // macOS's Dynamic Island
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
    ++emptyEvents;
    if (error) *error = nil;
    return nil;
}
@end

static BOOL onScreen, rightOnScreen;
static NSPanel *rightPanelRef;
static unsigned placed, rightPlaced;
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
- (void)setFrame:(NSRect)frame display:(BOOL)display {
    (void)display;
    if (self == rightPanelRef) ++rightPlaced;
    else ++placed;
    [super setFrame:frame display:NO];
}
@end

@interface TouchBoard (Test)
- (void)press:(id<NSCopying>)finger point:(NSPoint)p at:(NSTimeInterval)time;
- (void)move:(id<NSCopying>)finger point:(NSPoint)p;
- (void)lift:(id<NSCopying>)finger at:(NSTimeInterval)time;
- (void)beginTouch:(id<NSCopying>)finger point:(NSPoint)p at:(NSTimeInterval)time;
- (void)moveTouch:(id<NSCopying>)finger point:(NSPoint)p;
- (void)endTouch:(id<NSCopying>)finger point:(NSPoint)p at:(NSTimeInterval)time;
- (void)touches:(NSEvent *)event;
- (NSPoint)screenPointOfTopLeft:(NSPoint)p;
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
- (BOOL)isFloating;
- (BOOL)isAtTop;
- (void)setTestCaret:(NSRect)rect;
- (BOOL)isShown;
- (PianoQuickPill *)quickPillNow;
- (PianoTouchAssist *)touchAssistNow;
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
- (BOOL)isFloating { return floating; }
- (BOOL)isAtTop { return atTop; }
- (void)setTestCaret:(NSRect)rect { caret = rect; [self settleAfter:0]; }
- (BOOL)isShown { return shown; }
- (PianoQuickPill *)quickPillNow { return quickPill; }
- (PianoTouchAssist *)touchAssistNow { return touchAssist; }
@end

@interface TestScreen : NSObject
@property NSRect frame, visibleFrame;
@end
@implementation TestScreen
@end
static TestScreen *startScreen;  // of a keyboard that has none of its own yet
@interface TestKeyboard : Keyboard
@property(strong) TestScreen *testScreen;
@property BOOL ownLayout;   // the layout of the test stays when this computer's input source changes meanwhile
@end
@interface Keyboard (InputSource)
- (void)sourceChanged;
@end
@implementation TestKeyboard
- (void)sourceChanged { if (!self.ownLayout) [super sourceChanged]; }
- (NSScreen *)builtinScreen { return (NSScreen *)(self.testScreen ?: startScreen) ?: [super builtinScreen]; }
@end

@interface FakeTextClient : NSObject <IMKTextInput>
@property NSInteger textLength;
@property NSRect textAt;
@property NSRange selection;
@property unsigned asked;  // for its text, its caret or its selection
@end
@implementation FakeTextClient
- (instancetype)init {
    self = [super init];
    _textAt = NSMakeRect(100, 600, 10, 20);
    return self;
}
- (NSInteger)length { ++_asked; return self.textLength; }
- (NSArray<NSString *> *)validAttributesForMarkedText { return @[]; }
- (NSDictionary *)attributesForCharacterIndex:(NSUInteger)index lineHeightRectangle:(NSRect *)lineRect {
    (void)index;
    ++_asked;
    *lineRect = self.textAt;
    return @{};
}
- (NSRange)selectedRange { ++_asked; return self.selection; }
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

@interface FakeController : NSObject
@property(strong) FakeTextClient *client;
@end
@implementation FakeController
+ (instancetype)of:(FakeTextClient *)client {
    FakeController *c = [self new];
    c.client = client;
    return c;
}
@end

static void sendMode(enum OskMode mode) {
    static uint64_t stamp = 0;
    stamp += OSK_MODE_BITS + 1;
    hostModeState = stamp | mode;
    if (hostModeBlock) hostModeBlock(2);
}

static unsigned keyOf(unsigned usage) {
    unsigned key = 0;
    while (kTouchKeys[key].usage != usage) ++key;
    return key;
}

static void pass(NSTimeInterval seconds) { [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:seconds]]; }
// Until the slide has taken the window away: a computer may hold back the timers of background work by more than the slide takes.
static void passSlide(void) { for (int i = 0; onScreen && i < 100; ++i) pass(0.05); }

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

// A lock (beside a physical keyboard in OSK_HARDWARE), sleep and another session, each while the window slides and a finger is on a key.
static void testAway(Keyboard *k, NSData *abc) {
    const unsigned a = keyOf(0x04), b = keyOf(0x05);
    NSNotificationCenter *workspace = NSWorkspace.sharedWorkspace.notificationCenter;
    void (^const tell)(NSNotificationName) = ^(NSNotificationName name) { [workspace postNotificationName:name object:NSWorkspace.sharedWorkspace]; };
    void (^const go[])(void) = {^{ tell(NSWorkspaceWillSleepNotification); }, ^{ tell(NSWorkspaceSessionDidResignActiveNotification); }};
    void (^const back[])(void) = {^{ tell(NSWorkspaceDidWakeNotification); }, ^{ tell(NSWorkspaceSessionDidBecomeActiveNotification); }};
    rightPanelRef = k.allWindows[1];
    for (NSPanel *p in k.allWindows) object_setClass(p, NotedPanel.class);
    sendMode(OSK_HARDWARE);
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
    // In OSK_HARDWARE (physical keyboard attached), locking or waking onto a locked screen drops a manually-raised keyboard immediately.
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

    // 1. OSK_ALWAYS (login window / lock screen): rises automatically at the TOP of the screen. On the page for the PIN it goes.
    sendMode(OSK_ALWAYS);
    assert(onScreen && k.isAtTop);
    sendMode(OSK_MANUAL);
    passSlide();
    assert(!onScreen);
    sendMode(OSK_ALWAYS);
    assert(onScreen && k.isAtTop);

    // 1b. OSK_FINGER (locked beside an external keyboard): down until a finger touches the screen, not for a mouse.
    sendMode(OSK_FINGER);
    passSlide();
    assert(!onScreen);
    hostMouseMonitor([NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:NSZeroPoint modifierFlags:0
                                       timestamp:29 windowNumber:0 context:nil eventNumber:1 clickCount:1 pressure:1]);
    pass(0.05);
    assert(!onScreen);
    hostTouchMonitor();
    pass(0.05);
    assert(onScreen && k.isAtTop);

    // 2. OSK_AUTO (desktop): a mouse click on a text field does NOT raise the keyboard, a finger tap DOES.
    sendMode(OSK_AUTO);
    assert(!k.isShown && slides(k));
    finishSlide(k);
    assert(!onScreen && !slides(k));
    NSEvent *mouseClick = [NSEvent mouseEventWithType:NSEventTypeLeftMouseDown location:NSZeroPoint modifierFlags:0
                                            timestamp:30 windowNumber:0 context:nil eventNumber:1 clickCount:1 pressure:1];
    assert(hostMouseMonitor != nil && hostTouchMonitor != nil);
    hostMouseMonitor(mouseClick);
    FakeTextClient *field = [FakeTextClient new];
    FakeController *controller = [FakeController of:field];
    field.textLength = 12;
    [k enter:controller client:field];
    pass(0.05);
    assert(!onScreen && !k.isShown);  // mouse focus entry alone kept it down
    [k leave:controller];

    // Beside a physical keyboard the user raises it, some time after the focus came. Where the text is then is what counts: a view
    // that has no window yet when the focus comes says the screen's lower left corner.
    field.textAt = NSMakeRect(0, 0, 1, 14);
    [k enter:controller client:field];
    pass(0.05);
    assert(!k.isShown);
    field.textAt = NSMakeRect(100, 600, 1, 20);
    [k toggle];
    assert(k.isShown && !k.isAtTop);
    [k toggle];
    finishSlide(k);
    field.textAt = NSMakeRect(100, 40, 1, 20);
    [k toggle];
    assert(k.isShown && k.isAtTop);
    [k toggle];
    finishSlide(k);
    field.textAt = NSMakeRect(100, 600, 1, 20);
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

    // The pen's buttons: undo, macOS's screenshot tool, the keyboard. Behind the lock screen nothing.
    const struct { PenAction action; uint8_t modifiers, usage; } keys[] = {{kPenActionUndo, 0x08, 0x1d}, {kPenActionScreenshot, 0x0a, 0x22}};
    const BOOL up = k.isShown;
    hostLocked = YES;
    for (unsigned action = 0; action < kPenActionCount; ++action) hostPenButtons(action);
    assert(!sent.count && k.isShown == up);
    hostLocked = NO;
    for (int i = 0; i < 2; ++i) {
        hostPenButtons(keys[i].action);
        const TouchReport *report = sent[1].bytes;
        assert(sent.count == 4 && report->modifiers == keys[i].modifiers && report->keys[keys[i].usage / 8] >> keys[i].usage % 8 & 1);
        [sent removeAllObjects];
    }
    hostPenButtons(kPenActionKeyboard);
    assert(k.isShown != up);
    hostPenButtons(kPenActionKeyboard), hostPenButtons(kPenActionNone);
    assert(k.isShown == up);
    finishSlide(k);
    [sent removeAllObjects];

    // Leave the keyboard raised in OSK_MANUAL for testSplit.
    sendMode(OSK_MANUAL);
    [k toggle];
    assert(onScreen);
}

// A UIKit program (Maps, Weather) is one client for its whole window, which enters without a field too, and no field of it enters or leaves.
// Without a field it has no length, which the system turns into 0, no selection and no caret (HIToolbox, UIKitMacHelper, macOS 27.2.1).
static void testWindowWithoutField(Keyboard *k) {
    const NSTimeInterval looked = NSEvent.doubleClickInterval + 0.15;
    const NSRange none = NSMakeRange(INT_MAX, INT_MAX);
    void (^const down)(void) = ^{ if (k.isShown) [k toggle]; finishSlide(k); assert(!k.isShown && !onScreen); };
    FakeTextClient *window = [FakeTextClient new];
    FakeController *controller = [FakeController of:window];
    void (^const field)(BOOL) = ^(BOOL there) {
        window.selection = there ? NSMakeRange(0, 0) : none;
        window.textAt = there ? NSMakeRect(100, 600, 1, 20) : NSZeroRect;
    };
    sendMode(OSK_AUTO);
    down();
    field(NO);
    hostTouchMonitor();  // its icon in the Dock
    [k enter:controller client:window];
    pass(0.05);
    assert(!k.isShown && !k.quickPillNow.visible);
    pass(looked);
    for (int i = 0; i < 2; ++i) {  // a finger anywhere in it
        hostTouchMonitor();
        pass(looked);
        assert(!k.isShown);
    }
    // The finger finds its search field.
    hostTouchMonitor();
    field(YES);
    pass(looked);
    assert(k.isShown && onScreen);
    // Sent away, and the field is left for the map: it stays away, until the field is found again.
    down();
    field(NO);
    for (int i = 0; i < 2; ++i) {
        hostTouchMonitor();
        pass(looked);
        assert(!k.isShown && !k.quickPillNow.visible);
    }
    hostTouchMonitor();
    field(YES);
    pass(looked);
    assert(k.isShown);
    down();
    [k leave:controller];

    // From a text in another program, whose field leaves only after this window has entered.
    FakeTextClient *note = [FakeTextClient new];
    FakeController *noteController = [FakeController of:note];
    hostTouchMonitor();
    [k enter:noteController client:note];
    pass(0.05);
    assert(k.isShown);
    field(NO);
    [k enter:controller client:window];
    pass(0.05);
    [k leave:noteController];
    finishSlide(k);
    pass(looked);
    assert(!k.isShown);
    hostTouchMonitor();
    field(YES);
    pass(looked);
    assert(k.isShown);
    [k leave:controller];
    assert(!k.isShown);
    down();

    // Each of these is a text, and has the keyboard as soon as it enters: an empty field; one that says no selection, as some terminals
    // do; one that does not know its place yet, as a web page may; one with text and nothing else.
    const struct { NSInteger length; NSRange selection; NSRect at; } texts[] = {
        {0, {0, 0}, {{100, 600}, {1, 20}}}, {0, none, {{100, 600}, {0, 20}}}, {0, {0, 0}, NSZeroRect}, {5, none, NSZeroRect},
    };
    for (unsigned i = 0; i < sizeof(texts) / sizeof(*texts); ++i) {
        FakeTextClient *text = [FakeTextClient new];
        FakeController *its = [FakeController of:text];
        text.textLength = texts[i].length, text.selection = texts[i].selection, text.textAt = texts[i].at;
        hostTouchMonitor();
        [k enter:its client:text];
        pass(0.05);
        assert(k.isShown && onScreen);
        [k leave:its];
        finishSlide(k);
        pass(looked);
        assert(!k.isShown);
    }
}

// A search field keeps the focus while the finger goes elsewhere in the window (System Settings, W-647): empty as it is, it raised the
// keyboard at every tap. Only a finger in the field does.
static void testEmptyFieldElsewhere(Keyboard *k) {
    const NSTimeInterval looked = NSEvent.doubleClickInterval + 0.15;
    void (^const down)(void) = ^{ if (k.isShown) [k toggle]; finishSlide(k); assert(!k.isShown && !onScreen); };
    const NSRect screen = NSScreen.screens.firstObject.frame;
    void (^const finger)(CGFloat, CGFloat) = ^(CGFloat x, CGFloat fromTop) {
        const TouchContactPoint at = {.x = (float)x, .y = (float)(NSMaxY(screen) - fromTop), .id = 1};
        [k.touchAssistNow injectContacts:&at count:1 cancelled:NO screenFrame:screen now:NSProcessInfo.processInfo.systemUptime];
        hostTouchMonitor();
        [k.touchAssistNow injectContacts:&at count:0 cancelled:NO screenFrame:screen now:NSProcessInfo.processInfo.systemUptime];
        pass(looked);
    };
    FakeTextClient *search = [FakeTextClient new];
    FakeController *controller = [FakeController of:search];
    sendMode(OSK_AUTO);
    down();
    hostFocused = CGRectMake(100, 80, 200, 28);
    finger(200, 94);
    [k enter:controller client:search];
    pass(0.05);
    assert(k.isShown);

    const struct { CGFloat x, y; BOOL raises; } taps[] = {
        {200, 400, NO}, {600, 94, NO}, {200, 60, NO}, {80, 94, NO}, {200, 94, YES}, {100, 80, YES}, {306, 112, YES}, {200, 120, NO},
    };
    for (unsigned i = 0; i < sizeof(taps) / sizeof(*taps); ++i) {
        down();
        finger(taps[i].x, taps[i].y);
        assert(k.isShown == taps[i].raises);
    }
    // Of these the place of the field is not known, and the keyboard comes as before: the program does not tell; a web page's terminal,
    // whose field is a hair wide; an editor that has its field off the screen.
    const CGRect unknown[] = {CGRectZero, CGRectMake(100, 80, 9, 17), CGRectMake(-20000, 80, 200, 28)};
    for (unsigned i = 0; i < sizeof(unknown) / sizeof(*unknown); ++i) {
        down();
        hostFocused = unknown[i];
        finger(200, 400);
        assert(k.isShown);
    }
    // Nobody is asked where there is text: the caret alone decides.
    down();
    hostFocused = CGRectMake(100, 80, 200, 28);
    search.textLength = 3, hostFocusAsked = 0;
    finger(200, 400);
    assert(!k.isShown && !hostFocusAsked);
    hostFocused = CGRectZero;
    [k leave:controller];
    finishSlide(k);
}

// The pen as the driver posts it (PianoPenService): presses with a tablet point in them, whose end has no click once the press wandered.
static NSTimeInterval penTime;
static void penNear(BOOL near) {
    CGEventRef e = CGEventCreate(NULL);
    CGEventSetType(e, kCGEventTabletProximity);
    CGEventSetIntegerValueField(e, kCGTabletProximityEventEnterProximity, near);
    NSEvent *event = [NSEvent eventWithCGEvent:e];
    CFRelease(e);
    assert(event.type == NSEventTypeTabletProximity && event.enteringProximity == near);
    hostMouseMonitor(event);
}
static void penPress(BOOL down, BOOL wandered) {
    CGEventRef e = CGEventCreateMouseEvent(NULL, down ? kCGEventLeftMouseDown : kCGEventLeftMouseUp, CGPointZero, kCGMouseButtonLeft);
    CGEventSetIntegerValueField(e, kCGMouseEventSubtype, kCGEventMouseSubtypeTabletPoint);
    CGEventSetIntegerValueField(e, kCGMouseEventClickState, !wandered);
    CGEventSetTimestamp(e, (CGEventTimestamp)(penTime * NSEC_PER_SEC));
    NSEvent *event = [NSEvent eventWithCGEvent:e];
    CFRelease(e);
    assert(event.subtype == NSEventSubtypeTabletPoint && event.clickCount == !wandered);
    hostMouseMonitor(event);
}

// Writing in Notes with the focus in the note's text (W-620): nobody is asked and nothing rises. A tap is a finger's.
static void testPenWrites(Keyboard *k) {
    const NSTimeInterval looked = NSEvent.doubleClickInterval + 0.15;
    void (^const down)(void) = ^{ if (k.isShown) [k toggle]; finishSlide(k); assert(!k.isShown && !onScreen); };
    void (^const stroke)(NSTimeInterval) = ^(NSTimeInterval gap) {
        penTime += gap, penPress(YES, NO), penTime += 0.2, penPress(NO, YES);
    };
    void (^const tap)(NSTimeInterval) = ^(NSTimeInterval gap) {
        penTime += gap, penPress(YES, NO), penTime += 0.1, penPress(NO, NO);
    };
    penTime = NSProcessInfo.processInfo.systemUptime;
    pass(looked);  // what earlier fingers left
    sendMode(OSK_AUTO);
    down();
    FakeTextClient *note = [FakeTextClient new];
    FakeController *controller = [FakeController of:note];
    note.textLength = 40, note.selection = NSMakeRange(7, 0);
    hostTouchMonitor();
    [k enter:controller client:note];
    pass(looked);
    assert(k.isShown);
    down();

    penNear(YES);
    note.asked = emptyEvents = 0;
    for (int i = 0; i < 20; ++i) stroke(0.15);
    note.selection = NSMakeRange(8, 0);  // the drawing that Notes put in the text
    tap(0.3);                            // the dot of an i
    stroke(0.2), tap(0.9);               // a tap right after writing
    pass(looked);
    assert(!note.asked && !emptyEvents && !k.isShown && !onScreen);
    // A dot on the canvas after a pause: the caret stays where it is.
    tap(2);
    pass(looked);
    assert(emptyEvents == 2 && !k.isShown);
    // Off the glass and back, then the pen puts the caret somewhere.
    stroke(2);
    penNear(NO), penNear(YES);
    tap(2);
    note.selection = NSMakeRange(20, 0);
    pass(looked);
    assert(k.isShown && onScreen);
    // Strokes leave a keyboard that is up where it is, also one the user opened by hand.
    down();
    [k toggle];
    note.asked = emptyEvents = 0;
    for (int i = 0; i < 5; ++i) stroke(0.15);
    pass(looked);
    assert(k.isShown && onScreen && !note.asked && !emptyEvents);
    down();
    // A tap, and writing that begins before anybody has looked.
    penNear(YES);
    tap(2);
    note.selection = NSMakeRange(3, 0), note.asked = emptyEvents = 0;
    stroke(0.1);
    pass(looked);
    assert(!k.isShown && !note.asked && !emptyEvents);

    // A stroke that brings the focus to a text raises nothing; a tap that does, when the pen lifts.
    [k leave:controller];
    penTime += 2, penPress(YES, NO);
    [k enter:controller client:note];
    pass(0.05);
    penTime += 0.2, penPress(NO, YES);
    pass(looked);
    assert(!k.isShown && !onScreen);
    [k leave:controller];
    penTime += 2, penPress(YES, NO);
    [k enter:controller client:note];
    pass(0.05);
    assert(!k.isShown);
    penTime += 0.1, penPress(NO, NO);
    assert(k.isShown && onScreen);
    pass(looked);
    penNear(NO);
    [k leave:controller];
    down();
    // After writing a finger is a finger at once.
    stroke(2);
    [k enter:controller client:note];
    pass(0.05);
    assert(!k.isShown);
    hostTouchMonitor();
    note.selection = NSMakeRange(11, 0);
    pass(looked);
    assert(k.isShown);
    [k leave:controller];
    down();
}

// By the icon alone, as the user chose (W-657). Nothing else raises or lowers it. When it comes, it is not over the text that the finger
// found before, so the program in front is still made to look, and nobody is asked more.
static void testByHand(Keyboard *k) {
    const NSTimeInterval looked = NSEvent.doubleClickInterval + 0.15;
    sendMode(OSK_AUTO);
    if (k.isShown) [k toggle];
    finishSlide(k);
    pass(looked);  // the looks that the test before asked for
    assert(barItem.length == NSSquareStatusItemLength);
    hostCFPrefsSet(CFSTR(OSK_BY_HAND_KEY), kCFBooleanTrue, CFSTR(OSK_BY_HAND_DOMAIN));
    sendMode(OSK_MANUAL);
    assert(barItem.length == 36);

    FakeTextClient *low = [FakeTextClient new], *high = [FakeTextClient new];
    FakeController *lowController = [FakeController of:low], *highController = [FakeController of:high];
    low.textAt = NSMakeRect(100, 40, 1, 20);
    for (int up = 0; up < 2; ++up) {
        emptyEvents = hostFocusAsked = 0;
        hostTouchMonitor();
        [k enter:highController client:high];
        pass(looked);
        assert(emptyEvents == 2 && !hostFocusAsked && k.isShown == up);
        hostTouchMonitor();
        high.selection = NSMakeRange(up, 0);  // a tap in the field that has the focus
        pass(looked);
        penNear(YES), penTime += 2, penPress(YES, NO), penTime += 0.1, penPress(NO, NO), penNear(NO);
        pass(looked);
        assert(k.isShown == up);
        [k leave:highController];
        pass(0.05);
        assert(k.isShown == up);
        [k enter:lowController client:low];
        pass(0.05);
        [k sleep], [k wake];
        assert(k.isShown == up && onScreen == up);
        // The icon: up, and not over the text. In the second round down again.
        [k toggle];
        assert(k.isShown == !up);
        if (!up) assert(k.isAtTop);
        finishSlide(k);
        [k leave:lowController];
    }
    assert(!k.isShown && !onScreen);
    [k toggle];
    const unsigned hide = keyOf(kTouchHide);
    touch(k, @"hide", hide), [k.board lift:@"hide" at:20.05];
    finishSlide(k);
    assert(!k.isShown && !onScreen);
    [sent removeAllObjects];

    hostCFPrefsSet(CFSTR(OSK_BY_HAND_KEY), kCFBooleanFalse, CFSTR(OSK_BY_HAND_DOMAIN));
    sendMode(OSK_MANUAL);  // without the choice it means that no keyboard is wanted now: nobody is made to look
    emptyEvents = 0;
    hostTouchMonitor();
    pass(looked);
    assert(!emptyEvents);
    sendMode(OSK_AUTO);
    assert(barItem.length == NSSquareStatusItemLength && !k.isShown);
}

// The floating keyboard is where the user left it when the keyboard's process starts again, and on a screen turned meanwhile still whole.
static void testFloatingPlaceKept(void) {
    NSDictionary *const before = [hostDefaults copy];
    TestScreen *s = startScreen = [TestScreen new];
    s.frame = s.visibleFrame = NSMakeRect(0, 0, 1600, 1068);
    TestKeyboard *(^const start)(void) = ^{
        TestKeyboard *one = [TestKeyboard new];
        sendMode(OSK_HARDWARE);
        if (!one.isShown) [one toggle];
        assert(one.isShown && one.isFloating);
        return one;
    };
    [hostDefaults removeObjectForKey:@"floatingFrame"];
    hostDefaults[@"floating"] = @YES;
    hostCfPrefs = nil;
    TestKeyboard *first = start();
    const NSRect new = first.window.frame;
    [first dragFloatingBy:NSMakePoint(-300, 200) ended:NO];
    assert(!hostDefaults[@"floatingFrame"]);   // written once for a drag
    [first dragFloatingBy:NSZeroPoint ended:YES];
    const NSRect left = first.window.frame;
    assert(!NSEqualRects(left, new) && hostDefaults[@"floatingFrame"]);
    assert(NSEqualRects(start().window.frame, left));
    s.frame = s.visibleFrame = NSMakeRect(0, 0, 1068, 1600);
    assert(NSContainsRect(s.frame, start().window.frame));
    hostDefaults[@"floatingFrame"] = @"no place";
    assert(NSContainsRect(s.frame, start().window.frame));
    hostDefaults = [before mutableCopy];
    startScreen = nil;
}

// Fingers on the glass as the system brings them: each to the window under it, in an event of its own. AppKit's own manager is asked
// whether the view's recognizer may have it, as -[_NSGestureEnvironmentBase _gatherActiveGestureRecognizersForTouchEvent:...] does.
@interface GlassTouch : NSObject
@property(copy) NSString *identity;
@property NSPoint screen;
@property NSTouchPhase phase;
@property(strong) NSView *view;
@end
@implementation GlassTouch
- (NSPoint)locationInView:(NSView *)view {
    return [view convertPoint:[view.window convertPointFromScreen:self.screen] fromView:nil];
}
@end
@interface GlassEvent : NSObject
@property NSTimeInterval timestamp;
@property(copy) NSArray<GlassTouch *> *all;
@end
@implementation GlassEvent
- (NSSet *)touchesMatchingPhase:(NSTouchPhase)phase inView:(NSView *)view {
    NSMutableSet *found = [NSMutableSet new];
    for (GlassTouch *t in self.all) if (t.phase & phase && t.view == view) [found addObject:t];
    return found;
}
@end
@interface NSObject (ExclusiveViews)
+ (id)sharedManager;
- (BOOL)shouldAddActiveGestureRecognizer:(NSGestureRecognizer *)recognizer;
- (void)setExclusiveView:(NSView *)view;
- (void)didEndAllTouches;
@end
static NSMutableDictionary<NSString *, GlassTouch *> *onGlass;
static NSTimeInterval glassTime = 100;
// What FINGER does 20 ms after the last event. True: a key's board hears of it.
static BOOL glass(Keyboard *k, NSString *finger, NSTouchPhase phase, NSPoint screen) {
    if (!onGlass) onGlass = [NSMutableDictionary new];
    for (GlassTouch *t in onGlass.allValues) t.phase = NSTouchPhaseStationary;
    if (phase == NSTouchPhaseBegan) {
        GlassTouch *t = onGlass[finger] = [GlassTouch new];
        t.identity = finger;
        for (TouchBoard *b in k.allBoards) if (NSPointInRect(screen, b.window.frame) && !t.view) t.view = b;
        NSGestureRecognizer *own = t.view.gestureRecognizers.firstObject;
        id views = [NSClassFromString(@"_NSGestureExclusiveViewManager") sharedManager];  // since macOS 27
        if (views && ![views shouldAddActiveGestureRecognizer:own]) t.view = nil;
        if (t.view) [views setExclusiveView:t.view];
    }
    GlassTouch *t = onGlass[finger];
    t.screen = screen, t.phase = phase;
    GlassEvent *event = [GlassEvent new];
    event.timestamp = glassTime += 0.02;
    event.all = onGlass.allValues;
    if (phase == NSTouchPhaseEnded) [onGlass removeObjectForKey:finger];
    if (t.view) [(TouchBoard *)t.view touches:(NSEvent *)event];
    if (!onGlass.count) [[NSClassFromString(@"_NSGestureExclusiveViewManager") sharedManager] didEndAllTouches];
    return t.view != nil;
}
// The middle of a key on the glass.
static NSPoint onKey(TouchBoard *board, unsigned key) {
    const TouchRect r = touch_rect(key, board.part, (float)NSWidth(board.bounds), [board keysHeight]);
    assert(r.w > 0);
    return [board screenPointOfTopLeft:NSMakePoint(r.x + r.w / 2, r.y + r.h / 2)];
}
// Two thumbs in turn, each down before the last is up.
static void thumbs(Keyboard *k, NSString *letters) {
    NSPoint at[2];
    for (NSUInteger i = 0; i <= letters.length; ++i) {
        if (i < letters.length) {
            const unichar c = [letters characterAtIndex:i];
            at[i & 1] = onKey(k.allBoards[[@"qwertasdfgzxcvb" rangeOfString:[NSString stringWithCharacters:&c length:1]].length ? 0 : 1], keyOf(c - 'a' + 4));
            assert(glass(k, i & 1 ? @"two" : @"one", NSTouchPhaseBegan, at[i & 1]));
        }
        if (i) glass(k, i & 1 ? @"one" : @"two", NSTouchPhaseEnded, at[(i - 1) & 1]);
    }
}

static void testBothHalves(Keyboard *k, NSData *abc) {
    TouchBoard *left = k.allBoards[0], *right = k.allBoards[1];
    const NSTimeInterval hold = holdDelay() + 0.1;
    for (NSString *letters in @[@"alskdjfhgo", @"lakshdjfog", @"asdfg", @"lkjho"]) {
        thumbs(k, letters);
        assert([typed(abc) isEqual:letters] && idle(k));
    }
    // Shift with one hand, a letter with the other: at once, and after the time in which two fingers may be a pinch.
    const NSPoint shift = onKey(left, keyOf(0xe1)), n = onKey(right, keyOf(0x11));
    for (int late = 0; late < 2; ++late) {
        glass(k, @"one", NSTouchPhaseBegan, shift);
        glassTime += late;
        glass(k, @"two", NSTouchPhaseBegan, n), glass(k, @"two", NSTouchPhaseEnded, n);
        glass(k, @"one", NSTouchPhaseEnded, shift);
        assert([typed(abc) isEqual:@"N"] && idle(k));
    }
    // A letter held on the other half shows its forms there.
    const unsigned o = keyOf(0x12);
    const NSPoint s = onKey(left, keyOf(0x16)), oAt = onKey(right, o);
    glass(k, @"one", NSTouchPhaseBegan, s);
    glassTime += 1;
    glass(k, @"two", NSTouchPhaseBegan, oAt), glass(k, @"one", NSTouchPhaseEnded, s);
    pass(hold);
    assert(k.formsNow.count > 1);
    const TouchRect form = touch_form_rect(o, 1, (unsigned)k.formsNow.count, right.part, (float)NSWidth(right.bounds), [right keysHeight]);
    const NSPoint over = [right screenPointOfTopLeft:NSMakePoint(form.x + form.w / 2, form.y + form.h / 2)];
    NSString *second = k.formsNow[1];
    glass(k, @"two", NSTouchPhaseMoved, over), glass(k, @"two", NSTouchPhaseEnded, over);
    assert([typed(abc) isEqual:[@"so<" stringByAppendingString:second]] && !k.formsNow && idle(k));
    // A pull downward there, and one that leaves its half: the finger stays the key's.
    const unsigned q = keyOf(0x14), p = keyOf(0x13);
    NSPoint at = onKey(left, q), pAt = onKey(right, p);
    glass(k, @"one", NSTouchPhaseBegan, at);
    glassTime += 1;
    glass(k, @"two", NSTouchPhaseBegan, pAt), glass(k, @"one", NSTouchPhaseEnded, at);
    pAt.y -= 80;
    glass(k, @"two", NSTouchPhaseMoved, pAt), glass(k, @"two", NSTouchPhaseEnded, pAt);
    assert([typed(abc) isEqual:@"qp<0"] && idle(k));
    // Both thumbs on the space bar, which each half has: the later one moves the cursor, the earlier one does nothing to it.
    const NSPoint spaceLeft = onKey(left, keyOf(kTouchSpace)), spaceRight = onKey(right, keyOf(kTouchSpace));
    const CGFloat step = [right keysHeight] / kTouchRows / 7;
    glass(k, @"one", NSTouchPhaseBegan, spaceLeft);
    glassTime += 1;
    glass(k, @"two", NSTouchPhaseBegan, spaceRight);
    pass(hold);
    assert(k.handsNow->kind == TOUCH_CURSOR);
    glass(k, @"one", NSTouchPhaseMoved, NSMakePoint(spaceLeft.x + 5 * step, spaceLeft.y));
    glass(k, @"two", NSTouchPhaseMoved, NSMakePoint(spaceRight.x - 2.5 * step, spaceRight.y));
    glass(k, @"two", NSTouchPhaseEnded, spaceRight), glass(k, @"one", NSTouchPhaseEnded, spaceLeft);
    assert([typed(abc) isEqual:@" (("] && idle(k));
    // Between the halves is the application below.
    glass(k, @"one", NSTouchPhaseBegan, s);
    assert(!glass(k, @"two", NSTouchPhaseBegan, NSMakePoint((NSMaxX(left.window.frame) + NSMinX(right.window.frame)) / 2, s.y)));
    glass(k, @"two", NSTouchPhaseEnded, s), glass(k, @"one", NSTouchPhaseEnded, s);
    assert([typed(abc) isEqual:@"s"] && idle(k));
    // A finger on each half, toward each other: the keyboard floats, and what was begun is no letter that stays down. Not on the lock screen.
    for (int locked = 1; locked >= 0; --locked) {
        sendMode(locked ? OSK_ALWAYS : OSK_MANUAL);
        if (!locked) [k applyModeCommand:TOUCH_CMD_SPLIT];  // and raised again
        const NSPoint d = onKey(left, keyOf(0x07)), l = onKey(right, keyOf(0x0f));  // it stands elsewhere
        assert(onScreen && rightOnScreen && glass(k, @"one", NSTouchPhaseBegan, d) && glass(k, @"two", NSTouchPhaseBegan, l));
        for (int i = 1; i <= 5; ++i) {
            glass(k, @"one", NSTouchPhaseMoved, NSMakePoint(d.x + 30 * i, d.y));
            glass(k, @"two", NSTouchPhaseMoved, NSMakePoint(l.x - 30 * i, l.y));
        }
        assert(k.isFloating == !locked);
        if (!locked) {  // the right half's window went away under the finger, and its lift with it
            [onGlass removeObjectForKey:@"two"], glass(k, @"one", NSTouchPhaseEnded, d);
            const NSPoint f = onKey(left, keyOf(0x07)), h = onKey(left, keyOf(0x0d));
            glass(k, @"one", NSTouchPhaseBegan, f), glass(k, @"three", NSTouchPhaseBegan, h);
            for (int i = 1; i <= 5; ++i) glass(k, @"one", NSTouchPhaseMoved, NSMakePoint(f.x - 20 * i, f.y)), glass(k, @"three", NSTouchPhaseMoved, NSMakePoint(h.x + 20 * i, h.y));
            assert(!k.isFloating);
            glass(k, @"three", NSTouchPhaseEnded, h), glass(k, @"one", NSTouchPhaseEnded, f);
            assert(idle(k));
            break;
        }
        glass(k, @"two", NSTouchPhaseEnded, l), glass(k, @"one", NSTouchPhaseEnded, d);
        assert(idle(k));
        if (locked) {
            typed(abc);
            thumbs(k, @"alsk");
            assert([typed(abc) isEqual:@"alsk"] && idle(k));
        }
    }
    [sent removeAllObjects];
    [k applyModeCommand:TOUCH_CMD_SPLIT];
    assert(onScreen && rightOnScreen && k.isSplit && !k.isFloating);
}

static void testSplit(Keyboard *k, NSData *abc) {
    const unsigned hide = keyOf(kTouchHide), a = keyOf(0x04), n = keyOf(0x11), space = keyOf(kTouchSpace);
    assert(onScreen && !rightOnScreen && !k.isSplit && k.allBoards[0].part == kTouchWhole);
    // Holding the hide key splits the keyboard into two halves and remembers the preference in both defaults and com.piano.osk.
    touchOn(k.allBoards[0], @"thumb", hide);
    [k.allBoards[0] lift:@"thumb" at:20 + NSEvent.doubleClickInterval + 0.1];
    assert(k.isSplit && [hostDefaults[@"split"] boolValue]);
    assert([hostCfPrefs[@PIANO_OSK_SHARED_PREF_DOMAIN][@"mode"] isEqual:@"split"]);
    if (NSWidth(k.builtinScreen.frame) > NSHeight(k.builtinScreen.frame)) {
        assert(onScreen && rightOnScreen);
        assert(k.allBoards[0].part == kTouchLeftHalf && k.allBoards[1].part == kTouchRightHalf);
        assert(NSMaxX(k.allWindows[0].frame) < NSMinX(k.allWindows[1].frame));
        touchOn(k.allBoards[0], @"left", a), [k.allBoards[0] lift:@"left" at:20.05];
        touchOn(k.allBoards[1], @"right", n), [k.allBoards[1] lift:@"right" at:20.05];
        touchOn(k.allBoards[1], @"space", space), [k.allBoards[1] lift:@"space" at:20.05];
        assert([typed(abc) isEqual:@"an "]);
        testBothHalves(k, abc);
        // Holding the hide key on the right half joins the keyboard back into one window.
        touchOn(k.allBoards[1], @"thumb", hide);
        [k.allBoards[1] lift:@"thumb" at:20 + NSEvent.doubleClickInterval + 0.1];
        assert(!k.isSplit && ![hostDefaults[@"split"] boolValue]);
        assert([hostCfPrefs[@PIANO_OSK_SHARED_PREF_DOMAIN][@"mode"] isEqual:@"docked"]);
        assert(onScreen && !rightOnScreen && k.allBoards[0].part == kTouchWhole);
    } else {
        assert(!rightOnScreen && k.board.part == kTouchWhole);
        [k applyModeCommand:TOUCH_CMD_DOCKED];
    }
}

// The keys are laid out and drawn when the keyboard's place or shape changes, not each time it comes up; the right half only when there is one.
static void testPlacedOnce(Keyboard *k) {
    const NSRect screen = k.builtinScreen.frame;
    const BOOL landscape = screen.size.width > screen.size.height;
    void (^const again)(void) = ^{
        for (unsigned i = 0; i < 3; ++i) {
            if (k.isShown) [k toggle], finishSlide(k);
            assert(!k.isShown && !onScreen);
            [k toggle], finishSlide(k);
            assert(k.isShown && onScreen);
            [k settleAfter:0];  // another field while it is up
        }
    };
    assert(!k.isSplit && !k.isFloating);
    [k applyModeCommand:TOUCH_CMD_DOCKED], finishSlide(k);
    // Not where it was left: placed once, the hidden half never.
    for (NSPanel *panel in k.allWindows) [panel setFrame:NSMakeRect(0, 0, 700, 200) display:NO];
    placed = rightPlaced = 0;
    again();
    assert(placed == 1 && !rightPlaced);
    const NSRect docked = k.window.frame;
    assert(NSWidth(docked) == ceil(screen.size.width) &&
           fabs(NSHeight(docked) - touch_height((float)screen.size.width, (float)screen.size.height)) < 1);
    // AppKit rounded what it was asked for, and that is no reason to place the window again. A point's move is one.
    const NSRect odd = NSMakeRect(10.3, 20.7, 711.4, 426.7);
    place(k.window, odd), place(k.window, odd);
    assert(!NSEqualRects(k.window.frame, odd) && placed == 2);
    place(k.window, NSOffsetRect(odd, 0, 1));
    assert(placed == 3 && NSMinY(k.window.frame) == 21);
    place(k.window, odd);
    assert(placed == 4 && NSMinY(k.window.frame) == 20);
    place(k.window, NSMakeRect(9.3, 20.7, 712.4, 427.7));
    assert(placed == 5 && NSEqualRects(k.window.frame, NSMakeRect(9, 20, 713, 428)));
    place(k.window, docked);
    placed = 1;

    [k applyModeCommand:TOUCH_CMD_FLOATING], finishSlide(k);
    assert(k.isFloating && placed == 2);
    again();
    assert(placed == 2 && !rightPlaced);
    [k dragFloatingBy:NSMakePoint(-40, 30) ended:YES];
    assert(placed == 3);
    again();
    assert(placed == 3 && !rightPlaced);

    [k applyModeCommand:TOUCH_CMD_SPLIT], finishSlide(k);
    assert(k.isSplit && placed == 4);
    [k.allWindows[1] setFrame:NSMakeRect(0, 0, 300, 200) display:NO];
    placed = rightPlaced = 0;
    again();
    assert(!placed && rightPlaced == (landscape ? 1 : 0));

    [k applyModeCommand:TOUCH_CMD_DOCKED], finishSlide(k);
    assert(!k.isSplit && placed == (landscape ? 1 : 0) && rightPlaced == (landscape ? 1 : 0) && k.board.part == kTouchWhole);
    assert(NSWidth(k.window.frame) == ceil(screen.size.width));
}

// Rotate with split requested, then change resolution and the built-in display's position on the desktop.
static void testScreenChanges(TestKeyboard *k) {
    TestScreen *s = k.testScreen = [TestScreen new];
    s.frame = s.visibleFrame = NSMakeRect(0, 0, 1440, 901);
    [k applyModeCommand:TOUCH_CMD_SPLIT];
    for (NSValue *value in @[[NSValue valueWithRect:s.frame], [NSValue valueWithRect:NSMakeRect(0, 0, 901, 1440)],
                             [NSValue valueWithRect:s.frame], [NSValue valueWithRect:NSMakeRect(0, 0, 901, 1440)],
                             [NSValue valueWithRect:NSMakeRect(-1280, -100, 1280, 803)]]) {
        s.frame = s.visibleFrame = value.rectValue;
        [k screenChanged];
        const BOOL halves = NSWidth(s.frame) > NSHeight(s.frame);
        assert(onScreen && rightOnScreen == halves && k.board.part == (halves ? kTouchLeftHalf : kTouchWhole));
        assert(NSMinX(k.window.frame) == NSMinX(s.frame) && NSMaxX(k.visibleKeyboardFrame) == NSMaxX(s.frame));
        [k setTestCaret:NSMakeRect(NSMidX(s.frame), NSMinY(s.frame) + 10, 0, 18)];
        assert(k.isAtTop && NSMaxY(k.window.frame) == NSMaxY(s.visibleFrame));
        if (halves) assert(NSMaxY(k.allWindows[1].frame) == NSMaxY(s.visibleFrame));
        // Behind the lock screen, where no menu bar is, macOS's Dynamic Island keeps its strip; a menu bar over the strip is enough.
        const CGFloat strip = ceil(45 * MAX(NSWidth(s.frame), NSHeight(s.frame)) / 1600);
        piano_island_host_shown = true;
        [k screenChanged];
        assert(k.isAtTop && NSMaxY(k.window.frame) == NSMaxY(s.frame) - strip);
        if (halves) assert(NSMaxY(k.allWindows[1].frame) == NSMaxY(s.frame) - strip);
        s.visibleFrame = NSMakeRect(NSMinX(s.frame), NSMinY(s.frame), NSWidth(s.frame), NSHeight(s.frame) - strip - 3);
        [k screenChanged];
        assert(NSMaxY(k.window.frame) == NSMaxY(s.visibleFrame));
        piano_island_host_shown = false;
        s.visibleFrame = NSMakeRect(NSMinX(s.frame), NSMinY(s.frame), NSWidth(s.frame), NSHeight(s.frame) - 1);
        [k screenChanged];
        assert(NSMaxY(k.window.frame) == NSMaxY(s.visibleFrame));
        if (halves) assert(NSMaxY(k.allWindows[1].frame) == NSMaxY(s.visibleFrame));
        [k setTestCaret:NSZeroRect];
        assert(!k.isAtTop && NSMinY(k.window.frame) == NSMinY(s.frame));
    }
    [k applyModeCommand:TOUCH_CMD_FLOATING];
    assert(k.board.floating && !rightOnScreen && NSContainsRect(s.visibleFrame, k.window.frame));
    k.testScreen = nil;
    [k screenChanged];
    assert(NSContainsRect(k.builtinScreen.visibleFrame, k.window.frame));
    [k applyModeCommand:TOUCH_CMD_DOCKED];
}

static void flickKeyOn(TouchBoard *board, NSString *finger, unsigned key, CGFloat ofKey) {
    const float w = (float)board.bounds.size.width, h = [board keysHeight];
    const TouchRect r = touch_rect(key, board.part, w, h);
    assert(r.w > 0);
    const NSPoint p0 = NSMakePoint(r.x + r.w * 0.5, r.y + r.h * 0.35);
    [board press:finger point:p0 at:40.0];
    [board move:finger point:NSMakePoint(p0.x, p0.y + r.h * ofKey)];
    [board lift:finger at:40.08];
}

static void testFloatingPinchFlicksAndPill(Keyboard *k, NSData *abc) {
    // Ensure we start from full-width docked mode in OSK_MANUAL.
    if (k.isSplit || k.isFloating) {
        hostUserModeState = TOUCH_CMD_DOCKED;
        if (hostUserModeBlock) hostUserModeBlock(3);
    }
    if (!onScreen) [k toggle];
    assert(onScreen && !k.isFloating && !k.isSplit);

    // 1. Key Flicks on docked keyboard: Q -> 1, P -> 0, A -> @, M -> :, plus upward cancel on W -> w.
    const unsigned q = keyOf(0x14), p = keyOf(0x13), a = keyOf(0x04), m = keyOf(0x10), wKey = keyOf(0x1a);
    flickKeyOn(k.board, @"f", q, 0.7);
    assert([typed(abc) isEqual:@"q<1"] && idle(k));
    flickKeyOn(k.board, @"f", p, 0.7);
    assert([typed(abc) isEqual:@"p<0"] && idle(k));
    flickKeyOn(k.board, @"f", a, 0.7);
    assert([typed(abc) isEqual:@"a<@"] && idle(k));
    flickKeyOn(k.board, @"f", m, 0.7);
    assert([typed(abc) isEqual:@"m<:"] && idle(k));
    // Flick down then return upward before lifting: keeps 'w'.
    const TouchRect wr = touch_rect(wKey, k.board.part, (float)k.board.bounds.size.width, [k.board keysHeight]);
    [k.board press:@"f" point:NSMakePoint(wr.x + wr.w * 0.5, wr.y + wr.h * 0.4) at:41.0];
    [k.board move:@"f" point:NSMakePoint(wr.x + wr.w * 0.5, wr.y + wr.h * 1.1)];
    assert(k.handsNow->kind == TOUCH_FLICK);
    [k.board move:@"f" point:NSMakePoint(wr.x + wr.w * 0.5, wr.y + wr.h * 0.4 + 2.0)];
    assert(k.handsNow->kind == TOUCH_NO_HOLD);
    [k.board lift:@"f" at:41.1];
    assert([typed(abc) isEqual:@"w"] && idle(k));

    // Both thumbs on one key, as in "ll" typed fast: the second comes down high on it while the first is still there, lower. The
    // first one's place is no pull of the second's. Touches as the panel gives them, through the whole path.
    const unsigned l = keyOf(0x0f);
    const TouchRect lr = touch_rect(l, k.board.part, (float)k.board.bounds.size.width, [k.board keysHeight]);
    const NSPoint low = NSMakePoint(lr.x + lr.w * 0.5, lr.y + lr.h * 0.92), high = NSMakePoint(lr.x + lr.w * 0.5, lr.y + lr.h * 0.1);
    [k.board press:@"left" point:low at:42.0];
    [k.board press:@"right" point:high at:42.06];
    [k.board moveTouch:@"left" point:NSMakePoint(low.x, low.y + 2)];
    assert(k.handsNow->kind != TOUCH_FLICK);
    [k.board moveTouch:@"right" point:NSMakePoint(high.x, high.y + 3)];
    [k.board endTouch:@"left" point:low at:42.1];
    [k.board endTouch:@"right" point:high at:42.14];
    NSString *twice = typed(abc);
    assert(![twice containsString:@"<"] && [twice hasPrefix:@"l"] && idle(k));

    // The space bar held moves the cursor, and goes on doing so with a hand resting on the keys.
    const unsigned space = keyOf(kTouchSpace);
    const TouchRect sr = touch_rect(space, k.board.part, (float)k.board.bounds.size.width, [k.board keysHeight]);
    const NSPoint bar = NSMakePoint(sr.x + sr.w * 0.5, sr.y + sr.h * 0.5);
    [k.board press:@"thumb" point:bar at:42.5];
    pass(0.6);
    assert(k.handsNow->kind == TOUCH_CURSOR);
    [k.board press:@"palm" point:low at:43.0];
    [sent removeAllObjects];
    [k.board moveTouch:@"thumb" point:NSMakePoint(bar.x + lr.w, bar.y)];
    assert(sent.count);
    [k.board endTouch:@"palm" point:low at:43.1];
    [k.board endTouch:@"thumb" point:bar at:43.2];
    [sent removeAllObjects];
    assert(idle(k));

    // A finger that lifts toward the hand: 3 mm down in the last frames, on every letter.
    for (unsigned key = 0; key < kTouchKeyCount; ++key) {
        if (kTouchKeys[key].usage < 0x04 || kTouchKeys[key].usage > 0x1d) continue;
        const TouchRect r = touch_rect(key, k.board.part, (float)k.board.bounds.size.width, [k.board keysHeight]);
        const NSPoint at = NSMakePoint(r.x + r.w * 0.5, r.y + r.h * 0.5);
        [k.board beginTouch:@"roll" point:at at:43.0];
        for (int frame = 1; frame <= 8; ++frame) [k.board moveTouch:@"roll" point:NSMakePoint(at.x - frame * 0.5, at.y + 20.3 * frame / 8)];
        [k.board endTouch:@"roll" point:NSMakePoint(at.x - 4, at.y + 20.3) at:43.09];
        NSString *letter = typed(abc);
        assert(letter.length == 1 && ![letter containsString:@"<"] && idle(k));
    }

    // 2. Forgiving two-finger pinch-in (thumb down first, index finger 0.28 s later, thumb anchored while index pinches in) ->
    //    shrinks into draggable Floating Mini Keyboard (~380-440 pt wide) and syncs "floating" to com.piano.osk.
    [k.board beginTouch:@"p1" point:NSMakePoint(360, 140) at:50.00];
    [k.board beginTouch:@"p2" point:NSMakePoint(640, 155) at:50.28];
    [k.board moveTouch:@"p1" point:NSMakePoint(365, 145)];
    [k.board moveTouch:@"p2" point:NSMakePoint(470, 150)];
    [k.board endTouch:@"p1" point:NSMakePoint(365, 145) at:50.36];
    [k.board endTouch:@"p2" point:NSMakePoint(470, 150) at:50.38];
    [sent removeAllObjects];
    assert(k.isFloating && k.board.floating && [hostDefaults[@"floating"] boolValue]);
    assert([hostCfPrefs[@PIANO_OSK_SHARED_PREF_DOMAIN][@"mode"] isEqual:@"floating"]);
    assert([hostCfPrefs[@PIANO_OSK_SHARED_PREF_DOMAIN][@"modeCode"] isEqual:@2]);
    assert(onScreen && !rightOnScreen && idle(k));
    assert(NSWidth(k.window.frame) >= kTouchMiniMinWidth && NSWidth(k.window.frame) <= kTouchMiniMaxWidth);
    NSScreen *scr = k.builtinScreen;
    if (scr) {
        assert(NSMinX(k.window.frame) >= NSMinX(scr.visibleFrame) && NSMaxX(k.window.frame) <= NSMaxX(scr.visibleFrame));
        assert(NSMinY(k.window.frame) >= NSMinY(scr.visibleFrame) && NSMaxY(k.window.frame) <= NSMaxY(scr.visibleFrame));
    }

    // Typing and key flicks work identically inside Floating Mini mode.
    touch(k, @"tap", a), [k.board lift:@"tap" at:51.05];
    flickKeyOn(k.board, @"flick", q, 0.8);
    assert([typed(abc) isEqual:@"aq<1"] && idle(k));

    // 3. Bottom drag bar moves and clamps inside visibleFrame across huge drags and rotation.
    const CGFloat miniW = NSWidth(k.board.bounds), miniH = NSHeight(k.board.bounds);
    const NSPoint dragPt = NSMakePoint(100, miniH - kTouchMiniBarHeight * 0.5);
    [k.board beginTouch:@"drag" point:dragPt at:52.0];
    [k.board moveTouch:@"drag" point:NSMakePoint(dragPt.x + 4000, dragPt.y + 4000)];
    if (scr) {
        assert(NSMaxX(k.window.frame) <= NSMaxX(scr.visibleFrame) - kTouchMiniEdgeInset + 1.0);
        assert(NSMinY(k.window.frame) >= NSMinY(scr.visibleFrame) + kTouchMiniEdgeInset - 1.0);
    }
    [k.board moveTouch:@"drag" point:NSMakePoint(dragPt.x - 8000, dragPt.y - 8000)];
    if (scr) {
        assert(NSMinX(k.window.frame) >= NSMinX(scr.visibleFrame) + kTouchMiniEdgeInset - 1.0);
        assert(NSMaxY(k.window.frame) <= NSMaxY(scr.visibleFrame) - kTouchMiniEdgeInset + 1.0);
    }
    [k.board endTouch:@"drag" point:dragPt at:52.2];
    assert(!sent.count);
    [k screenChanged];
    if (scr) {
        assert(NSMinX(k.window.frame) >= NSMinX(scr.visibleFrame) && NSMaxX(k.window.frame) <= NSMaxX(scr.visibleFrame));
    }

    // 4. Right-corner expand button on bottom bar restores docked full-width mode and writes "docked" to com.piano.osk.
    const NSPoint expandPt = NSMakePoint(miniW - 12.0, miniH - kTouchMiniBarHeight * 0.5);
    [k.board beginTouch:@"exp" point:expandPt at:53.0];
    [k.board endTouch:@"exp" point:expandPt at:53.05];
    assert(!k.isFloating && !k.board.floating && ![hostDefaults[@"floating"] boolValue]);
    assert([hostCfPrefs[@PIANO_OSK_SHARED_PREF_DOMAIN][@"mode"] isEqual:@"docked"]);
    assert([hostCfPrefs[@PIANO_OSK_SHARED_PREF_DOMAIN][@"modeCode"] isEqual:@0]);
    assert(onScreen && NSWidth(k.window.frame) > kTouchMiniMaxWidth);

    // 5. PianoMonitor <-> piano-osk com.piano.osk.setMode IPC contract:
    //    accepts BOTH string names ("docked", "split", "floating", "collapsed") and numeric codes (0=docked, 1=split, 2=floating)
    //    with string priority, and syncs com.piano.osk preferences on every transition.
    [k userModeNotification:[NSNotification notificationWithName:@PIANO_OSK_SET_MODE_NOTIFY object:nil userInfo:@{@"mode": @"floating"}]];
    assert(k.isFloating && !k.isSplit && [hostCfPrefs[@PIANO_OSK_SHARED_PREF_DOMAIN][@"mode"] isEqual:@"floating"]);

    [k userModeNotification:[NSNotification notificationWithName:@PIANO_OSK_SET_MODE_NOTIFY object:nil userInfo:@{@"mode": @"split"}]];
    assert(!k.isFloating && k.isSplit && [hostCfPrefs[@PIANO_OSK_SHARED_PREF_DOMAIN][@"mode"] isEqual:@"split"]);
    assert([hostCfPrefs[@PIANO_OSK_SHARED_PREF_DOMAIN][@"modeCode"] isEqual:@1]);

    [k userModeNotification:[NSNotification notificationWithName:@PIANO_OSK_SET_MODE_NOTIFY object:nil userInfo:@{@"mode": @"docked"}]];
    assert(!k.isFloating && !k.isSplit && [hostCfPrefs[@PIANO_OSK_SHARED_PREF_DOMAIN][@"mode"] isEqual:@"docked"]);

    // Numeric mode codes (schema v1.3: 0 = docked, 1 = split, 2 = floating) & modeName priority.
    [k userModeNotification:[NSNotification notificationWithName:@PIANO_OSK_SET_MODE_NOTIFY object:nil userInfo:@{@"schema": @"v1.3", @"mode": @2}]];
    assert(k.isFloating && !k.isSplit && [hostCfPrefs[@PIANO_OSK_SHARED_PREF_DOMAIN][@"mode"] isEqual:@"floating"]);
    [k userModeNotification:[NSNotification notificationWithName:@PIANO_OSK_SET_MODE_NOTIFY object:nil userInfo:@{@"schema": @"v1.3", @"mode": @1}]];
    assert(!k.isFloating && k.isSplit && [hostCfPrefs[@PIANO_OSK_SHARED_PREF_DOMAIN][@"mode"] isEqual:@"split"]);
    [k userModeNotification:[NSNotification notificationWithName:@PIANO_OSK_SET_MODE_NOTIFY object:nil userInfo:@{@"schema": @"v1.3", @"mode": @0}]];
    assert(!k.isFloating && !k.isSplit && [hostCfPrefs[@PIANO_OSK_SHARED_PREF_DOMAIN][@"mode"] isEqual:@"docked"]);
    [k userModeNotification:[NSNotification notificationWithName:@PIANO_OSK_SET_MODE_NOTIFY object:nil userInfo:@{@"mode": @0, @"modeName": @"floating"}]];
    assert(k.isFloating && [hostCfPrefs[@PIANO_OSK_SHARED_PREF_DOMAIN][@"mode"] isEqual:@"floating"]);

    // Darwin notify token on com.piano.osk.setMode (2 -> floating, 0 -> docked) and 2-finger pinch-out back to docked.
    if (hostSetModeBlock) {
        hostSetModeState = TOUCH_CMD_DOCKED;
        hostSetModeBlock(4);
        assert(!k.isFloating && [hostCfPrefs[@PIANO_OSK_SHARED_PREF_DOMAIN][@"mode"] isEqual:@"docked"]);
        hostSetModeState = TOUCH_CMD_FLOATING;
        hostSetModeBlock(4);
        assert(k.isFloating && k.board.floating);
        [k.board beginTouch:@"o1" point:NSMakePoint(165, 100) at:54.00];
        [k.board beginTouch:@"o2" point:NSMakePoint(235, 108) at:54.20];
        [k.board moveTouch:@"o1" point:NSMakePoint(105, 100)];
        [k.board moveTouch:@"o2" point:NSMakePoint(300, 110)];
        [k.board endTouch:@"o1" point:NSMakePoint(105, 100) at:54.28];
        [k.board endTouch:@"o2" point:NSMakePoint(300, 110) at:54.30];
        [sent removeAllObjects];
        assert(!k.isFloating && !k.board.floating && idle(k));
        assert([hostCfPrefs[@PIANO_OSK_SHARED_PREF_DOMAIN][@"mode"] isEqual:@"docked"]);
    }

    // 6. Collapsed Floating Quick Pill during active editing when keyboard is minimized ("collapsed" / "pill").
    if (k.quickPillNow) {
        sendMode(OSK_AUTO);
        finishSlide(k);
        FakeTextClient *field = [FakeTextClient new];
        FakeController *ctrl = [FakeController of:field];
        field.textLength = 16;
        hostTouchMonitor();
        [k enter:ctrl client:field];
        pass(0.05);
        assert(k.isShown && !k.quickPillNow.visible);

        // Minimize keyboard via com.piano.osk.setMode "collapsed" while text field stays focused -> Quick Pill appears!
        [k userModeNotification:[NSNotification notificationWithName:@PIANO_OSK_SET_MODE_NOTIFY object:nil userInfo:@{@"mode": @"collapsed"}]];
        finishSlide(k);
        assert(!k.isShown && k.quickPillNow.visible);
        assert([hostCfPrefs[@PIANO_OSK_SHARED_PREF_DOMAIN][@"collapsed"] boolValue]);

        // Tap Undo (slot 0 -> Cmd+Z 0x1d), Copy (slot 1 -> Cmd+C 0x06), Paste (slot 2 -> Cmd+V 0x19).
        const uint8_t wantUsages[3] = {0x1d, 0x06, 0x19};
        for (unsigned slot = 0; slot < 3; ++slot) {
            [sent removeAllObjects];
            const NSPoint pt = NSMakePoint((slot + 0.5) * (kTouchPillWidth / 4.0), kTouchPillHeight * 0.5);
            [k.quickPillNow handlePressAtLocal:pt screen:pt];
            [k.quickPillNow handleLiftAtLocal:pt cancelled:NO];
            assert(sent.count == 4);
            const TouchReport *pressRep = sent[1].bytes;
            assert(pressRep->modifiers == 0x08 && (pressRep->keys[wantUsages[slot] / 8] & (1u << (wantUsages[slot] % 8))));
        }
        [sent removeAllObjects];

        // Drag Quick Pill and verify visibleFrame clamping.
        [k.quickPillNow handlePressAtLocal:NSMakePoint(20, 20) screen:NSMakePoint(200, 200)];
        [k.quickPillNow handleDragToLocal:NSMakePoint(20, 20) screen:NSMakePoint(9000, -9000)];
        [k.quickPillNow handleLiftAtLocal:NSMakePoint(20, 20) cancelled:NO];
        assert(sent.count == 0);  // dragging does not fire button action
        if (scr) {
            assert(NSMaxX(k.quickPillNow.panel.frame) <= NSMaxX(scr.visibleFrame));
            assert(NSMinY(k.quickPillNow.panel.frame) >= NSMinY(scr.visibleFrame));
        }

        // Toggle quick pill off and back on via com.unixnu.piano-osk.mode (both userInfo dict and Darwin state).
        [k userModeNotification:[NSNotification notificationWithName:@PIANO_OSK_MODE_NOTIFY object:nil userInfo:@{@"mode": @"pill-off"}]];
        assert(!k.quickPillNow.visible && [hostDefaults[@"quickPillOff"] boolValue]);
        if (hostUserModeBlock) {
            hostUserModeState = TOUCH_CMD_PILL_ENABLE;
            hostUserModeBlock(3);
        } else {
            [k userModeNotification:[NSNotification notificationWithName:@PIANO_OSK_MODE_NOTIFY object:@"pill-on"]];
        }
        assert(k.quickPillNow.visible && ![hostDefaults[@"quickPillOff"] boolValue]);

        // Tap Show Keyboard (slot 3) -> keyboard rises and Quick Pill hides!
        const NSPoint showPt = NSMakePoint(3.5 * (kTouchPillWidth / 4.0), kTouchPillHeight * 0.5);
        [k.quickPillNow handlePressAtLocal:showPt screen:showPt];
        [k.quickPillNow handleLiftAtLocal:showPt cancelled:NO];
        assert(k.isShown && !k.quickPillNow.visible);

        [k leave:ctrl];
        finishSlide(k);
        assert(!k.isShown && !k.quickPillNow.visible);
    }
}

// The login window's keyboard has neither the pill nor the bar. One started again behind the lock screen shows no bar until the unlock.
static void testLoginWindowAndLockedStart(void) {
    hostUser = 0;
    Keyboard *login = [Keyboard new];
    assert(!login.touchAssistNow && !login.quickPillNow);
    hostUser = 501;
    hostLocked = YES;
    Keyboard *locked = [Keyboard new];
    const PianoSelectionInfo info = {.hasSelection = YES, .isEditable = YES, .canPaste = YES};
    const NSRect screen = NSMakeRect(0, 0, 1600, 1068);
    void (^const show)(void) = ^{
        [locked.touchAssistNow presentSelectionInfo:info fallbackAnchor:NSMakePoint(380, 520) onScreenFrame:screen visibleFrame:screen];
    };
    show();
    assert(locked.touchAssistNow && !locked.touchAssistNow.isSelectionBarVisible && !locked.quickPillNow.visible);
    hostLocked = NO;
    [locked unlock];
    show();
    assert(locked.touchAssistNow.isSelectionBarVisible);
    [locked lock];
    assert(!locked.touchAssistNow.isSelectionBarVisible);
}

// At the top over Apple's login window, whose field is in the lower half; at the bottom under the unlock page's own password field (W-489).
static void testLoginWindowPlace(void) {
    hostUser = 0;
    hostPageBlock = nil;
    TestKeyboard *login = [TestKeyboard new];
    TestScreen *s = login.testScreen = [TestScreen new];
    void (^const page)(enum OskPage) = ^(enum OskPage now) {
        hostPageState = now;
        if (hostPageBlock) hostPageBlock(5);
    };
    piano_island_host_shown = true;
    for (NSValue *size in @[[NSValue valueWithSize:NSMakeSize(1600, 1068)], [NSValue valueWithSize:NSMakeSize(1068, 1600)]]) {
        s.frame = s.visibleFrame = (NSRect){NSZeroPoint, size.sizeValue};
        page(OSK_PAGE_NONE);
        sendMode(OSK_ALWAYS);
        [login screenChanged];
        assert(login.isShown && login.isAtTop && NSMaxY(login.visibleKeyboardFrame) == NSMaxY(s.frame) - 45);
        // The page writes its word before piano-osk changes the mode, and again when the mode stays.
        page(OSK_PAGE_PAD), sendMode(OSK_MANUAL), finishSlide(login);
        assert(!login.isShown);
        page(OSK_PAGE_PASSWORD), sendMode(OSK_ALWAYS);
        assert(login.isShown && !login.isAtTop && NSMinY(login.visibleKeyboardFrame) == 0);
        [login screenChanged];
        assert(!login.isAtTop && NSMinY(login.visibleKeyboardFrame) == 0);
        // A key is down when the page goes and Apple's login window comes: it lifts.
        touch(login, @"one", keyOf(0x04));
        page(OSK_PAGE_NONE);
        assert(login.isShown && login.isAtTop && !login.handsNow->state.fingers[keyOf(0x04)]);
    }
    // The lock screen of a user's session is Apple's, whatever the login window behind it shows.
    hostUser = 501;
    hostPageBlock = nil;
    hostPageState = OSK_PAGE_PASSWORD;
    TestKeyboard *session = [TestKeyboard new];
    session.testScreen = s;
    sendMode(OSK_ALWAYS);
    assert(session.isShown && session.isAtTop);
    hostPageState = OSK_PAGE_NONE;
    piano_island_host_shown = false;
    [sent removeAllObjects];
}

int main(void) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        NSApp.activationPolicy = NSApplicationActivationPolicyProhibited;
        sent = [NSMutableArray new];
        NSArray *all = CFBridgingRelease(TISCreateInputSourceList((__bridge CFDictionaryRef)@{(__bridge id)kTISPropertyInputSourceID: @"com.apple.keylayout.ABC"}, true));
        NSData *abc = (__bridge NSData *)TISGetInputSourceProperty((__bridge TISInputSourceRef)all[0], kTISPropertyUnicodeKeyLayoutData);
        TestKeyboard *k = [TestKeyboard new];
        keyboard = k;
        k.ownLayout = YES;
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
        testWindowWithoutField(k);
        testEmptyFieldElsewhere(k);
        testPenWrites(k);
        testByHand(k);
        testModesFocusAndScreenshot(k, abc);
        testSplit(k, abc);
        testPlacedOnce(k);
        testScreenChanges(k);
        testFloatingPinchFlicksAndPill(k, abc);
        testLoginWindowAndLockedStart();
        testLoginWindowPlace();
        testFloatingPlaceKept();
        puts("touch keyboard PASS");
    }
    return 0;
}
