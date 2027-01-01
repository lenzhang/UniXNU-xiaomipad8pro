// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// What PianoFingerprint asks of the key store. The count of wrong fingers is here, next to the password that ends it: in the kernel, so
// restarting the daemon does not give new tries.
#pragma once
#include <IOKit/IOReturn.h>
#include <stdint.h>

enum {
    PIANO_AKS_FINGER_MISSES = 0xff,             // how many wrong fingers in a row
    PIANO_AKS_FINGER_NEEDS_PASSWORD = 1 << 8,   // the account's password has not been used since the start
    PIANO_AKS_FINGER_LOCKED_OUT = 1 << 9,       // five wrong fingers: the password is next
};
extern "C" {
uint32_t piano_aks_finger_state(uint32_t uid);
uint32_t piano_aks_finger_missed(uint32_t uid);   // one more wrong finger; the new state
// The credential manager's CONTEXT holds the match of a finger of UID. Refused when the password must be used first. With SCREEN the
// account's screen unlocks, and loginwindow's own request with that context is good for 30 s.
IOReturn piano_aks_finger_matched(uint32_t uid, bool screen, const uint8_t context[16]);
}
