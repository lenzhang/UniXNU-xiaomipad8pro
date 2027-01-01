// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, NativeKeyStoreEvents contributors. All rights reserved.
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// The software keybag and lock state of each local account, after onepluspad-2pro-macos's UserBagStore and DeviceLock
// (KeyStoreStandIn.cpp, UPSTREAM). Different here:
// - Lock state is kept per account. One account's password never reports another one's session unlocked.
// - The staging bag (handle 1) belongs to the connection that made it. A process that dies between create or load and set_system
//   leaves nothing behind, and two of them do not overwrite each other's.
// - Registering a bag never changes whether an account's keys are available once that is known, so neither a newly created bag nor
//   a load that arrives after the password opens or closes anything.
// Two separate facts per account:
//   open    its keys can be used. An account whose bag was never loaded is open, as every account was before this existed (a
//           session over ssh has no login that would unlock it). Loading its saved bag, logout (unload) and lock_bag close it; only
//           its password opens it again.
//   locked  the screen lock MobileKeyBag reports, with the lock delay. Closed keys and a locked screen are not the same thing: the
//           screen lock leaves the keys of a logged-in account available to its background services.
#pragma once
#include "KeyStoreCall.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <mach/mach_time.h>

namespace pianoaks {
constexpr uint32_t kMinUserUid = 500, kMaxUserUid = 0x7fffffff;
constexpr int32_t kStagingHandle = 1, kSessionHandle = -2, kDeviceHandle = -3, kAnyCallerDeviceHandle = -6;
constexpr uint32_t kLockStateChangedMessage = 0xe3ffd00d, kFirstUnlockMessage = 0xe3ffd00f;   // AppleSEPKeyStore's
constexpr size_t kBagBytes = 24, kBagTagBytes = 8;

inline bool isUser(uint32_t uid) { return uid >= kMinUserUid && uid <= kMaxUserUid; }
// libaks passes handles as sign- or zero-extended 32-bit values.
inline bool bagHandle(uint64_t raw, int32_t &handle) {
    const uint64_t high = raw >> 32;
    handle = (int32_t)(uint32_t)raw;
    return high == 0 || (high == 0xffffffff && handle < 0);
}
// -uid names an account's bag.
inline bool handleUser(int32_t handle, uint32_t &uid) {
    uid = (uint32_t)-(int64_t)handle;
    return handle < 0 && isUser(uid);
}

// The saved bag: "UKB2", version 1, uid (0 until set_system names one), 0, truncated SHA-256 under the device key. It holds no key
// and no password; the tag tells a whole bag of this installation from a truncated or foreign one.
inline void encodeBag(const uint8_t deviceKey[32], uint32_t uid, uint8_t bag[kBagBytes]) {
    memcpy(bag, "UKB2", 4);
    putLe32(bag + 4, 1);
    putLe32(bag + 8, uid);
    putLe32(bag + 12, 0);
    uint8_t digest[32];
    const uint8_t label = 'B';
    Sha256 hash;
    hash.update(deviceKey, 32); hash.update(&label, 1); hash.update(bag, 16); hash.final(digest);
    memcpy(bag + 16, digest, kBagTagBytes);
}
inline bool decodeBag(const uint8_t deviceKey[32], const uint8_t *bag, size_t n, uint32_t &uid) {
    if (n != kBagBytes) return false;
    uint8_t expected[kBagBytes];
    uid = getLe32(bag + 8);
    encodeBag(deviceKey, uid, expected);
    return (uid == 0 || isUser(uid)) && equalBytes(expected, bag, sizeof expected);
}

struct StagingBag { bool active = false, open = false; uint32_t uid = 0; };
struct ScreenState { bool locked, locking, unlockedSinceBoot; };
// The finger's rules are a Mac's: it never opens an account the password has not opened since the start, and after this many fingers
// in a row that are not the account's, only the password does.
constexpr uint8_t kFingerMisses = 5;
constexpr uint32_t kFingerGrantSeconds = 30;   // from the match to loginwindow's own request with the same context

class UserStates {
    struct Node {
        Node *next;
        uint64_t deadline;   // continuous time at which a requested lock takes effect; 0 when none is pending
        uint32_t uid;
        bool registered, open, locked, unlockedSinceBoot, notEmpty;
        uint8_t fingerMisses;
        uint64_t fingerGrant;   // continuous time until which a matched finger may unlock the screen; 0 for none
        uint8_t notEmptySalt[8];   // the password record last found not to be the empty password's
    };
    IOService *fService = nullptr;
    IOLock *fLock = nullptr;
    thread_call_t fExpiry = nullptr;
    Node *fHead = nullptr;
    uint32_t fConsole = 0;   // the account that locked or unlocked last

