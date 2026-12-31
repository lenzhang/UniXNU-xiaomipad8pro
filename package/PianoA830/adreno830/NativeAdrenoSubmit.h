/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_SUBMIT_H
#define NATIVE_ADRENO_SUBMIT_H
#include "A830Rings.h"
#include "NativeAdrenoFenceLine.h"
#include "NativeAdrenoFrameLedger.h"
#include "NativeAdrenoVm.h"
#include "NativeAdrenoStatus.h"

struct NativeAdrenoSurfaceFenceTable;
/* The pages a job declares written: its record is there before anybody can find its fence issued. */
struct NativeAdrenoSurfaceWrites {
    NativeAdrenoSurfaceFenceTable *table;   /* null before the publish made it: nothing is recorded */
    const uint64_t *pages;
    uint32_t count;
    bool complete;
};

/* IBs of one submission: a whole frame, so the ring prologue (cache flush, idle wait, thread switch) runs once per frame. */
enum : size_t {NativeAdrenoSubmitMaxBuffers=128};
/* Job slots shared by every client (ARCHITECTURE 5.4). UniXNU-piano (2026-12-23, W-091): they belong to the ring, not to the client
 * ranges (queue / NativeAdrenoSubmitRangeQueues, the publish shell's places), of which there are as many as the GPU address space has
 * windows. The first NativeAdrenoSubmitPoolJobs slots hold a range's first job in flight: slot 0 is range 0's (the render server's),
 * any other range takes a free one of the rest. The last twelve are shared: range 0 may also take those; every other range has at
 * most its pool job in flight (admission control in place of preemption, ARCHITECTURE 4.17). A caller with nothing in flight is never
 * told Busy for want of a slot: with every pool slot taken it sleeps on the next fence (NativeAdrenoSubmitRetry).
 * gpu-gap B (20261130-ui-perf/ANALYSIS.md, machdep.piano_gpu_ext_inflight=N): the newest N - 1 shared slots (N at most
 * NativeAdrenoSubmitMaxExtInflight, so the newest five) are also the external ranges' further job slots (their pool job active
 * is the only way slotLocked looks there, and a range holds at most N jobs in all: extSharedLocked). The render server takes the
 * shared slots oldest first, the external ranges newest first; the seven oldest shared slots are never an external range's, so the
 * render server keeps its own slot and seven shared ones whatever the external ranges hold (ext-inflight-6, 2026-12-13). The
 * fences, the order and the recovery do not care which slot a job sits in. */
#ifdef ADRENO830_MACOS
enum : uint32_t {NativeAdrenoSubmitPoolJobs=64};
#else
enum : uint32_t {NativeAdrenoSubmitPoolJobs=32};
#endif
enum : uint32_t {
    NativeAdrenoSubmitJobs=NativeAdrenoSubmitPoolJobs+12,
    NativeAdrenoSubmitRangeQueues=1020,                    /* NativeAdrenoAbiMaxQueues: one client's queues */
    NativeAdrenoSubmitRangeLimit=65536,                    /* a range fits an entry of NativeAdrenoRanges */
    NativeAdrenoSubmitSharedJobs=NativeAdrenoSubmitJobs-NativeAdrenoSubmitPoolJobs,
    /* gpu-gap B: the most jobs an external range has in flight (machdep.piano_gpu_ext_inflight's largest value, Adreno830Status.h
     * Adreno830ExtInflightMax): its pool slot and the newest NativeAdrenoSubmitExtSharedJobs shared slots. */
    NativeAdrenoSubmitMaxExtInflight=6,
    NativeAdrenoSubmitExtSharedJobs=NativeAdrenoSubmitMaxExtInflight-1,
    NativeAdrenoSubmitRetryLimitUs=200000,                 /* the longest in-kernel wait for ring space (ARCHITECTURE 5.4) */
    NativeAdrenoSubmitHistory=64,                          /* fences whose client range is remembered (page-fault attribution) */
    /* UniXNU-piano (2026-11-22, test only): the hold packet in front of a held job (armHold): CP_WAIT_TIMESTAMP (header + 4) on the
     * memptrs word at NativeAdrenoSubmitHoldOffset, which nothing writes (0), waited for >= 1. */
    NativeAdrenoSubmitHoldWords=5,
    NativeAdrenoSubmitHoldOffset=0x800,
    /* A job's packets from its admission until it passed: one CP_INDIRECT_BUFFER (4 words) per buffer, the hold. */
    NativeAdrenoSubmitJobWords=NativeAdrenoSubmitMaxBuffers*4+NativeAdrenoSubmitHoldWords,
    /* The jobs a ring has at most, as the donor's: one runs, the next is there when it ends. */
    NativeAdrenoSubmitRingDepth=2,
    /* The store attachReplayStore() takes: every job slot's words (157 KiB on macOS, 91 KiB upstream). Outside the object, so the
     * kext's static data stays as it was (gpu-recover2's first KC: 0x43180 bytes of __DATA found no gap in the kext collection). */
    NativeAdrenoSubmitReplayStoreWords=NativeAdrenoSubmitJobs*NativeAdrenoSubmitJobWords+
        /* and the job that goes on a ring now, with what is between its buffers and behind the last (emitLocked, Ring lock) */
        NativeAdrenoSubmitJobWords+uint32_t(NativeAdrenoSubmitMaxBuffers)*NativeAdrenoRingBetweenWords+NativeAdrenoRingMarkerWords,
};
/* What a recovery did to the jobs once the GPU stopped (NativeAdrenoSubmit::rewind, the donor's GpuDevice::rewind). */
struct NativeAdrenoSubmitRewind {
    uint32_t culprit_fence;                /* the job given up; 0: none */
    uint32_t culprit_context,culprit_range,culprit_queue;   /* whose it is: the client's token, its range, its queue in that */
    uint32_t retired;                      /* jobs the GPU had finished */
    uint32_t skipped;                      /* the culprit, and what its queue has behind it */
    uint32_t others,siblings;              /* jobs that run again: of other programs, of the culprit's other queues */
    uint32_t rerun;                        /* the fence of the one the GPU had begun: its work can happen twice; 0: none */
};
static_assert(uint32_t(NativeAdrenoSubmitJobs)<=uint32_t(NativeAdrenoRangesMax) &&
              uint32_t(NativeAdrenoSubmitHistory)<=uint32_t(NativeAdrenoRangesMax) &&
              NativeAdrenoSubmitRangeLimit==UINT32_C(1)<<16,"a range set holds an entry per job slot and per remembered fence");
