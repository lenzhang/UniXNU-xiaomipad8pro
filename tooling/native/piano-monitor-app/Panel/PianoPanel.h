// SPDX-License-Identifier: GPL-2.0-or-later
#import <AppKit/AppKit.h>
#import "BootSwitch.h"
#import "../../piano-power-settings/PowerSettingsModel.h"
#import "SystemMetrics.h"
#import "PanelLayout.h"

NS_ASSUME_NONNULL_BEGIN
@protocol PianoPanelServices <NSObject>
- (PianoBootState *)bootState;
- (nullable NSString *)performBoot:(NSString *)identifier persistent:(BOOL)persistent;
- (nullable NSString *)loginEnabled:(BOOL)enabled;
@property (nonatomic, readonly) NSView *historyView;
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
