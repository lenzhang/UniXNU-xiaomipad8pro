// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "Profile.h"

NS_ASSUME_NONNULL_BEGIN

// Snapshot of the power service and the installed UniXNU entries.
@interface PianoBootState : NSObject
@property (nonatomic, copy) NSSet<NSString *> *installed;
@property (nonatomic, copy, nullable) NSString *pending;
@property (nonatomic, copy, nullable) NSString *status;
@property (nonatomic) BOOL daemon;
@end

NSArray<ErhaiBootTarget *> *ErhaiBootTargetsPresent(ErhaiBootSwitchSpec *spec, PianoBootState *state);

NS_ASSUME_NONNULL_END
