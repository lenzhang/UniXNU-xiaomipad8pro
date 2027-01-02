// SPDX-License-Identifier: BSD-2-Clause-Patent
// The menu bar item with its live readings, the panel under it, the dialogs before a restart or an upgrade, and what the settings
// window (PianoSettingsWindow.swift) asks of them. Derived from ErhaiStatus (UPSTREAM).
#import <AppKit/AppKit.h>
#import <IOKit/ps/IOPowerSources.h>
#import <QuartzCore/QuartzCore.h>
#import <ServiceManagement/ServiceManagement.h>
#import "BarPlace.h"
#import "PianoPanel.h"
#import "Controls.h"
#import "MenuBarRenderer.h"
#import "PanelAnchor.h"
#import "Prefs.h"
#import "Profile.h"
#import "StatusFormat.h"
#import "UpdateChecker.h"
#include <math.h>
#include <time.h>

static void limitedPowerCallback(void *context);
static void *kAppearanceKVOContext = &kAppearanceKVOContext;

@interface ErhaiStatusApp : NSObject <NSApplicationDelegate, NSPopoverDelegate, PianoPanelHost>
@property (nonatomic, strong) id<PianoPanelServices> services;
@property (nonatomic, strong) NSStatusItem *statusItem;
@property (nonatomic, strong) NSPopover *popover;
@property (nonatomic, strong) PianoAppInfo *info;
@property (nonatomic, copy) NSArray<ErhaiControl *> *controls;
@property (nonatomic, copy) NSArray<ErhaiBootTarget *> *bootTargets;
@property (nonatomic, strong, nullable) PianoBootState *bootState;
@end

@implementation PianoAppInfo
@end