/* Internal status, never returned to user space: the ring has no room for this submission now and the caller has nothing in flight,
 * so it must not be told Busy (Turnip could only spin 64 x 100 us and then declare the device lost). The caller of submit() drops
 * every lock, sleeps until *retry_fence completes (or its 200 ms bound passes) and submits again; NativeAdrenoSubmitWithRetry below is
 * that loop. The value is kIOReturnNoSpace's, so a leak would still be an error, never a success. */
static constexpr IOReturn NativeAdrenoSubmitRetry=IOReturn(0xe00002dbu);
#if defined(kIOReturnNoSpace)
static_assert(NativeAdrenoSubmitRetry==kIOReturnNoSpace,"NativeAdrenoSubmitRetry is kIOReturnNoSpace's value");
#endif
struct NativeAdrenoSubmitBuffer {
    uint64_t handle;
    uint64_t iova;
    size_t bytes;      /* Complete indirect-buffer range in bytes. */
    bool begins=false; /* a command buffer (NativeAdrenoSubmitBufferBegins) */
    bool leave=false;  /* the CP may leave it in the middle (NativeAdrenoSubmitBufferLeave) */
};
/* Reusable storage for a job’s VM handles. The handle words follow the header. */
struct NativeAdrenoSubmitHandles {
    NativeAdrenoSubmitHandles *next;
    size_t bytes;
    uint64_t *data() {return reinterpret_cast<uint64_t *>(this+1);}
    static NativeAdrenoSubmitHandles *allocate(size_t count);
    static void free(NativeAdrenoSubmitHandles *);
    size_t capacity() const {return (bytes-sizeof(*this))/sizeof(uint64_t);}
};
struct NativeAdrenoSubmitStats {
    uint32_t submissions,completed,timeouts,poisoned_jobs;
    uint32_t busy,retries,abandoned,sweeps;   /* Busy answers, NativeAdrenoSubmitRetry answers, jobs dropped by recover(), on-demand retires */
    size_t references_held,references_retired,peak_jobs;
    /* Jobs that recoveries let run again, jobs skipped for a culprit, holds. */
    uint32_t replayed,skipped,holds;
    uint32_t reruns;   /* jobs run again that the CP had begun (rewind().rerun) */
};
/* UniXNU-piano (2026-12-23, W-133 follow-up; machdep.piano_adreno_submit_retry): why a submission was answered Busy or
 * NativeAdrenoSubmitRetry, per reason, since boot. submit() counts its own answers; the publish shell adds the ones it gives before
 * submit() (a power transition, a recovery in progress). Each answer counts once: a retry loop's every try is one answer.
 *   Transient  the shared transient budget is over (transientOverLocked, before the slot and again in the committing hold)
 *   Slot       no job slot for the range (slotLocked null after the sweep)
 *   Power      A830PowerState::acquire failed (a transition): the publish shell
 *   Recovery   halt() or the owner's pending recovery (checkAdmissionLocked), a recovery that ran while the job was prepared, or the
 *              shell's recovering()
 *   Lease      the display scans out a BO the job names and may write (requestDisplayRetire) */
enum NativeAdrenoSubmitRetryReason : uint8_t {
    NativeAdrenoRetryTransient,NativeAdrenoRetrySlot,NativeAdrenoRetryPower,NativeAdrenoRetryRecovery,
    NativeAdrenoRetryLease,NativeAdrenoRetryReasons
};
/* The counters with the ring-wide transient state: the charge now, its peak since boot, the budget at the pressure now. */
struct NativeAdrenoSubmitRetryInfo {
    uint64_t reasons[NativeAdrenoRetryReasons];
    uint64_t lease_idle,lease_open,lease_blocked;   /* display leases taken on an idle ring, beside unfinished work, refused for it */
    /* Leases whose pages were all checked, those of them that ended at once, for work in their way, a writer that met them or a frame
     * that changed (they count neither as idle nor as open), and how long leases held the submissions' lock, in all and at most. */
    uint64_t lease_built,lease_revoked,lease_ring_us,lease_ring_max_us;
    uint64_t transient_bytes,transient_peak,limit;
    uint32_t pressure;   /* NativeAdrenoPressure*; Critical without a pressure feed */
};
/* machdep.piano_adreno_submit_retry's fields in order, "name=value" each, one space apart: the five reasons, then the transient state. */
static constexpr unsigned NativeAdrenoSubmitRetryFields=NativeAdrenoRetryReasons+11;
static inline const char *NativeAdrenoSubmitRetryField(const NativeAdrenoSubmitRetryInfo &info,unsigned field,uint64_t &value)
{
    static constexpr const char *names[NativeAdrenoSubmitRetryFields]={"transient","slot","power","recovery","lease",
        "transient_bytes","transient_peak","limit","pressure","lease_idle","lease_open","lease_blocked",
        "lease_built","lease_revoked","lease_ring_us","lease_ring_max_us"};
    static_assert(NativeAdrenoRetryReasons==5,"a new reason needs its sysctl name");
    if(field>=NativeAdrenoSubmitRetryFields)return nullptr;
    if(field<NativeAdrenoRetryReasons)value=info.reasons[field];
    else {
        const uint64_t state[]={info.transient_bytes,info.transient_peak,info.limit,info.pressure,
            info.lease_idle,info.lease_open,info.lease_blocked,
            info.lease_built,info.lease_revoked,info.lease_ring_us,info.lease_ring_max_us};
        value=state[field-NativeAdrenoRetryReasons];
    }
    return names[field];
}
/* The publish shell's ring (NativeAdrenoPublish.cpp): zeros before publish. */
extern "C" void native_adreno_submit_retry_stats(NativeAdrenoSubmitRetryInfo *out);
#ifdef ADRENO830_MACOS
/* UniXNU-piano (2026-12-23, W-133 follow-up 2; machdep.piano_adreno_submit_spans): where the 91 -> 92 submit-to-wake time goes, an
 * instrument, not a fix. Each span is the CPU time of one section the 92 line added on the submit or the retirement path, from
 * mach_absolute_time before to after it: calls, ticks and the items it handled, relaxed atomics, since boot.
 *   Prepare        submit(): prepareJob with the Ring lock dropped (each IB's VM describe, holdJob per pin, the cache clean)
 *   Hold           inside it: the holdJob loop alone; items = pins held (ae5d8a626 / 6abf4c86e)
 *   Relock         submit(): retaking the Ring lock after prepareJob (another submitter or a retirement holds it)
 *   Release        releaseLocked(): the VM release of the job's pins with the Ring lock dropped; items = pins (on WaitFence's return
 *                  path when the waiter retires its own job)
 *   ReleaseRelock  releaseLocked(): retaking the Ring lock after that release
 *   Charge         chargeLocked(): W-097's per-job GPU-time charge (e362f4412)
 *   Surface        the user client's noteSurfaces after a submit with IOSurface entries; items = surfaces noted (bd27c22cf; the CPU
 *                  locks that then wait for the GPU are machdep.piano_surface_sync's waits / waited_us) */