    Node *find(uint32_t uid) const {
        for (Node *n = fHead; n; n = n->next) if (n->uid == uid) return n;
        return nullptr;
    }
    Node *ensure(uint32_t uid, bool open) {
        if (Node *n = find(uid)) return n;
        Node *n = static_cast<Node *>(IOMallocZero(sizeof(Node)));
        if (!n) return nullptr;
        n->uid = uid;
        n->open = open;
        n->locked = true;
        n->next = fHead;
        fHead = n;
        return n;
    }
    static uint8_t visible(const Node *n) { return n->locked ? 1 : n->deadline ? 2 : 0; }
    // With fLock held: lock delays that have run out take effect. Returns whether one did, and the next one pending.
    bool settle(uint64_t now, uint64_t &next) {
        bool changed = false;
        next = 0;
        for (Node *n = fHead; n; n = n->next) {
            if (n->deadline && now >= n->deadline) { n->locked = true; n->deadline = 0; changed = true; }
            if (n->deadline && (!next || n->deadline < next)) next = n->deadline;
        }
        return changed;
    }
    // With fLock held: the account's keys open and its screen unlocks. Returns whether that shows, and whether it is the first time.
    bool opened(Node *n, bool &first) {
        const bool changed = visible(n) != 0;
        first = !n->unlockedSinceBoot;
        n->open = n->unlockedSinceBoot = true;
        n->locked = false;
        n->deadline = 0;
        fConsole = n->uid;
        return changed;
    }
    void announce(uint32_t message) {
        int32_t handle = kDeviceHandle;
        fService->messageClients(message, &handle, sizeof handle);
    }
    // The delay runs on the continuous clock, which counts sleep. Its timer runs on the absolute clock, which does not, so queries
    // settle it too and the timer sets itself again when it wakes early.
    void arm(uint64_t next) {
        if (!next) return;
        const uint64_t now = mach_continuous_time();
        thread_call_enter1_delayed(fExpiry, nullptr, mach_absolute_time() + (next > now ? next - now : 0));
    }
    static void expire(thread_call_param_t owner, thread_call_param_t) {
        auto *self = static_cast<UserStates *>(owner);
        uint64_t next = 0;
        IOLockLock(self->fLock);
        const bool changed = self->settle(mach_continuous_time(), next);
        IOLockUnlock(self->fLock);
        if (changed) self->announce(kLockStateChangedMessage);
        self->arm(next);
    }

public:
    bool init(IOService *service) {
        fService = service;
        fLock = IOLockAlloc();
        fExpiry = fLock ? thread_call_allocate(expire, this) : nullptr;
        return fExpiry != nullptr;
    }
    void destroy() {
        if (fExpiry) {
            // A running expiry may arm the timer once more: after it no node has a deadline.
            if (fLock) {
                IOLockLock(fLock);
                for (Node *n = fHead; n; n = n->next) n->deadline = 0;
                IOLockUnlock(fLock);
            }
            thread_call_cancel_wait(fExpiry);
            thread_call_cancel_wait(fExpiry);
            thread_call_free(fExpiry);
            fExpiry = nullptr;
        }
        while (Node *n = fHead) { fHead = n->next; IOFree(n, sizeof(Node)); }
        if (fLock) { IOLockFree(fLock); fLock = nullptr; }
    }

