// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, NativeKeyStoreEvents contributors. All rights reserved.
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// A software AppleKeyStore for a machine without a Secure Enclave: a notification service (the public IOKit matching class used by
// MKBEventsRegister) and a user client that gives the unchanged libaks/MobileKeyBag each account's software keybag, a screen lock
// that only the account's password opens, and key wrapping. Keys are wrapped in software, keyed from the platform identity, so the
// keychain works and its items survive a restart. Nothing protects that identity: this offers no hardware data protection and must
// not be taken for secure storage. An account's SecureToken (74..78, 84, 85; KeyStoreFileVault.h) and its reference keys (43;
// KeyStoreRefKey.h) are made of software keys too. No volume is encrypted with a SecureToken, and attestation stays unsupported.
//
// UniXNU-piano (package/AppleKeyStoreState/UPSTREAM): the service exists only with piano-aks=1 (native_aks_state_enabled; no
// service at all otherwise), is named AppleKeyStore so libaks's first lookup (IOService:/IOResources/AppleKeyStore) finds it.
// Every selector not below returns kAksError, the code libaks returns by itself when it has no connection. The bag, lock and
// configuration calls are adapted from onepluspad-2pro-macos's KeyStoreStandIn.cpp (UPSTREAM), whose argument layouts they use.
//
// Error codes are part of the contract. Apple's published Security sources (securityd/SecKeybagSupport.c ks_crypt, SecItemDb.c)
// take kAksError from unwrap as "can't be decrypted on this device, ever" and delete the keychain item, and kIOReturnNotPermitted as
// "keychain is locked". So kAksError answers unwrap only for a blob whose tag does not verify; a closed bag, a caller that may not
// use it and a missing identity answer something else.
//
// Who may ask follows the entitlements AppleSEPKeyStore checks (kClientPolicy): opening the service and reading states needs none.
//
// Answers (selectors and layouts read from the unchanged target's libaks/MobileKeyBag, see docs/touch-nt36532e.md; the set that is
// enough for the system daemons on iOS 16.7 was established on hardware by github.com/dipa-studio/ios-sweet, whose notes document it):
//   0                                          open handshake (libaks closes the connection when it fails)
//   26, 27, 101                                aks_assert_hold / aks_assert_drop / aks_assert_consume: succeed, no outputs
//   55, 102                                    succeed, no outputs, as in onepluspad-2pro-macos; 55 unloads session bags, and there are none
//   150      aks_get_dsme_key                      no inputs; struct out: the key of content-encrypted system assets. There is none here:
//            kIOReturnNotPrivileged, what a Mac tells a caller without com.apple.keystore.dsme_access. Success without bytes made
//            mobileassetd decrypt with an empty key and crash (W-575). Without room for an output (a probe) it succeeds.
//   2, 6     aks_create_bag, aks_load_bag          scalar out: handle 1, this connection's staging bag; 6 takes the saved bag
//   3        aks_save_bag                          scalar in: bag; struct out: the saved bag (KeyStoreUsers.h)
//   5        aks_set_system                        scalars in: staging bag, uid: registers it as that account's (-uid)
//   4, 13    aks_unload_bag, aks_lock_bag          scalar in: bag: the account's keys close
//   12       aks_unlock_bag                        succeeds only for a bag that is open; the password comes with 9
//   8, 32    aks_lock_device, at once              scalar in: bag: the screen locks after the lock delay, or now
//   9        aks_unlock_device                     scalars in: bag, address and length of the password, whether it is a context: one in
//            which a finger of the account has just matched (KeyStoreFinger.h)
//   15       aks_change_secret                     scalars in: bag, -, -, old and new password (address, length), ...; scalar out 0
//   14       aks_get_system                        scalar out: the system bag 0 (keybagd then needs no systembag.kb), or -uid
//   7        aks_get_lock_state                    scalar out: bit 0 = locked, bit 2 = unlocked since boot
//   17, 35, 142  aks_get_(extended_)device_state   struct out: DER SET{ SEQUENCE{ UTF8String key, INTEGER value } ... }
//            keys ss sls sb sfa sgs sas sgpe srcd sms bh; ss = 4 once unlocked since boot, sls 0 unlocked, 1 locked, 2 locking.
//   10       aks_wrap_key                          scalars in: bag, class; scalar out: class; struct in: key; struct out: blob
//   11       aks_unwrap_key                        scalars in: bag, class; struct in: blob; struct out: key
//   23       aks_get_bag_uuid                      scalar in: bag; struct out: 16 bytes derived from the identity
//   42       aks_verify_password                   scalars in: bag, whether the memento is asked, address and length of the packed
//            { password, ACM context or nothing }, whether the password is itself an ACM context that holds it (KeyStoreVerify.h)
//   43       aks_ref_key_*                         scalar in: bag; struct in and out: DER: a reference key (KeyStoreRefKey.h)
//   40       aks_generation                        scalars in: bag, operation; scalar out: generation 0
//   160      aks_enable_cache_flow                 succeeds, no outputs
//   74..78, 85, 84 op 3    aks_fv_*              an account's SecureToken (KeyStoreFileVault.h); 84 ops 16, 17: unsupported
//   84 op 0x1a aks_fv_sidp_status               struct out: DER SEQUENCE{ OCTET STRING(21 zero bytes) }, the unprovisioned SIDP
//            status the SEP returns; Setup Assistant's init gate treats every rc but 0/0xe00002e6 as bad security state. The
//            other fv ops of the multiplexer (0x1c, 7/8/0xc/0xd the FileVault stash path) stay refused.
//   31       aks_get_configuration                 scalar in: bag; struct out: DER SET{ SEQUENCE{ "gp", INTEGER 0 } }
//            (UniXNU-piano). MobileKeyBag builds the GracePeriod dictionary from it; the Lock Screen settings extension
//            force-unwraps that value and traps without it. Without a saved lock delay only the grace period is described, as 0
//            ("require the password immediately"): the value loginwindow, sysadminctl and MKBScreenLockEnabled already act on when
//            the configuration is missing, and no config flags, so loginwindow keeps its own migration decision. A saved delay
//            comes with "cf" 1 (kMKBConfigFlagGracePeriodSet): without it loginwindow resets the delay from the screen saver
//            preferences. No other key: no unlock-attempt limit or backoff (this service counts no attempts), no escrow periods, no
//            keybag user/group identity, no passcode generation.
//   30       aks_set_configuration                 scalars in: bag, address and length of a DER SET{ "gp", ["p"] }: saves the
//            account's lock delay (KeyStoreConfig.h) for its password, for loginwindow's com.apple.keystore.config.set, or for a
//            program of the system that sends a credential-manager context ("acmh") instead.
#include "KeyStoreBoard.h"
#include "KeyStoreCall.h"
#include "KeyStoreConfig.h"
#include "KeyStoreCrypto.h"
#include "KeyStoreDer.h"
#include "KeyStoreFileVault.h"
#include "KeyStoreFinger.h"
#include "KeyStorePassword.h"
#include "KeyStoreRefKey.h"
#include "KeyStoreUsers.h"
#include "KeyStoreVerify.h"
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSBoolean.h>
#include <sys/codesign.h>
#include <sys/kauth.h>
#include <sys/proc.h>
using namespace pianoaks;

