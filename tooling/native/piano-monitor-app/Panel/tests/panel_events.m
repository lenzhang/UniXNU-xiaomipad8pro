// SPDX-License-Identifier: BSD-2-Clause-Patent
// Link the actual delegate. No NSApplication, status item, window or I/O source is created.
#import "PianoPanel.h"
#import "StatusFormat.h"
#import "StatusPopoverView.h"
#import "UpdateChecker.h"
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


// The hosted actions (flashlight, Restart and Update) show with the details collapsed; the history only with them.
static void hosted(void) {
    ErhaiPanelModel *model = [ErhaiPanelModel new];
    model.deviceName = model.macOSLabel = @"Piano";
    model.deviceSymbol = @"ipad.landscape";
    model.clusterNames = @[];
    model.controls = @[];
    ErhaiStatusPopoverController *c = [[ErhaiStatusPopoverController alloc] initWithModel:model store:[Selection new]];
    NSView *(^content)(CGFloat) = ^NSView *(CGFloat height) {
        NSView *view = [NSView new];
        [view.heightAnchor constraintEqualToConstant:height].active = YES;
        return view;
    };
    c.actionsView = content(40);
    c.historyView = content(70);
    [c loadView];
    CGFloat before = c.preferredContentSize.height;
    assert(!c.actionsView.superview.hidden && c.historyView.superview.hidden);
    assert(NSHeight(c.actionsView.superview.frame) == 40 + 2 * kInset);
    void (^refresh)(void) = ^{
        const double none[1] = {0};
        [c updateWithCpu:(ErhaiCpuSample){0} cpuSparkline:none cpuCount:0 memory:(ErhaiMemSample){0}
                 details:(ErhaiPanelDetails){0} network:(ErhaiNetSample){0} rxSparkline:none txSparkline:none
                netCount:0 power:(ErhaiPowerSample){0} thermalState:NSProcessInfoThermalStateNominal];
    };
    refresh();
    // An update is offered: the next refresh makes room for it, with every reading as before.
    c.actionsView.constraints.firstObject.constant = 90;
    refresh();
    assert(NSHeight(c.actionsView.superview.frame) == 90 + 2 * kInset);
    assert(c.preferredContentSize.height >= before + 50);
    c.expanded = YES;
    assert(!c.actionsView.superview.hidden && !c.historyView.superview.hidden);
    puts("PASS hosted actions collapsed, grown, expanded");
}