enum NativeAdrenoSubmitSpan : uint8_t {
    NativeAdrenoSpanPrepare,NativeAdrenoSpanHold,NativeAdrenoSpanRelock,NativeAdrenoSpanRelease,NativeAdrenoSpanReleaseRelock,
    NativeAdrenoSpanCharge,NativeAdrenoSpanSurface,NativeAdrenoSpans
};
struct NativeAdrenoSubmitSpanTotals {uint64_t calls[NativeAdrenoSpans],ticks[NativeAdrenoSpans],items[NativeAdrenoSpans];};
extern "C" NativeAdrenoSubmitSpanTotals native_adreno_submit_spans;   /* NativeAdrenoSubmit.cpp */
/* NativeAdrenoSubmit.cpp: mach_absolute_time at the start, and at the end the relaxed adds of one call, its ticks and items. Out of
 * line, so this header names no clock: host fixtures that include it bring their own (submit_close's mach_absolute_time). */
uint64_t NativeAdrenoSpanBegin();
void NativeAdrenoSpanEnd(NativeAdrenoSubmitSpan span,uint64_t began,uint64_t items=0);
/* A relaxed copy for the sysctl and the tests. */
static inline void NativeAdrenoSpanRead(NativeAdrenoSubmitSpanTotals &out)
{
    for(unsigned i=0;i<NativeAdrenoSpans;++i) {
        out.calls[i]=__atomic_load_n(&native_adreno_submit_spans.calls[i],__ATOMIC_RELAXED);
        out.ticks[i]=__atomic_load_n(&native_adreno_submit_spans.ticks[i],__ATOMIC_RELAXED);
        out.items[i]=__atomic_load_n(&native_adreno_submit_spans.items[i],__ATOMIC_RELAXED);
    }
}
/* machdep.piano_adreno_submit_spans's field names, "<name>=<calls>/<ns>/<items>" each, one space apart. */
static inline const char *NativeAdrenoSpanName(unsigned span)
{
    static constexpr const char *names[NativeAdrenoSpans]={"prepare","hold","relock","release","release_relock","charge","surface"};
    return span<NativeAdrenoSpans?names[span]:nullptr;
}
#endif
#ifdef ADRENO830_MACOS
/* UniXNU-piano (2026-11-21, 20261121-ws-crash: "WindowServer slot 0 Submit -> BadArgument" said nothing of which check refused): why a
 * submission was refused, for the console's line after its "call failed" line (NativeAdrenoSubmitRefusalLine). index is the refused
 * entry of the request (UINT32_MAX: none) with its handle, iova and bytes; mapped and mapped_bytes the mapping or object the entry was
 * checked against (0: none found); a and b named per code. The user-client core fills what it checks itself and the entry's BO handle,
 * submit() (its refusal argument) the VM's view: there handle is the VM's mapping handle. */