namespace {
constexpr uint32_t kSelCreateBag = 2, kSelSaveBag = 3, kSelUnloadBag = 4, kSelSetSystem = 5, kSelLoadBag = 6;
constexpr uint32_t kSelLockDevice = 8, kSelUnlockDevice = 9, kSelUnlockBag = 12, kSelLockBag = 13, kSelChangeSecret = 15;
constexpr uint32_t kSelLockDeviceNow = 32, kSelSetConfiguration = 30, kSelInternalState = 142;
constexpr uint32_t kSelLockState = 7, kSelGetSystem = 14, kSelDeviceState = 17, kSelExtendedDeviceState = 35;
constexpr uint32_t kSelWrapKey = 10, kSelUnwrapKey = 11, kSelBagUuid = 23, kSelGeneration = 40, kSelRefKey = 43, kSelCacheFlow = 160;
constexpr uint32_t kSelVerifyPassword = 42;
constexpr uint32_t kSelUnloadSessionBags = 55, kSelSystemCapability = 150;
constexpr uint32_t kSelConfiguration = 31;                             // aks_get_configuration
constexpr int64_t kGracePeriodImmediate = 0;                           // seconds; kMaxGracePeriod would be "screen lock off"
constexpr int64_t kConfigFlagGracePeriodSet = 1;
constexpr uint32_t kSelFvNewToken = 74, kSelFvVerify = 75, kSelFvNewVerifier = 76, kSelFvRewrap = 77, kSelFvGetSize = 78;
constexpr uint32_t kSelFvBlobState = 85, kSelFvMultiplexer = 84;       // 84 is dispatched by scalarIn[0] = fv op
constexpr uint64_t kFvOpSidpStatus = 0x1a;                             // aks_fv_sidp_status
// DER SEQUENCE(0x17){ OCTET STRING(0x15) } of 21 zero bytes: an unprovisioned SIDP status (provisioned=0, initialized=0).
constexpr uint8_t kFvSidpStatusReply[25] = {0x30, 0x17, 0x04, 0x15};   // the remaining 21 bytes are zero-initialized
constexpr size_t kTagBytes = 8, kMaxKeyBytes = 256;
constexpr size_t kMaxChangeBytes = 2048;        // a configuration change: the lock delay and a password
constexpr uint64_t kLockedState = 1, kUnlockedSinceBoot = 4;
constexpr int64_t kLockingState = 2;            // MobileKeyBag's "locking": a lock requested, its delay running
constexpr uint32_t kStateFlags = 4;
constexpr uint64_t kSystemHandle = 0;

// Entitlements as com.apple.driver.AppleSEPKeyStore's clients hold them (the table and its holders: onepluspad-2pro-macos; secd's
// is also in Apple's published securityd/entitlements.plist).
constexpr uint32_t kCapKeys = 1, kCapBags = 2, kCapDevice = 4, kCapConfig = 8, kCapInfo = 16;
constexpr uint32_t kCapFileVault = 32, kCapConsoleDomain = 64, kCapRefKeys = 128, kCapVerify = 256;
struct ClientRule { const char *entitlement, *also; bool administrator; uint32_t caps; };
constexpr ClientRule kClientPolicy[] = {
    {"com.apple.keystore.access-keychain-keys", nullptr, false, kCapKeys | kCapRefKeys},   // secd, securityd_system, coreauthd, ctkd
    {"com.apple.keystore.sik.access", nullptr, false, kCapRefKeys},             // ctkd, identityservicesd, akd
    {"com.apple.keystore.domain.select", "com.apple.keystore.config.set.user_uuid", true, kCapBags},   // applekeystored
    {"com.apple.keystore.device", nullptr, false, kCapDevice},                  // loginwindow, applekeystored
    {"com.apple.keystore.device.verify", nullptr, false, kCapVerify},           // the password dialogs, each with the one above
    {"com.apple.keystore.config.set", nullptr, false, kCapConfig},              // loginwindow
    {"com.apple.keystore.info", nullptr, false, kCapInfo},
    // opendirectoryd, storagekitd, authd, coreauthd, keybagd, applekeystored, syspolicyd, and coreautha, which draws the password
    // dialogs as the user: AppleSEPKeyStore asks for the entitlement alone.
    {"com.apple.keystore.filevault", nullptr, false, kCapFileVault},
    {"com.apple.keystore.domain.select", nullptr, true, kCapConsoleDomain},     // opendirectoryd, applekeystored
};
uint32_t clientCaps(task_t task, void *security) {
    const auto entitled = [task](const char *name) {
        OSObject *value = task ? IOUserClient::copyClientEntitlement(task, name) : nullptr;
        const bool yes = value == kOSBooleanTrue;
        if (value) value->release();
        return yes;
    };
    uint32_t caps = 0;
    for (const ClientRule &rule : kClientPolicy)
        if (entitled(rule.entitlement) && (!rule.also || entitled(rule.also)) &&
            (!rule.administrator || IOUserClient::clientHasPrivilege(security, kIOClientPrivilegeAdministrator) == kIOReturnSuccess))
            caps |= rule.caps;
    return caps;
}

bool callerIsPlatformBinary() {
    const proc_t process = current_proc();
    return process && csproc_get_platform_binary(process);
}

// The record of an account's password, wiped when done.
struct PasswordRecord : ShadowHash {
    bool found;
    explicit PasswordRecord(uint32_t uid) : ShadowHash{} { found = isUser(uid) && native_aks_password_record(uid, this); }
    ~PasswordRecord() { wipe(static_cast<ShadowHash *>(this), sizeof(ShadowHash)); }
    bool matches(const uint8_t *password, size_t length) const { return found && passwordMatches(password, length, *this); }
};

void wrapTag(const uint8_t key[32], const uint8_t *plain, size_t n, uint8_t tag[kTagBytes]) {
    uint8_t digest[32];
    const uint8_t label = 'T';
    Sha256 hash;
    hash.update(key, 32); hash.update(&label, 1); hash.update(plain, n); hash.final(digest);
    for (size_t i = 0; i < kTagBytes; ++i) tag[i] = digest[i];
    wipe(digest, sizeof digest);
}
void wrapStream(const uint8_t key[32], const uint8_t tag[kTagBytes], const uint8_t *in, uint8_t *out, size_t n) {
    const uint8_t label = 'S';
    for (size_t at = 0; at < n; at += 32) {
        uint8_t counter[4] = {(uint8_t)(at >> 5), (uint8_t)(at >> 13), (uint8_t)(at >> 21), (uint8_t)(at >> 29)};
        uint8_t digest[32];
        Sha256 hash;
        hash.update(key, 32); hash.update(&label, 1); hash.update(tag, kTagBytes); hash.update(counter, 4);
        hash.final(digest);
        for (size_t i = 0; i < 32 && at + i < n; ++i) out[at + i] = in[at + i] ^ digest[i];
        wipe(digest, sizeof digest);
    }
}
// The blob format (tag, then the key under a stream keyed by the tag) and its key are fixed: every keychain item already saved
// depends on them, and so does going back to an earlier image. It names no account, so who may use it is decided by the bag.
IOReturn wrapKey(IOExternalMethodArguments *args) {
    size_t n = args->structureInputSize;
    if (args->scalarInputCount != 2 || !args->scalarOutput || args->scalarOutputCount != 1 || !args->structureInput ||
        !n || n > kMaxKeyBytes) return kIOReturnBadArgument;
    uint8_t blob[kTagBytes + kMaxKeyBytes];
    const DeviceKey key;
    if (!key.ok) return kIOReturnNotReady;
    wrapTag(key.bytes, (const uint8_t *)args->structureInput, n, blob);
    wrapStream(key.bytes, blob, (const uint8_t *)args->structureInput, blob + kTagBytes, n);
    IOReturn rc = writeOutput(args, blob, kTagBytes + n);
    if (rc == kIOReturnSuccess) args->scalarOutput[0] = args->scalarInput[1];
    return rc;
}
IOReturn unwrapKey(IOExternalMethodArguments *args) {
    size_t n = args->structureInputSize;
    if (args->scalarInputCount != 2 || args->scalarOutputCount != 0 || !args->structureInput ||
        n <= kTagBytes || n > kTagBytes + kMaxKeyBytes) return kIOReturnBadArgument;
    uint8_t plain[kMaxKeyBytes], tag[kTagBytes];
    const DeviceKey key;
    if (!key.ok) return kIOReturnNotReady;
    const uint8_t *blob = (const uint8_t *)args->structureInput;
    n -= kTagBytes;
    wrapStream(key.bytes, blob, blob + kTagBytes, plain, n);
    wrapTag(key.bytes, plain, n, tag);
    IOReturn rc = equalBytes(tag, blob, kTagBytes) ? writeOutput(args, plain, n) : kAksError;
    wipe(plain, sizeof plain);
    return rc;
}
bool keybagUuid(uint8_t uuid[kUuidBytes]) {
    uint8_t digest[32];
    const DeviceKey key;
    if (!key.ok) return false;
    const uint8_t label = 'U';
    Sha256 hash;
    hash.update(key.bytes, 32); hash.update(&label, 1); hash.final(digest);
    memcpy(uuid, digest, kUuidBytes);
    return true;
}
IOReturn bagUuid(IOExternalMethodArguments *args) {
    uint8_t uuid[kUuidBytes];
    if (!keybagUuid(uuid)) return kAksError;
    args->scalarOutputCount = 0;
    return writeOutput(args, uuid, sizeof uuid);
}
size_t encodeState(uint8_t *out, size_t capacity, int64_t flags, int64_t lock, int64_t bag) {
    const DerEntry entries[] = {{"ss", flags}, {"sls", lock}, {"sb", 0}, {"sfa", 0}, {"sgs", 0},
                                {"sas", 0}, {"sgpe", 0}, {"srcd", 0}, {"sms", 0}, {"bh", bag}};
    return encodeSet(entries, sizeof entries / sizeof entries[0], out, capacity);
}
// aks_get_configuration's reply (header): the grace period, and the flag that it was set when it was.
size_t encodeConfiguration(uint8_t *out, size_t capacity, bool saved, int64_t gracePeriod) {
    const DerEntry entries[] = {{"cf", kConfigFlagGracePeriodSet}, {"gp", saved ? gracePeriod : kGracePeriodImmediate}};
    return saved ? encodeSet(entries, 2, out, capacity) : encodeSet(entries + 1, 1, out, capacity);
}
}  // namespace