@implementation ErhaiStatusApp {
    ErhaiProfile *_profile;
    ErhaiPrefStore *_store;
    ErhaiMetricsCollector *_metrics;
    ErhaiMenuBarRenderer *_barRenderer;
    ErhaiUpdateController *_platformUpdater;
    NSMutableDictionary<NSString *, NSStatusItem *> *_controlItems;

    NSString *_lastBarSignature;
    CALayer *_barContentLayer;
    ErhaiBarLayerState _barState;
    PianoBarPlace _barPlace;
    uint64_t _barMovedTick;      // when its width or what macOS shows of it changed last; 0: not since the start, a lock or sleep
    NSAppearanceName _lastAppearanceName;
    NSStatusBarButton *_observedButton;

    PianoSamples _samples;
    NSWindow *_panelAnchor;      // what the open panel hangs on
    NSRect _panelScreen;         // the screen it was placed for
    uint64_t _lastPopoverCloseTick;
    CFRunLoopSourceRef _limitedPowerSource;
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    _profile = [ErhaiProfile load];
    _store = [[ErhaiPrefStore alloc] initWithProfileDefaults:_profile.defaultPrefs];
    _controls = ErhaiMakeControls(_profile, _store);
    _bootTargets = @[];
    _metrics = [[ErhaiMetricsCollector alloc] initWithProfile:_profile];
    _samples.thermal = [NSProcessInfo processInfo].thermalState;

    _info = [[PianoAppInfo alloc] init];
    NSOperatingSystemVersion v = NSProcessInfo.processInfo.operatingSystemVersion;
    _info.macOSLabel = v.patchVersion
        ? [NSString stringWithFormat:@"macOS %ld.%ld.%ld", (long)v.majorVersion, (long)v.minorVersion, (long)v.patchVersion]
        : [NSString stringWithFormat:@"macOS %ld.%ld", (long)v.majorVersion, (long)v.minorVersion];
    _info.systemVersion = ErhaiSystemVersionLabel(_profile.kernelVersion, _profile.platformVersion, _profile.platformCommit);
    _info.kernelRelease = _metrics.kernelRelease;
    _info.projectURL = _profile.platformURL;
    _info.noticesURL = _profile.noticesURL;

    __weak typeof(self) weakSelf = self;
    for (ErhaiControl *control in _controls) {
        control.onChange = ^{
            [weakSelf controlChanged];
        };
    }
    self.services.host = self;

    _barRenderer = [[ErhaiMenuBarRenderer alloc] init];

    if (_profile.platformGithub && _profile.platformVersion) {
        _platformUpdater = [[ErhaiUpdateController alloc] initWithRepository:_profile.platformGithub
                                                              currentVersion:[self installedVersion]
                                                                       title:_profile.platformName];
        _platformUpdater.onStateChange = ^{
            [weakSelf refreshUpdateState];
        };
    }

    [self buildStatusBarAndPopover];
    [self rebuildControlItems];
    for (ErhaiControl *control in _controls) [control refresh];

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
    [[NSNotificationCenter defaultCenter] addObserver:self
                                             selector:@selector(onOcclusionChange:)
                                                 name:NSWindowDidChangeOcclusionStateNotification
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

// What the panel and the window's page of readings show.
- (void)sampleAll {
    _samples.cpu = [_metrics sampleCpu];
    _samples.memory = [_metrics sampleMemory];
    _samples.network = [_metrics sampleNetwork];
    _samples.power = [_metrics readPowerFull:YES];
    _samples.thermal = [NSProcessInfo processInfo].thermalState;
    [self.services updateSamples:&_samples];
}

#pragma mark - Status items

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
    self.popover.contentViewController = self.services.panelController;
}

- (void)rebuildControlItems {
    if (!_controlItems) _controlItems = [NSMutableDictionary dictionary];
    for (ErhaiControl *control in _controls) {
        BOOL wanted = [_store controlInBar:control.identifier];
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
    [self.services controlsChanged];
    [self refreshControlItems];
}

#pragma mark - Bar image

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
    [self.services screenChanged];
    [self keepPanelOnScreen];
    if ([self isSuspended]) return;
    [self updateStatusBarImage];
}

static NSString *barWidths(id<PianoPanelServices> services, ErhaiPrefs prefs) {
    return [services barWidthsWithClock:prefs.flags[PianoBarClock] gpu:prefs.flags[PianoBarGPU] skin:prefs.flags[PianoBarSkin]];
}

// macOS needs a moment to place the item anew after a change; until then its window tells the old place.
static const uint64_t kBarSettleNs = NSEC_PER_SEC;

- (void)barMoved {
    _barMovedTick = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    __weak typeof(self) weakSelf = self;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)kBarSettleNs + NSEC_PER_MSEC * 50), dispatch_get_main_queue(), ^{
        ErhaiStatusApp *strongSelf = weakSelf;
        if (strongSelf && ![strongSelf isSuspended]) [strongSelf updateStatusBarImage];
    });
}

- (void)onOcclusionChange:(NSNotification *)notification {
    if (notification.object && notification.object == self.statusItem.button.window) [self barMoved];
}

// Whether macOS keeps the item behind "«". Of what AppKit tells only the occlusion state says so: isVisible stays YES and the frame may
// stay the old one. The state is also lost under another window or without a menu bar, which is no lack of room.
static BOOL barItemPutAway(NSWindow *window, CGDirectDisplayID display) {
    if (!window || (window.occlusionState & NSWindowOcclusionStateVisible)) return NO;
    if (NSApp.currentSystemPresentationOptions & (NSApplicationPresentationHideMenuBar | NSApplicationPresentationAutoHideMenuBar |
                                                  NSApplicationPresentationFullScreen)) return NO;
    const CGRect screen = CGDisplayBounds(display);
    BOOL menuBar = NO;
    NSArray<NSDictionary *> *shown = CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly, kCGNullWindowID));
    for (NSDictionary *each in shown) {
        CGRect frame;
        if ([each[(id)kCGWindowNumber] integerValue] == window.windowNumber) return NO;   // covered
        if ([each[(id)kCGWindowLayer] intValue] != CGWindowLevelForKey(kCGMainMenuWindowLevelKey) ||
            !CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)each[(id)kCGWindowBounds], &frame)) continue;
        if (CGPointEqualToPoint(frame.origin, screen.origin) && CGRectGetWidth(frame) == CGRectGetWidth(screen)) menuBar = YES;
    }
    return menuBar;
}

