// SPDX-License-Identifier: GPL-2.0-or-later
// The part of macOS's CommonCrypto the drivers' host tests use, on OpenSSL's functions (the contexts are larger than OpenSSL's 112
// and 216 bytes). The functions are named by their symbols, so a test can have its own SHA512_CTX as libkern has.
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef uint32_t CC_LONG;
enum { CC_SHA256_DIGEST_LENGTH = 32, CC_SHA256_BLOCK_BYTES = 64, CC_SHA512_DIGEST_LENGTH = 64, CC_SHA512_BLOCK_BYTES = 128 };
typedef struct { uint64_t state[32]; } CC_SHA256_CTX;
typedef struct { uint64_t state[32]; } CC_SHA512_CTX;
unsigned char *CC_SHA256(const void *data, size_t size, unsigned char *digest) __asm__("SHA256");
int CC_SHA256_Init(CC_SHA256_CTX *context) __asm__("SHA256_Init");
int CC_SHA256_Update(CC_SHA256_CTX *context, const void *data, size_t size) __asm__("SHA256_Update");
int CC_SHA256_Final(unsigned char *digest, CC_SHA256_CTX *context) __asm__("SHA256_Final");
int CC_SHA512_Init(CC_SHA512_CTX *context) __asm__("SHA512_Init");
int CC_SHA512_Update(CC_SHA512_CTX *context, const void *data, size_t size) __asm__("SHA512_Update");
int CC_SHA512_Final(unsigned char *digest, CC_SHA512_CTX *context) __asm__("SHA512_Final");
#ifdef __cplusplus
}
#endif
