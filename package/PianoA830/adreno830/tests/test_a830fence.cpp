/* SPDX-License-Identifier: MIT */
/* host-test: A830Fence.cpp A830Irq.cpp Adreno830Status.cpp */
/* A830Fence on real threads (ARCHITECTURE 4.13.3/4.13.4, PLAN M6/M10): the wakeup that races the sleep is never lost (no
 * wait has a timer slice while 332 is on), timeouts, an interrupted thread gets kIOReturnTimeout (never kIOReturnAborted), a
 * closing connection gets kIOReturnAborted, a lost device kIOReturnNotResponding; no lock and no MMIO while waiting; the
 * 500 ms look finds a lost interrupt and never calls anything a hang; fences pass in the order the rings finish them, and a recovery
 * wakes the waiters of the job it gave up alone; retirement is kicked while 332 is off. The queue meter (4.13.5): stamps, depth, the period's values,
 * missed stamps, a recovery, who measures, and racing accountants. */
/* The thread double is part of this file, its block call wrapped: see blockedOn(). */
#define a830Block a830HostBlock
#include "A830HostSched.cpp"
#undef a830Block
#include "../A830Emergency.h"
#include "A830FakeGpu.h"
#include "A830Fence.h"
#include "A830FrameTrace.h"
#include "A830HostSched.h"
#include "A830Irq.h"
#include "Adreno830Status.h"
#include "NativeAdrenoFrameLedger.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoStatus.h"
#include "../../../include/PianoDisplayProducer.h"
#include <atomic>
#include <chrono>
#include <random>
#include <thread>

/* A waiter registers (a830AssertWait) before its second look at the fence, so a830HostWaiting() also counts one that has not
 * looked yet: what a case publishes then is found by that look, with no sleep and no wakeup. blockedOn() counts the waiters
 * past the look, inside a830Block, that nothing woke since. Both are read under the double's own lock. */
namespace {
std::vector<const Waiter *> &sleepers() {static std::vector<const Waiter *> v;return v;}
unsigned blockedOn(const void *event)
{
    std::lock_guard<std::mutex> g(lock());
    unsigned n=0;
    for(const Waiter *w:sleepers())if(w->waiting && w->event==event)++n;
    return n;
}
}
int a830Block(void)
{
    const Waiter *w=&self();
    {std::lock_guard<std::mutex> g(lock());sleepers().push_back(w);}
    const int result=a830HostBlock();
    std::lock_guard<std::mutex> g(lock());
    auto &v=sleepers();
    v.erase(std::remove(v.begin(),v.end(),w),v.end());
    return result;
}

namespace {
unsigned checks;
#define EXPECT(x) do {CHECK(x);++checks;} while(0)
using Clock=std::chrono::steady_clock;
uint64_t ms(Clock::duration d) {return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(d).count());}

struct Sink {std::atomic<unsigned> lost{0},retires{0},missed{0};uint32_t missed_fence=0;A830FaultReport report{};};
Sink sink;

struct Rig {
    FakeGpu gpu;
    uint32_t memptrs[1024]{};
    A830Fence fence;
    A830Irq irq;
    NativeAdrenoFenceLine line;          /* only with fresh(..., rings=true) */
    uint32_t finished[NativeAdrenoFenceLine::Rings]{};
    std::atomic<unsigned> signalled{0};

    // A pending retire call can sample the simulated CP fence at any time.
    void publish(uint32_t seq) {__atomic_store_n(&memptrs[1],seq,__ATOMIC_RELEASE);}
};

Rig *previous;
Rig *fresh(bool with_irq=true,uint32_t period_ms=0,uint32_t initial_fence=0,bool rings=false)
{
    /* the previous case's ring may still look busy: its watchdog must not fire into this case */
    if(previous)previous->fence.stopWatchdog();
    a830HostDrainCalls();   /* nor its retire call, which a thread may be in the middle of */
    adreno830_status_reset();
    gGic.reset();
    sink.lost=0;sink.retires=0;sink.missed=0;sink.missed_fence=0;sink.report={};
    Rig *rig=new Rig;
    rig->gpu.mask=A8XX_INT_MASK;
    gGic.level=[rig](uint32_t) {return rig->gpu.asserted();};
    A830FenceConfig fc{};
    /* cases that do not test the watchdog get one that never fires on its own */
    rig->publish(initial_fence);
    fc.memptrs=rig->memptrs;fc.irq=with_irq?&rig->irq:nullptr;
    fc.watchdog_period_ms=period_ms?period_ms:3600000;
    fc.signalled=[](void *c) {++static_cast<Rig *>(c)->signalled;};fc.signalled_context=rig;
    if(rings) {
        rig->line.seed(initial_fence);
        for(unsigned r=0;r<NativeAdrenoFenceLine::Rings;++r)rig->line.bind(r,&rig->finished[r]);
        fc.line=&rig->line;
    }
    previous=rig;
    EXPECT(rig->fence.start(fc)==kIOReturnSuccess);
    EXPECT(rig->fence.start(fc)==kIOReturnBusy);
    if(with_irq) {
        A830IrqConfig config{};
        config.gpu=rig->gpu.mmio();config.fence=&rig->fence;
        config.hooks.cookie=&sink;
        config.hooks.reportFault=[](void *c,const A830FaultReport *r) {Sink *s=static_cast<Sink *>(c);s->report=*r;++s->lost;};
        config.hooks.retire=[](void *c,uint32_t) {++static_cast<Sink *>(c)->retires;};
        config.hooks.fenceMissed=[](void *c,uint32_t fence,uint64_t) {static_cast<Sink *>(c)->missed_fence=fence;++static_cast<Sink *>(c)->missed;};
        EXPECT(rig->irq.start(config)==kIOReturnSuccess);
        EXPECT(rig->irq.attach(A830_IRQ_GPU)==kIOReturnSuccess);
    }
    return rig;
}

/* The CP: completes seq and raises the fence interrupt (bit20), which the GIC delivers to A830Irq::primary. */
void interrupt(Rig *rig)
{
    rig->gpu.raise(A8XX_RBBM_INT_0_CP_CACHE_FLUSH_TS);
    gGic.deliver(A830_IRQ_GPU);
}
void complete(Rig *rig,uint32_t seq) {rig->publish(seq);interrupt(rig);}
/* The same on one of the four rings, under its own number. */
void finish(Rig *rig,unsigned ring,uint32_t number)
{
    __atomic_store_n(&rig->finished[ring],number,__ATOMIC_RELEASE);
    interrupt(rig);
}

/* How long a loaded host takes to schedule the thread it is waiting for is not the property any case below tests, so every
 * handshake polls to a monotonic deadline instead of running a fixed number of sleeps: a fixed count of 200 us sleeps is a
 * wall-clock budget the host's scheduler decides, and under load it runs out before the thread it waits for is even
 * dispatched. The deadline is generous (30 s against handshakes that take single-digit milliseconds on a quiet host) and
 * only ever bounds the WAIT, never what is asserted once it is over. */
