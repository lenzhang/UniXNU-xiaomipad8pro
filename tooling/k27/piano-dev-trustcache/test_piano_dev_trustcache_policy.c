/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Host test of piano_dev_trustcache_policy.h (k27 0170): the hex parse (length, bad characters,
 * the bad_at offset, upper and lower case giving the same bytes), the duplicate refused without
 * consuming a slot, the full table at 64, the lookup hit and miss, the read-only rendering pinned
 * byte for byte with its truncation rule, the console lines pinned to the exact strings the kernel
 * prints, and the add racing the lookup across threads under a mutex standing in for the kernel's
 * lck_mtx (the table itself is the kernel's, and the lock discipline is the kernel's: everything
 * mutates under the lock, a lookup reads under it too).
 */
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "piano_dev_trustcache_policy.h"

/* the strings the kernel prints: the add names its slot, the cdhash, the hash type, pid and uid */
static void
check_pinned_lines(void)
{
        assert(strcmp(PIANO_DEV_TC_ADD_FMT,
            "piano-dev-trustcache: add %u/64 cdhash %s hash_type sha256 (via pid %d uid %u)\n") == 0);
        assert(strcmp(PIANO_DEV_TC_NOT_ROOT_FMT,
            "piano-dev-trustcache: refuse: not root (pid %d uid %u)\n") == 0);
        assert(strcmp(PIANO_DEV_TC_BAD_LEN_FMT,
            "piano-dev-trustcache: refuse: want 40 hex chars, got %d (pid %d uid %u)\n") == 0);
        assert(strcmp(PIANO_DEV_TC_BAD_HEX_FMT,
            "piano-dev-trustcache: refuse: not hex at offset %d (pid %d uid %u)\n") == 0);
        assert(strcmp(PIANO_DEV_TC_DUP_FMT,
            "piano-dev-trustcache: refuse: duplicate cdhash %s (entry %d) (pid %d uid %u)\n") == 0);
        assert(strcmp(PIANO_DEV_TC_FULL_FMT,
            "piano-dev-trustcache: refuse: table full 64/64 (pid %d uid %u)\n") == 0);
}

/* the hex parse: 40 chars both cases, every length, every bad character, the reported offset */
static void
check_parse(void)
{
        uint8_t out[PIANO_DEV_TC_HASH_LEN], upper[PIANO_DEV_TC_HASH_LEN];
        size_t bad_at = 0;

        const char *lower = "0123456789abcdef0123456789abcdef01234567";
        const char *mixed = "0123456789ABCDEF0123456789abcdef01234567";
        assert(piano_dev_tc_parse_hash(lower, 40, out, &bad_at) == PIANO_DEV_TC_OK);
        assert(piano_dev_tc_parse_hash(mixed, 40, upper, &bad_at) == PIANO_DEV_TC_OK);
        assert(memcmp(out, upper, sizeof(out)) == 0);
        static const uint8_t want[] = {
                0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
                0x01, 0x23, 0x45, 0x67, 0x89, 0xab, 0xcd, 0xef,
                0x01, 0x23, 0x45, 0x67
        };
        assert(memcmp(out, want, sizeof(want)) == 0);

        /* every byte value round-trips through the hex and back */
        uint8_t all[PIANO_DEV_TC_HASH_LEN];
        char hex[PIANO_DEV_TC_HEX_LEN + 1];
        for (size_t i = 0; i < PIANO_DEV_TC_HASH_LEN; i++) {
                all[i] = (uint8_t)(i * 13);
        }
        piano_dev_tc_hex(all, hex);
        uint8_t back[PIANO_DEV_TC_HASH_LEN];
        assert(piano_dev_tc_parse_hash(hex, 40, back, NULL) == PIANO_DEV_TC_OK);
        assert(memcmp(all, back, sizeof(all)) == 0);
        for (size_t i = 0; i < PIANO_DEV_TC_HEX_LEN; i++) {
                assert(hex[i] >= '0' && hex[i] <= '9' || hex[i] >= 'a' && hex[i] <= 'f');
        }

        /* lengths: only exactly 40 parses */
        assert(piano_dev_tc_parse_hash(lower, 39, out, NULL) == PIANO_DEV_TC_BAD_LEN);
        assert(piano_dev_tc_parse_hash(lower, 41, out, NULL) == PIANO_DEV_TC_BAD_LEN);
        assert(piano_dev_tc_parse_hash(lower, 60, out, NULL) == PIANO_DEV_TC_BAD_LEN);
        assert(piano_dev_tc_parse_hash(lower, 0, out, NULL) == PIANO_DEV_TC_BAD_LEN);

        /* bad characters, at both nibble positions, with the offset the kernel prints */
        char buf[41];
        memcpy(buf, lower, 40);
        buf[5] = 'g';
        assert(piano_dev_tc_parse_hash(buf, 40, out, &bad_at) == PIANO_DEV_TC_BAD_HEX);
        assert(bad_at == 5);
        buf[5] = lower[5];
        buf[11] = '-';
        assert(piano_dev_tc_parse_hash(buf, 40, out, &bad_at) == PIANO_DEV_TC_BAD_HEX);
        assert(bad_at == 11);
        buf[11] = lower[11];
        buf[39] = ' ';
        assert(piano_dev_tc_parse_hash(buf, 40, out, &bad_at) == PIANO_DEV_TC_BAD_HEX);
        assert(bad_at == 39);
        buf[39] = lower[39];
        assert(piano_dev_tc_parse_hash(buf, 40, out, &bad_at) == PIANO_DEV_TC_OK);
        assert(piano_dev_tc_nibble('G') == -1 && piano_dev_tc_nibble('F') == 15 &&
            piano_dev_tc_nibble('f') == 15 && piano_dev_tc_nibble('9') == 9);
}

