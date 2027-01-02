// SPDX-License-Identifier: BSD-2-Clause-Patent
// The on-screen keyboard, one in each login session and one at the login window, started by PianoHelper. It types as a HID keyboard.
// On a desktop it is an input method of the palette kind as well, which works beside the user's own and hears whenever the focus
// enters or leaves a client. Whether there is a real keyboard, or a locked screen, is piano-osk's business: it sets the mode.
// From onepluspad-2pro-macos 99d7077f, fe3b8042, ca2a842a and 99d2b9a1, userland/osk/TouchKeyboard.m (NOTICE).
// Floating pinch mini keyboard, downward key flicks, collapsed quick pill and desktop touch selection / fullscreen assist adapted from
// GuangYiDing/OPPO-Pad-Mini-macOS-Release c35cf89582a94cb484649b448839ea98672d941d (NOTICE).
#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <InputMethodKit/InputMethodKit.h>
#import <IOKit/hid/IOHIDKeys.h>
#import <IOKit/hidsystem/IOHIDUserDevice.h>
#import <QuartzCore/QuartzCore.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <notify.h>
#include "IslandStrip.h"
#include "OskPolicy.h"
#import "PenButtonWatch.h"
#include "PenPolicy.h"
#import "ScreenshotKeys.h"
#import "TouchAssistObjc.h"
#import "TouchBoard.h"
#include "TouchFocus.h"
#import "TouchLayout.h"
#include "TouchMini.h"

// From one field to the next the focus leaves and enters, up to 0.26 s apart on this tablet: the keyboard waits that long to lower.
static const NSTimeInterval kNextField = 0.3;
// The system ignores a caps lock shorter than 75 ms (IOHIDFamily IOHIDKeyboardFilter.mm, kCapsLockDelayMS).
static const NSTimeInterval kCapsLockHold = 0.1;
static const NSTimeInterval kSlide = 0.25;
// The menu bar icon where it is the only way to the keyboard: with macOS's 16 points around it 52, which are 7.7 mm on this screen, as
// Android asks of anything to be touched (48 dp, 7.6 mm). A square one has 38, 5.6 mm (measured on macOS 27.2).
static const CGFloat kByHandIcon = 36;
// A finger that stays this long holds the key. A letter's own repeat, which would open the system's list of accents, has to be later.
static NSTimeInterval holdDelay(void) { return MAX(0.15, MIN(0.4, 0.8 * NSEvent.keyRepeatDelay)); }

static BOOL screenIsLocked(void) {
    NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    return [session[@"CGSSessionScreenIsLocked"] boolValue];
}

static TouchRect rectToTouch(NSRect r) {
    return (TouchRect){(float)r.origin.x, (float)r.origin.y, (float)r.size.width, (float)r.size.height};
}

static NSRect rectFromTouch(TouchRect r) {
    return NSMakeRect(r.x, r.y, r.w, r.h);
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
    BOOL desktopSession;
    IMKServer *server;
    IOHIDUserDeviceRef device;
    id fingers, mice;  // the monitors of presses in other applications
    int modeToken, userModeToken, setModeToken;
    int pageToken;  // the unlock page's word, at the login window alone
    uint64_t lastUserModeState, lastSetModeState;
    NSString *lastPublishedMode;
    TouchHands hands;
    NSTimeInterval since[kTouchKeyCount];
    unsigned holds;  // counts the presses, so that a later one ends the wait of the one before
    BOOL capsLock, composes;
    NSData *layout;
    NSArray<NSString *> *legends, *flickLegends, *forms;
    NSDictionary<NSString *, NSData *> *strokes;  // made when a letter is held or flicked

    NSStatusItem *item;
    BOOL byHand;  // the user wants the item alone to raise the keyboard on the desktop
    // The whole keyboard or its left half, and the right half.
    NSArray<NSPanel *> *panels;
    NSArray<TouchBoard *> *boards;
    TouchBoard *heldBoard;
    BOOL split;     // wanted; in portrait it is whole all the same
    BOOL floating;  // draggable floating mini keyboard (~380-440 pt wide)
    BOOL hasFloatingFrame;
    NSRect floatingFrame;
    NSRect lastVisibleFrame;
    BOOL quickPillEnabled;
    PianoQuickPill *quickPill;
    PianoTouchAssist *touchAssist;
    BOOL shown, atTop;

    OskRise rise;
    TouchFocus focus;  // its client is the controller (resolves two-client save panels and session away state)
    __weak IMKInputController *activeController, *behindController;
    NSRect caret;      // where the client's text is, empty when it does not tell
    OskPen pen;
    unsigned contacts;   // the pen's: the next one ends the looks after a tap
    NSRange selected;    // the client's, for the pen's next tap to compare with: at a touch nobody knows yet whether it will be a stroke
    BOOL selectedKnown;  // and no stroke has been there since
    unsigned looks;      // still to come after a finger or a tap of the pen
}

