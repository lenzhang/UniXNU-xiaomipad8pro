/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_POOL_BYPASS_H
#define NATIVE_ADRENO_POOL_BYPASS_H
#include <stddef.h>
#include <stdint.h>

/* Allocation, wiring, and mapping figures for machdep.piano_gpu_paged. */
enum : unsigned {
    NativeAdrenoPathContiguous=0,
    NativeAdrenoPathUser=1,
    NativeAdrenoPathMapped=2,
    NativeAdrenoPaths=3,
    NativeAdrenoP0bBuckets=8,       /* latency histogram: < 16 us, < 64, < 256, < 1 ms, < 4 ms, < 16 ms, < 64 ms, longer */
    NativeAdrenoP0bTimeWords=3+8,   /* a latency row: count, total us, longest us, then the buckets */
    NativeAdrenoP0bMapKinds=2,      /* own BOs, then imports and scanout */
    NativeAdrenoP0bLineBytes=200,   /* a machdep.piano_gpu_paged row, NUL included */
};
struct NativeAdrenoImportPreflightStats {uint64_t indexed,fallback,degraded;};
extern "C" {
extern NativeAdrenoImportPreflightStats native_adreno_import_preflight;
extern uint64_t (*native_adreno_p0b_now_us)(void);         /* the publish shell's clock; null: counts only */
/* Per path: successful BOs and bytes, then failed attempts and bytes. */
extern volatile uint64_t native_adreno_p0b_alloc[NativeAdrenoPaths][4];
extern volatile uint64_t native_adreno_p0b_alloc_us[NativeAdrenoPaths][NativeAdrenoP0bTimeWords];   /* BoAlloc to the reply, by path */
/* allocateBacking: [0] the named entry (user path), [1] a kernel allocation. The wiring: descriptor create + prepare(). */
extern volatile uint64_t native_adreno_p0b_wire_us[2][NativeAdrenoP0bTimeWords];
/* allocateBacking's physical walk: [0] us, [1] getPhysicalSegment calls (one per 4 KiB page), [2] spans it made. */
extern volatile uint64_t native_adreno_p0b_lookup[2][3];
extern volatile uint64_t native_adreno_p0b_map_us[NativeAdrenoP0bMapKinds][NativeAdrenoP0bTimeWords];   /* mapLocked, by backing */
extern volatile uint64_t native_adreno_p0b_map_pages[NativeAdrenoP0bMapKinds];                         /* 4 KiB GPU leaves written */
/* TLB invalidations by kind (a map makes none since W-025): [0] TLBIASID + SYNC of the tick's table trim, [1] unmaps (and park
 * batches) invalidating the ASID, [2] unmaps by page (TLBIVAL; A830Smmu's annibale I/O sends each as one TLBIASID + SYNC),
 * [3] the pages those invalidated. */
extern volatile uint64_t native_adreno_p0b_tlbi[4];
/* cleanForSubmission: [0] submissions, [1] maintained objects walked, [2] their spans (each a walk of physical pages: the per-submission
 * physical lookups; 0 for write-combined own BOs, which need none). */
extern volatile uint64_t native_adreno_p0b_submit[3];
}
static inline uint64_t NativeAdrenoP0bNow(void) {return native_adreno_p0b_now_us?native_adreno_p0b_now_us():0;}
static inline void NativeAdrenoP0bAdd(volatile uint64_t *word,uint64_t value) {__atomic_fetch_add(word,value,__ATOMIC_RELAXED);}
/* The bucket of a latency: edges 16 us times powers of 4. */
static inline unsigned NativeAdrenoP0bBucket(uint64_t us)
{
    unsigned bucket=0;
    for(uint64_t edge=16;bucket<NativeAdrenoP0bBuckets-1 && us>=edge;edge<<=2)++bucket;
    return bucket;
}
/* One latency into a row (count, total, longest, bucket). */
static inline void NativeAdrenoP0bTime(volatile uint64_t *row,uint64_t us)
{
    NativeAdrenoP0bAdd(&row[0],1);
    NativeAdrenoP0bAdd(&row[1],us);
    uint64_t seen=__atomic_load_n(&row[2],__ATOMIC_RELAXED);
    while(us>seen && !__atomic_compare_exchange_n(&row[2],&seen,us,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
    NativeAdrenoP0bAdd(&row[3+NativeAdrenoP0bBucket(us)],1);
}
/* Row `row` of machdep.piano_gpu_paged into out (at most size bytes, NUL included, no newline): its length, 0 past the last row. */
int NativeAdrenoBackingLine(unsigned row,char *out,size_t size);
/* The publish tick's summary line (NativeAdrenoMapLineBytes): its length; 0 when nothing moved since the last one. */
int NativeAdrenoBackingSummary(char *out,size_t size);
#endif
