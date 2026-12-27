// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Reference keys in software (selector 43, libaks's aks_ref_key_*): the keys CryptoTokenKit and identityservicesd use by reference,
// adapted from onepluspad-2pro-macos's KeyStoreStandIn.cpp (UPSTREAM). The kernel's own corecrypto makes and uses them.
// The caller keeps the key as a wrapped blob and this driver keeps none, so deleting it means the caller drops its blob: "odel" only
// answers that the blob is a key it may delete.
//   blob  SET { "rk": SET { "bc" class, "kid", "kt" type, "kv" 1, "pd" the wrapped key, "pub", ["rko" options] }, ["ed" external data] }
//   pd    nonce, public and private key under a stream, HMAC-SHA256 over the owner and every field above
// Software provenance: no key here is a Secure Enclave's and none can be attested. Every attestation call, the attested key type and
// the anonymous-attestation option are refused, and so is a key whose access control asks for a check at each use (passcode, biometrics,
// application password): only a Secure Enclave would make it.
#pragma once
#include "KeyStoreDer.h"
#include "KeyStoreSecret.h"
#include <corecrypto/cc.h>
#include <sys/random.h>
extern "C" {
#include <corecrypto/ccrng.h>   // it has no extern "C" of its own: ccrng() must keep its C name for the collection link
}

// com.apple.kec.corecrypto's exported functions that no SDK header declares.
extern "C" {
struct ccec_cp;
struct cckem_info;
struct cckem_full_ctx { const struct cckem_info *info; };
struct cckem_pub_ctx { const struct cckem_info *info; };
const struct ccec_cp *ccec_cp_256(void);
const struct ccec_cp *ccec_cp_384(void);
int ccec_compact_generate_key(const struct ccec_cp *cp, struct ccrng_state *rng, void *key);
void ccec_x963_export(int full, uint8_t *out, void *key);
int ccec_x963_import_priv(const struct ccec_cp *cp, size_t n, const uint8_t *in, void *key);
int ccec_x963_import_pub(const struct ccec_cp *cp, size_t n, const uint8_t *in, void *key);
int ccec_compact_import_pub(const struct ccec_cp *cp, size_t n, const uint8_t *in, void *key);
int ccec_sign(void *key, size_t digestLength, const uint8_t *digest, size_t *n, uint8_t *signature, struct ccrng_state *rng);
int ccecdh_compute_shared_secret(void *key, void *peer, size_t *n, uint8_t *out, struct ccrng_state *rng);
const struct cckem_info *cckem_kyber768(void);
const struct cckem_info *cckem_kyber1024(void);
const struct cckem_info *cckem_mlkem768(void);
const struct cckem_info *cckem_mlkem1024(void);
size_t cckem_sizeof_full_ctx(const struct cckem_info *info);
size_t cckem_sizeof_pub_ctx(const struct cckem_info *info);
size_t cckem_pubkey_nbytes_info(const struct cckem_info *info);
size_t cckem_privkey_nbytes_info(const struct cckem_info *info);
size_t cckem_encapsulated_key_nbytes_info(const struct cckem_info *info);
size_t cckem_shared_key_nbytes_info(const struct cckem_info *info);
void cckem_full_ctx_init(struct cckem_full_ctx *ctx, const struct cckem_info *info);
void cckem_pub_ctx_init(struct cckem_pub_ctx *ctx, const struct cckem_info *info);
struct cckem_pub_ctx *cckem_public_ctx(struct cckem_full_ctx *ctx);
int cckem_generate_key(struct cckem_full_ctx *ctx, struct ccrng_state *rng);
int cckem_export_pubkey(const struct cckem_pub_ctx *ctx, size_t *n, uint8_t *out);
int cckem_export_privkey(const struct cckem_full_ctx *ctx, size_t *n, uint8_t *out);
int cckem_import_pubkey(const struct cckem_info *info, size_t n, const uint8_t *in, struct cckem_pub_ctx *ctx);
int cckem_import_privkey(const struct cckem_info *info, size_t n, const uint8_t *in, struct cckem_full_ctx *ctx);
int cckem_encapsulate(const struct cckem_pub_ctx *ctx, size_t sealedLength, uint8_t *sealed, size_t n, uint8_t *secret, struct ccrng_state *rng);
int cckem_decapsulate(const struct cckem_full_ctx *ctx, size_t sealedLength, const uint8_t *sealed, size_t n, uint8_t *secret);
}