class AppleKeyStoreUserClient final : public IOUserClient {
    OSDeclareDefaultStructors(AppleKeyStoreUserClient)
    UserStates *fUsers = nullptr;
    IOLock *fConfigLock = nullptr;
    InstallationSecret *fSecret = nullptr;
    StagingBag fStaging;
    uint32_t fCaps = 0, fUid = 0;

    bool may(uint32_t cap) const { return (fCaps & cap) != 0; }

    // Whose keys a bag has, 0 for the system's, and whether they can be used now. 0, -2 and -3 are the calling account's own bag, or the
    // system's for a daemon, whose keys are always available. -6 is the device bag, which AppleSEPKeyStore gives every holder of the
    // keychain entitlement.
    IOReturn keyOwner(uint64_t raw, uint32_t &uid) const {
        int32_t handle = 0;
        uid = 0;
        if (!bagHandle(raw, handle)) return kIOReturnNotPermitted;
        if (handle == kAnyCallerDeviceHandle) return may(kCapKeys) ? kIOReturnSuccess : kIOReturnNotPermitted;
        if (handle == 0 || handle == kSessionHandle || handle == kDeviceHandle) {
            if (!isUser(fUid)) return kIOReturnSuccess;
            uid = fUid;
        } else if (!handleUser(handle, uid) || uid != fUid) {
            return kIOReturnNotPermitted;
        }
        return fUsers->open(uid) ? kIOReturnSuccess : kIOReturnNotPermitted;
    }
    IOReturn refKey(IOExternalMethodArguments *args) const {
        if (!may(kCapRefKeys)) return kIOReturnNotPermitted;
        if (args->scalarInputCount != 1 || args->scalarOutputCount != 0) return kIOReturnBadArgument;
        RefOwner owner{0, fSecret};
        const IOReturn rc = keyOwner(args->scalarInput[0], owner.uid);
        return rc == kIOReturnSuccess ? refKeyCall(args, owner) : rc;
    }

