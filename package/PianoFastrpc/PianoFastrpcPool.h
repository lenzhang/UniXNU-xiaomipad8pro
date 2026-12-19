// SPDX-License-Identifier: BSD-2-Clause-Patent
// The FastRPC buffer pool: a first-fit sub-allocator over one contiguous, sub-4 GiB DMA arena.
// Every allocation is page-aligned and kept whole (no splitting of live blocks); frees coalesce with
// their neighbours. The kernel maps the whole region once and hands out offsets; the DSP addresses are
// (bank << 32) | (base + offset). Everything here is pure so the host tests drive the lifetime decisions the
// kernel shell executes: the shell ELF, the PD's init memory, invoke payloads and the serve arena live here.
// User buffers and the reverse heap can use independent DMA32 runs when the arena is full.
#ifndef PIANO_FASTRPC_POOL_H
#define PIANO_FASTRPC_POOL_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define PF_POOL_MAX_BLOCKS 64u
#define PF_POOL_ALIGN 0x1000ull
#define PF_DMA_LIMIT (1ull << 32)
#define PF_DMA_PROPERTY "piano-fastrpc-dma"

typedef struct {uint64_t base, bytes;} PfDmaRange;

/* The bypass wire carries one 32-bit DMA span. Physical page zero is unavailable. */
uint64_t pf_dma_allocation_bytes(uint64_t bytes);
typedef struct {
    uint64_t limit, used, high_water;
} PfDmaBudget;
/* One budget for all VM-backed DMA32, including heap and orphaned CPU mappings. Caller holds the pool lock. */
void pf_dma_budget_init(PfDmaBudget *budget, uint64_t managed_bytes);
int pf_dma_budget_charge(PfDmaBudget *budget, uint64_t bytes);
void pf_dma_budget_return(PfDmaBudget *budget, uint64_t bytes);

/* Validate the device's whole-page address aperture before touching or mapping memory. */
int pf_dma_range_ok(PfDmaRange range);
/* Decode the loader-owned pair, requiring its range to be excluded from XNU's outside pages. */
PfDmaRange pf_dma_handoff(const void *record, size_t bytes, const void *kept, size_t kept_bytes);

/* Align only the WC side. The other operand can be unaligned. The caller
 * issues the DMA barrier at handoff, after batching all copies/zeroes. */
void pf_dma_write(void *dma, const void *src, size_t bytes);
void pf_dma_read(void *dst, const void *dma, size_t bytes);
void pf_dma_zero(void *dma, size_t bytes);

typedef struct {
    uint64_t base, bytes;                  /* the region (physical) */
    uint32_t blocks;                       /* free-block count in the list below (sorted by offset) */
    struct {uint64_t off, len;} free[PF_POOL_MAX_BLOCKS];
    uint64_t used_bytes, high_water;
    uint32_t allocs, frees, failed;
} PfPool;

/* Resets the pool to one free block covering the whole region. */
void pf_pool_init(PfPool *p, uint64_t base, uint64_t bytes);
/* First-fit allocation of bytes (page-aligned up). Returns the offset into the region, or -1 (no fit), -2 (bytes
 * 0), -3 (bytes over the region). bytes_out receives the rounded size when not null. */
int64_t pf_pool_alloc(PfPool *p, uint64_t bytes, uint64_t *bytes_out);
/* Leave room for the control RPCs needed to map, unmap and close a buffer when sharing the handoff. */
int64_t pf_pool_alloc_user(PfPool *p, uint64_t bytes, uint64_t *bytes_out);
/* Frees an allocation (offset, rounded size as returned). 0 ok, -1 not found (never allocated, or a wrong size). */
int pf_pool_free(PfPool *p, uint64_t off, uint64_t bytes);
/* 1 when [off, off+bytes) lies inside the currently allocated area (a sanity check for unmapping). */
int pf_pool_holds(const PfPool *p, uint64_t off, uint64_t bytes);

/* A detached inline invoke owns its pool span until a full matching reply or acknowledged PD release.
 * The caller holds the pool lock. Clearing the context makes a duplicate reply harmless. */
typedef struct {uint64_t context, offset, bytes;} PfLateInvoke;
typedef enum {
    PF_INVOKE_FREE,
    PF_INVOKE_DETACH,
    PF_INVOKE_QUARANTINE,
} PfInvokeDma;
/* Resolve ownership while holding the response lock, before releasing the live context slot.
 * A private inline payload can await its own reply while the PD keeps serving other work. */
PfInvokeDma pf_invoke_dma_finish(PfLateInvoke *late, PfLateInvoke payload, int reply_pending, int inline_timeout);
int pf_pool_retire_invoke(PfPool *pool, PfLateInvoke *late, uint64_t context);

#ifdef __cplusplus
}
#endif
#endif
