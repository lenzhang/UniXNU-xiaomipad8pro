// SPDX-License-Identifier: BSD-2-Clause-Patent
// ErhaiStatus: a lightweight macOS menu bar utility. Shows live CPU, memory, network and power telemetry in a Retina
// menu bar item and a Control Center–style popover; a device profile adds its own readings, quick controls and a
// switch to restart into other operating systems.
#import <AppKit/AppKit.h>
#import <IOKit/ps/IOPowerSources.h>
#import <QuartzCore/QuartzCore.h>
#import <ServiceManagement/ServiceManagement.h>
#import "PianoPanel.h"
#import "Controls.h"
#import "MenuBarRenderer.h"
#import "Prefs.h"
#import "Profile.h"
#import "StatusFormat.h"
#import "StatusPopoverView.h"
#import "UpdateChecker.h"
#include <math.h>
#include <time.h>

static void limitedPowerCallback(void *context);
static void *kAppearanceKVOContext = &kAppearanceKVOContext;

@interface ErhaiStatusApp : NSObject <NSApplicationDelegate, NSPopoverDelegate, ErhaiStatusPopoverDelegate>
@property (nonatomic, strong) id<PianoPanelServices> services;
@property (nonatomic, strong) NSStatusItem *statusItem;
@property (nonatomic, strong) NSPopover *popover;
@property (nonatomic, strong) NSMenu *moreMenu;
@end

@implementation ErhaiStatusApp {
    ErhaiProfile *_profile;
    ErhaiPrefStore *_store;
    ErhaiMetricsCollector *_metrics;
    ErhaiMenuBarRenderer *_barRenderer;
    ErhaiStatusPopoverController *_popoverController;
    ErhaiUpdateController *_toolUpdater;
    ErhaiUpdateController *_platformUpdater;
    NSArray<ErhaiControl *> *_controls;
    NSMutableDictionary<NSString *, NSStatusItem *> *_controlItems;
    NSString *_toolVersion;
    NSString *_toolCommit;
    NSURL *_toolURL;

    NSString *_lastBarSignature;
    CALayer *_barContentLayer;
    ErhaiBarLayerState _barState;
    NSAppearanceName _lastAppearanceName;
    NSStatusBarButton *_observedButton;

    ErhaiCpuSample _cpu;
    ErhaiMemSample _mem;
    ErhaiNetSample _net;
    ErhaiPanelDetails _details;
    ErhaiPowerSample _power;
    NSProcessInfoThermalState _thermalState;

    double _cpuHistory[kErhaiSparklineCap];
    unsigned _cpuHistoryCount;
    double _rxHistory[kErhaiSparklineCap];
    double _txHistory[kErhaiSparklineCap];
    unsigned _netHistoryCount;

    BOOL _popoverOpen;
    uint64_t _lastPopoverCloseTick;
    CFRunLoopSourceRef _limitedPowerSource;

    NSMenuItem *_updateMenuItem;
    NSMenuItem *_toolUpdateMenuItem;
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    _profile = [ErhaiProfile load];
    _store = [[ErhaiPrefStore alloc] initWithProfileDefaults:_profile.defaultPrefs];
    _controls = ErhaiMakeControls(_profile, _store);

    NSDictionary *info = [NSBundle mainBundle].infoDictionary;
    _toolVersion = info[@"CFBundleShortVersionString"];
    _toolCommit = info[@"ErhaiStatusCommit"];
    _toolURL = _profile.platformURL;

    _metrics = [[ErhaiMetricsCollector alloc] initWithProfile:_profile];
    _thermalState = [NSProcessInfo processInfo].thermalState;
    _popoverController = [[ErhaiStatusPopoverController alloc]
        initWithModel:[ErhaiPanelModel modelWithProfile:_profile metrics:_metrics controls:_controls] store:_store];
    _popoverController.delegate = self;
    _popoverController.controlCenterView = self.services.controlCenterView;
    _popoverController.historyView = self.services.historyView;
    _popoverController.actionsView = self.services.actionsView;
    __weak typeof(self) weakSelf = self;
    [self.services setUpdateRequest:^{
        [weakSelf requestUpdate];
    }];
    [self.services setControlCenterCallbacksWithDismiss:^{
        if (weakSelf.popover.shown) [weakSelf.popover performClose:nil];
    } checkOTA:^{
        [weakSelf handleControlCenterWirelessOTA];
    }];
    for (ErhaiControl *control in _controls) {
        control.onChange = ^{
            [weakSelf controlChanged];
        };
    }

    _barRenderer = [[ErhaiMenuBarRenderer alloc] init];

    // A development build, without a version, is not offered updates.
    if (!_profile.managesApp && _toolVersion && info[@"ErhaiStatusRepository"]) {
        _toolUpdater = [[ErhaiUpdateController alloc] initWithRepository:info[@"ErhaiStatusRepository"]
                                                          currentVersion:_toolVersion
                                                                   title:info[@"CFBundleName"]
                                                                    hint:L(@"changelog.toolHint")
                                                              upgradeURL:nil];
        _toolUpdater.onStateChange = ^{
            [weakSelf refreshUpdateState];
        };
    }
    if (_profile.platformGithub && _profile.platformVersion) {
        _platformUpdater = [[ErhaiUpdateController alloc] initWithRepository:_profile.platformGithub
                                                              currentVersion:[self installedVersion]
                                                                       title:_profile.platformName
                                                                        hint:L(@"changelog.platformHint")
                                                                  upgradeURL:_profile.upgradeURL];
        _platformUpdater.onStateChange = ^{
            [weakSelf refreshUpdateState];
        };
        _platformUpdater.onUpgradeAction = ^{
            [weakSelf popoverRequestMaintUpgrade];
        };
    }

    [self buildStatusBarAndPopover];
    [self buildMoreMenu];
    [self rebuildControlItems];
    for (ErhaiControl *control in _controls) [control refresh];
    _popoverController.launchAtLogin = SMAppService.mainAppService.status == SMAppServiceStatusEnabled;

    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onThermalChange:)
                                                 name:NSProcessInfoThermalStateDidChangeNotification
                                               object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onThermalChange:)
                                                 name:NSProcessInfoPowerStateDidChangeNotification
                                               object:nil];
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onScreenParametersChange:)
                                                 name:NSApplicationDidChangeScreenParametersNotification
                                               object:nil];

    // MonitorModel owns the only clock, including its pause on lock, sleep and session changes.
    [self.services setClosedInterval:_store.prefs.refreshSec];
    [self.services startSampling:^{
        [weakSelf sampleTick];
    }];
    [self sampleTick];
    [self.services presentOnboardingIfNeeded];
}

