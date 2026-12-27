// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// An account's SecureToken in software (selectors 74..78, 84, 85: libaks's aks_fv_*), adapted from onepluspad-2pro-macos's
// KeyStoreStandIn.cpp (UPSTREAM). OpenDirectory makes, changes and deletes the records; it keeps them in the account's own record and
// this driver keeps none, so an interrupted change leaves the record that was there and deleting an account deletes its token.
//   verifier      a random key-encryption key (KEK) under the account's password
//   access token  a random volume key (VEK) bound to a KEK. Every account that may unlock the volume has a verifier of the same KEK.
// Software provenance: nothing here is a Secure Enclave's. The blobs carry their own magic, no volume is encrypted, a VEK never leaves
// this file, and the ownership calls only a Secure Enclave's LocalPolicy could answer are refused as unsupported.
#pragma once
#include "KeyStoreAcm.h"
#include "KeyStoreDer.h"
#include <sys/random.h>

namespace pianoaks {
// 128 bytes: magic "EFV1" (verifier) or "EFT1" (token), type, flags, version, id (the user's or token's UUID), key id, salt, the wrapped
// key, a tag over all of these under the password's or the KEK's key, and a tag over the whole under the device key: a blob of this
// installation is told from a damaged or foreign one without a password.
constexpr uint32_t kFvToken = 1, kFvVerifier = 2, kFvUnbound = 1u << 27, kFvVersion = 1;
constexpr uint32_t kFvStateOwner = 1u << 12;   // volume owner: LACADMUser.isDeviceOwner; a Mac grants it with an account's SecureToken
constexpr size_t kFvIdAt = 16, kFvKeyIdAt = 32, kFvSaltAt = 48, kFvKeyAt = 64, kFvTagAt = 96, kFvDeviceTagAt = 112, kFvBlobBytes = 128;
constexpr size_t kFvSaltBytes = 16, kFvKeyBytes = 32, kFvTagBytes = 16, kFvReportedSaltBytes = 8;
constexpr size_t kFvParameterBytes = 24;       // sizeof(aks_fv_param_s); AppleSEPKeyStore takes shorter ones
constexpr size_t kFvMaxRequestBytes = 4096;    // libaks's own buffer for these calls
constexpr int64_t kFvIterations = 100000;      // PBKDF2: what OpenDirectory gives the same password's own hash
constexpr uint64_t kFvOpBind = 3, kFvOpGrantOwnership = 16, kFvOpOwnersExist = 17;
constexpr uint64_t kFvConsoleDomain = 1u << 1;   // of aks_fv_verify_user_opts's options

inline Bytes text(const char *s) { return {reinterpret_cast<const uint8_t *>(s), strlen(s)}; }

inline void fvTag(const uint8_t key[32], const char *domain, const uint8_t *blob, size_t n, uint8_t tag[kFvTagBytes]) {
    const Bytes parts[] = {text(domain), {blob, n}};
    Wiped<32> digest;
    hmacSha256(key, parts, 2, digest.bytes);
    memcpy(tag, digest.bytes, kFvTagBytes);
}
inline void fvCrypt(const uint8_t key[32], const uint8_t salt[kFvSaltBytes], const uint8_t *in, uint8_t *out) {
    const Bytes parts[] = {text("FV-XOR"), {salt, kFvSaltBytes}};
    Wiped<32> mask;
    hmacSha256(key, parts, 2, mask.bytes);
    for (size_t i = 0; i < kFvKeyBytes; ++i) out[i] = in[i] ^ mask.bytes[i];
}
inline void fvPasswordKey(const uint8_t device[32], const uint8_t *blob, const Bytes &password, uint8_t key[32]) {
    const Bytes parts[] = {text("FV-SALT"), {blob + kFvIdAt, kUuidBytes}, {blob + kFvSaltAt, kFvSaltBytes}};
    Wiped<32> salt;
    hmacSha256(device, parts, 3, salt.bytes);
    pbkdf2Sha512(password.data, password.length, salt.bytes, sizeof salt.bytes, kFvIterations, key, 32);
}
// kek null: the key of a token no verifier opens yet.
inline void fvTokenKey(const uint8_t device[32], const uint8_t *kek, const uint8_t *blob, uint8_t key[32]) {
    const Bytes parts[] = {text(kek ? "FV-BIND" : "FV-UNBD"), {kek, kek ? kFvKeyBytes : 0}, {blob + kFvIdAt, 2 * kUuidBytes}};
    hmacSha256(device, parts, 3, key);
}

// Whether the blob is one of this installation's, of TYPE (0: either).
inline bool fvGenuine(const uint8_t device[32], const Bytes &blob, uint32_t type) {
    if (blob.length != kFvBlobBytes) return false;
    const uint32_t kind = getLe32(blob.data + 4), flags = getLe32(blob.data + 8);
    const bool verifier = kind == kFvVerifier && !memcmp(blob.data, "EFV1", 4) && !flags;
    const bool token = kind == kFvToken && !memcmp(blob.data, "EFT1", 4) && (!flags || flags == kFvUnbound);
    uint8_t tag[kFvTagBytes];
    if ((!verifier && !token) || (type && kind != type) || getLe32(blob.data + 12) != kFvVersion) return false;
    fvTag(device, "FV-DMAC", blob.data, kFvDeviceTagAt, tag);
    return equalBytes(tag, blob.data + kFvDeviceTagAt, sizeof tag);
}
inline void fvBegin(uint32_t type, uint32_t flags, const uint8_t *id, const uint8_t *keyId, uint8_t blob[kFvBlobBytes]) {
    memcpy(blob, type == kFvVerifier ? "EFV1" : "EFT1", 4);
    putLe32(blob + 4, type);
    putLe32(blob + 8, flags);
    putLe32(blob + 12, kFvVersion);
    memcpy(blob + kFvIdAt, id, kUuidBytes);
    if (keyId) memcpy(blob + kFvKeyIdAt, keyId, kUuidBytes);
    else read_random(blob + kFvKeyIdAt, kUuidBytes);
    read_random(blob + kFvSaltAt, kFvSaltBytes);
}
inline void fvSeal(const uint8_t device[32], const uint8_t key[32], const char *domain, const uint8_t *secret, uint8_t blob[kFvBlobBytes]) {
    fvCrypt(key, blob + kFvSaltAt, secret, blob + kFvKeyAt);
    fvTag(key, domain, blob, kFvTagAt, blob + kFvTagAt);
    fvTag(device, "FV-DMAC", blob, kFvDeviceTagAt, blob + kFvDeviceTagAt);
}
inline void fvMakeVerifier(const uint8_t device[32], const uint8_t *user, const Bytes &password, const uint8_t kek[32], uint8_t blob[kFvBlobBytes]) {
    Wiped<32> key;
    fvBegin(kFvVerifier, 0, user, nullptr, blob);
    fvPasswordKey(device, blob, password, key.bytes);
    fvSeal(device, key.bytes, "FV-VTAG", kek, blob);
}
inline void fvMakeToken(const uint8_t device[32], const uint8_t *id, const uint8_t *keyId, const uint8_t *kek, const uint8_t vek[32],
                        uint8_t blob[kFvBlobBytes]) {
    Wiped<32> key;
    fvBegin(kFvToken, kek ? 0 : kFvUnbound, id, keyId, blob);
    fvTokenKey(device, kek, blob, key.bytes);
    fvSeal(device, key.bytes, kek ? "FV-BTAG" : "FV-UTAG", vek, blob);
}
// The KEK, for the right password only.
inline IOReturn fvOpenVerifier(const uint8_t device[32], const Bytes &blob, const Bytes &password, uint8_t kek[32]) {
    if (!fvGenuine(device, blob, kFvVerifier)) return kAksError;
    Wiped<32> key;
    uint8_t tag[kFvTagBytes];
    fvPasswordKey(device, blob.data, password, key.bytes);
    fvTag(key.bytes, "FV-VTAG", blob.data, kFvTagAt, tag);
    if (!equalBytes(tag, blob.data + kFvTagAt, sizeof tag)) return kAksAuthError;
    fvCrypt(key.bytes, blob.data + kFvSaltAt, blob.data + kFvKeyAt, kek);
    return kIOReturnSuccess;
}
// Whether KEK opens the token (null: whether it is still unbound), and its VEK when asked for.
inline IOReturn fvOpenToken(const uint8_t device[32], const Bytes &blob, const uint8_t *kek, uint8_t *vek) {
    if (!fvGenuine(device, blob, kFvToken)) return kAksError;
    const IOReturn refused = kek ? kAksAuthError : kAksError;
    if (getLe32(blob.data + 8) != (kek ? 0 : kFvUnbound)) return refused;
    Wiped<32> key;
    uint8_t tag[kFvTagBytes];
    fvTokenKey(device, kek, blob.data, key.bytes);
    fvTag(key.bytes, kek ? "FV-BTAG" : "FV-UTAG", blob.data, kFvTagAt, tag);
    if (!equalBytes(tag, blob.data + kFvTagAt, sizeof tag)) return refused;
    if (vek) fvCrypt(key.bytes, blob.data + kFvSaltAt, blob.data + kFvKeyAt, vek);
    return kIOReturnSuccess;
}

// A request: SEQUENCE { parameters, OCTET STRING... } of COUNT items in the caller's memory, and the device key.
struct FvRequest {
    Secret der;
    Bytes item[5];
    DeviceKey device;
    IOReturn read(uint64_t address, uint64_t length, size_t count) {
        const IOReturn rc = der.read(address, length, kFvMaxRequestBytes);
        if (rc != kIOReturnSuccess) return rc;
        if (!derOctetSequence(der.bytes(), der.length(), item, count) || item[0].length > kFvParameterBytes) return kIOReturnBadArgument;
        return device.ok ? kIOReturnSuccess : kAksError;
    }
};
inline bool isPassword(const Bytes &b) { return b.length <= kMaxSecretBytes; }
inline bool isUuid(const Bytes &b) { return b.length == kUuidBytes; }
inline IOReturn fvWriteBlob(IOExternalMethodArguments *args, const uint8_t blob[kFvBlobBytes]) {
    uint8_t der[kFvBlobBytes + 8];
    DerWriter w{der, sizeof der};
    w.put(0x30); w.len(derSize(kFvBlobBytes)); w.item(0x04, blob, kFvBlobBytes);
    return writeOutput(args, der, w.n);
}

// 78 aks_fv_get_size: scalar in: type; struct in: { parameters }; scalar out: the size.
inline IOReturn fvGetSize(IOExternalMethodArguments *args) {
    if (args->scalarInputCount != 1 || args->scalarOutputCount != 1 || !args->scalarOutput) return kIOReturnBadArgument;
    Secret der;
    Bytes parameters;
    const IOReturn rc = der.read(args, kFvMaxRequestBytes);
    if (rc != kIOReturnSuccess) return rc;
    const uint64_t type = args->scalarInput[0];
    if (!derOctetSequence(der.bytes(), der.length(), &parameters, 1) || parameters.length > kFvParameterBytes ||
        (type != kFvToken && type != kFvVerifier)) return kIOReturnBadArgument;
    args->scalarOutput[0] = kFvBlobBytes;
    return kIOReturnSuccess;
}
// 76 aks_fv_new_kek: scalars in: options, address, length of { parameters, password, user UUID }; struct out: { verifier }.
inline IOReturn fvNewVerifier(IOExternalMethodArguments *args) {
    if (args->scalarInputCount != 3 || args->scalarOutputCount != 0 || args->scalarInput[0] >> 32) return kIOReturnBadArgument;
    FvRequest request;
    const IOReturn rc = request.read(args->scalarInput[1], args->scalarInput[2], 3);
    if (rc != kIOReturnSuccess) return rc;
    if (!isPassword(request.item[1]) || !isUuid(request.item[2])) return kIOReturnBadArgument;
    Wiped<kFvKeyBytes> kek;
    uint8_t blob[kFvBlobBytes];
    read_random(kek.bytes, kFvKeyBytes);
    fvMakeVerifier(request.device.bytes, request.item[2].data, request.item[1], kek.bytes, blob);
    return fvWriteBlob(args, blob);
}
// 74 aks_fv_new_vek: scalars in: address, length of { parameters, password, verifier or nothing, token UUID }; struct out: { token }.
// The volume key itself is not returned: no volume here is encrypted with one, and OpenDirectory does not ask for it.
inline IOReturn fvNewToken(IOExternalMethodArguments *args) {
    if (args->scalarInputCount != 2 || args->scalarOutputCount != 0) return kIOReturnBadArgument;
    FvRequest request;
    IOReturn rc = request.read(args->scalarInput[0], args->scalarInput[1], 4);
    if (rc != kIOReturnSuccess) return rc;
    const bool bound = request.item[2].length != 0;
    if (!isPassword(request.item[1]) || !isUuid(request.item[3]) || (!bound && request.item[1].length)) return kIOReturnBadArgument;
    Wiped<kFvKeyBytes> kek, vek;
    uint8_t blob[kFvBlobBytes];
    if (bound) rc = fvOpenVerifier(request.device.bytes, request.item[2], request.item[1], kek.bytes);
    if (rc != kIOReturnSuccess) return rc;
    read_random(vek.bytes, kFvKeyBytes);
    fvMakeToken(request.device.bytes, request.item[3].data, nullptr, bound ? kek.bytes : nullptr, vek.bytes, blob);
    return fvWriteBlob(args, blob);
}
// 77 aks_fv_rewrap_verifier: scalars in: address, length of { parameters, password, verifier, user UUID, new password }; struct out:
// { verifier } of the same KEK: a changed password, or another account that may have the token.
inline IOReturn fvRewrap(IOExternalMethodArguments *args) {
    if (args->scalarInputCount != 2 || args->scalarOutputCount != 0) return kIOReturnBadArgument;
    FvRequest request;
    IOReturn rc = request.read(args->scalarInput[0], args->scalarInput[1], 5);
    if (rc != kIOReturnSuccess) return rc;
    if (!isPassword(request.item[1]) || !isUuid(request.item[3]) || !isPassword(request.item[4])) return kIOReturnBadArgument;
    Wiped<kFvKeyBytes> kek;
    uint8_t blob[kFvBlobBytes];
    rc = fvOpenVerifier(request.device.bytes, request.item[2], request.item[1], kek.bytes);
    if (rc != kIOReturnSuccess) return rc;
    fvMakeVerifier(request.device.bytes, request.item[3].data, request.item[4], kek.bytes, blob);
    return fvWriteBlob(args, blob);
}
// 75 aks_fv_verify_user_opts: scalars in: address, length of { parameters, password, verifier, token, ACM context or nothing }, options;
// struct out: an empty SEQUENCE. The context gets its credentials only after the password opened both.
inline IOReturn fvVerify(IOExternalMethodArguments *args, bool consoleDomain) {
    static const uint8_t reply[] = {0x30, 0x00};
    if (args->scalarInputCount != 3 || args->scalarOutputCount != 0 || args->scalarInput[2] >> 32) return kIOReturnBadArgument;
    if ((args->scalarInput[2] & kFvConsoleDomain) && !consoleDomain) return kIOReturnNotPermitted;
    FvRequest request;
    IOReturn rc = request.read(args->scalarInput[0], args->scalarInput[1], 5);
    if (rc != kIOReturnSuccess) return rc;
    const Bytes &context = request.item[4];
    if (!isPassword(request.item[1]) || (context.length && context.length != kAcmHandleBytes)) return kIOReturnBadArgument;
    if (outputRoom(args) < sizeof reply) return kIOReturnNoSpace;
    Wiped<kFvKeyBytes> kek;
    rc = fvOpenVerifier(request.device.bytes, request.item[2], request.item[1], kek.bytes);
    if (rc == kIOReturnSuccess) rc = fvOpenToken(request.device.bytes, request.item[3], kek.bytes, nullptr);
    if (rc == kIOReturnSuccess && context.length)
        rc = acmAddVerified(context.data, request.item[2].data + kFvIdAt, request.item[3].data + kFvIdAt, request.item[0]);
    return rc == kIOReturnSuccess ? writeOutput(args, reply, sizeof reply) : rc;
}
// 84 aks_fv_set_protection: scalars in: operation, flags, address, length. Operation 3 (aks_fv_bind_access_token) takes { parameters,
// password, verifier, unbound token } and gives { token } bound to the verifier's KEK. 16 and 17 (grant ownership, owners exist) ask a
// Secure Enclave's LocalPolicy. The others are FileVault's own.
inline IOReturn fvSetProtection(IOExternalMethodArguments *args) {
    const uint64_t operation = args->scalarInputCount ? args->scalarInput[0] : 0;
    if (operation == kFvOpGrantOwnership || operation == kFvOpOwnersExist) return kAksUnsupported;
    if (operation != kFvOpBind) return kAksError;
    if (args->scalarInputCount != 4 || args->scalarOutputCount != 0 || args->scalarInput[1]) return kIOReturnBadArgument;
    FvRequest request;
    IOReturn rc = request.read(args->scalarInput[2], args->scalarInput[3], 4);
    if (rc != kIOReturnSuccess) return rc;
    if (!isPassword(request.item[1])) return kIOReturnBadArgument;
    const Bytes &unbound = request.item[3];
    Wiped<kFvKeyBytes> kek, vek;
    uint8_t blob[kFvBlobBytes];
    rc = fvOpenVerifier(request.device.bytes, request.item[2], request.item[1], kek.bytes);
    if (rc == kIOReturnSuccess) rc = fvOpenToken(request.device.bytes, unbound, nullptr, vek.bytes);
    if (rc != kIOReturnSuccess) return rc;
    fvMakeToken(request.device.bytes, unbound.data + kFvIdAt, unbound.data + kFvKeyIdAt, kek.bytes, vek.bytes, blob);
    return fvWriteBlob(args, blob);
}
// 85 aks_fv_get_blob_state: struct in: { parameters, blob }; struct out: a DER dictionary. No password: nothing secret is in it.
inline IOReturn fvBlobState(IOExternalMethodArguments *args) {
    if (args->scalarInputCount != 0 || args->scalarOutputCount != 0) return kIOReturnBadArgument;
    Secret der;
    Bytes item[2];
    const IOReturn rc = der.read(args, kFvMaxRequestBytes);
    if (rc != kIOReturnSuccess) return rc;
    if (!derOctetSequence(der.bytes(), der.length(), item, 2) || item[0].length > kFvParameterBytes) return kIOReturnBadArgument;
    const DeviceKey device;
    if (!device.ok || !fvGenuine(device.bytes, item[1], 0)) return kAksError;
    const uint8_t *blob = item[1].data;
    const uint32_t type = getLe32(blob + 4);
    const DerEntry entries[] = {
        {"kt", type}, {"kid", 0, {blob + kFvKeyIdAt, kUuidBytes}}, {"id", 0, {blob + kFvIdAt, kUuidBytes}},
        {"f", getLe32(blob + 8) | (type == kFvVerifier ? kFvStateOwner : 0)}, {"kv", getLe32(blob + 12)},
        {"sr", 0, {blob + kFvSaltAt, kFvReportedSaltBytes}},
        {"sfa", 0}, {"sfao", 0}, {"mua", 0}, {"sb", 0}, {"sbo", 0}, {"vgsg", 0}};   // no attempt is counted, no limit or delay is kept
    uint8_t state[256];
    const size_t n = encodeSet(entries, sizeof entries / sizeof entries[0], state, sizeof state);
    return n ? writeOutput(args, state, n) : kIOReturnNoSpace;
}
}  // namespace pianoaks
