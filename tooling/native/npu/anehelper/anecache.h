// SPDX-License-Identifier: BSD-2-Clause-Patent
// A small persistent disk cache for what the helper compiles and packs from a model: a lowered graph, or the DSP's plan
// and packed weights. Every entry is one file <root>/<version hash>/<kind>-<digest>.bin:
//  - the version hash is the helper build/version string (PIANO_ANE_BUILD_VERSION, a hash of the build's sources) and a
//    format number; a new helper evicts every other version's folder at its first use, so a stale 12-22-style cache can
//    never be read by new code;
//  - the digest is the caller's content digest (an ML Program's model.mil and weight files, or the lowered graph);
//  - an entry is written beside its final name and renamed over it (atomic), carries a SHA-256 of its payload, and a
//    missing, truncated or corrupt entry is removed and reported as a miss so the caller rebuilds it cleanly;
//  - all entries of the current version are kept within a size bound, oldest use first out.
#ifndef PIANO_ANECACHE_H
#define PIANO_ANECACHE_H
#include <stddef.h>
#include <stdint.h>

#ifndef PIANO_ANE_BUILD_VERSION
#define PIANO_ANE_BUILD_VERSION "piano-ane-cache-dev-1"
#endif

enum { kACacheKeyBytes = 32, kACacheDefaultLimit = 256 << 20 };      // 256 MiB for all entries of one version

typedef struct {
    const char *root;       // folder of the cache, e.g. <store>/cache (made when absent)
    const char *version;    // build/version string; NULL or "": PIANO_ANE_BUILD_VERSION
    uint64_t limit;         // bytes of entries kept; 0: kACacheDefaultLimit
} ACConfig;

const char *acache_default_version(void);                      // PIANO_ANE_BUILD_VERSION
void acache_sha256(const void *data, size_t len, unsigned char out[32]);
void acache_sha256_hex(const unsigned char digest[32], char out[65]);

// Creates the folders, removes folders of other versions, and evicts the oldest entries past the bound. 0, or -1.
int acache_maint(const ACConfig *cfg);

// The payload of the entry (malloc'd, caller frees), or NULL on a miss, a short read, a version/key/length/checksum
// mismatch or a corrupt entry (which is removed). A hit counts as a use for the size bound.
void *acache_load(const ACConfig *cfg, const char *kind, const unsigned char key[kACacheKeyBytes], size_t *len);

// Writes payload as the entry in one atomic rename; 0, or -1 (payload larger than the bound, or an I/O error).
int acache_store(const ACConfig *cfg, const char *kind, const unsigned char key[kACacheKeyBytes], const void *payload, size_t len);

#endif