    // The account a lock, unlock or change names: -3 the session's, -uid that one. uid 0 for -3 without a session.
    static bool deviceUser(uint64_t raw, uint32_t &uid) {
        int32_t handle = 0;
        if (!bagHandle(raw, handle)) return false;
        if (handle != kDeviceHandle) return handleUser(handle, uid);
        if (!native_aks_session_user(&uid) || !isUser(uid)) uid = 0;
        return true;
    }

    struct BagState { int64_t flags, lock, bag; };
    IOReturn bagState(uint64_t raw, BagState &state) const {
        state = {kStateFlags, 0, 0};
        int32_t handle = 0;
        uint32_t uid = 0;
        const bool valid = bagHandle(raw, handle);
        const bool named = valid && handleUser(handle, uid);
        if (valid && handle == kStagingHandle && may(kCapBags)) {
            bool open = false;
            if (!fUsers->stagingOpen(fStaging, open)) return kAksError;
            state = {kStateFlags, open ? 0 : 1, kStagingHandle};
        } else if (named && may(kCapBags)) {
            // applekeystored: not found makes it load or create the account's bag.
            if (!fUsers->registered(uid)) return kAksNotFound;
            state = {kStateFlags, fUsers->open(uid) ? 0 : 1, handle};
        } else if (valid && isUser(fUid) && (handle == 0 || handle == kSessionHandle)) {
            state = {kStateFlags, fUsers->open(fUid) ? 0 : 1, handle ? -(int64_t)fUid : 0};
        } else if (named || (valid && (handle == kAnyCallerDeviceHandle || (handle == kDeviceHandle && isUser(fUid))))) {
            const ScreenState screen = fUsers->screen(named ? uid : handle == kDeviceHandle ? fUid : 0);
            state = {screen.unlockedSinceBoot ? kStateFlags : 0, screen.locked ? 1 : screen.locking ? kLockingState : 0, 0};
        }
        return kIOReturnSuccess;
    }

