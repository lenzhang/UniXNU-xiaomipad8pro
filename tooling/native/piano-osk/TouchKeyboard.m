// SPDX-License-Identifier: BSD-2-Clause-Patent
// The on-screen keyboard, one in each login session and one at the login window, started by PianoHelper. It types as a HID keyboard.
// On a desktop it is an input method of the palette kind as well, which works beside the user's own and hears whenever the focus
// enters or leaves a client. Whether there is a real keyboard, or a locked screen, is piano-osk's business: it sets the mode.
// From onepluspad-2pro-macos 99d7077f, fe3b8042, ca2a842a and 99d2b9a1, userland/osk/TouchKeyboard.m (NOTICE).
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <InputMethodKit/InputMethodKit.h>
#import <IOKit/hid/IOHIDKeys.h>
#import <IOKit/hidsystem/IOHIDUserDevice.h>
#import <QuartzCore/QuartzCore.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <notify.h>
#include "OskPolicy.h"
#import "ScreenshotKeys.h"
#import "TouchBoard.h"
#include "TouchFocus.h"
#import "TouchLayout.h"

// From one field to the next the focus leaves and enters, up to 0.26 s apart on this tablet: the keyboard waits that long to lower.
static const NSTimeInterval kNextField = 0.3;
// The system ignores a caps lock shorter than 75 ms (IOHIDFamily IOHIDKeyboardFilter.mm, kCapsLockDelayMS).
static const NSTimeInterval kCapsLockHold = 0.1;
static const NSTimeInterval kSlide = 0.25;
// A finger that stays this long holds the key. A letter's own repeat, which would open the system's list of accents, has to be later.
static NSTimeInterval holdDelay(void) { return MAX(0.15, MIN(0.4, 0.8 * NSEvent.keyRepeatDelay)); }

static BOOL screenIsLocked(void) {
    NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    return [session[@"CGSSessionScreenIsLocked"] boolValue];
}

@interface NSEvent (PianoTouchKeyboard)
// Tells when a finger comes down in another process.
+ (id)addBackgroundTouchMonitorWithHandler:(void (^)(void))handler;
@end

// Exported by HIToolbox. TISEnableInputSource asks the user for an input method that is not the system's; option 2 enables it
// directly (macOS 27.3, TSMEnableInputSourceWithOptions).
extern OSStatus TISEnableInputSourceWithOptions(TISInputSourceRef source, uint32_t options);

// SkyLight's.
extern int SLSMainConnectionID(void);
extern uint64_t SLSSpaceCreate(int connection, int one, int zero);
extern CGError SLSSpaceSetAbsoluteLevel(int connection, uint64_t space, int level);
extern CGError SLSShowSpaces(int connection, CFArrayRef spaces);
extern CGError SLSSpaceAddWindowsAndRemoveFromSpaces(int connection, uint64_t space, CFArrayRef windows, int kinds);

// The lock screen is in a space at absolute level 300 (loginwindow, kSLSSpaceAbsoluteLevelScreenLock), before every window of
// the desktop's, whatever that window's own level.
static void putAboveLockScreen(NSArray<NSWindow *> *windows) {
    const int connection = SLSMainConnectionID();
    const uint64_t space = SLSSpaceCreate(connection, 1, 0);
    SLSSpaceSetAbsoluteLevel(connection, space, 400);
    SLSShowSpaces(connection, (__bridge CFArrayRef)@[@(space)]);
    SLSSpaceAddWindowsAndRemoveFromSpaces(connection, space, (__bridge CFArrayRef)[windows valueForKey:@"windowNumber"], 7);
}

static OSStatus selectAsInputMethod(void) {
    CFDictionaryRef ours = (__bridge CFDictionaryRef)@{(__bridge id)kTISPropertyBundleID: @TOUCH_KEYBOARD_ID};
    NSArray *sources = CFBridgingRelease(TISCreateInputSourceList(ours, true));
    if (!sources.count) {
        TISRegisterInputSource((__bridge CFURLRef)[NSURL fileURLWithPath:@TOUCH_KEYBOARD_APP]);
        sources = CFBridgingRelease(TISCreateInputSourceList(ours, true));
    }
    TISInputSourceRef source = (__bridge TISInputSourceRef)sources.firstObject;
    const OSStatus error = source ? TISEnableInputSourceWithOptions(source, 2) : paramErr;
    return error ? error : TISSelectInputSource(source);
}

