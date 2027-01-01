// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Tells AppleCredentialManager that a password was verified, as AppleSEPKeyStore does for the ACM context a caller of
// aks_fv_verify_user_opts or aks_verify_password names: LocalAuthentication's policies then find the credential. Reads the password
// a caller put into such a context, as AppleSEPKeyStore's fv_init_cred_from_secret does. The credential manager runs in its own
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
constexpr uint8_t kAcmContainsCredential = 4, kAcmAddCredential = 5, kAcmProtocol = 2;  // header byte 7
constexpr uint8_t kAcmGetData = 0x29;                       // kCmdContextGetData; open to the kernel in software mode
constexpr uint32_t kAcmPasswordData[] = {7, 5};             // where LocalAuthentication stores one: extractable, else "securely"
constexpr uint32_t kAcmMaxDataBytes = 256;                  // the size of both places
constexpr size_t kAcmGetDataBytes = 33;                     // header 8, handle 16, type 4, size only 1, parameter count 4
constexpr size_t kAcmContainsBytes = 32;                    // header 8, handle 16, type 4, purpose 4
constexpr uint32_t kAcmPassphrase = 1, kAcmBiometryMatched = 3, kAcmFileVault = 10;  // credential types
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
// The running credential manager, or none.
class AcmService {
    IOService *fService = nullptr;
public:
    AcmService() {
        OSDictionary *matching = IOService::serviceMatching("AppleCredentialManager");
        if (!matching) return;
        OSIterator *found = IOService::getMatchingServices(matching);
        matching->release();
        if (!found) return;
        fService = OSDynamicCast(IOService, found->getNextObject());
        if (fService) fService->retain();
        found->release();
    }
    ~AcmService() { if (fService) fService->release(); }
    AcmService(const AcmService &) = delete;
    AcmService &operator=(const AcmService &) = delete;

    // REPLY has room for REPLYBYTES, which becomes what was written.
    IOReturn send(uint8_t *cmd, size_t n, uint8_t *reply = nullptr, uint32_t *replyBytes = nullptr) const {
        if (!fService) return kAksError;
        IOMemoryDescriptor *in = IOMemoryDescriptor::withAddress(cmd, n, kIODirectionOut);
        IOMemoryDescriptor *out = in && reply ? IOMemoryDescriptor::withAddress(reply, *replyBytes, kIODirectionIn) : nullptr;
        if (!in || (reply && !out)) {
            if (in) in->release();
            return kIOReturnNoMemory;
        }
        uint32_t outLength = reply ? *replyBytes : 0;
        AcmCommandContext context{kAcmKernelPid, 0, cmd[4], {}};
        const IOReturn rc = fService->callPlatformFunction("performCommandV3", true, in, out, &outLength, &context);
        in->release();
        if (out) out->release();
        if (rc != kIOReturnSuccess) IOLog("AppleKeyStoreState: credential manager command %u failed: 0x%x\n", cmd[4], (unsigned)rc);
        if (reply && rc == kIOReturnSuccess) {
            if (outLength > *replyBytes) return kAksError;
            *replyBytes = outLength;
        }
        return rc == kIOReturnSuccess ? kIOReturnSuccess : kAksError;
    }
    // A validated password: kACMCredentialTypePasscodeValidated for the keybag that checked it.
    IOReturn addPassphrase(const uint8_t handle[kAcmHandleBytes], const uint8_t keybag[kUuidBytes]) const {
        Wiped<kAcmFrameBytes + kAcmPassphraseBytes> frame;
        uint8_t *payload = acmFrame(frame.bytes, handle, kAcmPassphrase, kAcmPassphraseBytes);
        putLe32(payload, kAcmPassphraseValidated);
        memcpy(payload + 12, keybag, kUuidBytes);
        return send(frame.bytes, sizeof frame.bytes);
    }
};
// A validated passphrase, and the SecureToken credential policy 1014 (BootPolicy) looks for.
inline IOReturn acmAddVerified(const uint8_t handle[kAcmHandleBytes], const uint8_t user[kUuidBytes], const uint8_t token[kUuidBytes],
                               const Bytes &volume) {
    const AcmService acm;
    IOReturn rc = acm.addPassphrase(handle, user);   // this call names no keybag, so the user's
    if (rc != kIOReturnSuccess) return rc;
    Wiped<kAcmFrameBytes + kAcmFileVaultBytes> frame;
    uint8_t *payload = acmFrame(frame.bytes, handle, kAcmFileVault, kAcmFileVaultBytes);
    putLe32(payload, kAcmFileVaultFlags);
    memcpy(payload + 4, user, kUuidBytes);
    memcpy(payload + 20, token, kUuidBytes);
    memcpy(payload + 36, volume.data, volume.length < kUuidBytes ? volume.length : kUuidBytes);
    return acm.send(frame.bytes, sizeof frame.bytes);
}
// The password a context holds; none is the empty one. Without a transport parameter the credential manager answers in the clear,
// into memory that is wiped. LENGTH is the password's; BYTES has room for kAcmMaxDataBytes.
inline IOReturn acmReadPassword(const uint8_t handle[kAcmHandleBytes], uint8_t *bytes, size_t &length) {
    const AcmService acm;
    length = 0;
    for (uint32_t type : kAcmPasswordData) {
        Wiped<kAcmGetDataBytes> cmd;
        putLe32(cmd.bytes, kAcmMagic);
        cmd.bytes[4] = kAcmGetData;
        cmd.bytes[7] = kAcmProtocol;
        memcpy(cmd.bytes + 8, handle, kAcmHandleBytes);
        putLe32(cmd.bytes + 24, type);
        uint32_t n = kAcmMaxDataBytes;
        const IOReturn rc = acm.send(cmd.bytes, sizeof cmd.bytes, bytes, &n);
        if (rc != kIOReturnSuccess) return rc;
        length = n;
        if (n) break;
    }
    return kIOReturnSuccess;
}
// Returns true iff the ACM context HANDLE currently holds a verified credential of TYPE (e.g. kAcmBiometryMatched = 3).
inline bool acmHasCredential(const uint8_t handle[kAcmHandleBytes], uint32_t type) {
    const AcmService acm;
    Wiped<kAcmContainsBytes> cmd;
    putLe32(cmd.bytes, kAcmMagic);
    cmd.bytes[4] = kAcmContainsCredential;
    cmd.bytes[7] = kAcmProtocol;
    memcpy(cmd.bytes + 8, handle, kAcmHandleBytes);
    putLe32(cmd.bytes + 24, type);
    putLe32(cmd.bytes + 28, 0);   // purpose = any
    uint8_t reply[8] = {};
    uint32_t n = sizeof(reply);
    if (acm.send(cmd.bytes, sizeof cmd.bytes, reply, &n) != kIOReturnSuccess || n < 4)
        return false;
    uint32_t found = 0;
    memcpy(&found, reply, sizeof(found));
    return found != 0;
}
}  // namespace pianoaks
