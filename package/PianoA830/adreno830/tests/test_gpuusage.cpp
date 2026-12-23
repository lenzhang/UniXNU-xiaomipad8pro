/* SPDX-License-Identifier: MIT */
/* W-097 (UniXNU-piano 2026-12-23): the GPU usage Activity Monitor shows, over the real VM, ring and execbuf code and two software
 * register peers (the fixture of test_retire_race.cpp). The CP-side timing slots (A830CpTiming.h) are written here as the CP writes
 * them (three stamps, then the seqno tag); the submit object charges each retiring job's start -> done span to the connection
 * status that submitted it (NativeAdrenoSubmit::chargeLocked), and NativeAdrenoUsage.h turns that into the registry figures.
 *   1. the span of one slot: exact ticks and nanoseconds, the tag, the order, the 48-bit wrap, the 10 s limit;
 *   2. the accounting at a retire (the interrupt's retireCompleted, a fenced wait, a teardown's waitRange): per owner, monotonic,
 *      untimed jobs counted apart (no stamps, stamps out of order, no slots attached), nothing for a job without an owner;
 *   3. a slot the CP reuses: a job 63 or more seqnos behind the newest issued counts untimed (also across the fence's rollover hole);
 *   4. fault recovery: jobs a recovery drops count untimed and add no time; the culprit of a replaying recovery too; a replayed job
 *      is charged its replay's span;
 *   5. a client's death: its jobs keep charging its status until they retire, its status can then be deleted and no later job (its
 *      job slot reused, a poisoned commit there, a recovery) touches it (the sanitizers);
 *   6. Device Utilization % (nativeadrenousage::Utilization) and the refresh limit (Due);
 *   7. the published figures against the readers: SafeEjectGPU's apps_under_service (IOAccelSubmitter2 path) and Activity Monitor's
 *      per-process GPU % and GPU Time, from the keys and values the kernel publishes;
 *   8. submit, the CP, the retire and a registry reader racing on real threads (also built with -fsanitize=thread).
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp NativeAdrenoSubmit.cpp Adreno830Status.cpp */
#include "XnuMemoryFixture.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoUsage.h"
#include "NativeAdrenoKopt.h"
#include "Adreno830Status.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
#define SMMU_BYTES 0x40000
#define CB 0x22000
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out)
{CHECK(out);*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{
    CHECK(mapping && bytes && !(((uintptr_t)mapping|bytes)&4095));
    CHECK(op==NativeAdrenoClean || op==NativeAdrenoCleanInvalidate || op==NativeAdrenoInvalidate);
    ++fixture.cache_calls;
    return fixture.cache_calls==fixture.cache_fail_call?kIOReturnIOError:kIOReturnSuccess;
}
/* SMMUv2 register peer: 32- and 64-bit accesses (the kit writes TLBIVA and the 64-bit context registers whole). */
static uint32_t mmio[SMMU_BYTES/4];
static struct {unsigned calls,fail_call,after;} mf;
static ArmSmmu4KIo smmuio;
static ArmSmmu4KStreamState streams;
static ArmSmmu4KStream routes[2]={{2,0},{4,1}};
static ArmSmmu4KStreamResult route_result;
static ArmSmmu4KContextConfig context;
static ArmSmmu4KContextImage context_image;
static int mevent(void){return ++mf.calls==mf.fail_call;}
static int mread32(void *c,size_t at,uint32_t *v)
{CHECK(c==&mf && at%4==0 && at<=SMMU_BYTES-4);if(mevent())return 1;*v=mmio[at/4];return 0;}
static int mread64(void *c,size_t at,uint64_t *v)
{CHECK(c==&mf && at%8==0 && at<=SMMU_BYTES-8);if(mevent())return 1;std::memcpy(v,mmio+at/4,8);return 0;}
static int mwrite32(void *c,size_t at,uint32_t v)
{CHECK(c==&mf && at%4==0 && at<=SMMU_BYTES-4);int f=mevent();if(f && !mf.after)return 1;mmio[at/4]=v;return f;}
static int mwrite64(void *c,size_t at,uint64_t v)
{CHECK(c==&mf && at%8==0 && at<=SMMU_BYTES-8);int f=mevent();if(f && !mf.after)return 1;std::memcpy(mmio+at/4,&v,8);return f;}
static int mbarrier(void *c){CHECK(c==&mf);return mevent();}
/* CP register peer. The memptrs page is fencemem: [0] the BR read pointer shadow (ring room), [1] the completed fence. */
struct CpPeer {
    std::vector<uint32_t> regs;
    std::vector<uint32_t> writes;
    unsigned publish=0,acquire=0,barriers=0,fail_publish=0;
    CpPeer():regs(0x10000,0){}
};
static CpPeer cp;
static uint64_t clock_us=0;
static unsigned idles=0;
static int cwrite(void *c,uint32_t reg,uint32_t v)
{CHECK(c==&cp && reg<cp.regs.size());cp.regs[reg]=v;cp.writes.push_back(reg);return 0;}
static int cread(void *c,uint32_t reg,uint32_t *v)
{CHECK(c==&cp && v && reg<cp.regs.size());*v=cp.regs[reg];return 0;}
static int cbarrier(void *c){CHECK(c==&cp);++cp.barriers;return 0;}
static int cpublish(void *c,const volatile uint32_t *w,size_t bytes)
{CHECK(c==&cp && w && bytes && bytes<=32768 && !(bytes&3));++cp.publish;return cp.publish==cp.fail_publish;}
static int cacquire(void *c,volatile uint32_t *w,size_t bytes)
{CHECK(c==&cp && w && bytes>=8 && bytes<=4096);++cp.acquire;return 0;}
static uint64_t cnow(void *c){CHECK(c==&cp);return clock_us;}
static int cidle(void *c){CHECK(c==&cp);clock_us+=1000;++idles;return 0;}
struct Path {
    NativeAdrenoMemory tables,object;
    ArmSmmu4KLiveArena arena;
    ArmSmmu4KLiveState state{};
    ArmSmmu4KLiveVisibility visibility;
    NativeAdrenoVm vm;
    NativeAdrenoRing ring;
    NativeAdrenoSubmit submit;
    uint64_t handle=0;
};
static uint32_t ringmem[8192],fencemem[1024];
static NativeAdrenoRingIo ringio{&cp,cwrite,cread,cbarrier,nullptr,nullptr,nullptr};
static NativeAdrenoRingCache ringcache{&cp,cpublish,cacquire};
static NativeAdrenoRingClock ringclock{&cp,cnow,cidle};
static void smmuReset(void)
{
    std::memset(mmio,0,sizeof(mmio));mf={};streams=(ArmSmmu4KStreamState){};
    smmuio=(ArmSmmu4KIo){&mf,SMMU_BYTES,mread32,mread64,mwrite32,mwrite64,mbarrier};
    mmio[0x20/4]=(1u<<30)|(1u<<27)|(4u<<9)|8;
    mmio[0x24/4]=0x40000010;mmio[0x28/4]=0x1433;mmio[0]=0x436;
    for(unsigned i=0;i<8;++i)mmio[(0xc00+4*i)/4]=0x20000;
    mmio[0x800/4]=1u<<31|9;mmio[0xc00/4]=3;
}
static int exposed(Path &p)
{
    smmuReset();cp=CpPeer{};clock_us=0;idles=0;
    std::memset(ringmem,0xef,sizeof(ringmem));std::memset(fencemem,0,sizeof(fencemem));
    if(p.tables.allocate(32*4096,40,true,32*4096))return kIOReturnNoMemory;
    if(NativeAdrenoPrepareSmmuMemory(&p.tables,32,40,0x800000,65536,0,16,&p.arena,&p.state,&p.visibility))
        return kIOReturnBadArgument;
    context=(ArmSmmu4KContextConfig){.lower=&p.arena.config,.lower_tables=&p.state.tables,
        .id0=mmio[0x20/4],.id2=mmio[0x28/4],.asid=1,.coherent_walk=1,
        .stall_on_fault=0,.continue_after_fault=1};
    ArmSmmu4KContextConfig actual=context;
    CHECK(ArmSmmu4KEncodeContext(&actual,&context_image)==ArmSmmu4KSuccess);
    mmio[0x1008/4]=context_image.cbar;mmio[0x1808/4]=context_image.cba2r;
    mmio[CB/4]=context_image.sctlr;mmio[(CB+0x10)/4]=context_image.tcr2;mmio[(CB+0x30)/4]=context_image.tcr;
    std::memcpy(mmio+(CB+0x20)/4,&context_image.ttbr0,8);
    std::memcpy(mmio+(CB+0x28)/4,&context_image.ttbr1,8);
    mmio[(CB+0x38)/4]=context_image.mair0;
    if(ArmSmmu4KAttachStreams(&smmuio,&streams,routes,2,2,&context,&route_result))return kIOReturnBadArgument;
    NativeAdrenoVmRegion lower={&p.tables,&p.arena,&p.state};
    if(p.vm.attach(&smmuio,&context,&streams,&lower,nullptr,32,1000))return kIOReturnBadArgument;
    p.vm.setFenceSource(&fencemem[1]);
    if(p.object.allocate(8192,40,false,8192))return kIOReturnNoMemory;
    if(p.object.makeWriteCombined())return kIOReturnNoMemory;
    if(p.vm.map(&p.object,0,0x800000,3,0,2,&p.handle))return kIOReturnBadArgument;
    if(p.ring.attach(&ringio,&ringcache,ringmem,sizeof(ringmem),0x100000,fencemem,sizeof(fencemem),0x108000))
        return kIOReturnBadArgument;
    return p.submit.attach(&p.vm,&p.ring);
}
/* The CP finished everything up to fence and consumed the ring up to the last WPTR (memptrs as the CP publishes it). */
static void complete(uint32_t fence)
{
    __atomic_store_n(&fencemem[0],cp.regs[0x0807],__ATOMIC_RELEASE);
    __atomic_store_n(&fencemem[1],fence,__ATOMIC_RELEASE);
}
static void teardown(Path &p)
{
    CHECK(p.submit.outstanding()==0 && p.submit.detach()==kIOReturnSuccess);
    CHECK(!p.ring.outstanding() || p.ring.wait(p.ring.lastSubmitted(),&ringclock,0,nullptr)==NativeAdrenoRingFenceComplete);
    CHECK(p.ring.detach()==kIOReturnSuccess);
    CHECK(p.vm.unmap(p.handle)==kIOReturnSuccess && p.vm.detach()==kIOReturnSuccess);
    CHECK(ArmSmmu4KFaultStreams(&smmuio,&streams,&route_result)==ArmSmmu4KSuccess);
    CHECK(p.object.release()==kIOReturnSuccess);
    CHECK(p.tables.retireAfterQuiescence()==kIOReturnSuccess && p.tables.release()==kIOReturnSuccess);
}

/* The CP-side timing slots (the kernel scratch page's 64 x 32 bytes; here a host array), written as the CP does: the three
 * counter stamps (CP_REG_TO_MEM, 64-bit), the seqno tag last (CP_MEM_WRITE). */
namespace ct=a830cptiming;
alignas(8) static uint32_t slots[ct::Slots*ct::SlotWords];
static uint32_t *slotOf(uint32_t seq) {return slots+ct::SlotWords*(seq&(ct::Slots-1));}
static void stamps(uint32_t seq,uint64_t start,uint64_t end,uint64_t done)
{
    uint32_t *s=slotOf(seq);
    __atomic_store_n(reinterpret_cast<uint64_t *>(s+ct::StartWord),start,__ATOMIC_RELAXED);
    __atomic_store_n(reinterpret_cast<uint64_t *>(s+ct::EndWord),end,__ATOMIC_RELAXED);
    __atomic_store_n(reinterpret_cast<uint64_t *>(s+ct::DoneWord),done,__ATOMIC_RELAXED);
}
static void tag(uint32_t seq) {__atomic_store_n(slotOf(seq)+ct::TagWord,seq,__ATOMIC_RELEASE);}
/* A whole timed submission: start at `start`, `ticks` long, its user words issued halfway. */
static void ran(uint32_t seq,uint64_t start,uint64_t ticks) {stamps(seq,start,start+ticks/2,start+ticks);tag(seq);}

/* The recovery's range set, whatever the submit object calls its type (a mask, or the set of W-091's places). */
template<class> struct ArgOf;
template<class R,class C,class A> struct ArgOf<R (C::*)(A)> {using type=std::remove_pointer_t<A>;};
using Ranges=ArgOf<decltype(&NativeAdrenoSubmit::recover)>::type;

/* One 1-IB job of client range `range` (its first queue), context ctx, submitted for owner. */
static IOReturn job(Path &p,uint32_t range,const NativeAdrenoStatus *owner,uint32_t *fence,uint32_t ctx=0)
{
    NativeAdrenoSubmitBuffer buffer{p.handle,0x800000,256};
    *fence=0;
    return p.submit.submit(&buffer,1,range*NativeAdrenoSubmitRangeQueues,fence,nullptr,ctx,NativeAdrenoRingSourceExternal
#ifdef ADRENO830_MACOS
        ,nullptr
#endif
        ,owner);
}
static constexpr uint64_t ns(uint64_t ticks) {return ct::TicksToNs(ticks);}

/* 1. The span of one slot. */
static unsigned spanCases()
{
    unsigned checks=0;
    std::memset(slots,0,sizeof slots);
    uint64_t ticks=0;
    CHECK(ct::TicksToNs(192)==10000 && ct::TicksToNs(19200000)==1000000000ull && ct::TicksToNs(1)==52);++checks;
    ran(5,1000,1920);
    CHECK(ct::Busy(slots,5,&ticks) && ticks==1920 && ns(ticks)==100000);++checks;
    CHECK(!ct::Busy(slots,69,&ticks) && !ct::Busy(slots,6,&ticks) && !ct::Busy(nullptr,5,&ticks) && !ct::Busy(slots,5,nullptr));++checks;
    stamps(5,1000,3000,2000);   /* end after done: not a span */
    CHECK(!ct::Busy(slots,5,&ticks));++checks;
    stamps(5,3000,3500,2000);   /* done before start: wraps to ~2^48 ticks, far past the limit */
    CHECK(!ct::Busy(slots,5,&ticks));++checks;
    stamps(5,ct::kCounterMask-99,ct::kCounterMask-49,92);   /* across the 48-bit wrap */
    CHECK(ct::Busy(slots,5,&ticks) && ticks==192);++checks;
    stamps(5,uint64_t(0xabcd)<<48|1000,uint64_t(0x1234)<<48|1500,2920);   /* bits above the counter's 48 are not the counter's */
    CHECK(ct::Busy(slots,5,&ticks) && ticks==1920);++checks;
    const uint64_t limit=uint64_t(ct::CounterHz)*ct::LimitSeconds;
    stamps(5,0,0,limit);
    CHECK(!ct::Busy(slots,5,&ticks));++checks;
    stamps(5,0,0,limit-1);
    CHECK(ct::Busy(slots,5,&ticks) && ticks==limit-1);++checks;
    return checks;
}

/* 2. The accounting at a retire. */
static unsigned retireCases()
{
    unsigned checks=0;
    Path p;CHECK(exposed(p)==kIOReturnSuccess);
    std::memset(slots,0,sizeof slots);
    p.submit.attachTiming(slots);
    NativeAdrenoStatus a,b;
    uint32_t fa=0,fb=0;
    CHECK(job(p,1,&a,&fa,11)==kIOReturnSuccess && job(p,2,&b,&fb,12)==kIOReturnSuccess && fa==1 && fb==2);
    ran(fa,1000,1920);ran(fb,3000,192);
    CHECK(!a.gpuNs() && !b.gpuNs());++checks;   /* nothing before the retire */
    complete(fb);
    CHECK(p.submit.retireCompleted()==kIOReturnSuccess);
    CHECK(a.gpuNs()==100000 && b.gpuNs()==10000 && !a.untimed() && !b.untimed());++checks;
    /* A fenced wait retires and charges the same way; the figure only grows. */
    uint32_t f=0;
    CHECK(job(p,1,&a,&f,11)==kIOReturnSuccess);
    ran(f,5000,384);complete(f);
    CHECK(p.submit.wait(f,&ringclock,0,&a)==kIOReturnSuccess && a.gpuNs()==120000);++checks;
    /* A teardown's waitRange retires through the same pass. */
    CHECK(job(p,2,&b,&f,12)==kIOReturnSuccess);
    ran(f,6000,1920);complete(f);
    CHECK(p.submit.waitRange(2*NativeAdrenoSubmitRangeQueues,NativeAdrenoSubmitRangeQueues,&ringclock,0,12)==kIOReturnSuccess);
    CHECK(b.gpuNs()==110000);++checks;
    /* No stamps (the slot holds another seqno's tag): untimed, no time. */
    CHECK(job(p,1,&a,&f,11)==kIOReturnSuccess);
    complete(f);
    CHECK(p.submit.retireCompleted()==kIOReturnSuccess && a.untimed()==1 && a.gpuNs()==120000);++checks;
    /* Stamps out of order (end after done): untimed. */
    CHECK(job(p,1,&a,&f,11)==kIOReturnSuccess);
    stamps(f,100,900,500);tag(f);complete(f);
    CHECK(p.submit.retireCompleted()==kIOReturnSuccess && a.untimed()==2 && a.gpuNs()==120000);++checks;
    /* A job without an owner (a kernel connection's): nobody is charged. */
    CHECK(job(p,3,nullptr,&f)==kIOReturnSuccess);
    ran(f,7000,1920);complete(f);
    CHECK(p.submit.retireCompleted()==kIOReturnSuccess && a.gpuNs()==120000 && b.gpuNs()==110000 && a.untimed()==2 && !b.untimed());
    ++checks;
    /* Without timing slots every job counts untimed. */
    p.submit.attachTiming(nullptr);
    CHECK(job(p,2,&b,&f,12)==kIOReturnSuccess);
    ran(f,8000,192);complete(f);
    CHECK(p.submit.retireCompleted()==kIOReturnSuccess && b.untimed()==1 && b.gpuNs()==110000);++checks;
    p.submit.attachTiming(slots);
    /* The last submission's time is the publish shell's (one mach time per accepted submission): a store, the newest wins. */
    CHECK(!a.submitted());a.noteSubmitted(77);a.noteSubmitted(78);
    CHECK(a.submitted()==78);++checks;
    teardown(p);
    return checks;
}

/* 3. A slot the CP reuses (seq and seq + 64 share one; across the fence's rollover, which skips 0, seq and seq + 63): a job 63 or
 * more seqnos behind the newest issued counts untimed. Kernel submissions (no job slot, no owner) fill the seqnos between. */
static void kernelUpTo(Path &p,uint32_t last)
{
    static const uint32_t nop[1]={0x70100000u};   /* CP_NOP, no payload */
    uint32_t f=0;
    do CHECK(p.ring.submit(nop,1,&f)==kIOReturnSuccess);
    while(f!=last);
}
static unsigned reuseCases()
{
    unsigned checks=0;
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        std::memset(slots,0,sizeof slots);
        p.submit.attachTiming(slots);
        NativeAdrenoStatus x,y,w,z;
        uint32_t f=0;
        CHECK(job(p,1,&x,&f)==kIOReturnSuccess && f==1);
        CHECK(job(p,2,&y,&f)==kIOReturnSuccess && f==2);
        CHECK(job(p,3,&w,&f)==kIOReturnSuccess && f==3);
        kernelUpTo(p,64);
        CHECK(job(p,4,&z,&f)==kIOReturnSuccess && f==65);
        for(uint32_t s=1;s<=3;++s)ran(s,uint64_t(s)*1000,100);
        /* The CP passed fence 64 and stands in 65: its three stamps are in slot 1, the tag there is still fence 1's. */
        stamps(65,90000,90050,90777);
        complete(64);
        CHECK(p.submit.retireCompleted()==kIOReturnSuccess && p.submit.outstanding()==1);
        CHECK(x.untimed()==1 && !x.gpuNs());++checks;   /* 64 behind: its slot is 65's now */
        CHECK(y.untimed()==1 && !y.gpuNs());++checks;   /* 63 behind: the rollover's margin */
        CHECK(!w.untimed() && w.gpuNs()==ns(100));++checks;   /* 62 behind: its own */
        tag(65);complete(65);
        CHECK(p.submit.retireCompleted()==kIOReturnSuccess && z.gpuNs()==ns(777) && !z.untimed());++checks;
        teardown(p);
    }
    /* Across the rollover: 0xffffffc1 and 1 share slot 1, 63 seqnos apart. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        p.ring.seedFence(0xffffffc0u);
        std::memset(slots,0,sizeof slots);
        p.submit.attachTiming(slots);
        NativeAdrenoStatus x,w,y;
        uint32_t f=0;
        CHECK(job(p,1,&x,&f)==kIOReturnSuccess && f==0xffffffc1u);
        CHECK(job(p,2,&w,&f)==kIOReturnSuccess && f==0xffffffc2u);
        kernelUpTo(p,0xffffffffu);
        CHECK(job(p,3,&y,&f)==kIOReturnSuccess && f==1);
        ran(0xffffffc1u,1000,100);ran(0xffffffc2u,2000,200);
        stamps(1,5000,5100,5555);   /* the CP stands in fence 1: slot 1 has its stamps and 0xffffffc1's tag */
        complete(0xffffffffu);
        CHECK(p.submit.retireCompleted()==kIOReturnSuccess && p.submit.outstanding()==1);
        CHECK(x.untimed()==1 && !x.gpuNs());++checks;
        CHECK(!w.untimed() && w.gpuNs()==ns(200));++checks;   /* 62 behind across the hole */
        tag(1);complete(1);
        CHECK(p.submit.retireCompleted()==kIOReturnSuccess && y.gpuNs()==ns(555) && !y.untimed());++checks;
        teardown(p);
    }
    return checks;
}