@interface Keyboard : NSObject <CAAnimationDelegate, TouchBoardKeys>
- (void)enter:(id)controller client:(id<IMKTextInput>)client;
- (void)leave:(id)controller;
@end

static Keyboard *keyboard;

@interface TouchKeyboardController : IMKInputController
@end

@implementation TouchKeyboardController
- (void)activateServer:(id)sender {
    [keyboard enter:self client:sender];
}

- (void)deactivateServer:(id)sender {
    (void)sender;
    [keyboard leave:self];
}
@end

@implementation Keyboard {
    IMKServer *server;
    IOHIDUserDeviceRef device;
    id fingers, mice;  // the monitors of presses in other applications
    int modeToken, seenToken;
    TouchHands hands;
    NSTimeInterval since[kTouchKeyCount];
    unsigned holds;  // counts the presses, so that a later one ends the wait of the one before
    BOOL capsLock, composes;
    NSData *layout;
    NSArray<NSString *> *legends, *forms;
    NSDictionary<NSString *, NSData *> *strokes;  // made when a letter is first held

    NSStatusItem *item;
    // The whole keyboard or its left half, and the right half.
    NSArray<NSPanel *> *panels;
    NSArray<TouchBoard *> *boards;
    TouchBoard *heldBoard;
    BOOL split;  // wanted; in portrait it is whole all the same
    BOOL shown, atTop;

    OskRise rise;
    TouchFocus focus;  // its client is the controller (resolves two-client save panels and session away state)
    __weak IMKInputController *activeController;
    NSRect caret;      // where the client's text is, empty when it does not tell
    unsigned looks;    // still to come after a finger
}

- (instancetype)init {
    self = [super init];
    const BOOL desktop = getuid() != 0;  // PianoHelper runs the login window's as root
    if (desktop) {
        server = [[IMKServer alloc] initWithName:@TOUCH_KEYBOARD_ID "_Connection" bundleIdentifier:@TOUCH_KEYBOARD_ID];
        const OSStatus error = selectAsInputMethod();
        if (error) {
            // Without a device piano-osk takes the system's keyboard, and PianoHelper tries again.
            NSLog(@"not an input method: %d", (int)error);
            exit(1);
        }
    }
    [self publish];
    TouchBoard *left = [[TouchBoard alloc] initWithFrame:NSZeroRect];
    TouchBoard *right = [[TouchBoard alloc] initWithFrame:NSZeroRect];
    left.hands = right.hands = self;
    right.part = kTouchRightHalf;
    boards = @[left, right];
    panels = @[touchPanel(left), touchPanel(right)];
    putAboveLockScreen(panels);
    split = [NSUserDefaults.standardUserDefaults boolForKey:@"split"];

    if (desktop) {
        NSString *name = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleDisplayName"];
        item = [NSStatusBar.systemStatusBar statusItemWithLength:NSSquareStatusItemLength];
        item.button.image = [NSImage imageWithSystemSymbolName:@"keyboard" accessibilityDescription:name];
        item.button.toolTip = name;
        item.button.target = self;
        item.button.action = @selector(toggle);
    }

    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(screenChanged)
                                               name:NSApplicationDidChangeScreenParametersNotification object:nil];
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(letGo) name:NSApplicationWillTerminateNotification object:nil];
    NSNotificationCenter *workspace = NSWorkspace.sharedWorkspace.notificationCenter;
    [workspace addObserver:self selector:@selector(sleep) name:NSWorkspaceWillSleepNotification object:nil];
    [workspace addObserver:self selector:@selector(wake) name:NSWorkspaceDidWakeNotification object:nil];
    [workspace addObserver:self selector:@selector(resign) name:NSWorkspaceSessionDidResignActiveNotification object:nil];
    [workspace addObserver:self selector:@selector(resume) name:NSWorkspaceSessionDidBecomeActiveNotification object:nil];
    [workspace addObserver:self selector:@selector(tellSeen) name:NSWorkspaceScreensDidWakeNotification object:nil];
    [self listen:(__bridge NSString *)kTISNotifySelectedKeyboardInputSourceChanged with:@selector(sourceChanged)];
    [self listen:@"com.apple.screenIsLocked" with:@selector(lock)];
    [self listen:@"com.apple.screenIsUnlocked" with:@selector(unlock)];
    [self sourceChanged];
    fingers = [NSEvent addBackgroundTouchMonitorWithHandler:^{ [self touchedElsewhere]; }];
    // A pen comes as a mouse. A press while the focus is being looked at is what an application makes of the finger.
    mice = [NSEvent addGlobalMonitorForEventsMatchingMask:NSEventMaskLeftMouseDown handler:^(NSEvent *event) {
        if (event.subtype == NSEventSubtypeTabletPoint) [self touchedElsewhere];
        else if (!self->looks) osk_pressed(&self->rise, true);
    }];
    if (desktop) watchScreenshotKeys(^{ [self takeScreenshot]; });
    notify_register_check([NSString stringWithFormat:@OSK_SEEN_FORMAT, getuid()].UTF8String, &seenToken);
    notify_register_dispatch([NSString stringWithFormat:@OSK_MODE_FORMAT, getuid()].UTF8String, &modeToken, dispatch_get_main_queue(), ^(int token) {
        (void)token;
        [self readMode];
    });
    [self readMode];
    return self;
}

