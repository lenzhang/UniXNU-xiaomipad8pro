// SPDX-License-Identifier: BSD-2-Clause-Patent
// Freestanding live ABL FDT memory-layout parser and UEFI memory-map planner.
// Origin: yzddmr6/onepluspad-2pro-macos, boot/darwin/ErhaiMemoryFdt.c (see UPSTREAM).
#include "PianoBoard.h"

#define EM_MAX_TEMP      256U
#define EM_MAX_DEPTH     16U
#define EM_MAX_WALK_DEPTH 256U
#define EM_FDT_MAGIC     0xd00dfeedU
#define EM_FDT_BEGIN     1U
#define EM_FDT_END_NODE  2U
#define EM_FDT_PROP      3U
#define EM_FDT_NOP       4U
#define EM_FDT_END       9U
#define EM_LOW_LIMIT     0x100000000ULL
#define EM_MAIN_ALIGN    (2ULL << 20)

static em_u32 em_be32(const em_u8 *p)
{
    return ((em_u32)p[0] << 24) | ((em_u32)p[1] << 16) | ((em_u32)p[2] << 8) | (em_u32)p[3];
}

static em_u64 em_be64(const em_u8 *p)
{
    return ((em_u64)em_be32(p) << 32) | (em_u64)em_be32(p + 4);
}

static void em_zero_bytes(void *dst, em_size n)
{
    volatile em_u8 *p = (volatile em_u8 *)dst;
    for (em_size i = 0; i < n; ++i) p[i] = 0;
}

static int em_streq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static int em_is_region_prop(const char *name)
{
    static const char prefix[] = "region";
    for (em_u32 i = 0; i < 6U; ++i) {
        if (name[i] != prefix[i]) return 0;
    }
    if (name[6] < '0' || name[6] > '9') return 0;
    for (em_u32 i = 7U; name[i] != '\0'; ++i) {
        if (name[i] < '0' || name[i] > '9') return 0;
    }
    return 1;
}

static int em_status_is_okay(const em_u8 *data, em_u32 len)
{
    while (len > 0U && data[len - 1U] == 0U) --len;
    if (len == 2U && data[0] == 'o' && data[1] == 'k') return 1;
    if (len == 4U && data[0] == 'o' && data[1] == 'k' && data[2] == 'a' && data[3] == 'y') return 1;
    return 0;
}

static int em_is_memory_device_type(const em_u8 *data, em_u32 len)
{
    return len == 7U && data[0] == 'm' && data[1] == 'e' && data[2] == 'm' &&
           data[3] == 'o' && data[4] == 'r' && data[5] == 'y' && data[6] == '\0';
}

// The reserved-memory "mpss" / "mpss@<address>" (the modem's own load area, UniXNU tree) and ABL's stock
// "mpss_region@<hex>" (one to sixteen hex digits). Same names as DarwinBoot 0006's mp_mpss_name/mp_mpss_stock_name.
static int em_mpss_name(const char *p)
{
    return p[0] == 'm' && p[1] == 'p' && p[2] == 's' && p[3] == 's' && (p[4] == '\0' || p[4] == '@');
}

static int em_mpss_stock_name(const char *p)
{
    static const char prefix[] = "mpss_region@";
    em_u32 i = 0U;
    for (; prefix[i] != '\0'; ++i) {
        if (p[i] != prefix[i]) return 0;
    }
    em_u32 digits = 0U;
    for (;; ++i) {
        char c = p[i];
        int hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
        if (!hex) break;
        if (++digits > 16U) return 0;
    }
    return digits != 0U && p[i] == '\0';
}

// An exact NUL-terminated FDT string (0006's mp_value_string): "okay" and "disabled" status spellings.
static int em_value_string(const em_u8 *data, em_u32 len, const char *s)
{
    em_u32 i = 0U;
    for (; s[i] != '\0'; ++i) {
        if (i >= len || data[i] != (em_u8)s[i]) return 0;
    }
    return i + 1U == len && data[i] == '\0';
}

static void em_mpss_copy_name(char out[32], const char *name)
{
    em_u32 i = 0U;
    while (i < 31U && name[i] != '\0') { out[i] = name[i]; ++i; }
    out[i] = '\0';
}

