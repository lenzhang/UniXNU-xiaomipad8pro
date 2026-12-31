/* SPDX-License-Identifier: MIT */
/* UniXNU-piano (2026-12-15, per-surface GPU fence, host-checks 20261214-rea-batch/fn-rea-per-surface-fence-1214.md section 6).
 *
 * The display copy worker used to wait for the newest fence the ring had handed out when a swap was programmed: every client's
 * work, not the work that wrote the scanout surface. This table remembers, per physical page, the newest fence of a submit
 * that declared a write to it (the SubmitJob access manifest), so the display can ask for the fence of ITS surface only.
 *
 * Rules (the host test pins each):
 *  - A submit records its write set: every page address of a Write access, with the submit's fence. The newest fence per page
 *    only ever grows (64-bit issued sequence, fence 0 is "none").
 *  - A submit with no manifest, an incomplete one, or one that could not be resolved to pages ("unmanifested") may have written
 *    anywhere: it raises the unmanifested high-water, and every matched query is raised to it (never lower).
 *  - A query for a page the table does not know answers "not matched": the caller keeps today's rule (the ring's newest fence).
 *  - The table is 8 ways x 256 sets (4 x 64 until 2026-12-30: one 128-page record could fill half of it, and a scanout page that
 *    is evicted between its write and its flip makes the display wait for everything issued before PROGRAM). A slot evicted from a set folds its fence into the set's high-water and every slot inserted
 *    into that set later inherits it: no fence is ever lost to an eviction, a page that comes back never gets a lower fence.
 *  - A device recovery (epoch change) raises the unmanifested high-water to everything issued so far.
 *  - One ring today (kRings=1): the fields keep the per-ring shape of a later dual ring.
 *
 * Header-only, no kernel headers: writers take the table's spin lock, queries are lock-free (a per-set sequence counter; a query
 * that cannot get a stable read in a few tries answers "not matched", which is today's rule). Zero bytes are a valid empty table. */
#ifndef NATIVE_ADRENO_SURFACE_FENCE_H
#define NATIVE_ADRENO_SURFACE_FENCE_H

#include <stdint.h>

enum : uint32_t {
    NativeAdrenoSurfaceFenceSetBits = 8,
    NativeAdrenoSurfaceFenceSets = 1u << NativeAdrenoSurfaceFenceSetBits,
    NativeAdrenoSurfaceFenceWays = 8,
    NativeAdrenoSurfaceFenceRings = 1,
    NativeAdrenoSurfaceFenceMaxWrites = 128,  /* page addresses per record (two per manifest access at most); more makes it incomplete */
    NativeAdrenoSurfaceFenceReadTries = 8
};

/* The provider's answer, plain data shared with NativeGopDisplay by callPlatformFunction("native-adreno-surface-fences-v2"):
 * param1 = uint64_t* firstPa, param2 = this struct (40 bytes). */
struct NativeAdrenoSurfaceFenceReply {
    uint64_t global;         /* the ring's newest issued fence (today's rule) */
    uint64_t retired;        /* the newest fence the CP completed */
    uint64_t target;         /* matched: the surface's own fence (raised by the unmanifested high-water); else global */
    uint64_t writer;         /* matched: page record before applying the unmanifested high-water */
    uint32_t matched;        /* 1: the page is in the table */
    uint32_t unmanifested;   /* 1: the target was raised by an unmanifested submit */
};
static_assert(sizeof(NativeAdrenoSurfaceFenceReply) == 40, "surface fence reply is a cross-kext POD");

/* The low word is the CP fence. The high word comes from the ring's issued sequence. */
constexpr uint64_t NativeAdrenoSurfaceFenceMax(uint64_t a, uint64_t b)
{
    return a < b ? b : a;
}

struct NativeAdrenoSurfaceFenceStats {
    uint64_t records, unmanifested_records, evictions, recoveries;
    uint64_t queries, matched, fallbacks, contended;
};

struct NativeAdrenoSurfaceFenceTable {
    struct Slot {
        uint64_t pa;                                   /* page-aligned physical address, 0 = empty */
        uint64_t fence[NativeAdrenoSurfaceFenceRings];
        uint32_t seq;                                  /* insertion/touch order (LRU) */
    };
    struct Set {
        uint64_t version;                              /* odd while a writer changes the set */
        uint64_t evicted[NativeAdrenoSurfaceFenceRings];
        Slot slot[NativeAdrenoSurfaceFenceWays];
    };
    Set set[NativeAdrenoSurfaceFenceSets];
    uint64_t last_submitted[NativeAdrenoSurfaceFenceRings];
    uint64_t unmanifested[NativeAdrenoSurfaceFenceRings];
    uint64_t epoch;
    uint32_t seq, lock;
    mutable NativeAdrenoSurfaceFenceStats stats;   /* relaxed counters: the const query adds to them */