- (void)applicationWillTerminate:(NSNotification *)notification {
    (void)notification;
    [self detachLimitedPowerSource];
    ErhaiStopControls(_controls);
    self.services = nil;
    if (_observedButton) {
        [_observedButton removeObserver:self forKeyPath:@"effectiveAppearance" context:kAppearanceKVOContext];
        _observedButton = nil;
    }
    [[NSNotificationCenter defaultCenter] removeObserver:self];
}

- (void)sampleAllForPanel {
    _cpu = [_metrics sampleCpu];
    _mem = [_metrics sampleMemory];
    _net = [_metrics sampleNetwork];
    _details = [_metrics sampleDetails:[_popoverController detailsNeeded] primaryInterface:_net.primaryInterface];
    _power = [_metrics readPowerFull:YES];
    [self.services updateDetails:&_details power:&_power];
    _thermalState = [NSProcessInfo processInfo].thermalState;
    [self pushCpuSparklineSample];
    [self pushNetSparklineSample];
    [self refreshPopoverTelemetry];
}

#pragma mark - Status Items & Menus

- (void)buildStatusBarAndPopover {
    self.statusItem = [[NSStatusBar systemStatusBar] statusItemWithLength:NSVariableStatusItemLength];
    NSStatusBarButton *btn = self.statusItem.button;
    btn.title = @"";
    btn.imagePosition = NSImageOnly;
    if (btn) {
        btn.wantsLayer = YES;
        _barContentLayer = [CALayer layer];
        _barContentLayer.contentsGravity = kCAGravityCenter;
        _barContentLayer.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
        _barContentLayer.frame = btn.bounds;
        [btn.layer addSublayer:_barContentLayer];
        [btn addObserver:self forKeyPath:@"effectiveAppearance" options:0 context:kAppearanceKVOContext];
        _observedButton = btn;
    }
    btn.target = self;
    btn.action = @selector(togglePopover:);
    btn.accessibilityIdentifier = @"bar.monitor";
    [btn sendActionOn:(NSEventMaskLeftMouseDown | NSEventMaskRightMouseDown)];

    self.popover = [[NSPopover alloc] init];
    self.popover.behavior = NSPopoverBehaviorTransient;
    self.popover.animates = YES;
    self.popover.delegate = self;
    self.popover.contentViewController = _popoverController;
    _popoverController.owningPopover = self.popover;
}

// The one More menu, grouped as an app menu: about, updates, customizing, quit.
- (void)buildMoreMenu {
    self.moreMenu = [[NSMenu alloc] initWithTitle:@""];
    self.moreMenu.autoenablesItems = NO;
    NSMenuItem *(^add)(NSString *, SEL, NSString *) = ^NSMenuItem *(NSString *title, SEL action, NSString *key) {
        NSMenuItem *item = [[NSMenuItem alloc] initWithTitle:title action:action keyEquivalent:key];
        item.target = self;
        item.accessibilityIdentifier = [@"menu." stringByAppendingString:[NSStringFromSelector(action) stringByReplacingOccurrencesOfString:@":" withString:@""]];
        [self.moreMenu addItem:item];
        return item;
    };
    add([NSString stringWithFormat:L(@"about.menu"), NSProcessInfo.processInfo.processName], @selector(showAbout:), @"");
    [self.moreMenu addItem:[NSMenuItem separatorItem]];
    if (_platformUpdater) {
        _updateMenuItem = add(L(@"update.check"), @selector(handleUpdateAction:), @"");
        add(L(@"menu.changelog"), @selector(showChangelog:), @"");
    }
    if (_toolUpdater) {
        _toolUpdateMenuItem = add(@"", @selector(showToolUpdate:), @"");
        _toolUpdateMenuItem.hidden = YES;
    }
    if (_platformUpdater) [self.moreMenu addItem:[NSMenuItem separatorItem]];
    add(L(@"menu.customize"), @selector(openCustomizeFromMenu:), @",");
    add(L(@"menu.onboarding"), @selector(replayOnboardingFromMenu:), @"");
    add(L(@"menu.feedback"), @selector(reportProblemFromMenu:), @"");
    [self.moreMenu addItem:[NSMenuItem separatorItem]];
    add(L(@"app.quit"), @selector(quitApp:), @"q");
}