static void em_sort_ranges(struct em_range *arr, em_u32 n)
{
    for (em_u32 i = 1U; i < n; ++i) {
        struct em_range key = arr[i];
        em_u32 j = i;
        while (j > 0U && (arr[j - 1U].start > key.start ||
                          (arr[j - 1U].start == key.start && arr[j - 1U].end > key.end))) {
            arr[j] = arr[j - 1U];
            --j;
        }
        arr[j] = key;
    }
}

static em_u32 em_merge_ranges(struct em_range *arr, em_u32 n)
{
    em_sort_ranges(arr, n);
    em_u32 out = 0U;
    for (em_u32 i = 0U; i < n; ++i) {
        if (arr[i].start >= arr[i].end) continue;
        if (out > 0U && arr[i].start <= arr[out - 1U].end) {
            if (arr[i].end > arr[out - 1U].end) arr[out - 1U].end = arr[i].end;
        } else {
            arr[out++] = arr[i];
        }
    }
    return out;
}

// Ranges and holes must already be sorted and merged (disjoint).
static em_u32 em_subtract_sorted(
    const struct em_range *ranges, em_u32 r_count,
    const struct em_range *holes, em_u32 h_count,
    struct em_range *out, em_u32 out_cap)
{
    em_u32 out_n = 0U;
    for (em_u32 i = 0U; i < r_count; ++i) {
        em_u64 a = ranges[i].start;
        em_u64 b = ranges[i].end;
        for (em_u32 j = 0U; j < h_count && a < b; ++j) {
            em_u64 c = holes[j].start;
            em_u64 d = holes[j].end;
            if (d <= a) continue;
            if (c >= b) break;
            if (a < c) {
                if (out_n >= out_cap) return ~0U;
                out[out_n].start = a;
                out[out_n].end = c;
                ++out_n;
            }
            if (d > a) a = d;
        }
        if (a < b) {
            if (out_n >= out_cap) return ~0U;
            out[out_n].start = a;
            out[out_n].end = b;
            ++out_n;
        }
    }
    return out_n;
}

em_u32 em_subtract_single(
    em_u64 start,
    em_u64 end,
    const struct em_range *covered,
    em_u32 covered_count,
    struct em_range *out,
    em_u32 out_cap)
{
    struct em_range holes[EM_MAX_TEMP];
    if (start >= end) return 0U;
    if (covered_count > EM_MAX_TEMP) return ~0U;
    for (em_u32 i = 0U; i < covered_count; ++i) holes[i] = covered[i];
    em_u32 h_n = em_merge_ranges(holes, covered_count);
    struct em_range single = {start, end};
    return em_subtract_sorted(&single, 1U, holes, h_n, out, out_cap);
}

static em_u32 em_intersect_sorted(
    const struct em_range *ranges, em_u32 r_count,
    em_u64 start, em_u64 end,
    struct em_range *out, em_u32 out_cap)
{
    em_u32 out_n = 0U;
    for (em_u32 i = 0U; i < r_count; ++i) {
        em_u64 a = ranges[i].start > start ? ranges[i].start : start;
        em_u64 b = ranges[i].end < end ? ranges[i].end : end;
        if (a < b) {
            if (out_n >= out_cap) return ~0U;
            out[out_n].start = a;
            out[out_n].end = b;
            ++out_n;
        }
    }
    return out_n;
}

static int em_append_pairs(
    const em_u8 *data, em_u32 len,
    struct em_range *dst, em_u32 *count, em_u32 cap)
{
    if (len % 16U != 0U) return 0;
    for (em_u32 off = 0U; off + 16U <= len; off += 16U) {
        em_u64 a = em_be64(data + off);
        em_u64 n = em_be64(data + off + 8U);
        if (n == 0U) continue;
        if (a > ~0ULL - n) return 0;
        if (*count >= cap) return 0;
        dst[*count].start = a;
        dst[*count].end = a + n;
        ++(*count);
    }
    return 1;
}

enum em_node_role {
    EM_NODE_OTHER      = 0,
    EM_NODE_ROOT       = 1,
    EM_NODE_DDR        = 2,
    EM_NODE_RESV_DIR   = 3,
    EM_NODE_RESV_CHILD = 4,
    EM_NODE_TOP_CHILD  = 5,
};

