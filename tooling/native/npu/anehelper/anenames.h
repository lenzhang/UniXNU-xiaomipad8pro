// SPDX-License-Identifier: BSD-2-Clause-Patent
// Names of a client's file, each with a number: the one table of all readers. The order of the slots depends on a key that
// nobody outside knows (SipHash-1-3), so that a file cannot be made whose names all fall on one slot.
#ifndef PIANO_ANENAMES_H
#define PIANO_ANENAMES_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const char *name; uint32_t len; int number; } ANSlot;        // name NULL: free. The text stays the caller's.
typedef struct { uint64_t key[2]; ANSlot *slot; uint32_t cap, used; } ANNames;       // all zero: empty
enum { kANFirst = 256, kANProbes = 1000 };     // probes: with a random key and half of the slots free no search comes near it

static inline uint64_t an_hash(const uint64_t key[2], const char *s, size_t n)
{
#define ROT(x, b) ((x) << (b) | (x) >> (64 - (b)))
#define ROUND (a += b, c += d, b = ROT(b, 13) ^ a, d = ROT(d, 16) ^ c, a = ROT(a, 32), c += b, a += d, b = ROT(b, 17) ^ c, d = ROT(d, 21) ^ a, c = ROT(c, 32))
    uint64_t a = key[0] ^ 0x736f6d6570736575ull, b = key[1] ^ 0x646f72616e646f6dull, c = key[0] ^ 0x6c7967656e657261ull, d = key[1] ^ 0x7465646279746573ull, w;
    size_t at = 0;
    for (; n - at >= 8; at += 8) { memcpy(&w, s + at, 8); d ^= w; ROUND; a ^= w; }
    w = (uint64_t)n << 56;
    memcpy(&w, s + at, n - at);                                               // little endian: the length stays in the top byte
    d ^= w; ROUND; a ^= w;
    c ^= 0xff; ROUND; ROUND; ROUND;
    return a ^ b ^ c ^ d;
#undef ROUND
#undef ROT
}

// The slot of a name, or the free one where it belongs. NULL: no such place within the bound.
static inline ANSlot *an_slot(const ANNames *t, const char *s, size_t n)
{
    for (uint32_t i = (uint32_t)an_hash(t->key, s, n) & (t->cap - 1), k = 0; k < kANProbes && k < t->cap; i = (i + 1) & (t->cap - 1), k++)
        if (!t->slot[i].name || (t->slot[i].len == n && !memcmp(t->slot[i].name, s, n))) return &t->slot[i];
    return NULL;
}

// The number of a name, or -1.
static inline int an_get(const ANNames *t, const char *s, size_t n)
{
    const ANSlot *at = t->used ? an_slot(t, s, n) : NULL;
    return at && at->name ? at->number : -1;
}

// Gives a name its number, a known one a new one. 0, or -1: out of memory.
static inline int an_put(ANNames *t, const char *s, size_t n, int number)
{
    if (n > UINT32_MAX) return -1;
    if ((t->used + 1) * 2 > t->cap) {
        ANNames more = {.cap = t->cap ? t->cap * 2 : kANFirst, .used = t->used};
        if (more.cap > 1u << 30 || !(more.slot = calloc(more.cap, sizeof *more.slot))) return -1;
        arc4random_buf(more.key, sizeof more.key);
        for (uint32_t i = 0; i < t->cap; i++) if (t->slot[i].name) {
            ANSlot *to = an_slot(&more, t->slot[i].name, t->slot[i].len);
            if (!to) { free(more.slot); return -1; }
            *to = t->slot[i];
        }
        free(t->slot);
        *t = more;
    }
    ANSlot *at = an_slot(t, s, n);
    if (!at) return -1;
    t->used += !at->name;
    *at = (ANSlot){s, (uint32_t)n, number};
    return 0;
}

static inline void an_free(ANNames *t) { free(t->slot); *t = (ANNames){0}; }
#endif
