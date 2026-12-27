/* SPDX-License-Identifier: MIT */
#ifndef A830_FENCE_H
#define A830_FENCE_H
#include "A830CpTiming.h"
#include "NativeAdrenoFenceLine.h"
#include "A830Sched.h"
#include "NativeAdrenoABI.h"
#include <IOKit/IOTypes.h>
#include <stddef.h>
#include <stdint.h>

namespace pianodisplay { enum class FenceWake : uint32_t; }

/* The clients' fences and the waits for them (ARCHITECTURE 4.13, PLAN M6/M10/M13).
 *
 * Each ring's CP writes the number it finished to its memptrs+4 (CP_EVENT_WRITE7 0x88000031: CACHE_CLEAN | WRITE | IRQ, so the GPU's
 * writes are visible before the number, and RBBM_INT_0 bit20 fires). A fence is the ABI's, one sequence over all connections;
 * NativeAdrenoFenceLine knows on which ring and under which number its job is. The rings finish in any order: passed() answers for one
 * fence, completed() is the newest one with everything before it over.
 *
 * wait() is the algorithm of 4.13.3: no lock, no MMIO; assert_wait on the fence event until the caller's deadline (a 1 ms poll
 * slice only while no fence interrupt can come: polling()), re-check, thread_block. A lost interrupt is the watchdog's: a look
 * that finds the fence moved without one wakes every waiter (W-025; Linux msm's hangcheck does the same). A thread interrupted
 * before the deadline returns
 * kIOReturnTimeout ("not yet": Turnip retries a timeout and turns every other error into a lost device), kIOReturnNotResponding
 * means the device is lost, kIOReturnAborted only that the caller's connection is closing.
 *
 * The lost interrupt (W-025): while work is in flight a thread call looks every 500 ms whether a fence passed without one. It wakes the
 * waiters and kicks retirement (A830Irq::fenceMissed: counted and logged). Whether the GPU hangs is A830Recovery's to find.
 *
 * The queue meter (4.13.5): how long each submission waits on the GPU. The ring stamps every kernel and framed submission right before the barrier and the
 * WPTR write that hand it to the CP (NativeAdrenoRingWaiter::stamp = ringStamp): the time, whose work it is (the kernel's, the
 * render server's or an external process's: NativeAdrenoRingSource*), the fences open then (seqno - completed) and the seqno go into
 * stamps[seqno % A830FenceQueueStamps]; the depth is also kept as the period's maximum, and a submission that enters a new
 * context (a client switch) is counted. Whoever first sees a fence passed accounts it, several in
 * their order (latency = now - stamp): the fence interrupt's top half (signal()), a waiter that
 * finds its fence passed, and, only while no fence interrupt can arrive (polling()), the DCVS thread's takeQueue. One of them
 * accounts at a time (q_busy_); a caller that finds another at work leaves it its call and returns at once, and the accountant
 * passes again until no call came during its pass, so each completion is accounted exactly once and nobody waits: no lock, no
 * MMIO, no allocation, at most A830FenceQueueStamps stamps read per pass.
 * Job attribution (preemption phase 0, ARCHITECTURE 4.17): a job's service time is its completion minus the later of its stamp
 * and the previous job's completion. Several completions seen in one pass give the first one the whole time and the rest none:
 * the render-server service and the latencies are then upper bounds, but fw, n4 and the external busy time can come out low as
 * well as high (an external job behind the first counts none, and so does the fw of a render-server job behind that one). With
 * the fence interrupt a pass spans at most the interrupt's latency; while polling() the passes span up to a poll period and those
 * figures say little (the phase 0 gate reads only periods without polling, 4.17). For each render-server job the external
 * service time ahead of it is the service of the external jobs still in the ring when it was stamped, without the part the
 * oldest of them had already run by then (fw); unknown when a job in between lost its stamp or more than 63 were ahead (the
 * stamp's depth saturates at 127). takeQueue hands the period
 * (submitted, completed, missed, average and longest latency, completions above 16 ms, deepest ring; render-server service and
 * fw average and maximum, fw above 4 ms, external jobs and their service time, context entries) to the status rows once a second
 * and starts the next one. The service times also go to the processes' rows of the frame ledger (NativeAdrenoFrameLedger.h), as
 * totals since boot. A recovery drops the stamps of what was on the rings (queueRestart): a job that runs again is stamped again, one
 * that was given up is not measured.
 *
 * The CP-side timing (UniXNU-piano, 2026-12-13, A830CpTiming.h): with the timing slots bound (A830FenceConfig::timing) the
 * accountant reads, for every framed seqno it accounts after the fence acquire, the slot seqno & 63 the CP filled (three
 * CP_ALWAYS_ON_COUNTER stamps and the seqno tag) and hands it with the queue meter's stamp and the notice's time to the
 * window machdep.piano_gpu_cp_timing prints. No lock, no MMIO, no allocation here either; a kernel seqno has no slot content
 * of its own and counts as untimed. */

