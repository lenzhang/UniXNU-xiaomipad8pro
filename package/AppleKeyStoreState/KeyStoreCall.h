// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, NativeKeyStoreEvents contributors. All rights reserved.
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// What every AppleKeyStoreState call uses: the error codes, buffers that are wiped, the caller's structures and the device key.
// Reading a call's input follows onepluspad-2pro-macos's KeyStoreStandIn.cpp (readInput, FvDerBuf; UPSTREAM).
#pragma once
#include "KeyStoreBoard.h"
#include "KeyStoreCrypto.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <libkern/copyio.h>

namespace pianoaks {
constexpr IOReturn kAksError = (IOReturn)0xe00002bc;         // what libaks reports itself when the connection is missing
constexpr IOReturn kAksAuthError = (IOReturn)0xe00002ce;     // kIOReturnNotReadable: OpenDirectory reads a wrong password
constexpr IOReturn kAksUnsupported = (IOReturn)0xe00002e6;   // kIOReturnUnsupportedMode: only a Secure Enclave could do this
constexpr IOReturn kAksNotFound = (IOReturn)0xe00002f0;      // kIOReturnNotFound: no such bag
constexpr size_t kMaxSecretBytes = 1024;   // loginwindow sends strnlen(password, 1024) bytes to MKBUnlockDevice

template <size_t N> struct Wiped {
    uint8_t bytes[N] = {};
    Wiped() = default;
    Wiped(const Wiped &) = delete;
    Wiped &operator=(const Wiped &) = delete;
    ~Wiped() { wipe(bytes, N); }
};

// Kernel memory for a password, a key or a request: off the stack, wiped when done.
class Secret {
    uint8_t *fBytes = nullptr;
    size_t fLength = 0;
public:
    Secret() = default;
    Secret(const Secret &) = delete;
    Secret &operator=(const Secret &) = delete;
    ~Secret() { if (fBytes) { wipe(fBytes, fLength); IOFreeData(fBytes, fLength); } }
    // n zero bytes, once per object.
    IOReturn allocate(size_t n) {
        fBytes = static_cast<uint8_t *>(IOMallocData(n));
        if (!fBytes) return kIOReturnNoMemory;
        fLength = n;
        memset(fBytes, 0, n);
        return kIOReturnSuccess;
    }
    // The caller's memory at an address a scalar names.
    IOReturn read(uint64_t address, uint64_t length, size_t limit) {
        if (length > limit) return kIOReturnBadArgument;
        if (!length) return kIOReturnSuccess;
        const IOReturn rc = allocate((size_t)length);
        if (rc != kIOReturnSuccess) return rc;
        return copyin((user_addr_t)address, fBytes, fLength) ? kIOReturnBadArgument : kIOReturnSuccess;
    }
    // The call's structure input. Above 4096 bytes it comes as the caller's memory, unwired, like an output (writeOutput).
    IOReturn read(const IOExternalMethodArguments *args, size_t limit) {
        IOMemoryDescriptor *in = args->structureInputDescriptor;
        const uint64_t n = in ? in->getLength() : args->structureInput ? args->structureInputSize : 0;
        if (!n || n > limit) return kIOReturnBadArgument;
        IOReturn rc = allocate((size_t)n);
        if (rc != kIOReturnSuccess) return rc;
        if (!in) {
            memcpy(fBytes, args->structureInput, fLength);
            return kIOReturnSuccess;
        }
        rc = in->prepare(kIODirectionOut);
        if (rc != kIOReturnSuccess) return rc;
        const IOByteCount got = in->readBytes(0, fBytes, fLength);
        in->complete(kIODirectionOut);
        return got == fLength ? kIOReturnSuccess : kIOReturnIOError;
    }
    uint8_t *bytes() const { return fBytes; }
    size_t length() const { return fLength; }
};

inline IOReturn writeOutput(IOExternalMethodArguments *args, const uint8_t *data, size_t n) {
    if (IOMemoryDescriptor *out = args->structureOutputDescriptor) {
        // Outputs above 4096 bytes (libaks's 0x8000-byte configuration buffer) come as the caller's memory, unwired: writeBytes
        // needs it prepared (IOMemoryDescriptor.h), and the copy must have reached every byte before the size is reported.
        if (n > out->getLength()) return kIOReturnNoSpace;
        IOReturn wired = out->prepare(kIODirectionIn);
        if (wired != kIOReturnSuccess) return wired;
        IOByteCount written = out->writeBytes(0, data, n);
        out->complete(kIODirectionIn);
        if (written != n) return kIOReturnIOError;
        args->structureOutputDescriptorSize = (uint32_t)n;
        return kIOReturnSuccess;
    }
    if (!args->structureOutput || n > args->structureOutputSize) return kIOReturnNoSpace;
    for (size_t i = 0; i < n; ++i) ((uint8_t *)args->structureOutput)[i] = data[i];
    args->structureOutputSize = (uint32_t)n;
    return kIOReturnSuccess;
}
// The room a call has for its structure output.
inline uint64_t outputRoom(const IOExternalMethodArguments *args) {
    return args->structureOutputDescriptor ? args->structureOutputDescriptor->getLength() : args->structureOutput ? args->structureOutputSize : 0;
}

// The same identity gives the same key at every boot, or existing keychain items could not be opened again. Derived at each use:
// a shared copy published without a barrier could hand another CPU a key of zeros, and what that wraps is lost.
inline bool deviceKey(uint8_t key[32]) {
    uint8_t id[32];
    const size_t n = native_aks_device_id(id, sizeof id);
    if (!n) return false;
    static const char domain[] = "UniXNU AppleKeyStore v1";
    Sha256 hash;
    hash.update(domain, sizeof domain - 1);
    hash.update(id, n);
    hash.final(key);
    return true;
}
struct DeviceKey {
    uint8_t bytes[32];
    bool ok;
    DeviceKey() : bytes{}, ok(deviceKey(bytes)) {}
    ~DeviceKey() { wipe(bytes, sizeof bytes); }
};
}  // namespace pianoaks