enum NativeAdrenoSubmitWhy : uint8_t {
    NativeAdrenoSubmitWhyNone,
    NativeAdrenoSubmitWhyNotOpen,     /* the connection is closed, or the submit object not attached or poisoned */
    NativeAdrenoSubmitWhyCount,       /* count the buffer_count, a reserved: no entry, more than the most, or reserved nonzero */
    NativeAdrenoSubmitWhyQueue,       /* a the queue: not one of the connection's open queues */
    NativeAdrenoSubmitWhyWaitFence,   /* a the wait_fence: never issued */
    NativeAdrenoSubmitWhyBytes,       /* the entry's bytes 0, not a multiple of 4 or past the largest IB */
    NativeAdrenoSubmitWhyHandle,      /* the entry's handle is no live object of the connection; a the next handle it gives out */
    NativeAdrenoSubmitWhyNotMapped,   /* a live object that is not GPU-mapped (mapped_bytes its size), or the VM's mapping is unknown or
                                       * not wholly mapped */
    NativeAdrenoSubmitWhyRange,       /* the IB is not inside its mapping [mapped, +mapped_bytes) or the mapping is not GPU-readable (a
                                       * its permissions) */
    NativeAdrenoSubmitWhyQueueFull,   /* no job slot, or a recovery holds the rings */
    NativeAdrenoSubmitWhyOther,       /* a device reference, the submission's maintenance or the ring refused (status) */
    NativeAdrenoSubmitWhyTransient,   /* a the transient_bytes charged, b the distinct bytes of the BOs the job pins (less) */
    NativeAdrenoSubmitWhyRecord,      /* the record's one copy refused it (NativeAdrenoPinTable::prepare): bytes its size, a 1 out of line */
};
struct NativeAdrenoSubmitRefusal {uint8_t why;uint32_t index,count;uint64_t handle,iova,bytes,mapped,mapped_bytes,a,b;IOReturn status;};
#endif
/* The M10 lock split (ARCHITECTURE 5.4): the publish shell installs IOLock hooks; without hooks nothing is serialised here (host
 * tests, or a caller that serialises everything itself). Ring covers this object's job slots and every submission into the ring
 * (held for microseconds; never while sleeping). Memory covers the BO pool behind NativeAdrenoMemory, which the user-client cores
 * share (a pooled BO's allocation and release), and user imports; a BO outside the pool is allocated, write-combined and released
 * without it (NativeAdrenoMemory::allocatePooled: it touches nothing shared). The VM serialises itself (NativeAdrenoVm's two locks:
 * the table lock for map, unmap, park and trim, the records lock for the per-buffer work of a submission and a retirement, which never
 * waits for a table transaction) and is called with or without these. Retire serializes sweeps and recovery while a job’s references
 * are dropped outside Ring. prepareJob and releaseReferences run without Ring and take only the VM's records lock, once each.
 * Order (W-025): a connection’s own lock, then Retire before Ring or Memory alone, then the VM's table lock, then its records lock. */
enum NativeAdrenoSubmitLock : uint32_t {NativeAdrenoSubmitLockRing,NativeAdrenoSubmitLockMemory,NativeAdrenoSubmitLockRetire};
struct NativeAdrenoSubmitLocks {
    void *cookie;
    void (*lock)(void *cookie,NativeAdrenoSubmitLock which);
    void (*unlock)(void *cookie,NativeAdrenoSubmitLock which);
    void (*placed)(void *cookie)=nullptr;              /* under Ring: the GPU got jobs, the governor's sign of work */
};
/* Kernel-side execbuf and scheduler (the donor's core/GpuScheduler, over the shell's locks and job slots). submit() admits a job: it
 * validates the indirect buffers, takes a device reference per distinct buffer until the job has passed, and gives it the next fence of
 * the one sequence the ABI has. The job then waits in line. place() puts the jobs on the rings (A830Rings) in the order of their turns:
 * the render server's on the desktop's, each other process's on the one ring it has for as long as it has jobs there, the process that
 * has had the least of the GPU first when a ring is free: however many connections and queues it has, it is one. A connection's jobs go
 * in the order it submitted them, so its fences pass in that order; those of different connections pass in any (NativeAdrenoFenceLine).
 * A recovery puts every job the rings had back in line, but for the one the GPU hung in and what its queue has behind it.
 * Buffers may be sub-ranges of a live VM mapping but never a different IOVA, an unmapped handle, a table pool or a range that includes
 * unreadable bytes. The submit path does no TLB invalidation, no logging, no CPU wait and no cache maintenance beyond the VM's
 * maintained list (GPU-read-only imports mapped non-cacheable, empty from coherence level 1; ARCHITECTURE 2.2, 4.14.1, 5.4). A job a
 * ring did not take stays in line or, when the ring failed with it, is the recovery's: its caller has the fence either way. */