constexpr uint64_t handshake_ms=30000;
template <class F>
bool waitFor(uint64_t budget_ms,F &&ready)
{
    const Clock::time_point deadline=Clock::now()+std::chrono::milliseconds(budget_ms);
    while(!ready()) {
        if(Clock::now()>=deadline)return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

void waitUntilBlocked(A830Fence &fence)
{
    CHECK(waitFor(handshake_ms,[&] {return blockedOn(fence.event())==1;}));
}

void basics()
{
    Rig *rig=fresh();
    A830Fence unstarted;
    EXPECT(unstarted.wait(1,0)==kIOReturnNotReady && unstarted.completed()==0 && !unstarted.inFlight());
    A830FenceConfig none{};
    EXPECT(unstarted.start(none)==kIOReturnBadArgument);
    rig->publish(7);
    A830WaitStats s{};
    EXPECT(rig->fence.wait(7,0,&s)==kIOReturnSuccess && s.blocks==0);
    EXPECT(rig->fence.wait(5,0)==kIOReturnSuccess);           /* older seqnos have passed too */
    EXPECT(rig->fence.wait(8,0,&s)==kIOReturnTimeout && s.blocks==0);   /* timeout 0: one look */
    EXPECT(rig->fence.waitNs(8,0)==kIOReturnTimeout);
    /* the publish shell counts WaitFence calls; the fence only learns the outstanding seqno (watchdog) */
    EXPECT(adreno830_status.waits==0 && adreno830_status.wait_timeouts==0);
    EXPECT(rig->fence.lastSubmitted()==8 && rig->fence.inFlight() && rig->fence.watchdogStats().armed==1);
    rig->fence.stopWatchdog();
    /* seqno wrap: 0xFFFFFFF0 + 0x20 has passed 0xFFFFFFF8 */
    rig->publish(0x10);
    EXPECT(rig->fence.passed(0xFFFFFFF8u) && !rig->fence.passed(0x11));
    uint32_t observed=0;
    EXPECT(A830Fence::ringWaiter(&rig->fence,0x10,0,&observed)==kIOReturnSuccess && observed==0x10);
    EXPECT(A830Fence::ringWaiter(&rig->fence,0x11,1000,&observed)==kIOReturnTimeout && observed==0x10);
    EXPECT(A830Fence::ringWaiter(nullptr,1,0,&observed)==kIOReturnBadArgument);
}

/* The race of 4.13.3: completion and interrupt at any point relative to the waiter's look, assert_wait and thread_block.
 * With 332 on a wait has no slice and every deadline is 3 s: a single lost wakeup would end its wait in kIOReturnTimeout,
 * however loaded the host is. */
void racingWakeups()
{
    Rig *rig=fresh(true);
    constexpr uint32_t rounds=3000;
    std::atomic<uint32_t> next{0};
    std::thread gpu([&] {
        std::mt19937 random(830);
        for(uint32_t seq=1;seq<=rounds;++seq) {
            while(next.load(std::memory_order_acquire)<seq)std::this_thread::yield();
            const unsigned spin=random()%400;
            for(volatile unsigned i=0;i<spin;i=i+1) {}
            if(random()%3==0)std::this_thread::sleep_for(std::chrono::microseconds(random()%50));
            complete(rig,seq);
        }
    });
    const uint64_t accesses_before=rig->gpu.accessCount();
    (void)accesses_before;
    uint32_t late=0,blocked=0,failed=0;
    for(uint32_t seq=1;seq<=rounds;++seq) {
        next.store(seq,std::memory_order_release);
        A830WaitStats s{};
        failed+=rig->fence.waitNs(seq,3000000000ull,&s)!=kIOReturnSuccess;
        late+=s.late;blocked+=s.blocks!=0;
    }
    gpu.join();
    EXPECT(failed==0 && late==0);
    EXPECT(blocked>0);   /* the waiter did sleep and was woken by the interrupt */
    EXPECT(rig->fence.irqSeq()==rounds && adreno830_status.late_wakeups==0);
}

/* No MMIO and no lock while waiting: the fake GPU sees no access from the waiter (the GPU thread raises nothing). With 332 on
 * (W-025) the wait arms one timeout, the caller's deadline itself, and sleeps through to it: no slice ever wakes it before (the
 * elapsed figure is a lower bound only; a loaded host may oversleep the deadline). The host double records every a830AssertWait
 * deadline: each one must be the deadline itself, whatever the host's scheduling does. */
void noMmioWhileWaiting()
{
    Rig *rig=fresh();
    rig->publish(1);
    const uint64_t before=rig->gpu.accessCount();
    A830WaitStats s{};
    const uint64_t deadline_abs=a830DeadlineAfterNs(40000000ull);
    a830HostRecordWaits(true);
    const Clock::time_point began=Clock::now();
    EXPECT(rig->fence.wait(2,deadline_abs,&s)==kIOReturnTimeout);
    const std::vector<uint64_t> armed=a830HostWaitDeadlines();
    a830HostRecordWaits(false);
    const Clock::duration elapsed=Clock::now()-began;
    bool deadlineKept=!armed.empty();
    for(const uint64_t until:armed)deadlineKept=deadlineKept && until==deadline_abs;
    std::printf("HOSTLOAD fence noMmioWhileWaiting elapsed_ms=%.2f slices=%u blocks=%u woken=%u armed=%zu deadline_kept=%d\n",
                std::chrono::duration<double,std::milli>(elapsed).count(),s.slices,s.blocks,s.woken,armed.size(),int(deadlineKept));
    EXPECT(ms(elapsed)>=40 && s.slices==1 && s.blocks==1 && !s.woken && armed.size()==1);
    EXPECT(deadlineKept);
    EXPECT(rig->gpu.accessCount()==before);
    /* The polling companion (no A830Irq): 1 ms poll slices, every one armed at or before the deadline, the last one clamped to
     * it, and no MMIO either. A host that descheduled the waiter past the deadline before its first look arms nothing: retried,
     * never passed on. */
    Rig *polled=fresh(false);
    polled->publish(1);
    bool clampSeen=false,clampKept=false;
    for(unsigned attempt=1;attempt<=3;++attempt) {
        A830WaitStats cs{};
        const uint64_t clamp_deadline=a830DeadlineAfterNs(12000000);
        a830HostRecordWaits(true);
        const IOReturn clamp_result=polled->fence.wait(2,clamp_deadline,&cs);
        const std::vector<uint64_t> clamp_armed=a830HostWaitDeadlines();
        a830HostRecordWaits(false);
        std::printf("HOSTLOAD fence clamp try=%u/3 result=%d armed=%zu\n",attempt,int(clamp_result),clamp_armed.size());
        if(clamp_armed.empty())continue;
        clampSeen=true;
        clampKept=clamp_result==kIOReturnTimeout && cs.slices==clamp_armed.size();
        for(const uint64_t until:clamp_armed)clampKept=clampKept && until<=clamp_deadline;
        break;
    }
    EXPECT(clampSeen && clampKept);
}

/* A completion whose interrupt went missing, 332 on (W-025): the waiter sleeps on (no slice), and the watchdog's look finds the
 * fence moved without a fence interrupt: it wakes every waiter, counts it, reports it (A830Irq::fenceMissed: the owner logs) and
 * kicks retirement. A delivered interrupt is never counted. The ticks are driven by hand (the rig's period is an hour). */
void missedInterruptWatchdog()
{
    Rig *rig=fresh();
    const uint64_t missed_before=adreno830_gap_irq_missed;
    std::thread gpu([&] {
        waitUntilBlocked(rig->fence);
        rig->publish(3u);   /* no interrupt */
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        EXPECT(blockedOn(rig->fence.event())==1);   /* still asleep: no timer slice found it */
        rig->fence.watchdogTick();
    });
    A830WaitStats s{};
    EXPECT(rig->fence.waitNs(3,10000000000ull,&s)==kIOReturnSuccess);
    gpu.join();
    EXPECT(s.woken==1 && s.slices==0 && !s.late && s.blocks==1);
    a830HostRunCalls(true);
    EXPECT(rig->fence.watchdogStats().irq_missed==1 && adreno830_gap_irq_missed==missed_before+1);
    EXPECT(sink.missed==1 && sink.missed_fence==3 && sink.retires>=1);
    /* a completion with its interrupt: the next look counts nothing */
    rig->fence.submitted(4);
    complete(rig,4);
    rig->fence.watchdogTick();
    EXPECT(rig->fence.watchdogStats().irq_missed==1 && sink.missed==1);
    /* a look without any completion counts nothing either */
    rig->fence.watchdogTick();
    EXPECT(rig->fence.watchdogStats().irq_missed==1);
    /* polling (no interrupt can come): a fence moved without one is the normal case, not a missed interrupt */
    Rig *polled=fresh(false);
    polled->fence.submitted(1);
    polled->publish(1);
    polled->fence.watchdogTick();
    EXPECT(polled->fence.watchdogStats().irq_missed==0);
}

/* Review P1-1 (W-025): two jobs in one watchdog period, the first one's interrupt delivered, the second one's lost. The earlier
 * interrupt must not hide the later loss: the next tick wakes the waiter of the second job (well before its 3 s deadline), counts
 * one miss and kicks retirement. The no-loss companion: both interrupts delivered, the tick counts nothing and wakes no waiter. */
void newestLostAfterEarlierIrq()
{
    Rig *rig=fresh();
    const uint64_t missed_before=adreno830_gap_irq_missed;
    rig->fence.submitted(1);rig->fence.submitted(2);
    IOReturn result=kIOReturnIOError;A830WaitStats s{};uint64_t waited_ms=0;
    std::thread waiter([&] {
        const Clock::time_point began=Clock::now();
        result=rig->fence.waitNs(2,3000000000ull,&s);
        waited_ms=ms(Clock::now()-began);
    });
    waitUntilBlocked(rig->fence);
    complete(rig,1);   /* job 1 with its interrupt: the waiter looks (2 not passed) and sleeps again */
    CHECK(waitFor(handshake_ms,[&] {return rig->fence.irqSeq()==1 && blockedOn(rig->fence.event())==1;}));
    rig->publish(2);   /* job 2 completes; its interrupt is lost */
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT(blockedOn(rig->fence.event())==1);   /* no slice found it: the waiter never left its sleep */
    rig->fence.watchdogTick();   /* one tick of the same period */
    waiter.join();
    a830HostRunCalls(true);
    std::printf("HOSTLOAD fence newestLost waited_ms=%llu woken=%u slices=%u\n",(unsigned long long)waited_ms,s.woken,s.slices);
    EXPECT(result==kIOReturnSuccess && waited_ms<1500 && s.woken==2 && s.slices==0);
    EXPECT(rig->fence.watchdogStats().irq_missed==1 && adreno830_gap_irq_missed==missed_before+1);
    EXPECT(sink.missed==1 && sink.missed_fence==2 && sink.retires>=1);
    rig->fence.watchdogTick();   /* the mark caught up: the same loss is not counted twice */
    EXPECT(rig->fence.watchdogStats().irq_missed==1);

    /* No loss: both interrupts delivered; a waiter for a third job sleeps through the tick. */
    Rig *clean=fresh();
    clean->fence.submitted(1);clean->fence.submitted(2);
    complete(clean,1);complete(clean,2);
    A830WaitStats t{};
    IOReturn third=kIOReturnIOError;
    std::thread later([&] {third=clean->fence.waitNs(3,3000000000ull,&t);});
    waitUntilBlocked(clean->fence);
    clean->fence.watchdogTick();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    EXPECT(blockedOn(clean->fence.event())==1 && clean->fence.watchdogStats().irq_missed==0 && sink.missed==0);
    complete(clean,3);
    later.join();
    EXPECT(third==kIOReturnSuccess && t.woken==1 && t.slices==0);   /* woken once, by its own interrupt: no spurious wakeup */
    clean->fence.watchdogTick();
    EXPECT(clean->fence.watchdogStats().irq_missed==0);
}

/* The storm guard turning 332 off wakes every waiter (they slept without a slice): from then on they poll and find a completion
 * that comes without an interrupt within the poll slices. */
void tripWakesIntoPolling()
{
    Rig *rig=fresh();
    std::thread gpu([&] {
        waitUntilBlocked(rig->fence);
        rig->irq.fallBack();   /* 332 off for the boot */
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        rig->publish(2u);
    });
    A830WaitStats s{};
    EXPECT(rig->fence.waitNs(2,10000000000ull,&s)==kIOReturnSuccess);
    gpu.join();
    EXPECT(rig->irq.off() && s.woken>=1 && s.slices>=1 && s.late);
}

/* No fence interrupt at all (no A830Irq, as when 332 is not attached): the waiter polls in 1 ms slices, so a fence completed
 * during the wait is found by one of those slices, not by a wakeup. The 1 ms poll slice is asserted from the product
 * constant (a slice count read off wall time would depend on how long the host's sleeps took); the count itself is a
 * lower bound: a loaded host may oversleep slices, and the handshake anchors the publish inside the wait. */
void pollingWithoutInterrupt()
{
    Rig *rig=fresh(false);
    std::thread gpu([&] {
        waitUntilBlocked(rig->fence);   /* the publish lands after the waiter's first look, inside one of its slices */
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        rig->publish(4u);
    });
    A830WaitStats s{};
    EXPECT(rig->fence.waitNs(4,1000000000ull,&s)==kIOReturnSuccess);
    gpu.join();
    EXPECT(A830_FENCE_POLL_SLICE_US==1000u && s.late && s.slices>=1 && s.blocks==s.slices && !s.woken);
}

void displayWatch()
{
    using pianodisplay::FenceWake;
    constexpr uint64_t guard=2000000000ull;
    Rig *rig=fresh(true,0,UINT32_MAX-3);
    auto &fence=rig->fence;
    auto waitArmed=[&] {
        EXPECT(waitFor(handshake_ms,[&] {return blockedOn(fence.displayWatchEvent())==1;}));
    };
    FenceWake wake=FenceWake::Slice;
    EXPECT(fence.watchDisplay(UINT32_MAX-3,guard,&wake)==kIOReturnSuccess && wake==FenceWake::Ready);
    IOReturn result=kIOReturnNotReady;
    std::thread waiter([&] {result=fence.watchDisplay(1,guard,&wake);});
    waitArmed();
    EXPECT(fence.watchDisplay(2,guard)==kIOReturnBusy);
    complete(rig,UINT32_MAX);
    EXPECT(blockedOn(fence.displayWatchEvent())==1);  /* an earlier IRQ leaves the watch armed */
    complete(rig,1);
    waiter.join();
    EXPECT(result==kIOReturnSuccess && wake!=FenceWake::Slice && !a830HostWaiting(fence.displayWatchEvent()));

    EXPECT(fence.watchDisplay(2,1000000)==kIOReturnTimeout);
    waiter=std::thread([&] {result=fence.watchDisplay(2,guard);});
    waitArmed();
    rig->publish(2);fence.wakeAll();   /* no interrupt: a recovery */
    waiter.join();
    EXPECT(result==kIOReturnSuccess);

    waiter=std::thread([&] {result=fence.watchDisplay(3,guard);});
    waitArmed();
    fence.markLost();
    waiter.join();
    EXPECT(result==kA830NotResponding);
    fence.clearLost();
    waiter=std::thread([&] {result=fence.watchDisplay(3,guard);});
    waitArmed();
    a830HostAbort(waiter.get_id());
    waiter.join();
    EXPECT(result==kIOReturnUnsupported);

    constexpr uint32_t rounds=1024;
    std::atomic<uint32_t> next{0};
    std::thread gpu([&] {
        for(uint32_t i=1;i<=rounds;++i) {
            while(next.load(std::memory_order_acquire)<i)std::this_thread::yield();
            complete(rig,i+2);
        }
    });
    unsigned failed=0;
    for(uint32_t i=1;i<=rounds;++i) {
        next.store(i,std::memory_order_release);
        const auto watched=fence.watchDisplay(i+2,guard);
        if(watched!=kIOReturnSuccess && ++failed==1)
            std::fprintf(stderr,"display watch race: round=%u observed=%u status=%#x lost=%u irqOff=%u polled=%u\n",
                         i,fence.completed(),unsigned(watched),fence.lost(),rig->irq.off(),rig->irq.polled());
    }
    gpu.join();
    EXPECT(!failed);
    rig=fresh(false);
    EXPECT(rig->fence.watchDisplay(1,guard)==kIOReturnUnsupported);
    std::puts("PASS: display watch covers fence wrap, early IRQs, race, busy, timeouts, recovery, interruption and polling fallback");
}

unsigned accountingBeforeDisplayWake;
void wakeBeforeAccounting()
{
    Rig *rig=fresh();
    auto &fence=rig->fence;
    constexpr uint32_t batch=64;
    for(uint32_t seq=1;seq<=batch;++seq)fence.queueSubmitted(seq,a830Now(),NativeAdrenoRingSourceRender);
    IOReturn result=kIOReturnNotReady;
    std::thread display([&] {result=fence.watchDisplay(batch,handshake_ms*1000000);});
    EXPECT(waitFor(handshake_ms,[&] {return blockedOn(fence.displayWatchEvent())==1;}));
    a830FencePassHook=[](A830Fence *current) {
        accountingBeforeDisplayWake+=a830HostWaiting(current->displayWatchEvent());
    };
    complete(rig,batch);
    a830FencePassHook=nullptr;
    display.join();
    EXPECT(accountingBeforeDisplayWake==0 && result==kIOReturnSuccess);
    EXPECT(adreno830_status.retired==batch && fence.irqWakeMax()>0);
    std::printf("PASS: %u completions accounted with %u accounting passes ahead of the display wake\n",
                batch,accountingBeforeDisplayWake);
}

void interruptedReturnsTimeout()
{
    Rig *rig=fresh();
    std::atomic<IOReturn> result{kIOReturnSuccess};
    A830WaitStats s{};
    std::thread waiter([&] {result=rig->fence.waitNs(5,UINT64_MAX,&s);});
    waitUntilBlocked(rig->fence);
    a830HostAbort(waiter.get_id());
    waiter.join();
    /* "not yet": Turnip retries a timeout and declares the device lost on anything else (ARCHITECTURE 4.13.3) */
    EXPECT(result==kIOReturnTimeout && s.interrupted && result!=kA830Aborted);
    /* interrupted after the fence passed: success */
    std::thread waiter2([&] {result=rig->fence.waitNs(6,UINT64_MAX,&s);});
    waitUntilBlocked(rig->fence);
    rig->publish(6u);
    a830HostAbort(waiter2.get_id());
    waiter2.join();
    EXPECT(result==kIOReturnSuccess);
    /* an abort pending before the wait (assert_wait answers INTERRUPTED at once) */
    std::thread waiter3([&] {
        a830HostAbort(std::this_thread::get_id());
        result=rig->fence.waitNs(9,UINT64_MAX,&s);
    });
    waiter3.join();
    EXPECT(result==kIOReturnTimeout && s.interrupted && s.blocks==0);
}

void closingAndLost()
{
    Rig *rig=fresh();
    volatile uint32_t closing=0;
    std::atomic<IOReturn> result{kIOReturnSuccess};
    std::thread waiter([&] {result=rig->fence.waitNs(4,UINT64_MAX,nullptr,&closing);});
    waitUntilBlocked(rig->fence);
    __atomic_store_n(&closing,1u,__ATOMIC_RELEASE);   /* as clientClose() does, before its wakeAll() */
    rig->fence.wakeAll();
    waiter.join();
    EXPECT(result==kA830Aborted);
    std::thread lost([&] {result=rig->fence.waitNs(4,UINT64_MAX);});
    waitUntilBlocked(rig->fence);
    rig->fence.markLost();
    lost.join();
    EXPECT(result==kA830NotResponding && rig->fence.lost());
    EXPECT(rig->fence.waitNs(4,0)==kA830NotResponding);
    rig->publish(4);
    EXPECT(rig->fence.waitNs(4,0)==kIOReturnSuccess);   /* a passed fence is still reported done */
    rig->fence.clearLost();
    EXPECT(!rig->fence.lost() && rig->fence.waitNs(5,0)==kIOReturnTimeout);
}

/* Four rings finish in any order: a fence passes with its own job, its waiter alone goes on, and completed() is the newest one with
 * everything before it over. */
void ringsFinishInAnyOrder()
{
    Rig *rig=fresh(true,0,0,true);
    A830Fence &f=rig->fence;
    for(uint32_t i=1;i<=3;++i)EXPECT(rig->line.issue()==i);
    rig->line.placed(1,1,7);rig->line.placed(2,0,1);   /* 3 waits for a ring */
    __atomic_store_n(&rig->finished[1],6u,__ATOMIC_RELEASE);
    f.submitted(3);
    std::atomic<IOReturn> result[2]={kIOReturnIOError,kIOReturnIOError};
    std::thread first([&] {result[0]=f.waitNs(1,UINT64_MAX);});
    std::thread second([&] {result[1]=f.waitNs(2,UINT64_MAX);});
    EXPECT(waitFor(handshake_ms,[&] {return blockedOn(f.event())==2;}));
    const uint32_t mark=f.mark();
    const unsigned signalled=rig->signalled;
    finish(rig,0,1);
    second.join();
    EXPECT(waitFor(handshake_ms,[&] {return blockedOn(f.event())==1;}));   /* 1 looked and sleeps again */
    EXPECT(result[1]==kIOReturnSuccess && result[0]==kIOReturnIOError && f.passed(2) && !f.passed(1) && !f.passed(3));
    EXPECT(f.completed()==0 && f.inFlight() && f.mark()==mark+1 && rig->signalled==signalled+1);
    /* That one's interrupt came: a look finds nothing lost. */
    f.watchdogTick();
    EXPECT(!f.watchdogStats().irq_missed && !sink.missed);
    rig->line.placed(3,2,1);
    __atomic_store_n(&rig->finished[2],1u,__ATOMIC_RELEASE);   /* and this one's is lost, behind one that still runs */
    f.watchdogTick();
    EXPECT(f.watchdogStats().irq_missed==1 && sink.missed==1 && rig->signalled==signalled+2 && f.passed(3) && f.completed()==0);
    finish(rig,1,7);
    first.join();
    EXPECT(result[0]==kIOReturnSuccess && f.completed()==3 && !f.inFlight());
    /* The meter took them in the order they passed, each once. */
    EXPECT(f.queueSeen()==3 && adreno830_status.retired==3);
}

/* A recovery: the waiters go back to the shell while it runs, and when it is over the job given up has passed (the shell has its
 * outcome) while the others wait for their second run. */
void recoveryGivesUpOne()
{
    Rig *rig=fresh(true,0,0,true);
    A830Fence &f=rig->fence;
    for(uint32_t i=1;i<=3;++i)EXPECT(rig->line.issue()==i);
    rig->line.placed(1,1,1);rig->line.placed(2,0,1);rig->line.placed(3,0,2);
    f.submitted(3);
    volatile uint32_t recovering=0;
    std::atomic<IOReturn> result[3]={kIOReturnIOError,kIOReturnIOError,kIOReturnIOError};
    std::thread waiters[3];
    for(unsigned i=0;i<3;++i)waiters[i]=std::thread([&,i] {result[i]=f.waitNs(i+1,UINT64_MAX,nullptr,nullptr,&recovering);});
    EXPECT(waitFor(handshake_ms,[&] {return blockedOn(f.event())==3;}));
    __atomic_store_n(&recovering,1u,__ATOMIC_RELEASE);
    f.wakeAll();
    for(auto &t:waiters)t.join();
    EXPECT(result[0]==kIOReturnTimeout && result[1]==kIOReturnTimeout && result[2]==kIOReturnTimeout);
    f.queueRestart();
    rig->line.waiting(2);rig->line.waiting(3);rig->line.done(1);
    EXPECT(f.waitNs(1,0,nullptr,nullptr,&recovering)==kIOReturnTimeout);   /* not before the shell knows the outcomes */
    __atomic_store_n(&recovering,0u,__ATOMIC_RELEASE);
    EXPECT(f.waitNs(1,0,nullptr,nullptr,&recovering)==kIOReturnSuccess && f.completed()==1);
    EXPECT(f.waitNs(2,0)==kIOReturnTimeout && f.waitNs(3,0)==kIOReturnTimeout);
    __atomic_store_n(&rig->finished[0],0u,__ATOMIC_RELEASE);
    rig->line.placed(2,0,1);rig->line.placed(3,3,1);
    finish(rig,3,1);
    EXPECT(f.waitNs(3,0)==kIOReturnSuccess && f.waitNs(2,0)==kIOReturnTimeout);
    finish(rig,0,1);
    EXPECT(f.waitNs(2,0)==kIOReturnSuccess && f.completed()==3 && !f.inFlight());

    /* A lost device stays lost for its waiters until a restart; what was given up meanwhile is no lost interrupt. */
    EXPECT(rig->line.issue()==4);
    f.submitted(4);f.markLost();
    EXPECT(f.waitNs(4,0)==kA830NotResponding);
    rig->line.done(4);f.clearLost();
    EXPECT(f.waitNs(4,0)==kIOReturnSuccess);
    f.watchdogTick();
    EXPECT(!f.watchdogStats().irq_missed);
}

/* ---- the 500 ms look for a lost interrupt (manual thread calls) ---- */

void watchdogShutdown()
{
    a830HostManualCalls(true);
    Rig *rig=fresh(true,500);
    rig->fence.submitted(10);
    EXPECT(rig->fence.inFlight() && rig->fence.watchdogStats().armed==1);
    unsigned owner=PH_IDLE;
    EXPECT(piano_halt_try_claim(&owner,PH_ORDERLY));
    rig->fence.shutdownWatchdog();
    rig->fence.startWatchdog();  // a late wake or completed recovery
    rig->fence.submitted(11);
    rig->fence.watchdogTick();   // callback already dequeued at entry
    unsigned veto=0,writes=0,calls=0;
    EXPECT(!a830Emergency(A830ExitOrigin::StrictOffFailed,[&](unsigned who){return piano_halt_try_claim(&owner,who);},
                          [&](unsigned e){veto=e;},[&](unsigned){++writes;},[&](unsigned){++calls;}));
    EXPECT(veto==PH_GPU_VETO+unsigned(A830ExitOrigin::StrictOffFailed) && writes==0 && calls==0);
    // Outside shutdown the same gate stamps each instruction before issuing it.
    owner=PH_IDLE;
    unsigned seq[5]={}, n=0;
    EXPECT(a830Emergency(A830ExitOrigin::Raw105,[&](unsigned who){return piano_halt_try_claim(&owner,who);},
                         [&](unsigned){++veto;},[&](unsigned site){seq[n++]=site;},
                         [&](unsigned fn){seq[n++]=fn;}));
    EXPECT(n==5 && seq[0]==PR_GPU_OFF+1 && seq[1]==0x84000008u && seq[2]==PR_GPU_RESET+1 &&
           seq[3]==0x84000009u && seq[4]==PR_NONE && !piano_halt_try_claim(&owner,PH_ORDERLY));

    EXPECT(rig->fence.inFlight() && a830HostRunCalls(true)==0 && !sink.lost);
    a830HostManualCalls(false);
}

void watchdogLooks()
{
    a830HostManualCalls(true);
    Rig *rig=fresh(true,500,20);
    rig->fence.submitted(21);
    /* A ring that stands still however long is not this look's to judge (A830Recovery's), and it reads no register for it. */
    const uint64_t accesses=rig->gpu.accessCount();
    for(uint32_t i=0;i<240;++i)EXPECT(a830HostRunCalls(true)==1 && !sink.lost && !rig->fence.lost());
    EXPECT(rig->gpu.accessCount()==accesses && !rig->fence.watchdogStats().irq_missed);
    /* A fence that moves without its interrupt: every look counts a missed one and queues a retire call (W-025), so the calls of a
     * turn are the look and that retire. */
    rig->fence.submitted(30);
    for(uint32_t i=0;i<6;++i) {
        rig->publish(21+i);
        EXPECT(a830HostRunCalls(true)==(i?2u:1u) && sink.lost==0);
    }
    EXPECT(rig->fence.watchdogStats().irq_missed==6 && sink.missed==6);
    /* everything completed: that look still sees 30 unretired and stays armed (review P1-1: armed while a completion waits
     * for retirement); the next turn retires 30 and its look disarms; it stays off until the next submission */
    rig->publish(30);
    EXPECT(a830HostRunCalls(true)==2 && a830HostRunCalls(true)==2 && a830HostRunCalls(true)==0 && sink.lost==0);
    rig->fence.submitted(31);
    EXPECT(rig->fence.watchdogStats().armed==2 && a830HostRunCalls(true)==1);
    /* stopped (slumber entry): no look, no re-arm; started again it resumes */
    rig->fence.stopWatchdog();
    EXPECT(a830HostRunCalls(true)==0);
    rig->fence.startWatchdog();
    EXPECT(a830HostRunCalls(true)==1 && sink.lost==0);
    rig->fence.stopWatchdog();   /* this ring stays busy: keep its watchdog out of the next cases */
    a830HostManualCalls(false);
}

/* Threaded thread calls and real time: a 20 ms look wakes the waiter of a completion whose interrupt was lost, once. */
void watchdogThreaded()
{
    Rig *rig=fresh(true,20);
    rig->fence.submitted(2);
    IOReturn result=kIOReturnIOError;
    std::thread waiter([&] {result=rig->fence.waitNs(2,UINT64_MAX);});
    waitUntilBlocked(rig->fence);
    rig->publish(2);
    waiter.join();
    EXPECT(result==kIOReturnSuccess && waitFor(handshake_ms,[&] {return sink.missed!=0;}));
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    EXPECT(sink.missed==1 && !sink.lost);
}

/* ---- queue meter (ARCHITECTURE 4.13.5) ---- */
unsigned queueCases;

/* Deterministic times (host absolute time is ns): stamps, the depth each submission saw, completions accounted once, the
 * period's average/maximum/slow values and its reset, the 40-bit stamp clock, missed stamps, skips and forced fences, and
 * who measures: the fence interrupt's top half, a waiter, and the DCVS thread's take only while the waits poll. */
void queueMeter()
{
    Rig *rig=fresh();
    A830Fence &f=rig->fence;
    const uint64_t t0=uint64_t(1)<<41,ms=1000000;
    Adreno830StatusQueue q{};
    EXPECT(f.queueSeen()==0);
    f.takeQueueAt(&q,t0);
    EXPECT(q.submitted==0 && q.completed==0 && q.missed==0 && q.depth==0 && q.avg_us==0 && q.max_us==0 && q.slow==0 && !q.polled);
    /* Three submissions behind each other (depth 1, 2, 3); 1 and 2 complete under one interrupt (5 and 4 ms), 3 after 28 ms. */
    f.queueSubmitted(1,t0);f.queueSubmitted(2,t0+1*ms);f.queueSubmitted(3,t0+2*ms);
    rig->publish(2);
    f.queueCompleted(t0+5*ms,false);
    f.queueCompleted(t0+6*ms,false);   /* nothing new: nothing counted twice */
    rig->publish(3);
    f.queueCompleted(t0+30*ms,false);
    f.takeQueueAt(&q,t0+31*ms);
    EXPECT(q.submitted==3 && q.completed==3 && q.missed==0 && q.depth==3 && q.slow==1 && !q.polled);
    EXPECT(q.avg_us==12333 && q.max_us==28000 && f.queueSeen()==3);
    EXPECT(adreno830_status.retired==3);
    f.takeQueueAt(&q,t0+32*ms);        /* the next period starts empty */
    EXPECT(q.submitted==0 && q.completed==0 && q.depth==0 && q.slow==0 && q.max_us==0 && q.avg_us==0);
    ++queueCases;
    /* 16 ms is not slow, 16 ms + 1 ns is (and its maximum rounds up to 16001 us); depth counts from the completed fence. */
    f.queueSubmitted(4,t0);f.queueSubmitted(5,t0);
    rig->publish(4);f.queueCompleted(t0+16*ms,false);
    rig->publish(5);f.queueCompleted(t0+16*ms+1,false);
    f.takeQueueAt(&q,t0);
    EXPECT(q.completed==2 && q.slow==1 && q.max_us==16001 && q.depth==2 && q.avg_us==16000);
    ++queueCases;
    /* The stamp keeps 40 bits of the clock: a latency across their wrap is exact; a stamp read a hair after the completion
     * (another CPU's clock) is no wait at all. */
    const uint64_t wrap=(uint64_t(1)<<40)-1000;
    f.queueSubmitted(6,wrap);rig->publish(6);f.queueCompleted(wrap+10000,false);
    f.queueSubmitted(7,t0+5*ms);rig->publish(7);f.queueCompleted(t0+4*ms,false);
    f.takeQueueAt(&q,t0);
    EXPECT(q.completed==2 && q.max_us==10 && q.avg_us==5 && q.slow==0);
    ++queueCases;
    /* 100 in flight: only the newest 64 still have their stamp; the depth is the deepest a submission saw. */
    for(uint32_t seq=8;seq<108;++seq)f.queueSubmitted(seq,t0);
    rig->publish(107);f.queueCompleted(t0+2*ms,false);
    f.takeQueueAt(&q,t0+3*ms);
    EXPECT(q.submitted==100 && q.depth==100 && q.completed==A830FenceQueueStamps && q.missed==100-A830FenceQueueStamps &&
           q.max_us==2000 && q.avg_us==2000);
    /* A seqno never stamped (its slot holds an older seqno): missed, not measured. */
    rig->publish(108);f.queueCompleted(t0,false);
    f.takeQueueAt(&q,t0);
    EXPECT(q.completed==0 && q.missed==1 && q.submitted==0);
    EXPECT(adreno830_status.retired==108); // includes hardware completions with overwritten/missing stamps
    ++queueCases;
    /* A recovery: nothing on the rings keeps its stamp. 109 is given up (a completion nobody measured), 110 runs again and is measured
     * from its second start. */
    f.queueSubmitted(109,t0);f.queueSubmitted(110,t0);
    f.queueRestart();
    f.queueSubmitted(110,t0+ms);
    rig->publish(110);f.queueCompleted(t0+3*ms,false);
    f.takeQueueAt(&q,t0+3*ms);
    EXPECT(q.submitted==3 && q.completed==1 && q.missed==1 && q.max_us==2000 && f.queueSeen()==110 && adreno830_status.retired==110);
    f.queueSubmitted(111,t0);
    rig->publish(0);f.queueCompleted(t0,false);     /* a cleared memptrs fence measures nothing */
    EXPECT(f.queueSeen()==110 && adreno830_status.retired==110);
    rig->publish(111);f.queueCompleted(t0+ms,false);
    f.takeQueueAt(&q,t0+ms);
    EXPECT(q.completed==1 && f.queueSeen()==111);
    ++queueCases;
    /* Real time: the ring's stamp hook, then the CP completes and interrupts: the top half measures. */
    A830Fence::ringStamp(&f,112,NativeAdrenoRingSourceKernel);
    A830Fence::ringStamp(nullptr,112,NativeAdrenoRingSourceKernel);   /* no fence: nothing */
    complete(rig,112);
    f.takeQueue(&q);
    EXPECT(q.submitted==1 && q.completed==1 && q.missed==0 && !q.polled && q.max_us<1000000);
    /* A waiter that sees its fence before the interrupt measures it itself (not polled: 332 is live). */
    A830Fence::ringStamp(&f,113,NativeAdrenoRingSourceKernel);
    rig->publish(113);
    EXPECT(f.wait(113,0)==kIOReturnSuccess);
    f.takeQueue(&q);
    EXPECT(q.completed==1 && !q.polled && f.queueSeen()==113);
    /* With 332 live the take leaves a completion to its interrupt. */
    f.queueSubmitted(114,t0);rig->publish(114);
    f.takeQueueAt(&q,t0+ms);
    EXPECT(q.submitted==1 && q.completed==0);
    f.queueCompleted(t0+2*ms,false);
    f.takeQueueAt(&q,t0+3*ms);
    EXPECT(q.completed==1 && q.max_us==2000);
    ++queueCases;
    /* No fence interrupt (332 not attached): waiters and the DCVS thread's take measure, the period is flagged polled. */
    Rig *polled=fresh(false);
    A830Fence &p=polled->fence;
    const uint64_t r=a830Now();
    p.queueSubmitted(1,r);p.queueSubmitted(2,r);
    polled->publish(1);
    EXPECT(p.wait(1,0)==kIOReturnSuccess && p.queueSeen()==1);
    polled->publish(2);                 /* nobody waits for 2: the take measures it */
    p.takeQueueAt(&q,r+50*ms);
    EXPECT(q.submitted==2 && q.completed==2 && q.polled && q.max_us==50000 && q.slow==1);
    p.takeQueueAt(&q,r+60*ms);
    EXPECT(!q.polled && q.completed==0);
    ++queueCases;
    /* The meter starts at the fence the CP reached before start(). */
    static uint32_t early[16]={0,50};
    A830Fence *late=new A830Fence;   /* kept, like the rigs: its watchdog call stays allocated */
    A830FenceConfig config{};config.memptrs=early;config.watchdog_period_ms=3600000;
    EXPECT(late->start(config)==kIOReturnSuccess && late->queueSeen()==50);
    late->stopWatchdog();
    ++queueCases;
}

/* The CP-side timing (UniXNU-piano 2026-12-13, A830CpTiming.h): with the slots bound, every seqno a pass accounts takes the
 * three stamps of its slot (the CP wrote the seqno tag) with the queue meter's own stamp and the notice's time; a kernel seqno
 * has no stamps and counts untimed; only the pass's newest seqno has a latency of its own; the window reads and resets from
 * outside while the counter's relation to mach time stays; a recovery's forced fence skips its seqnos; a view that is not
 * 8-byte aligned binds nothing. Counter ticks are 19.2 MHz; mach time is the host double's nanoseconds (625/12). */
unsigned timingChecks;
void cpTiming()
{
    if(previous)previous->fence.stopWatchdog();
    a830HostRunCalls(true);
    adreno830_status_reset();
    alignas(8) static volatile uint32_t slots[a830cptiming::RingBytes/4];
    alignas(8) static volatile uint32_t skewed[a830cptiming::RingBytes/4+1];   /* +1: 4-byte aligned only */
    for(size_t i=0;i<a830cptiming::RingBytes/4;++i)__atomic_store_n(&slots[i],0u,__ATOMIC_RELAXED);
    for(size_t i=0;i<a830cptiming::RingBytes/4+1;++i)__atomic_store_n(&skewed[i],0u,__ATOMIC_RELAXED);
    const uint64_t ms=1000000,off=a830Now()-1000000000;   /* the model: mach (ns) = ticks x 625 / 12 + off */
    auto mach=[&](uint64_t ticks) {return ticks*625/12+off;};
    auto cpWrote=[&](uint32_t seq,uint64_t start,uint64_t end,uint64_t done) {
        volatile uint32_t *slot=slots+a830cptiming::SlotWords*(seq&(a830cptiming::Slots-1));
        const uint64_t stamps[3]={start,end,done};
        for(unsigned k=0;k<3;++k) {
            __atomic_store_n(slot+2*k,uint32_t(stamps[k]),__ATOMIC_RELAXED);
            __atomic_store_n(slot+2*k+1,uint32_t(stamps[k]>>32),__ATOMIC_RELAXED);
        }
        __atomic_store_n(slot+a830cptiming::TagWord,seq,__ATOMIC_RELEASE);
    };
    uint32_t scratch[a830cptiming::WindowSamples];
    const unsigned timingChecksFrom=checks;
    Rig *skew=new Rig;
    skew->publish(0);
    A830FenceConfig fc{};
    fc.memptrs=skew->memptrs;fc.watchdog_period_ms=3600000;fc.timing=skewed+1;
    previous=skew;
    EXPECT(skew->fence.start(fc)==kIOReturnSuccess);
    skew->fence.stopWatchdog();
    cpWrote(1,10*19200,30*19200,33*19200);
    skew->fence.queueSubmitted(1,mach(10*19200)-ms,NativeAdrenoRingSourceRender);
    skew->publish(1);
    skew->fence.queueCompleted(mach(33*19200)+ms,false);
    a830cptiming::Report r=skew->fence.cpTimingReport(scratch);
    EXPECT(r.samples==0 && !r.seen && !r.untimed);   /* nothing is bound: the aligned page is never looked at */
    for(size_t i=0;i<a830cptiming::RingBytes/4;++i)__atomic_store_n(&slots[i],0u,__ATOMIC_RELAXED);
    Rig *rig=new Rig;
    rig->publish(1);   /* the meter starts at the fence the CP reached before start(): seqno 1 is not this fence's */
    fc.memptrs=rig->memptrs;fc.timing=slots;
    previous=rig;
    EXPECT(rig->fence.start(fc)==kIOReturnSuccess);
    rig->fence.stopWatchdog();
    A830Fence &f=rig->fence;
    /* a kernel seqno: no stamps of its own */
    f.queueSubmitted(2,mach(40*19200)-ms,NativeAdrenoRingSourceKernel);
    rig->publish(2);
    f.queueCompleted(mach(40*19200)+ms,false);
    r=f.cpTimingReport(scratch);
    EXPECT(r.samples==0 && !r.seen && r.untimed==1 && r.num==625 && r.den==12);
    /* a framed seqno: 1 ms from the host's stamp to the CP start, 20 ms of user words, 3 ms to its fence, noticed 200 us later */
    const uint64_t s=50*19200,e=s+20*19200,d=e+3*19200;
    cpWrote(3,s,e,d);
    f.queueSubmitted(3,mach(s)-ms,NativeAdrenoRingSourceRender);
    rig->publish(3);
    f.queueCompleted(mach(d)+200000,false);
    r=f.cpTimingReport(scratch);
    EXPECT(r.samples==1 && r.seen==1 && r.untimed==1 && !r.jumps && !r.slow && !r.early && !r.invalid && !r.batched && !r.polled);
    EXPECT(r.st.n==1 && r.st.mean==1200 && r.ex.n==1 && r.ex.mean==20000 && r.dr.mean==3000 && r.sg.n==1 && r.sg.mean==0);
#ifdef ADRENO830_MACOS
    uint32_t service=a830cptiming::kNone,framing=a830cptiming::kNone;
    f.dispatchTiming(3,service,framing,nullptr);
    EXPECT(service==23000 && framing==1200);
#endif
    /* two completions in one pass: the older has no latency of its own; the newer was noticed 0.5 ms after its fence */
    cpWrote(4,s+100*19200,e+100*19200,d+100*19200);
    cpWrote(5,s+200*19200,e+200*19200,d+200*19200);
    f.queueSubmitted(4,mach(s+100*19200)-ms,NativeAdrenoRingSourceExternal);
    f.queueSubmitted(5,mach(s+200*19200)-ms,NativeAdrenoRingSourceRender);
    rig->publish(5);
    f.queueCompleted(mach(d+200*19200)+500000,false);
    r=f.cpTimingReport(scratch);
    EXPECT(r.samples==3 && r.seen==3 && r.batched==1 && r.st.n==3 && r.st.mean==1200 && r.sg.n==2 && r.sg.mean==150 && r.sg.p95==300);
#ifdef ADRENO830_MACOS
    uint32_t wait=a830cptiming::kNone;
    framing=a830cptiming::kNone;
    f.dispatchTiming(5,service,framing,&wait);
    EXPECT(wait==1200 && framing==a830cptiming::kNone);
#endif
    /* accounted without its stamp: no submit-to-start; noticed by a poll: counted */
    cpWrote(6,s+300*19200,e+300*19200,d+300*19200);
    f.queueSubmitted(67,mach(s+400*19200)-ms,NativeAdrenoRingSourceRender);
#ifdef ADRENO830_MACOS
    // Reject an old tag once its timing slot has been promised to another job.
    service=a830cptiming::kNone;
    f.dispatchTiming(3,service,framing,nullptr);
    EXPECT(service==a830cptiming::kNone);
#endif
    cpWrote(67,s+400*19200,e+400*19200,d+400*19200);   /* the slot of 3, by another seqno (67 & 63) */
    rig->publish(6);
    f.queueCompleted(mach(d+300*19200)+200000,false);
    r=f.cpTimingReport(scratch);
    EXPECT(r.samples==4 && r.st.n==3 && r.ex.n==4);
    rig->publish(67);
    f.queueCompleted(mach(d+400*19200)+200000,true);
    r=f.cpTimingReport(scratch);
    uint64_t held=0,end=0,done=0;
    EXPECT(r.samples==5 && r.seen==5 && r.polled==1 && r.st.n==4 && r.st.max==1200 && !a830cptiming::Read(slots,3,&held,&end,&done) &&
          a830cptiming::Read(slots,67,&held,&end,&done) && held==s+400*19200);
    /* a job a recovery gave up: it never wrote its slot, so it is not sampled */
    f.queueSubmitted(68,mach(s+500*19200)-ms,NativeAdrenoRingSourceRender);
    f.queueRestart();
    rig->publish(68);
    f.queueCompleted(mach(d+500*19200),false);
    r=f.cpTimingReport(scratch);
    EXPECT(f.queueSeen()==68 && r.samples==5 && r.seen==5 && r.untimed==62);   /* seqno 2, the 60 seqnos 7..66 the pass took with 67
                                                                               * and 68: each looked, none stamped */
    /* reset from outside: the window and the counters; the relation stays (no jump, the same bias) */
    f.cpTimingReset();
    r=f.cpTimingReport(scratch);
    EXPECT(r.samples==0 && !r.seen && !r.untimed && !r.batched && !r.polled);
    cpWrote(69,s+600*19200,e+600*19200,d+600*19200);
    f.queueSubmitted(69,mach(s+600*19200)-ms,NativeAdrenoRingSourceRender);
    rig->publish(69);
    f.queueCompleted(mach(d+600*19200)+200000,false);
    r=f.cpTimingReport(scratch);
    EXPECT(r.samples==1 && r.seen==1 && !r.jumps && r.st.mean==1200);
    EXPECT(f.cpTimingReport(nullptr).samples==1 && f.cpTimingReport(nullptr).st.n==0);
#ifdef ADRENO830_MACOS
    const uint64_t published=a830Now();
    f.queueSubmitted(70,published,NativeAdrenoRingSourceRender);
    EXPECT(f.dispatchPublishedUs(70,123)==published/1000 && f.dispatchPublishedUs(71,123)==123);
#endif
    timingChecks=checks-timingChecksFrom;
}

/* Accounting contexts racing (two waiters, the CP side's interrupt after each completion, the take): every completion is counted
 * exactly once, and the last one is accounted when the last call returns, though that call may have found another at work (its
 * accountant passes again): nobody calls after it. */
void queueRacing()
{
    Rig *rig=fresh(false);
    A830Fence &f=rig->fence;
    constexpr uint32_t n=20000;
    std::atomic<bool> done{false};
    auto account=[&] {while(!done.load(std::memory_order_acquire))f.queueCompleted(a830Now(),false);};
    std::thread a(account),b(account);
    uint64_t submitted=0,completed=0,missed=0;
    Adreno830StatusQueue q{};
    for(uint32_t seq=1;seq<=n;++seq) {
        f.queueSubmitted(seq,a830Now());
        rig->publish(seq);
        f.queueCompleted(a830Now(),false);
        if(seq%997==0) {f.takeQueue(&q);submitted+=q.submitted;completed+=q.completed;missed+=q.missed;}
    }
    done.store(true,std::memory_order_release);
    a.join();b.join();
    const uint32_t seen=f.queueSeen();
    f.takeQueue(&q);submitted+=q.submitted;completed+=q.completed;missed+=q.missed;
    EXPECT(seen==n && submitted==n && completed+missed==n && f.queueSeen()==n);
    EXPECT(adreno830_status.retired==n); // three concurrent callers, one count per hardware seqno
    ++queueCases;
}

/* Hardware retirement across UINT32_MAX and old observations. */
void retirementWrap()
{
    Rig *rig=fresh(false,0,0xfffffffdu);
    A830Fence &f=rig->fence;
    EXPECT(f.queueSeen()==0xfffffffdu && adreno830_status.retired==0);
    rig->publish(0xffffffffu);f.queueCompleted(a830Now(),true);
    EXPECT(adreno830_status.retired==2);
    rig->publish(1);f.queueCompleted(a830Now(),true);
    f.queueCompleted(a830Now(),false);
    EXPECT(adreno830_status.retired==3);
    rig->publish(0xffffffffu);f.queueCompleted(a830Now(),false);
    EXPECT(adreno830_status.retired==3);
    rig->publish(5);f.queueCompleted(a830Now(),true);
    EXPECT(adreno830_status.retired==7);
}

/* The accountant's second look: a completion that arrives in the middle of a pass (its interrupt on another CPU finds the accountant at
 * work and returns at once) is accounted before the accountant returns, with a clock read after that call, not the accountant's own
 * older one. */
Rig *hooked;
unsigned hookPasses;
void queueRecheck()
{
    Rig *rig=fresh(false);
    A830Fence &f=rig->fence;
    const uint64_t ms=1000000,t1=a830Now();
    f.queueSubmitted(1,t1,NativeAdrenoRingSourceExternal);
    f.queueSubmitted(2,t1,NativeAdrenoRingSourceRender);
    rig->publish(1);
    hooked=rig;hookPasses=0;
    a830FencePassHook=[](A830Fence *fence) {
        if(hookPasses++)return;
        /* 2 completes 2 ms after its stamp, during this first pass, and its top half runs: it finds the pass at work. */
        const uint64_t until=a830Now()+2*1000000;
        while(a830Now()<until) {}
        hooked->publish(2u);
        fence->queueCompleted(a830Now(),false);
        CHECK(fence->queueSeen()==0);
    };
    f.queueCompleted(t1+ms,false);   /* the accountant's clock: 1 ms after the stamps, older than 2's completion */
    a830FencePassHook=nullptr;
    EXPECT(hookPasses==2 && f.queueSeen()==2);
    Adreno830StatusQueue q{};
    f.takeQueueAt(&q,a830Now());
    /* 1 waited 1 ms by the accountant's clock; 2 at least 2 ms by the fresh one, and ran at least 1 ms after 1 (the old clock would
     * give it 1 ms and no service). */
    EXPECT(q.completed==2 && q.max_us>=2000 && q.ext_jobs==1 && q.ext_busy_us==1000 && q.rs_jobs==1 && q.rs_max_us>=1000);
    ++queueCases;
}

/* ---- job attribution (preemption phase 0, ARCHITECTURE 4.13.5/4.17) ---- */
unsigned attributionCases;
constexpr uint32_t kRender=NativeAdrenoRingSourceRender,kExternal=NativeAdrenoRingSourceExternal,kKernel=NativeAdrenoRingSourceKernel;

/* Deterministic times (host absolute time is ns): each job's service time (from the later of its stamp and the previous completion),
 * the external service time ahead of each render-server job (fw, without what the oldest external job had run by its stamp), n4,
 * the external jobs and their busy time; several completions under one interrupt; kernel work ahead; more than 63 jobs ahead and a
 * stampless job ahead (fw unknown); a recovery's skip; context entries; and the polled upper bound. */
void queueAttribution()
{
    Rig *rig=fresh();
    A830Fence &f=rig->fence;
    const uint64_t t0=uint64_t(1)<<41,ms=1000000;
    auto at=[&](uint32_t done,uint64_t when) {rig->publish(done);f.queueCompleted(when,false);};
    Adreno830StatusQueue q{};
    /* Interleaved: E1 runs 0-10 ms; R1 stamped at 2 waits behind it (fw 8: E1's 2 ms before R1's stamp delayed nothing) and runs
     * 10-13; R2 stamped at 14 with nothing ahead (fw 0) runs 14-16; E2, R3, E3, R4 stamped at 20-23 run 20-25, 25-26, 26-30, 30-31:
     * R3 had E2 ahead (5 ms, 1 of them before its stamp: fw 4, not above 4), R4 had E2, R3 and E3 (9 ms, 3 before: fw 6). */
    f.queueSubmitted(1,t0,kExternal);f.queueSubmitted(2,t0+2*ms,kRender);
    at(1,t0+10*ms);at(2,t0+13*ms);
    f.queueSubmitted(3,t0+14*ms,kRender);
    at(3,t0+16*ms);
    f.queueSubmitted(4,t0+20*ms,kExternal);f.queueSubmitted(5,t0+21*ms,kRender);
    f.queueSubmitted(6,t0+22*ms,kExternal);f.queueSubmitted(7,t0+23*ms,kRender);
    at(4,t0+25*ms);at(5,t0+26*ms);at(6,t0+30*ms);at(7,t0+31*ms);
    f.takeQueueAt(&q,t0+32*ms);
    EXPECT(q.submitted==7 && q.completed==7 && q.missed==0 && q.depth==4 && !q.polled);
    EXPECT(q.avg_us==7000 && q.max_us==11000 && q.slow==0);                        /* the latencies, as before */
    EXPECT(q.rs_jobs==4 && q.rs_avg_us==1750 && q.rs_max_us==3000);                /* services 3, 2, 1, 1 */
    EXPECT(q.fw_jobs==4 && q.fw_avg_us==4500 && q.fw_max_us==8000 && q.fw_over4==2);  /* fw 8, 0, 4, 6 */
    EXPECT(q.ext_jobs==3 && q.ext_busy_us==19000 && q.contexts==0);                /* 10 + 5 + 4 */
    f.takeQueueAt(&q,t0+33*ms);
    EXPECT(!q.rs_jobs && !q.rs_max_us && !q.fw_jobs && !q.fw_max_us && !q.fw_over4 && !q.ext_jobs && !q.ext_busy_us);
    ++attributionCases;
    /* One interrupt settles three: the first of them takes the whole time (E 9 ms), the others none; each render-server job's fw is
     * E's service after its own stamp (8 and 7.5 ms: upper bounds, both above 4). */
    f.queueSubmitted(8,t0+40*ms,kExternal);f.queueSubmitted(9,t0+41*ms,kRender);f.queueSubmitted(10,t0+41*ms+ms/2,kRender);
    at(10,t0+49*ms);
    f.takeQueueAt(&q,t0+50*ms);
    EXPECT(q.completed==3 && q.rs_jobs==2 && q.rs_avg_us==0 && q.rs_max_us==0 && q.ext_jobs==1 && q.ext_busy_us==9000);
    EXPECT(q.fw_jobs==2 && q.fw_avg_us==7750 && q.fw_max_us==8000 && q.fw_over4==2);
    ++attributionCases;
    /* The kernel's own work ahead is not external: fw 0, known. */
    f.queueSubmitted(11,t0+50*ms,kKernel);f.queueSubmitted(12,t0+51*ms,kRender);
    at(11,t0+56*ms);at(12,t0+57*ms);
    f.takeQueueAt(&q,t0+58*ms);
    EXPECT(q.completed==2 && q.rs_jobs==1 && q.rs_max_us==1000 && q.fw_jobs==1 && q.fw_max_us==0 && !q.fw_over4 && !q.ext_jobs);
    ++attributionCases;
    /* 68 external jobs, then a render-server job 69 deep: one pass over 69 completions measures the newest 64 (5 missed) and cannot
     * know that job's fw (its oldest job ahead is beyond the 64). */
    for(uint32_t seq=13;seq<=80;++seq)f.queueSubmitted(seq,t0+60*ms,kExternal);
    f.queueSubmitted(81,t0+61*ms,kRender);
    at(81,t0+70*ms);
    f.takeQueueAt(&q,t0+71*ms);
    EXPECT(q.submitted==69 && q.depth==69 && q.completed==64 && q.missed==5 && q.ext_jobs==63 && q.rs_jobs==1 && q.fw_jobs==0);
    ++attributionCases;
    /* The stamp ring wraps: E 82 and R 83 (one ahead), then 63 kernel jobs, the last one's stamp in E's slot. E completes (at 85)
     * without its stamp (missed), so R's fw is unknown, while R itself is measured (85-90). */
    f.queueSubmitted(82,t0+80*ms,kExternal);f.queueSubmitted(83,t0+81*ms,kRender);
    for(uint32_t seq=84;seq<=146;++seq)f.queueSubmitted(seq,t0+82*ms,kKernel);
    at(82,t0+85*ms);at(83,t0+90*ms);
    f.takeQueueAt(&q,t0+91*ms);
    EXPECT(q.completed==1 && q.missed==1 && q.rs_jobs==1 && q.rs_max_us==5000 && q.fw_jobs==0 && q.ext_jobs==0);
    at(146,t0+95*ms);
    f.takeQueueAt(&q,t0+96*ms);
    EXPECT(q.completed==63 && q.missed==0 && !q.rs_jobs && !q.ext_jobs);
    ++attributionCases;
    /* A recovery gives up E 147; R 148 runs again, alone: its service runs from its second stamp and nothing was ahead of it. */
    f.queueSubmitted(147,t0+100*ms,kExternal);f.queueSubmitted(148,t0+101*ms,kRender);
    f.queueRestart();
    at(147,t0+102*ms);
    f.queueSubmitted(148,t0+103*ms,kRender);
    at(148,t0+110*ms);
    f.takeQueueAt(&q,t0+111*ms);
    EXPECT(q.completed==1 && q.missed==1 && q.rs_jobs==1 && q.rs_max_us==7000 && q.fw_jobs==1 && !q.fw_max_us && f.queueSeen()==148);
    ++attributionCases;
    /* Context entries (client switches) are counted per period, whatever the source. */
    f.queueSubmitted(149,t0+120*ms,kRender|NativeAdrenoRingStampContext);
    f.queueSubmitted(150,t0+121*ms,kExternal|NativeAdrenoRingStampContext);
    f.queueSubmitted(151,t0+122*ms,kExternal);
    at(151,t0+130*ms);
    f.takeQueueAt(&q,t0+131*ms);
    EXPECT(q.submitted==3 && q.contexts==2 && q.rs_jobs==1 && q.ext_jobs==2 && q.fw_jobs==1 && q.fw_max_us==0);
    f.takeQueueAt(&q,t0+132*ms);
    EXPECT(q.contexts==0);
    ++attributionCases;
    /* Without the fence interrupt the DCVS thread's take sees both at once, 50 ms on: E takes it all, R's fw is 49 ms. Upper bounds,
     * flagged polled. */
    Rig *polled=fresh(false);
    A830Fence &p=polled->fence;
    const uint64_t r=a830Now();
    p.queueSubmitted(1,r,kExternal);p.queueSubmitted(2,r+ms,kRender);
    polled->publish(2);
    p.takeQueueAt(&q,r+50*ms);
    EXPECT(q.polled && q.completed==2 && q.ext_busy_us==50000 && q.rs_max_us==0 && q.fw_jobs==1 && q.fw_max_us==49000 && q.fw_over4==1);
    ++attributionCases;
}

/* Three accountants race over 20000 completions of alternating render-server and external jobs: each completion is accounted once,
 * by kind, and the attribution never claims more than it measured. (A period's fields are taken one by one, so a pass between two
 * of them may land in the next period: the counts hold over all periods.) */
void queueAttributionRacing()
{
    Rig *rig=fresh(false);
    A830Fence &f=rig->fence;
    constexpr uint32_t n=20000;
    std::atomic<bool> done{false};
    auto account=[&] {while(!done.load(std::memory_order_acquire))f.queueCompleted(a830Now(),false);};
    std::thread a(account),b(account);
    uint64_t completed=0,missed=0,rs=0,ext=0,fw=0,over=0;
    Adreno830StatusQueue q{};
    auto take=[&] {
        f.takeQueue(&q);
        completed+=q.completed;missed+=q.missed;rs+=q.rs_jobs;ext+=q.ext_jobs;fw+=q.fw_jobs;over+=q.fw_over4;
    };
    for(uint32_t seq=1;seq<=n;++seq) {
        f.queueSubmitted(seq,a830Now(),(seq&1)?kExternal:kRender);
        rig->publish(seq);
        f.queueCompleted(a830Now(),false);   /* the CP side's interrupt */
        if(seq%997==0)take();
    }
    done.store(true,std::memory_order_release);
    a.join();b.join();
    const uint32_t seen=f.queueSeen();   /* before the take accounts anything itself */
    take();
    EXPECT(seen==n && completed+missed==n && rs+ext==completed && fw<=rs && over<=fw && f.queueSeen()==n);
    ++attributionCases;
}

/* The edges of the attribution. Several completions in one pass: the first takes the whole time, so with the render server's job first
 * the external job behind it counts none and the fw of the render-server job behind that is low (known, 0 here for 23 ms), while the
 * same jobs seen one by one (the fence interrupt) give 23 ms; that is why the phase 0 gate reads only periods without polling (4.17).
 * A caller's clock older than the last pass (a waiter that read it before an interrupt's pass) ends at that pass: no negative service.
 * A ring 128 or more deep saturates the stamp's depth, so the fw of that job stays unknown (a wrapped depth would claim it known). */
void queueAttributionEdges()
{
    const uint64_t t0=uint64_t(1)<<41,ms=1000000;
    Adreno830StatusQueue q{};
    for(const bool together:{true,false}) {
        Rig *rig=fresh();
        A830Fence &f=rig->fence;
        /* R0 runs 0-1 ms, E1 1-24 ms, R1 24-25 ms (stamped at 0, 0.1 and 0.2 ms). */
        f.queueSubmitted(1,t0,kRender);f.queueSubmitted(2,t0+ms/10,kExternal);f.queueSubmitted(3,t0+ms/5,kRender);
        if(together) {rig->publish(3);f.queueCompleted(t0+25*ms,false);}
        else {
            rig->publish(1);f.queueCompleted(t0+ms,false);
            rig->publish(2);f.queueCompleted(t0+24*ms,false);
            rig->publish(3);f.queueCompleted(t0+25*ms,false);
        }
        f.takeQueueAt(&q,t0+26*ms);
        if(together)EXPECT(q.rs_jobs==2 && q.rs_max_us==25000 && q.ext_jobs==1 && q.ext_busy_us==0 && q.fw_jobs==2 && q.fw_max_us==0 &&
                           q.fw_over4==0 && q.max_us==25000);
        else EXPECT(q.rs_jobs==2 && q.rs_max_us==1000 && q.ext_jobs==1 && q.ext_busy_us==23000 && q.fw_jobs==2 && q.fw_max_us==23000 &&
                    q.fw_over4==1);
        ++attributionCases;
    }
    {
        Rig *rig=fresh();
        A830Fence &f=rig->fence;
        /* E stamped at 0 completes at 10 ms; R stamped at 1 ms completes next, seen with a clock read at 5 ms: it ends at 10 ms with
         * no service, its fw is E's 10 ms without the 1 ms E ran before R's stamp, and the next job starts from 10 ms. */
        f.queueSubmitted(1,t0,kExternal);f.queueSubmitted(2,t0+ms,kRender);
        rig->publish(1);f.queueCompleted(t0+10*ms,false);
        rig->publish(2);f.queueCompleted(t0+5*ms,false);
        f.queueSubmitted(3,t0+8*ms,kRender);
        rig->publish(3);f.queueCompleted(t0+12*ms,false);
        f.takeQueueAt(&q,t0+13*ms);
        EXPECT(q.completed==3 && q.rs_jobs==2 && q.rs_max_us==2000 && q.rs_avg_us==1000 && q.fw_jobs==2 && q.fw_max_us==9000 &&
               q.ext_jobs==1 && q.ext_busy_us==10000);
        ++attributionCases;
    }
    {
        Rig *rig=fresh();
        A830Fence &f=rig->fence;
        /* 130 external jobs, then a render-server job 131 deep: one pass measures the newest 64. */
        for(uint32_t seq=1;seq<=130;++seq)f.queueSubmitted(seq,t0,kExternal);
        f.queueSubmitted(131,t0+ms,kRender);
        rig->publish(131);f.queueCompleted(t0+10*ms,false);
        f.takeQueueAt(&q,t0+11*ms);
        EXPECT(q.submitted==131 && q.depth==131 && q.completed==64 && q.missed==67 && q.rs_jobs==1 && q.fw_jobs==0);
        ++attributionCases;
    }
}

void retireKickWhileIrqOff()
{
    a830HostManualCalls(true);
    Rig *rig=fresh();
    rig->gpu.stuck=A8XX_RBBM_INT_0_UCHE_TRAP;
    gGic.deliver(A830_IRQ_GPU);
    EXPECT(rig->irq.off());
    a830HostRunCalls(true);
    sink.retires=0;
    rig->fence.submitted(1);
    rig->publish(1);   /* completed while 332 is off: no interrupt kicks retirement */
    EXPECT(rig->fence.waitNs(1,0)==kIOReturnSuccess);
    a830HostRunCalls(true);
    EXPECT(sink.retires==1 && !rig->fence.retirePending());
    a830HostManualCalls(false);
}

/* The fence-timer counters (Adreno830Status.h): with 332 on a completion wakes the waiter and no timer fires before it (W-025:
 * the 1 ms slices of the old fence-event switch are gone); while polling the poll slices find the completion. The wait the wakeup
 * ended goes to event_wakes, the wait only its slices advanced to slice_wakes, the longest wait to wait_max_us. */
void eventSliceAndCounters()
{
    Rig *rig=fresh(true);
    const uint64_t slices_before=adreno830_gap_slice_wakes;
    std::thread complete0([&] {
        /* The handshake anchors the interrupt to the waiter's registration: it lands while the waiter is blocked (the 20 ms
         * sleep runs from the registration), so the wakeup is never lost. */
        waitUntilBlocked(rig->fence);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        complete(rig,1);   /* the interrupt wakes the waiter */
    });
    A830WaitStats s{};
    __atomic_store_n(&native_adreno_fence_notice_us,0,__ATOMIC_RELAXED);
    const uint64_t slept_us=a830AbsToNs(a830Now())/1000;
    EXPECT(rig->fence.waitNs(1,1000000000ull,&s)==kIOReturnSuccess);
    /* The interrupt stamped the completion before the wakeup, so the waiter reads its own and not the one before (no retire
     * pass has stamped here: the fixture's only counts). */
    const uint64_t notice=__atomic_load_n(&native_adreno_fence_notice_us,__ATOMIC_RELAXED);
    EXPECT(notice>=slept_us+20000 && notice<=a830AbsToNs(s.returned)/1000);
    complete0.join();
    EXPECT(s.woken==1 && s.blocks==1 && !s.slices);   /* one sleep, 20 ms long, nothing but the interrupt ended it */
    EXPECT(adreno830_gap_event_wakes>=1 && adreno830_gap_slice_wakes==slices_before);
    EXPECT(adreno830_gap_wait_max_us>=20000);
    rig=fresh(false);
    std::thread complete1([&] {
        waitUntilBlocked(rig->fence);   /* the publish lands after the waiter's first look, inside one of its slices */
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        rig->publish(3u);   /* no interrupt: the 1 ms slice has to find it */
    });
    s={};
    __atomic_store_n(&native_adreno_fence_notice_us,0,__ATOMIC_RELAXED);
    EXPECT(rig->fence.waitNs(3,1000000000ull,&s)==kIOReturnSuccess);
    complete1.join();
    const uint64_t pollNotice=__atomic_load_n(&native_adreno_fence_notice_us,__ATOMIC_RELAXED);
    EXPECT(pollNotice && pollNotice<=a830AbsToNs(s.returned)/1000);
    /* The 1 ms poll slice (A830_FENCE_POLL_SLICE_US, asserted in pollingWithoutInterrupt) found it: the wait ended by its
     * slices, never by a wakeup. The count is a lower bound: a loaded host may oversleep the slices between the publish
     * and the look that finds it. */
    EXPECT(s.slices>=1 && !s.woken);
    EXPECT(adreno830_gap_slice_wakes>=slices_before+1);
}

/* pause() (NativeAdrenoSurfaceWait's sleep) with 332 on: bounded by the watchdog period, not by a 1 ms slice; a fence
 * interrupt ends it early. */
void pauseBounded()
{
    Rig *rig=fresh(true,30);
    rig->fence.stopWatchdog();   /* the period bounds the pause; no watchdog look runs */
    a830HostRecordWaits(true);
    const uint64_t at=a830Now();
    rig->fence.pause(1);
    const std::vector<uint64_t> armed=a830HostWaitDeadlines();
    a830HostRecordWaits(false);
    EXPECT(armed.size()==1 && armed[0]>=at+30000000ull && armed[0]<=a830Now());
    std::thread gpu([&] {waitUntilBlocked(rig->fence);complete(rig,1);});
    rig->fence.pause(1);
    gpu.join();
    EXPECT(rig->fence.passed(1));
}
}

/* The service times as totals per process (machdep.piano_gpu_frames): the row goes with the stamp; a completion that nothing separates
 * from another process' gives nobody its time; a lost stamp and a job a recovery gave up count as such. */
void frameTimes()
{
    Rig *rig=fresh();
    A830Fence &f=rig->fence;
    auto &ledger=native_adreno_frame_ledger;
    const uint64_t t0=uint64_t(1)<<41,ms=1000000;
    const uint32_t app=5,ws=6;
    const auto flags=[](uint32_t source,uint32_t row) {return source|row<<NativeAdrenoRingRowShift;};
    const auto of=[&](uint32_t row,NativeAdrenoFrameCount what) {return ledger.rowCount(row,what);};
    const auto time=[&](uint32_t row) {return of(row,NativeAdrenoFrameTicks);};
    const auto at=[&](uint32_t done,uint64_t when) {rig->publish(done);f.queueCompleted(when,false);};
    uint64_t base[NativeAdrenoFrameTotals];
    for(unsigned i=0;i<NativeAdrenoFrameTotals;++i)base[i]=ledger.totalOf(i);
    const auto total=[&](unsigned which) {return ledger.totalOf(which)-base[which];};
    const uint64_t driver=time(NativeAdrenoFrameDriver),driverJobs=of(NativeAdrenoFrameDriver,NativeAdrenoFrameJobs);
    EXPECT(!time(app) && !time(ws));
    /* The app's job runs 0 to 10 ms, the render server's, handed over at 2, from 10 to 13. */
    f.queueSubmitted(1,t0,flags(kExternal,app));f.queueSubmitted(2,t0+2*ms,flags(kRender,ws));
    at(1,t0+10*ms);at(2,t0+13*ms);
    EXPECT(time(app)==10*ms && time(ws)==3*ms && of(app,NativeAdrenoFrameJobs)==1 && of(ws,NativeAdrenoFrameJobs)==1);
    /* Two of one process at once: its time. The driver's own work has its row whatever the flags. */
    f.queueSubmitted(3,t0+20*ms,flags(kExternal,app));f.queueSubmitted(4,t0+21*ms,flags(kExternal,app));
    at(4,t0+26*ms);
    f.queueSubmitted(5,t0+30*ms,flags(kKernel,app));
    at(5,t0+31*ms);
    EXPECT(time(app)==16*ms && of(app,NativeAdrenoFrameJobs)==3 && !of(app,NativeAdrenoFrameUntimed));
    EXPECT(time(NativeAdrenoFrameDriver)==driver+ms && of(NativeAdrenoFrameDriver,NativeAdrenoFrameJobs)==driverJobs+1);
    /* Two processes at once: 8 ms that belong to both. */
    f.queueSubmitted(6,t0+40*ms,flags(kExternal,app));f.queueSubmitted(7,t0+41*ms,flags(kRender,ws));
    at(7,t0+48*ms);
    EXPECT(time(app)==16*ms && time(ws)==3*ms && total(NativeAdrenoFrameMixedTicks)==8*ms);
    EXPECT(of(app,NativeAdrenoFrameUntimed)==1 && of(ws,NativeAdrenoFrameUntimed)==1 && of(ws,NativeAdrenoFrameJobs)==2);
    /* 70 jobs in one pass: the stamps of the first six are gone. */
    for(uint32_t seq=8;seq<=77;++seq)f.queueSubmitted(seq,t0+50*ms,flags(kExternal,app));
    at(77,t0+60*ms);
    EXPECT(total(NativeAdrenoFrameLostJobs)==6 && of(app,NativeAdrenoFrameJobs)==4+64 && of(app,NativeAdrenoFrameUntimed)==1+64 && time(app)==16*ms);
    /* A recovery gives up three; the job after them is measured from its own stamp. */
    for(uint32_t seq=78;seq<=80;++seq)f.queueSubmitted(seq,t0+70*ms,flags(kExternal,app));
    f.queueRestart();
    at(80,t0+80*ms);
    f.queueSubmitted(81,t0+90*ms,flags(kRender,ws));
    at(81,t0+95*ms);
    EXPECT(total(NativeAdrenoFrameLostJobs)==6+3 && of(app,NativeAdrenoFrameJobs)==68 && time(ws)==8*ms);
    /* The place has a later job by now (its stamp's 14 bits of fence are the same, the row's 24 are not): nobody's. */
    f.queueSubmitted(82+16384,t0+100*ms,flags(kExternal,app));
    at(82,t0+101*ms);
    EXPECT(total(NativeAdrenoFrameLostJobs)==10 && of(app,NativeAdrenoFrameJobs)==68 && time(app)==16*ms);
    ++attributionCases;
}

/* ran(): the run a completion ends began when its first job found the ring empty, however many jobs it had; what a recovery skipped,
 * lost its stamp or is too old to be on record has none, and a waiter woken before the accounting accounts it itself. */
void runs()
{
    Rig *rig=fresh();
    A830Fence &f=rig->fence;
    const uint64_t t0=a830Now()-1000000000,ms=1000000;
    const auto at=[&](uint32_t done,uint64_t when) {rig->publish(done);f.queueCompleted(when,false);};
    A830Run run{};
    EXPECT(!f.ran(0,&run) && !f.ran(1,&run));
    f.queueSubmitted(1,t0,kRender);f.queueSubmitted(2,t0+2*ms,kExternal);f.queueSubmitted(3,t0+9*ms,kRender);
    EXPECT(!f.ran(1,&run));
    at(1,t0+10*ms);
    EXPECT(f.ran(1,&run) && run.since==t0 && run.done==t0+10*ms && !f.ran(3,&run));
    at(3,t0+13*ms);
    EXPECT(f.ran(3,&run) && run.since==t0 && run.done==t0+13*ms);
    f.queueSubmitted(4,t0+20*ms,kRender);
    rig->publish(4);                                       /* the waiter is there before the interrupt's accounting */
    EXPECT(f.ran(4,&run) && run.since==t0+20*ms && run.done>=t0+20*ms && f.queueSeen()==4);
    f.queueSubmitted(5,a830Now(),kRender);f.queueSubmitted(6,a830Now(),kRender);
    f.queueRestart();
    f.queueSubmitted(6,a830Now(),kRender);                /* 5 was given up, 6 runs again */
    at(6,a830Now());
    EXPECT(!f.ran(5,&run) && !f.ran(6,&run));             /* since when the GPU has had work went with the restart */
    const uint64_t again=a830Now();
    f.queueSubmitted(7,again,kRender);
    at(7,again+ms);
    EXPECT(f.ran(7,&run) && run.since==again && run.done==again+ms);
    for(uint32_t seq=8;seq<=72;++seq) {f.queueSubmitted(seq,again+seq*ms,kRender);at(seq,again+seq*ms+ms/2);}
    EXPECT(!f.ran(8,&run) && f.ran(9,&run) && run.since==again+9*ms);
}

/* ran() with the four rings: what passes while another ring's long job runs belongs to the run that job began. */
void runsOnRings()
{
    Rig *rig=fresh(true,0,0,true);
    A830Fence &f=rig->fence;
    const uint64_t t0=a830Now()-1000000000,ms=1000000;
    uint32_t numbers[NativeAdrenoFenceLine::Rings]={};
    const auto give=[&](unsigned ring,uint64_t when) {
        const uint32_t fence=rig->line.issue();
        f.queueSubmitted(fence,when,kRender);
        rig->line.placed(fence,ring,++numbers[ring]);
        return fence;
    };
    const auto over=[&](unsigned ring,uint32_t number,uint64_t when) {
        __atomic_store_n(&rig->finished[ring],number,__ATOMIC_RELEASE);
        f.queueCompleted(when,false);
    };
    A830Run run{};
    const uint32_t heavy=give(1,t0),light=give(0,t0+5*ms);
    over(0,1,t0+6*ms);
    EXPECT(f.ran(light,&run) && run.since==t0 && run.done==t0+6*ms && !f.ran(heavy,&run));
    over(1,1,t0+20*ms);
    EXPECT(f.ran(heavy,&run) && run.since==t0 && run.done==t0+20*ms);
    const uint32_t next=give(0,t0+30*ms);                  /* the GPU was without work in between */
    over(0,2,t0+31*ms);
    EXPECT(f.ran(next,&run) && run.since==t0+30*ms && run.done==t0+31*ms);
}

/* The page the clients map (NativeAdrenoABI.h) says what WaitFence with no timeout would say, or that it has to be asked. */
void fencePage()
{
    alignas(64) static NativeAdrenoAbiFencePage page;
    page={};
    NativeAdrenoRecoveryGate gate;
    Rig *rig=fresh(true,0,0xfffffff0u,true);
    uint32_t numbers[NativeAdrenoFenceLine::Rings]={};
    const auto give=[&](unsigned ring) {
        const uint64_t sequence=rig->line.issue();
        rig->line.placed(sequence,ring,++numbers[ring]);
        return uint32_t(sequence);
    };
    const auto poll=[&](uint32_t fence) {return NativeAdrenoAbiFencePoll(&page,fence);};
    EXPECT(NativeAdrenoAbiFencePoll(nullptr,1)==-1);
    rig->fence.setFencePage(&page,&gate.lost,&gate.recovering);
    EXPECT(page.magic==NativeAdrenoFencePageMagic && page.version==NativeAdrenoFencePageVersion && !page.reset && !page.flags);
    EXPECT(poll(0)==-1);
    EXPECT(poll(0xfffffff0u)==1 && poll(0xfffffff1u)==0);
    /* each fence interrupt moves it, over the wrap; a late look at an older fence does not move it back */
    for(unsigned i=0;i<15;++i)(void)give(0);
    finish(rig,0,15);
    EXPECT(page.retired==0xffffffffu && poll(2)==0);
    for(uint32_t i=1;i<=3;++i)EXPECT(give(0)==i);
    finish(rig,0,18);
    EXPECT(page.retired==3 && page.newest==3 && poll(0xffffffffu)==1 && poll(2)==1 && poll(4)==0);
    /* a fence from another round of the numbers is WaitFence's to judge */
    EXPECT(poll(3u-0x3fffffffu)==1 && poll(3u-0x40000000u)==-1);
    EXPECT(poll(3u+0x3fffffffu)==0 && poll(3u+0x40000000u)==-1);
    /* the rings finish in any order: between the oldest unfinished one and the newest finished one WaitFence knows */
    EXPECT(give(1)==4 && give(0)==5 && give(2)==6);
    finish(rig,0,19);
    EXPECT(page.retired==3 && page.newest==5 && poll(3)==1 && poll(4)==-1 && poll(5)==-1 && poll(6)==0);
    finish(rig,2,1);
    EXPECT(page.retired==3 && page.newest==6 && poll(4)==-1 && poll(6)==-1 && poll(7)==0);
    finish(rig,1,1);
    EXPECT(page.retired==6 && poll(4)==1 && poll(5)==1 && poll(6)==1 && poll(7)==0);
    /* a reset: 7 hung the GPU and is discarded, 8 runs again. 7 passes, so the number alone would call it complete. */
    EXPECT(give(1)==7 && give(0)==8);
    __atomic_store_n(&gate.recovering,1u,__ATOMIC_RELEASE);
    rig->fence.syncFencePage();
    EXPECT(page.flags==NativeAdrenoFenceFlagRecovering && poll(6)==-1 && poll(9)==-1);
    rig->fence.queueRestart();
    constexpr uint64_t Turn=UINT64_C(1)<<32;            /* the numbers began anew above */
    rig->line.settle();rig->line.waiting(Turn|8);rig->line.done(Turn|7);
    __atomic_store_n(&rig->finished[0],0u,__ATOMIC_RELEASE);
    numbers[0]=1;rig->line.placed(Turn|8,0,1);
    rig->fence.noteFenceReset(rig->line.lastSubmitted());
    EXPECT(gate.reopen([&] {rig->fence.clearLost();},[] {return 0u;})==0);
    rig->fence.syncFencePage();
    EXPECT(!page.flags && page.retired==7);
    EXPECT(give(3)==9 && poll(7)==-1 && poll(8)==-1 && poll(9)==0);
    finish(rig,3,1);
    EXPECT(poll(9)==-1);                                   /* 8 still runs */
    finish(rig,0,1);
    EXPECT(poll(7)==-1 && poll(9)==1);
    /* a lost device: from the shell's gate, and from the fence itself */
    __atomic_store_n(&gate.lost,1u,__ATOMIC_RELEASE);
    rig->fence.markLost();
    EXPECT(page.flags==NativeAdrenoFenceFlagLost && poll(9)==-1);
    (void)gate.reopen([&] {rig->fence.clearLost();},[] {return 0u;});
    rig->fence.syncFencePage();
    EXPECT(!page.flags && poll(9)==1);
    /* no fence interrupt any more: nothing moves the page in time, so it stops deciding */
    rig->irq.fallBack();
    EXPECT(page.flags==NativeAdrenoFenceFlagPolling && poll(9)==-1);
    rig->fence.setFencePage(nullptr);
}

/* A job is unfinished since a quarter of the range ago: 32 bits do not tell its neighbours' fences from new ones, and the page says nothing.
 * No interrupt here: its accounting would go through each of the billion fences that nobody gave. */
void fencePageStretched()
{
    alignas(64) static NativeAdrenoAbiFencePage page;
    page={};
    NativeAdrenoRecoveryGate gate;
    Rig *rig=fresh(true,0,0,true);
    rig->fence.setFencePage(&page,&gate.lost,&gate.recovering);
    CHECK(rig->line.issue()==1);
    rig->line.placed(1,1,1);
    rig->line.skip(0x3fffffff);rig->fence.syncFencePage();
    EXPECT(!page.flags && NativeAdrenoAbiFencePoll(&page,1)!=1);
    rig->line.skip(0x40000000);rig->fence.syncFencePage();
    EXPECT(page.flags==NativeAdrenoFenceFlagPolling && NativeAdrenoAbiFencePoll(&page,1)==-1);
    /* three quarters: retired has not stood still behind the flag, or it would call the newest fences over once the job ends */
    rig->line.skip(0xc0000100);rig->fence.syncFencePage();
    EXPECT(page.flags==NativeAdrenoFenceFlagPolling && page.retired==0xc0000100);
    /* its number comes again */
    rig->line.skip(0x100000000);
    CHECK(rig->line.issue()==0x100000001);
    rig->fence.syncFencePage();
    EXPECT(page.flags==NativeAdrenoFenceFlagPolling && NativeAdrenoAbiFencePoll(&page,1)==-1 && NativeAdrenoAbiFencePoll(&page,UINT32_MAX)==-1);
    rig->line.done(1);rig->fence.syncFencePage();
    EXPECT(!page.flags && NativeAdrenoAbiFencePoll(&page,1)==0 && NativeAdrenoAbiFencePoll(&page,UINT32_MAX)==1);
    rig->fence.setFencePage(nullptr);
}

/* Readers against 2000 jobs, five at a time that finish newest first, and a reset at every 16th: a discarded or unfinished job never
 * reads as complete. The recovery's order is native_adreno_recovery_begin's and _end's. */
void fencePageRacing()
{
    alignas(64) static NativeAdrenoAbiFencePage page;
    page={};
    static std::atomic<bool> over[2100];
    for(auto &o:over)o=false;
    NativeAdrenoRecoveryGate gate;
    Rig *rig=fresh(true,0,0,true);
    rig->fence.setFencePage(&page,&gate.lost,&gate.recovering);
    uint32_t numbers[NativeAdrenoFenceLine::Rings]={};
    std::atomic<uint32_t> issued{0};
    std::atomic<bool> done{false};
    std::atomic<unsigned> wrong{0},decided{0};
    std::thread readers[2];
    for(auto &reader:readers)reader=std::thread([&] {
        uint32_t f=1;
        while(!done.load(std::memory_order_acquire)) {
            const uint32_t last=issued.load(std::memory_order_acquire);
            if(!last)continue;
            f=f<last?f+1:last>40?last-40:1;
            if(NativeAdrenoAbiFencePoll(&page,f)!=1)continue;
            ++decided;
            if(!over[f].load(std::memory_order_acquire))++wrong;
        }
    });
    for(uint32_t seq=1;seq<=2000;) {
        if(seq%16) {
            /* the first and the fifth on one ring, the others on one each */
            uint32_t ring[5],number[5];
            for(unsigned i=0;i<5;++i) {
                CHECK(rig->line.issue()==seq+i);
                ring[i]=(seq+i)%4;number[i]=++numbers[ring[i]];
                rig->line.placed(seq+i,ring[i],number[i]);
                issued.store(seq+i,std::memory_order_release);
            }
            for(unsigned i=3;i;--i) {over[seq+i].store(true,std::memory_order_release);finish(rig,ring[i],number[i]);}
            over[seq].store(true,std::memory_order_release);over[seq+4].store(true,std::memory_order_release);
            finish(rig,ring[4],number[4]);
            seq+=5;
            if(seq==11)CHECK(waitFor(handshake_ms,[&] {return decided.load()>0;}));   /* the readers run by now */
            continue;
        }
        CHECK(rig->line.issue()==seq);
        issued.store(seq,std::memory_order_release);
        __atomic_store_n(&gate.recovering,1u,__ATOMIC_RELEASE);
        rig->fence.syncFencePage();
        rig->line.done(seq);
        rig->fence.noteFenceReset(seq);
        (void)gate.reopen([&] {rig->fence.clearLost();},[] {return 0u;});
        rig->fence.syncFencePage();
        ++seq;
    }
    done=true;
    for(auto &reader:readers)reader.join();
    EXPECT(!wrong.load());
    EXPECT(page.reset==2000 && NativeAdrenoAbiFencePoll(&page,2000)==-1);
    CHECK(rig->line.issue()==2001);
    rig->line.placed(2001,0,++numbers[0]);
    finish(rig,0,numbers[0]);
    EXPECT(NativeAdrenoAbiFencePoll(&page,2001)==1);
    rig->fence.setFencePage(nullptr);
}

/* The frame timeline: each pass tells the runs of numbers that passed in it, whichever rings had them, and none that did not. */
void ringsTimeline()
{
    struct Row {uint32_t done,before;};
    static std::vector<Row> rows;
    rows.clear();
    Rig *rig=fresh(true,0,0,true);
    a830TraceSink=[](uint32_t kind,uint32_t a,uint32_t b,uint32_t) {if(kind==kPianoTraceGpuRetire)rows.push_back({a,b});};
    /* 1 and 4 are the desktop's (ring 0), 2, 3 and 5 an application's (ring 1). */
    const struct {unsigned ring;uint32_t number;} jobs[]={{0,1},{1,1},{1,2},{0,2},{1,3}};
    for(uint32_t seq=1;seq<=5;++seq) {
        EXPECT(rig->line.issue()==seq);
        rig->line.placed(seq,jobs[seq-1].ring,jobs[seq-1].number);
        A830Fence::ringStamp(&rig->fence,seq,0);
    }
    finish(rig,1,2);                                   /* 2 and 3, with 1 still in the desktop's ring */
    a830HostRunCalls(true);
    EXPECT(rows.size()==1 && rows[0].done==3 && rows[0].before==1);
    __atomic_store_n(&rig->finished[1],3u,__ATOMIC_RELEASE);
    finish(rig,0,1);                                   /* 1 and 5 in one pass: two runs */
    a830HostRunCalls(true);
    EXPECT(rows.size()==3 && rows[1].done==1 && rows[1].before==UINT32_MAX && rows[2].done==5 && rows[2].before==4);
    finish(rig,0,2);
    a830HostRunCalls(true);
    EXPECT(rows.size()==4 && rows[3].done==4 && rows[3].before==3);
    CHECK(a830HostCallsIdle(1000));                    /* a retire call still reads the sink */
    a830TraceSink=nullptr;
}

int main()
{
    fencePage();
    fencePageStretched();
    fencePageRacing();
    basics();
    runs();
    runsOnRings();
    racingWakeups();
    noMmioWhileWaiting();
    missedInterruptWatchdog();
    newestLostAfterEarlierIrq();
    tripWakesIntoPolling();
    pollingWithoutInterrupt();
    displayWatch();
    wakeBeforeAccounting();
    interruptedReturnsTimeout();
    closingAndLost();
    ringsFinishInAnyOrder();
    ringsTimeline();
    recoveryGivesUpOne();
    watchdogShutdown();
    watchdogLooks();
    watchdogThreaded();
    retireKickWhileIrqOff();
    eventSliceAndCounters();
    pauseBounded();
    queueMeter();
    queueRacing();
    retirementWrap();
    queueRecheck();
    queueAttribution();
    queueAttributionRacing();
    queueAttributionEdges();
    frameTimes();
    cpTiming();
    a830HostRunCalls(true);
    a830HostShutdown();
    std::printf("PASS: CP-side timing: %u checks (every accounted framed seqno takes its slot's three stamps with the queue "
                "meter's stamp and the notice's time; a kernel seqno counts untimed; only a pass's newest seqno has a latency; "
                "a stampless job, a poll, the slot's wrap, a job given up; the window reads and resets from outside with the "
                "counter's relation kept; a misaligned view binds nothing)\n",timingChecks);
    std::printf("PASS: job attribution: %u cases (service from the later of stamp and previous completion, external time ahead of "
                "each render-server job without what the oldest had run by its stamp, n4 above 4 ms, external jobs and busy time, "
                "several completions under one interrupt (fw high with the external job first, low behind the render server's), kernel "
                "work ahead, more than 63 ahead, 128 or more ahead and a stampless job ahead unknown, a recovery, context entries, polled "
                "periods, a caller's clock older than the last pass, the frame ledger's totals per process, 20000 completions by kind raced by three accountants)\n",
                attributionCases);
    std::printf("PASS: queue meter: %u cases (stamps and ring depth, completions accounted once from the top half, a waiter "
                "or the polled take, average/maximum/16 ms counts per period, 40-bit stamp clock, 64 stamps with missed "
                "ones counted, a recovery, the accountant's second pass with a fresh clock for a completion that came during "
                "its pass, 20000 completions raced by three accountants with nobody calling after the last)\n",queueCases);
    std::printf("PASS: A830Fence %u checks: 3000 racing interrupt wakeups without a lost one, timeout, interrupted -> Timeout, "
                "closing -> Aborted, lost -> NotResponding, no MMIO and no timer slice while waiting with 332 on (W-025), the watchdog's missed "
                "fence interrupt (waiters woken, counted, retire kicked), a storm trip wakes waiters into polling, a "
                "still ring is no hang here, four rings finishing in any order, a recovery that gives up one job\n",checks);
    return 0;
}