- (instancetype)init {
    self = [super init];
    const BOOL desktop = getuid() >= kTouchFirstUserId;  // PianoHelper runs the login window's as root
    desktopSession = desktop;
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
    left.other = right, right.other = left;
    boards = @[left, right];
    panels = @[touchPanel(left), touchPanel(right)];
    putAboveLockScreen(panels);
    split = [NSUserDefaults.standardUserDefaults boolForKey:@"split"];
    floating = [NSUserDefaults.standardUserDefaults boolForKey:@"floating"];
    quickPillEnabled = ![NSUserDefaults.standardUserDefaults boolForKey:@"quickPillOff"];
    floatingFrame = NSRectFromString([NSUserDefaults.standardUserDefaults stringForKey:@"floatingFrame"] ?: @"");
    hasFloatingFrame = !NSIsEmptyRect(floatingFrame);
    [self syncExternalPreferences];
    [self publishExternalPreferences];

    if (desktop) {
        __weak typeof(self) weakSelf = self;
        quickPill = [PianoQuickPill new];
        quickPill.onAction = ^(TouchPillAction action) {
            [weakSelf handleQuickPillAction:action];
        };
#ifdef PIANO_OSK_HOST_TEST
        const BOOL liveAssist = NO;
#else
        const BOOL liveAssist = YES;
#endif
        touchAssist = [[PianoTouchAssist alloc] initWithLiveMonitors:liveAssist];
        touchAssist.sendShortcut = ^(uint8_t modifiers, uint8_t usage) {
            [weakSelf sendShortcutMods:modifiers usage:usage];
        };
        touchAssist.keyboardFrameProvider = ^NSRect{
            return [weakSelf visibleKeyboardFrame];
        };
        if (screenIsLocked()) [touchAssist setSessionAway:YES];  // started again behind the lock screen: no notification tells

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
    [self listen:(__bridge NSString *)kTISNotifySelectedKeyboardInputSourceChanged with:@selector(sourceChanged)];
    [self listen:@"com.apple.screenIsLocked" with:@selector(lock)];
    [self listen:@"com.apple.screenIsUnlocked" with:@selector(unlock)];
    [self listen:@PIANO_OSK_SET_MODE_NOTIFY with:@selector(userModeNotification:)];
    [self listen:@PIANO_OSK_MODE_NOTIFY with:@selector(userModeNotification:)];
    [self sourceChanged];
    fingers = [NSEvent addBackgroundTouchMonitorWithHandler:^{ [self touchedElsewhere]; }];
    // A pen comes as a mouse. A press while the focus is being looked at is what an application makes of the finger.
    const NSEventMask presses = NSEventMaskLeftMouseDown | NSEventMaskLeftMouseUp | NSEventMaskTabletProximity;
    mice = [NSEvent addGlobalMonitorForEventsMatchingMask:presses handler:^(NSEvent *event) {
        if (event.type == NSEventTypeTabletProximity) [self penRanged:event.enteringProximity];
        else if (event.subtype == NSEventSubtypeTabletPoint) [self penTouched:event];
        else if (event.type == NSEventTypeLeftMouseDown && !self->looks) osk_pressed(&self->rise, true);
    }];
    if (desktop) watchScreenshotKeys(^{ [self takeScreenshot]; });
    if (desktop) watchPenButtons(^(PenAction action) { [self penButton:action]; });
    // Register user/PianoMonitor mode tokens before OSK_MODE_FORMAT so stand-ins without name routing still bind OSK_MODE_FORMAT last.
    if (desktop) {
        notify_register_dispatch(PIANO_OSK_SET_MODE_NOTIFY, &setModeToken, dispatch_get_main_queue(), ^(int token) {
            [self handleUserModeDarwinToken:token lastState:&self->lastSetModeState];
        });
        notify_register_dispatch(PIANO_OSK_MODE_NOTIFY, &userModeToken, dispatch_get_main_queue(), ^(int token) {
            [self handleUserModeDarwinToken:token lastState:&self->lastUserModeState];
        });
    }
    pageToken = NOTIFY_TOKEN_INVALID;
    // The mode stays when Apple's login window takes the place of our password field, and the other way round.
    if (!desktop) notify_register_dispatch(OSK_PAGE_NAME, &pageToken, dispatch_get_main_queue(), ^(int token) {
        (void)token;
        [self letGo];
        [self settleAfter:0];
    });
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

- (NSScreen *)builtinScreen {
    NSScreen *screen = NSScreen.screens.firstObject;
    for (NSScreen *s in NSScreen.screens)
        if (CGDisplayIsBuiltin([s.deviceDescription[@"NSScreenNumber"] unsignedIntValue])) screen = s;
    return screen;
}

- (NSRect)visibleKeyboardFrame {
    if (!shown) return NSZeroRect;
    if (boards[0].part == kTouchLeftHalf && panels.count > 1) return NSUnionRect(panels[0].frame, panels[1].frame);
    return panels[0].frame;
}

#pragma mark Mode IPC & Quick Pill

- (void)readPreferencesFromDomain:(CFStringRef)domain {
    CFPreferencesAppSynchronize(domain);
    Boolean valid = false;
    const Boolean extFloat = CFPreferencesGetAppBooleanValue(CFSTR("floating"), domain, &valid);
    if (valid) floating = extFloat != false;
    const Boolean extSplit = CFPreferencesGetAppBooleanValue(CFSTR("split"), domain, &valid);
    if (valid) split = extSplit != false;
    const Boolean extPill = CFPreferencesGetAppBooleanValue(CFSTR("quickPill"), domain, &valid);
    if (valid) quickPillEnabled = extPill != false;

    // Check string modeName / mode FIRST ("docked" | "split" | "floating" | "collapsed"), then numeric 0/1/2/3.
    TouchModeCmd parsed = TOUCH_CMD_SYNC_PREFS;
    BOOL matched = NO;
    CFTypeRef modeNameVal = CFPreferencesCopyAppValue(CFSTR("modeName"), domain);
    if (modeNameVal) {
        if (CFGetTypeID(modeNameVal) == CFStringGetTypeID()) {
            matched = touch_parse_mode_string([(__bridge NSString *)modeNameVal UTF8String], &parsed);
        }
        CFRelease(modeNameVal);
    }
    CFTypeRef modeVal = CFPreferencesCopyAppValue(CFSTR("mode"), domain);
    if (modeVal) {
        if (!matched && CFGetTypeID(modeVal) == CFStringGetTypeID()) {
            matched = touch_parse_mode_string([(__bridge NSString *)modeVal UTF8String], &parsed);
        } else if (!matched && CFGetTypeID(modeVal) == CFNumberGetTypeID()) {
            long code = 0;
            if (CFNumberGetValue((CFNumberRef)modeVal, kCFNumberLongType, &code))
                matched = touch_parse_mode_code(code, &parsed);
        }
        CFRelease(modeVal);
    }
    if (!matched) {
        CFTypeRef codeVal = CFPreferencesCopyAppValue(CFSTR("modeCode"), domain);
        if (codeVal) {
            if (CFGetTypeID(codeVal) == CFNumberGetTypeID()) {
                long code = 0;
                if (CFNumberGetValue((CFNumberRef)codeVal, kCFNumberLongType, &code))
                    matched = touch_parse_mode_code(code, &parsed);
            }
            CFRelease(codeVal);
        }
    }
    if (matched) {
        if (parsed == TOUCH_CMD_DOCKED) { floating = NO; split = NO; }
        else if (parsed == TOUCH_CMD_SPLIT) { floating = NO; split = YES; }
        else if (parsed == TOUCH_CMD_FLOATING) { floating = YES; split = NO; }
        else if (parsed == TOUCH_CMD_MINIMIZE_TO_PILL) { rise.up = false; }
    }
}

- (void)syncExternalPreferences {
    [self readPreferencesFromDomain:CFSTR(PIANO_OSK_PREF_DOMAIN)];
    [self readPreferencesFromDomain:CFSTR(PIANO_OSK_SHARED_PREF_DOMAIN)];
}

- (void)publishExternalPreferences {
    NSString *modeStr = @(touch_mode_name(floating, split));
    NSNumber *modeCode = @((int)touch_display_mode(floating, split));
    lastPublishedMode = modeStr;
    [NSUserDefaults.standardUserDefaults setBool:floating forKey:@"floating"];
    [NSUserDefaults.standardUserDefaults setBool:split forKey:@"split"];
    [NSUserDefaults.standardUserDefaults setBool:!quickPillEnabled forKey:@"quickPillOff"];

    const CFStringRef domains[2] = {CFSTR(PIANO_OSK_SHARED_PREF_DOMAIN), CFSTR(PIANO_OSK_PREF_DOMAIN)};
    for (unsigned i = 0; i < 2; ++i) {
        CFPreferencesSetAppValue(CFSTR("mode"), (__bridge CFStringRef)modeStr, domains[i]);
        CFPreferencesSetAppValue(CFSTR("modeName"), (__bridge CFStringRef)modeStr, domains[i]);
        CFPreferencesSetAppValue(CFSTR("modeCode"), (__bridge CFNumberRef)modeCode, domains[i]);
        CFPreferencesSetAppValue(CFSTR("floating"), floating ? kCFBooleanTrue : kCFBooleanFalse, domains[i]);
        CFPreferencesSetAppValue(CFSTR("split"), split ? kCFBooleanTrue : kCFBooleanFalse, domains[i]);
        CFPreferencesSetAppValue(CFSTR("collapsed"), (!rise.up && focus.takesText) ? kCFBooleanTrue : kCFBooleanFalse, domains[i]);
        CFPreferencesSetAppValue(CFSTR("quickPill"), quickPillEnabled ? kCFBooleanTrue : kCFBooleanFalse, domains[i]);
        CFPreferencesAppSynchronize(domains[i]);
    }
}

- (void)handleUserModeDarwinToken:(int)token lastState:(uint64_t *)lastState {
    uint64_t state = 0;
    notify_get_state(token, &state);
    const uint64_t prev = *lastState;
    *lastState = state;
    if (state == 0 && prev == 0) {
        // Distinguish notifyutil -p after `defaults write com.piano.osk mode ...` from explicit notify_set_state(..., 0).
        CFPreferencesAppSynchronize(CFSTR(PIANO_OSK_SHARED_PREF_DOMAIN));
        CFTypeRef ext = CFPreferencesCopyAppValue(CFSTR("mode"), CFSTR(PIANO_OSK_SHARED_PREF_DOMAIN));
        BOOL changedExternally = NO;
        if (ext) {
            if (CFGetTypeID(ext) == CFStringGetTypeID() && lastPublishedMode &&
                ![(__bridge NSString *)ext isEqualToString:lastPublishedMode]) {
                changedExternally = YES;
            }
            CFRelease(ext);
        }
        if (changedExternally) {
            [self applyModeCommand:TOUCH_CMD_SYNC_PREFS];
            return;
        }
    }
    [self applyModeCommand:touch_parse_mode_state(state)];
}

- (void)applyModeCommand:(TouchModeCmd)cmd {
    [self letGo];
    switch (cmd) {
        case TOUCH_CMD_SYNC_PREFS:
            split = [NSUserDefaults.standardUserDefaults boolForKey:@"split"];
            floating = [NSUserDefaults.standardUserDefaults boolForKey:@"floating"];
            quickPillEnabled = ![NSUserDefaults.standardUserDefaults boolForKey:@"quickPillOff"];
            [self syncExternalPreferences];
            break;
        case TOUCH_CMD_DOCKED:
            floating = NO;
            split = NO;
            rise.up = true;
            break;
        case TOUCH_CMD_FLOATING:
            floating = YES;
            split = NO;
            rise.up = true;
            break;
        case TOUCH_CMD_SPLIT:
            floating = NO;
            split = YES;
            rise.up = true;
            break;
        case TOUCH_CMD_TOGGLE_FLOATING:
            floating = !floating;
            if (floating) {
                split = NO;
                rise.up = true;
            }
            break;
        case TOUCH_CMD_MINIMIZE_TO_PILL:
            rise.up = false;
            break;
        case TOUCH_CMD_RESTORE_KEYBOARD:
            rise.up = true;
            break;
        case TOUCH_CMD_PILL_ENABLE:
            quickPillEnabled = YES;
            break;
        case TOUCH_CMD_PILL_DISABLE:
            quickPillEnabled = NO;
            break;
    }
    [self publishExternalPreferences];
    [self settleAfter:0];
}

- (void)userModeNotification:(NSNotification *)note {
    NSDictionary *info = note.userInfo;
    if ([info[@"quickPill"] respondsToSelector:@selector(boolValue)]) {
        quickPillEnabled = [info[@"quickPill"] boolValue];
    } else if ([info[@"pillEnabled"] respondsToSelector:@selector(boolValue)]) {
        quickPillEnabled = [info[@"pillEnabled"] boolValue];
    }

    // 1. Check string mode names FIRST ("docked" | "split" | "floating" | "collapsed" | ...).
    TouchModeCmd cmd = TOUCH_CMD_SYNC_PREFS;
    NSArray *stringCandidates = @[
        info[@"modeName"] ?: NSNull.null,
        info[@"mode"] ?: NSNull.null,
        info[@"layout"] ?: NSNull.null,
        info[@"state"] ?: NSNull.null,
        note.object ?: NSNull.null,
    ];
    for (id cand in stringCandidates) {
        if ([cand isKindOfClass:NSString.class] && touch_parse_mode_string([(NSString *)cand UTF8String], &cmd)) {
            [self applyModeCommand:cmd];
            return;
        }
    }

    // 2. Check numeric mode codes (0 = docked, 1 = split, 2 = floating, 3 = collapsed).
    NSArray *numCandidates = @[
        info[@"mode"] ?: NSNull.null,
        info[@"modeCode"] ?: NSNull.null,
        note.object ?: NSNull.null,
    ];
    for (id cand in numCandidates) {
        if ([cand isKindOfClass:NSNumber.class] && touch_parse_mode_code([(NSNumber *)cand longValue], &cmd)) {
            [self applyModeCommand:cmd];
            return;
        }
    }

    // 3. Empty notification: synchronize preferences from com.piano.osk.
    [self applyModeCommand:TOUCH_CMD_SYNC_PREFS];
}

- (void)handleQuickPillAction:(TouchPillAction)action {
    switch (action) {
        case TOUCH_PILL_UNDO:
            [self sendShortcutMods:0x08 usage:0x1d];  // Command + Z
            break;
        case TOUCH_PILL_COPY:
            [self sendShortcutMods:0x08 usage:0x06];  // Command + C
            break;
        case TOUCH_PILL_PASTE:
            [self sendShortcutMods:0x08 usage:0x19];  // Command + V
            break;
        case TOUCH_PILL_KEYBOARD:
            rise.up = true;
            [self publishExternalPreferences];
            [self settleAfter:0];
            break;
        case TOUCH_PILL_NONE:
            break;
    }
}

- (void)sendShortcutMods:(uint8_t)modifiers usage:(uint8_t)usage {
    if (focus.away || screenIsLocked()) return;
    [self letGo];
    TouchReport reports[4];
    touch_shortcut(modifiers, usage, reports);
    for (unsigned i = 0; i < 4; ++i)
        IOHIDUserDeviceHandleReportWithTimeStamp(device, mach_absolute_time(), (const uint8_t *)&reports[i], sizeof(TouchReport));
}

#pragma mark Floating Pinch & Drag Delegates

// Where the user put it, for the next start, which clamps it to the screen it finds.
- (void)keepFloatingFrame {
    [NSUserDefaults.standardUserDefaults setObject:NSStringFromRect(floatingFrame) forKey:@"floatingFrame"];
}

- (void)pinch:(BOOL)shrink on:(TouchBoard *)board center:(NSPoint)screenCenter {
    (void)board;
    if (osk_locked_mode(rise.mode) || focus.away) return;
    [self letGo];
    NSScreen *screen = [self builtinScreen];
    if (shrink && !floating) {
        floating = YES;
        split = NO;
        if (screen) {
            lastVisibleFrame = screen.visibleFrame;
            const TouchRect f = touch_mini_frame_around((float)screenCenter.x, (float)screenCenter.y, rectToTouch(screen.visibleFrame));
            floatingFrame = rectFromTouch(f);
            hasFloatingFrame = YES;
            [self keepFloatingFrame];
        }
        [self publishExternalPreferences];
        [self settleAfter:0];
    } else if (!shrink && floating) {
        [self expandFromFloating];
    }
}

- (void)expandFromFloating {
    if (!floating) return;
    [self letGo];
    floating = NO;
    [self publishExternalPreferences];
    [self settleAfter:0];
}

- (void)dragFloatingBy:(NSPoint)delta ended:(BOOL)ended {
    if (!floating || osk_locked_mode(rise.mode)) return;
    NSScreen *screen = [self builtinScreen];
    if (!screen) return;
    NSRect base = hasFloatingFrame ? floatingFrame : panels[0].frame;
    base.origin.x += delta.x;
    base.origin.y += delta.y;
    const TouchRect clamped = touch_mini_clamp(rectToTouch(base), rectToTouch(screen.visibleFrame));
    floatingFrame = rectFromTouch(clamped);
    hasFloatingFrame = YES;
    lastVisibleFrame = screen.visibleFrame;
    if (shown) [panels[0] setFrame:floatingFrame display:YES];
    if (ended) [self keepFloatingFrame];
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
    [touchAssist notifyKeyboardTyped];
    if (kTouchKeys[key].usage == kTouchHide) return;
    heldBoard = board;
    const uint8_t before = hands.state.now.modifiers;
    if (!strokes) strokes = touchStrokes(layout, capsLock);
    NSString *flickStr = key < flickLegends.count ? flickLegends[key] : @"";
    const BOOL canFlick = flickStr.length > 0 && !before && strokes[flickStr] != nil;
    // An input method has a use of its own for a letter that is held, and no accents.
    const BOOL holdable = kTouchKeys[key].usage == kTouchSpace || canFlick ||
                          (!composes && kTouchKeys[key].mac != kTouchNoCode && !(before & 0xdd));
    [self send:touch_press(&hands, key, (float)p.x, (float)p.y, holdable)];
    touch_arm_flick(&hands, canFlick);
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
    if (composes && kTouchKeys[hands.key].usage != kTouchSpace) {
        [self send:touch_held(&hands, 0)];
        forms = nil;
        [self showFrom:before];
        return;
    }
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
    const enum TouchHoldKind beforeKind = hands.kind;
    const uint8_t beforeMods = hands.state.now.modifiers;
    [self send:touch_move(&hands, key, board.part, (float)p.x, (float)p.y, (float)board.bounds.size.width, [board keysHeight])];
    if (hands.kind != beforeKind) [self showFrom:beforeMods];
    else if (hands.kind == TOUCH_ALTERNATES && hands.chosen != before) [board showHands:&hands capsLock:capsLock];
}

- (void)lift:(unsigned)key at:(NSTimeInterval)time {
    const NSTimeInterval held = time - since[key];
    // The time after which AppKit's press gesture takes a press for more than a click.
    const BOOL tapped = held < NSEvent.doubleClickInterval;
    if (kTouchKeys[key].usage == kTouchHide) {
        if (tapped) {
            rise.up = false;
        } else {
            if (floating) {
                floating = NO;
                split = YES;
            } else {
                split = !split;
            }
            [self letGo];
        }
        [self publishExternalPreferences];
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
    NSData *form = nil;
    if (hands.kind == TOUCH_ALTERNATES && hands.chosen < forms.count) {
        form = strokes[forms[hands.chosen]];
    } else if (hands.kind == TOUCH_FLICK && key < flickLegends.count && flickLegends[key].length) {
        if (!strokes) strokes = touchStrokes(layout, capsLock);
        form = strokes[flickLegends[key]];
    }
    [self send:touch_lift(&hands, key, tapped, form.bytes, (unsigned)(form.length / sizeof(TouchStroke)))];
    [self showFrom:before];
}

// As a real keyboard would: what the shortcut does stays the user's to set.
- (void)takeScreenshot {
    [self sendShortcutMods:0x0a usage:0x20];  // left Shift and Command, and 3
}

- (void)penButton:(PenAction)action {
    if (action == kPenActionUndo) [self sendShortcutMods:0x08 usage:0x1d];             // Command + Z
    else if (action == kPenActionScreenshot) [self sendShortcutMods:0x0a usage:0x22];  // Shift + Command + 5: macOS's screenshot tool
    else if (action == kPenActionKeyboard && !focus.away && !screenIsLocked()) [self toggle];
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
    if (!strokes) strokes = touchStrokes(layout, capsLock);
    legends = touchLegends(layout, with | (capsLock ? alphaLock : 0));
    NSArray<NSString *> *upper = touchUpperLegends(layout, with);
    flickLegends = touchFlickLegends(layout, with | (capsLock ? alphaLock : 0), strokes);
    for (TouchBoard *board in boards) {
        [board showLegends:legends upper:upper];
        [board showFlickLegends:flickLegends];
        [board showHands:&hands capsLock:capsLock];
    }
}

#pragma mark Coming and going

// Also where the icon alone raises it: by then it must know where the text is, not to cover it.
- (BOOL)followsText { return rise.mode == OSK_AUTO || (byHand && rise.mode == OSK_MANUAL); }

// AppKit looks for a new text field after an event of the application's queue, and what a finger does never passes through that:
// a web page, one view with many fields, would keep the focus change to itself until the next key. An event without a meaning, the
// one a script launches a running application with, makes AppKit look. A tap ends before the press gesture takes it for more than
// a click, most of them long before that.
- (void)touchedElsewhere {
    if (focus.away) return;
    osk_pressed(&rise, false);
    if (rise.up != shown) [self settleAfter:0];
    if (![self followsText]) return;
    IMKInputController *controller = activeController;
    const BOOL asks = !rise.up && controller != nil;
    [self lookFor:controller asks:asks from:asks ? controller.client.selectedRange : NSMakeRange(NSNotFound, 0) known:YES contact:0 at:NSZeroPoint];
}

// The pen comes near, before it writes.
- (void)penRanged:(BOOL)near {
    osk_pen_ranged(&pen);
    if (near && !focus.away && rise.mode == OSK_AUTO && !rise.up) [self readSelection];
}

- (void)readSelection {
    selected = activeController.client.selectedRange;
    selectedKnown = activeController != nil;
}

- (void)penTouched:(NSEvent *)event {
    if (focus.away) return;
    if (event.type == NSEventTypeLeftMouseDown) {
        osk_pen_down(&pen, event.timestamp);
        osk_pressed(&rise, true);
        ++contacts;
        return;
    }
    if (!osk_pen_up(&pen, event.timestamp, !event.clickCount)) {
        selectedKnown = NO;
        return;
    }
    osk_tapped(&rise);
    if (rise.up != shown) [self settleAfter:0];
    if ([self followsText])
        [self lookFor:activeController asks:!rise.up && activeController != nil from:selected known:selectedKnown contact:contacts
                   at:event.locationInWindow];  // of no window of ours: on the screen
}

// What the program in front says of the element in the focus. False: nothing, or a place that is on no screen.
static bool focusedFieldMissed(pid_t front, NSPoint at) {
    id app = CFBridgingRelease(AXUIElementCreateApplication(front));
    id (^const attribute)(id, CFStringRef, CFTypeID) = ^id(id of, CFStringRef name, CFTypeID type) {
        CFTypeRef value = NULL;
        AXUIElementSetMessagingTimeout((__bridge AXUIElementRef)of, 0.18f);
        if (AXUIElementCopyAttributeValue((__bridge AXUIElementRef)of, name, &value) != kAXErrorSuccess || !value) return nil;
        id got = CFBridgingRelease(value);
        return CFGetTypeID(value) == type ? got : nil;
    };
    id field = attribute(app, kAXFocusedUIElementAttribute, AXUIElementGetTypeID());
    id place = field ? attribute(field, kAXPositionAttribute, AXValueGetTypeID()) : nil;
    id extent = place ? attribute(field, kAXSizeAttribute, AXValueGetTypeID()) : nil;
    NSRect frame = NSZeroRect;
    if (!extent || !AXValueGetValue((__bridge AXValueRef)place, kAXValueTypeCGPoint, &frame.origin) ||
        !AXValueGetValue((__bridge AXValueRef)extent, kAXValueTypeCGSize, &frame.size)) return false;
    frame.origin.y = NSMaxY(NSScreen.screens.firstObject.frame) - NSMaxY(frame);  // from the top of the first screen
    bool onScreen = false;
    for (NSScreen *screen in NSScreen.screens) onScreen |= NSIntersectsRect(screen.frame, frame);
    return onScreen && touch_missed_field(at.x, at.y, frame.origin.x, frame.origin.y, frame.size.width, frame.size.height);
}

// CONTACT: the pen's, 0 for a finger, whose place the touch screen's reports tell until the looks.
- (void)lookFor:(IMKInputController *)controller asks:(BOOL)asks from:(NSRange)before known:(BOOL)known contact:(unsigned)contact at:(NSPoint)tap {
    for (NSNumber *after in @[@0.25, @(NSEvent.doubleClickInterval + 0.1)]) {
        ++looks;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(after.doubleValue * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
            --self->looks;
            if (contact && contact != self->contacts) return;
            const pid_t front = NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier;
            NSAppleEventDescriptor *nothing = [NSAppleEventDescriptor
                appleEventWithEventClass:kASAppleScriptSuite eventID:kASLaunchEvent
                        targetDescriptor:[NSAppleEventDescriptor descriptorWithProcessIdentifier:front]
                                returnID:kAutoGenerateReturnID transactionID:kAnyTransactionID];
            [nothing sendEventWithOptions:NSAppleEventSendNoReply | NSAppleEventSendNeverInteract timeout:0 error:nil];
            if (!asks || self->rise.up || !controller || self->activeController != controller) return;
            // A UIKit program does not tell when the finger finds one of its fields or leaves it.
            const bool text = takesText(controller.client);
            if (text != self->focus.takesText) {
                self->focus.takesText = text;
                osk_focused(&self->rise, text);
                [self settleAfter:0];
                return;
            }
            if (self->rise.mode != OSK_AUTO) return;
            const NSRange now = controller.client.selectedRange;
            self->selected = now;
            self->selectedKnown = YES;
            const bool moved = known && !NSEqualRanges(now, before);
            bool blank = !moved && !now.length && !controller.client.length;
            NSPoint at = tap;
            if (blank && (contact || [self->touchAssist fingerCameDown:&at])) blank = !focusedFieldMissed(front, at);
            osk_looked(&self->rise, now.length != 0, moved, blank);
            if (self->rise.up) [self settleAfter:0];
        });
    }
}

static bool takesText(id<IMKTextInput> client) {
    NSRect line = NSZeroRect;
    [client attributesForCharacterIndex:0 lineHeightRectangle:&line];
    // A selection that is nowhere is at NSNotFound, or at INT_MAX when the client told none. A caret may have no width.
    return touch_takes_text(client.length, client.selectedRange.location < INT_MAX, NSHeight(line) > 0,
                            [client.validAttributesForMarkedText containsObject:@"__NSUsesFloatingInputWindow"]);
}

- (void)enter:(id)controller client:(id<IMKTextInput>)client {
    touch_enter(&focus, (__bridge const void *)controller);
    // The client is still busy with the focus change it reports.
    dispatch_async(dispatch_get_main_queue(), ^{
        if (self->focus.last != (__bridge const void *)controller) return;
        if (!touch_learn(&self->focus, (__bridge const void *)controller, takesText(client))) {
            self->behindController = controller;
            return;
        }
        self->activeController = controller;
        [self readCaret];
        [self readSelection];
        osk_focused(&self->rise, self->focus.takesText);
        [self settleAfter:self->rise.up ? 0 : kNextField];
    });
}

- (void)readCaret {
    caret = NSZeroRect;
    [activeController.client attributesForCharacterIndex:0 lineHeightRectangle:&caret];
}

- (void)leave:(id)controller {
    if (!touch_leave(&focus, (__bridge const void *)controller)) return;
    activeController = focus.client ? behindController : nil;
    caret = NSZeroRect;
    selectedKnown = NO;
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
    if (item) {
        CFPreferencesAppSynchronize(CFSTR(OSK_BY_HAND_DOMAIN));
        byHand = CFPreferencesGetAppBooleanValue(CFSTR(OSK_BY_HAND_KEY), CFSTR(OSK_BY_HAND_DOMAIN), NULL);
        item.length = byHand ? kByHandIcon : NSSquareStatusItemLength;
    }
    [self letGo];
    [self settleAfter:0];
}

// The window stands above the lock screen: while asleep or in another user's session it goes at once, without a slide, and takes no touch.
- (void)leaveDesktop:(enum TouchAway)why {
    focus.away |= why;
    [touchAssist setSessionAway:YES];
    [quickPill hide];
    for (TouchBoard *board in boards) board.deaf = YES;
    [self takeAway];
}

- (void)returnToDesktop:(enum TouchAway)why {
    focus.away &= ~(unsigned)why;
    [touchAssist setSessionAway:(focus.away != 0 || screenIsLocked())];
    for (TouchBoard *board in boards) board.deaf = focus.away != 0;
    [self settleAfter:0];
}

// Beside a physical keyboard (OSK_HARDWARE) or before piano-osk names the mode of the locked screen, a desktop keyboard drops at once on lock.
- (void)lock {
    [touchAssist setSessionAway:YES];
    [quickPill hide];
    if (!osk_locked_mode(rise.mode)) {
        rise.up = false;
        [self takeAway];
    } else {
        [self letGo];
        [self settleAfter:0];
    }
}
- (void)unlock {
    [touchAssist setSessionAway:(focus.away != 0)];
    [self letGo];
    [self settleAfter:0];
}
- (void)sleep { [self leaveDesktop:TOUCH_ASLEEP]; }
- (void)wake {
    if (screenIsLocked() && !osk_locked_mode(rise.mode)) rise.up = false;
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
    NSScreen *screen = [self builtinScreen];
    if (screen && !NSIsEmptyRect(lastVisibleFrame) && !NSEqualRects(lastVisibleFrame, screen.visibleFrame)) {
        if (hasFloatingFrame) {
            const TouchRect next = touch_mini_rotate(rectToTouch(floatingFrame),
                                                     rectToTouch(lastVisibleFrame),
                                                     rectToTouch(screen.visibleFrame));
            floatingFrame = rectFromTouch(next);
        }
        [quickPill rotateFromVisibleFrame:lastVisibleFrame toVisibleFrame:screen.visibleFrame];
        lastVisibleFrame = screen.visibleFrame;
    } else if (screen) {
        lastVisibleFrame = screen.visibleFrame;
    }
    [self letGo];
    [self settleAfter:0];
}

- (void)syncQuickPillOnScreen:(NSScreen *)screen {
    const BOOL wantPill = desktopSession && quickPillEnabled && screen != nil && !focus.away &&
                          !osk_locked_mode(rise.mode) && focus.takesText && !rise.up && !screenIsLocked();
    if (wantPill) [quickPill showInVisibleFrame:screen.visibleFrame];
    else [quickPill hide];
}

// setFrame:display: lays the keys out and draws them synchronously. Compare in the whole points AppKit
// keeps for a borderless panel. A symmetric tolerance misses a move from e.g. y=20.7 (20) to 19.7 (19).
static void place(NSPanel *panel, NSRect at) {
    const NSRect rounded = NSMakeRect(floor(at.origin.x), floor(at.origin.y), ceil(at.size.width), ceil(at.size.height));
    if (NSEqualRects(panel.frame, rounded)) return;
    [panel setFrame:at display:YES];
}

// Apple's login window and lock screen have the password in the lower half. Our unlock page has its own above the keyboard.
- (BOOL)fieldIsLow {
    uint64_t page = OSK_PAGE_NONE;
    if (pageToken != NOTIFY_TOKEN_INVALID) notify_get_state(pageToken, &page);
    return osk_locked_mode(rise.mode) && page != OSK_PAGE_PASSWORD;
}

- (void)settleAfter:(NSTimeInterval)delay {
    NSScreen *screen = [self builtinScreen];
    if (screen && NSIsEmptyRect(lastVisibleFrame)) lastVisibleFrame = screen.visibleFrame;
    [self syncQuickPillOnScreen:screen];
    const BOOL raise = screen && !focus.away && rise.up;
    const BOOL useFloating = floating && !osk_locked_mode(rise.mode);
    // Lowered, it may come up long after the focus did: the window has moved since, or was not there yet.
    if (raise && !shown && !osk_locked_mode(rise.mode)) [self readCaret];
    if (raise) {
        if (useFloating) {
            atTop = NO;
            boards[0].part = kTouchWhole;
            boards[0].floating = YES;
            boards[1].part = kTouchRightHalf;
            boards[1].floating = NO;
            panels[0].hasShadow = YES;
            TouchRect target;
            if (hasFloatingFrame) {
                target = touch_mini_clamp(rectToTouch(floatingFrame), rectToTouch(screen.visibleFrame));
            } else {
                target = touch_mini_default_frame(rectToTouch(screen.visibleFrame), rectToTouch(caret));
            }
            floatingFrame = rectFromTouch(target);
            hasFloatingFrame = YES;
            place(panels[0], floatingFrame);
            if (shown) [panels[1] orderOut:nil];
        } else {
            boards[0].floating = NO;
            boards[1].floating = NO;
            panels[0].hasShadow = NO;
            NSRect at = screen.frame;
            const CGFloat across = at.size.width, tall = at.size.height;
            const BOOL halves = split && across > tall;
            at.size.height = touch_height((float)(halves ? tall : across), (float)tall);
            // Not over the text. A caret may have no width, and then intersects nothing.
            atTop = [self fieldIsLow] ||
                    (!NSEqualRects(caret, NSZeroRect) && NSIntersectsRect(NSInsetRect(caret, -1, -1), at));
            // Under the menu bar, and behind the lock screen, where there is none, under macOS's Dynamic Island.
            if (atTop) at.origin.y = MIN(NSMaxY(screen.visibleFrame), NSMaxY(screen.frame) - piano_island_below(0, 0, across, tall)) - at.size.height;
            boards[0].part = halves ? kTouchLeftHalf : kTouchWhole;
            boards[1].part = kTouchRightHalf;
            if (halves) at.size.width = tall * kTouchPartQuarters[kTouchLeftHalf] / kTouchRowQuarters;
            place(panels[0], at);
            if (halves) {
                at.size.width = tall * kTouchPartQuarters[kTouchRightHalf] / kTouchRowQuarters;
                at.origin.x = NSMaxX(screen.frame) - at.size.width;
                place(panels[1], at);
            }
            if (shown && !halves) [panels[1] orderOut:nil];
            else if (shown) [panels[1] orderFrontRegardless];
        }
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
        if (shown && (board == boards[0] || (!useFloating && boards[0].part == kTouchLeftHalf))) [board.window orderFrontRegardless];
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
        const BOOL isMini = found == 1 && at[i].size.width <= kTouchMiniMaxWidth + 8.0;
        const float keysH = isMini ? (float)(at[i].size.height - kTouchMiniBarHeight) : (float)at[i].size.height;
        printf("keyboard %g %g %g %g%s\n", at[i].origin.x, at[i].origin.y, at[i].size.width, at[i].size.height,
               isMini ? " floating" : "");
        for (unsigned key = 0; key < kTouchKeyCount; ++key) {
            const TouchRect r = touch_rect(key, part, (float)at[i].size.width, keysH);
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