- (void)rebuildControlItems {
    if (!_controlItems) _controlItems = [NSMutableDictionary dictionary];
    for (ErhaiControl *control in _controls) {
        BOOL wanted = [_store control:control.identifier inBar:YES];
        NSStatusItem *item = _controlItems[control.identifier];
        if (wanted && !item) {
            item = [[NSStatusBar systemStatusBar] statusItemWithLength:NSSquareStatusItemLength];
            NSImage *img = [NSImage imageWithSystemSymbolName:control.symbol accessibilityDescription:control.label];
            img.template = YES;
            item.button.image = img;
            item.button.toolTip = control.label;
            item.button.target = control;
            item.button.action = @selector(toggle);
            item.button.accessibilityIdentifier = [@"bar.control." stringByAppendingString:control.identifier];
            _controlItems[control.identifier] = item;
        } else if (!wanted && item) {
            [[NSStatusBar systemStatusBar] removeStatusItem:item];
            [_controlItems removeObjectForKey:control.identifier];
        }
    }
    [self refreshControlItems];
}

// A control's own menu bar item is dimmed while the control is off, or not yet allowed.
- (void)refreshControlItems {
    for (ErhaiControl *control in _controls) {
        NSStatusItem *item = _controlItems[control.identifier];
        if (!item) continue;
        item.button.alphaValue = control.state == ErhaiControlOn ? 1.0 : 0.4;
    }
}

- (void)controlChanged {
    [_popoverController updateControls];
    [self refreshControlItems];
}

#pragma mark - Sparklines & Bar Image

- (void)pushCpuSparklineSample {
    if (!_cpu.valid) return;
    erhai_sparkline_push(_cpuHistory, kErhaiSparklineCap, &_cpuHistoryCount, erhai_clamp_percent(_cpu.totalPercent));
}

- (void)pushNetSparklineSample {
    if (!_net.valid) return;
    unsigned rxCount = _netHistoryCount;
    unsigned txCount = _netHistoryCount;
    erhai_sparkline_push(_rxHistory, kErhaiSparklineCap, &rxCount, (double)_net.rxBytesPerSec);
    erhai_sparkline_push(_txHistory, kErhaiSparklineCap, &txCount, (double)_net.txBytesPerSec);
    _netHistoryCount = rxCount;
}

- (void)observeValueForKeyPath:(NSString *)keyPath
                      ofObject:(id)object
                        change:(NSDictionary<NSKeyValueChangeKey, id> *)change
                       context:(void *)context {
    if (context == kAppearanceKVOContext) {
        __weak typeof(self) weakSelf = self;
        dispatch_async(dispatch_get_main_queue(), ^{
            ErhaiStatusApp *strongSelf = weakSelf;
            if (!strongSelf || [strongSelf isSuspended]) return;
            [strongSelf updateStatusBarImage];
        });
        return;
    }
    [super observeValueForKeyPath:keyPath ofObject:object change:change context:context];
}

- (void)onScreenParametersChange:(NSNotification *)notification {
    (void)notification;
    [_metrics displayChanged];
    [_popoverController fitBelowButton:self.statusItem.button];
    if ([self isSuspended]) return;
    [self updateStatusBarImage];
}

- (void)updateStatusBarImage {
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn || !_barContentLayer) return;

    ErhaiPrefs prefs = _store.prefs;
    _barRenderer.pianoText = self.services.barText;
    _barRenderer.pianoWidthSample = self.services.barWidthSample;
    NSString *sig = [_barRenderer signatureForPrefs:prefs cpu:_cpu memory:_mem network:_net power:_power];
    NSAppearance *appearance = btn.effectiveAppearance ?: [NSAppearance currentDrawingAppearance];
    NSAppearanceName appearanceName = appearance.name ?: @"";
    CGFloat scale = btn.window.backingScaleFactor;
    if (scale < 1.0) scale = [NSScreen mainScreen].backingScaleFactor;
    if (scale < 1.0) scale = 1.0;

    if (!erhai_bar_should_render(&_barState,
                                 [sig isEqualToString:_lastBarSignature],
                                 [appearanceName isEqualToString:_lastAppearanceName],
                                 scale)) {
        return;
    }

    CGFloat newWidth = 0.0;
    CGImageRef cgImg = [_barRenderer createBarCGImageForPrefs:prefs
                                                          cpu:_cpu
                                                       memory:_mem
                                                      network:_net
                                                        power:_power
                                                   appearance:appearance
                                                        scale:scale
                                                     outWidth:&newWidth];
    if (!cgImg) return;

    btn.accessibilityLabel = self.services.barText.length ? self.services.barText : NSProcessInfo.processInfo.processName;
    _lastBarSignature = sig;
    _lastAppearanceName = [appearanceName copy];

    if (erhai_bar_commit_needs_resize(&_barState, newWidth, scale)) {
        self.statusItem.length = newWidth;
    }

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _barContentLayer.contentsScale = scale;
    _barContentLayer.contents = (__bridge id)cgImg;
    [CATransaction commit];
    CGImageRelease(cgImg);
}

