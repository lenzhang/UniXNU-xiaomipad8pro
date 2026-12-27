// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
#include "peer.h"
#include <Security/Security.h>

namespace {
template <typename T> struct Ref {
    T value = nullptr;
    ~Ref() { if (value) CFRelease(value); }
    explicit operator bool() const { return value != nullptr; }
};
CFDataRef data(const Octets &b) { return CFDataCreate(nullptr, b.data(), (CFIndex)b.size()); }
Octets octets(CFDataRef d) { return {CFDataGetBytePtr(d), CFDataGetBytePtr(d) + CFDataGetLength(d)}; }
SecKeyRef publicKeyOf(const Octets &bytes) {
    const void *names[] = {kSecAttrKeyType, kSecAttrKeyClass}, *values[] = {kSecAttrKeyTypeECSECPrimeRandom, kSecAttrKeyClassPublic};
    Ref<CFDictionaryRef> attributes{CFDictionaryCreate(nullptr, names, values, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks)};
    Ref<CFDataRef> encoded{data(bytes)};
    return SecKeyCreateWithData(encoded.value, attributes.value, nullptr);
}
}  // namespace

bool peerVerifies(const Octets &publicKey, const Octets &digest, const Octets &signature) {
    Ref<SecKeyRef> key{publicKeyOf(publicKey)};
    Ref<CFDataRef> d{data(digest)}, s{data(signature)};
    return key && SecKeyVerifySignature(key.value, kSecKeyAlgorithmECDSASignatureDigestX962, d.value, s.value, nullptr);
}
bool peerAgrees(const Octets &publicKey, Octets &own, Octets &secret) {
    const int bits = publicKey.size() == 65 ? 256 : 384;
    Ref<CFNumberRef> size{CFNumberCreate(nullptr, kCFNumberIntType, &bits)};
    // Neither permanent nor in a token: the key lives in this process only.
    const void *names[] = {kSecAttrKeyType, kSecAttrKeySizeInBits}, *values[] = {kSecAttrKeyTypeECSECPrimeRandom, size.value};
    Ref<CFDictionaryRef> attributes{CFDictionaryCreate(nullptr, names, values, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks)};
    Ref<CFDictionaryRef> none{CFDictionaryCreate(nullptr, nullptr, nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks)};
    Ref<SecKeyRef> theirs{publicKeyOf(publicKey)}, mine{SecKeyCreateRandomKey(attributes.value, nullptr)};
    Ref<SecKeyRef> minePublic{mine ? SecKeyCopyPublicKey(mine.value) : nullptr};
    if (!theirs || !minePublic) return false;
    Ref<CFDataRef> encoded{SecKeyCopyExternalRepresentation(minePublic.value, nullptr)};
    Ref<CFDataRef> shared{SecKeyCopyKeyExchangeResult(mine.value, kSecKeyAlgorithmECDHKeyExchangeStandard, theirs.value, none.value, nullptr)};
    if (!encoded || !shared) return false;
    own = octets(encoded.value);
    secret = octets(shared.value);
    return true;
}