// The readings that have room beside macOS's Dynamic Island; what does not fit macOS hides, and then the whole item. The island is on
// the built-in screen only, and the item has one width for all screens.
- (ErhaiPrefs)barPrefs {
    ErhaiPrefs prefs = _store.prefs;
    if (!self.services.islandShown) return prefs;
    for (NSScreen *screen in NSScreen.screens) {
        NSNumber *number = screen.deviceDescription[@"NSScreenNumber"];
        if (!number || !CGDisplayIsBuiltin(number.unsignedIntValue)) continue;
        NSWindow *window = self.statusItem.button.window;
        CGFloat right = 0.0, putAway = 0.0;
        if (_barMovedTick && (!window.screen || window.screen == screen) &&
            clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - _barMovedTick >= kBarSettleNs) {
            if (barItemPutAway(window, number.unsignedIntValue)) putAway = self.statusItem.length + kPianoBarPadding;
            else if (window.screen && (window.occlusionState & NSWindowOcclusionStateVisible)) right = NSMaxX(window.frame) - NSMinX(screen.frame);
        }
        id<PianoPanelServices> services = self.services;
        return [_barRenderer fitPrefs:prefs power:_samples.power
                                 room:piano_bar_room(&_barPlace, NSWidth(screen.frame), NSHeight(screen.frame), right, putAway)
                          pianoWidths:^NSString *(ErhaiPrefs p) { return barWidths(services, p); }];
    }
    return prefs;
}

- (void)updateStatusBarImage {
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn || !_barContentLayer) return;

    ErhaiPrefs prefs = [self barPrefs];
    _barRenderer.pianoText = [self.services barTextWithClock:prefs.flags[PianoBarClock] gpu:prefs.flags[PianoBarGPU] skin:prefs.flags[PianoBarSkin]];
    _barRenderer.pianoWidthSample = barWidths(self.services, prefs);
    NSString *sig = [_barRenderer signatureForPrefs:prefs cpu:_samples.cpu memory:_samples.memory network:_samples.network power:_samples.power];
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
                                                          cpu:_samples.cpu
                                                       memory:_samples.memory
                                                      network:_samples.network
                                                        power:_samples.power
                                                   appearance:appearance
                                                        scale:scale
                                                     outWidth:&newWidth];
    if (!cgImg) return;

    btn.accessibilityLabel = _barRenderer.pianoText.length ? _barRenderer.pianoText : NSProcessInfo.processInfo.processName;
    _lastBarSignature = sig;
    _lastAppearanceName = [appearanceName copy];

    if (erhai_bar_commit_needs_resize(&_barState, newWidth, scale)) {
        self.statusItem.length = newWidth;
        [self barMoved];
    }

    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _barContentLayer.contentsScale = scale;
    _barContentLayer.contents = (__bridge id)cgImg;
    [CATransaction commit];
    CGImageRelease(cgImg);
}

