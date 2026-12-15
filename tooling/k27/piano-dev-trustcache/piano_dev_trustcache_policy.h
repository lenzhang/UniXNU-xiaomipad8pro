/*
 * SPDX-License-Identifier: BSD-2-Clause-Patent
 *
 * piano_dev_trustcache_policy.h: the table logic of k27 patch 0170's runtime dev trust cache.
 * Plain inline C with no kernel headers so it is host-tested (UniXNU-piano tooling/k27/
 * piano-dev-trustcache: this file byte for byte in the kernel copy bsd/kern/
 * piano_dev_trustcache_policy.h, and test_piano_dev_trustcache_policy.c). The kernel's
 * bsd/kern/piano_dev_trustcache.c wraps this table in its lock, the AMFI-visible module mirror
 * and the console lines.
 *
 * What it is (k27 0170): a root-only, append-only, at-most-64 cdhash list that the trust-cache
 * query consults after its own lookups miss (xnu_query_trust_cache, bsd/kern/kern_trustcache.c),
 * so a re-signed dev build of the project's own NativeAdrenoMetal bundle and tools is treated
 * as a platform binary at run time (a new inode gets a fresh AMFI verdict) without an ESP trust
 * cache rebuild and a reboot. On the owner's own device this is the equivalent of a development
 * certificate on a development machine; it is not a general code-signing bypass.
 *
 * Ships ON (owner rule 2026-12-15): no boot argument, no enable switch, no feature gate. The
 * bounds are the safeguards: (1) writes only from uid 0 (the kauth check in the kernel copy
 * answers EPERM otherwise), (2) at most 64 entries, (3) every add logged with its slot and every
 * refusal its own line, (4) no removal path at all (append-only until reboot, which is also the
 * cache-invalidation bound: old blobs keep old verdicts and can never regress).
 *
 * Validation protects memory and bounds only (owner rule 2026-12-10, no over-strict gates):
 * exactly 40 hex characters (the 20-byte kTCEntryHashSize), hex characters only, a duplicate
 * refused without consuming a slot, a full table refused. No OS-build-ID checks, no allowlists
 * of names or paths. The add validates the format of the hash, not its provenance: the file's
 * own code directory must carry that hash for AMFI to match it, and the in-kernel signature
 * validation (ubc_cs_blob_add) still runs before AMFI's flag decision.
 */

#ifndef PIANO_DEV_TRUSTCACHE_POLICY_H
#define PIANO_DEV_TRUSTCACHE_POLICY_H

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#define PIANO_DEV_TC_MAX         64u
#define PIANO_DEV_TC_HASH_LEN    20u      /* kTCEntryHashSize, CS_CDHASH_LEN: the 20-byte cdhash */
#define PIANO_DEV_TC_HEX_LEN     40u      /* 2 * PIANO_DEV_TC_HASH_LEN */

/*
 * One console line per add, one per refusal (series convention, cf. 0070/0145). The kernel
 * copy prints these; the host test pins them (the add line names the slot as N/64, the 40-hex
 * cdhash, the hash type, pid and uid, exactly as the re-signed dev loop reads it back).
 */
#define PIANO_DEV_TC_ADD_FMT \
        "piano-dev-trustcache: add %u/64 cdhash %s hash_type sha256 (via pid %d uid %u)\n"
#define PIANO_DEV_TC_NOT_ROOT_FMT \
        "piano-dev-trustcache: refuse: not root (pid %d uid %u)\n"
#define PIANO_DEV_TC_BAD_LEN_FMT \
        "piano-dev-trustcache: refuse: want 40 hex chars, got %d (pid %d uid %u)\n"
#define PIANO_DEV_TC_BAD_HEX_FMT \
        "piano-dev-trustcache: refuse: not hex at offset %d (pid %d uid %u)\n"
#define PIANO_DEV_TC_DUP_FMT \
        "piano-dev-trustcache: refuse: duplicate cdhash %s (entry %d) (pid %d uid %u)\n"
#define PIANO_DEV_TC_FULL_FMT \
        "piano-dev-trustcache: refuse: table full 64/64 (pid %d uid %u)\n"

/* append verdicts (the root check is the kernel copy's, at its own call site) */
enum {
        PIANO_DEV_TC_OK     = 0,
        PIANO_DEV_TC_BAD_LEN = 1,   /* not exactly 40 characters */
        PIANO_DEV_TC_BAD_HEX = 2,   /* a character that is not a hex digit */
        PIANO_DEV_TC_DUP     = 3,   /* already in the table; no slot consumed */
        PIANO_DEV_TC_FULL    = 4    /* 64 entries already; append-only until reboot */
};

/* one hex nibble's value; -1 for a character that is not a hex digit (upper and lower case both ok) */
static inline int
piano_dev_tc_nibble(char c)
{
        if ((c >= '0') && (c <= '9')) {
                return c - '0';
        }
        if ((c >= 'a') && (c <= 'f')) {
                return c - 'a' + 10;
        }
        if ((c >= 'A') && (c <= 'F')) {
                return c - 'A' + 10;
        }
        return -1;
}

