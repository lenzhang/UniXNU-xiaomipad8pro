// SPDX-License-Identifier: BSD-2-Clause-Patent
// Comprehensive Objective-C/C host tests for W-403 (U2 + U3):
//   - Piano native 61-byte Touch Screen HID Report ID 1 parsing & pointer device filtering
//   - Liquid Glass backdrop builder, Teardrop selection handles (placement, off-screen rendering, drag resizing)
//   - Floating 剪切 | 复制 | 粘贴 | 全选 action bar (placement, top-edge flip, floating-keyboard avoidance, shortcuts)
//   - Immediate auto-hide on 1-finger fast scroll, 2-finger gesture, wheel/key, keyboard typing, and mouse/trackpad takeover
//   - 3-finger top-quarter swipe-down fullscreen exit & split tiling card (non-interference with 1/2-finger scrolling)
#import <AppKit/AppKit.h>
#import "../TouchAssistObjc.h"
#import "../TouchHands.h"

// The tests use the tablet's screen of 1600 x 1068. AppKit would push their panels down into the screen of the Mac they run on.
@implementation NSPanel (TabletScreen)
- (NSRect)constrainFrameRect:(NSRect)frame toScreen:(NSScreen *)screen { (void)screen; return frame; }
@end
#undef assert
#define assert(e) ((e) ? (void)0 : (fprintf(stderr, "osk_u2_u3_host.m:%d: %s\n", __LINE__, #e), exit(1)))

typedef struct {
    uint8_t flags;
    uint8_t id;
    uint16_t rx;
    uint16_t ry;
} RawSlotSpec;

static void buildScreenReport(uint8_t out[kTouchHidScreenReportBytes], const RawSlotSpec *specs, unsigned count) {
    memset(out, 0, kTouchHidScreenReportBytes);
    out[0] = kTouchHidScreenReportId;
    for (unsigned i = 0; i < count && i < kTouchHidScreenSlots; ++i) {
        uint8_t *p = out + 1 + i * kTouchHidScreenSlotBytes;
        p[0] = specs[i].flags;
        p[1] = specs[i].id;
        p[2] = (uint8_t)(specs[i].rx & 0xffu);
        p[3] = (uint8_t)((specs[i].rx >> 8) & 0xffu);
        p[4] = (uint8_t)(specs[i].ry & 0xffu);
        p[5] = (uint8_t)((specs[i].ry >> 8) & 0xffu);
    }
}

static uint16_t toRawX(float cocoaX, NSRect screen) {
    const float norm = (cocoaX - (float)screen.origin.x) / (float)screen.size.width;
    return (uint16_t)roundf(touch_clampf(norm, 0.0f, 1.0f) * kTouchHidScreenMax);
}

static uint16_t toRawY(float cocoaY, NSRect screen) {
    const float top = (float)(screen.origin.y + screen.size.height);
    const float norm = (top - cocoaY) / (float)screen.size.height;
    return (uint16_t)roundf(touch_clampf(norm, 0.0f, 1.0f) * kTouchHidScreenMax);
}