class NativeAdrenoSubmit final {
    struct Job {
        uint64_t sequence=0;          /* which job it is (NativeAdrenoFenceLine) */
        uint32_t fence=0;             /* its low word, what the client has */
        uint32_t queue=0;
        uint32_t count=0;
        bool active=false,preparing=false;
        bool occupied() const {return active || preparing;}
        uint64_t handles[NativeAdrenoSubmitMaxBuffers]{};
        NativeAdrenoSubmitHandles *extended=nullptr;
        /* What a ring gets: the packets (in the store's slice of this job slot), the client's GPU context, the source. */
        uint32_t word_count=0,context=0,source=0;
        uint64_t begins[NativeAdrenoSubmitMaxBuffers/64]={};   /* the buffers that begin a command buffer, but for the first */
        uint64_t leave[NativeAdrenoSubmitMaxBuffers/64]={};    /* those the CP may leave in the middle */
        /* cancelled: runs nothing more, its fence is discarded. stood: the GPU stood in it at a recovery that blamed nobody. */
        bool cancelled=false,cache_barrier=false,placed=false,stood=false;
        bool declared=false;          /* its manifest names every buffer it writes (NativeAdrenoSurfaceFence.h's "complete") */
        uint8_t ring=0;
        uint32_t number=0,turn=0;     /* on that ring; which of the processes the ring had since the start (turns_) */
        uint64_t after[2]={};         /* the job slots whose jobs have to be over first, or before it on its ring */
        void clear() {
            active=false;count=0;sequence=0;fence=0;queue=0;word_count=0;context=0;source=0;owner=nullptr;transient_bytes=0;
            cancelled=cache_barrier=placed=stood=declared=false;ring=0;number=turn=0;after[0]=after[1]=0;
        }
        /* UniXNU-piano (2026-12-23, W-097): the submitting connection's status (submit()'s owner), charged the job's GPU time when it
         * retires (chargeLocked). The connection's core is torn down only once no job of its context is active (waitRange), so the
         * status outlives every job that names it. */
        const NativeAdrenoStatus *owner=nullptr;
        uint64_t transient_bytes=0;   /* the job's share of transient_bytes_, from its admission until releaseLocked */
    } jobs_[NativeAdrenoSubmitJobs];
    /* UniXNU-piano (2026-12-23, W-097): the CPU view of the CP-side timing slots (attachTiming; A830CpTiming.h), null: none. */
    const volatile uint32_t *timing_=nullptr;
    /* A retiring job's GPU time to its owner (A830CpTiming.h Busy), or one untimed job; nothing without an owner. Ring lock. */
    void chargeLocked(const Job &);
    NativeAdrenoVm *vm_=nullptr;
    A830Rings *rings_=nullptr;
    NativeAdrenoFenceLine line_;
    uint32_t turns_[A830Rings::Count]={};
    uint64_t charged_[A830Rings::Count]={};  /* what of used() the ring's program was charged for, or had without a job */
    uint32_t ticked_[A830Rings::Count]={};   /* what each ring had at its head at the last tick() */
    bool stopping_=false;                    /* tick(): only a recovery ends what is left, and nothing is placed until then */
    NativeAdrenoSubmitLocks locks_{};
    NativeAdrenoSubmitStats stats_{};
#ifdef ADRENO830_MACOS
    uint32_t job_slot_refusals_=0;
#endif
    bool attached_=false,poisoned_=false,halted_=false;
    /* The ring-wide transient overlap charge (ABI 6 SubmitJob's transient_bytes): the sum over the committed jobs, Ring lock; kept
     * through a recovery. The budget is transient_limit_ >> pressure, none at Critical or without a pressure feed. */
    uint64_t transient_bytes_=0;
    uint64_t transient_peak_=0;   /* the largest transient_bytes_ since boot, Ring lock */
    uint64_t retry_reasons_[NativeAdrenoRetryReasons]{};   /* noteRetry; relaxed atomics */
    /* A committed job's charge: into the ring-wide sum and its peak. */
    void chargeTransientLocked(Job &job,uint64_t bytes) {
        job.transient_bytes=bytes;transient_bytes_+=bytes;
        if(transient_bytes_>transient_peak_)transient_peak_=transient_bytes_;
    }
    uint64_t transient_limit_=0;
    const uint32_t *transient_pressure_=nullptr;
    uint64_t transientLimitLocked(uint32_t pressure) const;
    /* Whether a job charging bytes must wait: something is charged and bytes do not fit beside it (a sole job is admitted). */
    bool transientOverLocked(uint64_t bytes) const;
    uint32_t surface_epoch_=0;   /* Ring lock. 0 disables Method 20 tracking. */
    void advanceSurfaceEpochLocked();
    size_t preparing_jobs_=0;
    bool sparse_change_=false;   /* Ring lock: no job may enter the shared tables */
    bool beginSparseChange();
    void endSparseChange();
    uint64_t recovery_epoch_=0;
    /* UniXNU-piano (2026-11-22): the ranges whose next submission is held (armHold), the fence of the last held job. Ring lock. */
    NativeAdrenoRanges hold_ranges_;
    uint32_t held_fence_=0;
    uint32_t *store_=nullptr;   /* attachReplayStore: NativeAdrenoSubmitJobWords words per job slot */
    NativeAdrenoSubmitHandles *free_handles_=nullptr;
    // Includes reserved allocations, in-flight jobs and reusable tables. Ring lock.
    size_t handle_tables_=0;
    void recycleHandlesLocked(NativeAdrenoSubmitHandles *);
    uint32_t *keptWords(const Job &job) const {return store_+size_t(&job-jobs_)*NativeAdrenoSubmitJobWords;}
    /* On a ring and not known to have passed. */
    bool running(const Job &job) const {return job.active && job.placed && !line_.passedAt(job.sequence);}
    bool waiting(const Job &job) const {return job.active && !job.placed;}
    template<class A,class B> static bool sameProgram(const A &a,const B &b)   /* of a job, or of its context and queue */
    {
        return a.context==b.context && (a.context || a.queue/NativeAdrenoSubmitRangeQueues==b.queue/NativeAdrenoSubmitRangeQueues);
    }
    static uint64_t processOf(const Job &job) {return job.owner?job.owner->process():0;}
    static bool sameProcess(const Job &a,const Job &b) {return sameProgram(a,b) || (processOf(a) && processOf(a)==processOf(b));}
    static bool older(const Job &a,const Job &b) {return a.sequence<b.sequence;}
    enum : unsigned {FreeRing=A830Rings::Count,NotYet};
    Job *headLocked(unsigned ring);
    unsigned depthLocked(unsigned ring) const;
    bool metLocked(const Job &,unsigned ring) const;
    unsigned ringForLocked(const Job &) const;
    unsigned freeRingLocked() const;
    /* What a process has had of the GPU among the applications, as the rings count it (A830Rings::used), by its row in the frame ledger. */
    struct Account {uint64_t process,used;} accounts_[NativeAdrenoFrameRows]={};
    uint64_t usedLocked(const Job &) const;
    void noteUsedLocked(const Job &);        /* of the ring its process has now */
    IOReturn emitLocked(Job &,unsigned ring);
    void placeLocked();
    /* Its fence is given up and, but for one the GPU was in, all that its fence promises is over. */
    bool skippableLocked(const Job &) const;
    void skipQueueLocked(const Job &culprit);
    struct DiscardedFences {
        DiscardedFences *older;
        uint64_t oldest,newest;
        uint32_t count;
        struct {uint64_t sequence;const NativeAdrenoStatus *owner;} jobs[NativeAdrenoSubmitJobs];   /* the owner only as a name */
    };
    DiscardedFences *discarded_=nullptr;
    uint64_t newest_discarded_=0;
    void clearDiscardedLocked(uint64_t oldest_valid);
    IOReturn discardLocked(Job &);
    /* owner: whoever has only the low word of its own fence, for one from before the numbers began anew. */
    bool discardedLocked(uint64_t sequence,const NativeAdrenoStatus *owner=nullptr) const;
    /* The client range of each ring's latest NativeAdrenoSubmitHistory jobs, at the ring's number % NativeAdrenoSubmitHistory:
     * number | range << 32 | 1 << 63 (0: none). Written and read under the Ring lock; kept across completion and recovery. */
    uint64_t history_[A830Rings::Count][NativeAdrenoSubmitHistory]{};
    uint32_t history_context_[A830Rings::Count][NativeAdrenoSubmitHistory]{};
    /* The unlocked bodies; every public method takes the Ring lock around one of them. */
    /* The unfinished job a client means by a fence: its own, else the last one that got this number. */
    Job *findLocked(uint32_t fence,const NativeAdrenoStatus *owner);
    Job *slotLocked(uint32_t range);
    /* The fence that is likely to free a job slot next: the job the desktop's ring runs, then the one the CP is on, then the oldest. */
    uint32_t nextFenceLocked() const;
    /* gpu-gap B: an external range's next job slot past its pool one (machdep.piano_gpu_ext_inflight=2..6), null with the
     * one-job admission or once the range has that many jobs in flight. */
    Job *extSharedLocked(uint32_t range);
    bool rangeOutstandingLocked(uint32_t first,uint32_t count,uint32_t context=0) const;
    size_t outstandingLocked() const;
    IOReturn checkAdmissionLocked(uint32_t range,const NativeAdrenoStatus *owner);
    IOReturn prepareJob(const NativeAdrenoSubmitBuffer *,size_t,uint64_t *,size_t &,size_t &,bool &,bool
#ifdef ADRENO830_MACOS
        ,NativeAdrenoSubmitRefusal *
#endif
    );
    size_t releaseReferences(uint64_t *,size_t,uint32_t fence=0);
    IOReturn releaseLocked(Job &);
    /* A prepared job takes its references (kept of handles) and fence: storage null for a job without pins; *storage, a grown
     * table, moves to the job; else the handles are copied into its inline table. Ends the preparation. */
    void keepJobLocked(Job &,const uint64_t *handles,size_t kept,uint64_t sequence,NativeAdrenoSubmitHandles **storage);
    IOReturn retireLocked(Job &);
    IOReturn retireCompletedLocked();
    /* The sequence of a fence issued within the last half range, when nothing else is left of its job. */
    uint64_t sequenceOf(uint32_t fence) const {const uint64_t issued=line_.issuedSequence();return issued-uint32_t(issued-fence);}
    bool cancelContextLocked(uint32_t context);
    IOReturn poison();
public:
    NativeAdrenoSubmit()=default;
    ~NativeAdrenoSubmit();
    NativeAdrenoSubmit(const NativeAdrenoSubmit &)=delete;
    NativeAdrenoSubmit &operator=(const NativeAdrenoSubmit &)=delete;
    /* The fence line counts what these rings finish from here on. */
    IOReturn attach(NativeAdrenoVm *,A830Rings *);
    NativeAdrenoFenceLine &line() {return line_;}
    const NativeAdrenoFenceLine &line() const {return line_;}
    /* Refuses while jobs are outstanding or poisoned; the caller must have stopped the GPU and observed every fence before calling this. */
    IOReturn detach();
    /* Installs (or with null clears) the lock hooks; only while no job is outstanding. */
    IOReturn attachLocks(const NativeAdrenoSubmitLocks *);
    /* UniXNU-piano (2026-12-23, W-097): the CP-side timing slots the ring's framed submissions write (NativeAdrenoRing::setTiming;
     * a830cptiming::Slots slots, 8-byte aligned, the CPU's view of the same memory); null detaches. From then on every retiring
     * job's start -> done span goes to its owner's GPU time (NativeAdrenoStatus::noteGpuTime): two loads of the CP's own stamps and
     * an add, under the Ring lock the retirement already holds. */
    void attachTiming(const volatile uint32_t *slots);
    /* The transient overlap budget at Normal pressure and the shell's pressure level (NativeAdrenoPressure*; null: Critical). */
    void configureTransientOverlap(uint64_t limit,const uint32_t *pressure);
    /* GetTransientInfo's answer; render_server: the render server's range (slot 0 plus the shared slots). */
    void transientInfo(bool render_server,struct NativeAdrenoAbiTransientInfo &info) const;
    /* One Busy / NativeAdrenoSubmitRetry answer for reason (relaxed: from any thread, with or without Ring). */
    void noteRetry(NativeAdrenoSubmitRetryReason reason) {__atomic_fetch_add(&retry_reasons_[reason],1,__ATOMIC_RELAXED);}
    /* The newest unfinished work that may write the display's buffer (its VM handle, its first page), 0: none. Ring lock held, so what is
     * submitted later meets the lease (requestDisplayRetire), and this is its rule for the work before it: a job that does not name
     * the buffer, or whose complete manifest does not have it among its writes, leaves it alone. */
    uint64_t displayLeaseBlocker(uint64_t handle,uint64_t page,const NativeAdrenoSurfaceFenceTable *table) const;
    /* The counters and the transient state (takes Ring for the transient fields, as transientInfo). */
    void retryInfo(NativeAdrenoSubmitRetryInfo &info) const;
    /* Enable before serving clients. Every possible GPU write invalidates all imported physical ranges. */
    void enableSurfaceGeneration();
    void surfaceMappingChanged();
    uint64_t querySurfaceGen() const;
    void lock(NativeAdrenoSubmitLock which) const {if(locks_.lock)locks_.lock(locks_.cookie,which);}
    void unlock(NativeAdrenoSubmitLock which) const {if(locks_.unlock)locks_.unlock(locks_.cookie,which);}
    struct Pins {
        uint64_t *handles;           /* distinct live VM handles, including executable BOs */
        size_t count;
        NativeAdrenoSubmitHandles *&storage;   /* transferred only when a job owns the references */
        const uint32_t *after=nullptr;         /* fences that have to be over, or before it on its ring, when the job begins */
        uint32_t after_count=0;
    };
    // One table per job and one preparer per connection, including the kernel client.
    static constexpr size_t MaxHandleTables=NativeAdrenoSubmitJobs+NativeAdrenoSubmitRangeLimit+1;
    NativeAdrenoSubmitHandles *takeHandles(size_t count);
    void recycleHandles(NativeAdrenoSubmitHandles *);
    /* Admits one job of client range queue / NativeAdrenoSubmitRangeQueues (below NativeAdrenoSubmitRangeLimit). Returns:
     *   kIOReturnSuccess, *fence nonzero: the job runs, or its fence is discarded;
     *   kIOReturnBusy: no job slot, and the caller's range HAS a job in flight (Turnip waits for its oldest fence);
     *   NativeAdrenoSubmitRetry: no job slot and the caller's range has nothing in flight; *retry_fence (when given) is a fence whose
     *     completion frees one: sleep on it without any lock, then submit again (at most NativeAdrenoSubmitRetryLimitUs);
     *     The same answer when transient_bytes does not fit beside the charge of the jobs in flight (any range);
     *   kIOReturnBadArgument / NotReady / IOError (poisoned) as before. Nothing is referenced or written unless it succeeds.
     * queue: when the GPU hangs in a job, the jobs of the same queue behind it are given up with it; the program's other queues go on.
     * context (nonzero) is the submitting client's GPU context: the ring's context entry goes in front of a job of another program.
     * source (NativeAdrenoRingSourceRender for the render server's connections, else External) picks the desktop's ring or one of the
     * applications', and goes to the ring's stamp. UniXNU-piano: refusal (optional) receives why a refused submission was refused
     * (NativeAdrenoSubmitRefusal; untouched on success). */
    IOReturn submit(const NativeAdrenoSubmitBuffer *,size_t,uint32_t queue,uint32_t *fence,uint32_t *retry_fence=nullptr,
        uint32_t context=0,uint32_t source=NativeAdrenoRingSourceExternal
#ifdef ADRENO830_MACOS
        ,NativeAdrenoSubmitRefusal *refusal=nullptr
#endif
        ,const NativeAdrenoStatus *owner=nullptr,const NativeAdrenoSurfaceWrites *writes=nullptr,
        const Pins *pins=nullptr,uint64_t transient_bytes=0);
    /* Gives the rings what may run now. After an admission, a retirement and a recovery it has been called already. */
    void place();
    bool queueOutstanding(uint32_t queue) const;
    /* Queues [first, first+count): whether any of their jobs is outstanding, and a wait for every one of them (oldest first) that
     * leaves other queues' jobs alone. Each client of the shared ring owns one such range. The waits poll with the clock's idle hook
     * between zero-timeout checks and hold no lock while idle (connection teardown only; fence waits of clients sleep on the fence
     * event in the publish shell instead). */
    bool rangeOutstanding(uint32_t first,uint32_t count,uint32_t context=0) const;
    IOReturn waitRange(uint32_t first,uint32_t count,const NativeAdrenoRingClock *,uint32_t timeout_us,uint32_t context=0);
    /* UniXNU-piano (2026-12-11, bounded indirect retirement): retireCompleted()'s sweep and the range question of rangeOutstanding()
     * in ONE pass under the Ring lock, for a mapped BO whose user asked to free it while its window still has work (an indirect
     * reference of a newer job can reach it). *blocked says whether such a job remains once the passed ones are retired; *newest is
     * the newest sequence among them (0: none). With since 0 every job of the queues counts. With a fence a caller remembered from an
     * accepted free only jobs submitted at or before it count. A refusal that leaves the handle live must pass 0 again.
     * Sparse objects use changeSparse instead because the other ranges can still reach their leaves. */
    IOReturn retireRangeSince(uint32_t first,uint32_t count,uint32_t context,uint64_t since,bool *blocked,uint64_t *newest);
    /* Retires (without waiting) every job whose fence the CP has already passed, so completed work never pins buffers or job slots
     * just because nobody called wait(). The fence interrupt's retire_call runs it (native_adreno_retire_completed). */
    IOReturn retireCompleted();
    /* Every ring shares one GPU address space. Keep admission closed from
     * the idle check through the table transaction, without holding a
     * scheduler lock while allocating, publishing or synchronizing the TLB. */
    template<class Change> IOReturn changeSparse(Change change)
    {
        if(!beginSparseChange())return kIOReturnBusy;
        const IOReturn result=change();
        endSparseChange();
        return result;
    }
    /* Waits for every outstanding job in submission order and retires its references. */
    IOReturn waitAll(const NativeAdrenoRingClock *,uint32_t timeout_us);
    /* Checks the fence (timeout_us 0: once, which is all the kernel's WaitFence does after its lock-free sleep) and on completion
     * retires the job's references. A fence whose job was already retired succeeds once the CP has passed it; a fence the ring never
     * issued is kIOReturnBadArgument. */
    IOReturn wait(uint32_t fence,const NativeAdrenoRingClock *,uint32_t timeout_us,const NativeAdrenoStatus *owner=nullptr);
    /* Whether this fence was given (nonzero, at most the newest handed out). */
    bool issued(uint64_t fence) const;
    /* Whether the job is over (false for a fence never issued or a discarded one). */
    bool completed(uint32_t fence) const;
    /* Whether a recovery or a cancellation gave this job up; its fence passed all the same. Without a lock when none of its age was. */
    bool discarded(uint64_t sequence) const;
    uint32_t lastSubmitted() const {return line_.lastSubmitted();}
    /* The fence of the job at the head of the ring the CP is on; 0: none. */
    uint32_t standing();
    /* The jobs in flight when a GPU page fault's top half read the number the CP's ring had completed and the last one given on it (M14
     * P0, ARCHITECTURE 4.12.3): *ranges gets the client range of every number in (completed, issued] of that ring (empty when the
     * interval is: nothing was in flight). kIOReturnUnsupported when the interval is longer than NativeAdrenoSubmitHistory or holds a
     * number that is no job's or no longer remembered: nothing can be said then. Ring lock; thread context only (the bottom half). */
    IOReturn rangesInFlight(unsigned ring,uint32_t completed,uint32_t issued,NativeAdrenoRanges *ranges) const;
    /* The context token and queue range of all jobs in the sampled interval. Zero for ambiguous or missing jobs. */
    uint32_t singleInFlightContext(unsigned ring,uint32_t completed,uint32_t issued,unsigned &range) const;
    /* A recovery (ARCHITECTURE 4.13.4), in this order. halt(): submit() admits nothing (NativeAdrenoSubmitRetry without a retry fence,
     * or Busy for a range with a job in flight) and nothing is placed until resume(). Then the GPU stops. rewind(): jobs the rings had
     * finished retire; the job the GPU was in, if it is to blame or stood there at an earlier recovery that blamed nobody, is given up
     * with what its queue has behind it; the rest goes back in line in its old order. faulted: this job is to blame whoever else is.
     * A poisoned object loses every job (kIOReturnIOError) and can be used again after resume(). Then the rings start again, empty
     * (A830Rings::restart), and resume() places the jobs. */
    IOReturn halt();
    IOReturn rewind(bool blame,NativeAdrenoSubmitRewind *out,uint32_t faulted=0);
    void resume();
    bool halted() const {return __atomic_load_n(&halted_,__ATOMIC_ACQUIRE);}
    /* Once a second. A job that is still at the head of the CP's ring, with nothing on the other rings, has to make room for an empty
     * one on another: if it does not in time, the rings say so (A830Rings::overdue). False: it is a closed program's, nobody else has
     * work, and a recovery ends it. Never while others have work: a closed program's job ends like any other. */
    bool tick();
    /* Reap completed work, then mark the closing context's outstanding jobs: those on a ring run on, the others never will.
     * Their DMA references stay pinned until then. */
    bool cancelContext(uint32_t context);
    /* Whether tick() left a closed program's job to a recovery and it is still there. */
    bool hasCancelledJobs();
    /* UniXNU-piano (2026-11-22, test only: piano-gpu-fault-test=1, machdep.piano_gpu_fault_hold): the next submission of any range in
     * ranges starts with the hold packet (NativeAdrenoSubmitHoldWords): the CP stops in that job for good, a real hang whose culprit
     * is known (the watchdogs find it, the recovery skips it). One shot: the first held submission disarms every range. An empty set
     * disarms. Unsupported when the memptrs page has no room for the hold word. */
    IOReturn armHold(const NativeAdrenoRanges &ranges);
    /* words[NativeAdrenoSubmitReplayStoreWords] the caller owns (the publish shell's heap allocation; a host test's array) where each
     * job's packets are until it passed; null detaches. Only while no job is outstanding. Without it no job is admitted. */
    IOReturn attachReplayStore(uint32_t *words,size_t count);
    bool replayStore() const {return store_!=nullptr;}
    NativeAdrenoRanges holdArmed() const;
    uint32_t heldFence() const;
    bool poisoned() const {return poisoned_;}
    size_t outstanding() const;
    NativeAdrenoSubmitStats stats() const {return stats_;}
#ifdef ADRENO830_MACOS
    uint32_t jobSlotRefusals() const {return __atomic_load_n(&job_slot_refusals_,__ATOMIC_RELAXED);}
#endif
};
/* RAII hold of one of the submit object's locks (Memory for the user-client core's pooled BOs and imports; a null submit object
 * holds none, for a BO outside the pool). */