    static constexpr uint32_t setFor(uint64_t pa)
    {
        return uint32_t(((pa >> 12) * UINT64_C(0x9E3779B97F4A7C15)) >> (64 - NativeAdrenoSurfaceFenceSetBits));
    }

    /* One submit. `pas` are the pages its manifest declared written (BO pages, any alignment: rounded down here), `complete`
     * the manifest's own verdict that the list names every write (complete with count 0 is a submit that writes no BO). Not
     * complete, over the cap or a null list with a count: unmanifested. */
    void record(const uint64_t *pas, uint32_t count, bool complete, uint64_t fence, uint32_t ring = 0)
    {
        if (!fence || ring >= NativeAdrenoSurfaceFenceRings) return;
        const bool listed = complete && (pas || !count) && count <= NativeAdrenoSurfaceFenceMaxWrites;
        acquire();
        add(&stats.records, 1);
        __atomic_store_n(&last_submitted[ring], NativeAdrenoSurfaceFenceMax(last_submitted[ring], fence), __ATOMIC_RELEASE);
        if (!listed) {
            __atomic_store_n(&unmanifested[ring], NativeAdrenoSurfaceFenceMax(unmanifested[ring], fence), __ATOMIC_RELEASE);
            add(&stats.unmanifested_records, 1);
        } else {
            for (uint32_t i = 0; i < count; ++i) insertLocked(pas[i] & ~UINT64_C(4095), fence, ring);
        }
        release();
    }

    /* A device recovery (the epoch is the device's recovery count): anything issued so far may be a lost or replayed job. */
    void recordRecovery(uint64_t newEpoch, uint64_t lastIssued, uint32_t ring = 0)
    {
        if (ring >= NativeAdrenoSurfaceFenceRings) return;
        if (__atomic_load_n(&epoch, __ATOMIC_ACQUIRE) == newEpoch) return;
        acquire();
        if (__atomic_load_n(&epoch, __ATOMIC_RELAXED) != newEpoch) {
            const uint64_t high = NativeAdrenoSurfaceFenceMax(last_submitted[ring], lastIssued);
            __atomic_store_n(&unmanifested[ring], NativeAdrenoSurfaceFenceMax(unmanifested[ring], high), __ATOMIC_RELEASE);
            add(&stats.recoveries, 1);
            __atomic_store_n(&epoch, newEpoch, __ATOMIC_RELEASE);
        }
        release();
    }

    /* The provider's lookup: `global` is the ring's newest issued fence, read by the caller. Lock-free. Fills target/matched/
     * unmanifested; global/retired are the caller's. No match (or no stable read): target = global, matched 0. */
    void query(uint64_t firstPa, uint64_t global, NativeAdrenoSurfaceFenceReply *reply, uint32_t ring = 0) const
    {
        reply->target = global;
        reply->writer = 0;
        reply->matched = reply->unmanifested = 0;
        add(&stats.queries, 1);
        const uint64_t pa = firstPa & ~UINT64_C(4095);
        if (!pa || ring >= NativeAdrenoSurfaceFenceRings) return;
        const Set &s = set[setFor(pa)];
        for (uint32_t tries = 0; tries < NativeAdrenoSurfaceFenceReadTries; ++tries) {
            const uint64_t v = __atomic_load_n(&s.version, __ATOMIC_ACQUIRE);
            if (v & 1) continue;
            bool found = false;
            uint64_t fence = 0;
            for (uint32_t w = 0; w < NativeAdrenoSurfaceFenceWays; ++w) {
                if (__atomic_load_n(&s.slot[w].pa, __ATOMIC_RELAXED) == pa) {
                    fence = __atomic_load_n(&s.slot[w].fence[ring], __ATOMIC_RELAXED);
                    found = true;
                    break;
                }
            }
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (__atomic_load_n(&s.version, __ATOMIC_RELAXED) != v) continue;
            if (!found) return;
            const uint64_t floor = __atomic_load_n(&unmanifested[ring], __ATOMIC_ACQUIRE);
            uint64_t target = fence;
            if (floor > target) {
                target = floor;
                reply->unmanifested = 1;
                add(&stats.fallbacks, 1);
            }
            reply->writer = fence;
            reply->target = target;
            reply->matched = 1;
            add(&stats.matched, 1);
            return;
        }
        add(&stats.contended, 1);
    }

