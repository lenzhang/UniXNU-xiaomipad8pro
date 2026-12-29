// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "BootSwitch.h"
#include <string.h>

@implementation PianoBootState
- (instancetype)init {
    self = [super init];
    if (self) _rawBootflag = -1;
    return self;
}
@end

NSArray<ErhaiBootTarget *> *ErhaiBootTargetsPresent(ErhaiBootSwitchSpec *spec, PianoBootState *state) {
    if (!state.daemon) return @[];
    NSMutableArray *present = [NSMutableArray array];
    for (ErhaiBootTarget *target in spec.targets) {
        if (!target.presentKey || [state.installed containsObject:target.presentKey]) [present addObject:target];
    }
    return present;
}

OSStatus PianoRequestAERestart(void) {
    static const char *const kLoginWindowBundleID = "com.apple.loginwindow";
    AEAddressDesc targetDesc = { typeNull, NULL };
    AppleEvent event = { typeNull, NULL };
    AppleEvent reply = { typeNull, NULL };

    OSStatus err = AECreateDesc(typeApplicationBundleID, kLoginWindowBundleID,
                                (Size)strlen(kLoginWindowBundleID), &targetDesc);
    if (err != noErr) return err;

    err = AECreateAppleEvent(kCoreEventClass, kAERestart, &targetDesc,
                             kAutoGenerateReturnID, kAnyTransactionID, &event);
    AEDisposeDesc(&targetDesc);
    if (err != noErr) return err;

    err = AESendMessage(&event, &reply, kAENoReply, kAEDefaultTimeout);
    AEDisposeDesc(&event);
    AEDisposeDesc(&reply);
    return err;
}