struct em_node_frame {
    em_u32 role;
    em_u32 reg_off;
    em_u32 reg_len;
    const char *name;
    em_u8  has_reg;
    em_u8  status_ok;
    em_u8  have_status;
    em_u8  status_disabled;
    em_u8  status_okay;
    em_u8  modem;
    em_u8  is_memory;
    em_u8  addr_cells_ok;
    em_u8  size_cells_ok;
};

// PIL_MODEM span of the PIL adoption (MemoryPlan.h MEMORY_PLAN_PIL_MODEM_BASE/END): the FDT parser is also compiled alone.
#define EM_PIL_MODEM_BASE 0x89e00000ULL
#define EM_PIL_MODEM_END  0x9b000000ULL

// The reserved-memory child's PIL gate (a) route (DarwinBoot 0006): a plain mpss/mpss@ or stock mpss_region@ node that says
// "disabled", or a stock mpss_region@ node with no status or "okay" ("ok" is not takeable). Only the first route candidate with
// one or two rows inside PIL_MODEM is released into layout.mpss; a second candidate or rows outside the span clear it.
static void em_mpss_route(const struct em_node_frame *f, const em_u8 *blob, em_u32 *candidates,
                          struct em_memory_layout *out)
{
    int plain = em_mpss_name(f->name);
    int stock = em_mpss_stock_name(f->name);
    int route = f->status_disabled ? (plain || stock) : (stock && (!f->have_status || f->status_okay));
    if (!route) return;
    ++(*candidates);
    if (*candidates > 1U) {
        out->mpss_count = 0U;
        out->mpss_unproven = 0U;
        out->mpss_node[0] = '\0';
        return;
    }
    if (f->reg_len == 0U || f->reg_len > 16U * EM_MAX_MPSS || (f->reg_len & 15U) != 0U) return;
    struct em_range rows[EM_MAX_MPSS];
    em_u32 rows_count = 0U;
    for (em_u32 off = 0U; off < f->reg_len; off += 16U) {
        em_u64 base = em_be64(blob + f->reg_off + off);
        em_u64 size = em_be64(blob + f->reg_off + off + 8U);
        if (size == 0U) continue;
        if (rows_count >= EM_MAX_MPSS || base < EM_PIL_MODEM_BASE || base > EM_PIL_MODEM_END ||
            size > EM_PIL_MODEM_END - base) return;
        rows[rows_count].start = base;
        rows[rows_count].end = base + size;
        ++rows_count;
    }
    if (rows_count == 0U) return;
    for (em_u32 i = 0U; i < rows_count; ++i) out->mpss[i] = rows[i];
    out->mpss_count = rows_count;
    out->mpss_unproven = f->status_disabled ? 0U : 1U;
    em_mpss_copy_name(out->mpss_node, f->name);
}

struct em_fdt {
    const em_u8 *blob;
    em_u32 totalsize, off_dt_struct, off_dt_strings, off_mem_rsvmap, size_dt_strings, size_dt_struct;
    em_u32 pos, depth;   // em_fdt_next's place in the structure block
};

// A structure-block token: name is a node's name (BEGIN) or a property's key (PROP, with data and len); depth is the
// depth of the node the token opens, closes or belongs to, 0 for the root.
struct em_fdt_token {
    em_u32 tag, depth, len;
    const char *name;
    const em_u8 *data;
};

static int em_fdt_open(const void *fdt, em_size fdt_cap, struct em_fdt *h)
{
    if (!fdt || fdt_cap < 40U) return 0;
    const em_u8 *blob = (const em_u8 *)fdt;
    if (em_be32(blob) != EM_FDT_MAGIC) return 0;
    h->blob            = blob;
    h->totalsize       = em_be32(blob + 4U);
    h->off_dt_struct   = em_be32(blob + 8U);
    h->off_dt_strings  = em_be32(blob + 12U);
    h->off_mem_rsvmap  = em_be32(blob + 16U);
    h->size_dt_strings = em_be32(blob + 32U);
    h->size_dt_struct  = em_be32(blob + 36U);
    if (h->totalsize < 40U || h->totalsize > EM_MAX_FDT_SIZE || h->totalsize > fdt_cap) return 0;
    if ((h->off_dt_struct & 3U) != 0U || (h->off_mem_rsvmap & 7U) != 0U) return 0;
    if (h->off_dt_struct > h->totalsize || h->size_dt_struct > h->totalsize - h->off_dt_struct) return 0;
    if (h->off_dt_strings > h->totalsize || h->size_dt_strings > h->totalsize - h->off_dt_strings) return 0;
    if (h->off_mem_rsvmap > h->totalsize) return 0;
    h->pos = h->off_dt_struct;
    h->depth = 0U;
    return 1;
}

