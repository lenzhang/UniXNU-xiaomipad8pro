// SPDX-License-Identifier: GPL-2.0-or-later
#import <AppKit/AppKit.h>
#include <notify.h>
#import "BootSwitch.h"
#import "../../piano-power-settings/PowerSettingsModel.h"
#import "StatusPopoverView.h"
#import "SystemMetrics.h"
#import "PanelLayout.h"
#import "UpdateChecker.h"
#import "../../piano-torch/piano-torch-client.h"
#import "../TouchLock/PianoTouchLockClient.h"

NS_ASSUME_NONNULL_BEGIN
@protocol PianoPanelServices <NSObject>
- (PianoBootState *)bootState;
- (nullable NSString *)performBoot:(NSString *)identifier persistent:(BOOL)persistent;
- (nullable NSString *)checkMaintUpgradeReadyWithBatteryPercent:(int)percent hasBattery:(BOOL)hasBattery onAC:(BOOL)onAC;
- (BOOL)inspectSharedVolumeWithOutGib:(int *_Nullable)outGib outDefaultKeep:(BOOL *_Nullable)outDefaultKeep;
- (void)stageMaintUpgradeForVersion:(nullable NSString *)version
                         keepShared:(nullable NSNumber *)keepShared
                         completion:(void (^)(BOOL ok, BOOL unsupported, NSString *_Nullable error))completion;
- (nullable NSString *)performMaintUpgrade;
- (void)setChargeLimit:(BOOL)enabled;
- (void)setLidSleepOnBattery:(BOOL)sleepOnBattery;
- (void)setPowerKeyDisplayOff:(BOOL)displayOff;
- (void)setAutoBrightness:(BOOL)enabled;
- (void)setAutoDeepSleep:(BOOL)enabled;
- (void)setTorchLevel:(int)milliamps;
- (void)refreshPianoExtras;
- (void)setControlCenterCallbacksWithDismiss:(void (^)(void))dismiss
                                    checkOTA:(void (^)(void))checkOTA;
// The version is the new one while one is available, and the installed one while there is none.
- (void)showUpdateCheck:(ErhaiUpdateState)state version:(nullable NSString *)version;
- (void)presentOnboardingIfNeeded;
- (void)presentOnboarding;
- (void)presentFeedback;
// "Restart and Update": the hosted button asks through the request; the reply's error is nil when the tablet restarts.
- (void)setUpdateRequest:(void (^)(void))request;
- (void)installUpdate:(void (^)(NSString *_Nullable error))done;
- (nullable NSString *)loginEnabled:(BOOL)enabled;
@property (nonatomic, readonly, nullable) NSView *controlCenterView;
@property (nonatomic, readonly) NSView *historyView;
@property (nonatomic, readonly, nullable) NSView *actionsView;
@property (nonatomic, readonly) PianoLiveState *liveState;
@property (nonatomic, readonly) NSString *barText;
@property (nonatomic, readonly) NSString *barWidthSample;
@property (nonatomic, readonly) BOOL sampling;
- (void)startSampling:(void (^)(void))tick;
- (void)setPanelOpen:(BOOL)open;
- (void)setClosedInterval:(double)seconds;
- (void)updateDetails:(ErhaiPanelDetails *)details power:(ErhaiPowerSample *)power;
@end

void PianoRunPanel(id<PianoPanelServices> services);
NS_ASSUME_NONNULL_END
