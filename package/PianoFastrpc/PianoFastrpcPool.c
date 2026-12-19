/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PianoFastrpcPool.c: the pool's pure functions; see PianoFastrpcPool.h. */
#include "PianoFastrpcPool.h"
#include <string.h>

uint64_t pf_dma_allocation_bytes(uint64_t bytes) {
    if (!bytes || bytes > PF_DMA_LIMIT - PF_POOL_ALIGN) return 0;
    return (bytes + PF_POOL_ALIGN - 1) & ~(PF_POOL_ALIGN - 1);
}

void pf_dma_budget_init(PfDmaBudget *budget, uint64_t managed_bytes) {
    /* DMA stays wired even under memory pressure. Limit this device to one eighth of managed RAM,
     * with an upper bound from the address aperture. */
    const uint64_t share = (managed_bytes / 8) & ~(PF_POOL_ALIGN - 1);
    const uint64_t aperture = PF_DMA_LIMIT - PF_POOL_ALIGN;
    *budget = (PfDmaBudget){share < aperture ? share : aperture, 0, 0};
}

int pf_dma_budget_charge(PfDmaBudget *budget, uint64_t bytes) {
    if (bytes > budget->limit - budget->used) return 0;
    budget->used += bytes;
    if (budget->used > budget->high_water) budget->high_water = budget->used;
    return 1;
}

void pf_dma_budget_return(PfDmaBudget *budget, uint64_t bytes) {
    budget->used -= bytes;
}

int pf_dma_range_ok(PfDmaRange range) {
    return range.base && range.bytes && range.base < PF_DMA_LIMIT &&
           range.bytes <= PF_DMA_LIMIT - range.base &&
           !((range.base | range.bytes) & (PF_POOL_ALIGN - 1));
}

PfDmaRange pf_dma_handoff(const void *record, size_t bytes, const void *kept, size_t kept_bytes) {
    const PfDmaRange none = {0, 0};
    PfDmaRange range;
    if (!record || bytes < sizeof range || !kept) return none;
    memcpy(&range, record, sizeof range);
    if (!pf_dma_range_ok(range)) return none;
    const uint8_t *entry = (const uint8_t *)kept;
    for (; kept_bytes >= sizeof range; entry += sizeof range, kept_bytes -= sizeof range) {
        PfDmaRange exclusion;
        memcpy(&exclusion, entry, sizeof exclusion);
        if (exclusion.base == range.base && exclusion.bytes == range.bytes) return range;
    }
    return none;
}

/* The DMA side is accessed through byte buffers and wire records. Keep the
 * aligned word accesses volatile and valid for either representation. */
typedef uint64_t PfDmaWord __attribute__((__may_alias__));
typedef uint32_t PfDmaScalar __attribute__((__may_alias__));

void pf_dma_write(void *dma, const void *src, size_t bytes) {
    volatile uint8_t *out = (volatile uint8_t *)dma;
    const uint8_t *in = (const uint8_t *)src;
    while (bytes && ((uintptr_t)out & 7)) {
        *out++ = *in++;
        --bytes;
    }
    if (!bytes) return;
    volatile PfDmaWord *words = (volatile PfDmaWord *)out;
    while (bytes >= 2 * sizeof *words) {
        uint64_t pair[2];
        __builtin_memcpy(pair, in, sizeof pair);
        words[0] = pair[0];
        words[1] = pair[1];
        words += 2;
        in += sizeof pair;
        bytes -= sizeof pair;
    }
    if (bytes >= sizeof *words) {
        uint64_t word;
        __builtin_memcpy(&word, in, sizeof word);
        *words++ = word;
        in += sizeof word;
        bytes -= sizeof word;
    }
    out = (volatile uint8_t *)words;
    /* A common inline argument is just one 32-bit integer. */
    if (bytes >= sizeof(PfDmaScalar)) {
        uint32_t scalar;
        __builtin_memcpy(&scalar, in, sizeof scalar);
        *(volatile PfDmaScalar *)out = scalar;
        out += sizeof scalar;
        in += sizeof scalar;
        bytes -= sizeof scalar;
    }
    while (bytes--) *out++ = *in++;
}

void pf_dma_read(void *dst, const void *dma, size_t bytes) {
    uint8_t *out = (uint8_t *)dst;
    const volatile uint8_t *in = (const volatile uint8_t *)dma;
    while (bytes && ((uintptr_t)in & 7)) {
        *out++ = *in++;
        --bytes;
    }
    if (!bytes) return;
    const volatile PfDmaWord *words = (const volatile PfDmaWord *)in;
    while (bytes >= 2 * sizeof *words) {
        uint64_t pair[2];
        pair[0] = words[0];
        pair[1] = words[1];
        __builtin_memcpy(out, pair, sizeof pair);
        words += 2;
        out += sizeof pair;
        bytes -= sizeof pair;
    }
    if (bytes >= sizeof *words) {
        const uint64_t word = *words++;
        __builtin_memcpy(out, &word, sizeof word);
        out += sizeof word;
        bytes -= sizeof word;
    }
    in = (const volatile uint8_t *)words;
    if (bytes >= sizeof(PfDmaScalar)) {
        const uint32_t scalar = *(const volatile PfDmaScalar *)in;
        __builtin_memcpy(out, &scalar, sizeof scalar);
        out += sizeof scalar;
        in += sizeof scalar;
        bytes -= sizeof scalar;
    }
    while (bytes--) *out++ = *in++;
}

