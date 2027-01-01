// SPDX-License-Identifier: BSD-2-Clause-Patent
// Two fingers sideways on the glass reach an application as the trackpad's swipe between pages (TouchSwipe.h, W-524): the fingers go in
// at PianoTouchAssist, and AppKit's own swipe tracker, in a window of this process off every screen, says how far the page went. Nothing
// is posted to another program. An argument leaves the gestures out, as before: then the page must not turn (run-osk-host.sh).
#import <AppKit/AppKit.h>
#import <dlfcn.h>
#import "../TouchAssistObjc.h"
#include "../TouchSwipe.h"
#undef assert
#define assert(e) ((e) ? (void)0 : (fprintf(stderr, "touch_swipe.m:%d: %s\n", __LINE__, #e), exit(1)))

bool piano_island_host_shown;
static BOOL plain;
static int tracked, finished;
static double page;

@interface Pages : NSView @end
@implementation Pages
// As Apple's documentation of trackSwipeEventWithOptions: has an application do it.
- (void)scrollWheel:(NSEvent *)event {
    if (event.phase != NSEventPhaseBegan || fabs(event.scrollingDeltaX) <= fabs(event.scrollingDeltaY)) return;
    ++tracked;
    [event trackSwipeEventWithOptions:NSEventSwipeTrackingLockDirection dampenAmountThresholdMin:-1 max:1
                         usingHandler:^(CGFloat amount, NSEventPhase phase, BOOL complete, BOOL *stop) {
        (void)phase, (void)stop;
        page = amount;
        if (complete) ++finished;
    }];
}
@end

static void pass(double seconds) {
    NSDate *until = [NSDate dateWithTimeIntervalSinceNow:seconds];
    for (NSEvent *e; (e = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:until inMode:NSDefaultRunLoopMode dequeue:YES]);) [NSApp sendEvent:e];
}

static PianoTouchAssist *assist;
static const NSRect kScreen = {{0, 0}, {1600, 1068}};
static unsigned sent, asked;
static BOOL found = YES;

static void fingers(unsigned count, float x, float y, float apart) {
    const TouchContactPoint pts[3] = {{1, x - 60 - apart, y}, {2, x + 60 + apart, y + 20}, {3, x, y - 90}};
    [assist injectContacts:pts count:count cancelled:NO screenFrame:kScreen now:NSProcessInfo.processInfo.systemUptime];
}
// Two fingers, `steps` reports of 1/120 s with this much between them, and the lift.
static void swipe(float dx, float dy, float apart, int steps) {
    float x = 800, y = 500, a = 0;
    fingers(2, x, y, 0);
    for (int i = 0; i < steps; ++i) fingers(2, x += dx, y += dy, a += apart), pass(1 / 120.0);
    fingers(0, 0, 0, 0);
}
static void settle(int turns) {
    for (int i = 0; finished < turns && i < 60; ++i) pass(0.05);
    pass(0.1);
}

static void testRecognizer(void) {
    TouchSwipe s = {0};
    float dx;
    const TouchContactPoint a[2] = {{4, 100, 500}, {7, 200, 500}}, b[2] = {{7, 210, 500}, {4, 110, 500}}, c[2] = {{4, 120, 502}, {7, 220, 503}};
    assert(touch_swipe_update(&s, a, 2, &dx) == TOUCH_SWIPE_NONE);
    // The fingers may come in another order; they are known by their numbers.
    assert(touch_swipe_update(&s, b, 2, &dx) == TOUCH_SWIPE_NONE && dx == 0);
    assert(touch_swipe_update(&s, c, 2, &dx) == TOUCH_SWIPE_ASK && dx == 20);
    assert(touch_swipe_update(&s, a, 2, &dx) == TOUCH_SWIPE_MOVE && dx == -20);
    assert(touch_swipe_update(&s, a, 1, &dx) == TOUCH_SWIPE_END);
    // One finger that stays down begins nothing, nor does the second when it comes back before the glass is clear.
    assert(touch_swipe_update(&s, a, 2, &dx) == TOUCH_SWIPE_NONE && touch_swipe_update(&s, c, 2, &dx) == TOUCH_SWIPE_NONE);
    assert(touch_swipe_update(&s, a, 0, &dx) == TOUCH_SWIPE_NONE && !s.over);
}