    /* No submit that declared its writes in full and has a fence newer than the answer wrote this page: the page's newest declared
     * writer or, for a page the table does not hold, the newest its set ever lost. UINT64_MAX: not known. */
    uint64_t writerBound(uint64_t firstPa, uint32_t ring = 0) const
    {
        const uint64_t pa = firstPa & ~UINT64_C(4095);
        if (!pa || ring >= NativeAdrenoSurfaceFenceRings) return UINT64_MAX;
        const Set &s = set[setFor(pa)];
        for (uint32_t tries = 0; tries < NativeAdrenoSurfaceFenceReadTries; ++tries) {
            const uint64_t v = __atomic_load_n(&s.version, __ATOMIC_ACQUIRE);
            if (v & 1) continue;
            uint64_t fence = __atomic_load_n(&s.evicted[ring], __ATOMIC_RELAXED);
            for (uint32_t w = 0; w < NativeAdrenoSurfaceFenceWays; ++w)
                if (__atomic_load_n(&s.slot[w].pa, __ATOMIC_RELAXED) == pa) {
                    fence = __atomic_load_n(&s.slot[w].fence[ring], __ATOMIC_RELAXED);
                    break;
                }
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (__atomic_load_n(&s.version, __ATOMIC_RELAXED) == v) return fence;
        }
        return UINT64_MAX;
    }

    uint64_t lastSubmitted(uint32_t ring = 0) const {return __atomic_load_n(&last_submitted[ring], __ATOMIC_ACQUIRE);}
    uint64_t unmanifestedHigh(uint32_t ring = 0) const {return __atomic_load_n(&unmanifested[ring], __ATOMIC_ACQUIRE);}

private:
    static void add(uint64_t *counter, uint64_t n) {__atomic_fetch_add(counter, n, __ATOMIC_RELAXED);}
    void acquire()
    {
        while (__atomic_exchange_n(&lock, 1u, __ATOMIC_ACQUIRE)) {
            while (__atomic_load_n(&lock, __ATOMIC_RELAXED)) {}
        }
    }
    void release() {__atomic_store_n(&lock, 0u, __ATOMIC_RELEASE);}