/* 4. Fault recovery. */
static uint32_t replayStore[NativeAdrenoSubmitReplayStoreWords];
static unsigned recoveryCases()
{
    unsigned checks=0;
    /* The dropping recovery (recover(): the CP restarted at the newest fence): every job in flight counts untimed, none adds time. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        std::memset(slots,0,sizeof slots);
        p.submit.attachTiming(slots);
        NativeAdrenoStatus a;
        uint32_t f1=0,f2=0,f3=0;
        CHECK(job(p,1,&a,&f1,5)==kIOReturnSuccess && job(p,2,&a,&f2,5)==kIOReturnSuccess && job(p,3,&a,&f3,5)==kIOReturnSuccess);
        ran(f1,1000,1920);
        stamps(f2,4000,4100,0);   /* the hang: fence 2 started, never done, its tag never written */
        complete(f1);
        CHECK(p.submit.retireCompleted()==kIOReturnSuccess && a.gpuNs()==ns(1920));
        Ranges ranges{};
        CHECK(p.submit.halt(&ranges)==kIOReturnSuccess);
        uint32_t last=0;
        CHECK(p.ring.recover(&last)==kIOReturnSuccess && last==f3);
        CHECK(p.submit.recover(&ranges)==kIOReturnSuccess && p.submit.outstanding()==0);
        CHECK(a.untimed()==2 && a.gpuNs()==ns(1920));++checks;
        p.submit.resume();
        teardown(p);
    }
    /* The replaying recovery: the job the CP passed is charged, the culprit counts untimed, an innocent job is replayed with its own
     * fence and charged its replay's span (its first run left only a start stamp). */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        std::memset(slots,0,sizeof slots);
        p.submit.attachTiming(slots);
        CHECK(p.submit.attachReplayStore(replayStore,NativeAdrenoSubmitReplayStoreWords)==kIOReturnSuccess);
        NativeAdrenoStatus passed,culprit,innocent;
        uint32_t f=0;
        CHECK(job(p,0,&passed,&f,5)==kIOReturnSuccess && f==1);
        CHECK(job(p,3,&culprit,&f,8)==kIOReturnSuccess && f==2);
        CHECK(job(p,5,&innocent,&f,9)==kIOReturnSuccess && f==3);
        ran(1,1000,384);
        stamps(2,2000,2100,0);
        complete(1);   /* the CP stands in fence 2 */
        Ranges ranges{};uint32_t oldest=0;
        CHECK(p.submit.halt(&ranges,&oldest)==kIOReturnSuccess && oldest==3);
        NativeAdrenoSubmitPlan plan{};
        CHECK(p.submit.plan(true,&plan)==kIOReturnSuccess && plan.mode==NativeAdrenoSubmitPlanReplay && plan.culprit_fence==2);
        CHECK(passed.gpuNs()==ns(384) && !passed.untimed());++checks;   /* the plan retires what the CP passed */
        uint32_t last=0,replayed=0;
        CHECK(p.ring.recover(&last,&plan.restart)==kIOReturnSuccess && last==3);
        CHECK(p.submit.replay(&replayed)==kIOReturnSuccess && replayed==1 && p.submit.outstanding()==1);
        CHECK(culprit.untimed()==1 && !culprit.gpuNs());++checks;
        p.submit.resume();
        ran(3,9000,1920);complete(3);   /* the replay ran */
        CHECK(p.submit.retireCompleted()==kIOReturnSuccess && innocent.gpuNs()==ns(1920) && !innocent.untimed());++checks;
        CHECK(p.submit.attachReplayStore(nullptr,0)==kIOReturnSuccess);
        teardown(p);
    }
    return checks;
}

