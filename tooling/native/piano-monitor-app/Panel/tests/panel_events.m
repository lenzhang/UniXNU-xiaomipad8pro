// SPDX-License-Identifier: BSD-2-Clause-Patent
// Link the actual delegate. No NSApplication, status item, window or I/O source is created.
#import "PianoPanel.h"
#import "StatusFormat.h"
#import "UpdateChecker.h"
#include <assert.h>

// A tablet whose kernel was updated before its components: the version says so.
static void versionSkew(void) {
    NSString *(^label)(NSString *, NSString *) = ^(NSString *kernel, NSString *components) {
        return ErhaiSystemVersionLabel(kernel, components, @"feedbead00");
    };
    // No bundle here: L() answers with the key, so the format's own key shows in place of the sentence.
    assert([label(@"1.2.1", @"1.2.0") containsString:@"version.componentsPending"]);
    assert([label(@"1.2.0", @"1.2.1") containsString:@"version.kernelOlder"]);
    assert([label(@"1.2.1", @"1.2.1") containsString:@"v1.2.1"] && [label(nil, @"1.2.1") containsString:@"v1.2.1"]);
    puts("PASS version: kernel ahead, kernel older, both the same, kernel unknown");
}

// The question before an upgrade: a version that is installed already is only installed again, and an unknown answer says so.
static void upgradeQuestion(void) {
    NSString *(^title)(ErhaiUpdateState, BOOL, NSString *) = ^(ErhaiUpdateState state, BOOL offered, NSString *installed) {
        return [ErhaiUpgradeQuestion(state, offered, installed) componentsJoinedByString:@"|"];
    };
    assert([title(ErhaiUpdateStateUpToDate, NO, @"1.3.3") hasPrefix:@"upgrade.againTitle|upgrade.againBody|upgrade.againButton"]);
    assert([title(ErhaiUpdateStateAvailable, NO, @"1.3.3") hasPrefix:@"upgrade.confirmTitle|upgrade.confirmBody|"]);
    assert([title(ErhaiUpdateStateUpToDate, YES, @"1.3.3") hasPrefix:@"upgrade.confirmTitle|upgrade.confirmBody|"]);
    assert([title(ErhaiUpdateStateUpToDate, NO, nil) hasPrefix:@"upgrade.confirmTitle|upgrade.confirmBody|"]);
    for (NSNumber *state in @[@(ErhaiUpdateStateIdle), @(ErhaiUpdateStateChecking), @(ErhaiUpdateStateFailed)])
        assert([title(state.integerValue, NO, @"1.3.3") hasPrefix:@"upgrade.confirmTitle|upgrade.unknownBody"]);
    assert([ErhaiUpgradeVersions(@"1.3.11", @"1.3.12") isEqualToString:@"v1.3.11 → v1.3.12"]);
    assert([ErhaiUpgradeVersions(@"1.3.12", @"1.3.12") isEqualToString:@"v1.3.12"] && [ErhaiUpgradeVersions(nil, @"1.3.12") isEqualToString:@"v1.3.12"]);
    assert([ErhaiUpgradeVersions(@"1.3.11", nil) isEqualToString:@"v1.3.11"] && ![ErhaiUpgradeVersions(nil, nil) length]);
    puts("PASS upgrade question: new version, the same version again, not known");
}

@interface ErhaiStatusApp : NSObject
- (void)onThermalChange:(NSNotification *)notification;
- (void)popoverWillClose:(NSNotification *)notification;
@end

// The services as main.m sees them; the calls it makes that are not of this test are of no effect.
@interface Services : NSObject
@property BOOL watching;
@property unsigned updates;
@end
@implementation Services
- (void)setPanelOpen:(BOOL)open {
    self.watching = open;
}
- (void)updateSamples:(PianoSamples *)samples {
    (void)samples;
    assert(NSThread.isMainThread);
    self.updates++;
}
@end

// Post on a worker while the main thread is completing a close. A FIFO marker
// on main proves that the asynchronous delivery ran before the assertion.
static void post(ErhaiStatusApp *app, BOOL close) {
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
        versionSkew();
        upgradeQuestion();
        Services *services = [Services new];
        ErhaiStatusApp *app = [ErhaiStatusApp new];
        [app setValue:services forKey:@"services"];
        services.watching = YES;
        post(app, NO);
        assert(services.updates == 1);
        post(app, YES);
        if (services.updates != 1) {
            fputs("FAIL queued observer refreshed during close animation\n", stderr);
            return 1;
        }
        post(app, NO);
        assert(services.updates == 1);
        services.watching = YES;
        post(app, NO);
        assert(services.updates == 2);
        puts("PASS thermal delivery open, closing, reopened");
    }
}