class A830Irq;
struct Adreno830StatusQueue;
enum : uint32_t {A830FenceQueueStamps=64,A830FenceQueueSlowUs=16000,A830FenceQueueFwUs=4000};
static_assert(+A830FenceQueueStamps==+a830cptiming::Slots,"the timing slots and the queue meter's stamps cover the same seqnos");

struct A830FenceConfig {
    const volatile uint32_t *memptrs;   /* the memptrs page of the bring-up's ring (+4: its finished number), read while there is no line */
    A830Irq *irq;                 /* whether fence interrupts come, and the retire kick; may be null */
    uint32_t watchdog_period_ms;  /* 0: 500 */
    const volatile uint32_t *timing=nullptr;   /* the CP-side timing slots (a830cptiming::Slots of SlotBytes bytes, 8-byte
                                                * aligned); null or misaligned: none */
    const NativeAdrenoFenceLine *line=nullptr;   /* the clients' fences over the rings */
    /* Every signal(), interrupt context, and in its place every look while no interrupt comes: the rings may have to go on. */
    void (*signalled)(void *context)=nullptr;
    void *signalled_context=nullptr;
};
/* How one wait went (optional output). */
struct A830WaitStats {
    uint32_t blocks;      /* thread_block calls */
    uint32_t woken;       /* blocks ended by a wakeup (the fence interrupt or a wakeAll) */
    uint32_t slices;      /* blocks ended by their timeout: a poll slice (polling() only) or the deadline */
    bool interrupted;     /* the thread was interrupted (signal, thread_abort_safely) */
    bool late;            /* completed only after a timeout: the interrupt did not wake the waiter */
    uint64_t returned;    /* a830Now() at return */
};
/* The stretch of work a completion ends (mach time): since the GPU last went from empty to busy, until it was seen done. */
struct A830Run {uint64_t since,done;};
/* Record of the looks for a lost interrupt (host tools, status page). */
struct A830WatchdogStats {
    uint64_t ticks,armed;
    uint64_t irq_missed;   /* ticks that found a fence passed with 332 on and no fence interrupt for it */
};