namespace pianoaks {
// Bounds of a request and of the parts libaks sends (donor's): ML-KEM-1024's keys and 4096 bytes of external data fit.
constexpr size_t kRefMaxRequestBytes = 16384, kRefMaxExternalBytes = 4096, kRefMaxDigestBytes = 128;
constexpr size_t kRefMaxPublicBytes = 1568, kRefMaxKeyBytes = 4736;   // ML-KEM-1024: public, and public with private
constexpr size_t kRefMaxSharedBytes = 48, kRefMaxSignatureBytes = 104;   // P-384: the x coordinate, and SEQUENCE of two 49-byte INTEGERs
constexpr size_t kRefEcContextBytes = 256;                            // ccec_full_ctx for P-384 is 208
constexpr size_t kRefIdBytes = 16, kRefNonceBytes = 16, kRefTagBytes = 32;
constexpr int64_t kRefVersion = 1, kRefAnonymousAttestation = 0x40;   // the latter an "rko" bit of TKLocalSEPRefKey's
constexpr uint32_t kRefClassMask = 0x1f, kRefClassWku = 20;           // WKU keys need com.apple.keystore.class.wku

// aks_key_type as CryptoTokenKit names it. 4 and 5 are P-256, 7 and 8 P-384 (the second of each exports its public key compact), 9 and
// 10 Kyber, 13 and 14 ML-KEM. 6 is the attested kind, 11 and 12 are not in use.
struct RefKind {
    const struct ccec_cp *curve = nullptr;
    const struct cckem_info *kem = nullptr;
    size_t publicBytes = 0, privateBytes = 0, sharedBytes = 0;
    size_t bytes() const { return publicBytes + privateBytes; }
};
inline bool refKind(int64_t type, RefKind &kind) {
    switch (type) {
    case 4: case 5: kind = {ccec_cp_256(), nullptr, 65, 32, 32}; return true;
    case 7: case 8: kind = {ccec_cp_384(), nullptr, 97, 48, 48}; return true;
    case 9: kind.kem = cckem_kyber768(); break;
    case 10: kind.kem = cckem_kyber1024(); break;
    case 13: kind.kem = cckem_mlkem768(); break;
    case 14: kind.kem = cckem_mlkem1024(); break;
    default: return false;
    }
    kind.publicBytes = cckem_pubkey_nbytes_info(kind.kem);
    kind.privateBytes = cckem_privkey_nbytes_info(kind.kem);
    kind.sharedBytes = cckem_shared_key_nbytes_info(kind.kem);
    return kind.publicBytes <= kRefMaxPublicBytes && kind.bytes() <= kRefMaxKeyBytes && kind.sharedBytes <= kRefMaxSharedBytes;
}
inline IOReturn refClass(int64_t keyClass) {
    const uint32_t c = (uint32_t)keyClass & kRefClassMask;
    return !c ? kIOReturnBadArgument : c == kRefClassWku ? kIOReturnNotPermitted : kIOReturnSuccess;
}

// Whose key: an account's, or the system's with uid 0, of this installation.
struct RefOwner { uint32_t uid; InstallationSecret *secret; };
struct RefKey {   // allocated: too large for the kernel's stack
    int64_t type, keyClass, options;
    bool hasOptions;
    uint8_t id[kRefIdBytes];
    Bytes external;                  // "ed" as sent, header included
    uint8_t bytes[kRefMaxKeyBytes];  // public, then private
};

// The class key of an account's bag (donor's userClassKey, userBagUuid).
inline void refBagKey(const uint8_t device[32], uint32_t uid, uint32_t keyClass, uint8_t key[32]) {
    uint8_t digest[32], user[4], number[4];
    putLe32(user, uid);
    putLe32(number, keyClass);
    Sha256 uuid, hash;
    uuid.update(device, 32); uuid.update("V", 1); uuid.update(user, 4); uuid.final(digest);
    hash.update(device, 32); hash.update("K", 1); hash.update(user, 4); hash.update(digest, 16); hash.update(number, 4); hash.final(key);
}
struct RefWrapKeys { Wiped<32> stream, tag; };
// kIOReturnNotReady without the installation's secret or the identity: the blob may well open later.
inline IOReturn refWrapKeys(const RefOwner &owner, int64_t keyClass, const uint8_t nonce[kRefNonceBytes], RefWrapKeys &keys) {
    Wiped<kInstallationSecretBytes> secret;
    Wiped<32> bag, base;
    const DeviceKey device;
    if (!device.ok || !owner.secret->copy(secret.bytes)) return kIOReturnNotReady;
    if (owner.uid) refBagKey(device.bytes, owner.uid, (uint32_t)keyClass & kRefClassMask, bag.bytes);
    const Bytes bagKey{owner.uid ? bag.bytes : device.bytes, 32};
    hmacSha256(secret.bytes, &bagKey, 1, base.bytes);
    uint8_t scope[12];
    putLe32(scope, owner.uid);
    putLe64(scope + 4, (uint64_t)keyClass);
    Bytes parts[] = {{(const uint8_t *)"AKS-RK-ENC-v1", 13}, {scope, sizeof scope}, {nonce, kRefNonceBytes}};
    hmacSha256(base.bytes, parts, 3, keys.stream.bytes);
    parts[0].data = (const uint8_t *)"AKS-RK-MAC-v1";
    hmacSha256(base.bytes, parts, 3, keys.tag.bytes);
    return kIOReturnSuccess;
}
inline void refCrypt(const RefWrapKeys &keys, const uint8_t nonce[kRefNonceBytes], const uint8_t *in, uint8_t *out, size_t n) {
    Wiped<32> block;
    for (size_t at = 0; at < n; at += 32) {
        uint8_t counter[4];
        putLe32(counter, (uint32_t)(at / 32));
        Sha256 hash;
        hash.update(keys.stream.bytes, 32); hash.update(nonce, kRefNonceBytes); hash.update(counter, 4); hash.final(block.bytes);
        for (size_t i = 0; i < 32 && at + i < n; ++i) out[at + i] = in[at + i] ^ block.bytes[i];
    }
}
inline void refTag(const RefWrapKeys &keys, uint32_t uid, const RefKey &key, const Bytes &publicKey, const Bytes &wrapped, uint8_t tag[kRefTagBytes]) {
    uint8_t head[29] = {'R', 'K', '1', 0}, publicLength[4], externalLength[4];
    putLe32(head + 4, uid);
    putLe64(head + 8, (uint64_t)key.keyClass);
    putLe32(head + 16, (uint32_t)key.type);
    head[20] = key.hasOptions;
    putLe64(head + 21, (uint64_t)key.options);
    putLe32(publicLength, (uint32_t)publicKey.length);
    putLe32(externalLength, (uint32_t)key.external.length);
    const Bytes parts[] = {{head, sizeof head}, {key.id, kRefIdBytes}, {publicLength, 4}, publicKey, {externalLength, 4}, key.external, wrapped};
    hmacSha256(keys.tag.bytes, parts, 7, tag);
}

// Writes the key as a blob.
inline IOReturn refWriteKey(IOExternalMethodArguments *args, const RefOwner &owner, const RefKind &kind, const RefKey &key) {
    Secret wrapped, inner, outer;
    IOReturn rc = wrapped.allocate(kRefNonceBytes + kind.bytes() + kRefTagBytes);
    if (rc == kIOReturnSuccess) rc = inner.allocate(kRefMaxRequestBytes);
    if (rc == kIOReturnSuccess) rc = outer.allocate(kRefMaxRequestBytes);
    if (rc != kIOReturnSuccess) return rc;
    uint8_t *nonce = wrapped.bytes(), *body = nonce + kRefNonceBytes;
    RefWrapKeys keys;
    read_random(nonce, kRefNonceBytes);
    rc = refWrapKeys(owner, key.keyClass, nonce, keys);
    if (rc != kIOReturnSuccess) return rc;
    const Bytes publicKey{key.bytes, kind.publicBytes};
    refCrypt(keys, nonce, key.bytes, body, kind.bytes());
    refTag(keys, owner.uid, key, publicKey, {body, kind.bytes()}, body + kind.bytes());
    const DerField fields[] = {
        {"bc", 0x02, key.keyClass, {}}, {"kid", 0x04, 0, {key.id, kRefIdBytes}}, {"kt", 0x02, key.type, {}}, {"kv", 0x02, kRefVersion, {}},
        {"pd", 0x04, 0, {wrapped.bytes(), wrapped.length()}}, {"pub", 0x04, 0, publicKey}, {"rko", 0x02, key.options, {}}};
    const size_t innerLength = encodeSortedSet(fields, key.hasOptions ? 7 : 6, inner.bytes(), inner.length());
    const DerField top[] = {{"rk", 0, 0, {inner.bytes(), innerLength}}, {"ed", 0, 0, key.external}};
    const size_t n = innerLength ? encodeSortedSet(top, key.external.length ? 2 : 1, outer.bytes(), outer.length()) : 0;
    return n ? writeOutput(args, outer.bytes(), n) : kAksError;
}
// Opens a blob: kAksError only for one that is not this owner's or is damaged.
inline IOReturn refReadKey(const RefOwner &owner, const Bytes &blob, RefKind &kind, RefKey &key) {
    // Exactly { "rk", ["ed"] }: another name (libaks would take an access control from "ad") must not pass unseen.
    Bytes dictionary;
    DerItem item;
    size_t at = 0;
    while (derNext(blob, at, item)) {
        if (item.is("rk") && !dictionary.data && item.tag == 0x31) dictionary = item.whole;
        else if (item.is("ed") && !key.external.data && item.whole.length <= kRefMaxExternalBytes) key.external = item.whole;
        else return kIOReturnBadArgument;
    }
    if (at != blob.length || !dictionary.data) return kIOReturnBadArgument;
    int64_t version = 0;
    Bytes id, publicKey, wrapped;
    const struct { const char *name; int64_t *integer; Bytes *octets; } fields[] = {
        {"bc", &key.keyClass, nullptr}, {"kid", nullptr, &id}, {"kt", &key.type, nullptr}, {"kv", &version, nullptr},
        {"pd", nullptr, &wrapped}, {"pub", nullptr, &publicKey}, {"rko", &key.options, nullptr}};
    uint32_t seen = 0;
    at = 0;
    while (derNext(dictionary, at, item)) {
        uint32_t i = 0;
        while (i < 7 && !item.is(fields[i].name)) ++i;
        if (i == 7 || (seen & 1u << i)) return kAksError;
        seen |= 1u << i;
        if (fields[i].octets ? item.tag != 0x04 : item.tag != 0x02 || !derInteger(item.content, *fields[i].integer)) return kAksError;
        if (fields[i].octets) *fields[i].octets = item.content;
    }
    if (at != dictionary.length || (seen & 0x3f) != 0x3f || version != kRefVersion) return kAksError;
    key.hasOptions = (seen & 0x40) != 0;
    if (!refKind(key.type, kind) || (key.options & kRefAnonymousAttestation)) return kAksUnsupported;
    if (refClass(key.keyClass) != kIOReturnSuccess || id.length != kRefIdBytes || publicKey.length != kind.publicBytes ||
        wrapped.length != kRefNonceBytes + kind.bytes() + kRefTagBytes) return kAksError;
    memcpy(key.id, id.data, kRefIdBytes);
    RefWrapKeys keys;
    const IOReturn rc = refWrapKeys(owner, key.keyClass, wrapped.data, keys);
    if (rc != kIOReturnSuccess) return rc;
    const uint8_t *body = wrapped.data + kRefNonceBytes;
    uint8_t tag[kRefTagBytes];
    refTag(keys, owner.uid, key, publicKey, {body, kind.bytes()}, tag);
    if (!equalBytes(tag, body + kind.bytes(), sizeof tag)) return kAksError;
    refCrypt(keys, wrapped.data, body, key.bytes, kind.bytes());
    return kIOReturnSuccess;
}

// A key's external data is a dictionary in which CryptoTokenKit keeps its SecAccessControl: { "acl": { operation: true or constraint } }.
// False for an access control that asks for more than use.
inline bool refUnconstrained(const Bytes &external) {
    DerItem acl, item;
    bool found = false;
    if (!derFind(external, "acl", found, acl)) return false;
    size_t at = 0;
    if (!found) return true;
    while (derNext(acl.whole, at, item)) {
        const bool operation = item.key.data[0] == 'o' || item.is("dacl");
        if (!operation || item.tag != 0x01 || item.content.length != 1 || !item.content.data[0]) return false;
    }
    return at && at == acl.whole.length;
}
// An optional INTEGER and a required OCTET STRING of a request.
inline bool refInteger(const Bytes &request, const char *name, bool &found, int64_t &value) {
    DerItem item;
    return derFind(request, name, found, item) && (!found || (item.tag == 0x02 && derInteger(item.content, value)));
}
inline bool refOctets(const Bytes &request, const char *name, Bytes &value) {
    DerItem item;
    bool found = false;
    if (!derFind(request, name, found, item) || !found || item.tag != 0x04) return false;
    value = item.content;
    return true;
}
inline struct ccrng_state *refRandom() {
    int error = 0;
    struct ccrng_state *rng = ccrng(&error);
    return error ? nullptr : rng;
}
inline IOReturn refWriteOctets(IOExternalMethodArguments *args, const uint8_t *bytes, size_t n) {
    Wiped<kRefMaxSignatureBytes + 8> der;
    DerWriter w{der.bytes, sizeof der.bytes};
    w.item(0x04, bytes, n);
    return w.ok ? writeOutput(args, der.bytes, w.n) : kAksError;
}
inline cckem_full_ctx *fullContext(const Secret &s) { return reinterpret_cast<cckem_full_ctx *>(s.bytes()); }

// "oc": "kt" type, "bc" class, ["rko" options], ["ed" external data]; the reply is the blob.
inline IOReturn refCreate(IOExternalMethodArguments *args, const RefOwner &owner, const Bytes &request) {
    Secret memory, context;
    RefKind kind;
    DerItem external;
    IOReturn rc = memory.allocate(sizeof(RefKey));
    if (rc != kIOReturnSuccess) return rc;
    RefKey &key = *reinterpret_cast<RefKey *>(memory.bytes());
    bool hasType = false, hasClass = false, hasExternal = false;
    if (!refInteger(request, "kt", hasType, key.type) || !hasType || !refInteger(request, "bc", hasClass, key.keyClass) || !hasClass ||
        !refInteger(request, "rko", key.hasOptions, key.options) || !derFind(request, "ed", hasExternal, external)) return kIOReturnBadArgument;
    if (hasExternal) {
        if (external.tag != 0x31 || external.whole.length > kRefMaxExternalBytes) return kIOReturnBadArgument;
        if (!refUnconstrained(external.whole)) return kAksUnsupported;
        key.external = external.whole;
    }
    if (!refKind(key.type, kind) || (key.options & kRefAnonymousAttestation)) return kAksUnsupported;
    rc = refClass(key.keyClass);
    if (rc == kIOReturnSuccess) rc = context.allocate(kind.kem ? cckem_sizeof_full_ctx(kind.kem) : kRefEcContextBytes);
    if (rc != kIOReturnSuccess) return rc;
    struct ccrng_state *rng = refRandom();
    if (!rng) return kAksError;
    read_random(key.id, kRefIdBytes);
    if (kind.kem) {
        size_t publicBytes = kind.publicBytes, privateBytes = kind.privateBytes;
        cckem_full_ctx_init(fullContext(context), kind.kem);
        if (cckem_generate_key(fullContext(context), rng) || cckem_export_pubkey(cckem_public_ctx(fullContext(context)), &publicBytes, key.bytes) ||
            cckem_export_privkey(fullContext(context), &privateBytes, key.bytes + kind.publicBytes) || publicBytes != kind.publicBytes ||
            privateBytes != kind.privateBytes) return kAksError;
    } else {
        if (ccec_compact_generate_key(kind.curve, rng, context.bytes())) return kAksError;
        ccec_x963_export(1, key.bytes, context.bytes());
    }
    return refWriteKey(args, owner, kind, key);
}
// "osgn": "d" digest; the reply is an OCTET STRING with the ECDSA signature.
inline IOReturn refSign(IOExternalMethodArguments *args, const Bytes &request, const RefKind &kind, const RefKey &key) {
    Bytes digest;
    if (!kind.curve) return kAksError;
    if (!refOctets(request, "d", digest) || !digest.length || digest.length > kRefMaxDigestBytes) return kIOReturnBadArgument;
    Secret context;
    const IOReturn rc = context.allocate(kRefEcContextBytes);
    if (rc != kIOReturnSuccess) return rc;
    uint8_t signature[kRefMaxSignatureBytes];
    size_t n = sizeof signature;
    struct ccrng_state *rng = refRandom();
    if (!rng || ccec_x963_import_priv(kind.curve, kind.bytes(), key.bytes, context.bytes()) ||
        ccec_sign(context.bytes(), digest.length, digest.data, &n, signature, rng)) return kAksError;
    return refWriteOctets(args, signature, n);
}
// "ock": "pub" the peer's public key, uncompressed, compressed or compact; the reply is an OCTET STRING with the shared secret.
inline IOReturn refAgree(IOExternalMethodArguments *args, const Bytes &request, const RefKind &kind, const RefKey &key) {
    Bytes peer;
    if (!refOctets(request, "pub", peer)) return kIOReturnBadArgument;
    if (!kind.curve) return kAksError;
    const size_t prime = kind.privateBytes;
    if (peer.length != prime && peer.length != 1 + prime && peer.length != 1 + 2 * prime) return kIOReturnBadArgument;
    Secret context;
    const IOReturn rc = context.allocate(2 * kRefEcContextBytes);
    if (rc != kIOReturnSuccess) return rc;
    uint8_t *own = context.bytes(), *other = own + kRefEcContextBytes;
    Wiped<kRefMaxSharedBytes> shared;
    size_t n = prime;
    struct ccrng_state *rng = refRandom();
    if (!rng || ccec_x963_import_priv(kind.curve, kind.bytes(), key.bytes, own) ||
        (peer.length == prime ? ccec_compact_import_pub : ccec_x963_import_pub)(kind.curve, peer.length, peer.data, other) ||
        ccecdh_compute_shared_secret(own, other, &n, shared.bytes, rng) || n != prime) return kAksError;
    return refWriteOctets(args, shared.bytes, n);
}
// "oke": "pub" the peer's KEM public key; the reply is { "d": encapsulated, "ock": secret }.
inline IOReturn refEncapsulate(IOExternalMethodArguments *args, const Bytes &request, const RefKind &kind) {
    Bytes peer;
    if (!kind.kem) return kAksError;
    if (!refOctets(request, "pub", peer) || peer.length != kind.publicBytes) return kIOReturnBadArgument;
    const size_t sealedBytes = cckem_encapsulated_key_nbytes_info(kind.kem);
    Secret context, sealed, reply;
    IOReturn rc = context.allocate(cckem_sizeof_pub_ctx(kind.kem));
    if (rc == kIOReturnSuccess) rc = sealed.allocate(sealedBytes);
    if (rc == kIOReturnSuccess) rc = reply.allocate(sealedBytes + kind.sharedBytes + 32);
    if (rc != kIOReturnSuccess) return rc;
    auto *peerContext = reinterpret_cast<cckem_pub_ctx *>(context.bytes());
    Wiped<kRefMaxSharedBytes> shared;
    struct ccrng_state *rng = refRandom();
    cckem_pub_ctx_init(peerContext, kind.kem);
    if (!rng || cckem_import_pubkey(kind.kem, peer.length, peer.data, peerContext) ||
        cckem_encapsulate(peerContext, sealedBytes, sealed.bytes(), kind.sharedBytes, shared.bytes, rng)) return kAksError;
    const DerField fields[] = {{"d", 0x04, 0, {sealed.bytes(), sealedBytes}}, {"ock", 0x04, 0, {shared.bytes, kind.sharedBytes}}};
    const size_t n = encodeSortedSet(fields, 2, reply.bytes(), reply.length());
    return n ? writeOutput(args, reply.bytes(), n) : kAksError;
}
// "okd": "d" encapsulated; the reply is the secret's bytes alone.
inline IOReturn refDecapsulate(IOExternalMethodArguments *args, const Bytes &request, const RefKind &kind, const RefKey &key) {
    Bytes sealed;
    if (!kind.kem) return kAksError;
    if (!refOctets(request, "d", sealed) || sealed.length != cckem_encapsulated_key_nbytes_info(kind.kem)) return kIOReturnBadArgument;
    Secret context;
    const IOReturn rc = context.allocate(cckem_sizeof_full_ctx(kind.kem));
    if (rc != kIOReturnSuccess) return rc;
    Wiped<kRefMaxSharedBytes> shared;
    cckem_full_ctx_init(fullContext(context), kind.kem);
    if (cckem_import_privkey(kind.kem, kind.privateBytes, key.bytes + kind.publicBytes, fullContext(context)) ||
        cckem_decapsulate(fullContext(context), sealed.length, sealed.data, kind.sharedBytes, shared.bytes)) return kAksError;
    return writeOutput(args, shared.bytes, kind.sharedBytes);
}
// "oskc": "bc" the new class; the reply is the key wrapped again.
inline IOReturn refReclass(IOExternalMethodArguments *args, const RefOwner &owner, const Bytes &request, const RefKind &kind, RefKey &key) {
    bool found = false;
    if (!refInteger(request, "bc", found, key.keyClass) || !found) return kIOReturnBadArgument;
    const IOReturn rc = refClass(key.keyClass);
    return rc == kIOReturnSuccess ? refWriteKey(args, owner, kind, key) : rc;
}

// 43: scalar in: bag (OWNER is whose it is); struct in: SET { "o": operation, ... }.
inline IOReturn refKeyCall(IOExternalMethodArguments *args, const RefOwner &owner) {
    Secret input, memory;
    IOReturn rc = input.read(args, kRefMaxRequestBytes);
    if (rc != kIOReturnSuccess) return rc;
    const Bytes request{input.bytes(), input.length()};
    DerItem operation, blob;
    bool found = false;
    if (!derFind(request, "o", found, operation) || !found || operation.tag != 0x0c) return kIOReturnBadArgument;
    const auto asks = [&](const char *name) { return derKeyIs(operation.content.data, operation.content.length, name); };
    if (asks("oc")) return refCreate(args, owner, request);
    const bool deletes = asks("odel"), validates = asks("ovk"), signs = asks("osgn"), agrees = asks("ock"), encapsulates = asks("oke"),
               decapsulates = asks("okd"), reclasses = asks("oskc");
    if (!deletes && !validates && !signs && !agrees && !encapsulates && !decapsulates && !reclasses) return kAksUnsupported;
    if (!derFind(request, "rk", found, blob) || !found || blob.tag != 0x31) return kIOReturnBadArgument;
    rc = memory.allocate(sizeof(RefKey));
    if (rc != kIOReturnSuccess) return rc;
    RefKey &key = *reinterpret_cast<RefKey *>(memory.bytes());
    RefKind kind;
    rc = refReadKey(owner, blob.whole, kind, key);
    if (rc != kIOReturnSuccess) return rc;
    if (signs) return refSign(args, request, kind, key);
    if (agrees) return refAgree(args, request, kind, key);
    if (encapsulates) return refEncapsulate(args, request, kind);
    if (decapsulates) return refDecapsulate(args, request, kind, key);
    if (reclasses) return refReclass(args, owner, request, kind, key);
    args->structureOutputSize = args->structureOutputDescriptorSize = 0;
    return kIOReturnSuccess;
}
}  // namespace pianoaks
