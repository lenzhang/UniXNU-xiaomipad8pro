// SPDX-License-Identifier: BSD-2-Clause-Patent
// Quick controls: one-click switches behind the panel's tiles and the settings window, each with a menu bar item of its own if wanted.
#import <Foundation/Foundation.h>
#import "Prefs.h"
#import "Profile.h"

NS_ASSUME_NONNULL_BEGIN

typedef NS_ENUM(NSInteger, ErhaiControlState) {
    ErhaiControlOff = 0,
    ErhaiControlOn,
    ErhaiControlNeedsAuthorization,   // switched on, and without effect until macOS allows it
};

@interface ErhaiControl : NSObject
@property (nonatomic, readonly, copy) NSString *identifier;
@property (nonatomic, readonly, copy) NSString *label;
@property (nonatomic, readonly, copy) NSString *symbol;
@property (nonatomic, readonly) ErhaiControlState state;
// Called on the main queue whenever the state may have changed.
@property (nonatomic, copy, nullable) void (^onChange)(void);
- (void)toggle;
- (void)refresh;
@end

// The controls of this Mac: the profile's preference toggles, then keeping the display awake and reversing the
// scroll direction of mice and of trackpads, which the store keeps. The scroll tap is installed by the first refresh.
NSArray<ErhaiControl *> *ErhaiMakeControls(ErhaiProfile *profile, ErhaiPrefStore *store);

void ErhaiStopControls(NSArray<ErhaiControl *> *controls);

NS_ASSUME_NONNULL_END
