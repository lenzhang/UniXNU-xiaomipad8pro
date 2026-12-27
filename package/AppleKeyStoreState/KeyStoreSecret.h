// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// 32 random bytes of this macOS installation, made at their first use, which only root can read (native_aks_installation_secret).
// CryptoTokenKit hands an application the wrapped form of its reference keys to store as it likes, and the device key comes from a
// public number: with this value a copied key does not open on another installation. After onepluspad-2pro-macos's InstallationSecret
// (KeyStoreStandIn.cpp, UPSTREAM).
#pragma once
#include "KeyStoreCall.h"
#include <IOKit/IOLocks.h>

namespace pianoaks {
class InstallationSecret {
    IOLock *fLock = nullptr;   // two callers must not make it at the same time
    bool fLoaded = false;
    uint8_t fBytes[kInstallationSecretBytes] = {};
public:
    bool init() { fLock = IOLockAlloc(); return fLock != nullptr; }
    void destroy() {
        if (fLock) { IOLockFree(fLock); fLock = nullptr; }
        wipe(fBytes, sizeof fBytes);
    }
    // False while the volume cannot give or take it: the next call tries again.
    bool copy(uint8_t out[kInstallationSecretBytes]) {
        IOLockLock(fLock);
        fLoaded = fLoaded || native_aks_installation_secret(fBytes);
        const bool ok = fLoaded;
        if (ok) memcpy(out, fBytes, sizeof fBytes);
        IOLockUnlock(fLock);
        return ok;
    }
};
}  // namespace pianoaks