// The next token after NOPs, checked against the blob's bounds and nesting; 0 for a malformed block or one that ends
// without EM_FDT_END.
static int em_fdt_next(struct em_fdt *h, struct em_fdt_token *t)
{
    const em_u8 *blob = h->blob;
    const em_u32 struct_end = h->off_dt_struct + h->size_dt_struct;
    em_u32 pos = h->pos, tag = EM_FDT_NOP;
    while (tag == EM_FDT_NOP) {
        if (pos >= struct_end || struct_end - pos < 4U) return 0;
        tag = em_be32(blob + pos);
        pos += 4U;
    }
    t->tag = tag;
    if (tag == EM_FDT_BEGIN) {
        if (h->depth >= EM_MAX_WALK_DEPTH) return 0;
        em_u32 name_start = pos;
        while (pos < struct_end && blob[pos] != 0U) ++pos;
        if (pos >= struct_end) return 0;
        em_u32 padded = (pos - name_start + 4U) & ~3U;
        if (padded > struct_end - name_start) return 0;
        pos = name_start + padded;
        t->name = (const char *)(blob + name_start);
        t->depth = h->depth++;
    } else if (tag == EM_FDT_END_NODE) {
        if (h->depth == 0U) return 0;
        t->depth = --h->depth;
    } else if (tag == EM_FDT_PROP) {
        if (h->depth == 0U || struct_end - pos < 8U) return 0;
        em_u32 plen = em_be32(blob + pos);
        em_u32 nameoff = em_be32(blob + pos + 4U);
        pos += 8U;
        if (nameoff >= h->size_dt_strings) return 0;
        em_u32 s_scan = nameoff;
        while (s_scan < h->size_dt_strings && blob[h->off_dt_strings + s_scan] != 0U) ++s_scan;
        if (s_scan >= h->size_dt_strings) return 0;
        if (plen > struct_end - pos) return 0;
        em_u32 padded = (plen + 3U) & ~3U;
        if (padded < plen || padded > struct_end - pos) return 0;
        t->name = (const char *)(blob + h->off_dt_strings + nameoff);
        t->data = blob + pos;
        t->len = plen;
        t->depth = h->depth - 1U;
        pos += padded;
    } else if (tag != EM_FDT_END || h->depth != 0U) {
        return 0;
    }
    h->pos = pos;
    return 1;
}

static int em_list_has(const em_u8 *data, em_u32 len, const char *want)
{
    em_u32 i = 0U;
    while (i < len) {
        em_u32 j = 0U;
        while (i + j < len && data[i + j] != 0U && want[j] != '\0' && data[i + j] == (em_u8)want[j]) ++j;
        if (i + j < len && data[i + j] == 0U && want[j] == '\0') return 1;
        while (i < len && data[i] != 0U) ++i;
        ++i;
    }
    return 0;
}

int em_parse_fdt(
    const void *fdt,
    em_size fdt_cap,
    em_u64 fdt_address,
    struct em_memory_layout *out)
{
    if (!fdt || fdt_cap < 40U || !out) return 0;
    em_zero_bytes(out, sizeof(*out));

    struct em_fdt h;
    if (!em_fdt_open(fdt, fdt_cap, &h)) return 0;
    const em_u8 *blob      = h.blob;
    em_u32 totalsize       = h.totalsize;
    em_u32 off_mem_rsvmap  = h.off_mem_rsvmap;

    struct em_range banks[EM_MAX_BANKS];
    struct em_range hlos[EM_MAX_TEMP];
    struct em_range retained[EM_MAX_TEMP];
    em_u32 bank_n = 0U, hlos_n = 0U, ret_n = 0U;

    // 1. FDT /memreserve/ block.
    em_u32 rsv = off_mem_rsvmap;
    for (;;) {
        if (rsv > totalsize || totalsize - rsv < 16U) return 0;
        em_u64 a = em_be64(blob + rsv);
        em_u64 n = em_be64(blob + rsv + 8U);
        rsv += 16U;
        if (a == 0U && n == 0U) break;
        if (n == 0U || a > ~0ULL - n) return 0;
        if (ret_n >= EM_MAX_TEMP) return 0;
        retained[ret_n].start = a;
        retained[ret_n].end = a + n;
        ++ret_n;
    }