static void testHidReportParserAndFilters(void) {
    // Device matchers: native touchscreen vs external/cover pointer vs virtual OSK HID.
    assert(touch_is_piano_screen_hid(0x1af4, 0x5453, "Piano Touch Screen (native)", 0x0d, 0x04));
    assert(touch_is_piano_screen_hid(0x1af4, 0x5054, "Other", 0x0d, 0x04));
    assert(!touch_is_piano_screen_hid(0x1af4, 0x5453, "Piano Touch Screen (native)", 0x01, 0x06));
    assert(!touch_is_external_or_cover_pointer_hid(0x1af4, 0x5453, "Piano Touch Screen (native)", "SPI", 0x0d, 0x04));
    assert(!touch_is_external_or_cover_pointer_hid(0, 0, "PianoTouchKeyboard", "Virtual", 0x01, 0x02));
    assert(touch_is_external_or_cover_pointer_hid(0x05ac, 0x0265, "Magic Trackpad", "Bluetooth", 0x0d, 0x05));
    assert(touch_is_external_or_cover_pointer_hid(0x046d, 0xc52b, "USB Receiver", "USB", 0x01, 0x02));
    // PianoTouch's virtual trackpad (machdep.piano_touch_mode = 1) is a pointer, whatever its name begins with.
    assert(touch_is_external_or_cover_pointer_hid(0x05ac, 0x0281, "Piano Touch Multitouch", "I2C", 0x01, 0x02));

    // 61-byte Report ID 1 parsing across landscape 1600x1068.
    const NSRect screen = NSMakeRect(0, 0, 1600, 1068);
    const TouchRect tScreen = {0, 0, 1600, 1068};
    uint8_t pkt[kTouchHidScreenReportBytes];
    const RawSlotSpec two[2] = {
        {kTouchHidSlotTip | 0x02u, 1, toRawX(400, screen), toRawY(800, screen)},
        {kTouchHidSlotTip | 0x02u, 2, toRawX(1200, screen), toRawY(268, screen)},
    };
    buildScreenReport(pkt, two, 2);
    TouchContactPoint pts[kTouchHidScreenSlots];
    bool cancelled = true;
    const unsigned n = touch_parse_screen_report(pkt, sizeof(pkt), tScreen, 0, pts, &cancelled);
    assert(n == 2 && !cancelled);
    assert(pts[0].id == 1 && fabsf(pts[0].x - 400.0f) < 0.5f && fabsf(pts[0].y - 800.0f) < 0.5f);
    assert(pts[1].id == 2 && fabsf(pts[1].x - 1200.0f) < 0.5f && fabsf(pts[1].y - 268.0f) < 0.5f);

    // Untouch bit (0x08) flags cancellation and drops cancelled contacts.
    const RawSlotSpec untouch[1] = {{kTouchHidSlotTip | kTouchHidSlotUntouch, 3, 16384, 16384}};
    buildScreenReport(pkt, untouch, 1);
    const unsigned nCancel = touch_parse_screen_report(pkt, sizeof(pkt), tScreen, 0, pts, &cancelled);
    assert(nCancel == 0 && cancelled);

    // Short packet or wrong Report ID returns 0 safely.
    pkt[0] = 2;
    assert(touch_parse_screen_report(pkt, sizeof(pkt), tScreen, 0, pts, &cancelled) == 0 && !cancelled);
    pkt[0] = 1;
    assert(touch_parse_screen_report(pkt, 20, tScreen, 0, pts, &cancelled) == 0);
}

// The report is in the panel's axes and the display is turned. CGDisplayRotation: at 90 the panel's bottom is the left side and its
// top the right side, so the panel's top left corner is the desktop's top right. Then to Quartz, whose y goes down, and back.
static void testRotatedPanelAxesAndQuartz(void) {
    const struct { unsigned degrees; float w, h, cocoaX, cocoaY; } kWant[4] = {
        // The panel's point (0.1, 0.2) from its top left, in a desktop with the y axis up.
        {0, 1600, 1068, 160, 1068 - 213.6f},
        {90, 1068, 1600, 1068 - 213.6f, 1600 - 160},
        {180, 1600, 1068, 1600 - 160, 213.6f},
        {270, 1068, 1600, 213.6f, 160},
    };
    const RawSlotSpec slot = {kTouchHidSlotTip, 1, (uint16_t)lroundf(0.1f * kTouchHidScreenMax), (uint16_t)lroundf(0.2f * kTouchHidScreenMax)};
    uint8_t pkt[kTouchHidScreenReportBytes];
    buildScreenReport(pkt, &slot, 1);
    for (unsigned i = 0; i < 4; ++i) {
        TouchContactPoint p[kTouchHidScreenSlots];
        bool cancelled = false;
        assert(touch_parse_screen_report(pkt, sizeof(pkt), (TouchRect){0, 0, kWant[i].w, kWant[i].h}, kWant[i].degrees, p, &cancelled) == 1);
        assert(fabsf(p[0].x - kWant[i].cocoaX) < 0.5f && fabsf(p[0].y - kWant[i].cocoaY) < 0.5f);
    }
    // A caret 100 pt under the top of the main display, and one on a display above it: y is negative in Quartz.
    const TouchRect caret = touch_quartz_to_cocoa_rect((TouchRect){300, 100, 2, 20}, 1068);
    assert(caret.y == 948 && caret.y + caret.h == 968);
    const TouchRect above = touch_quartz_to_cocoa_rect((TouchRect){300, -500, 2, 20}, 1068);
    assert(above.y == 1548 && touch_cocoa_to_quartz_rect(above, 1068).y == -500);
}

