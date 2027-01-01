// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// An open panel stays where it opened, whatever the menu bar item does (W-554): the decision, then the actual delegate with an item that
// moves, grows and goes behind "«". Nothing comes on a screen: the calls that would show a window are replaced.
#import "PianoPanel.h"
#import "PanelAnchor.h"
#import <objc/runtime.h>
#include <assert.h>

@interface ErhaiStatusApp : NSObject
@property (nonatomic, strong) id statusItem;
@property (nonatomic, strong) NSPopover *popover;
- (void)togglePopover:(id)sender;
- (void)onScreenParametersChange:(NSNotification *)notification;
- (void)updateStatusBarImage;
@end

// Stands for the status item, its button and the button's window.
@interface Item : NSObject
@property NSRect frame;
@property CGFloat length;
@end
@implementation Item
- (id)button { return self; }
- (id)window { return self; }
@end

@interface Services : NSObject
@property CGFloat room;
@property unsigned screenChanges;
@end
@implementation Services
- (void)fitPanel:(CGFloat)available { self.room = available; }
- (void)screenChanged { self.screenChanges++; }
- (BOOL)sampling { return NO; }
@end

static BOOL shown;
static unsigned shows;
static NSWindow *hangsOn;
static NSRect below;   // in screen coordinates

static void replace(Class class, SEL name, id block) {
    method_setImplementation(class_getInstanceMethod(class, name), imp_implementationWithBlock(block));
}

static void decision(void) {
    const NSRect tablet = NSMakeRect(0, 0, 1600, 1068), upright = NSMakeRect(0, 0, 1068, 1600), under = NSMakeRect(0, -1080, 1920, 1080);
    const NSRect item = NSMakeRect(920, 1023, 260, 45);
    assert(piano_panel_item_seen(item, tablet) && NSEqualRects(piano_panel_anchor(item, tablet, 1023), item));
    assert(piano_panel_item_seen(NSMakeRect(620, 1570, 28, 30), upright));
    const NSRect away[] = {
        { { 0, -45 }, { 260, 45 } },       // behind "«"
        { { 1400, 1023 }, { 260, 45 } },   // too wide: it ends beyond the screen
        { { 920, 1068 }, { 260, 45 } },    // the menu bar is hidden in full screen
        NSZeroRect,                        // no window yet
    };
    for (size_t i = 0; i < sizeof away / sizeof *away; ++i) {
        assert(!piano_panel_item_seen(away[i], tablet));
        const NSRect end = piano_panel_anchor(away[i], tablet, 1023);
        assert(NSMinY(end) == 1023 && NSMaxX(end) <= 1600 && NSMinX(end) > 1500 && NSHeight(end) > 0);
    }
    assert(!piano_panel_item_seen(away[0], under));   // nor is it an item of a display below the first one
    assert(NSHeight(piano_panel_anchor(NSZeroRect, tablet, 1068)) > 0);   // full screen without a menu bar
    puts("PASS panel's place: below the item where it is seen, else at the right end of the menu bar");
}

int main(void) {
    @autoreleasepool {
        decision();
        NSScreen *screen = NSScreen.mainScreen;
        if (!screen) { puts("VOID the delegate's panel: no display here"); return 0; }
        replace(NSWindow.class, @selector(orderFrontRegardless), ^(NSWindow *w) { (void)w; });
        replace(NSPopover.class, @selector(isShown), ^BOOL(NSPopover *p) { (void)p; return shown; });
        replace(NSPopover.class, @selector(performClose:), ^(NSPopover *p, id sender) { (void)p; (void)sender; shown = NO; });
        replace(NSPopover.class, @selector(showRelativeToRect:ofView:preferredEdge:), ^(NSPopover *p, NSRect rect, NSView *view, NSRectEdge edge) {
            (void)p;
            assert([view isKindOfClass:NSView.class] && edge == NSRectEdgeMinY);   // the item's button is no view here
            shown = YES;
            shows++;
            hangsOn = view.window;
            below = [view.window convertRectToScreen:[view convertRect:rect toView:nil]];
        });
        const NSRect s = screen.frame;
        const NSRect at = NSMakeRect(NSMidX(s) + 100, NSMaxY(s) - 30, 200, 30);
        Item *item = [Item new];
        Services *services = [Services new];
        ErhaiStatusApp *app = [ErhaiStatusApp new];
        [app setValue:services forKey:@"services"];
        app.statusItem = item;
        app.popover = [NSPopover new];

        item.frame = at;
        [app togglePopover:nil];
        assert(shown && shows == 1 && NSEqualRects(below, at) && hangsOn.ignoresMouseEvents);
        assert(services.room == NSMinY(at) - NSMinY(screen.visibleFrame) - 28);

        // The item narrower, wider than the screen, behind "«"; another refresh rate. The panel is not shown anew and its anchor stays.
        const NSRect moves[] = { { { NSMidX(s) + 240, NSMinY(at) }, { 60, 30 } }, { at.origin, { 5000, 30 } }, { { 0, -30 }, { 200, 30 } }, NSZeroRect };
        for (size_t i = 0; i < sizeof moves / sizeof *moves; ++i) {
            item.frame = moves[i];
            [app onScreenParametersChange:nil];
            assert(shown && shows == 1 && NSEqualRects(hangsOn.frame, at));
        }

        // Another press closes it; opened while the item is behind "«" it is at the right end, and stays there when the item is back.
        [app togglePopover:nil];
        assert(!shown && services.screenChanges == 4);
        [app onScreenParametersChange:nil];   // the settings window is told also while the panel is closed
        assert(!shown && shows == 1 && services.screenChanges == 5);
        [app togglePopover:nil];
        assert(shown && shows == 2 && NSMaxX(below) <= NSMaxX(s) && NSMinX(below) > NSMaxX(s) - 50 && NSMinY(below) >= NSMaxY(screen.visibleFrame) - 50);
        const NSRect end = hangsOn.frame;
        item.frame = at;
        [app onScreenParametersChange:nil];
        assert(shows == 2 && NSEqualRects(hangsOn.frame, end));

        // The screen it was placed for is gone (the tablet was turned): placed once more, on the one there is.
        [app setValue:[NSValue valueWithRect:NSMakeRect(0, 0, 11, 17)] forKey:@"panelScreen"];
        [app onScreenParametersChange:nil];
        assert(shown && shows == 3 && NSEqualRects(below, at));
        [app onScreenParametersChange:nil];
        assert(shows == 3);
        puts("PASS open panel: stays while the item moves, changes its width or goes behind «; placed anew only for another screen size");
    }
}