    IOReturn lockDevice(IOExternalMethodArguments *args, bool now) {
        if (!may(kCapDevice)) return kIOReturnNotPermitted;
        if (args->scalarInputCount != 1 || args->scalarOutputCount != 0) return kIOReturnBadArgument;
        uint32_t uid = 0;
        if (!deviceUser(args->scalarInput[0], uid)) return kAksError;
        int64_t delay = 0;
        if (!now) readGracePeriod(uid ? uid : fUsers->console(), delay);
        fUsers->lock(uid, delay, kMaxGracePeriod);
        return kIOReturnSuccess;
    }
    IOReturn unlockWithFinger(uint32_t uid, IOExternalMethodArguments *args) {
        Secret context;
        if (context.read(args->scalarInput[1], args->scalarInput[2], kAcmHandleBytes) != kIOReturnSuccess ||
            context.length() != kAcmHandleBytes || !acmHasCredential(context.bytes(), kAcmBiometryMatched))
            return kIOReturnNotPermitted;
        return fUsers->unlock(uid, true);
    }
    IOReturn unlockDevice(IOExternalMethodArguments *args) {
        if (!may(kCapDevice)) return kIOReturnNotPermitted;
        const uint32_t count = args->scalarInputCount;
        if ((count != 3 && count != 4) || args->scalarOutputCount != 0) return kIOReturnBadArgument;
        uint32_t uid = 0;
        if (!deviceUser(args->scalarInput[0], uid)) return kAksError;
        // A context instead of a password: only one in which a finger of this account has just matched (piano_aks_finger_matched). A
        // password in a context stays refused, as before.
        if (count == 4 && args->scalarInput[3]) return unlockWithFinger(uid ? uid : fUsers->console(), args);
        Secret password;
        const IOReturn rc = password.read(args->scalarInput[1], args->scalarInput[2], kMaxSecretBytes);
        if (rc != kIOReturnSuccess) return rc;
        // Without a password the call asks whether the lock delay still runs. A locked account opens then only if its password is
        // the empty one, which is a password like any other.
        if (!password.length() && fUsers->stayUnlocked(uid)) return kIOReturnSuccess;
        const PasswordRecord record(uid);
        if (!password.length() && record.found && fUsers->knownNotEmpty(uid, record.salt)) return kIOReturnNotPermitted;
        if (record.matches(password.bytes(), password.length())) {
            fUsers->passwordProved(uid);
            return fUsers->unlock(uid);
        }
        if (!password.length() && record.found) fUsers->rememberNotEmpty(uid, record.salt);
        else IOLog("AppleKeyStoreState: unlock refused: %s\n", record.found ? "the password does not match" : "no usable password record");
        return kIOReturnNotPermitted;
    }
    // Whether a password is an account's; nothing is unlocked. Anyone may ask about their own account, a process that may verify
    // (kCapVerify) or unlock (kCapDevice) about any. The password dialogs send a context that holds the password, and want the
    // credential in another. Wrong guesses are not counted: the Secure Enclave does that on a Mac, and each costs the record's PBKDF2
    // here.
    IOReturn verifyPassword(IOExternalMethodArguments *args) const {
        const uint32_t count = args->scalarInputCount;
        if ((count != 4 && count != 5) || args->scalarOutputCount != 0) return kIOReturnBadArgument;
        uint32_t uid = 0;
        if (!deviceUser(args->scalarInput[0], uid)) return kAksNotFound;
        if (!may(kCapVerify | kCapDevice) && (!uid || uid != fUid)) return kIOReturnNotPermitted;
        if (args->scalarInput[1]) return kAksNotFound;   // no memento of an earlier password is kept
        VerifyRequest request;
        const IOReturn rc = request.read(args->scalarInput[2], args->scalarInput[3], count == 5 && args->scalarInput[4]);
        if (rc != kIOReturnSuccess) return rc;
        const PasswordRecord record(uid);
        if (!record.found) return kAksNotFound;
        if (!record.matches(request.password.data, request.password.length)) return kAksAuthError;
        fUsers->passwordProved(uid);
        if (!request.context.length) return kIOReturnSuccess;
        uint8_t uuid[kUuidBytes];
        return keybagUuid(uuid) ? AcmService().addPassphrase(request.context.data, uuid) : kAksError;
    }
    // bag, generation, flags, old and new password, KEK, further secret, [options]. OpenDirectory holds the only record, written before
    // or after this call, so whoever knows either password is entitled and nothing is stored here.
    IOReturn changeSecret(IOExternalMethodArguments *args) {
        if (!may(kCapDevice)) return kIOReturnNotPermitted;
        if ((args->scalarInputCount != 11 && args->scalarInputCount != 12) || args->scalarOutputCount != 1 || !args->scalarOutput)
            return kIOReturnBadArgument;
        uint32_t uid = 0;
        if (!deviceUser(args->scalarInput[0], uid)) return kAksError;
        Secret before, after;
        IOReturn rc = before.read(args->scalarInput[3], args->scalarInput[4], kMaxSecretBytes);
        if (rc == kIOReturnSuccess) rc = after.read(args->scalarInput[5], args->scalarInput[6], kMaxSecretBytes);
        if (rc != kIOReturnSuccess) return rc;
        const PasswordRecord record(uid);
        if (!record.matches(after.bytes(), after.length()) && !record.matches(before.bytes(), before.length())) {
            IOLog("AppleKeyStoreState: password change refused: %s\n", record.found ? "neither password matches" : "no usable password record");
            return kIOReturnNotPermitted;
        }
        args->scalarOutput[0] = 0;
        return kIOReturnSuccess;
    }