class NativeAdrenoSubmitGuard final {
    const NativeAdrenoSubmit *submit_;
    NativeAdrenoSubmitLock which_;
public:
    NativeAdrenoSubmitGuard(const NativeAdrenoSubmit *submit,NativeAdrenoSubmitLock which):submit_(submit),which_(which)
    {if(submit_)submit_->lock(which_);}
    ~NativeAdrenoSubmitGuard() {if(submit_)submit_->unlock(which_);}
    void unlock() {submit_->unlock(which_);}
    void lock() {submit_->lock(which_);}
    NativeAdrenoSubmitGuard(const NativeAdrenoSubmitGuard &)=delete;
    NativeAdrenoSubmitGuard &operator=(const NativeAdrenoSubmitGuard &)=delete;
};
/* The bounded wait of ARCHITECTURE 5.4 around one submission: call(&retry_fence) submits under the caller's locks and returns the
 * status; on NativeAdrenoSubmitRetry, sleep(retry_fence, deadline_us) waits without any lock (on the fence event in the kernel) and
 * the submission is made again, until it is something else or limit_us passed since the first attempt, which turns it into
 * kIOReturnBusy. now() is microseconds. NativeAdrenoSubmitRetry never leaves this function. */
template<class Call,class Sleep,class Now>
static inline IOReturn NativeAdrenoSubmitWithRetry(Call call,Sleep sleep,Now now,uint64_t limit_us=NativeAdrenoSubmitRetryLimitUs)
{
    const uint64_t began=now();
    for(;;) {
        uint32_t retry_fence=0;
        const IOReturn status=call(&retry_fence);
        if(status!=NativeAdrenoSubmitRetry)return status;
        const uint64_t at=now();
        if(at-began>=limit_us)return kIOReturnBusy;
        sleep(retry_fence,began+limit_us);
    }
}
#endif