static void drawersAndRedaction(void) {
    ErhaiPanelModel *model = [ErhaiPanelModel new];
    model.deviceName = model.macOSLabel = @"Piano";
    model.deviceSymbol = @"ipad.landscape";
    model.platformVersion = @"1.0.0-rc";
    model.clusterNames = @[];
    model.controls = @[];
    ErhaiStatusPopoverController *c = [[ErhaiStatusPopoverController alloc] initWithModel:model store:[Selection new]];
    [c loadView];
    assert(((NSView *)[c valueForKey:@"packsDrawer"]).hidden);
    assert(((NSView *)[c valueForKey:@"telemetryDrawer"]).hidden);
    assert(((NSView *)[c valueForKey:@"aboutDrawer"]).hidden);
    assert(((NSView *)[c valueForKey:@"alertBanner"]).hidden);
    assert(!((NSView *)[c valueForKey:@"brandFooter"]).hidden);

    // Cover & Power Button card shows when ErhaiFlagPanelPower is on, and reflects live state & selection updates.
    ErhaiPanelModel *pm = [ErhaiPanelModel new];
    pm.deviceName = pm.macOSLabel = @"Piano";
    pm.deviceSymbol = @"ipad.landscape";
    pm.platformVersion = @"1.1.0";
    pm.clusterNames = @[];
    pm.controls = @[];
    ErhaiPrefStore *powerPrefs = [[ErhaiPrefStore alloc] initWithProfileDefaults:@{@"ShowPanelPower": @YES}];
    ErhaiStatusPopoverController *pc = [[ErhaiStatusPopoverController alloc] initWithModel:pm store:powerPrefs];
    [pc loadView];
    NSView *policyCard = [pc valueForKey:@"tabletPolicyCard"];
    assert(!policyCard.hidden && NSHeight(policyCard.frame) == 170.0);
    PianoLiveState *ls = [PianoLiveState new];
    ls.powerSettingsAvailable = YES;
    ls.powerSettingsKernelOk = YES;
    ls.lidSleepOnBattery = NO;
    ls.powerKeyDisplayOff = YES;
    ls.autoBrightnessOn = NO;
    ls.autoDeepSleepOn = YES;
    [pc updatePianoState:ls];
    NSTextField *lidDesc = [pc valueForKey:@"lidDescLabel"];
    NSTextField *keyDesc = [pc valueForKey:@"keyDescLabel"];
    assert(lidDesc.stringValue.length > 0 && keyDesc.stringValue.length > 0);

    // Unified Liquid Glass Control Center header replaces legacy 2x2 tileGrid when hosted.
    NSView *glassStub = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, kInnerWidth, 240)];
    [glassStub.heightAnchor constraintEqualToConstant:240.0].active = YES;
    pc.controlCenterView = glassStub;
    assert(!((NSView *)[pc valueForKey:@"controlCenterBox"]).hidden);
    assert(((NSView *)[pc valueForKey:@"tileGrid"]).hidden);
    assert(NSHeight(((NSView *)[pc valueForKey:@"controlCenterBox"]).frame) == 240.0);

    NSString *ip4 = [NSString stringWithFormat:@"%u.%u.%u.%u", 192u, 168u, 1u, 42u];
    NSString *ip6 = [NSString stringWithFormat:@"%@::%@", @"fe80", @"1a2b:3c4d:5e6f:7890"];
    NSString *home = [NSString stringWithFormat:@"/%@/%@", @"Users", @"testperson"];
    NSString *raw = [NSString stringWithFormat:
                     @"Serial: ABCDEF123456\n"
                      "UUID=12345678-1234-5678-9ABC-DEF012345678\n"
                      "IP=%@ IPv6=%@\n"
                      "MAC=aa:bb:cc:dd:ee:ff\n"
                      "SSID: MyHomeNet\n"
                      "Path=%@/file\n",
                     ip4, ip6, home];
    NSString *red = ErhaiRedactDiagnostics(raw);
    assert(![red containsString:@"ABCDEF123456"]);
    assert(![red containsString:@"12345678-1234-5678-9ABC-DEF012345678"]);
    assert(![red containsString:ip4]);
    assert(![red containsString:ip6]);
    assert(![red containsString:@"aa:bb:cc:dd:ee:ff"]);
    assert(![red containsString:@"MyHomeNet"]);
    assert(![red containsString:@"testperson"]);
    puts("PASS drawers default collapsed and diagnostics redacted");
}

// A tablet whose kernel was updated before its components: no green check mark of the older release.
static void versionSkew(void) {
    NSString *(^pill)(NSString *, NSString *) = ^(NSString *kernel, NSString *components) {
        ErhaiPanelModel *m = [ErhaiPanelModel new];
        m.deviceName = m.macOSLabel = @"Piano";
        m.deviceSymbol = @"ipad.landscape";
        m.platformVersion = components;
        m.platformCommit = @"feedbead00";
        m.kernelVersion = kernel;
        m.clusterNames = @[];
        m.controls = @[];
        ErhaiStatusPopoverController *c = [[ErhaiStatusPopoverController alloc] initWithModel:m store:[Selection new]];
        [c loadView];
        [c updatePianoState:[PianoLiveState new]];
        assert(!((NSView *)[c valueForKey:@"versionPill"]).hidden);
        NSString *drawer = ((NSTextField *)[c valueForKey:@"sysPackSub"]).stringValue;
        NSString *text = [[c valueForKey:@"versionPill"] valueForKey:@"text"];
        return [NSString stringWithFormat:@"%@|%@", text, drawer];
    };
    // No bundle here: L() answers with the key, so the format's own key shows in place of the sentence.
    assert([pill(@"1.2.1", @"1.2.0") containsString:@"version.componentsPending"]);
    assert([pill(@"1.2.0", @"1.2.1") containsString:@"version.kernelOlder"]);
    for (NSString *kernel in @[@"1.2.1", @""]) {
        NSString *same = pill(kernel.length ? kernel : nil, @"1.2.1");
        assert(![same containsString:@"version.componentsPending"] && ![same containsString:@"version.kernelOlder"]);
        assert([same containsString:@"cc.version.upToDate"] && [same containsString:@"v1.2.1"]);
    }
    puts("PASS version pill: kernel ahead, kernel older, both the same, kernel unknown");
}