    // The account whose configuration a bag names. False for another account's, 0 for the system's.
    bool configUser(uint64_t raw, uint32_t &uid) const {
        int32_t handle = 0;
        if (!bagHandle(raw, handle)) return false;
        const bool named = handleUser(handle, uid);
        if (isUser(fUid)) {
            if (named && uid != fUid) return false;
            uid = fUid;
        } else if (!named && (!native_aks_session_user(&uid) || !isUser(uid))) {
            uid = fUsers->console();
        }
        return true;
    }
    IOReturn getConfiguration(IOExternalMethodArguments *args) const {
        // libaks sends the bag and an out-of-line 0x8000-byte buffer. A bag that is not the caller's gets the default.
        if (args->scalarInputCount > 1 || args->scalarOutputCount != 0) return kIOReturnBadArgument;
        uint32_t uid = 0;
        int64_t delay = 0;
        const bool saved = configUser(args->scalarInputCount ? args->scalarInput[0] : 0, uid) && uid && readGracePeriod(uid, delay);
        uint8_t der[32];
        const size_t n = encodeConfiguration(der, sizeof der, saved, delay);
        return n ? writeOutput(args, der, n) : kIOReturnNoSpace;
    }
    IOReturn setConfiguration(IOExternalMethodArguments *args) {
        if (args->scalarInputCount != 3 || args->scalarOutputCount != 0 || !args->scalarInput[2]) return kIOReturnBadArgument;
        uint32_t uid = 0;
        if (!configUser(args->scalarInput[0], uid) || !uid) return kIOReturnNotPermitted;
        Secret der;
        const IOReturn rc = der.read(args->scalarInput[1], args->scalarInput[2], kMaxChangeBytes);
        if (rc != kIOReturnSuccess) return rc;
        ConfigChange change;
        if (!parseConfigChange(der.bytes(), der.length(), change) || !change.hasGracePeriod || change.gracePeriod < 0 ||
            change.gracePeriod > kMaxGracePeriod) return kIOReturnBadArgument;
        // A key this service does not keep must not look saved.
        if (change.hasOther) return kIOReturnUnsupported;
        // A credential-manager context cannot be checked here (unlockDevice). It is taken only from a program of the system (the Lock
        // Screen settings, sysadminctl), which is trusted to have asked for the password.
        if (change.password ? !PasswordRecord(uid).matches(change.password, change.passwordLength)
                            : !may(kCapConfig) && !(change.hasContext && callerIsPlatformBinary())) return kIOReturnNotPermitted;
        IOLockLock(fConfigLock);
        const bool saved = saveGracePeriod(uid, change.gracePeriod);
        IOLockUnlock(fConfigLock);
        return saved ? kIOReturnSuccess : kIOReturnIOError;
    }

    // The software keybags: applekeystored only.
    IOReturn bagCall(uint32_t selector, IOExternalMethodArguments *args) {
        if (!may(kCapBags)) return kIOReturnNotPermitted;
        const bool makes = selector == kSelCreateBag || selector == kSelLoadBag;
        if (makes ? args->scalarOutputCount != 1 || !args->scalarOutput : args->scalarOutputCount != 0 || !args->scalarInputCount)
            return kIOReturnBadArgument;
        int32_t handle = 0;
        if (!makes && !bagHandle(args->scalarInput[0], handle)) return kAksError;
        switch (selector) {
        case kSelCreateBag:
            fUsers->create(fStaging);
            args->scalarOutput[0] = kStagingHandle;
            return kIOReturnSuccess;
        case kSelLoadBag: {
            const DeviceKey key;
            uint32_t uid = 0;
            if (!key.ok) return kIOReturnNotReady;
            if (!args->structureInput || !decodeBag(key.bytes, (const uint8_t *)args->structureInput, args->structureInputSize, uid))
                return kAksError;
            fUsers->load(fStaging, uid);
            args->scalarOutput[0] = kStagingHandle;
            return kIOReturnSuccess;
        }
        case kSelSaveBag: {
            const DeviceKey key;
            uint32_t uid = 0;
            uint8_t bag[kBagBytes];
            if (!key.ok) return kIOReturnNotReady;
            if (!fUsers->savedUser(fStaging, handle, uid)) return kAksError;
            encodeBag(key.bytes, uid, bag);
            return writeOutput(args, bag, sizeof bag);
        }
        case kSelSetSystem: {
            // The target is a uid, 0 the system's, -3 the caller's own.
            int32_t target = 0;
            if (args->scalarInputCount < 2) return kIOReturnBadArgument;
            if (handle != kStagingHandle || !bagHandle(args->scalarInput[1], target)) return kAksError;
            const uint32_t uid = target == kDeviceHandle ? fUid : (uint32_t)target;
            if (uid && !isUser(uid) && target != kDeviceHandle) return kAksError;
            return fUsers->registerBag(fStaging, isUser(uid) ? uid : 0);
        }
        case kSelUnloadBag: return fUsers->unload(fStaging, handle);
        case kSelLockBag: return fUsers->closeBag(fStaging, handle);
        default: {   // kSelUnlockBag. No layout for its password is known; the account's bag opens with the device (9).
            uint32_t uid = 0;
            bool open = false;
            if (handle == kStagingHandle ? !fUsers->stagingOpen(fStaging, open) : !handleUser(handle, uid)) return kAksError;
            return (uid ? fUsers->open(uid) : open) ? kIOReturnSuccess : kIOReturnNotPermitted;
        }
        }
    }