    // 2. Walk FDT structure block.
    struct em_node_frame stack[EM_MAX_DEPTH];
    struct em_fdt_token t;
    int seen_root = 0, seen_ddr = 0, seen_resv = 0;
    em_u32 mpss_candidates = 0U;

    for (;;) {
        if (!em_fdt_next(&h, &t)) return 0;
        if (t.tag == EM_FDT_END) break;
        if (t.depth >= EM_MAX_DEPTH) continue;
        struct em_node_frame *f = &stack[t.depth];

        if (t.tag == EM_FDT_BEGIN) {
            em_zero_bytes(f, sizeof(*f));
            f->name = t.name;
            f->status_ok = 1U;
            if (t.depth == 0U) {
                if (t.name[0] != '\0') return 0;
                f->role = EM_NODE_ROOT;
            } else if (t.depth == 1U && stack[0].role == EM_NODE_ROOT) {
                if (em_streq(t.name, "ddr-regions")) {
                    f->role = EM_NODE_DDR;
                    seen_ddr = 1;
                } else if (em_streq(t.name, "reserved-memory")) {
                    f->role = EM_NODE_RESV_DIR;
                } else {
                    f->role = EM_NODE_TOP_CHILD;
                }
            } else if (t.depth == 2U && stack[1].role == EM_NODE_RESV_DIR) {
                f->role = EM_NODE_RESV_CHILD;
                // Both spellings occur in Piano vendor_boot and Ubuntu. A disabled
                // remote processor still owns the space reserved for its image.
                const char *p = t.name, *prefix = "mpss";
                while (*prefix && *p == *prefix) { ++p; ++prefix; }
                f->modem = !*prefix && (!*p || *p == '@' || *p == '_');
            } else {
                f->role = EM_NODE_OTHER;
            }
        } else if (t.tag == EM_FDT_END_NODE) {
            if (f->role == EM_NODE_ROOT) {
                if (!f->addr_cells_ok || !f->size_cells_ok) return 0;
                seen_root = 1;
            } else if (f->role == EM_NODE_RESV_DIR) {
                if (!f->addr_cells_ok || !f->size_cells_ok) return 0;
                seen_resv = 1;
            } else if (f->role == EM_NODE_TOP_CHILD && f->status_ok && f->is_memory) {
                if (!f->has_reg || !em_append_pairs(blob + f->reg_off, f->reg_len, hlos, &hlos_n, EM_MAX_TEMP))
                    return 0;
            } else if (f->role == EM_NODE_RESV_CHILD && (f->status_ok || f->modem) && f->has_reg) {
                if (!em_append_pairs(blob + f->reg_off, f->reg_len, retained, &ret_n, EM_MAX_TEMP))
                    return 0;
                em_mpss_route(f, blob, &mpss_candidates, out);
            }
        } else {
            const char *key = t.name;
            em_u32 plen = t.len;
            if (f->role == EM_NODE_ROOT || f->role == EM_NODE_RESV_DIR) {
                if (f->role == EM_NODE_ROOT && em_streq(key, "compatible")) {
                    out->piano_compatible = em_list_has(t.data, plen, "xiaomi,piano");
                } else if (em_streq(key, "#address-cells")) {
                    if (plen != 4U || em_be32(t.data) != 2U) return 0;
                    f->addr_cells_ok = 1U;
                } else if (em_streq(key, "#size-cells")) {
                    if (plen != 4U || em_be32(t.data) != 2U) return 0;
                    f->size_cells_ok = 1U;
                }
            } else if (f->role == EM_NODE_DDR) {
                if (em_is_region_prop(key)) {
                    if (plen < 16U) return 0;
                    if (!em_append_pairs(t.data, 16U, banks, &bank_n, EM_MAX_BANKS)) return 0;
                }
            } else if (f->role == EM_NODE_TOP_CHILD || f->role == EM_NODE_RESV_CHILD) {
                if (em_streq(key, "status")) {
                    f->status_ok = (em_u8)em_status_is_okay(t.data, plen);
                    f->have_status = 1U;
                    f->status_disabled = (em_u8)em_value_string(t.data, plen, "disabled");
                    f->status_okay = (em_u8)em_value_string(t.data, plen, "okay");
                } else if (em_streq(key, "device_type")) {
                    f->is_memory = (em_u8)em_is_memory_device_type(t.data, plen);
                } else if (em_streq(key, "reg")) {
                    f->has_reg = 1U;
                    f->reg_off = (em_u32)(t.data - blob);
                    f->reg_len = plen;
                }
            }
        }
    }
    if (!seen_root || !seen_ddr || !seen_resv) return 0;