// The bar is never there for the login window, a locked screen, a password field or the glass as a trackpad.
static void testWhereNothingShows(void) {
    assert(touch_assist_allowed(501, false, false, 0));
    assert(!touch_assist_allowed(0, false, false, 0) && !touch_assist_allowed(88, false, false, 0));
    assert(!touch_assist_allowed(501, true, false, 0) && !touch_assist_allowed(501, false, true, 0) && !touch_assist_allowed(501, false, false, 1));

    const NSRect screen = NSMakeRect(0, 0, 1600, 1068), visible = NSMakeRect(0, 0, 1600, 1040);
    const PianoSelectionInfo info = {
        .hasSelection = YES, .isEditable = YES, .canPaste = YES,
        .hasStartCaret = YES, .startCaretCocoa = NSMakeRect(300, 500, 2, 20),
        .hasEndCaret = YES, .endCaretCocoa = NSMakeRect(460, 500, 2, 20),
    };
    const TouchContactPoint outside = {1, 1200, 200};
    PianoTouchAssist *assist = [[PianoTouchAssist alloc] initWithLiveMonitors:NO];
    __block unsigned sent = 0;
    assist.sendShortcut = ^(uint8_t modifiers, uint8_t usage) { (void)modifiers, (void)usage; ++sent; };
    void (^const show)(void) = ^{
        [assist presentSelectionInfo:info fallbackAnchor:NSMakePoint(380, 520) onScreenFrame:screen visibleFrame:visible];
    };
    for (unsigned way = 0; way < 2; ++way) {  // secure input, then the virtual trackpad
        // It begins with the finger that came down on the password field: the bar goes with the lift.
        show();
        assert(assist.isSelectionBarVisible && assist.areHandlesVisible);
        [assist injectContacts:&outside count:1 cancelled:NO screenFrame:screen now:300 + way];
        [assist setMockTouchMode:way == 1 secureInput:way == 0];
        [assist injectContacts:&outside count:0 cancelled:NO screenFrame:screen now:300.05 + way];
        assert(!assist.isSelectionBarVisible && !assist.areHandlesVisible);
        show();
        assert(!assist.isSelectionBarVisible && !assist.areHandlesVisible);
        // Three fingers down from the top, in full screen.
        __block unsigned exits = 0;
        assist.onMockFullScreenAction = ^(TouchFsTileKind kind, pid_t pid) { (void)kind, (void)pid; ++exits; };
        [assist setMockFullScreen:YES nativeAX:YES pid:7 screenFrame:screen visibleFrame:visible];
        for (unsigned step = 0; step < 4; ++step) {
            const float y = 1020 - 50.0f * step;
            const TouchContactPoint three[3] = {{1, 700, y}, {2, 800, y}, {3, 900, y}};
            [assist injectContacts:three count:step < 3 ? 3 : 0 cancelled:NO screenFrame:screen now:310 + way + 0.05 * step];
            assert(!assist.isFullScreenPullVisible && !assist.isFullScreenCardExpanded && !exits);
        }
        [assist setMockTouchMode:0 secureInput:NO];
    }
    show();
    assert(assist.isSelectionBarVisible);
    // Secure input with no touch at all: a tap on the bar sends nothing.
    [assist setMockTouchMode:0 secureInput:YES];
    [assist tapActionBarButtonAtIndex:1];
    assert(!sent && !assist.isSelectionBarVisible);
    [assist setMockTouchMode:0 secureInput:NO];
    show();
    [assist setSessionAway:YES];
    assert(!assist.isSelectionBarVisible && !assist.areHandlesVisible);
    show();
    assert(!assist.isSelectionBarVisible && !assist.areHandlesVisible);
}

