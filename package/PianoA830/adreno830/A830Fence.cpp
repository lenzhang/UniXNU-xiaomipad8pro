/* SPDX-License-Identifier: MIT */
#include "A830Fence.h"
#include "A830FrameTrace.h"
#include "A830Irq.h"
#include "A830Regs.h"
#include "Adreno830Status.h"
#include "NativeAdrenoFrameLedger.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoFenceSeq.h"
#include "../../include/PianoDisplayProducer.h"

namespace {
A830Fence *gInstance;
constexpr uint32_t kWatchdogPeriodMs=500;   /* ARCHITECTURE 4.13.4 */
constexpr uint64_t kDisplayWatchFired=UINT64_C(1)<<32;
/* Queue meter stamps (4.13.5): the low 40 bits of mach time (about 15 h at 19.2 MHz: differences stay exact across the
 * wrap), whose work it is (NativeAdrenoRingSource*, 2 bits), the depth it saw (7 bits, saturating: only depths below
 * A830FenceQueueStamps are ever looked back at), the seqno's low 14 bits (a slot holds seqno - 64 k otherwise) and the valid
 * bit. */
constexpr unsigned kStampTimeBits=40,kStampSourceShift=40,kStampDepthShift=42,kStampTagShift=49;
constexpr uint64_t kStampTimeMask=(uint64_t(1)<<kStampTimeBits)-1,kStampValid=uint64_t(1)<<63,kStampTagMask=0x3fff;
constexpr uint32_t kStampDepthMax=127,kJobUnknown=NativeAdrenoRingSourceMask+1;   /* a job accounted without its stamp */
static_assert((A830FenceQueueStamps&(A830FenceQueueStamps-1))==0 && A830FenceQueueStamps<=kStampDepthMax,
              "stamp slots are a power of two and the depths that matter fit the stamp");
constexpr uint64_t stampOf(uint32_t seq,uint64_t now,uint32_t flags,uint32_t depth)
{
    return (now&kStampTimeMask)|uint64_t(flags&NativeAdrenoRingSourceMask)<<kStampSourceShift|
           uint64_t(depth<kStampDepthMax?depth:kStampDepthMax)<<kStampDepthShift|uint64_t(seq&kStampTagMask)<<kStampTagShift|kStampValid;
}
constexpr bool stampFor(uint64_t stamp,uint32_t seq) {return (stamp&kStampValid) && ((stamp>>kStampTagShift)&kStampTagMask)==(seq&kStampTagMask);}
constexpr uint32_t sourceOf(uint64_t stamp) {return uint32_t(stamp>>kStampSourceShift)&NativeAdrenoRingSourceMask;}
constexpr uint32_t depthOf(uint64_t stamp) {return uint32_t(stamp>>kStampDepthShift)&kStampDepthMax;}
/* The period sum: measured completions in the top 16 bits, the latencies (absolute time) in the low 48. One latency is held
 * below 2^31 (beyond the 9999 ms the row shows at any counter rate), so 65535 of them cannot carry into the count. */
constexpr unsigned kSumBits=48;
constexpr uint64_t kSumMask=(uint64_t(1)<<kSumBits)-1,kLatencyMax=(uint64_t(1)<<31)-1;
template<typename T> void atomicMax(T *word,T value)
{
    T seen=__atomic_load_n(word,__ATOMIC_RELAXED);
    while(value>seen && !__atomic_compare_exchange_n(word,&seen,value,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
}
}

#ifdef ADRENO830_HOST_TEST
void (*a830FencePassHook)(A830Fence *);
#endif

A830Fence *A830Fence::instance() {return __atomic_load_n(&gInstance,__ATOMIC_ACQUIRE);}

uint32_t A830Fence::fencePageFlags() const
{
    const uint32_t *extLost=__atomic_load_n(&ext_lost_,__ATOMIC_ACQUIRE);
    const uint32_t *extRec=__atomic_load_n(&ext_recovering_,__ATOMIC_ACQUIRE);
    const bool isLost=lost() || (extLost && __atomic_load_n(extLost,__ATOMIC_ACQUIRE)!=0);
    const bool isRec=extRec && __atomic_load_n(extRec,__ATOMIC_ACQUIRE)!=0;
    return (isLost?NativeAdrenoFenceFlagLost:0u)|
           (polling() || (config_.line && config_.line->stretched())?NativeAdrenoFenceFlagPolling:0u)|
           (isRec?NativeAdrenoFenceFlagRecovering:0u);
}

void A830Fence::publishFenceFlags() const
{
    volatile NativeAdrenoAbiFencePage *page=__atomic_load_n(&fence_page_,__ATOMIC_ACQUIRE);
    if(!page)return;
    uint32_t f=fencePageFlags();
    for(unsigned i=0;i<8u;++i) {
        __atomic_store_n(&page->flags,f,__ATOMIC_SEQ_CST);
        const uint32_t cur=fencePageFlags();
        if(cur==f)return;
        f=cur;
    }
}

void A830Fence::publishFencePage() const
{
    volatile NativeAdrenoAbiFencePage *page=__atomic_load_n(&fence_page_,__ATOMIC_ACQUIRE);
    if(!page)return;
    /* Zero is no fence (NativeAdrenoFenceSeq.h): it never replaces one from before the wrap. While a job is unfinished since too long ago
     * the flag keeps readers off, and the words follow whatever the distance: 32 bits would call a step of half the range one back. */
    const bool far=config_.line && config_.line->stretched();
    const auto advance=[far](volatile uint32_t *word,uint32_t seq) {
        uint32_t cur=__atomic_load_n(word,__ATOMIC_RELAXED);
        while(seq && (!cur || far || static_cast<int32_t>(seq-cur)>0) &&
              !__atomic_compare_exchange_n(word,&cur,seq,true,__ATOMIC_RELEASE,__ATOMIC_RELAXED)) {}
    };
    /* newest first: a reader that finds a fence behind retired never asks it. */
    advance(&page->newest,newestCompleted());
    advance(&page->retired,completed());
    publishFenceFlags();
}

void A830Fence::syncFencePage() const
{
    publishFencePage();
}

void A830Fence::noteFenceReset(uint32_t issued) const
{
    if(volatile NativeAdrenoAbiFencePage *page=__atomic_load_n(&fence_page_,__ATOMIC_ACQUIRE))
        __atomic_store_n(&page->reset,issued,__ATOMIC_SEQ_CST);
}

void A830Fence::setFencePage(volatile NativeAdrenoAbiFencePage *page,const uint32_t *ext_lost,
                             const uint32_t *ext_recovering)
{
    __atomic_store_n(&ext_lost_,ext_lost,__ATOMIC_RELEASE);
    __atomic_store_n(&ext_recovering_,ext_recovering,__ATOMIC_RELEASE);
    if(page) {
        const uint32_t flags=fencePageFlags();
        __atomic_store_n(&page->version,NativeAdrenoFencePageVersion,__ATOMIC_RELAXED);
        __atomic_store_n(&page->newest,newestCompleted(),__ATOMIC_RELAXED);
        __atomic_store_n(&page->retired,completed(),__ATOMIC_RELAXED);
        __atomic_store_n(&page->flags,flags,__ATOMIC_RELAXED);
        __atomic_store_n(&page->magic,NativeAdrenoFencePageMagic,__ATOMIC_RELEASE);
    }
    __atomic_store_n(&fence_page_,page,__ATOMIC_RELEASE);
    publishFenceFlags();
}

IOReturn A830Fence::start(const A830FenceConfig &config)
{
    if(started_)return kIOReturnBusy;
    if(!config.memptrs && !config.line)return kIOReturnBadArgument;
    config_=config;
    /* UniXNU-piano (2026-12-13): the CP-side timing's slots must hold the 64-bit stamps aligned; the counter against this boot's mach time. */
    if(config_.timing && (reinterpret_cast<uintptr_t>(config_.timing)&7))config_.timing=nullptr;
    timing_.Start(a830NsToAbs(1000000000ull));
    if(!config_.watchdog_period_ms)config_.watchdog_period_ms=kWatchdogPeriodMs;
    watchdog_call_=a830CallAllocate(watchdogCall,this);
    if(!watchdog_call_)return kIOReturnNoMemory;
    /* The meter accounts only seqnos completed from here on. */
    q_slow_abs_=a830NsToAbs(uint64_t(A830FenceQueueSlowUs)*1000);
    q_fw_abs_=a830NsToAbs(uint64_t(A830FenceQueueFwUs)*1000);
    q_done_at_=0;
    __atomic_store_n(&q_restart_,0u,__ATOMIC_RELAXED);
    q_open_count_=0;q_newest_=completed();
    __atomic_store_n(&q_seen_,q_newest_,__ATOMIC_RELEASE);
    /* Nothing completed before start() is this fence's to retire or to miss an interrupt for. */
    __atomic_store_n(&irq_seen_,mark(),__ATOMIC_RELEASE);
    noteRetired(mark());
    started_=true;
    __atomic_store_n(&gInstance,this,__ATOMIC_RELEASE);
    return kIOReturnSuccess;
}

/* While the waits poll (332 never attached, turned off by the storm guard, or fallBack()) no interrupt can wake a waiter: the
 * poll slice keeps a wait within a millisecond (the annibale M8 run). With 332 on a wait has no slice at all (W-025, 2026-12-23:
 * every wait of a healthy line used to wake each millisecond before the interrupt came): the interrupt, wakeAll() (closing,
 * recovery, loss, the storm guard turning 332 off) and the caller's deadline end it, and a lost interrupt is the watchdog's
 * (watchdogTick: the fence moved without one, it wakes every waiter). Linux msm waits on the dma_fence with the caller's
 * timeout alone (msm_wait_fence); its hangcheck timer is the one that retires a completion whose interrupt went missing. */
bool A830Fence::polling() const
{
    const A830Irq *irq=config_.irq;
    return !irq || !irq->attached() || irq->off() || irq->polled();
}

uint64_t A830Fence::sleepUntil(uint64_t now,uint64_t deadline_abs) const
{
    if(!polling())return deadline_abs;
    const uint64_t slice=a830NsToAbs(uint64_t(A830_FENCE_POLL_SLICE_US)*1000);
    return deadline_abs-now>slice?now+slice:deadline_abs;
}

/* ARCHITECTURE 4.13.3. assert_wait before the second look at the fence, so a wakeup between the look and thread_block is not
 * lost. No lock and no MMIO anywhere on this path. The counters (Adreno830Status.h): a wait a wakeup ended goes to event_wakes,
 * a wait only its poll slices advanced to slice_wakes (the fence-timer fires; 0 with 332 on), every wait to wait_max_us. */
IOReturn A830Fence::wait(uint32_t seq,uint64_t deadline_abs,A830WaitStats *stats,const volatile uint32_t *closing,
                            const volatile uint32_t *recovering)
{
    A830WaitStats local{};
    A830WaitStats &s=stats?*stats:local;
    s={};
    if(!started_)return kIOReturnNotReady;
    /* (The publish shell counts WaitFence calls and their timeouts in the status block; only late wakeups are counted here.)
     * A seqno somebody waits for has been handed to the CP: the watchdog learns about it here even when the submit path does
     * not report it with submitted(). */
    const auto retry=[&] {return recovering && __atomic_load_n(recovering,__ATOMIC_ACQUIRE);};
    __atomic_add_fetch(&waiters_,1u,__ATOMIC_ACQ_REL);   /* before submitted(): the watchdog it arms sees this waiter */
    if(!retry() && !passed(seq) && (!any() || static_cast<int32_t>(seq-lastSubmitted())>0))submitted(seq);
    const uint64_t began=a830Now();
    bool after_slice=false;
    IOReturn result;
    for(;;) {
        if(retry()) {result=lost()?kA830NotResponding:kIOReturnTimeout;break;}
        const bool polled=polling();
        if(polled)signalled();   /* no interrupt does */
        if(passed(seq)) {
            if(polled)__atomic_store_n(&native_adreno_fence_notice_us,a830AbsToNs(a830Now())/1000,__ATOMIC_RELAXED);
            result=kIOReturnSuccess;
            if(after_slice) {s.late=true;adreno830_status_add64(&adreno830_status.late_wakeups,1);}
            break;
        }
        if(lost()) {result=kA830NotResponding;break;}
        if(closing && __atomic_load_n(closing,__ATOMIC_ACQUIRE)) {result=kA830Aborted;break;}
        const uint64_t now=a830Now();
        if(now>=deadline_abs) {result=kIOReturnTimeout;break;}
        /* polling() is looked at per sleep: the storm guard turning 332 off wakes every waiter into the poll slice. */
        int wait=a830AssertWait(&event_,sleepUntil(now,deadline_abs));
        if(retry() || passed(seq) || lost() || (closing && __atomic_load_n(closing,__ATOMIC_ACQUIRE))) {
            if(wait==A830WaitWaiting)a830ClearWait();
            continue;
        }
        if(wait==A830WaitWaiting) {
            ++s.blocks;
            wait=a830Block();
        }
        after_slice=false;
        if(wait==A830WaitAwakened) {++s.woken;continue;}
        if(wait==A830WaitTimedOut) {++s.slices;after_slice=true;continue;}   /* a poll slice, or the deadline */
        /* Interrupted (a signal, thread_abort_safely) or restarted: "not yet" unless it is done (never kIOReturnAborted:
         * Turnip would declare the device lost). */
        s.interrupted=wait==A830WaitInterrupted;
        result=lost()?kA830NotResponding:!retry() && passed(seq)?kIOReturnSuccess:kIOReturnTimeout;
        break;
    }
    __atomic_sub_fetch(&waiters_,1u,__ATOMIC_ACQ_REL);
    /* With 332 off (storm guard) nothing kicks retirement: the waiter that saw the fence pass does. */
    if(result==kIOReturnSuccess && config_.irq && config_.irq->off() && retirePending())config_.irq->kickRetire();
    s.returned=a830Now();
    /* The wait a wakeup ended vs the wait only its poll slices (or its deadline) advanced, and the longest wait. */
    if(s.woken)__atomic_fetch_add(&adreno830_gap_event_wakes,1u,__ATOMIC_RELAXED);
    else if(s.slices)__atomic_fetch_add(&adreno830_gap_slice_wakes,1u,__ATOMIC_RELAXED);
    {
        const uint64_t waited_us=a830AbsToNs(s.returned-began)/1000;
        uint64_t seen=__atomic_load_n(&adreno830_gap_wait_max_us,__ATOMIC_RELAXED);
        while(waited_us>seen &&
              !__atomic_compare_exchange_n(&adreno830_gap_wait_max_us,&seen,waited_us,true,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
    }
    /* A waiter that saw its fence pass before the interrupt's top half measures those completions itself (while polling, the
     * only ones measured before the DCVS thread's take). */
    if(result==kIOReturnSuccess) {
        publishFencePage();
        queueCompleted(s.returned,polling());
    } else if(polling()) {
        publishFenceFlags();
    }
    return result;
}

IOReturn A830Fence::waitNs(uint32_t seq,uint64_t timeout_ns,A830WaitStats *stats,const volatile uint32_t *closing,
                            const volatile uint32_t *recovering)
{
    return wait(seq,timeout_ns?a830DeadlineAfterNs(timeout_ns):0,stats,closing,recovering);
}

/* The caller's patience (NativeAdrenoSurfaceWait: a stall report after 5 s) needs the sleep bounded, by the watchdog's period with
 * 332 on (a job that runs longer than that wakes it once a period), by the poll slice while polling(). */
void A830Fence::pause(uint32_t seq)
{
    if(!started_) {a830SleepUs(1000);return;}
    __atomic_add_fetch(&waiters_,1u,__ATOMIC_ACQ_REL);
    if(!passed(seq) && (!any() || static_cast<int32_t>(seq-lastSubmitted())>0))submitted(seq);   /* the watchdog, as in wait() */
    const uint64_t now=a830Now();
    const uint64_t bound=now+a830NsToAbs(uint64_t(config_.watchdog_period_ms)*1000000);
    if(a830AssertWait(&event_,sleepUntil(now,bound),false)==A830WaitWaiting) {
        if(passed(seq) || lost())a830ClearWait();
        else a830Block();
    }
    __atomic_sub_fetch(&waiters_,1u,__ATOMIC_ACQ_REL);
}

/* The display uses its captured fence. The
 * event stays with the fence object, so an IRQ needs no display callback or
 * reference. A second worker uses its own ordinary polling path. */
IOReturn A830Fence::watchDisplay(uint32_t seq,uint64_t timeout_ns,pianodisplay::FenceWake *wake)
{
    using pianodisplay::FenceWake;
    if(wake)*wake=FenceWake::Ready;
    if(!started_ || !seq || !timeout_ns || polling())return kIOReturnUnsupported;
    if(lost())return kA830NotResponding;
    if(passed(seq))return kIOReturnSuccess;
    uint64_t idle=0;
    if(!__atomic_compare_exchange_n(&display_watch_,&idle,seq,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))
        return kIOReturnBusy;

    const uint64_t deadline=a830DeadlineAfterNs(timeout_ns);
    const auto finished=[&] {
        return passed(seq) || lost() || polling() ||
               (__atomic_load_n(&display_watch_,__ATOMIC_ACQUIRE)&kDisplayWatchFired);
    };
    int wait=A830WaitWaiting;
    while(!finished()) {
        if(a830Now()>=deadline) {wait=A830WaitTimedOut;break;}
        wait=a830AssertWait(&display_watch_,deadline);
        if(wait==A830WaitWaiting) {
            /* Check again after arming. An IRQ for the previous watch can
             * still wake this event after the new waiter takes ownership. */
            if(finished()) {
                a830ClearWait();
                break;
            }
            wait=a830Block();
        }
        if(wait!=A830WaitAwakened)break;
    }
    const uint64_t armed=__atomic_exchange_n(&display_watch_,0,__ATOMIC_ACQ_REL);
    if(lost())return kA830NotResponding;
    if(passed(seq)) {
        if(wake) {
            if(wait==A830WaitTimedOut)*wake=FenceWake::Slice;
            else if(wait==A830WaitAwakened && (armed&kDisplayWatchFired))*wake=FenceWake::Event;
        }
        return kIOReturnSuccess;
    }
    return wait==A830WaitTimedOut?kIOReturnTimeout:kIOReturnUnsupported;
}

void A830Fence::signalDisplayWatch(bool force)
{
    uint64_t armed=__atomic_load_n(&display_watch_,__ATOMIC_ACQUIRE);
    if(!armed || (armed&kDisplayWatchFired) || (!force && !passed(uint32_t(armed))))return;
    if(__atomic_compare_exchange_n(&display_watch_,&armed,armed|kDisplayWatchFired,false,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))
        a830Wakeup(&display_watch_);
}

IOReturn A830Fence::ringWaiter(void *cookie,uint32_t seq,uint32_t timeout_us,uint32_t *observed)
{
    A830Fence *fence=static_cast<A830Fence *>(cookie);
    if(!fence)return kIOReturnBadArgument;
    const IOReturn result=fence->waitNs(seq,uint64_t(timeout_us)*1000);
    if(observed)*observed=fence->completed();
    return result;
}

void A830Fence::signal(uint64_t irqAt)
{
    const uint64_t observedAt=a830Now();
    __atomic_fetch_add(&irq_seq_,1u,__ATOMIC_RELAXED);
    __atomic_store_n(&native_adreno_fence_notice_us,a830AbsToNs(observedAt)/1000,__ATOMIC_RELAXED);   /* before any waiter wakes */
    signalled();
    noteSeen(mark());   /* the lost-interrupt detector's mark: a completion past it came without its interrupt */
    publishFencePage();
    signalDisplayWatch(false);
    a830Wakeup(&event_);
    const uint64_t wokeAt=a830Now();
    atomicMax(&irq_wake_max_,wokeAt-irqAt);
    // Account before the retire worker can recycle the timing and ownership records.
    queueCompleted(observedAt,false);
}

/* irq_seen_ only moves forward (seqnos wrap at 32 bits): the top half and the watchdog's catch-up may race. */
void A830Fence::noteSeen(uint32_t fence)
{
    uint32_t seen=__atomic_load_n(&irq_seen_,__ATOMIC_RELAXED);
    while(static_cast<int32_t>(fence-seen)>0 &&
          !__atomic_compare_exchange_n(&irq_seen_,&seen,fence,true,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) {}
}

void A830Fence::wakeAll()
{
    a830Wakeup(&event_);
    signalDisplayWatch(true);
}

void A830Fence::markLost()
{
    __atomic_store_n(&lost_,true,__ATOMIC_RELEASE);
    publishFenceFlags();
    stopWatchdog();
    wakeAll();
}

void A830Fence::clearLost()
{
    noteSeen(mark());   /* what the recovery gave up passed without an interrupt; it is no lost one */
    __atomic_store_n(&lost_,false,__ATOMIC_RELEASE);
    publishFenceFlags();
    startWatchdog();
}

void A830Fence::submitted(uint32_t seq)
{
    if(!seq)return;
    /* Seqnos only grow (one ring); a stale caller never moves it back. */
    uint32_t old=__atomic_load_n(&submitted_,__ATOMIC_RELAXED);
    while((!old || static_cast<int32_t>(seq-old)>0) &&
          !__atomic_compare_exchange_n(&submitted_,&old,seq,true,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) {}
    armWatchdog();
}

/* ---- the lost interrupt (ARCHITECTURE 4.13.4) ---- */

void A830Fence::armWatchdog()
{
    if(!started_ || lost() || __atomic_load_n(&watchdog_stopped_,__ATOMIC_ACQUIRE))return;
    if(__atomic_load_n(&watchdog_armed_,__ATOMIC_ACQUIRE))return;
    while(__atomic_exchange_n(&wd_lock_,1u,__ATOMIC_ACQUIRE)) {}
    if(shutdown_ || __atomic_exchange_n(&watchdog_armed_,true,__ATOMIC_ACQ_REL)) {
        __atomic_store_n(&wd_lock_,0u,__ATOMIC_RELEASE);
        return;
    }
    ++wd_stats_.armed;
    a830CallEnterDelayed(watchdog_call_,a830DeadlineAfterNs(uint64_t(config_.watchdog_period_ms)*1000000));
    __atomic_store_n(&wd_lock_,0u,__ATOMIC_RELEASE);
}

void A830Fence::watchdogCall(void *param0,void *) {static_cast<A830Fence *>(param0)->watchdogTick();}

void A830Fence::watchdogTick()
{
    if(!started_)return;
    while(__atomic_exchange_n(&wd_lock_,1u,__ATOMIC_ACQUIRE)) {}
    ++wd_stats_.ticks;
    /* The one stall detector of the fence interrupt (W-025, review P1-1): the hardware's completed fence is past the one the top
     * half last saw (signal) while 332 is on: that completion's interrupt went missing, whatever other fence interrupts came in
     * the period (an earlier job's must not hide the newest one's). Every waiter is woken and retirement kicked, and A830Irq
     * reports it (counted, logged); the mark then catches up so one loss counts once. Linux's hangcheck retires on every tick
     * ("workaround for missing irq", msm_gpu.c:756). An interrupt still on its way to the top half counts too; its wakeup is
     * harmless. While polling no interrupt can come: the mark follows the fence and nothing counts. */
    const uint32_t irq_mark=mark();
    const bool missed=!polling() && static_cast<int32_t>(irq_mark-__atomic_load_n(&irq_seen_,__ATOMIC_ACQUIRE))>0;
    noteSeen(irq_mark);
    if(missed)++wd_stats_.irq_missed;
    const uint64_t missed_total=wd_stats_.irq_missed;
    /* While work is in flight, a waiter sleeps or a completion waits for retirement: keep looking. */
    const bool rearm=!shutdown_ && !lost() && !__atomic_load_n(&watchdog_stopped_,__ATOMIC_ACQUIRE) &&
        (inFlight() || __atomic_load_n(&waiters_,__ATOMIC_ACQUIRE) || retirePending());
    const bool retire=!missed && config_.irq && retirePending();
    if(!rearm)__atomic_store_n(&watchdog_armed_,false,__ATOMIC_RELEASE);
    if(rearm)a830CallEnterDelayed(watchdog_call_,a830DeadlineAfterNs(uint64_t(config_.watchdog_period_ms)*1000000));
    __atomic_store_n(&wd_lock_,0u,__ATOMIC_RELEASE);
    if(missed)__atomic_store_n(&native_adreno_fence_notice_us,a830AbsToNs(a830Now())/1000,__ATOMIC_RELAXED);
    if(missed || polling())signalled();   /* that interrupt was the rings', too */
    if(missed) {
        wakeAll();
        __atomic_fetch_add(&adreno830_gap_irq_missed,1u,__ATOMIC_RELAXED);
        if(config_.irq)config_.irq->fenceMissed(completed(),missed_total,retirePending());
        queueCompleted(a830Now(),true);
    }
    if(retire)config_.irq->kickRetire();   /* as Linux's hangcheck: a completion not yet retired is retired from the tick */
    if(rearm)return;
    /* Disarmed with work submitted after the decision: look again. */
    if(inFlight())armWatchdog();
}

// Serialize cancellation with both producers of the delayed call. A callback
// already dequeued observes shutdown_ under the same lock and cannot rearm.
void A830Fence::shutdownWatchdog()
{
    while(__atomic_exchange_n(&wd_lock_,1u,__ATOMIC_ACQUIRE)) {}
    shutdown_=true;
    a830CallCancel(watchdog_call_);
    __atomic_store_n(&watchdog_armed_,false,__ATOMIC_RELEASE);
    __atomic_store_n(&wd_lock_,0u,__ATOMIC_RELEASE);
}

void A830Fence::stopWatchdog()
{
    __atomic_store_n(&watchdog_stopped_,true,__ATOMIC_RELEASE);
    if(watchdog_call_ && a830CallCancel(watchdog_call_))__atomic_store_n(&watchdog_armed_,false,__ATOMIC_RELEASE);
}

void A830Fence::startWatchdog()
{
    __atomic_store_n(&watchdog_stopped_,false,__ATOMIC_RELEASE);
    if(inFlight())armWatchdog();
}

A830WatchdogStats A830Fence::watchdogStats() const
{
    A830Fence *self=const_cast<A830Fence *>(this);
    while(__atomic_exchange_n(&self->wd_lock_,1u,__ATOMIC_ACQUIRE)) {}
    const A830WatchdogStats stats=wd_stats_;
    __atomic_store_n(&self->wd_lock_,0u,__ATOMIC_RELEASE);
    return stats;
}

/* ---- queue meter (ARCHITECTURE 4.13.5) ---- */

void A830Fence::ringStamp(void *cookie,uint32_t seq,uint32_t flags)
{
    if(A830Fence *fence=static_cast<A830Fence *>(cookie))fence->queueSubmitted(seq,a830Now(),flags);
    A830_TRACE(kPianoTraceGpuSubmit,seq,a830TracePid(),flags);
}

/* The frame ledger's row of an accounted job; NativeAdrenoFrameRows: a later job already has its place. */
uint32_t A830Fence::rowFor(uint32_t seq,uint32_t source) const
{
    if(source==NativeAdrenoRingSourceKernel)return NativeAdrenoFrameDriver;
    const uint32_t row=__atomic_load_n(&q_rows_[seq&(A830FenceQueueStamps-1)],__ATOMIC_RELAXED);
    return (row&0xffffff)==(seq&0xffffff)?row>>24:uint32_t(NativeAdrenoFrameRows);
}
void A830Fence::queueSubmitted(uint32_t seq,uint64_t now,uint32_t flags)
{
    /* The jobs this one waits behind, itself included (seq is not visible to the CP yet: at least 1). The stamp keeps the depth: the
     * jobs from seq - depth + 1 on were still in the ring when this one was handed over. */
    const uint32_t done=completed();
    const uint32_t depth=int32_t(seq-done)>0?NativeAdrenoFenceDistance(done,seq):1u;
    __atomic_store_n(&q_rows_[seq&(A830FenceQueueStamps-1)],(flags&NativeAdrenoRingRowMask)>>NativeAdrenoRingRowShift<<24|(seq&0xffffff),
        __ATOMIC_RELAXED);
    if(depth==1)q_busy_since_=now;   /* it found the GPU without work */
    /* No stamp while its run changes: a completion that reads both sees that it was too late. */
    __atomic_store_n(&q_stamps_[seq&(A830FenceQueueStamps-1)],uint64_t(0),__ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&q_since_[seq&(A830FenceQueueStamps-1)],q_busy_since_,__ATOMIC_RELAXED);
    __atomic_store_n(&q_stamps_[seq&(A830FenceQueueStamps-1)],stampOf(seq,now,flags,depth),__ATOMIC_RELEASE);
    atomicMax(&q_depth_,depth);
    __atomic_fetch_add(&q_submitted_,1u,__ATOMIC_RELAXED);
    if(flags&NativeAdrenoRingStampContext)__atomic_fetch_add(&q_contexts_,1u,__ATOMIC_RELAXED);
}

void A830Fence::queueCompleted(uint64_t now,bool polled)
{
    if(!started_)return;
    if(polled)__atomic_store_n(&q_polled_call_,1u,__ATOMIC_RELAXED);
    /* One accountant at a time (the attribution takes the jobs in order), and nobody waits for it: a caller counts its call, then
     * either becomes the accountant or returns. The accountant reads the count before its pass and again after it let go: a call
     * in between (a completion it may not have seen) gets another pass, with a fresh clock (that completion may be younger than
     * the accountant's time). */
    __atomic_add_fetch(&q_calls_,1u,__ATOMIC_SEQ_CST);
    for(;;) {
        if(__atomic_exchange_n(&q_busy_,1u,__ATOMIC_SEQ_CST))return;
        const uint32_t calls=__atomic_load_n(&q_calls_,__ATOMIC_SEQ_CST);
        queuePass(now);
        __atomic_store_n(&q_busy_,0u,__ATOMIC_SEQ_CST);
        if(__atomic_load_n(&q_calls_,__ATOMIC_SEQ_CST)==calls)return;
        now=a830Now();
    }
}

void A830Fence::queuePass(uint64_t now)
{
    const bool polled=__atomic_exchange_n(&q_polled_call_,0u,__ATOMIC_RELAXED)!=0;
    if(__atomic_exchange_n(&q_restart_,0u,__ATOMIC_ACQUIRE))q_done_at_=0;
    /* What passed of the seqnos that were open and of those given since: over[] in their order, at most as many as can have a stamp. The
     * ones older than that count, as completions whose stamp is gone. */
    const uint32_t newest=config_.line?config_.line->lastSubmitted():completed();
    auto &over=q_over_;
    uint32_t count=0,kept=0,passes=0;
    const auto sort=[&](uint32_t seq) {
        if(!passed(seq) && kept<QueueOpen) {q_open_[kept++]=seq;return;}
        over[passes++%A830FenceQueueStamps]=seq;
    };
    for(uint32_t i=0,open=q_open_count_;i<open;++i)sort(q_open_[i]);
    for(uint32_t seq=q_newest_;static_cast<int32_t>(newest-seq)>0;) {seq=NativeAdrenoNextFence(seq);sort(seq);}
#ifdef ADRENO830_HOST_TEST
    if(a830FencePassHook)a830FencePassHook(this);
#endif
    q_open_count_=kept;
    if(static_cast<int32_t>(newest-q_newest_)>0)q_newest_=newest;
    uint32_t seen=q_newest_;
    if(kept && !(seen=q_open_[0]-1))--seen;            /* 0 is no fence */
    if(!passes) {__atomic_store_n(&q_seen_,seen,__ATOMIC_RELEASE);return;}
    /* Single production writer of status.retired: hardware fence progress, not successful wait/query calls. The queue
     * accountant owns each completion once across IRQ/wait/DCVS callers. */
    adreno830_status_add64(&adreno830_status.retired,passes);
    count=passes<A830FenceQueueStamps?passes:uint32_t(A830FenceQueueStamps);
    uint32_t missed=passes-count;
    const uint32_t first=passes-count;
    q_missed_total_+=missed;
    NativeAdrenoFrameLedger::Pass frames(native_adreno_frame_ledger);
    /* This pass's completion time, never before the previous pass's (a caller's clock may have been read before it). */
    const uint64_t at=now<q_done_at_?q_done_at_:now;
    uint64_t measured=0,sum=0,longest=0,rs=0,rsSum=0,rsLongest=0,fw=0,fwSum=0,fwLongest=0,ext=0,extSum=0,extLongest=0;
    uint32_t slow=0,fwOver=0;
    for(uint32_t i=0,before=0;i<count;++i) {
        const uint32_t seq=over[(first+i)%A830FenceQueueStamps];
        /* The rings finish on their own: the frame timeline has one entry for each run of numbers, (before, seq]. */
        if(!i || seq!=NativeAdrenoNextFence(over[(first+i-1)%A830FenceQueueStamps]))before=seq==1?UINT32_MAX:seq-1;
        if(i+1==count || over[(first+i+1)%A830FenceQueueStamps]!=NativeAdrenoNextFence(seq))A830_TRACE(kPianoTraceGpuRetire,seq,before,polled);
        const uint64_t stamp=__atomic_load_n(&q_stamps_[seq&(A830FenceQueueStamps-1)],__ATOMIC_ACQUIRE);
        QueueJob &job=q_jobs_[seq&(A830FenceQueueStamps-1)];
        job.seq=seq;job.ext_before=q_ext_total_;job.missed_before=q_missed_total_;job.start=job.service=0;job.source=kJobUnknown;job.row=NativeAdrenoFrameRows;
        uint64_t since=0;
        if(!stampFor(stamp,seq)) {++missed;++q_missed_total_;}
        else {
            uint64_t latency=(now-stamp)&kStampTimeMask;
            if(latency>kStampTimeMask/2)latency=0;   /* stamped by a CPU whose clock read a hair later: no wait */
            if(latency>kLatencyMax)latency=kLatencyMax;
            ++measured;sum+=latency;
            if(latency>longest)longest=latency;
            if(latency>q_slow_abs_)++slow;
            /* The service: from the later of its stamp and the previous completion to this one. */
            uint64_t waited=(at-stamp)&kStampTimeMask;
            if(waited>kStampTimeMask/2)waited=0;
            const uint64_t stamped=at-waited;
            since=__atomic_load_n(&q_since_[seq&(A830FenceQueueStamps-1)],__ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if(__atomic_load_n(&q_stamps_[seq&(A830FenceQueueStamps-1)],__ATOMIC_RELAXED)!=stamp)since=0;   /* a later job's by now */
            job.start=q_done_at_>stamped?q_done_at_:stamped;
            job.service=at-job.start;
            job.source=sourceOf(stamp);
            job.row=rowFor(seq,job.source);
            if(job.row<NativeAdrenoFrameRows)frames.job(job.row,job.service);
            else frames.lost(1);
            const uint64_t service=job.service<kLatencyMax?job.service:kLatencyMax;
            if(job.source==NativeAdrenoRingSourceExternal) {
                ++ext;extSum+=service;q_ext_total_+=job.service;
                if(service>extLongest)extLongest=service;
            }
            else if(job.source==NativeAdrenoRingSourceRender) {
                ++rs;rsSum+=service;
                if(service>rsLongest)rsLongest=service;
                uint64_t ahead=0;
                if(externalAhead(seq,depthOf(stamp),stamped,&ahead)) {
                    if(ahead>kLatencyMax)ahead=kLatencyMax;
                    ++fw;fwSum+=ahead;
                    if(ahead>fwLongest)fwLongest=ahead;
                    if(ahead>q_fw_abs_)++fwOver;
                }
            }
        }
        q_done_at_=at;
        QueueRun &run=q_runs_[seq&(A830FenceQueueStamps-1)];
        __atomic_store_n(&run.seq,0u,__ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&run.since,since,__ATOMIC_RELAXED);
        __atomic_store_n(&run.done,at,__ATOMIC_RELAXED);
        __atomic_store_n(&run.seq,seq,__ATOMIC_RELEASE);
        /* UniXNU-piano (2026-12-13): the CP-side timing of this seqno, after the fence acquire above showed its work complete. */
        if(config_.timing)cpSample(seq,now,polled,stamp,i+1==count);
    }
    frames.lost(missed);
    frames.end([&](auto untimed) {
        for(uint32_t i=0;i<count;++i) {
            const uint32_t seq=over[(first+i)%A830FenceQueueStamps];
            const QueueJob &job=q_jobs_[seq&(A830FenceQueueStamps-1)];
            if(job.seq==seq && job.row<NativeAdrenoFrameRows)untimed(job.row);
        }
    });
    __atomic_store_n(&q_seen_,seen,__ATOMIC_RELEASE);
    publishFencePage();
    if(polled)__atomic_store_n(&q_polled_,1u,__ATOMIC_RELAXED);   /* seen without the fence interrupt: batched passes (4.13.5) */
    if(measured)__atomic_fetch_add(&q_sum_,measured<<kSumBits|sum,__ATOMIC_RELAXED);
    if(longest)atomicMax(&q_max_,longest);
    if(slow)__atomic_fetch_add(&q_slow_,slow,__ATOMIC_RELAXED);
    if(missed)__atomic_fetch_add(&q_missed_,missed,__ATOMIC_RELAXED);
    if(rs)__atomic_fetch_add(&q_rs_,rs<<kSumBits|rsSum,__ATOMIC_RELAXED);
    if(rsLongest)atomicMax(&q_rs_max_,rsLongest);
    if(fw)__atomic_fetch_add(&q_fw_,fw<<kSumBits|fwSum,__ATOMIC_RELAXED);
    if(fwLongest)atomicMax(&q_fw_max_,fwLongest);
    if(fwOver)__atomic_fetch_add(&q_fw_over_,fwOver,__ATOMIC_RELAXED);
    if(ext)__atomic_fetch_add(&q_ext_,ext<<kSumBits|extSum,__ATOMIC_RELAXED);
    if(extLongest)atomicMax(&q_ext_max_,extLongest);
}

/* UniXNU-piano (2026-12-13): the CP-side timing of one accounted seqno (A830CpTiming.h). Its slot reads once the CP wrote the
 * seqno tag, which stands before the fence's CACHE_CLEAN|IRQ: the fence acquire of the pass ordered it. The host's stamp is the
 * queue meter's, the low 40 bits of mach time right before the WPTR write; only the pass's newest seqno was noticed on its own. */
void A830Fence::cpSample(uint32_t seq,uint64_t now,bool polled,uint64_t stamp,bool newest)
{
    uint64_t start=0,end=0,done=0;
    if(!a830cptiming::Read(config_.timing,seq,&start,&end,&done)) {timing_.Miss();return;}
    timing_.Add(start,end,done,now,stampFor(stamp,seq),stamp&kStampTimeMask,newest,polled);
}

bool A830Fence::ran(uint32_t seq,A830Run *run)
{
    /* The interrupt wakes a waiter before it accounts. */
    if(static_cast<int32_t>(queueSeen()-seq)<0)queueCompleted(a830Now(),polling());
    const QueueRun &slot=q_runs_[seq&(A830FenceQueueStamps-1)];
    if(!seq || __atomic_load_n(&slot.seq,__ATOMIC_ACQUIRE)!=seq)return false;
    run->since=__atomic_load_n(&slot.since,__ATOMIC_RELAXED);
    run->done=__atomic_load_n(&slot.done,__ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return run->since && __atomic_load_n(&slot.seq,__ATOMIC_RELAXED)==seq;
}

#ifdef ADRENO830_MACOS
uint64_t A830Fence::dispatchPublishedUs(uint32_t seq,uint64_t fallback_us) const
{
    const uint64_t stamp=__atomic_load_n(&q_stamps_[seq&(A830FenceQueueStamps-1)],__ATOMIC_ACQUIRE);
    if(!stampFor(stamp,seq))return fallback_us;
    const uint64_t now=a830Now();
    const uint64_t age=(now-stamp)&kStampTimeMask;
    return age<=now && age<kStampTimeMask/2?a830AbsToNs(now-age)/1000:fallback_us;
}

void A830Fence::dispatchTiming(uint32_t seq,uint32_t &service_us,uint32_t &framing_us,uint32_t *queue_us) const
{
    // The caller already observed the completed fence. A later publication
    // claims this stamp slot before the CP can overwrite any timing word.
    const auto *slot=&q_stamps_[seq&(A830FenceQueueStamps-1)];
    const uint64_t stamp=__atomic_load_n(slot,__ATOMIC_ACQUIRE);
    uint64_t start=0,end=0,done=0;
    if(!stampFor(stamp,seq) || !a830cptiming::Read(config_.timing,seq,&start,&end,&done) ||
       __atomic_load_n(slot,__ATOMIC_ACQUIRE)!=stamp)return;
    const uint64_t exec=(end-start)&a830cptiming::kCounterMask;
    const uint64_t drain=(done-end)&a830cptiming::kCounterMask;
    const uint64_t ticks=exec+drain;
    if(ticks>=uint64_t(a830cptiming::CounterHz)*a830cptiming::LimitSeconds)return;
    service_us=uint32_t((ticks*1000000+a830cptiming::CounterHz-1)/a830cptiming::CounterHz);
    // Only an empty FIFO at the WPTR stamp separates framing from queued work.
    const bool isolated=depthOf(stamp)==1;
    if(isolated || queue_us) {
        const uint32_t delay=timing_.DispatchQueueUs(start,done,stamp&kStampTimeMask,a830Now());
        if(isolated)framing_us=delay;
        if(queue_us)*queue_us=delay;
    }
}
#endif

bool A830Fence::externalAhead(uint32_t seq,uint32_t depth,uint64_t stamped,uint64_t *ahead) const
{
    *ahead=0;
    if(depth<=1)return true;                        /* nothing was ahead of it */
    if(depth>=A830FenceQueueStamps)return false;    /* the oldest one's entry is gone (and depths saturate) */
    /* The jobs from oldest on were in the ring at the stamp: their external service since then, without what the oldest one had
     * already run by the stamp. Unknown when the oldest was not accounted here (skipped, or before start()) or a job from it on
     * completed without its stamp. */
    const uint32_t first=seq-depth+1-uint32_t(seq<depth);
    const QueueJob &oldest=q_jobs_[first&(A830FenceQueueStamps-1)];
    if(oldest.seq!=first || oldest.missed_before!=q_missed_total_)return false;
    uint64_t total=q_ext_total_-oldest.ext_before;
    if(oldest.source==NativeAdrenoRingSourceExternal && stamped>oldest.start) {
        const uint64_t before=stamped-oldest.start;
        total-=before<oldest.service?before:oldest.service;
    }
    *ahead=total;
    return true;
}

void A830Fence::queueRestart()
{
    /* What finished before the stop first, with its stamps. Nothing is on a ring from here to the restart, so nobody stamps. */
    queueCompleted(a830Now(),false);
    for(uint64_t &stamp:q_stamps_)__atomic_store_n(&stamp,uint64_t(0),__ATOMIC_RELEASE);
    q_busy_since_=0;
    __atomic_store_n(&q_restart_,1u,__ATOMIC_RELEASE);
#ifdef ADRENO830_MACOS
    timing_.InvalidateDispatchClock();
#endif
}

void A830Fence::takeQueue(Adreno830StatusQueue *out) {takeQueueAt(out,a830Now());}

void A830Fence::takeQueueAt(Adreno830StatusQueue *out,uint64_t now)
{
    if(!out)return;
    /* No fence interrupt can arrive: what completed since the last waiter is measured now (latencies as upper bounds, flagged
     * polled). */
    if(started_ && polling())queueCompleted(now,true);
    /* Averages to the nearest microsecond, maxima up. */
    auto averageUs=[](uint64_t word) {
        const uint64_t ns=a830AbsToNs((word&kSumMask)/(word>>kSumBits));
        return uint32_t((ns+500)/1000);
    };
    auto ceilingUs=[](uint64_t abs) {
        const uint64_t us=(a830AbsToNs(abs)+999)/1000;
        return us<UINT32_MAX?uint32_t(us):UINT32_MAX;
    };
    const uint64_t sum=__atomic_exchange_n(&q_sum_,uint64_t(0),__ATOMIC_ACQ_REL);
    const uint64_t longest=__atomic_exchange_n(&q_max_,uint64_t(0),__ATOMIC_ACQ_REL);
    Adreno830StatusQueue q{};
    q.completed=uint32_t(sum>>kSumBits);
    if(q.completed) {q.avg_us=averageUs(sum);q.max_us=ceilingUs(longest);}
    q.slow=__atomic_exchange_n(&q_slow_,0u,__ATOMIC_ACQ_REL);
    q.depth=__atomic_exchange_n(&q_depth_,0u,__ATOMIC_ACQ_REL);
    q.submitted=__atomic_exchange_n(&q_submitted_,0u,__ATOMIC_ACQ_REL);
    q.missed=__atomic_exchange_n(&q_missed_,0u,__ATOMIC_ACQ_REL);
    q.polled=__atomic_exchange_n(&q_polled_,0u,__ATOMIC_ACQ_REL);
    /* The attribution (preemption phase 0). */
    const uint64_t rs=__atomic_exchange_n(&q_rs_,uint64_t(0),__ATOMIC_ACQ_REL);
    const uint64_t rsLongest=__atomic_exchange_n(&q_rs_max_,uint64_t(0),__ATOMIC_ACQ_REL);
    const uint64_t fw=__atomic_exchange_n(&q_fw_,uint64_t(0),__ATOMIC_ACQ_REL);
    const uint64_t fwLongest=__atomic_exchange_n(&q_fw_max_,uint64_t(0),__ATOMIC_ACQ_REL);
    const uint64_t ext=__atomic_exchange_n(&q_ext_,uint64_t(0),__ATOMIC_ACQ_REL);
    const uint64_t extLongest=__atomic_exchange_n(&q_ext_max_,uint64_t(0),__ATOMIC_ACQ_REL);
    q.rs_jobs=uint32_t(rs>>kSumBits);
    if(q.rs_jobs) {q.rs_avg_us=averageUs(rs);q.rs_max_us=ceilingUs(rsLongest);}
    q.fw_jobs=uint32_t(fw>>kSumBits);
    if(q.fw_jobs) {q.fw_avg_us=averageUs(fw);q.fw_max_us=ceilingUs(fwLongest);}
    q.fw_over4=__atomic_exchange_n(&q_fw_over_,0u,__ATOMIC_ACQ_REL);
    q.ext_jobs=uint32_t(ext>>kSumBits);
    q.ext_busy_us=uint32_t((a830AbsToNs(ext&kSumMask)+500)/1000);
    if(q.ext_jobs)q.ext_max_us=ceilingUs(extLongest);
    q.contexts=__atomic_exchange_n(&q_contexts_,0u,__ATOMIC_ACQ_REL);
    *out=q;
}
