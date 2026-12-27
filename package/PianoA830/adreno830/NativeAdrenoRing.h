/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_RING_H
#define NATIVE_ADRENO_RING_H
#include "A830CpTiming.h"
#include "A830IfpcStats.h"
#include <IOKit/IOTypes.h>
#include <stddef.h>
#include <stdint.h>

/* One Gen8 (A830) command processor ring and its timestamp fence, not a scheduler (ARCHITECTURE 4.9, 4.10, 4.13); A830Rings has the four.
 * Register indices are GPU-space dword offsets; the platform adds the MMIO base and multiplies by four. The ring object only
 * owns the ring memory, the memptrs page and the write pointer: A830Cp::startRing programs CP_RB_BASE/CNTL/RPTR_ADDR(_BV)
 * (KGSL gen8_rb_start order) and A830Cp::startCp starts the SQE. attach() binds and clears the memory and never touches a
 * register; the hardware RPTR/WPTR found at start are only recorded by A830Cp (ARCHITECTURE 10 #1).
 * Ring and memptrs CPU addresses must be write-combined (or otherwise non-cacheable) views of the same IOVAs mapped in the GPU
 * context (ARCHITECTURE 4.14.1): publication is a barrier before the WPTR write, never a cache clean of the ring. The memptrs
 * page is struct msm_rbmemptrs: +0 BR RPTR shadow, +4 completed fence, +8 BV RPTR shadow, +12 BV fence (ARCHITECTURE 4.13.1).
 * The CP runs one ring at a time, so a submission only moves the software's write pointer and tells A830Rings (more).
 * Every WPTR write is the KGSL fenced write (gen8_fenced_write, ARCHITECTURE 4.13.2): write, barrier, read the GMU AHB fence
 * status, and while WRITEDROPPED0 is set wait 10 us and write again, at most 200 times; the 200th failure is an error that
 * leaves the ring poisoned for the recovery (never a silent success).
 * Completion waits are A830Fence's (ARCHITECTURE 4.13.3): with a waiter installed, wait() sleeps in it; without one (host
 * tests, early bring-up) it polls the memptrs fence with the caller's clock. Nothing on the submit path logs, cleans caches or
 * reads registers other than through the fenced WPTR write. */
struct NativeAdrenoRingIo {
    void *cookie;
    /* Return zero only on a completed access. */
    int (*write32)(void *,uint32_t reg,uint32_t value);
    int (*read32)(void *,uint32_t reg,uint32_t *value);
    int (*barrier)(void *);   /* dsb sy */
    /* Optional: the GMU AHB fence status (GMUAO_AHB_FENCE_STATUS, bit 0 WRITEDROPPED0: a write to a fenced GPU register was
     * dropped while the GX domain was not ready); clear != 0 also clears it. Without it, WPTR writes are not checked. */
    void *fence_cookie;
    int (*fence_status)(void *,int clear,uint32_t *status);
    /* Optional: busy-wait between fenced WPTR retries (IODelay); without it the retries follow each other directly. */
    void (*delay_us)(void *,uint32_t us);
    /* Optional non-waking CX observation just before a doorbell. The clock measures time to fence acceptance. */
    bool (*gxCollapsed)(void *)=nullptr;
    uint64_t (*nowUs)(void *)=nullptr;
    /* There is more in the ring: the CP hears of it now, or when it comes to this ring. An error: nothing reaches the CP any more.
     * Without it the ring is the CP's only one and hands its write pointer over itself. */
    IOReturn (*more)(void *)=nullptr;
    void *more_cookie=nullptr;
};
/* What lets the CP leave the ring for another and come back; GPU addresses. */
struct NativeAdrenoRingSwitch {
    uint64_t record=0,postamble=0;                       /* where it keeps the ring's state; what it runs when it leaves */
    uint32_t postamble_words=0;
    bool anywhere=false;                                 /* in the middle of a submission too, where that says so (between) */
};
struct NativeAdrenoRingCache {
    void *cookie;
    /* Both optional (write-combined memory needs neither). publish cleans exactly the ring words a submission wrote (two calls
     * when it wraps) before the device reads them; acquire invalidates the memptrs page before the CPU reads it. */
    int (*publish)(void *,const volatile uint32_t *words,size_t bytes);
    int (*acquire)(void *,volatile uint32_t *words,size_t bytes);
};
struct NativeAdrenoRingClock {
    void *cookie;
    uint64_t (*now_us)(void *);
    /* Optional; may sleep. Never used before a successful submit. */
    int (*idle)(void *);
};
/* The completion wait of A830Fence (ARCHITECTURE 4.13.3): sleep until the memptrs fence reaches fence or timeout_us passes.
 * Returns kIOReturnSuccess (passed), kIOReturnTimeout (not yet; also when the sleep was interrupted) or any other error for a
 * lost device. observed receives the last completed fence seen. Called without any ring lock held.
 * stamp (optional; A830Fence::ringStamp, the queue meter of 4.13.5): called with the ring lock held for every kernel and framed
 * submission, after its words are written and published and right before the barrier and the WPTR write that hand fence to
 * the CP, so the stamp is in memory before the CP can complete the work. flags: whose work it is (NativeAdrenoRingSource*: the
 * kernel's for submit(), the source submitFramed() was given) and NativeAdrenoRingStampContext when it starts with the context
 * entry; for a framed submission also its process' row (NativeAdrenoRingRow*). It must not block. */