// AppKit holds these back from an application that is not active, and this one never is.
- (void)listen:(NSString *)name with:(SEL)selector {
    [NSDistributedNotificationCenter.defaultCenter addObserver:self selector:selector name:name object:nil
                                            suspensionBehavior:NSNotificationSuspensionBehaviorDeliverImmediately];
}

#pragma mark Keys

- (void)publish {
    NSDictionary *properties = @{
        @kIOHIDReportDescriptorKey: [NSData dataWithBytes:kTouchDescriptor length:sizeof(kTouchDescriptor)],
        @kIOHIDProductKey: @TOUCH_KEYBOARD_PRODUCT,
        // Every login session has a keyboard, and all of them see each other's.
        @kIOHIDSerialNumberKey: @(getuid()).stringValue,
        @kIOHIDBuiltInKey: @YES,
        // IOHIDEventDriver::parseKeyboardElement takes the Globe key only from a keyboard with this property.
        @"AppleVendorSupported": @YES,
    };
    device = IOHIDUserDeviceCreateWithProperties(NULL, (__bridge CFDictionaryRef)properties, IOHIDUserDeviceOptionsCreateOnActivate);
    if (!device) {
        NSLog(@"the system refused the HID keyboard");
        exit(1);
    }
    IOHIDUserDeviceRegisterSetReportBlock(device, ^(IOHIDReportType type, uint32_t identifier, const uint8_t *report, CFIndex length) {
        (void)type, (void)identifier;
        const BOOL lit = length > 0 && report[0] & 1;
        dispatch_async(dispatch_get_main_queue(), ^{
            self->capsLock = lit;
            self->strokes = nil;
            [self relabel];
        });
        return kIOReturnSuccess;
    });
    // Not the main queue: the system waits for the answer to a report, and the main thread may be waiting for an application.
    IOHIDUserDeviceSetDispatchQueue(device, dispatch_queue_create(TOUCH_KEYBOARD_ID, DISPATCH_QUEUE_SERIAL));
    IOHIDUserDeviceActivate(device);
}

- (void)send:(TouchQueue)out {
    for (unsigned i = 0; i < out.count; ++i)
        IOHIDUserDeviceHandleReportWithTimeStamp(device, mach_absolute_time(), (const uint8_t *)&out.report[i], sizeof(TouchReport));
}

- (void)press:(unsigned)key on:(TouchBoard *)board point:(NSPoint)p at:(NSTimeInterval)time {
    since[key] = time;
    if (kTouchKeys[key].usage == kTouchHide) return;
    heldBoard = board;
    const uint8_t before = hands.state.now.modifiers;
    // An input method has a use of its own for a letter that is held, and no accents.
    const BOOL holdable = kTouchKeys[key].usage == kTouchSpace || (!composes && kTouchKeys[key].mac != kTouchNoCode && !(before & 0xdd));
    [self send:touch_press(&hands, key, (float)p.x, (float)p.y, holdable)];
    [self showFrom:before];
    NSString *letter = legends[key];  // now: the press may have ended the shift of the key before
    const unsigned turn = ++holds;
    if (hands.kind == TOUCH_WAITS)
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(holdDelay() * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            if (self->holds == turn && self->hands.kind == TOUCH_WAITS) [self hold:letter];
        });
}

