// SPDX-License-Identifier: GPL-2.0-or-later
// SHA-256 (FIPS 180-4) and SHA-512 (OpenSSL's: link -lcrypto) under Apple's names, for the host tests on Linux. On a Mac the SDK's own header is used.
#pragma once
#include <stdint.h>
#include <string.h>

#define CC_SHA256_DIGEST_LENGTH 32
#define CC_SHA256_BLOCK_BYTES 64
typedef uint32_t CC_LONG;
typedef struct CC_SHA256state_st {
  uint64_t bytes;
  uint32_t hash[8];
  uint8_t block[CC_SHA256_BLOCK_BYTES];
} CC_SHA256_CTX;

static inline uint32_t cc_sha256_ror(uint32_t v, int n) { return v >> n | v << (32 - n); }

static inline void cc_sha256_block(uint32_t h[8], const uint8_t *p) {
  static const uint32_t k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be,
    0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa,
    0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85,
    0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
    0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f,
    0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  uint32_t w[64], s[8];
  for (int i = 0; i < 16; ++i) w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
  for (int i = 16; i < 64; ++i)
    w[i] = w[i - 16] + w[i - 7] + (cc_sha256_ror(w[i - 15], 7) ^ cc_sha256_ror(w[i - 15], 18) ^ w[i - 15] >> 3) +
           (cc_sha256_ror(w[i - 2], 17) ^ cc_sha256_ror(w[i - 2], 19) ^ w[i - 2] >> 10);
  memcpy(s, h, sizeof(s));
  for (int i = 0; i < 64; ++i) {
    const uint32_t a = s[7] + (cc_sha256_ror(s[4], 6) ^ cc_sha256_ror(s[4], 11) ^ cc_sha256_ror(s[4], 25)) +
                       ((s[4] & s[5]) ^ (~s[4] & s[6])) + k[i] + w[i];
    const uint32_t b = (cc_sha256_ror(s[0], 2) ^ cc_sha256_ror(s[0], 13) ^ cc_sha256_ror(s[0], 22)) +
                       ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
    memmove(s + 1, s, 7 * sizeof(s[0]));
    s[4] += a;
    s[0] = a + b;
  }
  for (int i = 0; i < 8; ++i) h[i] += s[i];
}

static inline int CC_SHA256_Init(CC_SHA256_CTX *c) {
  static const uint32_t start[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  c->bytes = 0;
  memcpy(c->hash, start, sizeof(start));
  return 1;
}

static inline int CC_SHA256_Update(CC_SHA256_CTX *c, const void *data, CC_LONG n) {
  const uint8_t *p = (const uint8_t *)data;
  while (n) {
    const uint32_t at = (uint32_t)(c->bytes % 64), take = n < 64 - at ? n : 64 - at;
    memcpy(c->block + at, p, take);
    c->bytes += take, p += take, n -= take;
    if (at + take == 64) cc_sha256_block(c->hash, c->block);
  }
  return 1;
}

static inline int CC_SHA256_Final(unsigned char *out, CC_SHA256_CTX *c) {
  static const uint8_t pad[64] = {0x80};
  const uint64_t bits = c->bytes * 8;
  uint8_t size[8];
  for (int i = 0; i < 8; ++i) size[i] = (uint8_t)(bits >> (56 - 8 * i));
  CC_SHA256_Update(c, pad, (CC_LONG)((c->bytes % 64 < 56 ? 56 : 120) - c->bytes % 64));
  CC_SHA256_Update(c, size, 8);
  for (int i = 0; i < 32; ++i) out[i] = (uint8_t)(c->hash[i / 4] >> (24 - 8 * (i % 4)));
  return 1;
}

static inline unsigned char *CC_SHA256(const void *data, CC_LONG n, unsigned char *out) {
  CC_SHA256_CTX c;
  CC_SHA256_Init(&c);
  CC_SHA256_Update(&c, data, n);
  CC_SHA256_Final(out, &c);
  return out;
}

// Declared by their symbols, so a test can have its own SHA512_CTX as libkern has. The context is larger than OpenSSL's 216 bytes.
#define CC_SHA512_DIGEST_LENGTH 64
#define CC_SHA512_BLOCK_BYTES 128
typedef struct CC_SHA512state_st { uint64_t state[32]; } CC_SHA512_CTX;
#ifdef __cplusplus
extern "C" {
#endif
int CC_SHA512_Init(CC_SHA512_CTX *c) __asm__("SHA512_Init");
int CC_SHA512_Update(CC_SHA512_CTX *c, const void *data, size_t n) __asm__("SHA512_Update");
int CC_SHA512_Final(unsigned char *out, CC_SHA512_CTX *c) __asm__("SHA512_Final");
#ifdef __cplusplus
}
#endif