- (void)refreshPopoverTelemetry {
    [_popoverController updatePianoState:self.services.liveState];
    [_popoverController updateWithCpu:_cpu
                         cpuSparkline:_cpuHistory
                             cpuCount:_cpuHistoryCount
                               memory:_mem
                              details:_details
                              network:_net
                          rxSparkline:_rxHistory
                          txSparkline:_txHistory
                             netCount:_netHistoryCount
                                power:_power
                         thermalState:_thermalState];
}

- (void)refreshPopoverBootSwitch {
    ErhaiBootSwitchSpec *spec = _profile.bootSwitch;
    if (!spec || !_store.prefs.flags[ErhaiFlagPanelBootSwitch]) return;
    PianoBootState *state = [self.services bootState];
    _popoverController.bootStatus = state.status;
    [_popoverController updateBootTargets:ErhaiBootTargetsPresent(spec, state) pendingLabel:state.pending];
}

- (NSString *)installedVersion {
    return _profile.kernelVersion ?: _profile.platformVersion;
}

- (void)refreshUpdateState {
    switch (_platformUpdater.state) {
        case ErhaiUpdateStateIdle:
            _updateMenuItem.title = L(@"update.check");
            _updateMenuItem.enabled = YES;
            break;
        case ErhaiUpdateStateChecking:
            _updateMenuItem.title = L(@"update.checking");
            _updateMenuItem.enabled = NO;
            break;
        case ErhaiUpdateStateUpToDate:
            _updateMenuItem.title = L(@"update.upToDate");
            _updateMenuItem.enabled = YES;
            break;
        case ErhaiUpdateStateAvailable:
            _updateMenuItem.title = [NSString stringWithFormat:L(@"update.available"),
                                     _platformUpdater.latestAvailableVersion ?: @""];
            _updateMenuItem.enabled = YES;
            break;
        case ErhaiUpdateStateFailed:
            _updateMenuItem.title = L(@"update.failed");
            _updateMenuItem.enabled = YES;
            break;
    }
    NSString *latest = _platformUpdater.latestAvailableVersion;
    [self.services showUpdateCheck:_platformUpdater.state
                           version:latest.length ? latest : [self installedVersion]];
    [_popoverController updatePlatformRelease:_platformUpdater.state
                                latestVersion:_platformUpdater.latestAvailableVersion];
    BOOL toolUpdate = _toolUpdater.state == ErhaiUpdateStateAvailable;
    _toolUpdateMenuItem.hidden = !toolUpdate;
    if (toolUpdate) {
        _toolUpdateMenuItem.title = [NSString stringWithFormat:L(@"update.to"), _toolUpdater.latestAvailableVersion];
    }
    [_popoverController setToolUpdateAvailable:toolUpdate];
}

#pragma mark - Timers, Power Sources, and Zero-Wakeup Sleep Lifecycle

- (BOOL)isSuspended {
    return !self.services.sampling;
}

- (void)attachLimitedPowerSource {
    if (_limitedPowerSource) return;
    _limitedPowerSource = IOPSCreateLimitedPowerNotification(limitedPowerCallback, (__bridge void *)self);
    if (_limitedPowerSource) {
        CFRunLoopAddSource(CFRunLoopGetMain(), _limitedPowerSource, kCFRunLoopCommonModes);
    }
}

- (void)detachLimitedPowerSource {
    if (!_limitedPowerSource) return;
    CFRunLoopRemoveSource(CFRunLoopGetMain(), _limitedPowerSource, kCFRunLoopCommonModes);
    CFRelease(_limitedPowerSource);
    _limitedPowerSource = NULL;
}

- (void)sampleTick {
    if ([self isSuspended]) {
        [self detachLimitedPowerSource];
        if (self.popover.shown) [self.popover performClose:nil];
        return;
    }
    [self attachLimitedPowerSource];
    if (_popoverOpen) [self sampleAllForPanel];
    else [self sampleForBar];
    [self updateStatusBarImage];
}

- (void)applyThermalStateChange {
    _thermalState = [NSProcessInfo processInfo].thermalState;
    if (_popoverOpen) {
        [self refreshPopoverTelemetry];
    }
}

- (void)onThermalChange:(NSNotification *)n {
    (void)n;
    // NSProcessInfoThermalStateDidChangeNotification may arrive on a background queue;
    // serialize ivar updates and AppKit view mutations onto the main queue.
    __weak typeof(self) weakSelf = self;
    dispatch_async(dispatch_get_main_queue(), ^{
        [weakSelf applyThermalStateChange];
    });
}

- (void)handleLimitedPowerEvent {
    if ([self isSuspended]) return;
    _power = [_metrics readPowerFull:_popoverOpen];
    [self.services updateDetails:&_details power:&_power];
    [self updateStatusBarImage];
    if (_popoverOpen) {
        [self refreshPopoverTelemetry];
    }
}

