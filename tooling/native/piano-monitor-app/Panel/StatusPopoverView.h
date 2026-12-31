// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple Control Center–style Bento popover view controller for ErhaiStatus: Dashboard Mode with Progressive
// Disclosure ("Expand All Parameters"), quick controls, the boot switch and inline Customize Mode.
#import <AppKit/AppKit.h>
#import "Controls.h"
#import "Prefs.h"
#import "Profile.h"
#import "SystemMetrics.h"
#import "UpdateChecker.h"

NS_ASSUME_NONNULL_BEGIN

// What the panel shows that does not change while the app runs.
@interface ErhaiPanelModel : NSObject
+ (instancetype)modelWithProfile:(ErhaiProfile *)profile
                         metrics:(ErhaiMetricsCollector *)metrics
                        controls:(NSArray<ErhaiControl *> *)controls;
@property (nonatomic, copy) NSString *deviceName;
@property (nonatomic, copy) NSString *deviceSymbol;
@property (nonatomic, copy) NSString *macOSLabel;
@property (nonatomic, copy, nullable) NSString *platformVersion;
@property (nonatomic, copy, nullable) NSString *platformCommit;
@property (nonatomic, copy, nullable) NSString *kernelVersion;   // the running kernel's release (ErhaiProfile.kernelVersion)
// The platform's author, else the app's.
@property (nonatomic, copy, nullable) NSString *author;
@property (nonatomic, copy) NSArray<NSString *> *clusterNames;
@property (nonatomic, copy, nullable) NSString *gpuName;
@property (nonatomic, copy, nullable) NSString *kernelRelease;
@property (nonatomic) BOOL hasBootSwitch;
@property (nonatomic) BOOL showsLaunchAtLogin;
@property (nonatomic, copy) NSArray<ErhaiControl *> *controls;
@end

// Live Piano-specific state fed into the Control Center popover.
@interface PianoLiveState : NSObject
@property (nonatomic) BOOL chargeLimitAvailable;
@property (nonatomic) BOOL chargeLimitOn;
@property (nonatomic) BOOL chargeLimitHeld;
@property (nonatomic) BOOL powerSettingsAvailable;
@property (nonatomic) BOOL powerSettingsKernelOk;
@property (nonatomic) BOOL lidSleepOnBattery;
@property (nonatomic) BOOL powerKeyDisplayOff;
@property (nonatomic) BOOL autoBrightnessOn;
@property (nonatomic) BOOL autoDeepSleepOn;
@property (nonatomic) int backlightRequested;
@property (nonatomic, copy, nullable) NSString *powerSettingsError;
@property (nonatomic, copy, nullable) NSString *chargePath;
@property (nonatomic) BOOL keyboardLinkFailed;
@property (nonatomic, copy, nullable) NSString *powerState;
@property (nonatomic) BOOL gpuValid;
@property (nonatomic) double gpuMhz;
@property (nonatomic) int gpuLevel;
@property (nonatomic) double gpuCapMhz;
@property (nonatomic, copy, nullable) NSString *gpuWhy;
@property (nonatomic) BOOL gpuTempValid;
@property (nonatomic) double gpuTempC;
@property (nonatomic) BOOL skinTempValid;
@property (nonatomic) double skinTempC;
@property (nonatomic) BOOL battTempValid;
@property (nonatomic) double battTempC;
@property (nonatomic) BOOL displayRefreshValid;
@property (nonatomic) double displayRefreshHz;
@property (nonatomic, copy) NSArray<NSString *> *clusterSummaries;
@property (nonatomic) double panelHz;       // the rate the display driver selected; 0 while unknown
@property (nonatomic) double cpuPrimeMhz;   // 0 while unknown
@property (nonatomic) double cpuPerfMhz;
@property (nonatomic, copy, nullable) NSString *policyText;
@property (nonatomic) BOOL torchAvailable;
@property (nonatomic) int torchLevelMa;
@property (nonatomic) BOOL directMetalInstalled;
@property (nonatomic, copy, nullable) NSString *directMetalVersion;
@property (nonatomic, copy, nullable) NSString *directMetalDetail;
@property (nonatomic) BOOL directInferInstalled;
@property (nonatomic, copy, nullable) NSString *directInferVersion;
@property (nonatomic, copy, nullable) NSString *directInferDetail;
@property (nonatomic, copy, nullable) NSString *updateAvailableText;
@property (nonatomic, copy, nullable) NSString *updateFailureText;
@property (nonatomic, copy, nullable) NSString *bootflagSummary;
@end

