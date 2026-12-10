// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PIANO_NVRAM_DISK_H
#define PIANO_NVRAM_DISK_H
#include "PianoNvram.h"

// Binding uses the on-disk byte order of GPT GUIDs. The Data header's seed,
// page count, LBA and generation identify the overlay even after flatten.
typedef struct {
    pn64 first, last, nvram;
    unsigned role; // 1 linux_data, 2 macos_data
} PnExtent;

typedef struct {
    pn64 first, blocks;
    pn8 guid[16];
} PnEsp;

typedef int (*PnReadDisk)(void *, pn64, unsigned, void *);

static inline int pn_bind_valid(const pn8 *bind)
{
    return PN_EQUAL(bind, PN_MAP_MAGIC, 8) && !pn_zero(bind + 8, 16) && !pn_zero(bind + 24, 16) &&
           !pn_zero(bind + 40, 32) && pn_get64(bind + 72) > 1 && pn_get64(bind + 72) <= 0xffffffffu &&
           pn_get64(bind + 80) && pn_get64(bind + 80) <= 0xffffffffu;
}

static inline pn64 pn_window_blocks(pn64 pages)
{
    return 1 + pages + (pages + 32767) / 32768;
}

static inline pn64 pn_reserve(const pn8 *bind, const PnExtent *part)
{
    pn64 dataFirst = pn_get64(bind + 72), blocks = pn_window_blocks(pn_get64(bind + 80));
    if (dataFirst < part->first || dataFirst > part->last || blocks > part->last + 1 - dataFirst) return 0;
    return part->last + 1 - dataFirst - blocks;
}

static inline int pn_data_header(const pn8 *h, const pn8 *bind)
{
    return PN_EQUAL(h, "SHNGDATA", 8) && pn_get32(h + 8) == 1 && pn_get32(h + 12) == 64 &&
           pn_get64(h + 16) == pn_get64(bind + 80) && PN_EQUAL(h + 24, bind + 40, 32) &&
           pn_get32(h + 56) == pn_get32(bind + 88) && pn_get32(h + 60) == pn_ieee(h, 60, 0) &&
           PN_EQUAL(h + 64, "SHNGEXT1", 8) && (pn_get32(h + 72) & 2) &&
           pn_get64(h + 88) == pn_get64(bind + 72) &&
           pn_get32(h + 124) == pn_ieee(h + 64, 60, pn_ieee(h, 60, 0));
}

typedef struct {
    pn64 first, last, other, entries;
    pn32 count, size, crc;
} PnGpt;

static inline int pn_gpt_header(PnReadDisk read, void *ctx, const pn8 *bind, pn64 at,
                                pn8 *buf, PnGpt *gpt)
{
    if (!read(ctx, at, 1, buf) || !PN_EQUAL(buf, "EFI PART", 8) || pn_get64(buf + 24) != at ||
        !PN_EQUAL(buf + 56, bind + 8, 16)) return 0;
    pn32 length = pn_get32(buf + 12), crc = pn_get32(buf + 16);
    if (length < 92 || length > PN_BLOCK) return 0;
    pn_put32(buf + 16, 0);
    if (crc != pn_ieee(buf, length, 0)) return 0;
    gpt->other = pn_get64(buf + 32);
    gpt->first = pn_get64(buf + 40);
    gpt->last = pn_get64(buf + 48);
    gpt->entries = pn_get64(buf + 72);
    gpt->count = pn_get32(buf + 80);
    gpt->size = pn_get32(buf + 84);
    gpt->crc = pn_get32(buf + 88);
    // Entry strides must fit inside the block reader, including entries
    // carrying optional data following the standard 128-byte fields.
    return gpt->other <= 0xffffffffu && gpt->last <= 0xffffffffu && gpt->first >= 2 &&
           gpt->first <= gpt->last && gpt->count && gpt->count <= 512 &&
           gpt->size >= 128 && gpt->size <= PN_BLOCK && !(gpt->size & (gpt->size - 1));
}

static inline int pn_gpt_name(const pn8 *e, const char *name)
{
    unsigned i = 0;
    for (; i < 36 && name[i]; ++i)
        if (e[56 + i * 2] != (pn8)name[i] || e[57 + i * 2]) return 0;
    return i == 36 ? !name[i] : !(e[56 + i * 2] | e[57 + i * 2]);
}