// Once for each opening. The anchor is a clear window of our own that lets every press through: nothing moves it but this.
- (void)showPanel {
    NSRect item = self.statusItem.button.window.frame;
    NSScreen *screen = nil;
    for (NSScreen *each in NSScreen.screens) if (!screen && piano_panel_item_seen(item, each.frame)) screen = each;
    if (!screen) screen = NSScreen.mainScreen ?: NSScreen.screens.firstObject;
    if (!screen) return;
    _panelScreen = screen.frame;
    const CGFloat bottom = fmin(NSMaxY(screen.visibleFrame), NSMaxY(screen.frame) - screen.safeAreaInsets.top);
    const NSRect place = piano_panel_anchor(item, screen.frame, bottom);
    if (!_panelAnchor) {
        _panelAnchor = [[NSWindow alloc] initWithContentRect:place styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
        _panelAnchor.releasedWhenClosed = NO;
        _panelAnchor.opaque = NO;
        _panelAnchor.backgroundColor = NSColor.clearColor;
        _panelAnchor.hasShadow = NO;
        _panelAnchor.ignoresMouseEvents = YES;
        _panelAnchor.accessibilityElement = NO;
        _panelAnchor.level = NSStatusWindowLevel;   // the panel takes it over; it is the item's
        _panelAnchor.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorTransient |
                                          NSWindowCollectionBehaviorFullScreenAuxiliary | NSWindowCollectionBehaviorIgnoresCycle;
    }
    [_panelAnchor setFrame:place display:NO];
    [_panelAnchor orderFrontRegardless];
    // The height below the menu bar, less the popover's arrow and a margin.
    [self.services fitPanel:NSMinY(place) - NSMinY(screen.visibleFrame) - 28.0];
    NSView *view = _panelAnchor.contentView;
    [self.popover showRelativeToRect:view.bounds ofView:view preferredEdge:NSRectEdgeMinY];
}

// The tablet was turned, its display scaled, or the panel's display taken away: the old place may be off the screen. Another refresh rate
// or a Dock that comes or goes tells the same and moves nothing.
- (void)keepPanelOnScreen {
    if (!self.popover.shown) return;
    for (NSScreen *screen in NSScreen.screens) if (NSEqualRects(screen.frame, _panelScreen)) return;
    [self showPanel];
}

- (void)refreshBoot {
    self.bootState = _profile.bootSwitch ? [self.services readBootState] : nil;
    self.bootTargets = self.bootState ? ErhaiBootTargetsPresent(_profile.bootSwitch, self.bootState) : @[];
}

- (NSString *)installedVersion {
    return _profile.kernelVersion ?: _profile.platformVersion;
}

- (void)refreshUpdateState {
    NSString *latest = _platformUpdater.latestAvailableVersion;
    [self.services showUpdateCheck:_platformUpdater.state version:latest.length ? latest : [self installedVersion]];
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
        piano_bar_forget(&_barPlace);
        _barMovedTick = 0;
        if (self.popover.shown) [self.popover performClose:nil];
        return;
    }
    [self attachLimitedPowerSource];
    if (!_barMovedTick) [self barMoved];
    if (self.services.watching) [self sampleAll];
    else [self sampleForBar];
    [self updateStatusBarImage];
}

- (void)applyThermalStateChange {
    _samples.thermal = [NSProcessInfo processInfo].thermalState;
    if (self.services.watching) [self.services updateSamples:&_samples];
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
    _samples.power = [_metrics readPowerFull:self.services.watching];
    [self.services updateSamples:&_samples];
    [self updateStatusBarImage];
}

// What the menu bar shows and has no sample of yet, or every tick.
- (void)sampleForBar {
    ErhaiPrefs prefs = _store.prefs;
    if (prefs.flags[ErhaiFlagBarCpu]) _samples.cpu = [_metrics sampleCpu];
    if (prefs.flags[ErhaiFlagBarMemory]) _samples.memory = [_metrics sampleMemory];
    if (prefs.flags[ErhaiFlagBarNetwork]) _samples.network = [_metrics sampleNetwork];
    _samples.power = [_metrics readPowerFull:self.services.watching];
    [self.services updateSamples:&_samples];
}

#pragma mark - Popover Opening & NSPopoverDelegate

- (void)togglePopover:(id)sender {
    (void)sender;
    NSStatusBarButton *btn = self.statusItem.button;
    if (!btn) return;

    if (self.popover.shown) {
        [self.popover performClose:nil];
    } else {
        uint64_t nowTick = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        if (_lastPopoverCloseTick > 0 && nowTick >= _lastPopoverCloseTick &&
            (nowTick - _lastPopoverCloseTick) < 150000000ULL) {
            return;
        }
        [NSApp activateIgnoringOtherApps:YES];
        [self showPanel];
    }
}

- (void)popoverWillShow:(NSNotification *)notification {
    (void)notification;
    for (ErhaiControl *control in _controls) [control refresh];
    [self.services setPanelOpen:YES];
    [self refreshUpdateState];
    [_platformUpdater checkIfDue];
}

- (void)popoverWillClose:(NSNotification *)notification {
    (void)notification;
    // A thermal notification may already be queued when AppKit starts the closing animation.
    [self.services setPanelOpen:NO];
}