// Strips serial numbers, UUIDs, IPv4/IPv6 addresses, MAC addresses, SSIDs and home paths.
NSString *ErhaiRedactDiagnostics(NSString *raw);

// The panel reads the preferences from the store and asks its delegate to change them.
@protocol ErhaiStatusPopoverDelegate <NSObject>
- (void)popoverDidChangePrefs:(ErhaiPrefs)prefs;
- (void)popoverDidPlaceControl:(ErhaiControl *)control inBar:(BOOL)bar shown:(BOOL)shown;
- (void)popoverDidResetPrefs;
- (void)popoverRequestLaunchAtLogin:(BOOL)enabled;
- (void)popoverRequestOpenProjectURL;
- (void)popoverRequestShowChangelog;
- (void)popoverRequestShowMoreMenuFromView:(NSView *)anchorView;
- (void)popoverRequestBoot:(ErhaiBootTarget *)target;
- (void)popoverRequestCancelPendingBoot;
- (void)popoverNeedsDetails;
@optional
- (void)popoverRequestToggleChargeLimit:(BOOL)enabled;
- (void)popoverRequestSetLidSleepOnBattery:(BOOL)sleepOnBattery;
- (void)popoverRequestSetPowerKeyDisplayOff:(BOOL)displayOff;
- (void)popoverRequestSetAutoBrightness:(BOOL)enabled;
- (void)popoverRequestOpenLockScreenSettings;
- (void)popoverRequestSetTorchLevel:(int)milliamps;
- (void)popoverRequestMaintUpgrade;
- (void)popoverRequestCheckUpdates;
- (void)popoverRequestOpenURL:(NSURL *)url;
@end

@interface ErhaiStatusPopoverController : NSViewController

@property (nonatomic, weak, nullable) id<ErhaiStatusPopoverDelegate> delegate;
@property (nonatomic, weak, nullable) NSPopover *owningPopover;
@property (nonatomic, assign, getter=isCustomizeMode) BOOL customizeMode;
// Whether all parameters / professional telemetry drawer show now.
@property (nonatomic, assign) BOOL expanded;
@property (nonatomic, assign) BOOL launchAtLogin;
@property (nonatomic, strong, nullable) NSView *controlCenterView; // Unified macOS 27 Liquid Glass quick-control grid
@property (nonatomic, strong, nullable) NSView *historyView;   // shown inside telemetry drawer when expanded
@property (nonatomic, strong, nullable) NSView *actionsView;   // optional legacy slot (nil on Piano Monitor)
@property (nonatomic, copy, nullable) NSString *bootStatus;

- (instancetype)initWithModel:(ErhaiPanelModel *)model store:(ErhaiPrefStore *)store;

- (void)fitBelowButton:(NSStatusBarButton *)button;

// After the store changed.
- (void)prefsChanged;

// What the visible cards need from a details sample.
- (ErhaiDetail)detailsNeeded;

- (void)updateWithCpu:(ErhaiCpuSample)cpu
         cpuSparkline:(const double *)cpuHistory
             cpuCount:(unsigned)cpuCount
               memory:(ErhaiMemSample)mem
              details:(ErhaiPanelDetails)details
              network:(ErhaiNetSample)net
          rxSparkline:(const double *)rxHistory
          txSparkline:(const double *)txHistory
             netCount:(unsigned)netCount
                power:(ErhaiPowerSample)power
         thermalState:(NSProcessInfoThermalState)thermalState;

- (void)updatePianoState:(PianoLiveState *)state;

- (void)updateControls;

- (void)updateBootTargets:(NSArray<ErhaiBootTarget *> *)targets pendingLabel:(nullable NSString *)pendingLabel;

// A newer release of the platform shows on the version pill; of the app, as a dot on the gear button.
- (void)updatePlatformRelease:(ErhaiUpdateState)state latestVersion:(nullable NSString *)latestVersion;
- (void)setToolUpdateAvailable:(BOOL)available;

@end

NS_ASSUME_NONNULL_END