    // 3. Append board-fixed reservations (from PianoBoard.h).
    for (em_u32 i = 0U; i < sizeof(piano_reserved) / sizeof(piano_reserved[0]); ++i) {
        if (piano_reserved[i].start >= piano_reserved[i].end) return 0;
        if (ret_n >= EM_MAX_TEMP) return 0;
        retained[ret_n++] = piano_reserved[i];
    }

    // Keep the handoff itself mapped and out of the allocator until the loader
    // has consumed it, including when ABL left it inside a granted heap.
    if (fdt_address) {
        if (fdt_address > ~0ULL - totalsize || ret_n >= EM_MAX_TEMP) return 0;
        retained[ret_n++] = (struct em_range){fdt_address, fdt_address + totalsize};
    }

    // 4. Validate DDR banks (non-empty, sorted, non-overlapping) and HLOS grants.
    if (bank_n == 0U || hlos_n == 0U) return 0;
    em_sort_ranges(banks, bank_n);
    for (em_u32 i = 0U; i + 1U < bank_n; ++i) {
        if (banks[i].end > banks[i + 1U].start) return 0;
    }
    hlos_n = em_merge_ranges(hlos, hlos_n);
    if (hlos_n == 0U) return 0;

    // Every ABL-granted byte must lie inside the physical DDR banks.
    struct em_range banks_merged[EM_MAX_BANKS];
    for (em_u32 i = 0U; i < bank_n; ++i) banks_merged[i] = banks[i];
    em_u32 bm_n = em_merge_ranges(banks_merged, bank_n);
    struct em_range leftover[EM_MAX_TEMP];
    em_u32 left_n = em_subtract_sorted(hlos, hlos_n, banks_merged, bm_n, leftover, EM_MAX_TEMP);
    if (left_n != 0U) return 0;

    for (em_u32 i = 0; i < hlos_n; ++i)
        out->granted_bytes += hlos[i].end - hlos[i].start;

    // 5. Expand retained reservations to full 4 KiB pages, subtract from HLOS, shrink free to full pages.
    struct em_range held[EM_MAX_TEMP];
    for (em_u32 i = 0U; i < ret_n; ++i) {
        if (retained[i].end > ~0ULL - (EM_PAGE_SIZE - 1U)) return 0;
        held[i].start = retained[i].start & ~(EM_PAGE_SIZE - 1U);
        held[i].end = (retained[i].end + (EM_PAGE_SIZE - 1U)) & ~(EM_PAGE_SIZE - 1U);
    }
    em_u32 held_n = em_merge_ranges(held, ret_n);

    struct em_range free_raw[EM_MAX_TEMP];
    em_u32 raw_n = em_subtract_sorted(hlos, hlos_n, held, held_n, free_raw, EM_MAX_TEMP);
    if (raw_n == ~0U) return 0;

    struct em_range free_runs[EM_MAX_TEMP];
    em_u32 free_n = 0U;
    for (em_u32 i = 0U; i < raw_n; ++i) {
        if (free_raw[i].start > ~0ULL - (EM_PAGE_SIZE - 1U)) return 0;
        em_u64 a = (free_raw[i].start + (EM_PAGE_SIZE - 1U)) & ~(EM_PAGE_SIZE - 1U);
        em_u64 b = free_raw[i].end & ~(EM_PAGE_SIZE - 1U);
        if (a < b) {
            free_runs[free_n].start = a;
            free_runs[free_n].end = b;
            ++free_n;
        }
    }
    free_n = em_merge_ranges(free_runs, free_n);