class A830Fence final {
    A830FenceConfig config_{};
    A830Call *watchdog_call_=nullptr;
    char event_=0;               /* the wait channel: thread_wakeup(&event_) */
    uint64_t display_watch_=0;   /* a display waiter owns this event until it returns */
    uint32_t irq_seq_=0;         /* fence interrupts seen (the top half's fence_irq_seq) */
    uint32_t submitted_=0;       /* newest seqno handed to the CP */
    uint32_t retired_=0;         /* mark() at the last retire hook */
    volatile NativeAdrenoAbiFencePage *fence_page_=nullptr;   /* setFencePage */
    const uint32_t *ext_lost_=nullptr,*ext_recovering_=nullptr;
    bool shutdown_=false;
    bool started_=false,lost_=false,watchdog_armed_=false,watchdog_stopped_=false;
    uint32_t irq_seen_=0;        /* mark() as the top half last saw it (signal), or a catch-up that was no interrupt's */
    uint32_t waiters_=0;         /* threads inside wait() or pause(): the watchdog stays armed for them */
    A830WatchdogStats wd_stats_{};
    uint32_t wd_lock_=0;
    /* queue meter (4.13.5) */
    uint64_t q_stamps_[A830FenceQueueStamps]={};   /* mach time (low 40 bits) | source << 40 | depth (7 bits) << 42 | seqno (14 bits)
                                                      << 49 | 1 << 63; 0: none */
    uint32_t q_rows_[A830FenceQueueStamps]={};     /* the process' row in the frame ledger << 24 | seqno (24 bits), stored before the stamp */
    /* The accountant's own (one at a time: q_busy_): each accounted job's start (the later of its stamp and the previous completion),
     * service time, the external service and the stampless completions accounted before it, by seqno % A830FenceQueueStamps. */
    struct QueueJob {uint64_t start,service,ext_before;uint32_t seq,missed_before,source,row;};
    QueueJob q_jobs_[A830FenceQueueStamps]={};
    /* Each accounted job's run, read by ran(). seq 0 while it is written; since 0: not known. */
    struct QueueRun {uint32_t seq;uint64_t since,done;};
    QueueRun q_runs_[A830FenceQueueStamps]={};
    /* The submitter's, under its ring lock: since when the GPU has had work without a pause, 0: not known, after a recovery; and that of
     * each stamped job, stored before its stamp. The jobs pass in any order, so a completion cannot tell. */
    uint64_t q_busy_since_=0,q_since_[A830FenceQueueStamps]={};
    /* The accountant's: the seqnos up to q_newest_ that have not passed, oldest first. */
    enum : uint32_t {QueueOpen=NativeAdrenoFenceLine::Entries};
    uint32_t q_open_[QueueOpen]={},q_open_count_=0,q_newest_=0;
    uint32_t q_over_[A830FenceQueueStamps]={};   /* a pass' own: too large for the stack of the waiter it runs on */
    uint32_t q_seen_=0;          /* everything up to it is accounted; read lock-free */
    uint64_t q_done_at_=0;       /* when q_seen_ was seen completed (absolute time; 0: not known, after start() or a recovery) */
    uint64_t q_ext_total_=0;     /* external service time accounted so far (absolute time) */
    uint32_t q_missed_total_=0;  /* completions accounted without their stamp so far */
    uint32_t q_busy_=0;          /* an accountant is at work */
    uint32_t q_calls_=0;         /* accounting calls so far: the accountant passes again when one came during its pass */
    uint32_t q_polled_call_=0;   /* a call came without the fence interrupt: the next pass that accounts anything marks the period */
    uint32_t q_restart_=0;       /* queueRestart's, applied by the next pass */
    /* the period (relaxed atomics; takeQueue takes them) */
    uint64_t irq_wake_max_=0;    /* IRQ entry to waiter notification (absolute time) */
    uint64_t q_sum_=0;           /* the period: measured completions << 48 | their latency sum (absolute time, 48 bits) */
    uint64_t q_max_=0;           /* the period: longest latency (absolute time) */
    uint32_t q_slow_=0,q_depth_=0,q_submitted_=0,q_missed_=0,q_polled_=0,q_contexts_=0;
    uint64_t q_rs_=0,q_rs_max_=0;   /* render-server jobs measured << 48 | their service sum; the longest service */
    uint64_t q_fw_=0,q_fw_max_=0;   /* of them with the external time ahead known << 48 | its sum; the longest */
    uint64_t q_ext_max_=0;          /* the longest service of an external job */
    uint32_t q_fw_over_=0;          /* that time above A830FenceQueueFwUs */
    uint64_t q_ext_=0;              /* external jobs measured << 48 | their service sum */
    uint64_t q_slow_abs_=0,q_fw_abs_=0;   /* A830FenceQueueSlowUs and A830FenceQueueFwUs as absolute time (start()) */
    /* the CP-side timing's window (A830CpTiming.h): written by the accountant, read and reset from any thread */
    a830cptiming::Window timing_;
    static void watchdogCall(void *param0,void *param1);
    bool polling() const;      /* no fence interrupt can wake a waiter: no A830Irq, 332 not attached, off, or polled */
    void signalDisplayWatch(bool force);
    void noteSeen(uint32_t fence);
    /* The end of one sleep before deadline_abs (> now): the deadline with 332 on, at most A830_FENCE_POLL_SLICE_US while polling(). */
    uint64_t sleepUntil(uint64_t now,uint64_t deadline_abs) const;
    void armWatchdog();
    uint32_t fencePageFlags() const;
    void publishFencePage() const;
    void publishFenceFlags() const;
    void signalled() const {if(config_.signalled)config_.signalled(config_.signalled_context);}
    /* One accounting pass (q_busy_ held): every seqno that passed since the last one, in order. */
    void queuePass(uint64_t now);
    /* The CP-side timing of one accounted seqno (the pass's stamp for it; newest: the pass's last). */
    void cpSample(uint32_t seq,uint64_t now,bool polled,uint64_t stamp,bool newest);
    uint32_t rowFor(uint32_t seq,uint32_t source) const;
    /* The external service time ahead of a render-server job (stamped at stamped with depth), from the jobs accounted before it;
     * false when it cannot be known. */
    bool externalAhead(uint32_t seq,uint32_t depth,uint64_t stamped,uint64_t *ahead) const;
public:
    A830Fence()=default;
    A830Fence(const A830Fence &)=delete;
    A830Fence &operator=(const A830Fence &)=delete;
    /* Stores the memptrs view and allocates the watchdog thread call; registers this as instance(). Once. */
    IOReturn start(const A830FenceConfig &config);
    /* ARCHITECTURE 4.13.3. deadline_abs is mach absolute time (0 or a past deadline: check once). closing (optional) is the
     * caller's connection state: non-zero makes the wait return kIOReturnAborted (wakeAll() wakes the sleepers to see it). */
    IOReturn wait(uint32_t seq,uint64_t deadline_abs,A830WaitStats *stats=nullptr,const volatile uint32_t *closing=nullptr,
                  const volatile uint32_t *recovering=nullptr);
    /* The same with a relative timeout (WaitFence's timeout_ns; 0 = check once, UINT64_MAX = no deadline). */
    IOReturn waitNs(uint32_t seq,uint64_t timeout_ns,A830WaitStats *stats=nullptr,const volatile uint32_t *closing=nullptr,
                  const volatile uint32_t *recovering=nullptr);
    /* One sleep until seq passes, any other fence interrupt or a wakeAll, at most a watchdog period (a poll slice while
     * polling()); no signal ends it. The caller looks again (NativeAdrenoSurfaceWait). */
    void pause(uint32_t seq);
    IOReturn watchDisplay(uint32_t seq,uint64_t timeout_ns,pianodisplay::FenceWake *wake=nullptr);
    /* NativeAdrenoRingWaiter::wait (NativeAdrenoRing.h): cookie = the fence; observed = the completed fence. */
    static IOReturn ringWaiter(void *cookie,uint32_t seq,uint32_t timeout_us,uint32_t *observed);
    /* The primary IRQ publishes its sequence and wakes waiters before accounting for completed jobs. */
    void signal(uint64_t irqAt);
    uint64_t irqWakeMax() const {return __atomic_load_n(&irq_wake_max_,__ATOMIC_RELAXED);}
    /* Wake every sleeper (connection closing, recovery). Any context. */
    void wakeAll();
    /* Global device loss: every wait returns kIOReturnNotResponding from now on; the watchdog stops. */
    void markLost();
    /* After a successful recovery: waits work again and the watchdog may run. */
    void clearLost();
    bool lost() const {return __atomic_load_n(&lost_,__ATOMIC_ACQUIRE);}
    /* The submit path, after the WPTR write that made seq visible to the CP: arms the watchdog. A wait for a seqno beyond the
     * newest one known does the same, so the watchdog runs whenever anybody waits for work. */
    void submitted(uint32_t seq);
    /* The newest fence with everything up to it over. */
    uint32_t completed() const
    {
        if(config_.line)return config_.line->lowWater();
        return config_.memptrs?__atomic_load_n(&config_.memptrs[1],__ATOMIC_ACQUIRE):0;
    }
    /* The newest fence that is over, whatever is unfinished before it. */
    uint32_t newestCompleted() const {return config_.line?config_.line->newestPassed():completed();}
    bool passed(uint32_t seq) const {return config_.line?config_.line->passed(seq):static_cast<int32_t>(completed()-seq)>=0;}
    /* Moves with every fence that passes. */
    uint32_t mark() const {return config_.line?config_.line->passedCount():completed();}
#ifdef ADRENO830_HOST_TEST
    void *displayWatchEvent() {return &display_watch_;}
#endif
    uint32_t lastSubmitted() const {return __atomic_load_n(&submitted_,__ATOMIC_ACQUIRE);}
    bool inFlight() const {return any() && static_cast<int32_t>(lastSubmitted()-completed())>0;}
    bool any() const {return lastSubmitted()!=0;}
    /* Retirement bookkeeping of retireWork: a completion not yet handed to the retire hook (no submitted() needed). */
    bool retirePending() const {return started_ && __atomic_load_n(&retired_,__ATOMIC_ACQUIRE)!=mark();}
    void noteRetired(uint32_t mark) {__atomic_store_n(&retired_,mark,__ATOMIC_RELEASE);}
    uint32_t irqSeq() const {return __atomic_load_n(&irq_seq_,__ATOMIC_RELAXED);}
    /* One watchdog look (the thread call body; host tests call it directly). */
    void watchdogTick();
    /* Stop the watchdog for good (shutdown, slumber entry); startWatchdog() resumes it (slumber exit). */
    void stopWatchdog();
    void shutdownWatchdog();
    void startWatchdog();
    A830WatchdogStats watchdogStats() const;
    /* Queue meter (4.13.5). ringStamp: NativeAdrenoRingWaiter::stamp (cookie = the fence), under the ring lock right before
     * the barrier and WPTR write of seq: queueSubmitted(seq, now, flags) (NativeAdrenoRingSource* | NativeAdrenoRingStampContext).
     * queueCompleted: accounts the seqnos completed since the last call, any context, never waiting (polled: they were seen
     * without the fence interrupt: the period's latencies and render-server service are upper bounds, its fw and n4 may be low);
     * a call that finds another accountant at work returns at once and that accountant covers it with a fresh clock. queueRestart:
     * the GPU stopped, and what is on the rings now is not measured. takeQueue: the period since the last take into
     * *out, then a new period (the DCVS thread, once a second); while polling() it first accounts what completed. */
    static void ringStamp(void *cookie,uint32_t seq,uint32_t flags);
    void queueSubmitted(uint32_t seq,uint64_t now,uint32_t flags=0);
    void queueCompleted(uint64_t now,bool polled);
    void queueRestart();
    void takeQueue(Adreno830StatusQueue *out);
    void takeQueueAt(Adreno830StatusQueue *out,uint64_t now);
    /* The run seq ended, once it completed: accounts it when nobody has yet. False when it is not known (skipped, too old). Any
     * thread, no lock. */
    bool ran(uint32_t seq,A830Run *run);
    uint32_t queueSeen() const {return __atomic_load_n(&q_seen_,__ATOMIC_ACQUIRE);}
    /* The CP-side timing (A830CpTiming.h): the window's report (scratch: a830cptiming::WindowSamples words of the caller's) and
     * the window's reset. Any thread, no lock; all zero before start() or without slots. */
    a830cptiming::Report cpTimingReport(uint32_t *scratch) {return timing_.Make(scratch);}
    void cpTimingReset() {timing_.Reset();}
#ifdef ADRENO830_MACOS
    uint64_t dispatchPublishedUs(uint32_t seq,uint64_t fallback_us) const;
    void dispatchTiming(uint32_t seq,uint32_t &service_us,uint32_t &framing_us,uint32_t *queue_us) const;
#endif
    void *event() {return &event_;}
    /* The page the clients map read-only (NativeAdrenoABI.h): the completed fences and why they may not decide. The two words are the
     * publish shell's gate (NativeAdrenoRecoveryGate); it calls syncFencePage() after it changes either. */
    void setFencePage(volatile NativeAdrenoAbiFencePage *page,const uint32_t *ext_lost=nullptr,
                      const uint32_t *ext_recovering=nullptr);
    void syncFencePage() const;
    /* The GPU was reset: fences up to `issued` may have been discarded. The recovery owner, with submissions still halted. */
    void noteFenceReset(uint32_t issued) const;
    /* The device's fence (set by start(); null before): for the publish shell, the submit path and recovery. */
    static A830Fence *instance();
};
#ifdef ADRENO830_HOST_TEST
/* Host tests only: called inside every accounting pass right after it read the completed fence, the accountant's q_busy_ held (a
 * completion and its interrupt on another CPU in the middle of a pass: tests/test_a830fence.cpp). */
extern void (*a830FencePassHook)(A830Fence *fence);
#endif
#endif