/* 5. A client's death. */
static unsigned deathCases()
{
    unsigned checks=0;
    Path p;CHECK(exposed(p)==kIOReturnSuccess);
    std::memset(slots,0,sizeof slots);
    p.submit.attachTiming(slots);
    auto *dead=new NativeAdrenoStatus;
    NativeAdrenoStatus other,next;
    uint32_t fd=0,fo=0,f=0;
    CHECK(job(p,4,dead,&fd,40)==kIOReturnSuccess && job(p,5,&other,&fo,50)==kIOReturnSuccess);
    /* The connection closes with its job in flight: its teardown's wait gives up (the publish shell keeps the core as an orphan). */
    CHECK(p.submit.waitRange(4*NativeAdrenoSubmitRangeQueues,NativeAdrenoSubmitRangeQueues,&ringclock,0,40)==kIOReturnTimeout);
    ran(fd,1000,1920);ran(fo,4000,192);complete(fo);
    /* The orphan's sweep (reapOrphans: releaseAll's zero-timeout waitRange) retires it, charging the closed connection's status. */
    CHECK(p.submit.waitRange(4*NativeAdrenoSubmitRangeQueues,NativeAdrenoSubmitRangeQueues,&ringclock,0,40)==kIOReturnSuccess);
    CHECK(dead->gpuNs()==ns(1920) && other.gpuNs()==ns(192));++checks;
    delete dead;   /* what reapOrphans does once releaseAll succeeded */
    /* The job slot of range 4 serves the next connection there: only its status is charged. */
    for(unsigned i=0;i<10;++i) {
        CHECK(job(p,4,&next,&f,41)==kIOReturnSuccess);
        ran(f,10000+i*1000,192);complete(f);
        CHECK(p.submit.retireCompleted()==kIOReturnSuccess);
    }
    CHECK(next.gpuNs()==10*ns(192) && !next.untimed());++checks;
    /* A poisoned commit in that slot (no fence, no owner) and the recovery that drops it charge nobody. */
    cp.fail_publish=cp.publish+1;
    CHECK(job(p,4,&next,&f,41)==kIOReturnIOError && !f && p.submit.poisoned() && p.submit.outstanding()==1);
    Ranges ranges{};uint32_t last=0;
    CHECK(p.submit.halt(&ranges)==kIOReturnSuccess);
    CHECK(p.ring.recover(&last)==kIOReturnSuccess && p.submit.recover(&ranges)==kIOReturnSuccess && p.submit.outstanding()==0);
    p.submit.resume();
    CHECK(next.gpuNs()==10*ns(192) && !next.untimed());++checks;
    teardown(p);
    return checks;
}

