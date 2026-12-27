// SPDX-License-Identifier: GPL-2.0-or-later
#import <AppKit/AppKit.h>
#import "BootSwitch.h"
#import "../../piano-power-settings/PowerSettingsModel.h"
#import "SystemMetrics.h"
#import "PanelLayout.h"
#import "../../piano-torch/piano-torch-client.h"

NS_ASSUME_NONNULL_BEGIN
@protocol PianoPanelServices <NSObject>
- (PianoBootState *)bootState;
- (nullable NSString *)performBoot:(NSString *)identifier persistent:(BOOL)persistent;
// "Restart and Update": the hosted button asks through the request; the reply's error is nil when the tablet restarts.
- (void)setUpdateRequest:(void (^)(void))request;
- (void)installUpdate:(void (^)(NSString *_Nullable error))done;
- (nullable NSString *)loginEnabled:(BOOL)enabled;
@property (nonatomic, readonly) NSView *historyView;
@property (nonatomic, readonly) NSView *actionsView;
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