/* a hash from the index, lowercase hex */
static void
hash_of(unsigned i, char out[PIANO_DEV_TC_HEX_LEN + 1])
{
        for (size_t k = 0; k < PIANO_DEV_TC_HASH_LEN; k++) {
                snprintf(out + 2 * k, 3, "%02x", (unsigned)(i * 7 + k * 3) & 0xff);
        }
        out[PIANO_DEV_TC_HEX_LEN] = '\0';
}

/* lookup hit and miss, duplicate without consuming a slot, the full table at 64 */
static void
check_table(void)
{
        struct piano_dev_tc_table t;
        memset(&t, 0, sizeof(t));

        char a[PIANO_DEV_TC_HEX_LEN + 1], b[PIANO_DEV_TC_HEX_LEN + 1], up[PIANO_DEV_TC_HEX_LEN + 1];
        hash_of(1, a);
        hash_of(2, b);

        uint8_t ha[PIANO_DEV_TC_HASH_LEN], hb[PIANO_DEV_TC_HASH_LEN];
        assert(piano_dev_tc_parse_hash(a, 40, ha, NULL) == PIANO_DEV_TC_OK);
        assert(piano_dev_tc_parse_hash(b, 40, hb, NULL) == PIANO_DEV_TC_OK);

        assert(t.count == 0);
        assert(piano_dev_tc_find(&t, ha) == -1);                  /* miss on the empty table */

        assert(piano_dev_tc_append(&t, ha) == PIANO_DEV_TC_OK);   /* add 1/64 */
        assert(t.count == 1);
        assert(piano_dev_tc_find(&t, ha) == 0);                   /* hit */
        assert(piano_dev_tc_find(&t, hb) == -1);                  /* still a miss */

        assert(piano_dev_tc_append(&t, ha) == PIANO_DEV_TC_DUP);  /* the same hash again */
        assert(t.count == 1);                                     /* no slot consumed */
        /* the same hash in upper case is the same bytes: refused as a duplicate too */
        for (size_t k = 0; k < PIANO_DEV_TC_HEX_LEN; k++) {
                up[k] = (a[k] >= 'a') ? (char)(a[k] - 'a' + 'A') : a[k];
        }
        uint8_t hup[PIANO_DEV_TC_HASH_LEN];
        assert(piano_dev_tc_parse_hash(up, 40, hup, NULL) == PIANO_DEV_TC_OK);
        assert(piano_dev_tc_append(&t, hup) == PIANO_DEV_TC_DUP);
        assert(t.count == 1);

        assert(piano_dev_tc_append(&t, hb) == PIANO_DEV_TC_OK);   /* add 2/64 */
        assert(t.count == 2);
        assert(piano_dev_tc_find(&t, hb) == 1);

        /* fill the table: entries 3..64 all take a slot, 64/64 */
        for (unsigned i = 3; i <= PIANO_DEV_TC_MAX; i++) {
                char hexv[PIANO_DEV_TC_HEX_LEN + 1];
                uint8_t h[PIANO_DEV_TC_HASH_LEN];
                hash_of(i, hexv);
                assert(piano_dev_tc_parse_hash(hexv, 40, h, NULL) == PIANO_DEV_TC_OK);
                assert(piano_dev_tc_append(&t, h) == PIANO_DEV_TC_OK);
                assert(t.count == i);
        }
        assert(t.count == PIANO_DEV_TC_MAX);

        /* the 65th is refused and the table stays at 64; a duplicate of a full table is refused full */
        char extra[PIANO_DEV_TC_HEX_LEN + 1];
        uint8_t he[PIANO_DEV_TC_HASH_LEN];
        hash_of(PIANO_DEV_TC_MAX + 1, extra);
        assert(piano_dev_tc_parse_hash(extra, 40, he, NULL) == PIANO_DEV_TC_OK);
        assert(piano_dev_tc_append(&t, he) == PIANO_DEV_TC_FULL);
        assert(t.count == PIANO_DEV_TC_MAX);
        assert(piano_dev_tc_append(&t, ha) == PIANO_DEV_TC_FULL);

        /* every entry of the full table is found; the extra is not */
        for (unsigned i = 1; i <= PIANO_DEV_TC_MAX; i++) {
                char hexv[PIANO_DEV_TC_HEX_LEN + 1];
                uint8_t h[PIANO_DEV_TC_HASH_LEN];
                hash_of(i, hexv);
                assert(piano_dev_tc_parse_hash(hexv, 40, h, NULL) == PIANO_DEV_TC_OK);
                assert(piano_dev_tc_find(&t, h) == (int)(i - 1));
        }
        assert(piano_dev_tc_find(&t, he) == -1);
}