void pf_dma_zero(void *dma, size_t bytes) {
    volatile uint8_t *out = (volatile uint8_t *)dma;
    while (bytes && ((uintptr_t)out & 7)) {*out++ = 0; --bytes;}
    if (!bytes) return;
    volatile PfDmaWord *words = (volatile PfDmaWord *)out;
    while (bytes >= 2 * sizeof *words) {
        words[0] = 0;
        words[1] = 0;
        words += 2;
        bytes -= 2 * sizeof *words;
    }
    if (bytes >= sizeof *words) {*words++ = 0; bytes -= sizeof *words;}
    out = (volatile uint8_t *)words;
    if (bytes >= sizeof(PfDmaScalar)) {
        *(volatile PfDmaScalar *)out = 0;
        out += sizeof(PfDmaScalar);
        bytes -= sizeof(PfDmaScalar);
    }
    while (bytes--) *out++ = 0;
}

void pf_pool_init(PfPool *p, uint64_t base, uint64_t bytes) {
    for (uint32_t i = 0; i < sizeof *p; ++i) ((uint8_t *)p)[i] = 0;
    p->base = base;
    p->bytes = bytes;
    if (!bytes) return;
    p->free[0].off = 0;
    p->free[0].len = bytes;
    p->blocks = 1;
}

int64_t pf_pool_alloc(PfPool *p, uint64_t bytes, uint64_t *bytes_out) {
    if (!p || !bytes) return -2;
    const uint64_t want = (bytes + PF_POOL_ALIGN - 1) & ~(PF_POOL_ALIGN - 1);
    if (want < bytes || want > p->bytes) return -3;
    for (uint32_t i = 0; i < p->blocks; ++i) {
        if (p->free[i].len < want) continue;
        const uint64_t off = p->free[i].off;
        p->free[i].off += want;
        p->free[i].len -= want;
        if (!p->free[i].len) {
            for (uint32_t k = i; k + 1 < p->blocks; ++k) p->free[k] = p->free[k + 1];
            p->blocks--;
        }
        p->allocs++;
        p->used_bytes += want;
        if (p->used_bytes > p->high_water) p->high_water = p->used_bytes;
        if (bytes_out) *bytes_out = want;
        return (int64_t)off;
    }
    p->failed++;
    return -1;
}

int64_t pf_pool_alloc_user(PfPool *p, uint64_t bytes, uint64_t *bytes_out) {
    /* Each control invoke needs one page. Leave pages for a forward call, reverse NEXT2,
     * a reverse reply's nested INIT call, and a queue wait. */
    const uint64_t control = 4 * PF_POOL_ALIGN;
    const uint64_t available = p->bytes - p->used_bytes;
    if (available < control || bytes > available - control) return -1;
    return pf_pool_alloc(p, bytes, bytes_out);
}

int pf_pool_free(PfPool *p, uint64_t off, uint64_t bytes) {
    if (!p || !bytes) return -1;
    const uint64_t len = (bytes + PF_POOL_ALIGN - 1) & ~(PF_POOL_ALIGN - 1);
    if (len < bytes || off + len > p->bytes || off + len < off) return -1;
    if (off & (PF_POOL_ALIGN - 1)) return -1;             /* allocations live at page-aligned offsets */
    /* A freed interval cannot overlap any available bytes. */
    for (uint32_t i = 0; i < p->blocks; ++i) {
        if (off < p->free[i].off + p->free[i].len && p->free[i].off < off + len) return -1;
    }
    /* find the insertion point (the list stays sorted by offset) */
    uint32_t at = p->blocks;
    for (uint32_t i = 0; i < p->blocks; ++i) {
        if (p->free[i].off > off) {at = i; break;}
    }
    if (p->blocks >= PF_POOL_MAX_BLOCKS) return -1;
    for (uint32_t k = p->blocks; k > at; --k) p->free[k] = p->free[k - 1];
    p->free[at].off = off;
    p->free[at].len = len;
    p->blocks++;
    /* coalesce right, then left */
    if (at + 1 < p->blocks && p->free[at].off + p->free[at].len == p->free[at + 1].off) {
        p->free[at].len += p->free[at + 1].len;
        for (uint32_t k = at + 1; k + 1 < p->blocks; ++k) p->free[k] = p->free[k + 1];
        p->blocks--;
    }
    if (at && p->free[at - 1].off + p->free[at - 1].len == p->free[at].off) {
        p->free[at - 1].len += p->free[at].len;
        for (uint32_t k = at; k + 1 < p->blocks; ++k) p->free[k] = p->free[k + 1];
        p->blocks--;
    }
    p->frees++;
    p->used_bytes -= len;
    return 0;
}

int pf_pool_holds(const PfPool *p, uint64_t off, uint64_t bytes) {
    if (!p || !bytes) return 0;
    if (off + bytes > p->bytes || off + bytes < off) return 0;
    /* Any overlap with a free block means the interval is not wholly allocated. */
    for (uint32_t i = 0; i < p->blocks; ++i) {
        if (off < p->free[i].off + p->free[i].len && p->free[i].off < off + bytes) return 0;
    }
    return 1;
}

PfInvokeDma pf_invoke_dma_finish(PfLateInvoke *late, PfLateInvoke payload, int reply_pending, int inline_timeout) {
    if (!reply_pending) return PF_INVOKE_FREE;
    if (!inline_timeout) return PF_INVOKE_QUARANTINE;
    *late = payload;
    return PF_INVOKE_DETACH;
}

int pf_pool_retire_invoke(PfPool *pool, PfLateInvoke *late, uint64_t context) {
    if (!context || late->context != context) return 0;
    if (pf_pool_free(pool, late->offset, late->bytes)) return 0;
    late->context = 0;
    return 1;
}