    IOReturn getSystem(IOExternalMethodArguments *args) const {
        if (args->scalarOutputCount < 1 || !args->scalarOutput) return kIOReturnBadArgument;
        int64_t bag = kSystemHandle;
        int32_t request = 0;
        if (args->scalarInputCount && bagHandle(args->scalarInput[0], request) && request) {
            const uint32_t uid = request == kDeviceHandle ? fUid : request > 0 ? (uint32_t)request : 0;
            if (isUser(uid) && may(kCapBags)) {
                if (!fUsers->registered(uid)) return kAksNotFound;
                bag = -(int64_t)uid;
            } else if (isUser(uid) && uid == fUid && may(kCapKeys)) {
                bag = -(int64_t)uid;
            }
        }
        args->scalarOutput[0] = (uint64_t)bag;
        args->scalarOutputCount = 1;
        return kIOReturnSuccess;
    }

    IOReturn fileVaultCall(uint32_t selector, IOExternalMethodArguments *args) const {
        if (!may(kCapFileVault)) return kIOReturnNotPermitted;
        switch (selector) {
        case kSelFvNewToken: return fvNewToken(args);
        case kSelFvVerify: return fvVerify(args, may(kCapConsoleDomain));
        case kSelFvNewVerifier: return fvNewVerifier(args);
        case kSelFvRewrap: return fvRewrap(args);
        case kSelFvGetSize: return fvGetSize(args);
        case kSelFvBlobState: return fvBlobState(args);
        default: return fvSetProtection(args);
        }
    }

    IOReturn call(uint32_t selector, IOExternalMethodArguments *args) {
        if (args->scalarInputCount && !args->scalarInput) return kIOReturnBadArgument;
        switch (selector) {
        // Handshake right after IOServiceOpen (a failure makes libaks drop the connection and reopen on every call), and the
        // assertion calls that need no answer.
        case 0: case 26: case 27: case kSelUnloadSessionBags: case 101: case 102: case kSelCacheFlow:
            args->scalarOutputCount = 0;
            return kIOReturnSuccess;
        case kSelSystemCapability: {
            if (args->scalarInputCount || args->structureInputSize || args->structureInputDescriptor) return kIOReturnBadArgument;
            const bool wantsKey = args->structureOutputDescriptor || args->structureOutputSize;
            args->scalarOutputCount = 0;
            args->structureOutputSize = 0;
            args->structureOutputDescriptorSize = 0;
            return wantsKey ? kIOReturnNotPrivileged : kIOReturnSuccess;
        }
        case kSelCreateBag: case kSelSaveBag: case kSelUnloadBag: case kSelSetSystem: case kSelLoadBag: case kSelUnlockBag: case kSelLockBag:
            return bagCall(selector, args);
        case kSelLockDevice: return lockDevice(args, false);
        case kSelLockDeviceNow: return lockDevice(args, true);
        case kSelUnlockDevice: return unlockDevice(args);
        case kSelChangeSecret: return changeSecret(args);
        case kSelVerifyPassword: return verifyPassword(args);
        case kSelGetSystem: return getSystem(args);
        case kSelLockState: {
            BagState state;
            if (args->scalarInputCount != 1 || args->scalarOutputCount != 1 || !args->scalarOutput) return kIOReturnBadArgument;
            if (bagState(args->scalarInput[0], state) != kIOReturnSuccess) return kAksError;
            args->scalarOutput[0] = (state.lock == 1 ? kLockedState : 0) | (state.flags ? kUnlockedSinceBoot : 0);
            return kIOReturnSuccess;
        }
        case kSelInternalState:
            if (!may(kCapInfo)) return kIOReturnNotPermitted;
            [[fallthrough]];
        case kSelDeviceState: case kSelExtendedDeviceState: {
            if (args->scalarInputCount > 1 || args->scalarOutputCount != 0) return kIOReturnBadArgument;
            BagState state{kStateFlags, 0, 0};
            const IOReturn rc = args->scalarInputCount ? bagState(args->scalarInput[0], state) : kIOReturnSuccess;
            if (rc != kIOReturnSuccess) return rc;
            uint8_t der[160];
            const size_t n = encodeState(der, sizeof der, state.flags, state.lock, state.bag);
            return n ? writeOutput(args, der, n) : kIOReturnNoSpace;
        }
        case kSelConfiguration: return getConfiguration(args);
        case kSelSetConfiguration: return setConfiguration(args);
        case kSelWrapKey: case kSelUnwrapKey: {
            if (args->scalarInputCount != 2) return kIOReturnBadArgument;
            uint32_t uid = 0;
            const IOReturn rc = may(kCapKeys) ? keyOwner(args->scalarInput[0], uid) : kIOReturnNotPermitted;
            return rc != kIOReturnSuccess ? rc : selector == kSelWrapKey ? wrapKey(args) : unwrapKey(args);
        }
        case kSelRefKey: return refKey(args);
        case kSelBagUuid: return bagUuid(args);
        case kSelGeneration:
            if (args->scalarInputCount != 2 || !args->scalarOutput || args->scalarOutputCount != 1) return kIOReturnBadArgument;
            args->scalarOutput[0] = 0;
            return kIOReturnSuccess;
        case kSelFvMultiplexer:
            // The SIDP status read of Setup Assistant's aks_fv_sidp_status needs no entitlement (the caller pre-zeroes its out
            // slots, so a short output buffer decodes the same).
            if (args->scalarInputCount && args->scalarInput[0] == kFvOpSidpStatus) {
                writeOutput(args, kFvSidpStatusReply, sizeof kFvSidpStatusReply);
                return kIOReturnSuccess;
            }
            [[fallthrough]];
        case kSelFvNewToken: case kSelFvVerify: case kSelFvNewVerifier: case kSelFvRewrap: case kSelFvGetSize: case kSelFvBlobState:
            return fileVaultCall(selector, args);
        default: return kAksError;   // unanswered selectors get libaks's own no-connection code (header)
        }
    }

public:
    void configure(UserStates *users, IOLock *configLock, InstallationSecret *secret, uint32_t caps, uint32_t uid) {
        fUsers = users;
        fSecret = secret;
        fConfigLock = configLock;
        fCaps = caps;
        fUid = uid;
    }
    IOReturn clientClose() override { terminate(); return kIOReturnSuccess; }
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *,
                            OSObject *, void *) override {
        const IOReturn rc = args ? call(selector, args) : kAksError;
        native_aks_call(selector, (int32_t)rc);
        return rc;
    }
};
OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient)

