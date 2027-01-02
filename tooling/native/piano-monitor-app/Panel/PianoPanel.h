// SPDX-License-Identifier: GPL-2.0-or-later
#import <AppKit/AppKit.h>
#include <notify.h>
#import "BootSwitch.h"
#import "../../piano-power-settings/PowerSettingsModel.h"
#import "Controls.h"
#import "Prefs.h"
#import "Profile.h"
#import "SystemMetrics.h"
#import "UpdateChecker.h"
#import "../../piano-torch/piano-torch-client.h"
#import "../TouchLock/PianoTouchLockClient.h"
#import "../../piano-pen-pair/PenPair.h"
#import "../../piano-pen/PenButtons.h"
#import "../../piano-island/IslandStrip.h"

NS_ASSUME_NONNULL_BEGIN

// One round of readings. The services add the charger's and the battery's measured watts; the menu bar draws the result.
typedef struct {
    ErhaiCpuSample cpu;
    ErhaiMemSample memory;
    ErhaiNetSample network;
    ErhaiPowerSample power;
    NSProcessInfoThermalState thermal;
} PianoSamples;

// What does not change while the app runs.
@interface PianoAppInfo : NSObject
@property (nonatomic, copy) NSString *macOSLabel;
@property (nonatomic, copy) NSString *systemVersion;      // as a user reads it, also while kernel and components differ
@property (nonatomic, copy, nullable) NSString *kernelRelease;
@property (nonatomic, copy, nullable) NSURL *projectURL;
@property (nonatomic, copy, nullable) NSURL *noticesURL;
@end

// main.m's side: the menu bar, the dialogs, the preferences and the update check.
@protocol PianoPanelHost <NSObject>
@property (nonatomic, readonly) PianoAppInfo *info;
- (void)closePanel;
- (void)checkForUpdates;
- (void)askToUpgrade;
- (void)showChangelog;
@property (nonatomic, readonly, copy, nullable) NSString *newVersionHeadline;
- (void)openURL:(NSURL *)url;
- (void)quit;
// The systems installed on this tablet, and Fastboot; none while the power service does not answer.
@property (nonatomic, readonly, copy) NSArray<ErhaiBootTarget *> *bootTargets;
@property (nonatomic, readonly, nullable) PianoBootState *bootState;
- (void)refreshBoot;
- (void)askToBoot:(ErhaiBootTarget *)target;
- (void)cancelPendingBoot;
- (BOOL)flagOn:(ErhaiFlag)flag;
- (void)setFlag:(ErhaiFlag)flag on:(BOOL)on;
@property (nonatomic) double refreshSeconds;
@property (nonatomic) BOOL launchesAtLogin;
- (void)resetPrefs;
@property (nonatomic, readonly, copy) NSArray<ErhaiControl *> *controls;
- (BOOL)controlInBar:(ErhaiControl *)control;
- (void)setControl:(ErhaiControl *)control inBar:(BOOL)shown;
@end

@protocol PianoPanelServices <NSObject>
@property (nonatomic, weak, nullable) id<PianoPanelHost> host;   // set first; the controls are taken from it
- (PianoBootState *)readBootState;
- (nullable NSString *)performBoot:(NSString *)identifier persistent:(BOOL)persistent;
- (nullable NSString *)checkMaintUpgradeReadyWithBatteryPercent:(int)percent hasBattery:(BOOL)hasBattery onAC:(BOOL)onAC;
- (BOOL)inspectSharedVolumeWithOutGib:(int *_Nullable)outGib outDefaultKeep:(BOOL *_Nullable)outDefaultKeep;
- (void)stageMaintUpgradeForVersion:(nullable NSString *)version
                         keepShared:(nullable NSNumber *)keepShared
                         completion:(void (^)(BOOL ok, BOOL unsupported, NSString *_Nullable error))completion;
- (nullable NSString *)performMaintUpgrade;
// The version is the new one while one is available, and the installed one while there is none.
- (void)showUpdateCheck:(ErhaiUpdateState)state version:(nullable NSString *)version;
@property (nonatomic, readonly) BOOL updateOffered;   // by the home server
- (void)presentOnboardingIfNeeded;
- (nullable NSString *)loginEnabled:(BOOL)enabled;
@property (nonatomic, readonly) NSViewController *panelController;
- (void)fitPanel:(CGFloat)available;                  // the height below the menu bar
- (void)screenChanged;                                // for the settings window, whether the panel is open or not
// The clocks and the temperature as one text, for the flags of PREFS, and the widest it gets.
- (NSString *)barTextWithClock:(BOOL)clock gpu:(BOOL)gpu skin:(BOOL)skin;
- (NSString *)barWidthsWithClock:(BOOL)clock gpu:(BOOL)gpu skin:(BOOL)skin;
@property (nonatomic, readonly) BOOL islandShown;     // macOS has its Dynamic Island in this boot
@property (nonatomic, readonly) BOOL sampling;
@property (nonatomic, readonly) BOOL watching;        // the panel, or the window's page of readings, is on the screen
- (void)startSampling:(void (^)(void))tick;
- (void)setPanelOpen:(BOOL)open;
- (void)setClosedInterval:(double)seconds;
- (void)updateSamples:(PianoSamples *)samples;
- (void)controlsChanged;
@end

void PianoRunPanel(id<PianoPanelServices> services);
NS_ASSUME_NONNULL_END