- (void)hold:(NSString *)letter {
    const uint8_t before = hands.state.now.modifiers;
    if (!strokes) strokes = touchStrokes(layout, capsLock);
    NSArray *all = touchForms(letter, strokes);
    TouchBoard *board = heldBoard ?: boards[0];
    const unsigned room = touch_form_room(hands.key, board.part);
    if (all.count > room) all = [all subarrayWithRange:NSMakeRange(0, room)];
    [self send:touch_held(&hands, (unsigned)all.count)];
    forms = hands.kind == TOUCH_ALTERNATES ? all : nil;
    [self showFrom:before];
}

- (void)move:(unsigned)key on:(TouchBoard *)board point:(NSPoint)p {
    const unsigned before = hands.chosen;
    [self send:touch_move(&hands, key, board.part, (float)p.x, (float)p.y, (float)board.bounds.size.width, (float)board.bounds.size.height)];
    if (hands.kind == TOUCH_ALTERNATES && hands.chosen != before) [board showHands:&hands capsLock:capsLock];
}

- (void)lift:(unsigned)key at:(NSTimeInterval)time {
    const NSTimeInterval held = time - since[key];
    // The time after which AppKit's press gesture takes a press for more than a click.
    const BOOL tapped = held < NSEvent.doubleClickInterval;
    if (kTouchKeys[key].usage == kTouchHide) {
        if (tapped) {
            rise.up = false;
        } else {
            split = !split;
            [NSUserDefaults.standardUserDefaults setBool:split forKey:@"split"];
            [self letGo];
        }
        [self settleAfter:0];
        return;
    }
    if (kTouchKeys[key].usage == kTouchCapsLock && held < kCapsLockHold)
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((kCapsLockHold - held) * NSEC_PER_SEC)), dispatch_get_main_queue(),
                       ^{ [self up:key tapped:tapped]; });
    else
        [self up:key tapped:tapped];
}

- (void)up:(unsigned)key tapped:(BOOL)tapped {
    const uint8_t before = hands.state.now.modifiers;
    NSData *form = hands.kind == TOUCH_ALTERNATES && hands.chosen < forms.count ? strokes[forms[hands.chosen]] : nil;
    [self send:touch_lift(&hands, key, tapped, form.bytes, (unsigned)(form.length / sizeof(TouchStroke)))];
    [self showFrom:before];
}

// As a real keyboard would: what the shortcut does stays the user's to set.
- (void)takeScreenshot {
    if (focus.away || screenIsLocked()) return;  // when locked or in another session, they are piano-osk's or that session's
    [self letGo];
    TouchReport reports[4];
    touch_shortcut(0x0a, 0x20, reports);  // left Shift and Command, and 3
    for (unsigned i = 0; i < 4; ++i)
        IOHIDUserDeviceHandleReportWithTimeStamp(device, mach_absolute_time(), (const uint8_t *)&reports[i], sizeof(TouchReport));
}

- (void)letGo {
    const uint8_t before = hands.state.now.modifiers;
    for (TouchBoard *board in boards) [board forgetFingers];
    [self send:touch_let_go(&hands)];
    [self showFrom:before];
}

- (void)showFrom:(uint8_t)modifiers {
    if (modifiers != hands.state.now.modifiers) [self relabel];
    for (TouchBoard *board in boards) [board showHands:&hands capsLock:capsLock];
    if (hands.kind != TOUCH_ALTERNATES && forms) {
        forms = nil;
        for (TouchBoard *board in boards) [board showForms:nil];
    } else if (hands.kind == TOUCH_ALTERNATES) {
        TouchBoard *active = heldBoard ?: boards[0];
        for (TouchBoard *board in boards) [board showForms:board == active ? forms : nil];
    }
}