// What the menu bar shows and has no sample of yet, or every tick.
- (void)sampleForBar {
    ErhaiPrefs prefs = _store.prefs;
    if (prefs.flags[ErhaiFlagBarCpu]) {
        _cpu = [_metrics sampleCpu];
        [self pushCpuSparklineSample];
    }
    if (prefs.flags[ErhaiFlagBarMemory]) _mem = [_metrics sampleMemory];
    if (prefs.flags[ErhaiFlagBarNetwork]) {
        _net = [_metrics sampleNetwork];
        [self pushNetSparklineSample];
    }
    _power = [_metrics readPowerFull:NO];
    [self.services updateDetails:&_details power:&_power];
}

#pragma mark - Popover Opening & NSPopoverDelegate

- (void)togglePopover:(id)sender {
    (void)sender;
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn) return;

    self.popover.behavior = NSPopoverBehaviorTransient;

    NSEvent *ev = [NSApp currentEvent];
    BOOL isRightClick = ev.type == NSEventTypeRightMouseDown ||
                        (ev.type == NSEventTypeLeftMouseDown && (ev.modifierFlags & NSEventModifierFlagControl));
    if (isRightClick) {
        if (self.popover.shown) {
            [self.popover performClose:nil];
        }
        [self popoverRequestShowMoreMenuFromView:btn];
        return;
    }

    if (self.popover.shown) {
        [self.popover performClose:nil];
    } else {
        uint64_t nowTick = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        if (_lastPopoverCloseTick > 0 && nowTick >= _lastPopoverCloseTick &&
            (nowTick - _lastPopoverCloseTick) < 150000000ULL) {
            return;
        }
        [NSApp activateIgnoringOtherApps:YES];
        [_popoverController fitBelowButton:btn];
        [self.popover showRelativeToRect:btn.bounds ofView:btn preferredEdge:NSRectEdgeMinY];
    }
}

- (void)popoverWillShow:(NSNotification *)notification {
    (void)notification;
    _popoverOpen = YES;
    for (ErhaiControl *control in _controls) [control refresh];
    [self.services setPanelOpen:YES];
    [self refreshPopoverBootSwitch];
    [self refreshUpdateState];
    [_popoverController updatePianoState:self.services.liveState];
    [_toolUpdater checkIfDue];
    [_platformUpdater checkIfDue];
}

- (void)popoverWillClose:(NSNotification *)notification {
    (void)notification;
    // A thermal notification may already be queued when AppKit starts the closing animation.
    _popoverOpen = NO;
    [self.services setPanelOpen:NO];
}

- (void)popoverDidClose:(NSNotification *)notification {
    (void)notification;
    _lastPopoverCloseTick = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (_popoverController.isCustomizeMode) {
        _popoverController.customizeMode = NO;
    }
}

#pragma mark - ErhaiStatusPopoverDelegate & Menu Actions

// After the store changed: the menu bar, its control items, the timers and the panel follow it.
- (void)prefsChanged {
    [self sampleForBar];
    [self refreshPopoverBootSwitch];
    [self rebuildControlItems];
    for (ErhaiControl *control in _controls) [control refresh];
    [_popoverController prefsChanged];
    [self updateStatusBarImage];
    [self.services setClosedInterval:_store.prefs.refreshSec];
}

- (void)popoverNeedsDetails {
    if (!_popoverOpen) return;
    _details = [_metrics sampleDetails:[_popoverController detailsNeeded] primaryInterface:_net.primaryInterface];
    [self.services updateDetails:&_details power:&_power];
    [self refreshPopoverTelemetry];
}

- (void)popoverDidChangePrefs:(ErhaiPrefs)prefs {
    [_store save:prefs];
    [self prefsChanged];
}

- (void)popoverDidPlaceControl:(ErhaiControl *)control inBar:(BOOL)bar shown:(BOOL)shown {
    [_store setControl:control.identifier inBar:bar shown:shown];
    [self prefsChanged];
}

- (void)popoverDidResetPrefs {
    [_store reset];
    [self prefsChanged];
}

// A dialog and its buttons, in their order, are found by these names (piano-gui-checks/verify_monitor_controls.py).
static void nameDialog(NSAlert *alert, NSString *name, NSArray<NSString *> *buttons) {
    alert.window.accessibilityIdentifier = [@"dialog." stringByAppendingString:name];
    [buttons enumerateObjectsUsingBlock:^(NSString *button, NSUInteger i, BOOL *stop) {
        *stop = i + 1 >= alert.buttons.count;
        if (i < alert.buttons.count) alert.buttons[i].accessibilityIdentifier = [NSString stringWithFormat:@"%@.%@", name, button];
    }];
}

- (void)showAlert:(NSString *)title text:(NSString *)text {
    if (self.popover.shown) [self.popover performClose:nil];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleWarning;
    alert.messageText = title;
    alert.informativeText = text ?: @"";
    [alert layout];   // makes its OK button
    nameDialog(alert, @"message", @[ @"ok" ]);
    [NSApp activateIgnoringOtherApps:YES];
    [alert runModal];
}

- (void)popoverRequestLaunchAtLogin:(BOOL)enabled {
    NSString *error = [self.services loginEnabled:enabled];
    if (error) [self showAlert:L(@"login.errorTitle") text:error];
    _popoverController.launchAtLogin = SMAppService.mainAppService.status == SMAppServiceStatusEnabled;
}

