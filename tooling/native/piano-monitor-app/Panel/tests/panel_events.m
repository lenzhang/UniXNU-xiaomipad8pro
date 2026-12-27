// SPDX-License-Identifier: BSD-2-Clause-Patent
// Link the actual delegate. No NSApplication, status item, window or I/O source is created.
#import "PianoPanel.h"
#import "StatusPopoverView.h"
#include <assert.h>

// No defaults domain and no controller view. The real controller decides which samples to request.
@interface Selection : ErhaiPrefStore
@end
@implementation Selection
- (ErhaiPrefs)prefs {
    ErhaiPrefs p = {0};
    p.flags[ErhaiFlagPanelCompute] = p.flags[ErhaiFlagPanelNetwork] = YES;
    return p;
}
@end

static void details(void) {
    ErhaiStatusPopoverController *c = [[ErhaiStatusPopoverController alloc]
        initWithModel:[ErhaiPanelModel new] store:[Selection new]];
    assert(!c.expanded && c.detailsNeeded == ErhaiDetailMemory);
    c.expanded = YES;
    ErhaiDetail full = ErhaiDetailMemory | ErhaiDetailClusters | ErhaiDetailLoad |
                       ErhaiDetailHardware | ErhaiDetailAddresses;
    assert(c.detailsNeeded == full);
    c.customizeMode = YES;
    assert(!c.detailsNeeded);
    c.customizeMode = NO;
    assert(c.detailsNeeded == full);
    c.expanded = NO;
    assert(c.detailsNeeded == ErhaiDetailMemory && !c.isViewLoaded);
    puts("PASS collapsed, expanded, customize, restore, collapse");
}


@interface ErhaiStatusApp : NSObject
- (void)onThermalChange:(NSNotification *)notification;
- (void)popoverWillClose:(NSNotification *)notification;
- (void)popoverDidClose:(NSNotification *)notification;
- (void)refreshPopoverTelemetry;
@end

@interface Recorder : ErhaiStatusApp
@property unsigned refreshes;
@end
@implementation Recorder
- (void)refreshPopoverTelemetry {
    assert(NSThread.isMainThread);
    self.refreshes++;
}
@end

// Post on a worker while the main thread is completing a close. A FIFO marker
// on main proves that the asynchronous delivery ran before the assertion.
static void post(Recorder *app, BOOL close) {
    dispatch_group_t sent = dispatch_group_create();
    dispatch_group_async(sent, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        [app onThermalChange:nil];
    });
    dispatch_group_wait(sent, DISPATCH_TIME_FOREVER);
    if (close) [app popoverWillClose:nil];
    __block BOOL done = NO;
    dispatch_async(dispatch_get_main_queue(), ^{ done = YES; CFRunLoopStop(CFRunLoopGetMain()); });
    while (!done) CFRunLoopRun();
}

int main(void) {
    @autoreleasepool {
        details();
        Recorder *app = [Recorder new];
        [app setValue:@YES forKey:@"popoverOpen"];
        post(app, NO);
        assert(app.refreshes == 1);
        post(app, YES);
        if (app.refreshes != 1) {
            fputs("FAIL queued observer refreshed during close animation\n", stderr);
            return 1;
        }
        [app popoverDidClose:nil];
        post(app, NO);
        assert(app.refreshes == 1);
        [app setValue:@YES forKey:@"popoverOpen"];
        post(app, NO);
        assert(app.refreshes == 2);
        puts("PASS thermal delivery open, closing, reopened");
    }
}
