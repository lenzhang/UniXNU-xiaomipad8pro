// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The touch lock window's way to piano-unlockd: the same socket round trip as piano-unlock-ctl and the login plug-in
// (../../piano-unlock/PianoUnlockClient.h), and the preference the lock watcher reads.
#import <Foundation/Foundation.h>
#include "../../piano-osk/TouchKeys.h"   // the page (PianoPinPadView.swift) keeps clear of the on-screen keyboard

NS_ASSUME_NONNULL_BEGIN
#ifdef __cplusplus
extern "C" {
#endif

typedef NS_ENUM(NSInteger, PianoTouchLockAnswer) {
    PianoTouchLockAnswered = 0,
    PianoTouchLockNoService,   // nothing listens on the service's socket
    PianoTouchLockNoReply,     // it took the request and did not answer in time
};

// One request for this user. password and secret (PIN or pattern) stay the caller's to wipe; every copy made here is wiped before
// it returns. options are JSON members without a secret, for example "defaultMode":"pin". Blocks: not for the main thread.
PianoTouchLockAnswer PianoTouchLockAsk(const char *command, const char *_Nullable password, const char *_Nullable secret,
                                       const char *_Nullable options, int timeoutSeconds, NSString *_Nullable *_Nonnull reply);

void PianoTouchLockWipe(void *bytes, size_t count);

// Keep Apple's own lock screen: a preference of this user, read by `piano-unlock-ctl watch-session` at every lock.
BOOL PianoTouchLockPrefersNative(void);
BOOL PianoTouchLockSetPrefersNative(BOOL native);

#ifdef __cplusplus
}
#endif
NS_ASSUME_NONNULL_END