    // --- bags ---
    void create(StagingBag &staging) {
        IOLockLock(fLock);
        staging = {true, true, 0};
        IOLockUnlock(fLock);
    }
    void load(StagingBag &staging, uint32_t uid) {
        IOLockLock(fLock);
        staging = {true, false, uid};
        IOLockUnlock(fLock);
    }
    // The account a bag to be saved belongs to: the staging bag's, or a registered account's.
    bool savedUser(const StagingBag &staging, int32_t handle, uint32_t &uid) const {
        IOLockLock(fLock);
        bool ok = false;
        if (handle == kStagingHandle) {
            ok = staging.active;
            uid = staging.uid;
        } else if (handleUser(handle, uid)) {
            const Node *n = find(uid);
            ok = n && n->registered;
        }
        IOLockUnlock(fLock);
        return ok;
    }
    // uid 0 is the system bag, which needs no registration.
    IOReturn registerBag(StagingBag &staging, uint32_t uid) {
        IOReturn rc = kIOReturnSuccess;
        IOLockLock(fLock);
        if (!staging.active || (uid && staging.uid && staging.uid != uid)) {
            rc = kAksError;
        } else if (uid) {
            if (Node *n = ensure(uid, staging.open)) { n->registered = true; staging.uid = uid; }
            else rc = kIOReturnNoMemory;
        }
        IOLockUnlock(fLock);
        return rc;
    }
    IOReturn unload(StagingBag &staging, int32_t handle) {
        uint32_t uid = 0;
        bool ok = false, changed = false;
        IOLockLock(fLock);
        if (handle == kStagingHandle) {
            ok = staging.active;
            staging = {};
        } else if (handleUser(handle, uid)) {
            if (Node *n = find(uid); n && n->registered) {
                changed = visible(n) != 1;
                n->registered = n->open = false;
                n->locked = true;
                n->deadline = n->fingerGrant = 0;
                ok = true;
            }
        }
        IOLockUnlock(fLock);
        if (changed) announce(kLockStateChangedMessage);
        return ok ? kIOReturnSuccess : kAksError;
    }
    IOReturn closeBag(StagingBag &staging, int32_t handle) {
        uint32_t uid = 0;
        IOReturn rc = kAksError;
        IOLockLock(fLock);
        if (handle == kStagingHandle) {
            if (staging.active) { staging.open = false; rc = kIOReturnSuccess; }
        } else if (handleUser(handle, uid)) {
            Node *n = ensure(uid, false);
            if (n) { n->open = false; n->fingerGrant = 0; }
            rc = n ? kIOReturnSuccess : kIOReturnNoMemory;
        }
        IOLockUnlock(fLock);
        return rc;
    }
    bool stagingOpen(const StagingBag &staging, bool &open) const {
        IOLockLock(fLock);
        const bool active = staging.active;
        open = staging.open;
        IOLockUnlock(fLock);
        return active;
    }
    bool open(uint32_t uid) const {
        IOLockLock(fLock);
        const Node *n = find(uid);
        const bool ok = !n || n->open;
        IOLockUnlock(fLock);
        return ok;
    }
    bool registered(uint32_t uid) const {
        IOLockLock(fLock);
        const Node *n = find(uid);
        const bool ok = n && n->registered;
        IOLockUnlock(fLock);
        return ok;
    }

    // The account that locked or unlocked last, 0 before the first unlock.
    uint32_t console() const {
        IOLockLock(fLock);
        const uint32_t uid = fConsole;
        IOLockUnlock(fLock);
        return uid;
    }