- (void)popoverDidClose:(NSNotification *)notification {
    (void)notification;
    if (!self.popover.shown) [_panelAnchor orderOut:nil];   // not when it is open again
    _lastPopoverCloseTick = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
}

#pragma mark - PianoPanelHost

- (void)closePanel {
    if (self.popover.shown) [self.popover performClose:nil];
}

- (void)openURL:(NSURL *)url {
    [[NSWorkspace sharedWorkspace] openURL:url];
}

- (void)quit {
    [NSApp terminate:nil];
}

// After the store changed: the menu bar, its control items and the clock follow it.
- (void)prefsChanged {
    [self sampleForBar];
    [self rebuildControlItems];
    for (ErhaiControl *control in _controls) [control refresh];
    [self updateStatusBarImage];
    [self.services setClosedInterval:_store.prefs.refreshSec];
}

- (BOOL)flagOn:(ErhaiFlag)flag {
    return _store.prefs.flags[flag];
}

- (void)setFlag:(ErhaiFlag)flag on:(BOOL)on {
    ErhaiPrefs prefs = _store.prefs;
    prefs.flags[flag] = on;
    [_store save:prefs];
    [self prefsChanged];
}

- (double)refreshSeconds {
    return _store.prefs.refreshSec;
}

- (void)setRefreshSeconds:(double)seconds {
    ErhaiPrefs prefs = _store.prefs;
    prefs.refreshSec = seconds;
    [_store save:prefs];
    [self prefsChanged];
}

- (BOOL)controlInBar:(ErhaiControl *)control {
    return [_store controlInBar:control.identifier];
}

- (void)setControl:(ErhaiControl *)control inBar:(BOOL)shown {
    [_store setControl:control.identifier inBar:shown];
    [self prefsChanged];
}

- (void)resetPrefs {
    [_store reset];
    [self prefsChanged];
}

- (BOOL)launchesAtLogin {
    return SMAppService.mainAppService.status == SMAppServiceStatusEnabled;
}

- (void)setLaunchesAtLogin:(BOOL)enabled {
    NSString *error = [self.services loginEnabled:enabled];
    if (error) [self showAlert:L(@"login.errorTitle") text:error];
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
    [self closePanel];
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleWarning;
    alert.messageText = title;
    alert.informativeText = text ?: @"";
    [alert layout];   // makes its OK button
    nameDialog(alert, @"message", @[ @"ok" ]);
    [NSApp activateIgnoringOtherApps:YES];
    [alert runModal];
}

- (void)showChangelog {
    [self closePanel];
    [self showChangelogKeeping:nil offered:self.services.updateOffered];
}

// The choice travels with this opening of the list: its button asks the question again with it, closing the list drops it like Cancel does.
- (void)showChangelogKeeping:(NSNumber *)keepShared offered:(BOOL)offered {
    __weak typeof(self) weakSelf = self;
    [_platformUpdater showChangelogWithUpgrade:^{
        [weakSelf askToUpgradeKeeping:keepShared];
    } offered:offered];
}

- (NSString *)newVersionHeadline {
    return _platformUpdater.latestHeadline;
}

- (void)askToBoot:(ErhaiBootTarget *)target {
    [self closePanel];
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
    [self refreshBoot];
}

// The button says what comes of it; without a version to compare with there is nothing to ask.
- (void)checkForUpdates {
    if (_platformUpdater) [_platformUpdater checkNow];
    else [self.services showUpdateCheck:ErhaiUpdateStateIdle version:nil];
}