- (void)sourceChanged {
    TISInputSourceRef source = TISCopyCurrentKeyboardInputSource();
    composes = !CFEqual(TISGetInputSourceProperty(source, kTISPropertyInputSourceType), kTISTypeKeyboardLayout);
    CFRelease(source);
    layout = touchCurrentLayout();
    strokes = nil;
    [self relabel];
}

- (void)relabel {
    const uint8_t down = hands.state.now.modifiers;
    // Bits 1 and 5, 2 and 6: the left and right shift and option.
    const UInt32 with = (down & 0x22 ? shiftKey : 0) | (down & 0x44 ? optionKey : 0);
    legends = touchLegends(layout, with | (capsLock ? alphaLock : 0));
    NSArray<NSString *> *upper = touchUpperLegends(layout, with);
    for (TouchBoard *board in boards) {
        [board showLegends:legends upper:upper];
        [board showHands:&hands capsLock:capsLock];
    }
}

#pragma mark Coming and going

// AppKit looks for a new text field after an event of the application's queue, and what a finger does never passes through that:
// a web page, one view with many fields, would keep the focus change to itself until the next key. An event without a meaning, the
// one a script launches a running application with, makes AppKit look. A tap ends before the press gesture takes it for more than
// a click, most of them long before that.
- (void)touchedElsewhere {
    if (focus.away) return;
    osk_pressed(&rise, false);
    if (rise.up != shown) [self settleAfter:0];
    if (rise.mode != OSK_AUTO) return;
    IMKInputController *controller = activeController;
    const BOOL asks = !rise.up && rise.text && controller != nil;
    const NSRange before = asks ? controller.client.selectedRange : NSMakeRange(NSNotFound, 0);
    for (NSNumber *after in @[@0.25, @(NSEvent.doubleClickInterval + 0.1)]) {
        ++looks;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(after.doubleValue * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            --self->looks;
            const pid_t front = NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
            NSAppleEventDescriptor *nothing = [NSAppleEventDescriptor
                appleEventWithEventClass:kASAppleScriptSuite eventID:kASLaunchEvent
                        targetDescriptor:[NSAppleEventDescriptor descriptorWithProcessIdentifier:front]
                                returnID:kAutoGenerateReturnID transactionID:kAnyTransactionID];
            [nothing sendEventWithOptions:NSAppleEventSendNoReply | NSAppleEventSendNeverInteract timeout:0 error:nil];
            if (!asks || self->rise.up || !controller || self->activeController != controller) return;
            const NSRange now = controller.client.selectedRange;
            osk_looked(&self->rise, now.length != 0, !NSEqualRanges(now, before), !controller.client.length);
            if (self->rise.up) [self settleAfter:0];
        });
    }
}

- (void)enter:(id)controller client:(id<IMKTextInput>)client {
    touch_enter(&focus, (__bridge const void *)controller);
    // The client is still busy with the focus change it reports.
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self->focus.last != (__bridge const void *)controller) return;
        const bool text = touch_takes_text(client.length == INT_MAX,
                                           [client.validAttributesForMarkedText containsObject:@"__NSUsesFloatingInputWindow"]);
        if (!touch_learn(&self->focus, (__bridge const void *)controller, text)) return;
        self->activeController = controller;
        self->caret = NSZeroRect;
        [client attributesForCharacterIndex:0 lineHeightRectangle:&self->caret];
        osk_focused(&self->rise, self->focus.takesText);
        [self settleAfter:self->rise.up ? 0 : kNextField];
    });
}

- (void)leave:(id)controller {
    if (!touch_leave(&focus, (__bridge const void *)controller)) return;
    activeController = nil;
    caret = NSZeroRect;
    osk_focused(&rise, false);
    [self settleAfter:rise.up ? 0 : kNextField];
}

- (void)toggle {
    rise.up = !rise.up;
    [self settleAfter:0];
}

- (void)readMode {
    uint64_t asked = 0;
    notify_get_state(modeToken, &asked);
    osk_set_mode(&rise, (enum OskMode)(asked & OSK_MODE_BITS));
    [self letGo];
    [self settleAfter:0];
    // The slide up, and the lock screen's own coming.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self tellSeen]; });
}

