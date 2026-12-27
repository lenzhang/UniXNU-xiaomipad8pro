// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Tells AppleCredentialManager that a password was verified, as AppleSEPKeyStore does for the ACM context a caller of
// aks_fv_verify_user_opts names: LocalAuthentication's policies then find the credential. The credential manager runs in its own
// software mode (acm_fastsim=1). Adapted from onepluspad-2pro-macos's KeyStoreStandIn.cpp (UPSTREAM), which gives the layouts:
// they are AppleCredentialManager's own serialized command, sent through its performCommandV3 platform function, so this kext
// needs no link against it.
#pragma once
#include "KeyStoreCall.h"
#include <IOKit/IOService.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>

namespace pianoaks {
constexpr size_t kUuidBytes = 16, kAcmHandleBytes = 16;     // sizeof(ACMHandle)
constexpr uint32_t kAcmMagic = 0x53435244;                  // "DRCS"
constexpr uint8_t kAcmAddCredential = 5, kAcmProtocol = 2;  // kACMCommandAddCredential; header byte 7
constexpr uint32_t kAcmPassphrase = 1, kAcmFileVault = 10;  // credential types
constexpr uint32_t kAcmPassphraseBytes = 28, kAcmFileVaultBytes = 52;
constexpr uint32_t kAcmPassphraseValidated = 1u << 1;       // _findValidCredential requires bit 1
constexpr uint32_t kAcmFileVaultFlags = 1u << 4 | 1u << 3;  // BootPolicy and SecureToken
constexpr uint32_t kAcmAnyTag = 0xffffffff, kAcmScopeContext = 1;
constexpr size_t kAcmFrameBytes = 60;                       // header 8, handle 16, ACMCredential 32, [payload], scope 4
constexpr int32_t kAcmKernelPid = -2;                       // _performCommand lets only this caller add a credential

struct __attribute__((packed)) AcmCommandContext {
    int32_t pid;
    uint64_t task;
    uint8_t command, reserved[19];
};
static_assert(sizeof(AcmCommandContext) == 32, "performCommandV3's context");

// CMD, which is zeros, becomes the command without its payload, whose place is returned.
inline uint8_t *acmFrame(uint8_t *cmd, const uint8_t handle[kAcmHandleBytes], uint32_t type, uint32_t payloadBytes) {
    putLe32(cmd, kAcmMagic);
    cmd[4] = kAcmAddCredential;
    cmd[7] = kAcmProtocol;
    memcpy(cmd + 8, handle, kAcmHandleBytes);
    putLe32(cmd + 24, type);
    putLe32(cmd + 28, 1);   // version
    putLe32(cmd + 36, kAcmAnyTag);
    putLe32(cmd + 52, payloadBytes);
    putLe32(cmd + 56 + payloadBytes, kAcmScopeContext);
    return cmd + 56;
}
inline IOReturn acmSend(IOService *acm, uint8_t *cmd, size_t n) {
    IOMemoryDescriptor *in = IOMemoryDescriptor::withAddress(cmd, n, kIODirectionOut);
    if (!in) return kIOReturnNoMemory;
    uint32_t outLength = 0;
    AcmCommandContext context{kAcmKernelPid, 0, kAcmAddCredential, {}};
    const IOReturn rc = acm->callPlatformFunction("performCommandV3", true, in, nullptr, &outLength, &context);
    in->release();
    return rc == kIOReturnSuccess ? kIOReturnSuccess : kAksError;
}
// A validated passphrase, and the SecureToken credential policy 1014 (BootPolicy) looks for.
inline IOReturn acmAddVerified(const uint8_t handle[kAcmHandleBytes], const uint8_t user[kUuidBytes], const uint8_t token[kUuidBytes],
                               const Bytes &volume) {
    OSDictionary *matching = IOService::serviceMatching("AppleCredentialManager");
    if (!matching) return kIOReturnNoMemory;
    OSIterator *found = IOService::getMatchingServices(matching);
    matching->release();
    if (!found) return kAksError;
    IOService *acm = OSDynamicCast(IOService, found->getNextObject());
    if (acm) acm->retain();
    found->release();
    if (!acm) return kAksError;
    uint8_t passphrase[kAcmFrameBytes + kAcmPassphraseBytes] = {}, fileVault[kAcmFrameBytes + kAcmFileVaultBytes] = {};
    uint8_t *payload = acmFrame(passphrase, handle, kAcmPassphrase, kAcmPassphraseBytes);
    putLe32(payload, kAcmPassphraseValidated);
    memcpy(payload + 12, user, kUuidBytes);   // the keybag's; this call names none, so the user's
    IOReturn rc = acmSend(acm, passphrase, sizeof passphrase);
    if (rc == kIOReturnSuccess) {
        payload = acmFrame(fileVault, handle, kAcmFileVault, kAcmFileVaultBytes);
        putLe32(payload, kAcmFileVaultFlags);
        memcpy(payload + 4, user, kUuidBytes);
        memcpy(payload + 20, token, kUuidBytes);
        memcpy(payload + 36, volume.data, volume.length < kUuidBytes ? volume.length : kUuidBytes);
        rc = acmSend(acm, fileVault, sizeof fileVault);
    }
    acm->release();
    wipe(passphrase, sizeof passphrase);
    wipe(fileVault, sizeof fileVault);
    return rc;
}
}  // namespace pianoaks