/*
 * Parse exactly 40 hex characters into the 20-byte cdhash; upper and lower case both give the
 * same bytes. len is what the caller's string holds (strnlen-bounded); on PIANO_DEV_TC_BAD_HEX
 * bad_at (when not NULL) gets the offset of the first character that is not a hex digit.
 */
static inline int
piano_dev_tc_parse_hash(const char *hex, size_t len, uint8_t out[PIANO_DEV_TC_HASH_LEN],
    size_t *bad_at)
{
        if (len != PIANO_DEV_TC_HEX_LEN) {
                return PIANO_DEV_TC_BAD_LEN;
        }
        for (size_t i = 0; i < PIANO_DEV_TC_HASH_LEN; i++) {
                const int hi = piano_dev_tc_nibble(hex[2 * i]);
                const int lo = piano_dev_tc_nibble(hex[2 * i + 1]);
                if ((hi < 0) || (lo < 0)) {
                        if (bad_at != NULL) {
                                *bad_at = (hi < 0) ? (2 * i) : (2 * i + 1);
                        }
                        return PIANO_DEV_TC_BAD_HEX;
                }
                out[i] = (uint8_t)((hi << 4) | lo);
        }
        return PIANO_DEV_TC_OK;
}

/* the table: append-only, the lookup's truth, indexed the same as the AMFI-visible module mirror */
struct piano_dev_tc_table {
        uint8_t hashes[PIANO_DEV_TC_MAX][PIANO_DEV_TC_HASH_LEN];
        unsigned count;
};

/* the index whose cdhash matches, -1 when absent */
static inline int
piano_dev_tc_find(const struct piano_dev_tc_table *t, const uint8_t hash[PIANO_DEV_TC_HASH_LEN])
{
        for (unsigned i = 0; i < t->count; i++) {
                if (memcmp(t->hashes[i], hash, PIANO_DEV_TC_HASH_LEN) == 0) {
                        return (int)i;
                }
        }
        return -1;
}

/*
 * Append the hash after the bounds checks: a full table and a duplicate are refused, and a
 * duplicate never consumes a slot. The caller holds the lock. On PIANO_DEV_TC_OK the hash is
 * the table's last entry (count-1) and, in the kernel copy, the module mirror's entry at the
 * same index.
 */
static inline int
piano_dev_tc_append(struct piano_dev_tc_table *t, const uint8_t hash[PIANO_DEV_TC_HASH_LEN])
{
        if (t->count >= PIANO_DEV_TC_MAX) {
                return PIANO_DEV_TC_FULL;
        }
        if (piano_dev_tc_find(t, hash) >= 0) {
                return PIANO_DEV_TC_DUP;
        }
        memcpy(t->hashes[t->count], hash, PIANO_DEV_TC_HASH_LEN);
        t->count++;
        return PIANO_DEV_TC_OK;
}

/* a cdhash as 40 lowercase hex characters plus a NUL, for the console lines and the read-only list */
static inline void
piano_dev_tc_hex(const uint8_t hash[PIANO_DEV_TC_HASH_LEN], char out[PIANO_DEV_TC_HEX_LEN + 1])
{
        static const char digits[] = "0123456789abcdef";
        for (size_t i = 0; i < PIANO_DEV_TC_HASH_LEN; i++) {
                out[2 * i] = digits[hash[i] >> 4];
                out[2 * i + 1] = digits[hash[i] & 0xf];
        }
        out[PIANO_DEV_TC_HEX_LEN] = '\0';
}

/*
 * The read-only rendering (count and list, machdep.piano_dev_trustcache): a header line with
 * the count, then one 40-character line per entry. Returns the bytes written before the NUL,
 * or (size_t)-1 when buf is too small for the whole rendering (it fits when len >=
 * 64 * 42 + 96).
 */
static inline size_t
piano_dev_tc_format(const struct piano_dev_tc_table *t, char *buf, size_t len)
{
        int n = snprintf(buf, len, "piano-dev-trustcache: %u/%u entries (append-only until reboot)\n",
            t->count, PIANO_DEV_TC_MAX);
        if ((n < 0) || ((size_t)n >= len)) {
                return (size_t)-1;
        }
        size_t used = (size_t)n;
        for (unsigned i = 0; i < t->count; i++) {
                char hex[PIANO_DEV_TC_HEX_LEN + 1];
                piano_dev_tc_hex(t->hashes[i], hex);
                n = snprintf(buf + used, len - used, "  %s\n", hex);
                if ((n < 0) || ((size_t)n >= (len - used))) {
                        return (size_t)-1;
                }
                used += (size_t)n;
        }
        buf[used] = '\0';
        return used;
}

#endif /* PIANO_DEV_TRUSTCACHE_POLICY_H */