// To piano-osk, which takes the system's keyboard for one that does not show: the window list is in order from the front.
- (void)tellSeen {
    uint64_t asked = 0;
    notify_get_state(modeToken, &asked);
    if (focus.away || !shown || rise.mode != OSK_ALWAYS || rise.mode != (asked & OSK_MODE_BITS)) return;
    for (NSDictionary *window in CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID))) {
        if ([window[(__bridge id)kCGWindowOwnerName] isEqual:@"loginwindow"]) return;
        if ([window[(__bridge id)kCGWindowNumber] integerValue] != panels[0].windowNumber) continue;
        notify_set_state(seenToken, asked);
        notify_post([NSString stringWithFormat:@OSK_SEEN_FORMAT, getuid()].UTF8String);
        return;
    }
}

// The window stands above the lock screen: while asleep or in another user's session it goes at once, without a slide, and takes no touch.
- (void)leaveDesktop:(enum TouchAway)why {
    focus.away |= why;
    for (TouchBoard *board in boards) board.deaf = YES;
    [self takeAway];
}

- (void)returnToDesktop:(enum TouchAway)why {
    focus.away &= ~(unsigned)why;
    for (TouchBoard *board in boards) board.deaf = focus.away != 0;
    [self settleAfter:0];
    if (!focus.away) [self tellSeen];
}

// Beside a physical keyboard (OSK_MANUAL) or before piano-osk asks for OSK_ALWAYS, a desktop keyboard drops at once on lock.
- (void)lock {
    if (rise.mode != OSK_ALWAYS) {
        rise.up = false;
        [self takeAway];
    } else {
        [self letGo];
        [self settleAfter:0];
    }
}
- (void)unlock {
    [self letGo];
    [self settleAfter:0];
}
- (void)sleep { [self leaveDesktop:TOUCH_ASLEEP]; }
- (void)wake {
    if (screenIsLocked() && rise.mode != OSK_ALWAYS) rise.up = false;
    [self returnToDesktop:TOUCH_ASLEEP];
}
- (void)resign { [self leaveDesktop:TOUCH_OTHER_SESSION]; }
- (void)resume { [self returnToDesktop:TOUCH_OTHER_SESSION]; }

- (void)takeAway {
    shown = NO;
    for (TouchBoard *board in boards) {
        [board.window orderOut:nil];
        [board.superview.layer removeAnimationForKey:@"slide"];
    }
    [self letGo];
}

- (void)screenChanged {
    [self letGo];
    [self settleAfter:0];
}

- (void)settleAfter:(NSTimeInterval)delay {
    NSScreen *screen = NSScreen.screens.firstObject;
    for (NSScreen *s in NSScreen.screens)
        if (CGDisplayIsBuiltin([s.deviceDescription[@"NSScreenNumber"] unsignedIntValue])) screen = s;
    const BOOL raise = screen && !focus.away && rise.up;
    if (raise) {
        NSRect place = screen.frame;
        const CGFloat across = place.size.width, tall = place.size.height;
        const BOOL halves = split && across > tall;
        place.size.height = touch_height((float)(halves ? tall : across), (float)tall);
        // Not over the password, which is in the lower half. A caret may have no width, and then intersects nothing.
        atTop = rise.mode == OSK_ALWAYS ||
                (!NSEqualRects(caret, NSZeroRect) && NSIntersectsRect(NSInsetRect(caret, -1, -1), place));
        if (atTop) place.origin.y = NSMaxY(screen.visibleFrame) - place.size.height;
        boards[0].part = halves ? kTouchLeftHalf : kTouchWhole;
        boards[1].part = kTouchRightHalf;
        if (halves) place.size.width = tall * kTouchPartQuarters[kTouchLeftHalf] / kTouchRowQuarters;
        [panels[0] setFrame:place display:YES];
        place.size.width = tall * kTouchPartQuarters[kTouchRightHalf] / kTouchRowQuarters;
        place.origin.x = NSMaxX(screen.frame) - place.size.width;
        [panels[1] setFrame:place display:YES];
        if (shown && !halves) [panels[1] orderOut:nil];
        else if (shown) [panels[1] orderFrontRegardless];
    }
    if (raise == shown) return;
    shown = raise;

    for (TouchBoard *board in boards) {
        CALayer *layer = board.superview.layer;  // the backdrop with its keys
        const CGFloat height = board.window.frame.size.height;
        const CGFloat below = layer.superlayer.contentsAreFlipped ? height : -height;
        const CGFloat away = atTop ? -below : below;
        CABasicAnimation *slide = [CABasicAnimation animationWithKeyPath:@"transform.translation.y"];
        slide.fromValue = [layer animationForKey:@"slide"] ? [layer.presentationLayer valueForKeyPath:slide.keyPath] : @(shown ? away : 0);
        slide.toValue = @(shown ? 0 : away);
        slide.duration = kSlide;
        slide.timingFunction = [CAMediaTimingFunction functionWithControlPoints:0.2 :0.8 :0.3 :1];
        slide.beginTime = [layer convertTime:CACurrentMediaTime() fromLayer:nil] + delay;
        slide.fillMode = kCAFillModeBoth;
        slide.removedOnCompletion = shown;
        slide.delegate = self;
        [layer addAnimation:slide forKey:@"slide"];
        // Before the slide is there, the window would show the keyboard already up.
        if (shown && (board == boards[0] || boards[0].part == kTouchLeftHalf)) [board.window orderFrontRegardless];
    }
}