/* the read-only rendering: pinned byte for byte, and the truncation rule */
static void
check_format(void)
{
        struct piano_dev_tc_table t;
        memset(&t, 0, sizeof(t));
        char buf[4096];

        const char *head = "piano-dev-trustcache: 0/64 entries (append-only until reboot)\n";
        assert(piano_dev_tc_format(&t, buf, sizeof(buf)) == strlen(head));
        assert(strcmp(buf, head) == 0);

        char a[PIANO_DEV_TC_HEX_LEN + 1], b[PIANO_DEV_TC_HEX_LEN + 1];
        uint8_t ha[PIANO_DEV_TC_HASH_LEN], hb[PIANO_DEV_TC_HASH_LEN];
        hash_of(1, a);
        hash_of(2, b);
        piano_dev_tc_parse_hash(a, 40, ha, NULL);
        piano_dev_tc_parse_hash(b, 40, hb, NULL);
        piano_dev_tc_append(&t, ha);
        piano_dev_tc_append(&t, hb);

        char want[4096];
        snprintf(want, sizeof(want),
            "piano-dev-trustcache: 2/64 entries (append-only until reboot)\n  %s\n  %s\n", a, b);
        const size_t used = piano_dev_tc_format(&t, buf, sizeof(buf));
        assert(used == strlen(want));
        assert(strcmp(buf, want) == 0);
        assert(buf[used] == '\0');

        /* too small for the whole rendering: (size_t)-1, never a partial line */
        assert(piano_dev_tc_format(&t, buf, strlen(want)) == (size_t)-1);     /* the NUL needs one more */
        assert(piano_dev_tc_format(&t, buf, strlen(want) + 1) == strlen(want));   /* fits exactly */
        assert(piano_dev_tc_format(&t, buf, 60) == (size_t)-1);              /* even the header alone does not fit */
}

/* the add racing the lookup under the lock, on real threads (the mutex stands in for the
 * kernel's lck_mtx: the table's append-only mutation and every lookup happen under it) */
struct racer {
        unsigned id;
        unsigned adds_ok;
        unsigned dups;
        unsigned hits, misses;
};