enum : uint32_t {
    NativeAdrenoRingSourceKernel=0,      /* submit(): the driver's own work */
    NativeAdrenoRingSourceRender=1,      /* submitFramed() for the render server (backboardd) */
    NativeAdrenoRingSourceExternal=2,    /* submitFramed() for any other process */
    NativeAdrenoRingSourceMask=3,
    NativeAdrenoRingStampContext=1u<<2,  /* the submission carries the context entry (a client switch, ARCHITECTURE 4.10) */
    NativeAdrenoRingRowShift=8,          /* the process in NativeAdrenoFrameLedger.h, part of submitFramed()'s source */
    NativeAdrenoRingRowMask=0xff00
};
struct NativeAdrenoRingWaiter {
    void *cookie;
    IOReturn (*wait)(void *,uint32_t fence,uint32_t timeout_us,uint32_t *observed);
    void (*stamp)(void *,uint32_t fence,uint32_t flags);
};
/* The ring lock (ARCHITECTURE 5.4, M10): serializes submissions, kick and recover between user clients and the recovery
 * thread; may sleep. Without one the callers serialize every method. Waits never take it. */
struct NativeAdrenoRingLock {
    void *cookie;
    void (*lock)(void *);
    void (*unlock)(void *);
};
enum NativeAdrenoRingFence {
    NativeAdrenoRingFenceComplete = 0,
    NativeAdrenoRingFenceTimeout,
    NativeAdrenoRingFencePoisoned,
    NativeAdrenoRingFenceArgument,
    NativeAdrenoRingFenceLost        /* the waiter reported a lost device (A830Fence: kIOReturnNotResponding) */
};
enum : uint32_t {NativeAdrenoRingStallWords = 22};   /* NativeAdrenoRing::stallState */
/* The registers the ring emits into packets or reads, as GPU-space dword offsets (Gen8 values in NativeAdrenoRingGen8Regs). */
struct NativeAdrenoRingRegs {
    uint32_t base,cntl,rptr_addr,bv_rptr_addr;           /* CP_RB_BASE 0x800, CP_RB_CNTL 0x802, CP_RB_RPTR_ADDR 0x804,
                                                            CP_RB_RPTR_ADDR_BV 0x808 (A830Cp::startRing; never SQE_CNTL) */
    uint32_t rptr,wptr,bv_rptr;                          /* CP_RB_RPTR 0x806, CP_RB_WPTR 0x807, CP_RB_RPTR_BV 0x80A */
    uint32_t scratch;                                    /* CP_SCRATCH_GLOBAL[2] 0x82C: each fence's number (A7XX 0x885) */
    uint32_t sram_init,slice_sram_init,sram_init_status; /* 0x449, 0x5E8 (0: none), 0x19F (A7XX 0x50E, -, 0x50F) */
    /* stallState(): global registers only (no CP_APERTURE_CNTL_HOST), in this order (Gen8):
     *  0 RBBM_STATUS 0x12, 1 RBBM_STATUS1 0x13, 2 RBBM_GFX_STATUS 0x15, 3 RBBM_GFX_STATUS1 0x16, 4 RBBM_INT_0_STATUS 0x6A,
     *  5 CP_INTERRUPT_STATUS_GLOBAL 0x8B5, 6 CP_CP2GMU_STATUS 0x822, 7 CP_RL_ERROR_DETAILS_0 0x840, 8 CP_RB_RPTR 0x806,
     *  9 CP_RB_WPTR 0x807, 10 RBBM_GFX_BR_STATUS 0x1A, 11 RBBM_GFX_BV_STATUS 0x1C, 12 RBBM_MISC_STATUS 0x1E,
     *  13 CP_RL_ERROR_DETAILS_1 0x841, 14 RBBM_INT_0_MASK 0x62, 15 CP_SQE_CNTL 0x815, 16 CP_RB_RPTR_BV 0x80A,
     *  17 CP_SCRATCH_GLOBAL[2] 0x82C, 18/19 CP_ALWAYS_ON_COUNTER 0x8E7/0x8E8, 20 RBBM_LPAC_STATUS 0x18,
     *  21 RBBM_SW_FUSE_INT_STATUS 0x71. Index 8 and 16 are the BR and BV read pointers ibBefore() takes. The per-pipe
     *  registers (IB1/IB2, fault status, SQE PC) need the aperture and are read by A830Cp::dumpStall/readProgress. */
    uint32_t stall[NativeAdrenoRingStallWords];
};
extern const NativeAdrenoRingRegs NativeAdrenoRingGen8Regs;
struct NativeAdrenoRingWptrStats {
    uint32_t writes;     /* fenced WPTR writes */
    uint32_t dropped;    /* writes the fence dropped at least once */
    uint32_t retries;    /* repeated writes in total */
    uint32_t slow;       /* writes that needed more than NativeAdrenoRingWptrSlowAfter retries (recorded, ARCHITECTURE 4.13.2) */
    uint32_t failures;   /* writes still dropped after the last retry: the ring is poisoned, the device goes to recovery */
};
/* Doorbells that found GX collapsed (IFPC): accepted wakes with their doorbell-to-acceptance time, and the ones whose fenced
 * write was never taken (A830IfpcStats.h). */