// The numbers of the Performance card fit their labels at every clock, in both languages, and a rate nobody knows leaves no "--".
static void perfCard(void) {
    ErhaiPanelModel *m = [ErhaiPanelModel new];
    m.deviceName = m.macOSLabel = @"Piano";
    m.deviceSymbol = @"ipad.landscape";
    m.clusterNames = @[];
    m.controls = @[];
    ErhaiStatusPopoverController *c = [[ErhaiStatusPopoverController alloc] initWithModel:m store:[Selection new]];
    [c loadView];
    PianoLiveState *ls = [PianoLiveState new];
    void (^refresh)(void) = ^{
        const double none[1] = {0};
        [c updatePianoState:ls];
        [c updateWithCpu:(ErhaiCpuSample){.valid = YES, .totalPercent = 100.0} cpuSparkline:none cpuCount:0 memory:(ErhaiMemSample){0}
                 details:(ErhaiPanelDetails){0} network:(ErhaiNetSample){0} rxSparkline:none txSparkline:none
                netCount:0 power:(ErhaiPowerSample){0} thermalState:NSProcessInfoThermalStateNominal];
    };
    NSTextField *cpu = [c valueForKey:@"perfCpuLabel"], *gpu = [c valueForKey:@"perfGpuLabel"], *display = [c valueForKey:@"perfDisplayLabel"];
    refresh();
    assert(display.hidden);
    ls.panelHz = 120;
    refresh();
    assert(!display.hidden);
    // No bundle here: the sentence comes from the tables, the value from the code.
    void (^fits)(NSTextField *, NSString *) = ^(NSTextField *label, NSString *text) {
        label.stringValue = text;
        CGFloat need = label.cell.cellSize.width;
        if (need > NSWidth(label.frame)) {
            fprintf(stderr, "FAIL \"%s\" needs %.1f of %.1f points\n", text.UTF8String, need, NSWidth(label.frame));
            exit(1);
        }
    };
    for (NSString *locale in @[@"en", @"zh-Hans"]) {
        NSDictionary *table = [NSDictionary dictionaryWithContentsOfFile:[locale stringByAppendingString:@".lproj/Localizable.strings"]];
        assert(table[@"cc.perf.cpu"]);
        for (NSNumber *mhz in @[@307, @1017.6, @3532.8, @4320, @4888.8]) {
            NSString *value = [NSString stringWithFormat:@"%@/%@ GHz", ErhaiGHz(mhz.doubleValue), ErhaiGHz(mhz.doubleValue)];
            fits(cpu, [NSString stringWithFormat:table[@"cc.perf.cpu"], value]);
        }
        fits(cpu, [NSString stringWithFormat:table[@"cc.perf.cpu"], ErhaiPercent(100.0)]);
        fits(gpu, [NSString stringWithFormat:table[@"cc.perf.gpu"], @"1100 MHz"]);
        fits(display, [NSString stringWithFormat:table[@"cc.perf.display"], ErhaiHz(144)]);
    }
    puts("PASS performance card: both CPU clocks, GPU and panel rate fit; an unknown rate is left out");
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
    puts("PASS upgrade question: new version, the same version again, not known");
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
        hosted();
        drawersAndRedaction();
        versionSkew();
        perfCard();
        upgradeQuestion();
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