- (void)animationDidStop:(CAAnimation *)slide finished:(BOOL)finished {
    (void)finished;
    // Only the slide down stays when it is over.
    if (slide.removedOnCompletion || shown) return;
    [self takeAway];
}
@end

// Where the running keyboard has its keys, in points from the top left corner of the main display, for a test to touch them. The
// halves are two windows.
static int printLayout(void) {
    CGDirectDisplayID displays[8];
    uint32_t count = 0;
    CGGetActiveDisplayList(8, displays, &count);
    for (uint32_t i = 0; i < count; ++i) {
        const CGRect r = CGDisplayBounds(displays[i]);
        if (!CGDisplayIsBuiltin(displays[i])) continue;
        printf("display %g %g %g %g rotation %g\n", r.origin.x, r.origin.y, r.size.width, r.size.height,
               CGDisplayRotation(displays[i]));
    }
    NSData *layout = touchCurrentLayout();
    NSArray *plain = touchLegends(layout, 0), *shifted = touchLegends(layout, shiftKey);
    unsigned found = 0;
    CGRect at[2] = {CGRectZero, CGRectZero};
    for (NSDictionary *window in CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID))) {
        const pid_t owner = [window[(__bridge id)kCGWindowOwnerPID] intValue];
        if (found < 2 && [window[(__bridge id)kCGWindowLayer] intValue] == kCGAssistiveTechHighWindowLevel &&
            [[NSRunningApplication runningApplicationWithProcessIdentifier:owner].bundleIdentifier isEqual:@TOUCH_KEYBOARD_ID])
            CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)window[(__bridge id)kCGWindowBounds], &at[found++]);
    }
    for (unsigned i = 0; i < found; ++i) {
        const TouchPart part = found == 1 ? kTouchWhole : at[i].origin.x < at[1 - i].origin.x ? kTouchLeftHalf : kTouchRightHalf;
        printf("keyboard %g %g %g %g\n", at[i].origin.x, at[i].origin.y, at[i].size.width, at[i].size.height);
        for (unsigned key = 0; key < kTouchKeyCount; ++key) {
            const TouchRect r = touch_rect(key, part, (float)at[i].size.width, (float)at[i].size.height);
            if (!r.w) continue;
            printf("key %#x %.1f %.1f %s %s\n", kTouchKeys[key].usage, at[i].origin.x + r.x + r.w / 2, at[i].origin.y + r.y + r.h / 2,
                   [plain[key] UTF8String], [shifted[key] UTF8String]);
        }
    }
    if (found) return 0;
    puts("keyboard hidden");
    return 1;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "--layout")) return printLayout();
        // PianoHelper starts it, and the text input system may have before: the second waits here, to take over when the first ends.
        NSString *lock = [NSTemporaryDirectory() stringByAppendingPathComponent:@TOUCH_KEYBOARD_ID];
        open(lock.fileSystemRepresentation, O_CREAT | O_EXLOCK | O_CLOEXEC, 0600);
        [NSApplication sharedApplication];
        keyboard = [Keyboard new];
        [NSApp run];
    }
}