static UserStates *gAksUsers = nullptr;   // of the running service, for PianoFingerprint below

class AppleKeyStore final : public IOService {
    OSDeclareDefaultStructors(AppleKeyStore)
    UserStates fUsers;
    InstallationSecret fSecret;
    IOLock *fConfigLock = nullptr;

    void destroy() {
        if (gAksUsers == &fUsers) gAksUsers = nullptr;
        fUsers.destroy();
        fSecret.destroy();
        if (fConfigLock) { IOLockFree(fConfigLock); fConfigLock = nullptr; }
    }
    IOReturn open(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out) {
        if (out) *out = nullptr;
        if (!native_aks_state_enabled() || !out) { native_keyevents_open_refused(); return kIOReturnNotReady; }   // kept: start refuses first
        AppleKeyStoreUserClient *client = new AppleKeyStoreUserClient;
        if (!client) return kIOReturnNoMemory;
        client->configure(&fUsers, fConfigLock, &fSecret, clientCaps(task, security), (uint32_t)kauth_getuid());
        if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
            client->release(); return kIOReturnError;
        }
        if (!client->start(this)) { client->detach(this); client->release(); return kIOReturnError; }
        native_aks_opened();
        *out = client;
        return kIOReturnSuccess;
    }
public:
    // libaks opens the service by its path, which finds this object before start().
    bool init(OSDictionary *dictionary = nullptr) override {
        if (!IOService::init(dictionary)) return false;
        fConfigLock = IOLockAlloc();
        if (fConfigLock && fSecret.init() && fUsers.init(this)) return true;
        destroy();
        return false;
    }
    void free() override { destroy(); IOService::free(); }
    bool start(IOService *provider) override {
        // UniXNU-piano: no service without piano-aks=1, and the default name (the class's, AppleKeyStore) libaks looks up by path.
        if (!native_aks_state_enabled()) return false;
        if (!IOService::start(provider)) return false;
        if (!setProperty("NativeKeyStoreEvents", true) ||
            !setProperty("KeyOperationsAvailable", true) ||
            !setProperty("SoftwareSecureToken", true)) {   // read by piano-securetoken: this kernel makes them, in software
            IOService::stop(provider);
            return false;
        }
        gAksUsers = &fUsers;
        registerService();
        return true;
    }
    IOReturn newUserClient(task_t t, void *s, UInt32 type, OSDictionary *p, IOUserClient **out) override {
        return open(t, s, type, p, out);
    }
    IOReturn newUserClient(task_t t, void *s, UInt32 type, IOUserClient **out) override {
        return open(t, s, type, nullptr, out);
    }
};
OSDefineMetaClassAndStructors(AppleKeyStore, IOService)

// For PianoFingerprint, which has the sensor's answer. KeyStoreFinger.h says what each does.
extern "C" uint32_t piano_aks_finger_state(uint32_t uid) {
    uint32_t misses = 0;
    if (!gAksUsers || !isUser(uid)) return PIANO_AKS_FINGER_NEEDS_PASSWORD;
    const bool allowed = gAksUsers->fingerAllowed(uid, misses);
    return (gAksUsers->unlockedSinceBoot(uid) ? 0 : PIANO_AKS_FINGER_NEEDS_PASSWORD) |
           (!allowed && misses >= kFingerMisses ? PIANO_AKS_FINGER_LOCKED_OUT : 0) | misses;
}
extern "C" uint32_t piano_aks_finger_missed(uint32_t uid) {
    if (gAksUsers && isUser(uid)) gAksUsers->fingerMissed(uid);
    return piano_aks_finger_state(uid);
}
extern "C" IOReturn piano_aks_finger_matched(uint32_t uid, bool screen, const uint8_t context[16]) {
    if (!gAksUsers || !isUser(uid) || !context) return kIOReturnBadArgument;
    return acmHasCredential(context, kAcmBiometryMatched) && gAksUsers->fingerMatched(uid, screen) ? kIOReturnSuccess : kIOReturnNotPermitted;
}