/* 6. Device Utilization % and the refresh limit. */
static unsigned utilizationCases()
{
    using nativeadrenousage::Utilization;
    constexpr uint64_t ms=nativeadrenousage::kMsNs;
    unsigned checks=0;
    Utilization u;
    CHECK(u.sample(10000*ms,0,455)==46 && !u.lastFromRing());++checks;   /* the first read: the governor's last 100 ms */
    CHECK(u.sample(11000*ms,500*ms,0)==50 && u.lastFromRing());++checks;   /* a reader once a second gets its own second */
    CHECK(u.sample(12000*ms,750*ms,0)==25);++checks;
    CHECK(u.sample(12300*ms,850*ms,999)==27);++checks;   /* a reader in between: 0.9 s or more back ([11 s, 12.3 s]: 350 / 1300) */
    CHECK(u.sample(13000*ms,950*ms,999)==20);++checks;   /* the once-a-second reader still gets [12 s, 13 s]: 12.3 s is too young */
    CHECK(u.sample(13050*ms,951*ms,0)==19);++checks;   /* within a step of the last (no checkpoint): [12 s, 13.05 s], 201 / 1050 */
    CHECK(u.sample(14000*ms,1950*ms,0)==100);++checks;   /* busy all the way (clamped at 100) */
    CHECK(u.sample(14000*ms+1,4000*ms,0)==100);++checks;   /* a busy past the span is clamped, never above 100 */
    CHECK(u.sample(21000*ms,4000*ms,123)==12 && !u.lastFromRing());++checks;   /* every usable checkpoint older than 5 s */
    CHECK(u.sample(22000*ms,4500*ms,0)==50 && u.lastFromRing());++checks;
    CHECK(u.sample(23000*ms,100*ms,777)==78 && !u.lastFromRing());++checks;   /* the busy went back (a new governor): over again */
    CHECK(u.sample(24000*ms,600*ms,0)==50);++checks;
    CHECK(Utilization::Percent(1,3)==33 && Utilization::Percent(2,3)==67 && Utilization::Percent(5,0)==0 &&
          Utilization::Percent(1,200)==1 && Utilization::Percent(1,201)==0);++checks;
    uint64_t at=0;
    CHECK(nativeadrenousage::Due(&at,1000*ms) && at==1000*ms);++checks;
    CHECK(!nativeadrenousage::Due(&at,1099*ms) && at==1000*ms);++checks;
    CHECK(nativeadrenousage::Due(&at,1100*ms) && at==1100*ms);++checks;
    CHECK(nativeadrenousage::Due(&at,900*ms) && at==900*ms);++checks;   /* a clock behind the last refresh refreshes */
    return checks;
}