    void insertLocked(uint64_t pa, uint64_t fence, uint32_t ring)
    {
        if (!pa) return;
        Set &s = set[setFor(pa)];
        const uint64_t v = s.version;
        __atomic_store_n(&s.version, v + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        Slot *hit = nullptr, *empty = nullptr, *oldest = nullptr;
        for (uint32_t w = 0; w < NativeAdrenoSurfaceFenceWays; ++w) {
            Slot &slot = s.slot[w];
            if (slot.pa == pa) {hit = &slot; break;}
            if (!slot.pa) {if (!empty) empty = &slot;}
            else if (!oldest || int32_t(slot.seq - oldest->seq) < 0) oldest = &slot;
        }
        Slot *use = hit ? hit : empty;
        if (!use) {
            use = oldest;   /* a full set: every way is occupied, so oldest is set */
            for (uint32_t r = 0; r < NativeAdrenoSurfaceFenceRings; ++r)
                __atomic_store_n(&s.evicted[r], NativeAdrenoSurfaceFenceMax(s.evicted[r], use->fence[r]), __ATOMIC_RELAXED);
            add(&stats.evictions, 1);
        }
        if (!hit) {
            __atomic_store_n(&use->pa, pa, __ATOMIC_RELAXED);
            for (uint32_t r = 0; r < NativeAdrenoSurfaceFenceRings; ++r)
                __atomic_store_n(&use->fence[r], s.evicted[r], __ATOMIC_RELAXED);   /* inherits what the set ever lost */
        }
        __atomic_store_n(&use->fence[ring],
                         NativeAdrenoSurfaceFenceMax(use->fence[ring], fence), __ATOMIC_RELAXED);
        use->seq = ++seq;
        __atomic_store_n(&s.version, v + 2, __ATOMIC_RELEASE);
    }
};

/* The driver's one table is 52 KiB, more than the kernel collection's __DATA has to spare: it lives on the heap from the
 * publish on. Without it every page is unknown, which is the rule for a page the table never saw: the ring's newest fence. */
static_assert(sizeof(NativeAdrenoSurfaceFenceTable) <= 56 * 1024, "the surface fence table's heap budget");
static inline void NativeAdrenoSurfaceFenceQuery(const NativeAdrenoSurfaceFenceTable *table, uint64_t firstPa, uint64_t global,
                                                 NativeAdrenoSurfaceFenceReply *reply)
{
    if (table) {
        table->query(firstPa, global, reply);
        return;
    }
    reply->target = global;
    reply->writer = 0;
    reply->matched = reply->unmanifested = 0;
}

/* The display's pick (NativeGopDisplay::prepareProgrammed; portable so tests/gop_surface_fence_host.cpp runs the same code): given
 * what it already chose (`fenced`/`fence`: today's rule, the ring's newest fence or the ticket) and the provider's answer for the
 * swap surface's first page, which fence the swap's job waits for. Only a matched answer changes it, to the surface's own target;
 * a provider that does not answer, a swap with no surface page and a page the table never saw leave the choice
 * bit for bit as it was. `saved` is how many fences the pick excludes from the wait (today's fence minus the target, never < 0). */
enum NativeAdrenoSurfaceFenceAnswer : uint32_t {
    NativeAdrenoSurfaceFenceAnswerNotReady = 0,  /* no provider, before S9, after a loss, recovering */
    NativeAdrenoSurfaceFenceAnswerNoPage = 1,    /* the swap has no surface page to ask for: not asked */
    NativeAdrenoSurfaceFenceAnswerReply = 2,     /* the reply is valid */
    NativeAdrenoSurfaceFenceAnswerDiscarded = 3  /* a recovery gave up the job that wrote the page */
};
/* The fence of a page that no job will finish: nothing retires it. */
constexpr uint64_t NativeAdrenoSurfaceFenceNever = UINT64_MAX;
enum NativeAdrenoSurfaceFenceKind : uint32_t {
    NativeAdrenoSurfaceFenceKept = 0,   /* not ready / no page / nothing fenced to begin with */
    NativeAdrenoSurfaceFenceMiss = 1,   /* asked, the page is not in the table */
    NativeAdrenoSurfaceFenceHit = 2     /* the surface's own target replaced the choice */
};
struct NativeAdrenoSurfaceFencePick {
    bool fenced;
    uint64_t fence;
    uint32_t kind;
    uint64_t saved;
};
/* A later opaque submit says nothing about which pre-PROGRAM write it
 * superseded. Cover the original watermark and any known page writer. */
constexpr uint64_t NativeAdrenoSurfaceFenceTarget(const NativeAdrenoSurfaceFenceReply &reply, uint64_t programmed)
{
    if (reply.unmanifested && reply.target > programmed)
        return NativeAdrenoSurfaceFenceMax(programmed, reply.writer);
    return reply.target;
}

constexpr NativeAdrenoSurfaceFencePick NativeAdrenoSurfaceFencePickFence(uint32_t answer, const NativeAdrenoSurfaceFenceReply &reply,
                                                                         bool fenced, uint64_t fence)
{
    if (!fenced || answer != NativeAdrenoSurfaceFenceAnswerReply) return {fenced, fence, NativeAdrenoSurfaceFenceKept, 0};
    if (!reply.matched || !reply.target) return {fenced, fence, NativeAdrenoSurfaceFenceMiss, 0};
    const uint64_t target = NativeAdrenoSurfaceFenceTarget(reply, fence);
    const uint64_t saved = fence > target ? fence - target : 0;
    return {true, target, NativeAdrenoSurfaceFenceHit, saved};
}

/* Whether `fence` is retired at CP completion watermark `retired` (fence 0 is "none", always retired; wrap-safe). */
constexpr bool NativeAdrenoSurfaceFenceRetired(uint64_t fence, uint64_t retired)
{
    return fence <= retired;
}

/* Flip-time check for a Hit-picked job (NativeGopDisplay::checkSurfaceFence; portable so tests/gop_surface_fence_host.cpp runs
 * the same code): after the job's fence wait, the display re-queries the provider for the same surface page.
 *  - early: matched with a non-zero t2 newer than picked and not newer than globalAtProgram (a write issued before PROGRAM but
 *    recorded after the pick, or any missed writer) and t2 is not yet retired; distance = t2 - picked in the issued sequence.
 *  - advanced: globalAtProgram is not retired at flip time (the old newest-fence rule would still be waiting).
 *  - unknown: the re-query did not match (NotReady / evicted / zero target).
 * Fence 0 is "none": picked == 0 or globalAtProgram == 0 yields neither early, advanced nor unknown. */
struct NativeAdrenoSurfaceFenceCheckResult {
    bool early;
    bool advanced;
    bool unknown;
    uint64_t distance;
};
constexpr NativeAdrenoSurfaceFenceCheckResult NativeAdrenoSurfaceFenceCheck(
    uint64_t picked, uint64_t globalAtProgram, uint64_t t2, bool matched, bool t2Retired, bool globalRetired)
{
    if (!picked || !globalAtProgram) return {false, false, false, 0};
    if (!matched || !t2) return {false, false, true, 0};
    const bool laterWriter = t2 > picked && t2 <= globalAtProgram;
    const bool early = laterWriter && !t2Retired;
    const bool advanced = !globalRetired;
    return {early, advanced, false, early ? t2 - picked : 0u};
}

#endif
