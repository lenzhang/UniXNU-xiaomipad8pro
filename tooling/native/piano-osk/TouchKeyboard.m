// SPDX-License-Identifier: BSD-2-Clause-Patent
// The desktop's on-screen keyboard. The system runs it as an input method of the palette kind, which works beside the user's own
// input method and hears whenever the focus enters or leaves a client: it rises where text can go, and types as a HID keyboard.
// Whether there is a real keyboard, and the login window and lock screen, are piano-osk's business. From onepluspad-2pro-macos
// 99d7077f, userland/osk/TouchKeyboard.m (NOTICE).
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <InputMethodKit/InputMethodKit.h>
#import <IOKit/hid/IOHIDKeys.h>
#import <IOKit/hidsystem/IOHIDUserDevice.h>
#import <QuartzCore/QuartzCore.h>
#include <mach/mach_time.h>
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
    id elsewhere;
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

    TouchFocus focus;  // its client is the controller
    NSRect caret;      // where the client's text is, empty when it does not tell
}

- (instancetype)init {
    self = [super init];
    [self publish];
    TouchBoard *left = [[TouchBoard alloc] initWithFrame:NSZeroRect];
    TouchBoard *right = [[TouchBoard alloc] initWithFrame:NSZeroRect];
    left.hands = right.hands = self;
    right.part = kTouchRightHalf;
    boards = @[left, right];
    panels = @[touchPanel(left), touchPanel(right)];
    split = [NSUserDefaults.standardUserDefaults boolForKey:@"split"];

    NSString *name = [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleDisplayName"];
    item = [NSStatusBar.systemStatusBar statusItemWithLength:NSSquareStatusItemLength];
    item.button.image = [NSImage imageWithSystemSymbolName:@"keyboard" accessibilityDescription:name];
    item.button.toolTip = name;
    item.button.target = self;
    item.button.action = @selector(toggle);

    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(screenChanged)
                                               name:NSApplicationDidChangeScreenParametersNotification object:nil];
    // Release held keys if piano-osk ends this process on lock with a physical keyboard.
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(letGo) name:NSApplicationWillTerminateNotification object:nil];
    NSNotificationCenter *workspace = NSWorkspace.sharedWorkspace.notificationCenter;
    [workspace addObserver:self selector:@selector(sleep) name:NSWorkspaceWillSleepNotification object:nil];
    [workspace addObserver:self selector:@selector(wake) name:NSWorkspaceDidWakeNotification object:nil];
    [workspace addObserver:self selector:@selector(resign) name:NSWorkspaceSessionDidResignActiveNotification object:nil];
    [workspace addObserver:self selector:@selector(resume) name:NSWorkspaceSessionDidBecomeActiveNotification object:nil];
    [self listen:(__bridge NSString *)kTISNotifySelectedKeyboardInputSourceChanged with:@selector(sourceChanged)];
    [self listen:@"com.apple.screenIsLocked" with:@selector(lock)];
    [self listen:@"com.apple.screenIsUnlocked" with:@selector(unlock)];
    if (screenIsLocked()) [self lock];
    [self sourceChanged];
    elsewhere = [NSEvent addBackgroundTouchMonitorWithHandler:^{ [self touchedElsewhere]; }];
    server = [[IMKServer alloc] initWithName:@TOUCH_KEYBOARD_ID "_Connection" bundleIdentifier:@TOUCH_KEYBOARD_ID];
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
            focus.choice = TOUCH_LOWER;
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
    for (NSNumber *after in @[@0.25, @(NSEvent.doubleClickInterval + 0.1)])
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(after.doubleValue * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            const pid_t front = NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
            NSAppleEventDescriptor *nothing = [NSAppleEventDescriptor
                appleEventWithEventClass:kASAppleScriptSuite eventID:kASLaunchEvent
                        targetDescriptor:[NSAppleEventDescriptor descriptorWithProcessIdentifier:front]
                                returnID:kAutoGenerateReturnID transactionID:kAnyTransactionID];
            [nothing sendEventWithOptions:NSAppleEventSendNoReply | NSAppleEventSendNeverInteract timeout:0 error:nil];
        });
}

- (void)enter:(id)controller client:(id<IMKTextInput>)client {
    touch_enter(&focus, (__bridge const void *)controller);
    // The client is still busy with the focus change it reports.
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self->focus.last != (__bridge const void *)controller) return;
        const bool text = touch_takes_text(client.length == INT_MAX,
                                           [client.validAttributesForMarkedText containsObject:@"__NSUsesFloatingInputWindow"]);
        if (!touch_learn(&self->focus, (__bridge const void *)controller, text)) return;
        self->caret = NSZeroRect;
        [client attributesForCharacterIndex:0 lineHeightRectangle:&self->caret];
        [self settleAfter:0];
    });
}

- (void)leave:(id)controller {
    if (!touch_leave(&focus, (__bridge const void *)controller)) return;
    caret = NSZeroRect;
    [self settleAfter:kNextField];
}

- (void)toggle {
    focus.choice = shown ? TOUCH_LOWER : TOUCH_RAISE;
    [self settleAfter:0];
}

// The window stands above the lock screen: it goes at once and not with a slide, and takes no touch from here on.
- (void)leaveDesktop:(enum TouchAway)why {
    focus.away |= why;
    for (TouchBoard *board in boards) board.deaf = YES;
    [self takeAway];
}

- (void)returnToDesktop:(enum TouchAway)why {
    focus.away &= ~(unsigned)why;
    // The screen may have locked meanwhile, and the word of that come after this one.
    if (why != TOUCH_LOCKED && screenIsLocked()) focus.away |= TOUCH_LOCKED;
    for (TouchBoard *board in boards) board.deaf = focus.away != 0;
    [self settleAfter:0];
}

- (void)lock { [self leaveDesktop:TOUCH_LOCKED]; }
- (void)unlock { [self returnToDesktop:TOUCH_LOCKED]; }
- (void)sleep { [self leaveDesktop:TOUCH_ASLEEP]; }
- (void)wake { [self returnToDesktop:TOUCH_ASLEEP]; }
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
    const BOOL raise = screen && touch_is_up(&focus);
    if (raise) {
        NSRect place = screen.frame;
        const CGFloat across = place.size.width, tall = place.size.height;
        const BOOL halves = split && across > tall;
        place.size.height = touch_height((float)(halves ? tall : across), (float)tall);
        // A caret may have no width, and then intersects nothing.
        atTop = !NSEqualRects(caret, NSZeroRect) && NSIntersectsRect(NSInsetRect(caret, -1, -1), place);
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
        [NSApplication sharedApplication];
        keyboard = [Keyboard new];
        [NSApp run];
    }
}