// The finger's lift comes in the report before AppKit ends the drag. A tracker that misses it takes the finger for still down: no bar
// after the drag, and no pointer that takes over.
static void testLiftWhileDraggingHandle(void) {
    const NSRect screen = NSMakeRect(0, 0, 1600, 1068), visible = NSMakeRect(0, 0, 1600, 1040);
    const PianoSelectionInfo info = {
        .hasSelection = YES, .hasStartCaret = YES, .startCaretCocoa = NSMakeRect(300, 500, 2, 20),
        .hasEndCaret = YES, .endCaretCocoa = NSMakeRect(460, 500, 2, 20),
    };
    PianoTouchAssist *assist = [[PianoTouchAssist alloc] initWithLiveMonitors:NO];
    [assist presentSelectionInfo:info fallbackAnchor:NSMakePoint(380, 520) onScreenFrame:screen visibleFrame:visible];
    TouchContactPoint finger = {1, 470, 490};
    [assist injectContacts:&finger count:1 cancelled:NO screenFrame:screen now:400];
    [assist beginHandleDrag:NO atScreen:NSMakePoint(470, 490)];
    finger.x = 555;
    [assist injectContacts:&finger count:1 cancelled:NO screenFrame:screen now:400.1];
    [assist moveHandleDrag:NO toScreen:NSMakePoint(555, 490) isFinal:YES];
    [assist injectContacts:&finger count:0 cancelled:NO screenFrame:screen now:400.2];
    [assist endHandleDrag:NO];
    assert(assist.areHandlesVisible);
    [assist injectPointerMotion:NSMakePoint(800, 800) buttonOrWheel:YES now:401];
    assert(!assist.areHandlesVisible);
}

