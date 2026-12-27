// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, NativeKeyStoreEvents contributors. All rights reserved.
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Hashing for AppleKeyStoreState. Sha256 is NativeKeyStoreEvents.cpp's own (self-contained, so wrapping does not depend on when
// the kernel's crypto provider registers). wipe, equalBytes, HMAC-SHA256 and PBKDF2-HMAC-SHA512 are adapted from
// onepluspad-2pro-macos's KeyStoreStandIn.cpp (UPSTREAM); PBKDF2 uses libkern's SHA-512, whose speed decides how long an unlock takes.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <libkern/crypto/sha2.h>

namespace pianoaks {
inline void wipe(void *buffer, size_t n) {
    volatile uint8_t *p = static_cast<volatile uint8_t *>(buffer);
    for (size_t i = 0; i < n; ++i) p[i] = 0;
}
inline bool equalBytes(const uint8_t *a, const uint8_t *b, size_t n) {
    volatile uint8_t difference = 0;
    for (size_t i = 0; i < n; ++i) difference = static_cast<uint8_t>(difference | (a[i] ^ b[i]));
    return difference == 0;
}
inline void putLe32(uint8_t *out, uint32_t v) { for (unsigned i = 0; i < 4; ++i) out[i] = static_cast<uint8_t>(v >> (8 * i)); }
inline void putLe64(uint8_t *out, uint64_t v) { for (unsigned i = 0; i < 8; ++i) out[i] = static_cast<uint8_t>(v >> (8 * i)); }
inline uint32_t getLe32(const uint8_t *in) {
    uint32_t v = 0;
    for (unsigned i = 0; i < 4; ++i) v |= static_cast<uint32_t>(in[i]) << (8 * i);
    return v;
}
inline uint64_t getLe64(const uint8_t *in) { return getLe32(in) | static_cast<uint64_t>(getLe32(in + 4)) << 32; }

class Sha256 {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint8_t buffer[64];
    uint64_t total = 0;
    size_t fill = 0;
    static uint32_t rotate(uint32_t v, unsigned n) { return (v >> n) | (v << (32 - n)); }
    void block(const uint8_t *p) {
        static const uint32_t k[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
            0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
        uint32_t w[64];
        for (unsigned i = 0; i < 16; ++i)
            w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
        for (unsigned i = 16; i < 64; ++i) {
            uint32_t s0 = rotate(w[i - 15], 7) ^ rotate(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotate(w[i - 2], 17) ^ rotate(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t s[8];
        for (unsigned i = 0; i < 8; ++i) s[i] = h[i];
        for (unsigned i = 0; i < 64; ++i) {
            uint32_t t1 = s[7] + (rotate(s[4], 6) ^ rotate(s[4], 11) ^ rotate(s[4], 25)) +
                          ((s[4] & s[5]) ^ (~s[4] & s[6])) + k[i] + w[i];
            uint32_t t2 = (rotate(s[0], 2) ^ rotate(s[0], 13) ^ rotate(s[0], 22)) +
                          ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
            for (unsigned j = 7; j > 0; --j) s[j] = s[j - 1];
            s[4] += t1;
            s[0] = t1 + t2;
        }
        for (unsigned i = 0; i < 8; ++i) h[i] += s[i];
        wipe(w, sizeof w);
        wipe(s, sizeof s);
    }
public:
    Sha256() = default;
    Sha256(const Sha256 &) = delete;
    Sha256 &operator=(const Sha256 &) = delete;
    ~Sha256() { wipe(h, sizeof h); wipe(buffer, sizeof buffer); }
    void update(const void *data, size_t n) {
        const uint8_t *p = (const uint8_t *)data;
        total += n;
        while (n) {
            if (!fill && n >= sizeof buffer) { block(p); p += sizeof buffer; n -= sizeof buffer; continue; }
            size_t take = sizeof buffer - fill < n ? sizeof buffer - fill : n;
            for (size_t i = 0; i < take; ++i) buffer[fill + i] = p[i];
            fill += take; p += take; n -= take;
            if (fill == sizeof buffer) { block(buffer); fill = 0; }
        }
    }
    void final(uint8_t out[32]) {
        uint64_t bits = total * 8;
        const uint8_t one = 0x80, zero = 0;
        update(&one, 1);
        while (fill != 56) update(&zero, 1);
        uint8_t length[8];
        for (unsigned i = 0; i < 8; ++i) length[i] = (uint8_t)(bits >> (56 - 8 * i));
        update(length, 8);
        for (unsigned i = 0; i < 8; ++i)
            for (unsigned j = 0; j < 4; ++j) out[i * 4 + j] = (uint8_t)(h[i] >> (24 - 8 * j));
    }
};

struct Bytes { const uint8_t *data = nullptr; size_t length = 0; };
// HMAC-SHA256 (RFC 2104) of the parts, one after another, under a 32-byte key.
inline void hmacSha256(const uint8_t key[32], const Bytes *parts, size_t count, uint8_t out[32]) {
    uint8_t pad[64];
    for (size_t i = 0; i < sizeof pad; ++i) pad[i] = (i < 32 ? key[i] : 0) ^ 0x36;
    Sha256 inner, outer;
    inner.update(pad, sizeof pad);
    for (size_t i = 0; i < count; ++i) inner.update(parts[i].data, parts[i].length);
    inner.final(out);
    for (size_t i = 0; i < sizeof pad; ++i) pad[i] ^= 0x36 ^ 0x5c;
    outer.update(pad, sizeof pad);
    outer.update(out, 32);
    outer.final(out);
    wipe(pad, sizeof pad);
}

// inner and outer have absorbed the key's padded blocks.
inline void hmacBlock(const SHA512_CTX &inner, const SHA512_CTX &outer, uint8_t block[SHA512_DIGEST_LENGTH]) {
    SHA512_CTX ctx = inner;
    SHA512_Update(&ctx, block, SHA512_DIGEST_LENGTH);
    SHA512_Final(block, &ctx);
    ctx = outer;
    SHA512_Update(&ctx, block, SHA512_DIGEST_LENGTH);
    SHA512_Final(block, &ctx);
    wipe(&ctx, sizeof ctx);
}
// PBKDF2-HMAC-SHA512 (RFC 8018 5.2).
inline void pbkdf2Sha512(const uint8_t *password, size_t length, const uint8_t *salt, size_t saltLength, int64_t iterations,
                         uint8_t *out, size_t outLength) {
    uint8_t key[SHA512_BLOCK_LENGTH] = {}, pad[SHA512_BLOCK_LENGTH], u[SHA512_DIGEST_LENGTH], t[SHA512_DIGEST_LENGTH];
    SHA512_CTX inner, outer, ctx;
    if (length > sizeof key) {
        SHA512_Init(&ctx);
        SHA512_Update(&ctx, password, length);
        SHA512_Final(key, &ctx);
    } else if (length) {
        memcpy(key, password, length);
    }
    for (size_t i = 0; i < sizeof pad; ++i) pad[i] = key[i] ^ 0x36;
    SHA512_Init(&inner);
    SHA512_Update(&inner, pad, sizeof pad);
    for (size_t i = 0; i < sizeof pad; ++i) pad[i] = key[i] ^ 0x5c;
    SHA512_Init(&outer);
    SHA512_Update(&outer, pad, sizeof pad);
    uint32_t block = 1;
    for (size_t at = 0; at < outLength; at += SHA512_DIGEST_LENGTH, ++block) {
        const uint8_t index[4] = {(uint8_t)(block >> 24), (uint8_t)(block >> 16), (uint8_t)(block >> 8), (uint8_t)block};
        ctx = inner;
        SHA512_Update(&ctx, salt, saltLength);
        SHA512_Update(&ctx, index, sizeof index);
        SHA512_Final(u, &ctx);
        ctx = outer;
        SHA512_Update(&ctx, u, sizeof u);
        SHA512_Final(u, &ctx);
        memcpy(t, u, sizeof t);
        for (int64_t round = 1; round < iterations; ++round) {
            hmacBlock(inner, outer, u);
            for (size_t i = 0; i < sizeof t; ++i) t[i] ^= u[i];
        }
        const size_t take = outLength - at < sizeof t ? outLength - at : sizeof t;
        memcpy(out + at, t, take);
    }
    wipe(key, sizeof key);
    wipe(pad, sizeof pad);
    wipe(u, sizeof u);
    wipe(t, sizeof t);
    wipe(&inner, sizeof inner);
    wipe(&outer, sizeof outer);
    wipe(&ctx, sizeof ctx);
}
}  // namespace pianoaks
