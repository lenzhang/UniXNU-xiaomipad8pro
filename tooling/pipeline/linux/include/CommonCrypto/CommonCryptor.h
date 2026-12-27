// SPDX-License-Identifier: GPL-2.0-or-later
// The part of macOS's CommonCrypto the drivers' host tests use: AES in CBC mode without padding, on OpenSSL.
#pragma once
#include <openssl/evp.h>
#include <stddef.h>
typedef unsigned CCOperation;
enum { kCCEncrypt = 0, kCCDecrypt = 1, kCCAlgorithmAES = 0 };
static inline int CCCrypt(CCOperation operation, unsigned algorithm, unsigned options, const void *key, size_t keyBytes, const void *iv,
                          const void *in, size_t inBytes, void *out, size_t outBytes, size_t *moved)
{
    const EVP_CIPHER *cipher = keyBytes == 16 ? EVP_aes_128_cbc() : keyBytes == 24 ? EVP_aes_192_cbc() : keyBytes == 32 ? EVP_aes_256_cbc() : NULL;
    if (!cipher || algorithm != kCCAlgorithmAES || options || inBytes % 16 || outBytes < inBytes) return -4300;   /* kCCParamError */
    EVP_CIPHER_CTX *context = EVP_CIPHER_CTX_new();
    int done = 0;
    int ok = context && EVP_CipherInit_ex(context, cipher, NULL, (const unsigned char *)key, (const unsigned char *)iv, operation == kCCEncrypt) &&
             EVP_CIPHER_CTX_set_padding(context, 0) &&
             EVP_CipherUpdate(context, (unsigned char *)out, &done, (const unsigned char *)in, (int)inBytes);
    EVP_CIPHER_CTX_free(context);
    *moved = (size_t)done;
    return ok ? 0 : -4308;   /* kCCUnspecifiedError */
}