// The author pill opens the project of the author it names.
- (void)popoverRequestOpenProjectURL {
    NSURL *url = _profile.platformURL ?: _toolURL;
    if (url) [[NSWorkspace sharedWorkspace] openURL:url];
}

- (void)popoverRequestShowChangelog {
    if (!_platformUpdater) return;
    if (self.popover.shown) [self.popover performClose:nil];
    [_platformUpdater showChangelogPanel];
}

- (void)popoverRequestShowMoreMenuFromView:(NSView *)anchorView {
    [self refreshUpdateState];
    NSPoint pt = NSMakePoint(0.0, anchorView.bounds.size.height + 4.0);
    [self.moreMenu popUpMenuPositioningItem:nil atLocation:pt inView:anchorView];
}

- (void)popoverRequestBoot:(ErhaiBootTarget *)target {
    if (self.popover.shown) [self.popover performClose:nil];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleInformational;
    alert.messageText = [NSString stringWithFormat:L(@"switch.confirmTitle"), target.label];
    // A system: once, or as the default, and the text says what each button does. Fastboot has no default.
    if (target.presentKey) {
        NSString *other = [target.identifier isEqualToString:@"macos"] ? L(@"switch.otherSystem") : @"macOS";
        alert.informativeText = [NSString stringWithFormat:L(@"switch.choiceBody"), target.label, target.label, target.label, other];
        [alert addButtonWithTitle:L(@"switch.onceButton")];
    } else {
        alert.informativeText = L(@"switch.confirmBody");
        [alert addButtonWithTitle:L(@"switch.confirmButton")];
    }
    [alert addButtonWithTitle:L(@"switch.cancelButton")];
    if (target.presentKey) [alert addButtonWithTitle:[NSString stringWithFormat:L(@"switch.default"), target.label]];
    nameDialog(alert, @"boot", target.presentKey ? @[ @"once", @"cancel", @"default" ] : @[ @"once", @"cancel" ]);
    [NSApp activateIgnoringOtherApps:YES];
    NSModalResponse response = [alert runModal];
    if (response != NSAlertFirstButtonReturn && response != NSAlertThirdButtonReturn) return;
    NSString *err = [self.services performBoot:target.identifier persistent:response == NSAlertThirdButtonReturn];
    if (err) [self showAlert:L(@"switch.errorTitle") text:err];
}

- (void)popoverRequestToggleChargeLimit:(BOOL)enabled {
    [self.services setChargeLimit:enabled];
    [_popoverController updatePianoState:self.services.liveState];
}

- (void)popoverRequestSetLidSleepOnBattery:(BOOL)sleepOnBattery {
    [self.services setLidSleepOnBattery:sleepOnBattery];
    [_popoverController updatePianoState:self.services.liveState];
}

- (void)popoverRequestSetPowerKeyDisplayOff:(BOOL)displayOff {
    [self.services setPowerKeyDisplayOff:displayOff];
    [_popoverController updatePianoState:self.services.liveState];
}

- (void)popoverRequestSetAutoBrightness:(BOOL)enabled {
    [self.services setAutoBrightness:enabled];
    [_popoverController updatePianoState:self.services.liveState];
}

- (void)popoverRequestOpenLockScreenSettings {
    if (self.popover.shown) [self.popover performClose:nil];
    NSURL *url = [NSURL URLWithString:@"x-apple.systempreferences:com.apple.Lock-Screen-Settings.extension"];
    if (url) [[NSWorkspace sharedWorkspace] openURL:url];
}

- (void)popoverRequestSetTorchLevel:(int)milliamps {
    [self.services setTorchLevel:milliamps];
    [_popoverController updatePianoState:self.services.liveState];
}

- (void)popoverRequestCheckUpdates {
    if (_platformUpdater) [_platformUpdater checkNow];
    if (_toolUpdater) [_toolUpdater checkNow];
}

- (void)popoverRequestOpenURL:(NSURL *)url {
    if (url) [[NSWorkspace sharedWorkspace] openURL:url];
}