static void testWhereItIsFree(void) {
    assert([PianoTouchAssist swipeIsFreeOver:(@[@[@"AXStaticText", @NO], @[@"AXGroup", @NO], @[@"AXScrollArea", @NO]])]);
    assert(![PianoTouchAssist swipeIsFreeOver:(@[@[@"AXImage", @NO], @[@"AXScrollArea", @YES], @[@"AXGroup", @NO]])]);
    assert(![PianoTouchAssist swipeIsFreeOver:(@[@[@"AXLink", @NO], @[@"AXWebArea", @NO], @[@"AXScrollArea", @NO]])]);
    assert(![PianoTouchAssist swipeIsFreeOver:@[]]);
}

int main(int argc, char **argv) {
    (void)argv;
    @autoreleasepool {
        plain = argc > 1;
        [NSApplication sharedApplication];
        NSApp.activationPolicy = NSApplicationActivationPolicyProhibited;
        [NSApp finishLaunching];
        testRecognizer();
        testWhereItIsFree();

        NSWindow *window = [[NSWindow alloc] initWithContentRect:NSMakeRect(-5000, 200, 800, 600) styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        window.releasedWhenClosed = NO;
        window.contentView = [Pages new];
        [window orderBack:nil];
        assist = [[PianoTouchAssist alloc] initWithLiveMonitors:NO];
        [assist setMockTouchMode:0 secureInput:NO];
        assist.mockSwipeWindow = ^BOOL(CGPoint at, PianoSwipeWindow *w) {
            (void)at, ++asked;
            *w = (PianoSwipeWindow){getpid(), (CGWindowID)window.windowNumber, CGPointMake(400, 200)};
            return found;
        };
        assist.onMockSwipeEvent = ^(CGEventRef event, pid_t pid) {
            assert(pid == getpid() && CGEventGetIntegerValueField(event, (CGEventField)51) == window.windowNumber);
            ++sent;
            if (plain && CGEventGetIntegerValueField(event, (CGEventField)55) == 29) return;
            [NSApp postEvent:[NSEvent eventWithCGEvent:event] atStart:NO];
        };
        // The user may have the swipe off on the computer this runs on; then there is none here either.
        if (!NSEvent.swipeTrackingFromScrollEventsEnabled) { puts("touch swipe PASS (the recognizer; the swipe between pages is off on this computer)"); return 0; }

        // To the right: back. To the left: forward. The page goes the whole way.
        swipe(14, 1, 0, 30), settle(1);
        assert(tracked == 1 && finished == 1 && page == 1);
        swipe(-14, -1, 0, 30), settle(2);
        assert(tracked == 2 && finished == 2 && page == -1);
        // A short one springs back.
        swipe(4, 0, 0, 10), settle(3);
        assert(finished == 3 && page == 0);

        // A third finger, and a password field: the page goes back where it was.
        fingers(2, 700, 500, 0);
        for (int i = 1; i <= 30; ++i) fingers(2, 700 + 12 * i, 500, 0), pass(1 / 120.0);
        fingers(3, 1060, 500, 0), fingers(0, 0, 0, 0), settle(4);
        assert(finished == 4 && page == 0);
        fingers(2, 700, 500, 0);
        for (int i = 1; i <= 30; ++i) fingers(2, 700 + 12 * i, 500, 0), pass(1 / 120.0);
        [assist setMockTouchMode:0 secureInput:YES];
        fingers(2, 1072, 500, 0), settle(5);
        assert(finished == 5 && page == 0);
        fingers(0, 0, 0, 0);
        [assist setMockTouchMode:0 secureInput:NO];

        // Up and down, a pinch, one finger and three are no swipe: nobody is asked. Where the place is taken nothing is sent.
        const unsigned before = sent, askedBefore = asked;
        swipe(2, 14, 0, 20), swipe(0, 0, 6, 20);
        fingers(1, 500, 500, 0), fingers(1, 900, 500, 0), fingers(0, 0, 0, 0);
        fingers(3, 500, 500, 0), fingers(3, 900, 500, 0), fingers(0, 0, 0, 0);
        pass(0.1);
        assert(asked == askedBefore && sent == before);
        found = NO;
        swipe(14, 0, 0, 20), pass(0.1);
        assert(asked == askedBefore + 1 && sent == before);
        // Fingers gone before the answer: the swipe comes whole.
        found = YES;
        fingers(2, 500, 500, 0), fingers(2, 800, 500, 0), fingers(0, 0, 0, 0);
        pass(0.1), settle(6);
        assert(sent == before + 7 && finished == 6);
        puts("touch swipe PASS");
    }
    return 0;
}
