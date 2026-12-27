// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "BootSwitch.h"

@implementation PianoBootState
@end

NSArray<ErhaiBootTarget *> *ErhaiBootTargetsPresent(ErhaiBootSwitchSpec *spec, PianoBootState *state) {
    if (!state.daemon) return @[];
    NSMutableArray *present = [NSMutableArray array];
    for (ErhaiBootTarget *target in spec.targets) {
        if (!target.presentKey || [state.installed containsObject:target.presentKey]) [present addObject:target];
    }
    return present;
}