static inline int pn_gpt_table(PnReadDisk read, void *ctx, const PnGpt *gpt, const pn8 *bind,
                               const PnEsp *esp, pn8 *buf, PnExtent *part)
{
    static const pn8 basic[] = {0xa2,0xa0,0xd0,0xeb,0xe5,0xb9,0x33,0x44,0x87,0xc0,0x68,0xb6,0xb7,0x26,0x99,0xc7};
    static const pn8 linuxFs[] = {0xaf,0x3d,0xc6,0x0f,0x83,0x84,0x72,0x47,0x8e,0x79,0x3d,0x69,0xd8,0x47,0x7d,0xe4};
    static const pn8 espType[] = {0x28,0x73,0x2a,0xc1,0x1f,0xf8,0xd2,0x11,0xba,0x4b,0x00,0xa0,0xc9,0x3e,0xc9,0x3b};
    unsigned perBlock = PN_BLOCK / gpt->size, dataOwners = 0, espOwners = 0, roleMatches = 0;
    pn32 crc = 0;
    PN_ZERO(part, sizeof(*part));
    for (unsigned index = 0; index < gpt->count;) {
        unsigned take = gpt->count - index;
        if (take > perBlock) take = perBlock;
        if (!read(ctx, gpt->entries + index / perBlock, 1, buf)) return 0;
        crc = pn_ieee(buf, take * gpt->size, crc);
        for (unsigned i = 0; i < take; ++i, ++index) {
            const pn8 *e = buf + i * gpt->size;
            if (pn_zero(e, 16)) continue;
            pn64 first = pn_get64(e + 32), last = pn_get64(e + 40);
            if (first < gpt->first || last < first || last > gpt->last) return 0;
            unsigned role = pn_gpt_name(e, "linux_data") ? 1u : pn_gpt_name(e, "macos_data") ? 2u : 0u;
            if (role) roleMatches += role == 1 ? 1u : 1u << 16;
            pn64 dataFirst = pn_get64(bind + 72);
            if (first <= dataFirst && dataFirst <= last) ++dataOwners;
            if (esp && first <= esp->first && esp->first <= last) {
                if (index < 33 || !PN_EQUAL(e, espType, 16) || !PN_EQUAL(e + 16, esp->guid, 16) ||
                    first != esp->first || last - first + 1 != esp->blocks) return 0;
                ++espOwners;
            }
            if (!PN_EQUAL(e + 16, bind + 24, 16)) continue;
            if (index < 33 || !role || part->role ||
                (!PN_EQUAL(e, basic, 16) && !PN_EQUAL(e, linuxFs, 16))) return 0;
            part->first = first;
            part->last = last;
            part->role = role;
        }
    }
    if (crc != gpt->crc || dataOwners != 1 || (esp && espOwners != 1) || !part->role ||
        (part->role == 1 ? roleMatches & 0xffffu : roleMatches >> 16) != 1 ||
        pn_reserve(bind, part) < PN_TAIL_GUARD + PN_BLOCKS) return 0;
    part->nvram = part->last + 1 - PN_TAIL_GUARD - PN_BLOCKS;
    // The Data anchor and the NVRAM end need not be in the same other GPT
    // entry. Test the actual write range against every other entry as well.
    for (unsigned index = 0; index < gpt->count;) {
        unsigned take = gpt->count - index;
        if (take > perBlock) take = perBlock;
        if (!read(ctx, gpt->entries + index / perBlock, 1, buf)) return 0;
        for (unsigned i = 0; i < take; ++i, ++index) {
            const pn8 *e = buf + i * gpt->size;
            if (!pn_zero(e, 16) && !PN_EQUAL(e + 16, bind + 24, 16) &&
                pn_get64(e + 32) < part->nvram + PN_BLOCKS && pn_get64(e + 40) >= part->nvram) return 0;
        }
    }
    return 1;
}

static inline int pn_find_extent(PnReadDisk read, void *ctx, const pn8 *bind, const PnEsp *esp,
                                 pn64 diskLast, pn8 *buf, PnExtent *part)
{
    PnGpt main, backup;
    PnExtent other;
    if (!pn_bind_valid(bind) || !pn_gpt_header(read, ctx, bind, 1, buf, &main)) return 0;
    pn64 blocks = ((pn64)main.count * main.size + PN_BLOCK - 1) / PN_BLOCK;
    if (main.entries < 2 || main.entries >= main.first || blocks > main.first - main.entries ||
        main.other <= main.last || main.other - main.last <= blocks ||
        (diskLast && main.other != diskLast) ||
        !pn_gpt_header(read, ctx, bind, main.other, buf, &backup) || backup.other != 1 ||
        backup.first != main.first || backup.last != main.last || backup.crc != main.crc ||
        backup.count != main.count || backup.size != main.size ||
        backup.entries <= main.last || backup.entries > main.other - blocks) return 0;
    return pn_gpt_table(read, ctx, &main, bind, esp, buf, part) &&
           pn_gpt_table(read, ctx, &backup, bind, esp, buf, &other) &&
           part->first == other.first && part->last == other.last && part->role == other.role &&
           read(ctx, pn_get64(bind + 72), 1, buf) && pn_data_header(buf, bind);
}
#endif