static void testSelectionHandlesActionBarAndAutoHide(void) {
    // Liquid Glass view factory creates a container and populates outContentHost.
    NSView *host = nil;
    NSView *glass = pianoMakeLiquidGlassView(NSMakeRect(0, 0, 220, 42), 21.0, &host);
    assert(glass != nil && host != nil && glass.subviews.count == 1);

    PianoTouchAssist *assist = [[PianoTouchAssist alloc] initWithLiveMonitors:NO];
    __block uint8_t lastMods = 0, lastUsage = 0;
    __block unsigned shortcutCount = 0;
    __block NSRect mockKeyboard = NSZeroRect;
    assist.sendShortcut = ^(uint8_t modifiers, uint8_t usage) {
        lastMods = modifiers;
        lastUsage = usage;
        ++shortcutCount;
    };
    assist.keyboardFrameProvider = ^NSRect{
        return mockKeyboard;
    };

    const NSRect screen = NSMakeRect(0, 0, 1600, 1068);
    const NSRect visible = NSMakeRect(0, 0, 1600, 1040);

    // 1. Editable selection shows both teardrop handles + 剪切 | 复制 | 粘贴 | 全选 bar above selection.
    PianoSelectionInfo editable = {
        .hasSelection = YES,
        .isEditable = YES,
        .canCut = YES,
        .canPaste = YES,
        .hasStartCaret = YES,
        .startCaretCocoa = NSMakeRect(300, 500, 2, 20),
        .hasEndCaret = YES,
        .endCaretCocoa = NSMakeRect(460, 500, 2, 20),
        .hasExactTopCenter = NO,
        .pid = 1234,
    };
    [assist presentSelectionInfo:editable fallbackAnchor:NSMakePoint(380, 520) onScreenFrame:screen visibleFrame:visible];
    assert(assist.isSelectionBarVisible && assist.areHandlesVisible);
    assert(([assist.currentActionBarTitles isEqual:@[@"剪切", @"复制", @"粘贴", @"全选"]]));
    assert(NSMinY(assist.actionBarPanel.frame) >= 520 + 20);
    assert(fabs(NSMidX(assist.actionBarPanel.frame) - 381.0) < 2.0);

    // Verify start handle stem aligns with x=300 and end handle stem aligns with x=462.
    const TouchTeardropLayout startLayout = touch_teardrop_layout((TouchRect){300, 500, 2, 20}, true);
    const TouchTeardropLayout endLayout = touch_teardrop_layout((TouchRect){460, 500, 2, 20}, false);
    assert(fabs(assist.startHandleVisualPanel.frame.origin.x - startLayout.panelFrame.x) < 0.5);
    assert(fabs(startLayout.panelFrame.x + startLayout.localStemX - 300.0f) < 1.0f);
    assert(startLayout.localBulbCenterY > startLayout.localApexY);
    assert(fabs(endLayout.panelFrame.x + endLayout.localStemX - 462.0f) < 1.0f);
    assert(endLayout.localBulbCenterY < endLayout.localApexY);

    // Off-screen render of teardrop handle view produces blue droplet pixels.
    NSView *visView = assist.startHandleVisualPanel.contentView;
    NSBitmapImageRep *rep = [visView bitmapImageRepForCachingDisplayInRect:visView.bounds];
    assert(rep != nil);
    [visView cacheDisplayInRect:visView.bounds toBitmapImageRep:rep];
    unsigned bluePixels = 0;
    for (NSInteger y = 0; y < rep.pixelsHigh; ++y) {
        for (NSInteger x = 0; x < rep.pixelsWide; ++x) {
            NSColor *c = [[rep colorAtX:x y:y] colorUsingColorSpace:NSColorSpace.sRGBColorSpace];
            if (c.alphaComponent > 0.5 && c.blueComponent > 0.7 && c.blueComponent > c.redComponent * 2.0) ++bluePixels;
        }
    }
    assert(bluePixels > 25);

    // 2. Top-of-screen selection flips action bar BELOW selection.
    PianoSelectionInfo nearTop = editable;
    nearTop.startCaretCocoa = NSMakeRect(400, 1005, 2, 22);
    nearTop.endCaretCocoa = NSMakeRect(520, 1005, 2, 22);
    [assist presentSelectionInfo:nearTop fallbackAnchor:NSMakePoint(460, 1027) onScreenFrame:screen visibleFrame:visible];
    assert(assist.isSelectionBarVisible);
    assert(NSMaxY(assist.actionBarPanel.frame) <= 1005.0 - 20.0);

    // 3. Floating mini keyboard overlap pushes action bar clear of the keyboard.
    mockKeyboard = NSMakeRect(220, 510, 410, 244);
    [assist presentSelectionInfo:editable fallbackAnchor:NSMakePoint(380, 520) onScreenFrame:screen visibleFrame:visible];
    assert(assist.isSelectionBarVisible);
    assert(!NSIntersectsRect(assist.actionBarPanel.frame, mockKeyboard));
    mockKeyboard = NSZeroRect;

    // 4. Tapping action bar buttons dispatches Cmd+X (0x1b), Cmd+C (0x06), Cmd+V (0x19), Cmd+A (0x04).
    const uint8_t expectedUsages[3] = {0x1b, 0x06, 0x19};
    for (NSUInteger idx = 0; idx < 3; ++idx) {
        [assist presentSelectionInfo:editable fallbackAnchor:NSMakePoint(380, 520) onScreenFrame:screen visibleFrame:visible];
        shortcutCount = 0;
        [assist tapActionBarButtonAtIndex:idx];
        assert(shortcutCount == 1 && lastMods == 0x08 && lastUsage == expectedUsages[idx]);
        assert(!assist.isSelectionBarVisible && !assist.areHandlesVisible);
    }

    // Read-only selection offers 复制 | 全选; tapping 全选 sends Cmd+A and keeps bar open.
    PianoSelectionInfo readOnly = editable;
    readOnly.isEditable = NO;
    readOnly.canCut = NO;
    readOnly.canPaste = NO;
    [assist presentSelectionInfo:readOnly fallbackAnchor:NSMakePoint(380, 520) onScreenFrame:screen visibleFrame:visible];
    assert(([assist.currentActionBarTitles isEqual:@[@"复制", @"全选"]]));
    shortcutCount = 0;
    [assist tapActionBarButtonAtIndex:1];
    assert(shortcutCount == 1 && lastMods == 0x08 && lastUsage == 0x04);
    assert(assist.isSelectionBarVisible);

    // 5. Dragging teardrop handle hides action bar during drag and moves handle smoothly.
    [assist presentSelectionInfo:editable fallbackAnchor:NSMakePoint(380, 520) onScreenFrame:screen visibleFrame:visible];
    const NSRect oldEndFrame = assist.endHandleVisualPanel.frame;
    [assist beginHandleDrag:NO atScreen:NSMakePoint(470, 490)];
    assert(!assist.isSelectionBarVisible && assist.areHandlesVisible);
    [assist moveHandleDrag:NO toScreen:NSMakePoint(555, 490) isFinal:YES];
    [assist endHandleDrag:NO];
    assert(fabs(NSMinX(assist.endHandleVisualPanel.frame) - (NSMinX(oldEndFrame) + 85.0)) < 2.0);

    // 6. Auto-hide immediately on:
    // (a) 1-finger fast vertical scroll via 61-byte Piano HID reports
    uint8_t pkt[kTouchHidScreenReportBytes];
    [assist presentSelectionInfo:editable fallbackAnchor:NSMakePoint(380, 520) onScreenFrame:screen visibleFrame:visible];
    assert(assist.isSelectionBarVisible && assist.areHandlesVisible);
    RawSlotSpec s0 = {kTouchHidSlotTip, 1, toRawX(900, screen), toRawY(600, screen)};
    buildScreenReport(pkt, &s0, 1);
    [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:100.00];
    RawSlotSpec s1 = {kTouchHidSlotTip, 1, toRawX(902, screen), toRawY(540, screen)};
    buildScreenReport(pkt, &s1, 1);
    [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:100.08];
    assert(!assist.isSelectionBarVisible && !assist.areHandlesVisible);
    buildScreenReport(pkt, NULL, 0);
    [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:100.12];

    // (b) 2-finger gesture
    [assist presentSelectionInfo:editable fallbackAnchor:NSMakePoint(380, 520) onScreenFrame:screen visibleFrame:visible];
    RawSlotSpec two[2] = {
        {kTouchHidSlotTip, 1, toRawX(800, screen), toRawY(500, screen)},
        {kTouchHidSlotTip, 2, toRawX(920, screen), toRawY(500, screen)},
    };
    buildScreenReport(pkt, two, 2);
    [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:101.00];
    assert(!assist.isSelectionBarVisible && !assist.areHandlesVisible);
    buildScreenReport(pkt, NULL, 0);
    [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:101.05];

    // (c) Scroll wheel / key press
    [assist presentSelectionInfo:editable fallbackAnchor:NSMakePoint(380, 520) onScreenFrame:screen visibleFrame:visible];
    [assist injectScrollOrKey];
    assert(!assist.isSelectionBarVisible && !assist.areHandlesVisible);

    // (d) Touch keyboard typing
    [assist presentSelectionInfo:editable fallbackAnchor:NSMakePoint(380, 520) onScreenFrame:screen visibleFrame:visible];
    [assist notifyKeyboardTyped];
    assert(!assist.isSelectionBarVisible && !assist.areHandlesVisible);

    // (e) Touch-synthesized pointer guard vs real mouse/trackpad takeover
    [assist presentSelectionInfo:editable fallbackAnchor:NSMakePoint(380, 520) onScreenFrame:screen visibleFrame:visible];
    // Within 0.32 s of last touch (101.05), pointer motion does NOT falsely dismiss.
    [assist injectPointerMotion:NSMakePoint(700, 700) buttonOrWheel:NO now:101.18];
    [assist injectPointerMotion:NSMakePoint(730, 730) buttonOrWheel:NO now:101.20];
    assert(assist.isSelectionBarVisible);
    // After touch quiet window (> 0.32 s), >= 5 pt physical mouse/trackpad motion dismisses immediately!
    [assist injectPointerMotion:NSMakePoint(730, 730) buttonOrWheel:NO now:102.00];
    [assist injectPointerMotion:NSMakePoint(738, 732) buttonOrWheel:NO now:102.04];
    assert(!assist.isSelectionBarVisible && !assist.areHandlesVisible);
}