- (NSPanel *)showStagingProgressPanelForVersion:(NSString *)version {
    NSRect frame = NSMakeRect(0, 0, 420, 128);
    NSPanel *panel = [[NSPanel alloc] initWithContentRect:frame
                                                styleMask:NSWindowStyleMaskTitled
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
    panel.title = L(@"upgrade.stagingTitle");
    panel.releasedWhenClosed = NO;
    panel.level = NSFloatingWindowLevel;

    NSView *content = panel.contentView;
    NSProgressIndicator *spinner = [[NSProgressIndicator alloc] initWithFrame:NSMakeRect(22, 72, 24, 24)];
    spinner.style = NSProgressIndicatorStyleSpinning;
    spinner.indeterminate = YES;
    [spinner startAnimation:nil];
    [content addSubview:spinner];

    NSString *verLabel = version.length > 0 ? [NSString stringWithFormat:@"v%@", version] : @"";
    NSString *heading = [NSString stringWithFormat:L(@"upgrade.stagingHeading"), verLabel];
    NSTextField *titleField = [NSTextField labelWithString:heading];
    titleField.font = [NSFont boldSystemFontOfSize:13.0];
    titleField.frame = NSMakeRect(56, 74, 344, 20);
    [content addSubview:titleField];

    NSTextField *bodyField = [NSTextField wrappingLabelWithString:L(@"upgrade.stagingBody")];
    bodyField.font = [NSFont systemFontOfSize:11.5];
    bodyField.textColor = [NSColor secondaryLabelColor];
    bodyField.frame = NSMakeRect(56, 18, 344, 48);
    [content addSubview:bodyField];

    [panel center];
    [panel makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    return panel;
}

- (void)popoverRequestMaintUpgrade {
    if (self.popover.shown) [self.popover performClose:nil];
    _power = [_metrics readPowerFull:YES];
    NSString *precheck = [self.services checkMaintUpgradeReadyWithBatteryPercent:_power.percent
                                                                      hasBattery:_power.valid && _power.batteryInstalled
                                                                            onAC:_power.online];
    if (precheck) {
        [self showAlert:L(@"upgrade.precheckTitle") text:precheck];
        return;
    }
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleInformational;
    NSArray<NSString *> *question = ErhaiUpgradeQuestion(_platformUpdater.state, self.services.liveState.updateAvailableText.length > 0,
                                                         [self installedVersion]);
    alert.messageText = question[0];
    alert.informativeText = question[1];
    [alert addButtonWithTitle:question[2]];
    [alert addButtonWithTitle:L(@"switch.cancelButton")];
    nameDialog(alert, @"upgrade", @[ @"start", @"cancel" ]);
    int sharedGib = 0;
    BOOL defaultKeepShared = YES;
    NSButton *keepSharedBox = nil;
    if ([self.services inspectSharedVolumeWithOutGib:&sharedGib outDefaultKeep:&defaultKeepShared]) {
        NSString *cbTitle = [NSString stringWithFormat:L(@"upgrade.keepSharedCheckbox"), sharedGib];
        keepSharedBox = [NSButton checkboxWithTitle:cbTitle target:nil action:nil];
        keepSharedBox.state = defaultKeepShared ? NSControlStateValueOn : NSControlStateValueOff;
        keepSharedBox.accessibilityIdentifier = @"upgrade.keepShared";
        [keepSharedBox sizeToFit];
        alert.accessoryView = keepSharedBox;
    }
    [NSApp activateIgnoringOtherApps:YES];
    if ([alert runModal] != NSAlertFirstButtonReturn) return;

    NSNumber *keepSharedChoice = keepSharedBox ? @(keepSharedBox.state == NSControlStateValueOn) : nil;
    NSString *targetVer = _platformUpdater.latestAvailableVersion;
    NSPanel *stagingPanel = [self showStagingProgressPanelForVersion:targetVer];
    __weak typeof(self) weakSelf = self;
    [self.services stageMaintUpgradeForVersion:targetVer
                                    keepShared:keepSharedChoice
                                    completion:^(BOOL ok, BOOL unsupported, NSString *stageErr) {
        [stagingPanel orderOut:nil];
        ErhaiStatusApp *strongSelf = weakSelf;
        if (!strongSelf) return;
        if (ok || unsupported) {
            NSString *err = [strongSelf.services performMaintUpgrade];
            if (err) [strongSelf showAlert:L(@"upgrade.errorTitle") text:err];
            return;
        }
        NSAlert *fallback = [[NSAlert alloc] init];
        fallback.alertStyle = NSAlertStyleWarning;
        fallback.messageText = L(@"upgrade.stageFailedTitle");
        fallback.informativeText = [NSString stringWithFormat:L(@"upgrade.stageFailedBody"), stageErr ?: @""];
        [fallback addButtonWithTitle:L(@"upgrade.stageFallbackBtn")];
        [fallback addButtonWithTitle:L(@"switch.cancelButton")];
        nameDialog(fallback, @"stageFailed", @[ @"restart", @"cancel" ]);
        [NSApp activateIgnoringOtherApps:YES];
        if ([fallback runModal] == NSAlertFirstButtonReturn) {
            NSString *err = [strongSelf.services performMaintUpgrade];
            if (err) [strongSelf showAlert:L(@"upgrade.errorTitle") text:err];
        }
    }];
}

- (void)requestUpdate {
    [self popoverRequestMaintUpgrade];
}

- (void)popoverRequestCancelPendingBoot {
    NSString *err = [self.services performBoot:_profile.bootSwitch.cancelValue persistent:NO];
    if (err) [self showAlert:L(@"switch.errorTitle") text:err];
    [self refreshPopoverBootSwitch];
}

- (void)openCustomizeFromMenu:(id)sender {
    (void)sender;
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn) return;
    _popoverController.customizeMode = YES;
    if (!self.popover.shown) {
        [NSApp activateIgnoringOtherApps:YES];
        [_popoverController fitBelowButton:btn];
        [self.popover showRelativeToRect:btn.bounds ofView:btn preferredEdge:NSRectEdgeMinY];
    }
}

- (void)handleUpdateAction:(id)sender {
    (void)sender;
    if (_platformUpdater.state == ErhaiUpdateStateAvailable) {
        [self popoverRequestShowChangelog];
    } else {
        [_platformUpdater checkNow];
    }
}

- (void)handleControlCenterWirelessOTA {
    BOOL hasUpdate = (_platformUpdater.state == ErhaiUpdateStateAvailable && _platformUpdater.latestAvailableVersion.length > 0) ||
                     self.services.liveState.updateAvailableText.length > 0;
    if (hasUpdate) {
        [self popoverRequestMaintUpgrade];
    } else if (_platformUpdater) {
        [self popoverRequestCheckUpdates];
    } else {
        [self.services showUpdateCheck:ErhaiUpdateStateIdle version:nil];   // no version to compare with: the panel says so
    }
}

- (void)replayOnboardingFromMenu:(id)sender {
    (void)sender;
    if (self.popover.shown) {
        [self.popover performClose:nil];
    }
    [self.services presentOnboarding];
}
- (void)reportProblemFromMenu:(id)sender {
    (void)sender;
    if (self.popover.shown) {
        [self.popover performClose:nil];
    }
    [self.services presentFeedback];
}

- (void)showChangelog:(id)sender {
    (void)sender;
    [self popoverRequestShowChangelog];
}

- (void)showToolUpdate:(id)sender {
    (void)sender;
    if (self.popover.shown) [self.popover performClose:nil];
    [_toolUpdater showChangelogPanel];
}

- (void)showAbout:(id)sender {
    (void)sender;
    if (self.popover.shown) {
        [self.popover performClose:nil];
    }
    NSMutableParagraphStyle *center = [[NSMutableParagraphStyle alloc] init];
    center.alignment = NSTextAlignmentCenter;
    center.lineSpacing = 3.0;
    NSDictionary *base = @{
        NSFontAttributeName: [NSFont systemFontOfSize:11.5],
        NSForegroundColorAttributeName: [NSColor labelColor],
        NSParagraphStyleAttributeName: center,
    };
    NSMutableAttributedString *credits = [[NSMutableAttributedString alloc] init];
    void (^text)(NSString *) = ^(NSString *s) {
        [credits appendAttributedString:[[NSAttributedString alloc] initWithString:s attributes:base]];
    };
    void (^link)(NSString *, NSURL *) = ^(NSString *s, NSURL *url) {
        NSMutableDictionary *attrs = [base mutableCopy];
        if (url) attrs[NSLinkAttributeName] = url;
        [credits appendAttributedString:[[NSAttributedString alloc] initWithString:s attributes:attrs]];
    };

    text([NSString stringWithFormat:@"爸爸的魔法工坊 · © lenzhang\n%@\n", L(@"about.license")]);
    text(L(@"about.project"));
    link([_toolURL.host stringByAppendingString:_toolURL.path], _toolURL);
    text(@"\n\n");

    text([L(@"about.profile") stringByAppendingString:@"\n"]);
    if (!_profile.path) {
        text(L(@"about.profile.generic"));
    } else {
        NSString *name = _profile.platformName ?: _profile.path;
        text([[NSString stringWithFormat:L(@"about.profile.device"), _metrics.machineName, name] stringByAppendingString:@"\n"]);
        if (_profile.platformVersion) {
            text([[NSString stringWithFormat:@"%@ %@", name,
                   ErhaiSystemVersionLabel(_profile.kernelVersion, _profile.platformVersion, _profile.platformCommit)] stringByAppendingString:@"\n"]);
        }
        if (_profile.platformAuthor) {
            text([[NSString stringWithFormat:L(@"about.author"), _profile.platformAuthor] stringByAppendingString:@"\n"]);
        }
        if (_profile.platformURL) {
            text(L(@"about.project"));
            link([_profile.platformURL.host stringByAppendingString:_profile.platformURL.path], _profile.platformURL);
            text(@"\n");
        }
        if (_profile.noticesURL) {
            text(L(@"about.notices"));
            link(L(@"about.noticesLink"), _profile.noticesURL);
        }
    }

    NSMutableDictionary<NSAboutPanelOptionKey, id> *opts = [NSMutableDictionary dictionary];
    opts[NSAboutPanelOptionApplicationName] = NSProcessInfo.processInfo.processName;
    opts[NSAboutPanelOptionApplicationVersion] = ErhaiVersionLabel(_toolVersion, _toolCommit);
    opts[NSAboutPanelOptionVersion] = @"";
    opts[NSAboutPanelOptionCredits] = credits;
    [NSApp activateIgnoringOtherApps:YES];
    [NSApp orderFrontStandardAboutPanelWithOptions:opts];
}

- (void)quitApp:(id)sender {
    (void)sender;
    [NSApp terminate:nil];
}

@end

static void limitedPowerCallback(void *context) {
    ErhaiStatusApp *app = (__bridge ErhaiStatusApp *)context;
    [app handleLimitedPowerEvent];
}

void PianoRunPanel(id<PianoPanelServices> services) {
    @autoreleasepool {
        NSApplication *app = [NSApplication sharedApplication];
        [app setActivationPolicy:NSApplicationActivationPolicyAccessory];
        ErhaiStatusApp * __attribute__((objc_precise_lifetime)) delegate = [[ErhaiStatusApp alloc] init];
        delegate.services = services;
        app.delegate = delegate;
        [app run];
    }
}