    // 6. Partition into low (<= 4 GiB, outside) and high (>= 4 GiB, main).
    em_u32 low_n = 0U, high_n = 0U;
    for (em_u32 i = 0U; i < free_n; ++i) {
        if (free_runs[i].end <= EM_LOW_LIMIT) {
            if (low_n >= EM_MAX_OUTSIDE) return 0;
            out->outside[low_n++] = free_runs[i];
        } else if (free_runs[i].start >= EM_LOW_LIMIT) {
            if (high_n >= EM_MAX_MAIN) return 0;
            out->main[high_n++] = free_runs[i];
        } else {
            // An interval straddling 4 GiB violates the board DDR model.
            return 0;
        }
    }
    if (high_n == 0U) return 0;
    if ((out->main[0].start % EM_MAIN_ALIGN) != 0U) return 0;

    struct em_range span = {out->main[0].start, out->main[high_n - 1U].end};
    em_u32 excl_n = em_subtract_sorted(&span, 1U, out->main, high_n, out->excluded, EM_MAX_EXCLUDED);
    if (excl_n == ~0U) return 0;

    for (em_u32 i = 0U; i < bank_n; ++i) {
        out->banks[i] = banks[i];
        out->dram_size += banks[i].end - banks[i].start;
    }
    out->bank_count = bank_n;
    out->dram_base = banks[0].start;
    out->main_count = high_n;
    out->excluded_count = excl_n;
    out->outside_count = low_n;
    out->main_base = span.start;
    out->main_span = span.end - span.start;
    for (em_u32 i = 0U; i < high_n; ++i) {
        out->main_usable += out->main[i].end - out->main[i].start;
    }
    out->fdt_total_size = totalsize;
    return 1;
}

int em_find_gunyah_rm(const void *fdt, em_size fdt_cap, em_u8 out[EM_GUNYAH_RM_BYTES])
{
    struct em_fdt h;
    struct em_fdt_token t;
    if (!out || !em_fdt_open(fdt, fdt_cap, &h)) return 0;
    int hypervisor = 0, match = 0;
    const em_u8 *reg = 0, *interrupts = 0;

    while (em_fdt_next(&h, &t) && t.tag != EM_FDT_END) {
        if (t.tag == EM_FDT_BEGIN && t.depth == 1U) hypervisor = em_streq(t.name, "hypervisor");
        if (t.depth != 2U || !hypervisor) continue;
        if (t.tag == EM_FDT_BEGIN) {
            match = 0;
            reg = interrupts = 0;
        } else if (t.tag == EM_FDT_END_NODE) {
            if (match && reg && interrupts) {
                for (em_u32 i = 0U; i < 16U; ++i) out[i] = reg[i];
                for (em_u32 i = 0U; i < 24U; ++i) out[16U + i] = interrupts[i];
                return 1;
            }
        } else if (em_streq(t.name, "compatible")) {
            match = em_list_has(t.data, t.len, "gunyah-resource-manager");
        } else if (em_streq(t.name, "reg") && t.len == 16U) {
            reg = t.data;
        } else if (em_streq(t.name, "interrupts") && t.len == 24U) {
            interrupts = t.data;
        }
    }
    return 0;
}

static int em_push_entry(
    struct em_fd_plan *plan,
    em_u64 start, em_u64 end,
    em_u32 source, em_u32 base_index, em_u32 sub_index)
{
    if (start >= end || plan->entry_count >= EM_MAX_FD_ROWS) return 0;
    struct em_fd_entry *e = &plan->entries[plan->entry_count++];
    e->start = start;
    e->end = end;
    e->source = source;
    e->base_index = base_index;
    e->sub_index = sub_index;
    return 1;
}

int em_build_fd_plan(
    const struct em_memory_layout *layout,
    const struct em_base_region *base_regions,
    em_u32 base_count,
    em_u64 ramoops_start,
    em_u64 ramoops_end,
    struct em_fd_plan *out)
{
    if (!layout || !base_regions || !out || ramoops_start >= ramoops_end) return 0;
    em_zero_bytes(out, sizeof(*out));

    struct em_range covered[EM_MAX_TEMP];
    struct em_range fixed[EM_MAX_TEMP];
    em_u32 cov_n = 0U, fix_n = 0U;
    int dxe_heap_mapped = 0;