bool piano_island_host_shown;   // macOS's Dynamic Island

// What the three fingers bring up is under the island's strip (45 points at 1600 x 1068), and where it always was without one.
static void testFullScreenPullIsClearOfTheIsland(void) {
    const NSRect screen = NSMakeRect(0, 0, 1600, 1068);
    for (int island = 0; island < 2; ++island) {
        piano_island_host_shown = island;
        PianoTouchAssist *assist = [[PianoTouchAssist alloc] initWithLiveMonitors:NO];
        [assist setMockFullScreen:YES nativeAX:YES pid:7777 screenFrame:screen visibleFrame:screen];
        uint8_t pkt[kTouchHidScreenReportBytes];
        RawSlotSpec three[3];
        for (unsigned i = 0; i < 3; ++i) three[i] = (RawSlotSpec){kTouchHidSlotTip, i + 1, toRawX(660 + 140 * i, screen), toRawY(1010, screen)};
        buildScreenReport(pkt, three, 3);
        [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:300.0];
        for (unsigned i = 0; i < 3; ++i) three[i].ry = toRawY(964, screen);
        buildScreenReport(pkt, three, 3);
        [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:300.1];
        assert(assist.isFullScreenPullVisible);
        const CGFloat pulled = NSMaxY(screen) - NSMaxY(assist.fullScreenPanel.frame);
        buildScreenReport(pkt, NULL, 0);
        [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:300.2];
        assert(assist.isFullScreenCardExpanded);
        const CGFloat card = NSMaxY(screen) - NSMaxY(assist.fullScreenPanel.frame);
        static CGFloat before;
        if (island) assert(pulled == before + 33 && card == 53);   // both begin 8 points under the strip
        else before = pulled, assert(pulled >= 20 && card == 36);
        [assist dismissOverlays];
    }
    piano_island_host_shown = false;
}