- (NSPanel *)showStagingProgressPanelForVersion:(NSString *)version {
    NSRect frame = NSMakeRect(0, 0, 480, 128);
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

    NSString *heading = [NSString stringWithFormat:L(@"upgrade.stagingHeading"), ErhaiUpgradeVersions([self installedVersion], version)];
    NSTextField *titleField = [NSTextField labelWithString:heading];
    titleField.font = [NSFont boldSystemFontOfSize:13.0];
    titleField.frame = NSMakeRect(56, 74, 404, 20);
    [content addSubview:titleField];

    NSTextField *bodyField = [NSTextField wrappingLabelWithString:L(@"upgrade.stagingBody")];
    bodyField.font = [NSFont systemFontOfSize:11.5];
    bodyField.textColor = [NSColor secondaryLabelColor];
    bodyField.frame = NSMakeRect(56, 18, 404, 48);
    [content addSubview:bodyField];

    [panel center];
    [NSApp activateIgnoringOtherApps:YES];
    [panel makeKeyAndOrderFront:nil];
    [panel orderFrontRegardless];   // macOS may refuse the activation
    return panel;
}

- (void)askToUpgrade {
    [self askToUpgradeKeeping:nil];
}

// keepShared: what was chosen before the list was opened from here, else nil.
- (void)askToUpgradeKeeping:(NSNumber *)keepShared {
    [self closePanel];
    [_platformUpdater closeChangelog];   // one of the two at a time
    ErhaiPowerSample power = [_metrics readPowerFull:YES];
    NSString *precheck = [self.services checkMaintUpgradeReadyWithBatteryPercent:power.percent
                                                                      hasBattery:power.valid && power.batteryInstalled
                                                                            onAC:power.online];
    if (precheck) {
        [self showAlert:L(@"upgrade.precheckTitle") text:precheck];
        return;
    }
    NSAlert *alert = [[NSAlert alloc] init];
    alert.alertStyle = NSAlertStyleInformational;
    NSArray<NSString *> *question = ErhaiUpgradeQuestion(_platformUpdater.state, self.services.updateOffered,
                                                         [self installedVersion]);
    alert.messageText = question[0];
    alert.informativeText = question[1];
    [alert addButtonWithTitle:question[2]];
    [alert addButtonWithTitle:L(@"switch.cancelButton")];
    if (_platformUpdater) [alert addButtonWithTitle:L(@"upgrade.newsButton")];
    nameDialog(alert, @"upgrade", @[ @"start", @"cancel", @"news" ]);
    for (NSButton *button in alert.buttons) [button.heightAnchor constraintGreaterThanOrEqualToConstant:44.0].active = YES;
    int sharedGib = 0;
    BOOL defaultKeepShared = YES;
    NSButton *keepSharedBox = nil;
    if ([self.services inspectSharedVolumeWithOutGib:&sharedGib outDefaultKeep:&defaultKeepShared]) {
        NSString *cbTitle = [NSString stringWithFormat:L(@"upgrade.keepSharedCheckbox"), sharedGib];
        keepSharedBox = [NSButton checkboxWithTitle:cbTitle target:nil action:nil];
        keepSharedBox.state = (keepShared ? keepShared.boolValue : defaultKeepShared) ? NSControlStateValueOn : NSControlStateValueOff;
        keepSharedBox.accessibilityIdentifier = @"upgrade.keepShared";
        [keepSharedBox sizeToFit];
        [keepSharedBox setFrameSize:NSMakeSize(NSWidth(keepSharedBox.frame), 44.0)];
        alert.accessoryView = keepSharedBox;
    }
    [NSApp activateIgnoringOtherApps:YES];
    NSModalResponse answer = [alert runModal];
    NSNumber *keepSharedChoice = keepSharedBox ? @(keepSharedBox.state == NSControlStateValueOn) : nil;
    if (answer == NSAlertThirdButtonReturn) [self showChangelogKeeping:keepSharedChoice offered:YES];
    if (answer != NSAlertFirstButtonReturn) return;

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
        fallback.informativeText = [NSString stringWithFormat:L(@"upgrade.stageFailedBody"),
            [NSString stringWithFormat:@"%@\n%@", ErhaiUpgradeVersions([strongSelf installedVersion], targetVer), stageErr ?: @""]];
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

- (void)cancelPendingBoot {
    NSString *err = [self.services performBoot:_profile.bootSwitch.cancelValue persistent:NO];
    if (err) [self showAlert:L(@"switch.errorTitle") text:err];
    [self refreshBoot];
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
