// SPDX-License-Identifier: BSD-2-Clause-Patent
// Link the actual delegate. No NSApplication, status item, window or I/O source is created.
#import "PianoPanel.h"
#include <assert.h>

@interface ErhaiStatusApp : NSObject
- (void)onThermalChange:(NSNotification *)notification;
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
    if (close) [app popoverDidClose:nil];
    __block BOOL done = NO;
    dispatch_async(dispatch_get_main_queue(), ^{ done = YES; CFRunLoopStop(CFRunLoopGetMain()); });
    while (!done) CFRunLoopRun();
}

int main(void) {
    @autoreleasepool {
        Recorder *app = [Recorder new];
        [app setValue:@YES forKey:@"popoverOpen"];
        post(app, NO);
        assert(app.refreshes == 1);
        post(app, YES);
        assert(app.refreshes == 1);
        [app setValue:@YES forKey:@"popoverOpen"];
        post(app, NO);
        assert(app.refreshes == 2);
        puts("PASS thermal delivery open, closing, reopened");
    }
}