/* 7. The published figures against their readers. */
struct Entry {
    std::vector<std::string> classes;   /* the class chain, as IOObjectConformsTo walks it */
    std::string creator;                /* IOUserClientCreator: IOCopyLogNameForPID's "pid %d, " + the process name */
    std::map<std::string,uint64_t> numbers;
};
static bool conforms(const Entry &e,const char *name)
{
    for(const auto &c:e.classes)if(c==name)return true;
    return false;
}
struct App {uint64_t gpu=0,last=0;};
/* SafeEjectGPU apps_under_service (27.3): the IOGPUDeviceUserClient and IOAccelDevice2 paths first, then IOAccelSubmitter2's: the
 * creator scanned "pid %lu, %[^\n]" (both fields), the reader's own pid skipped, accumulatedGPUTime summed and lastSubmittedTime
 * the newest per pid, a missing key 0. */
static std::map<unsigned long,App> appsUnderService(const std::vector<Entry> &children,unsigned long self)
{
    std::map<unsigned long,App> apps;
    for(const auto &e:children) {
        if(conforms(e,"IOGPUDeviceUserClient") || conforms(e,"IOAccelDevice2") || !conforms(e,"IOAccelSubmitter2"))continue;
        unsigned long pid=0;char name[256];
        if(std::sscanf(e.creator.c_str(),"pid %lu, %255[^\n]",&pid,name)!=2 || pid==self)continue;
        const auto gpu=e.numbers.find("accumulatedGPUTime"),last=e.numbers.find("lastSubmittedTime");
        App &app=apps[pid];
        app.gpu+=gpu==e.numbers.end()?0:gpu->second;
        const uint64_t when=last==e.numbers.end()?0:last->second;
        if(when>app.last)app.last=when;
    }
    return apps;
}
static Entry client(int pid,const char *name,const NativeAdrenoStatus &status)
{
    Entry e{{"AGXDeviceUserClient",nativeadrenousage::kSubmitterClass,"IOUserClient","IOService"},{},{}};
    char creator[64];
    std::snprintf(creator,sizeof creator,"pid %d, %s",pid,name);
    e.creator=creator;
    nativeadrenousage::ClientProperties(status,[&](const char *key,uint64_t value) {e.numbers[key]=value;});
    return e;
}
static unsigned readerCases()
{
    unsigned checks=0;
    /* The names, byte for byte, as the 27.3 SafeEjectGPU binary has them. */
    CHECK(!std::strcmp(nativeadrenousage::kPerformanceStatistics,"PerformanceStatistics") &&
          !std::strcmp(nativeadrenousage::kDeviceUtilization,"Device Utilization %") &&
          !std::strcmp(nativeadrenousage::kAccumulatedGpuTime,"accumulatedGPUTime") &&
          !std::strcmp(nativeadrenousage::kLastSubmittedTime,"lastSubmittedTime") &&
          !std::strcmp(nativeadrenousage::kSubmitterClass,"IOAccelSubmitter2"));++checks;
    CHECK(nativeadrenousage::clientKey("accumulatedGPUTime") && nativeadrenousage::clientKey("lastSubmittedTime") &&
          !nativeadrenousage::clientKey("accumulatedGPUTim") && !nativeadrenousage::clientKey("lastSubmittedTimes") &&
          !nativeadrenousage::clientKey(nullptr) && nativeadrenousage::keyIs("PerformanceStatistics","PerformanceStatistics") &&
          !nativeadrenousage::keyIs("Performance","PerformanceStatistics"));++checks;
    /* Three connections of two processes, charged by the real submit and retire path. */
    Path p;CHECK(exposed(p)==kIOReturnSuccess);
    std::memset(slots,0,sizeof slots);
    p.submit.attachTiming(slots);
    NativeAdrenoStatus ws1,ws2,maps;
    const auto second=[&](uint64_t ws1Ticks,uint64_t ws2Ticks,uint64_t mapsTicks,uint64_t mach) {
        uint32_t f=0;
        CHECK(job(p,0,&ws1,&f,1)==kIOReturnSuccess);ran(f,1000,ws1Ticks);ws1.noteSubmitted(mach);
        CHECK(job(p,1,&ws2,&f,2)==kIOReturnSuccess);ran(f,1000,ws2Ticks);ws2.noteSubmitted(mach+5);
        CHECK(job(p,2,&maps,&f,3)==kIOReturnSuccess);ran(f,1000,mapsTicks);maps.noteSubmitted(mach+9);
        complete(f);
        CHECK(p.submit.retireCompleted()==kIOReturnSuccess);
    };
    const auto table=[&] {
        return std::vector<Entry>{client(100,"WindowServer",ws1),client(100,"WindowServer",ws2),client(200,"Maps",maps),
            client(300,"Activity Monitor",maps)};   /* the reader's own connection: skipped */
    };
    second(1920,960,5760,24000000);
    const auto first=appsUnderService(table(),300);
    CHECK(first.size()==2 && first.at(100).gpu==ns(1920)+ns(960) && first.at(200).gpu==ns(5760));++checks;
    CHECK(first.at(100).last==24000005 && first.at(200).last==24000009);++checks;   /* the newest per pid, mach time */
    second(3840,0,1920,48000000);
    const auto next=appsUnderService(table(),300);
    /* Activity Monitor: share = the pid's delta / every pid's delta x Device Utilization %; GPU Time = accumulatedGPUTime / 1e9. */
    const double utilization=40;
    const double dws=double(next.at(100).gpu-first.at(100).gpu),dmaps=double(next.at(200).gpu-first.at(200).gpu);
    CHECK(dws==double(ns(3840)) && dmaps==double(ns(1920)));++checks;
    const double wsShare=dws/(dws+dmaps)*utilization,mapsShare=dmaps/(dws+dmaps)*utilization;
    CHECK(wsShare>26.66 && wsShare<26.67 && mapsShare>13.33 && mapsShare<13.34);++checks;
    CHECK(double(next.at(100).gpu)/1e9==double(ns(1920)+ns(960)+ns(3840))/1e9 && next.at(100).gpu==350000);++checks;   /* 0.00035 s */
    /* A missing figure (a connection opened, nothing refreshed yet) reads as 0 and adds nothing; an empty creator name is skipped. */
    Entry fresh{{"AGXDeviceUserClient","IOAccelSubmitter2"},"pid 400, Fresh",{}};
    Entry nameless{{"AGXDeviceUserClient","IOAccelSubmitter2"},"pid 401, ",{{"accumulatedGPUTime",5}}};
    Entry plain{{"PianoGLSurfaceClient","IOUserClient"},"pid 402, GL",{{"accumulatedGPUTime",5}}};
    const auto odd=appsUnderService({fresh,nameless,plain},300);
    CHECK(odd.size()==1 && odd.at(400).gpu==0 && odd.at(400).last==0);++checks;
    teardown(p);
    return checks;
}