static struct piano_dev_tc_table race_table;
static pthread_mutex_t race_lock = PTHREAD_MUTEX_INITIALIZER;

static void *
adder(void *arg)
{
        struct racer *r = arg;
        for (unsigned i = r->id; i < PIANO_DEV_TC_MAX; i += 8) {
                char hexv[PIANO_DEV_TC_HEX_LEN + 1];
                uint8_t h[PIANO_DEV_TC_HASH_LEN];
                hash_of(i + 1, hexv);
                piano_dev_tc_parse_hash(hexv, 40, h, NULL);
                pthread_mutex_lock(&race_lock);
                const int v = piano_dev_tc_append(&race_table, h);
                pthread_mutex_unlock(&race_lock);
                assert(v == PIANO_DEV_TC_OK);
                r->adds_ok++;
                /* racing the same hash from this thread: refused, no slot. The bounds check runs
                 * first, so once every thread has added its hashes the re-add is refused full;
                 * before that it is refused as a duplicate. Both refusals consume nothing. */
                pthread_mutex_lock(&race_lock);
                const int again = piano_dev_tc_append(&race_table, h);
                pthread_mutex_unlock(&race_lock);
                assert(again == PIANO_DEV_TC_DUP || again == PIANO_DEV_TC_FULL);
                r->dups++;
        }
        return NULL;
}

static void *
looker(void *arg)
{
        struct racer *r = arg;
        char hexv[PIANO_DEV_TC_HEX_LEN + 1];
        uint8_t h[PIANO_DEV_TC_HASH_LEN], miss[PIANO_DEV_TC_HASH_LEN];
        hash_of(PIANO_DEV_TC_MAX + 100, hexv);          /* never added: a permanent miss */
        piano_dev_tc_parse_hash(hexv, 40, miss, NULL);
        for (unsigned round = 0; round < 200; round++) {
                for (unsigned i = 1; i <= PIANO_DEV_TC_MAX; i++) {
                        hash_of(i, hexv);
                        piano_dev_tc_parse_hash(hexv, 40, h, NULL);
                        pthread_mutex_lock(&race_lock);
                        const int found = piano_dev_tc_find(&race_table, h);
                        const int absent = piano_dev_tc_find(&race_table, miss);
                        pthread_mutex_unlock(&race_lock);
                        /* append-only under the lock: an added hash is found from its add on,
                         * and the never-added hash is never found */
                        assert(absent == -1);
                        if (found >= 0) {
                                r->hits++;
                        } else {
                                r->misses++;
                        }
                }
        }
        return NULL;
}

static void
check_threads(void)
{
        pthread_t adders[8], lookers[8];
        struct racer ar[8], lr[8];

        memset(&race_table, 0, sizeof(race_table));
        for (unsigned i = 0; i < 8; i++) {
                ar[i] = (struct racer){ .id = i };
                lr[i] = (struct racer){ .id = i };
                assert(pthread_create(&adders[i], NULL, adder, &ar[i]) == 0);
                assert(pthread_create(&lookers[i], NULL, looker, &lr[i]) == 0);
        }
        for (unsigned i = 0; i < 8; i++) {
                pthread_join(adders[i], NULL);
                pthread_join(lookers[i], NULL);
        }

        assert(race_table.count == PIANO_DEV_TC_MAX);   /* every distinct hash took exactly one slot */
        unsigned ok = 0, dups = 0;
        for (unsigned i = 0; i < 8; i++) {
                ok += ar[i].adds_ok;
                dups += ar[i].dups;
        }
        assert(ok == PIANO_DEV_TC_MAX);                 /* 64 adds, each one slot */
        assert(dups == PIANO_DEV_TC_MAX);               /* 64 refused duplicates, no slots */
        unsigned hits = 0;
        for (unsigned i = 0; i < 8; i++) {
                hits += lr[i].hits;
        }
        assert(hits > 0);                               /* the lookups saw the adds land */
        printf("threads: %u adds, %u refused duplicates, %u lookup hits on 64 entries\n", ok, dups, hits);
}

int
main(void)
{
        check_pinned_lines();
        check_parse();
        check_table();
        check_format();
        check_threads();
        printf("test_piano_dev_trustcache_policy: all checks passed\n");
        return 0;
}
