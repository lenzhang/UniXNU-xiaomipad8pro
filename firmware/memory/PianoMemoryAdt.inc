// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: DarwinBundle.c and DarwinBundle.h. Prepare the copy before
// DarwinBoot collects offsets. A property insertion moves following children.
enum { DARWIN_ADT_EXTRA_BYTES = 8192, PIANO_MENU_BYTES = 192 };

static UINT32 darwin_le32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static VOID darwin_put_le32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)v;
    p[1] = (UINT8)(v >> 8);
    p[2] = (UINT8)(v >> 16);
    p[3] = (UINT8)(v >> 24);
}

static BOOLEAN darwin_adt_prop(const UINT8 *t, UINTN n, UINTN pos, UINTN *vl, UINTN *pad)
{
    if (pos + 36U > n) return FALSE;
    UINTN l = darwin_le32(t + pos + 32U), p = (l + 3U) & ~(UINTN)3U;
    if (l > n - pos - 36U || p > n - pos - 36U) return FALSE;
    *vl = l;
    *pad = p;
    return TRUE;
}

static BOOLEAN darwin_adt_skip_node(const UINT8 *t, UINTN n, UINTN *pos, UINTN depth)
{
    if (depth > 64U || *pos > n || n - *pos < 8U) return FALSE;
    UINTN props = darwin_le32(t + *pos);
    UINTN children = darwin_le32(t + *pos + 4U);
    *pos += 8U;
    UINTN pl, pad;
    for (UINTN i = 0; i < props; ++i) {
        if (!darwin_adt_prop(t, n, *pos, &pl, &pad)) return FALSE;
        *pos += 36U + pad;
    }
    for (UINTN i = 0; i < children; ++i) {
        if (!darwin_adt_skip_node(t, n, pos, depth + 1U)) return FALSE;
    }
    return TRUE;
}

static BOOLEAN darwin_adt_set_node_property(UINT8 *t, UINTN *tlen, UINTN cap, UINTN node_off,
                                            const CHAR8 *key, const UINT8 *val, UINTN vlen)
{
    UINTN klen = 0, pl, pad;
    if (!t || !tlen || !key || (!val && vlen)) return FALSE;
    while (key[klen] && klen < 32U) ++klen;
    if (!klen || klen >= 32U || *tlen > cap || node_off > *tlen || *tlen - node_off < 8U || vlen > cap)
        return FALSE;
    UINTN props = darwin_le32(t + node_off), np = (vlen + 3U) & ~(UINTN)3U;
    UINTN old_span = 0, new_span = 36U + np, pos = node_off + 8U;
    for (UINTN i = 0; i < props; ++i) {
        if (!darwin_adt_prop(t, *tlen, pos, &pl, &pad)) return FALSE;
        if (!CompareMem(t + pos, key, klen + 1U)) {
            old_span = 36U + pad;
            break;
        }
        pos += 36U + pad;
    }
    if (new_span > old_span && new_span - old_span > cap - *tlen) return FALSE;
    if (new_span != old_span) CopyMem(t + pos + new_span, t + pos + old_span, *tlen - (pos + old_span));
    ZeroMem(t + pos, new_span);
    CopyMem(t + pos, key, klen);
    darwin_put_le32(t + pos + 32U, (UINT32)vlen);
    if (vlen) CopyMem(t + pos + 36U, val, vlen);
    if (!old_span) darwin_put_le32(t + node_off, (UINT32)(props + 1U));
    *tlen = *tlen - old_span + new_span;
    return TRUE;
}

// Locate direct children only. The regular AdtNode walker will check all
// payload offsets after the complete set of memory properties is in place.
static BOOLEAN piano_child(UINT8 *t, UINTN n, const CHAR8 *name, UINTN bytes, UINTN *off)
{
    if (n < 8U) return FALSE;
    UINTN props = darwin_le32(t), children = darwin_le32(t + 4U), pos = 8U, pl, pad;
    *off = MAX_UINTN;
    for (UINTN i = 0; i < props; ++i) {
        if (!darwin_adt_prop(t, n, pos, &pl, &pad)) return FALSE;
        pos += 36U + pad;
    }
    for (UINTN c = 0; c < children; ++c) {
        if (n - pos < 8U) return FALSE;
        UINTN cprops = darwin_le32(t + pos), scan = pos + 8U;
        for (UINTN i = 0; i < cprops; ++i) {
            if (!darwin_adt_prop(t, n, scan, &pl, &pad)) return FALSE;
            if (!CompareMem(t + scan, "name", 5U) && pl == bytes && !CompareMem(t + scan + 36U, name, bytes)) {
                if (*off != MAX_UINTN) return FALSE;
                *off = pos;
            }
            scan += 36U + pad;
        }
        if (!darwin_adt_skip_node(t, n, &pos, 1U)) return FALSE;
    }
    return pos == n;
}