struct NativeAdrenoRingWakeStats {
    uint64_t wakes,failures,lastUs,maxUs,sumUs;
    uint64_t hist[A830IfpcWakeBuckets];
};
enum : uint32_t {
    NativeAdrenoRingSwitchWords = 17,        /* CP_SET_PSEUDO_REG and CP_SET_AMBLE (a6xx_emit_set_pseudo_reg) */
    NativeAdrenoRingYieldWords = 5,          /* CP_CONTEXT_SWITCH_YIELD (a6xx_flush_yield) */
    NativeAdrenoRingMarkerWords = 2,         /* from here on the CP may leave the user words in the middle, or no more */
    NativeAdrenoRingBetweenWords = 8,        /* two markers and two CP_THREAD_CONTROL */
    NativeAdrenoRingStop = 1,NativeAdrenoRingSync = 2,NativeAdrenoRingStart = 4,   /* between() */
    NativeAdrenoRingPrologueWords = 6,       /* thread selection and IFPC marker */
    NativeAdrenoRingBarrierWords = 5,        /* cache flush, invalidate and wait for idle */
    NativeAdrenoRingResetWords = 28,         /* a6xx_set_pagetable()'s A8XX context entry (two SRAM init writes) */
    NativeAdrenoRingFenceWords = 7,          /* kernel submissions: CP_SCRATCH_GLOBAL[2] + CACHE_CLEAN|IRQ timestamp */
    NativeAdrenoRingFramedFenceWords = 31,   /* user submissions: scratch, BV timestamp, BR wait, ring timestamp */
    NativeAdrenoRingTimingWords = a830cptiming::SubmitWords,   /* a framed submission with the CP-side timing (setTiming): three counter
                                                stamps and the seqno tag (A830CpTiming.h: 4 in the prologue, 12 in the fence) */
    NativeAdrenoRingGapWords = 8,            /* never filled: a full ring is never mistaken for an empty one */
    NativeAdrenoRingWptrRetries = 200,       /* KGSL GMU_CORE_LONG_WAKEUP_RETRY_LIMIT */
    NativeAdrenoRingWptrSlowAfter = 100,     /* KGSL GMU_CORE_SHORT_WAKEUP_RETRY_LIMIT: recorded */
    NativeAdrenoRingWptrDelayUs = 10,        /* KGSL GMU_CORE_WAKEUP_DELAY_US */
    NativeAdrenoRingFenceBvOffset = 12       /* msm_rbmemptrs.bv_fence */
};
class NativeAdrenoRing final {
    NativeAdrenoRingIo io_{};
    NativeAdrenoRingCache cache_{};
    NativeAdrenoRingWaiter waiter_{};
    NativeAdrenoRingLock lock_{};
    NativeAdrenoRingRegs regs_{};
    NativeAdrenoRingWptrStats wptr_{};
    NativeAdrenoRingWakeStats wake_{};
    volatile uint32_t *ring_=nullptr,*fence_=nullptr;
    size_t ring_bytes_=0,fence_bytes_=0;
    uint64_t ring_iova_=0,fence_iova_=0,timing_iova_=0;   /* timing: the CP-side timing slots' base IOVA (A830CpTiming.h), 0: none */
    NativeAdrenoRingSwitch switch_{};
    /* A submission's packets before they go into the ring (emitPrologue, emitFramedFence): the submitter's, and too many for its stack. */
    uint32_t emitted_[NativeAdrenoRingPrologueWords+NativeAdrenoRingResetWords+NativeAdrenoRingBarrierWords+NativeAdrenoRingTimingWords+
        NativeAdrenoRingSwitchWords]={};
    static_assert(sizeof emitted_>=4*(NativeAdrenoRingFramedFenceWords+NativeAdrenoRingTimingWords+
        NativeAdrenoRingYieldWords),"a framed fence fits as well");
    uint32_t next_=0,given_=0,rptr_shadow_=0,completed_=0,submissions_=0;   /* given_: the write pointer the CP has */
    uint64_t prologue_skips_=0;
    uint64_t issued_=0;   /* low word is the ring's own fence, high word counts wraps */
    bool attached_=false,poisoned_=false,reset_pending_=false,cache_barrier_pending_=false;
    uint32_t context_=0;
    IOReturn poison();
    void enter() const;
    void leave() const;
    IOReturn writeWptr(uint32_t value);
    uint32_t readShadow();
    size_t switchWords(uint32_t *words,size_t at) const;
    /* wait: the fence a context entry waits for (the ring's newest); ticket: the number the timing slot goes by. */
    IOReturn emitPrologue(uint32_t at,bool reset,bool barrier,uint32_t wait,uint32_t ticket,uint32_t *end);
    IOReturn emitFence(uint32_t at,uint32_t seqno,uint32_t *end);
    IOReturn emitFramedFence(uint32_t at,uint32_t seqno,uint32_t ticket,uint32_t *end);
    IOReturn publish(uint32_t from,uint32_t to);
    uint32_t extraWords(bool framed,bool reset,bool barrier) const;
    IOReturn submitWords(const uint32_t *words,size_t word_count,uint32_t *fence,int kind,uint32_t source,bool barrier=false,
        uint32_t ticket=0);
    NativeAdrenoRingFence poll(uint32_t fence,const NativeAdrenoRingClock *,uint32_t timeout_us,uint32_t *observed,bool retire);
    void noteCompleted(uint32_t value);
public:
    NativeAdrenoRing()=default;
    ~NativeAdrenoRing()=default;
    NativeAdrenoRing(const NativeAdrenoRing &)=delete;
    NativeAdrenoRing &operator=(const NativeAdrenoRing &)=delete;
    /* ring_bytes is a power of two in [8KiB,1MiB]; ring_iova must be aligned to ring_bytes. fence_bytes >=64 and fence_iova
     * 8-aligned. regs null means NativeAdrenoRingGen8Regs. All inputs are validated before the ring words and the memptrs
     * page are cleared; no register is written (A830Cp::startRing programs the ring). Software pointers start at 0 and the
     * first framed submission carries the context entry (Linux emits it for the first context after hw_init). */
    IOReturn attach(const NativeAdrenoRingIo *,const NativeAdrenoRingCache *,
        void *ring,size_t ring_bytes,uint64_t ring_iova,
        void *fence,size_t fence_bytes,uint64_t fence_iova,const NativeAdrenoRingRegs *regs=nullptr,
        const NativeAdrenoRingSwitch &switching={});
    /* Programs nothing. Refuses while submissions are unobserved or poisoned, because only the caller can establish real GPU
     * quiescence and unmap. */
    IOReturn detach();
    /* Optional hooks (copied; null clears). */
    void setWaiter(const NativeAdrenoRingWaiter *);
    void setLock(const NativeAdrenoRingLock *);
    /* UniXNU-piano (2026-12-13, REA-a830-submit-timing-1213): the CP-side timing of framed submissions (A830CpTiming.h). With
     * slots_iova (the base of a830cptiming::Slots slots of a830cptiming::SlotBytes bytes, 8-byte aligned, in memory the CP can
     * write and the CPU read) every framed submission from here on carries NativeAdrenoRingTimingWords more: CP_REG_TO_MEM of
     * CP_ALWAYS_ON_COUNTER before the user IBs, at the framed fence's BR selection and after its wait on the BV
     * fence, and CP_MEM_WRITE of its seqno last, all into the slot seqno & 63. No wait, thread switch or fence is added and
     * kernel and raw submissions are as before. Zero ends it. kIOReturnBadArgument: a misaligned base (nothing changes). May be
     * called before or after attach (it survives detach) and between submissions; never changes a submission already written. */
    IOReturn setTiming(uint64_t slots_iova);
    bool timing() const {return timing_iova_!=0;}
    /* The words each framed submission carries for the timing (the static framedWords leaves them out). */
    uint32_t timingWords() const {return timing()?NativeAdrenoRingTimingWords:0;}
    /* The first stamp's destination of seq's submission (0 without the timing). */
    uint64_t timingSlot(uint32_t seq) const {return timing_iova_?timing_iova_+a830cptiming::SlotBytes*(seq&(a830cptiming::Slots-1)):0;}
    /* Kernel command stream followed by the 7-word timestamp fence (CP_SCRATCH_GLOBAL[2], CP_EVENT_WRITE7 CACHE_CLEAN with
     * IRQ to memptrs+4), committed with one fenced WPTR update. Returns a nonzero fence on success. The words are copied.
     * kIOReturnBusy: the ring is full now (retry after a completion, see waitForSpace); kIOReturnNoResources: the stream can
     * never fit this ring. */
    IOReturn submit(const uint32_t *words,size_t word_count,uint32_t *fence);
    /* User command buffers: Linux a7xx_submit() framing (BR/BV threads, CCU invalidates, BV timestamp, BR wait) and, on a
     * context change, the A8XX context entry of a6xx_set_pagetable() with both SRAM init writes and the 0x19F wait. source
     * (NativeAdrenoRingSourceRender or External, and the process' row) changes no word: it only goes to the stamp, for the queue meter's attribution.
     * ticket: the driver's number for the job (NativeAdrenoFenceLine.h), which the stamp and the timing slot go by; 0: the ring's own. */
    IOReturn submitFramed(const uint32_t *words,size_t word_count,uint32_t *fence,uint32_t source=NativeAdrenoRingSourceExternal,
        bool barrier=false,uint32_t ticket=0);
    /* For the user words, between two IBs, in this order: Stop, the CP may not leave them any more; Sync, both threads wait for each
     * other; Start, it may from here on. They begin and have to end stopped. Returns how many words it wrote: none on a ring that is left
     * only after a submission. */
    size_t between(uint32_t *words,uint32_t steps) const;
    /* Packets without a timestamp fence (CP_ME_INIT, CP_SET_SECURE_MODE: KGSL/Linux spin on RPTR == WPTR instead). wptr
     * receives the new write index, which the CP has consumed everything at when CP_RB_RPTR equals it (A830Cp::waitIdle). */
    IOReturn submitRaw(const uint32_t *words,size_t word_count,uint32_t *wptr);
    /* Linux a8xx_preempt_start(), once per start of the CP and before any job: the ring's record, and a chance to leave. */
    IOReturn begin();
    /* After packets without a yield, once jobs may come: an idle CP leaves its ring only if a yield was the last thing both its threads read. */
    IOReturn rest();
    /* A write to registers behind the GMU's AHB fence; dropped: the fence status bit that says it did not arrive. */
    IOReturn writeFenced(uint32_t reg,uint64_t value,unsigned words,uint32_t dropped);
    /* While the CP runs this ring: its write pointer, unless it has that. */
    IOReturn catchUp();
    /* The CP is about to take the write pointer from the ring's record. */
    uint32_t give() {return given_=writeIndex();}
    /* The client whose submission comes next; a change of client is a context switch (a6xx_set_pagetable()). */
    void useContext(uint32_t context) {if(context!=context_) {context_=context;reset_pending_=true;}}
    /* Completion of an issued fence: the waiter's sleep when installed, else polling the memptrs fence with the clock (each
     * round calls clock->idle). Never writes registers and never advances the ring. Timeout is not poison. Retires: the
     * completed fence advances. */
    NativeAdrenoRingFence wait(uint32_t fence,const NativeAdrenoRingClock *,uint32_t timeout_us,uint32_t *observed);
    /* The same check without retiring anything (a later submission may wait on an earlier batch). Only fence values this
     * ring issued are accepted. */
    NativeAdrenoRingFence observeFence(uint32_t fence,const NativeAdrenoRingClock *,uint32_t timeout_us,uint32_t *observed);
    /* Until word_count more words (framed or not) fit: sleeps on the next completion through the waiter, or polls with the
     * clock. kIOReturnTimeout when they still do not fit; kIOReturnNoResources when they never can. */
    IOReturn waitForSpace(size_t word_count,bool framed,const NativeAdrenoRingClock *,uint32_t timeout_us);
    /* Reads regs.stall into out[NativeAdrenoRingStallWords]. Never writes a register; a failed read is poison. */
    IOReturn stallState(uint32_t *out);
    /* After the recovery re-initialized the GPU (ARCHITECTURE 4.13.4, M10): ring words and pointers back to 0, memptrs RPTR
     * shadows 0, the memptrs fences set to the last fence issued, the poison lifted, and the next framed submission carries the
     * context entry. The numbering continues; what was in the ring goes into it again as a new submission, or is failed
     * (NativeAdrenoSubmit). Call before A830Cp::startRing/startCp. */
    IOReturn recover();
    /* The ring words one framed submission of word_count words takes (reset: with the context entry), without the gap and
     * without the timing (a ring with the timing adds timingWords()). */
    static uint32_t framedWords(size_t word_count,bool reset,bool barrier=false);
    uint64_t prologueSkips() const {return __atomic_load_n(&prologue_skips_,__ATOMIC_RELAXED);}
    size_t memptrsBytes() const {return fence_bytes_;}
    /* The CP_INDIRECT_BUFFER packet that ends just before ring index rptr (what a thread whose read pointer is rptr executes):
     * its GPU address and size in dwords. kIOReturnUnsupported when the words there are not that packet. */
    IOReturn ibBefore(uint32_t rptr,uint64_t *iova,uint32_t *dwords) const;
#ifdef ADRENO830_MACOS
    /* UniXNU-piano (2026-11-21, a CB0 fault's detail): the nearest CP_INDIRECT_BUFFER packet before ring index rptr, walking back over
     * the whole ring, whose buffer [iova, + 4 * dwords) holds address: the IB a pipe's CP_IB1_BASE stands in (CP_IB1_REM_SIZE is what is
     * left of it). Reads the words without the ring lock (a diagnostic: a packet being written may be missed or half new).
     * kIOReturnUnsupported when no packet does. */
    IOReturn ibHolding(uint32_t rptr,uint64_t address,uint64_t *iova,uint32_t *dwords) const;
#endif
    bool attached() const {return attached_;}
    bool poisoned() const {return __atomic_load_n(&poisoned_,__ATOMIC_ACQUIRE);}
    uint32_t outstanding() const;
    uint64_t issuedSequence() const {return __atomic_load_n(&issued_,__ATOMIC_ACQUIRE);}
    uint32_t lastSubmitted() const {return uint32_t(issuedSequence());}
    bool issuedFence(uint32_t fence) const;
    uint32_t completedFence() const {return __atomic_load_n(&completed_,__ATOMIC_ACQUIRE);}
    /* What the CP has written, observed by a waiter or not. */
    uint32_t completed() const {return fence_?__atomic_load_n(&fence_[1],__ATOMIC_ACQUIRE):0;}
#ifdef ADRENO830_HOST_TEST
    void seedFence(uint32_t fence)
    {
        issued_=completed_=fence;
        fence_[1]=fence;
        fence_[3]=fence;
    }
#endif
    uint32_t submissions() const {return submissions_;}
    uint32_t readPointer() const {return rptr_shadow_;}       /* the BR RPTR shadow last read */
    uint32_t writeIndex() const {return __atomic_load_n(&next_,__ATOMIC_ACQUIRE);}   /* the software's write pointer */
    size_t ringBytes() const {return ring_bytes_;}
    uint64_t ringIova() const {return ring_iova_;}
    uint64_t memptrsIova() const {return fence_iova_;}
    /* The memptrs page (A830Fence reads +4 with acquire semantics; A830Cp::waitIdle reads +0). Null before attach. */
    const volatile uint32_t *memptrs() const {return fence_;}
    const NativeAdrenoRingWptrStats &wptrStats() const {return wptr_;}
    NativeAdrenoRingWakeStats wakeStats() const {
        NativeAdrenoRingWakeStats s={__atomic_load_n(&wake_.wakes,__ATOMIC_RELAXED),__atomic_load_n(&wake_.failures,__ATOMIC_RELAXED),
                                     __atomic_load_n(&wake_.lastUs,__ATOMIC_RELAXED),__atomic_load_n(&wake_.maxUs,__ATOMIC_RELAXED),
                                     __atomic_load_n(&wake_.sumUs,__ATOMIC_RELAXED),{}};
        for(uint32_t i=0;i<A830IfpcWakeBuckets;++i)s.hist[i]=__atomic_load_n(&wake_.hist[i],__ATOMIC_RELAXED);
        return s;
    }
    /* Fenced WPTR writes still dropped after the last retry (the ring was poisoned), since attach. */
    uint32_t wptrFailures() const {return __atomic_load_n(&wptr_.failures,__ATOMIC_RELAXED);}
    const NativeAdrenoRingRegs &regs() const {return regs_;}
};
#endif
