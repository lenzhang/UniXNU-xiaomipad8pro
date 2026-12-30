// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The request of aks_verify_password (selector 42), read from the unchanged target's libaks. It is packed: a 32-bit count, 2, then
// for each item its 32-bit length, its bytes and zeros up to a multiple of four.
//   0  the password, or the ACM context (KeyStoreAcm.h) that holds it: LocalAuthentication's dialogs send only the context
//   1  the ACM context that gets the credential, or nothing
#pragma once
#include "KeyStoreAcm.h"

namespace pianoaks {
constexpr size_t kMaxVerifyBytes = 4 + 4 + kMaxSecretBytes + 4 + kAcmHandleBytes;

inline bool packedItems(const uint8_t *in, size_t n, Bytes *item, uint32_t count) {
    if (n < 4 || getLe32(in) != count) return false;
    size_t at = 4;
    for (uint32_t i = 0; i < count; ++i) {
        if (at > n || n - at < 4) return false;
        const uint32_t length = getLe32(in + at);
        at += 4;
        if (length > n - at) return false;
        item[i] = {in + at, length};
        at += ((size_t)length + 3) & ~(size_t)3;
    }
    return true;
}

// Both items lie in memory this object owns and wipes.
class VerifyRequest {
    Secret fPacked, fHeld;
public:
    Bytes password{}, context{};
    IOReturn read(uint64_t address, uint64_t length, bool passwordIsContext) {
        IOReturn rc = fPacked.read(address, length, kMaxVerifyBytes);
        if (rc != kIOReturnSuccess) return rc;
        Bytes item[2];
        if (!packedItems(fPacked.bytes(), fPacked.length(), item, 2)) return kIOReturnBadArgument;
        password = item[0];
        context = item[1];
        if (context.length && context.length != kAcmHandleBytes) return kIOReturnBadArgument;
        if (!passwordIsContext) return password.length > kMaxSecretBytes ? kIOReturnBadArgument : kIOReturnSuccess;
        if (password.length != kAcmHandleBytes) return kIOReturnBadArgument;
        rc = fHeld.allocate(kAcmMaxDataBytes);
        size_t held = 0;
        if (rc == kIOReturnSuccess) rc = acmReadPassword(item[0].data, fHeld.bytes(), held);
        password = {fHeld.bytes(), held};
        return rc;
    }
};
}  // namespace pianoaks