static BOOLEAN PianoMemoryAdt(UINT8 *tree, UINTN *size, UINTN cap)
{
    static const struct { const CHAR8 *key; UINTN bytes; } slots[] = {
        {"dram-base", 8}, {"dram-size", 8}, {"darwinboot-memory-size", 8},
        {"darwinboot-dram-banks", 16 * MEMORY_PLAN_MAX_BANKS},
        {"darwinboot-memory-excluded", 16 * MEMORY_PLAN_MAX_EXCLUDED},
        {"darwinboot-memory-outside", 16 * MEMORY_PLAN_MAX_OUTSIDE},
        {"darwinboot-memory-outside-kept", 16 * MEMORY_PLAN_MAX_KEPT},
        {"piano-memory-plan", MEMORY_PLAN_SUMMARY_BYTES}, {"piano-inherited-dma", 4},
        {"gunyah-resource-manager", EM_GUNYAH_RM_BYTES},
        {"piano-menu", PIANO_MENU_BYTES}
    };
    static const UINT8 zero[16 * MEMORY_PLAN_MAX_OUTSIDE] = {0};
    UINTN chosen, pram;
    if (*size > cap || !piano_child(tree, *size, "chosen", 7, &chosen) || chosen == MAX_UINTN) return FALSE;
    for (UINTN i = 0; i < ARRAY_SIZE(slots); ++i) {
        if (!darwin_adt_set_node_property(tree, size, cap, chosen, slots[i].key, zero, slots[i].bytes)) return FALSE;
    }
    if (!piano_child(tree, *size, "pram", 5, &pram)) return FALSE;
    if (pram == MAX_UINTN) {
        if (cap - *size < 8) return FALSE;
        pram = *size;
        ZeroMem(tree + pram, 8);
        *size += 8;
        darwin_put_le32(tree + 4, darwin_le32(tree + 4) + 1);
        if (!darwin_adt_set_node_property(tree, size, cap, pram, "name", (const UINT8 *)"pram", 5)) return FALSE;
    }
    return darwin_adt_set_node_property(tree, size, cap, pram, "reg", zero, 16);
}

// PianoGunyah speaks to the hypervisor's resource manager over the queues that only the live tree names. Without them the slot stays
// zero, and there are no virtual machines. (Unused in the installer, which only sizes the tree.)
static VOID __attribute__((unused)) PianoGunyahAdt(UINT8 *tree, UINTN *size, UINTN cap, const VOID *fdt, UINTN fdt_bytes)
{
    UINT8 queues[EM_GUNYAH_RM_BYTES];
    UINTN chosen;
    if (fdt && em_find_gunyah_rm(fdt, fdt_bytes, queues) && piano_child(tree, *size, "chosen", 7, &chosen) && chosen != MAX_UINTN)
        darwin_adt_set_node_property(tree, size, cap, chosen, "gunyah-resource-manager", queues, sizeof(queues));
}

// How touch and the cover's keyboard did in the start menu, for macOS (docs/uefi-keyboard-input-analysis.md): UniXNULib's line of
// text, NUL-terminated. The slot stays zero without a menu. (Unused in the installer, as above.)
static VOID __attribute__((unused)) PianoMenuAdt(UINT8 *tree, UINTN *size, UINTN cap, const CHAR8 *text)
{
    UINT8 line[PIANO_MENU_BYTES] = {0};
    UINTN chosen;
    for (UINTN i = 0; i < sizeof(line) - 1U && text[i] >= ' ' && text[i] <= '~'; ++i) line[i] = (UINT8)text[i];
    if (piano_child(tree, *size, "chosen", 7, &chosen) && chosen != MAX_UINTN)
        darwin_adt_set_node_property(tree, size, cap, chosen, "piano-menu", line, sizeof(line));
}