    // --- the screen lock ---
    // uid 0: the account at the console, for daemons without a session.
    ScreenState screen(uint32_t uid) {
        uint64_t next = 0;
        ScreenState state{true, false, false};
        IOLockLock(fLock);
        const bool changed = settle(mach_continuous_time(), next);
        if (const Node *n = find(uid ? uid : fConsole)) state = {n->locked, n->deadline != 0, n->unlockedSinceBoot};
        IOLockUnlock(fLock);
        if (changed) announce(kLockStateChangedMessage);
        return state;
    }
    // delay in seconds; kMaxGracePeriod (screen lock off) leaves the state alone. uid 0: the account at the console. An account that
    // was never unlocked is locked already.
    void lock(uint32_t uid, int64_t delay, int64_t never) {
        uint64_t next = 0;
        IOLockLock(fLock);
        const uint64_t now = mach_continuous_time();
        bool changed = settle(now, next);
        if (Node *n = find(uid ? uid : fConsole)) {
            const uint8_t before = visible(n);
            fConsole = n->uid;
            if (delay < never) n->fingerGrant = 0;   // also when the lock comes later: none is given while one is pending
            if (delay == 0) {
                n->locked = true;
                n->deadline = 0;
            } else if (!n->locked && !n->deadline && delay < never) {
                uint64_t interval = 0;
                nanoseconds_to_absolutetime((uint64_t)delay * NSEC_PER_SEC, &interval);
                n->deadline = now + interval;
            }
            changed |= visible(n) != before;
            settle(now, next);
        }
        IOLockUnlock(fLock);
        if (changed) announce(kLockStateChangedMessage);
        arm(next);
    }
    // --- the finger ---
    // Whether a finger may open the account now, and how many misses it has had.
    bool fingerAllowed(uint32_t uid, uint32_t &misses) const {
        IOLockLock(fLock);
        const Node *n = find(uid);
        misses = n ? n->fingerMisses : 0;
        const bool allowed = n && n->unlockedSinceBoot && misses < kFingerMisses;
        IOLockUnlock(fLock);
        return allowed;
    }
    bool unlockedSinceBoot(uint32_t uid) const {
        IOLockLock(fLock);
        const Node *n = find(uid);
        const bool yes = n && n->unlockedSinceBoot;
        IOLockUnlock(fLock);
        return yes;
    }
    // A finger that is not the account's. Returns how many in a row.
    uint32_t fingerMissed(uint32_t uid) {
        IOLockLock(fLock);
        Node *n = ensure(uid, true);
        if (n && n->fingerMisses < kFingerMisses) ++n->fingerMisses;
        const uint32_t misses = n ? n->fingerMisses : kFingerMisses;
        IOLockUnlock(fLock);
        return misses;
    }
    // The account's finger: the misses before it are forgotten, and for SCREEN its screen unlocks, and may be for a moment.
    bool fingerMatched(uint32_t uid, bool screen) {
        uint64_t interval = 0;
        bool changed = false, first = false;
        nanoseconds_to_absolutetime((uint64_t)kFingerGrantSeconds * NSEC_PER_SEC, &interval);
        IOLockLock(fLock);
        Node *n = find(uid);
        const bool allowed = n && n->unlockedSinceBoot && n->fingerMisses < kFingerMisses;
        if (allowed) {
            n->fingerMisses = 0;
            if (screen) {
                changed = opened(n, first);
                n->fingerGrant = mach_continuous_time() + interval;
            }
        }
        IOLockUnlock(fLock);
        if (changed) announce(kLockStateChangedMessage);
        return allowed;
    }
    // The account's password was right, whatever it was asked for.
    void passwordProved(uint32_t uid) {
        IOLockLock(fLock);
        if (Node *n = find(uid)) n->fingerMisses = 0;
        IOLockUnlock(fLock);
    }
    // The account's password was checked: its keys open and its screen unlocks. With FINGER instead: only if a match still allows it,
    // asked under the same lock, so that no lock of the screen comes in between.
    IOReturn unlock(uint32_t uid, bool finger = false) {
        uint64_t next = 0;
        bool changed = false, first = false;
        IOLockLock(fLock);
        const uint64_t now = mach_continuous_time();
        changed = settle(now, next);
        Node *n = finger ? find(uid) : ensure(uid, true);
        const bool allowed = !finger || (n && n->fingerGrant && now < n->fingerGrant);
        if (n && allowed) changed |= opened(n, first);
        IOLockUnlock(fLock);
        if (changed) announce(kLockStateChangedMessage);
        if (first) announce(kFirstUnlockMessage);
        return !allowed ? kIOReturnNotPermitted : n ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    // Without a password: succeeds only while unlocked, and ends a pending lock (the wake within the lock delay).
    bool stayUnlocked(uint32_t uid) {
        uint64_t next = 0;
        bool ok = false;
        IOLockLock(fLock);
        bool changed = settle(mach_continuous_time(), next);
        if (Node *n = find(uid ? uid : fConsole); n && !n->locked) {
            changed |= n->deadline != 0;
            n->deadline = 0;
            ok = true;
        }
        IOLockUnlock(fLock);
        if (changed) announce(kLockStateChangedMessage);
        return ok;
    }
    // Whether this password record is already known not to be the empty password's: loginwindow asks without a password at every
    // wake, and hashing the empty one each time would delay it.
    bool knownNotEmpty(uint32_t uid, const uint8_t salt[8]) const {
        IOLockLock(fLock);
        const Node *n = find(uid);
        const bool known = n && n->notEmpty && equalBytes(n->notEmptySalt, salt, sizeof n->notEmptySalt);
        IOLockUnlock(fLock);
        return known;
    }
    void rememberNotEmpty(uint32_t uid, const uint8_t salt[8]) {
        IOLockLock(fLock);
        if (Node *n = find(uid)) { n->notEmpty = true; memcpy(n->notEmptySalt, salt, sizeof n->notEmptySalt); }
        IOLockUnlock(fLock);
    }
};
}  // namespace pianoaks