static void testThreeFingerFullScreenPull(void) {
    PianoTouchAssist *assist = [[PianoTouchAssist alloc] initWithLiveMonitors:NO];
    const NSRect screen = NSMakeRect(0, 0, 1600, 1068);
    const NSRect visible = NSMakeRect(0, 0, 1600, 1040);

    __block unsigned fsActionCount = 0;
    __block TouchFsTileKind lastTileKind = TOUCH_TILE_EXIT_ONLY;
    __block pid_t lastFsPid = 0;
    assist.onMockFullScreenAction = ^(TouchFsTileKind tileKind, pid_t pid) {
        ++fsActionCount;
        lastTileKind = tileKind;
        lastFsPid = pid;
    };

    [assist setMockFullScreen:YES nativeAX:YES pid:7777 screenFrame:screen visibleFrame:visible];
    uint8_t pkt[kTouchHidScreenReportBytes];

    // 1. 1-finger and 2-finger top-edge downward swipes NEVER trigger fullscreen pull!
    for (unsigned count = 1; count <= 2; ++count) {
        RawSlotSpec down[2] = {
            {kTouchHidSlotTip, 1, toRawX(700, screen), toRawY(1030, screen)},
            {kTouchHidSlotTip, 2, toRawX(820, screen), toRawY(1030, screen)},
        };
        buildScreenReport(pkt, down, count);
        [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:200.0 + count];
        down[0].ry = toRawY(850, screen);
        down[1].ry = toRawY(850, screen);
        buildScreenReport(pkt, down, count);
        [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:200.1 + count];
        assert(!assist.isFullScreenPullVisible && !assist.isFullScreenCardExpanded && fsActionCount == 0);
        buildScreenReport(pkt, NULL, 0);
        [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:200.2 + count];
    }

    // 2. 3-finger downward swipe starting OUTSIDE top quarter (y = 600 < 801) does NOT trigger fullscreen pull.
    RawSlotSpec mid[3] = {
        {kTouchHidSlotTip, 1, toRawX(650, screen), toRawY(600, screen)},
        {kTouchHidSlotTip, 2, toRawX(800, screen), toRawY(600, screen)},
        {kTouchHidSlotTip, 3, toRawX(950, screen), toRawY(600, screen)},
    };
    buildScreenReport(pkt, mid, 3);
    [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:210.0];
    for (unsigned i = 0; i < 3; ++i) mid[i].ry = toRawY(450, screen);
    buildScreenReport(pkt, mid, 3);
    [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:210.1];
    assert(!assist.isFullScreenPullVisible && !assist.isFullScreenCardExpanded && fsActionCount == 0);
    buildScreenReport(pkt, NULL, 0);
    [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:210.2];

    // 3. 3-finger top-quarter pull by 46 pt (in 24..82 pt range) -> shows pull progress pill, then expands Exit/Split card!
    RawSlotSpec top3[3] = {
        {kTouchHidSlotTip, 1, toRawX(660, screen), toRawY(1010, screen)},
        {kTouchHidSlotTip, 2, toRawX(800, screen), toRawY(1015, screen)},
        {kTouchHidSlotTip, 3, toRawX(940, screen), toRawY(1005, screen)},
    };
    buildScreenReport(pkt, top3, 3);
    [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:220.00];
    for (unsigned i = 0; i < 3; ++i) top3[i].ry = toRawY(964, screen);
    buildScreenReport(pkt, top3, 3);
    [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:220.08];
    assert(assist.isFullScreenPullVisible && !assist.isFullScreenCardExpanded);
    buildScreenReport(pkt, NULL, 0);
    [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:220.14];
    assert(!assist.isFullScreenPullVisible && assist.isFullScreenCardExpanded && fsActionCount == 0);

    // Tap 左半屏 on the expanded split card.
    [assist tapFullScreenTileKind:TOUCH_TILE_LEFT_HALF];
    assert(!assist.isFullScreenCardExpanded && fsActionCount == 1 &&
           lastTileKind == TOUCH_TILE_LEFT_HALF && lastFsPid == 7777);

    // Verify Quartz tile rect math for left-half, right-half and fill.
    const TouchRect qLeft = touch_fs_tile_quartz_rect(TOUCH_TILE_LEFT_HALF, (TouchRect){0, 0, 1600, 1040}, 1068);
    const TouchRect qRight = touch_fs_tile_quartz_rect(TOUCH_TILE_RIGHT_HALF, (TouchRect){0, 0, 1600, 1040}, 1068);
    const TouchRect qFill = touch_fs_tile_quartz_rect(TOUCH_TILE_FILL, (TouchRect){0, 0, 1600, 1040}, 1068);
    assert(qLeft.x == 0 && qLeft.y == 28 && qLeft.w == 800 && qLeft.h == 1040);
    assert(qRight.x == 800 && qRight.y == 28 && qRight.w == 800 && qRight.h == 1040);
    assert(qFill.x == 0 && qFill.y == 28 && qFill.w == 1600 && qFill.h == 1040);

    // 4. Deep 3-finger top-quarter pull (>= 82 pt) -> immediately exits full-screen on release!
    [assist setMockFullScreen:YES nativeAX:YES pid:8888 screenFrame:screen visibleFrame:visible];
    RawSlotSpec deep3[3] = {
        {kTouchHidSlotTip, 1, toRawX(680, screen), toRawY(1020, screen)},
        {kTouchHidSlotTip, 2, toRawX(800, screen), toRawY(1020, screen)},
        {kTouchHidSlotTip, 3, toRawX(920, screen), toRawY(1020, screen)},
    };
    buildScreenReport(pkt, deep3, 3);
    [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:222.00];
    for (unsigned i = 0; i < 3; ++i) deep3[i].ry = toRawY(900, screen);  // dy = 120 >= 82
    buildScreenReport(pkt, deep3, 3);
    [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:222.10];
    assert(assist.isFullScreenPullVisible);
    buildScreenReport(pkt, NULL, 0);
    [assist injectScreenReport:pkt length:sizeof(pkt) screenFrame:screen now:222.16];
    assert(!assist.isFullScreenPullVisible && !assist.isFullScreenCardExpanded);
    assert(fsActionCount == 2 && lastTileKind == TOUCH_TILE_EXIT_ONLY && lastFsPid == 8888);
}

int main(void) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        NSApp.activationPolicy = NSApplicationActivationPolicyProhibited;
        testHidReportParserAndFilters();
        testRotatedPanelAxesAndQuartz();
        testWhereNothingShows();
        testLiftWhileDraggingHandle();
        testSelectionHandlesActionBarAndAutoHide();
        testThreeFingerFullScreenPull();
        testFullScreenPullIsClearOfTheIsland();
        puts("osk u2/u3 host PASS");
    }
    return 0;
}