/* 8. Racing threads: one submitter for two connections, the CP, the interrupt's retire, and a reader of the registry figures. */
static unsigned raceCases(unsigned *jobs_out)
{
    unsigned checks=0;
    Path p;CHECK(exposed(p)==kIOReturnSuccess);
    std::memset(slots,0,sizeof slots);
    p.submit.attachTiming(slots);
    std::mutex ring;
    struct Hooks {
        static void lock(void *c,NativeAdrenoSubmitLock) {static_cast<std::mutex *>(c)->lock();}
        static void unlock(void *c,NativeAdrenoSubmitLock) {static_cast<std::mutex *>(c)->unlock();}
    };
    const NativeAdrenoSubmitLocks hooks{&ring,Hooks::lock,Hooks::unlock};
    CHECK(p.submit.attachLocks(&hooks)==kIOReturnSuccess);
    constexpr uint32_t kJobs=600;
    NativeAdrenoStatus owners[2];
    std::atomic<bool> submitting{true};
    std::atomic<int> failure{0};
    std::atomic<uint64_t> reads{0};
    std::mutex utilizationLock;
    nativeadrenousage::Utilization utilization;
    uint64_t refreshedAt=0;
    std::atomic<unsigned> refreshes{0};
    /* Job k (fence k + 1) is owners[k % 2]'s, in range 1 + k % 2, and runs 100 + k % 7 ticks. */
    std::thread submitter([&] {
        for(uint32_t k=0;k<kJobs;) {
            uint32_t fence=0;
            const IOReturn status=job(p,1+k%2,&owners[k%2],&fence,1+k%2);
            if(status==kIOReturnSuccess) {owners[k%2].noteSubmitted(k+1);++k;continue;}
            if(status!=kIOReturnBusy && status!=NativeAdrenoSubmitRetry) {failure.store(int(status));break;}
            std::this_thread::yield();
        }
        submitting.store(false,std::memory_order_release);
    });
    std::thread gpu([&] {
        uint32_t done=0;
        for(;;) {
            uint32_t newest=0,wptr=0;
            {
                NativeAdrenoSubmitGuard held(&p.submit,NativeAdrenoSubmitLockRing);
                newest=p.ring.lastSubmitted();wptr=cp.regs[0x0807];
            }
            if(newest==done) {
                if(!submitting.load(std::memory_order_acquire) || failure.load())break;
                std::this_thread::yield();
                continue;
            }
            for(uint32_t s=done+1;s<=newest;++s)ran(s,uint64_t(s)*1000,100+(s-1)%7);
            __atomic_store_n(&fencemem[0],wptr,__ATOMIC_RELEASE);
            __atomic_store_n(&fencemem[1],newest,__ATOMIC_RELEASE);
            done=newest;
        }
    });
    const auto running=[&] {return !failure.load() && (submitting.load(std::memory_order_acquire) || p.submit.outstanding());};
    std::thread retirer([&] {
        while(running()) {
            if(const IOReturn status=p.submit.retireCompleted()) {failure.store(int(status));break;}
            std::this_thread::yield();
        }
    });
    std::thread reader([&] {
        uint64_t seen[2]={},last[2]={};
        for(uint64_t now=1;running();now+=37) {
            for(unsigned i=0;i<2;++i) {
                const uint64_t gpu=owners[i].gpuNs(),when=owners[i].submitted();
                if(gpu<seen[i] || when<last[i])failure.store(-1);   /* each figure only grows */
                seen[i]=gpu;last[i]=when;
            }
            if(nativeadrenousage::Due(&refreshedAt,now*nativeadrenousage::kMsNs)) {
                refreshes.fetch_add(1);
                std::lock_guard<std::mutex> held(utilizationLock);
                (void)utilization.sample(now*nativeadrenousage::kMsNs,(owners[0].gpuNs()+owners[1].gpuNs())/1000,0);
            }
            reads.fetch_add(1,std::memory_order_relaxed);
            std::this_thread::yield();
        }
    });
    submitter.join();gpu.join();retirer.join();reader.join();
    CHECK(failure.load()==0);
    (void)p.submit.retireCompleted();
    uint64_t expect[2]={};
    for(uint32_t s=1;s<=kJobs;++s)expect[(s-1)%2]+=ns(100+(s-1)%7);
    CHECK(owners[0].gpuNs()==expect[0] && owners[1].gpuNs()==expect[1]);++checks;   /* every job charged once, to its owner */
    CHECK(!owners[0].untimed() && !owners[1].untimed());++checks;
    CHECK(owners[0].submitted()==kJobs-1 && owners[1].submitted()==kJobs);++checks;
    CHECK(p.submit.stats().completed==kJobs && reads.load()>0 && refreshes.load()>0);++checks;
    teardown(p);
    *jobs_out=kJobs;
    return checks;
}