    for (em_u32 i = 0U; i < base_count; ++i) {
        em_u64 a = base_regions[i].start;
        em_u64 b = base_regions[i].end;
        em_u32 kind = base_regions[i].kind;
        em_u32 bidx = base_regions[i].base_index;

        struct em_range spans[EM_MAX_OUTSIDE];
        em_u32 sp_n = em_intersect_sorted(layout->outside, layout->outside_count, a, b, spans, EM_MAX_OUTSIDE);
        if (sp_n == ~0U) return 0;

        // The base heap starts in Piano's ADSP window. Never copy an
        // ungranted heap or turn a held Kernel/PIL row into BootServicesData.
        if (sp_n == 0U && kind == EM_BASE_DXE_HEAP) return 0;
        if (sp_n == 0U && kind == EM_BASE_OTHER_FIXED) {
            if (!em_push_entry(out, a, b, EM_FD_COPY_BASE, bidx, 0U)) return 0;
            continue;
        }
        if (cov_n + sp_n > EM_MAX_TEMP) return 0;
        for (em_u32 k = 0U; k < sp_n; ++k) covered[cov_n++] = spans[k];

        if (kind == EM_BASE_DXE_HEAP) {
            dxe_heap_mapped = 1;
            for (em_u32 k = 0U; k < sp_n; ++k) {
                if (!em_push_entry(out, spans[k].start, spans[k].end, EM_FD_DXE_HEAP, bidx, k)) return 0;
            }
        } else if (kind == EM_BASE_SPLIT_BOOT || kind == EM_BASE_OTHER_USABLE) {
            struct em_range self = {a, b};
            struct em_range held[EM_MAX_TEMP];
            em_u32 held_n = em_subtract_sorted(&self, 1U, spans, sp_n, held, EM_MAX_TEMP);
            if (held_n == ~0U) return 0;
            for (em_u32 k = 0U; k < held_n; ++k) {
                if (!em_push_entry(out, held[k].start, held[k].end, EM_FD_SPLIT_HELD, bidx, k)) return 0;
            }
            for (em_u32 k = 0U; k < sp_n; ++k) {
                if (!em_push_entry(out, spans[k].start, spans[k].end, EM_FD_SPLIT_BOOT, bidx, k)) return 0;
            }
        } else {
            if (!em_push_entry(out, a, b, EM_FD_COPY_BASE, bidx, 0U)) return 0;
            if (kind == EM_BASE_OTHER_FIXED) {
                if (fix_n + sp_n > EM_MAX_TEMP) return 0;
                for (em_u32 k = 0U; k < sp_n; ++k) fixed[fix_n++] = spans[k];
            }
        }
    }
    if (!dxe_heap_mapped) return 0;

    cov_n = em_merge_ranges(covered, cov_n);
    struct em_range abl_boot[EM_MAX_TEMP];
    em_u32 abl_n = em_subtract_sorted(layout->outside, layout->outside_count, covered, cov_n, abl_boot, EM_MAX_TEMP);
    if (abl_n == ~0U) return 0;
    for (em_u32 k = 0U; k < abl_n; ++k) {
        if (!em_push_entry(out, abl_boot[k].start, abl_boot[k].end, EM_FD_ABL_BOOT, 0U, k)) return 0;
    }

    for (em_u32 k = 0U; k < layout->main_count; ++k) {
        if (!em_push_entry(out, layout->main[k].start, layout->main[k].end, EM_FD_XNU_RAM, 0U, k)) return 0;
    }

    // Piano's Display_Demura can already cover all or part of ramoops.
    struct em_range mapped[EM_MAX_FD_ROWS], gaps[EM_MAX_FD_ROWS];
    for (em_u32 i = 0; i < out->entry_count; ++i)
        mapped[i] = (struct em_range){out->entries[i].start, out->entries[i].end};
    em_u32 n = em_subtract_single(ramoops_start, ramoops_end, mapped, out->entry_count, gaps, EM_MAX_FD_ROWS);
    if (n == ~0U) return 0;
    for (em_u32 i = 0; i < n; ++i)
        if (!em_push_entry(out, gaps[i].start, gaps[i].end, EM_FD_RAMOOPS, 0U, i)) return 0;

    fix_n = em_merge_ranges(fixed, fix_n);
    struct em_range elig[EM_MAX_OUTSIDE];
    em_u32 elig_n = em_subtract_sorted(layout->outside, layout->outside_count, fixed, fix_n, elig, EM_MAX_OUTSIDE);
    if (elig_n == ~0U) return 0;
    out->eligible_count = elig_n;
    for (em_u32 k = 0U; k < elig_n; ++k) {
        out->outside_eligible[k].base = elig[k].start;
        out->outside_eligible[k].size = elig[k].end - elig[k].start;
    }
    return 1;
}