int main()
{
    const unsigned level=NativeAdrenoVm::coherence();
    NativeAdrenoVm::setCoherence(NativeAdrenoCoherenceOff);
    const unsigned spans=spanCases(),retires=retireCases(),reuse=reuseCases(),recovery=recoveryCases(),death=deathCases();
    const unsigned utilization=utilizationCases(),readers=readerCases();
    unsigned jobs=0;
    const unsigned race=raceCases(&jobs);
    NativeAdrenoVm::setCoherence(level);
    std::printf("PASS: GPU usage (W-097): %u span checks (ticks to ns, tag, order, 48-bit wrap, 10 s limit), %u retire checks "
        "(retireCompleted, wait, waitRange; per owner, monotonic; untimed apart; no owner, no slots), %u slot-reuse checks (63 behind, "
        "across the fence rollover), %u recovery checks (dropped, culprit, replayed), %u client-death checks (orphan charged until "
        "retired, then deleted and never touched), %u utilization/refresh checks, %u reader checks (SafeEjectGPU IOAccelSubmitter2 "
        "path, Activity Monitor share and GPU Time), %u race checks over %u jobs on 4 threads\n",
        spans,retires,reuse,recovery,death,utilization,readers,race,jobs);
    return 0;
}

/* Host doubles: the page attribute change of user BOs has no host equivalent (no host page is touched); the physical-page
 * maintenance is recorded and touches no host page either. */
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool){return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{return spans && count && reset?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!physical || !bytes || ((physical|bytes)&4095) || op>NativeAdrenoInvalidate)std::abort();
    ++fixture.physical_calls;fixture.physical_bytes+=bytes;return kIOReturnSuccess;
}
