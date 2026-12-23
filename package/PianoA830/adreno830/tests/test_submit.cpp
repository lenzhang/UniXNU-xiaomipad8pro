/* SPDX-License-Identifier: MIT */
/* Real VM, ring and execbuf code over two software register peers (ARCHITECTURE 5.4, IMPLEMENTATION_PLAN 2.1 test_submit).
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp NativeAdrenoSubmit.cpp Adreno830Status.cpp */
#include "XnuMemoryFixture.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoKopt.h"
#include "Adreno830Status.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
/* The set of the ranges below 64 a mask names. */
[[maybe_unused]] static NativeAdrenoRanges rangeSet(uint64_t bits)
{
    NativeAdrenoRanges set;
    for(uint32_t range=0;range<64;++range)if(bits>>range&1)(void)set.add(range);
    return set;
}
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
static int exposed(Path &p,bool write_combined=true)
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
    if(write_combined && p.object.makeWriteCombined())return kIOReturnNoMemory;
    if(p.vm.map(&p.object,0,0x800000,3,0,2,&p.handle))return kIOReturnBadArgument;
    if(p.ring.attach(&ringio,&ringcache,ringmem,sizeof(ringmem),0x100000,fencemem,sizeof(fencemem),0x108000))
        return kIOReturnBadArgument;
    return p.submit.attach(&p.vm,&p.ring);
}
/* The ring index right after a submission of n IB packets, from the ring index before it (and whether it carried the context entry). */
static uint32_t after(uint32_t at,uint32_t n,bool reset)
{
    return at+NativeAdrenoRing::framedWords(4*n,reset);
}
/* The CP finished everything up to fence (and consumed the ring up to rptr). */
static void complete(uint32_t fence,uint32_t rptr)
{
    fencemem[1]=fence;fencemem[0]=rptr;
}
static NativeAdrenoSubmitBuffer many[NativeAdrenoSubmitMaxBuffers];
/* gpu-gap B (ext-inflight-6): the replay store of the recovery cases (the publish shell's heap store). */
static uint32_t extStore[NativeAdrenoSubmitReplayStoreWords];
/* One 1-IB job of client range `range` in queue `n % 8` of the range (any of its queues counts for the range), context ctx. */
static IOReturn extSubmit(Path &p,uint32_t range,uint32_t n,uint32_t ctx,uint32_t *fence)
{
    NativeAdrenoSubmitBuffer buffer{p.handle,0x800000,256};
    *fence=0;
    return p.submit.submit(&buffer,1,range*NativeAdrenoSubmitRangeQueues+n%NativeAdrenoSubmitRangeQueues,fence,nullptr,ctx);
}
static void extSetting(uint32_t value) {__atomic_store_n(&adreno830_ext_inflight,value,__ATOMIC_RELAXED);}
/* gpu-gap B (machdep.piano_gpu_ext_inflight up to 6, ext-inflight-6 2026-12-13): an external range holds at most N jobs (its
 * reserved slot and the newest N - 1 shared slots), the seven oldest shared slots stay range 0's, and a recovery's plan and replay
 * treat the shared-slot jobs like any other. Returns the cases run. */
static unsigned extInflightCases()
{
    unsigned cases=0;
    static_assert(NativeAdrenoSubmitMaxExtInflight==6 && NativeAdrenoSubmitExtSharedJobs==5 &&
                  NativeAdrenoSubmitSharedJobs-NativeAdrenoSubmitExtSharedJobs==7,"the external window is the newest five shared slots");
    CHECK(__atomic_load_n(&adreno830_ext_inflight,__ATOMIC_RELAXED)==0);   /* the kext's default: today's one-job admission */
    /* One external client at N = 0, 1, 2, 4, 6 (7 and 100 count as 6): N jobs in flight, the next Busy, one more admitted once its
     * oldest fence passes; another external range keeps its reserved slot; range 0 keeps its own and 12 - (N - 1) shared ones. */
    for(const uint32_t setting:{0u,1u,2u,4u,6u,7u,100u}) {
        const uint32_t limit=setting<2?1:setting>6?6:setting;
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        extSetting(setting);
        __atomic_store_n(&adreno830_gap_jobs_peak,0u,__ATOMIC_RELAXED);
        uint32_t fence=0;
        for(uint32_t n=0;n<limit;++n)CHECK(extSubmit(p,9,n,8,&fence)==kIOReturnSuccess && fence==n+1);
        const uint32_t busy=p.submit.stats().busy;
        CHECK(extSubmit(p,9,limit,8,&fence)==kIOReturnBusy && !fence && p.submit.stats().busy==busy+1);
        CHECK(p.submit.outstanding()==limit && __atomic_load_n(&adreno830_gap_jobs_peak,__ATOMIC_RELAXED)==limit);
        /* Range 10: its reserved slot; its second finds range 9's window taken (Busy, it has work in flight). */
        CHECK(extSubmit(p,10,0,9,&fence)==kIOReturnSuccess && fence==limit+1);
        CHECK(extSubmit(p,10,1,9,&fence)==kIOReturnBusy);
        /* Range 0: its slot and exactly the shared slots range 9 left (it reaches the newest last). */
        const uint32_t ws=1+NativeAdrenoSubmitSharedJobs-(limit-1);
        for(uint32_t n=0;n<ws;++n)CHECK(extSubmit(p,0,n,5,&fence)==kIOReturnSuccess && fence==limit+2+n);
        CHECK(extSubmit(p,0,0,5,&fence)==kIOReturnBusy);
        CHECK(p.submit.outstanding()==limit+1+ws && __atomic_load_n(&adreno830_gap_jobs_peak,__ATOMIC_RELAXED)==limit+1+ws);
        uint32_t last=limit+1+ws;
        /* The CP passes fence 1 (range 9's reserved job): range 9 gets one more (into it), then Busy again. */
        complete(1,0);
        CHECK(extSubmit(p,9,0,8,&fence)==kIOReturnSuccess && fence==++last);
        CHECK(extSubmit(p,9,1,8,&fence)==kIOReturnBusy);
        /* Fence 2: range 9's first shared job (N >= 2; the newest shared slot) comes back to it; at N = 1 fence 2 is range 10's. */
        complete(2,0);
        if(limit>=2)CHECK(extSubmit(p,9,2,8,&fence)==kIOReturnSuccess && fence==++last);
        CHECK(extSubmit(p,9,3,8,&fence)==kIOReturnBusy);
        CHECK(p.submit.rangeOutstanding(9*NativeAdrenoSubmitRangeQueues,NativeAdrenoSubmitRangeQueues));
        complete(last,cp.regs[0x0807]);
        CHECK(p.submit.waitAll(&ringclock,1000)==kIOReturnSuccess && p.submit.outstanding()==0 && p.object.deviceReferences()==1);
        CHECK(p.submit.detach()==kIOReturnSuccess);
        ++cases;
    }
    /* A lowered N holds a range with more jobs than it until they drain (its reserved slot is still always its own). */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        extSetting(6);
        uint32_t fence=0;
        for(uint32_t n=0;n<6;++n)CHECK(extSubmit(p,4,n,8,&fence)==kIOReturnSuccess && fence==n+1);
        extSetting(2);
        complete(3,0);   /* the reserved job and the two newest shared ones pass: three in the shared window remain */
        CHECK(extSubmit(p,4,0,8,&fence)==kIOReturnSuccess && fence==7);   /* the reserved slot */
        CHECK(extSubmit(p,4,1,8,&fence)==kIOReturnBusy && p.submit.outstanding()==4);
        complete(6,0);   /* only fence 7 (the reserved slot) is left: N = 2 admits the newest shared slot again */
        CHECK(extSubmit(p,4,2,8,&fence)==kIOReturnSuccess && fence==8);
        CHECK(extSubmit(p,4,3,8,&fence)==kIOReturnBusy && p.submit.outstanding()==2);
        complete(8,cp.regs[0x0807]);
        CHECK(p.submit.waitAll(&ringclock,1000)==kIOReturnSuccess && p.submit.detach()==kIOReturnSuccess);
        ++cases;
    }
    /* Several external clients at N = 6: together they never hold more than the newest five shared slots, each at most six jobs,
     * and range 0 still gets its slot and seven shared ones (8), in either order of arrival. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        extSetting(6);
        const uint32_t ranges[]={1,2,3,5,40000};
        uint32_t got[5]={},fence=0,last=0;
        for(uint32_t round=0;round<8;++round)
            for(uint32_t r=0;r<5;++r)
                if(extSubmit(p,ranges[r],round,10+r,&fence)==kIOReturnSuccess) {++got[r];CHECK(fence==++last);}
                else CHECK(!fence);
        uint32_t total=0;
        for(uint32_t r=0;r<5;++r) {CHECK(got[r]>=1 && got[r]<=6);total+=got[r];}
        CHECK(total==5+NativeAdrenoSubmitExtSharedJobs);   /* five reserved jobs and the five window slots */
        for(uint32_t r=0;r<5;++r)CHECK(got[r]==2);   /* round robin: each its reserved slot and one of the five */
        for(uint32_t n=0;n<8;++n)CHECK(extSubmit(p,0,n,5,&fence)==kIOReturnSuccess && fence==++last);
        CHECK(extSubmit(p,0,0,5,&fence)==kIOReturnBusy && p.submit.outstanding()==total+8);
        complete(last,cp.regs[0x0807]);
        CHECK(p.submit.waitAll(&ringclock,1000)==kIOReturnSuccess && p.submit.outstanding()==0);
        /* Range 0 first (its slot and seven shared), then one external range takes six, then both are Busy. */
        for(uint32_t n=0;n<8;++n)CHECK(extSubmit(p,0,n,5,&fence)==kIOReturnSuccess && fence==++last);
        for(uint32_t n=0;n<6;++n)CHECK(extSubmit(p,7,n,11,&fence)==kIOReturnSuccess && fence==++last);
        CHECK(extSubmit(p,7,6,11,&fence)==kIOReturnBusy && extSubmit(p,8,0,12,&fence)==kIOReturnSuccess && fence==++last);
        CHECK(extSubmit(p,8,1,12,&fence)==kIOReturnBusy);
        CHECK(extSubmit(p,0,0,5,&fence)==kIOReturnBusy && p.submit.outstanding()==15);   /* every shared slot in use */
        complete(last,cp.regs[0x0807]);
        CHECK(p.submit.waitAll(&ringclock,1000)==kIOReturnSuccess && p.submit.detach()==kIOReturnSuccess);
        ++cases;
    }
    /* Recovery with an external client N = 4 or 6 deep (its reserved slot and N - 1 shared ones). */
    for(const uint32_t limit:{4u,6u}) {
        /* The external client is the culprit, in a shared slot (its reserved job passed): its later jobs (same context) are
         * cancelled, the other clients' jobs behind it are replayed with their own fences, only its range is faulted. */
        {
            Path p;CHECK(exposed(p)==kIOReturnSuccess);
            CHECK(p.submit.attachReplayStore(extStore,NativeAdrenoSubmitReplayStoreWords)==kIOReturnSuccess);
            extSetting(limit);
            uint32_t fence=0;
            CHECK(extSubmit(p,0,0,5,&fence)==kIOReturnSuccess && fence==1);
            for(uint32_t n=0;n<limit;++n)CHECK(extSubmit(p,3,n,8,&fence)==kIOReturnSuccess && fence==2+n);
            CHECK(extSubmit(p,3,limit,8,&fence)==kIOReturnBusy);
            CHECK(extSubmit(p,5,0,9,&fence)==kIOReturnSuccess && fence==limit+2);
            CHECK(extSubmit(p,0,1,5,&fence)==kIOReturnSuccess && fence==limit+3);
            complete(2,0);   /* range 0's first and range 3's reserved job passed; the CP stands in fence 3 */
            NativeAdrenoRanges ranges;uint32_t oldest=0;
            CHECK(p.submit.halt(&ranges,&oldest)==kIOReturnSuccess);
            CHECK(ranges==(NativeAdrenoRangeBit(0)|NativeAdrenoRangeBit(3)|NativeAdrenoRangeBit(5)) && oldest==3);
            CHECK(p.submit.outstanding()==(limit-1)+2);
            NativeAdrenoSubmitPlan plan{};
            CHECK(p.submit.plan(true,&plan)==kIOReturnSuccess && plan.mode==NativeAdrenoSubmitPlanReplay && !plan.fallback);
            CHECK(plan.done==2 && plan.issued==limit+3 && plan.culprit_range==3 && plan.culprit_fence==3 && plan.culprit_context==8);
            CHECK(plan.restart==3 && plan.failed==limit-1 && plan.replay_jobs==2 && plan.fault_ranges==NativeAdrenoRangeBit(3));
            CHECK(plan.replay_ranges==(NativeAdrenoRangeBit(0)|NativeAdrenoRangeBit(5)) && plan.replay_ranges.jobs(3)==0 &&
                  plan.replay_ranges.jobs(5)==1 && plan.replay_ranges.jobs(0)==1 && plan.first_replay==limit+2 && plan.last_replay==limit+3);
            uint32_t last=0,replayed=0;
            CHECK(p.ring.recover(&last,&plan.restart)==kIOReturnSuccess && last==limit+3);
            const NativeAdrenoSubmitStats before=p.submit.stats();
            CHECK(p.submit.replay(&replayed)==kIOReturnSuccess && replayed==2 && p.submit.outstanding()==2);
            CHECK(p.submit.stats().skipped==before.skipped+1 && p.submit.stats().abandoned==before.abandoned+limit-2 &&
                  p.submit.stats().replayed==before.replayed+2);
            CHECK(!p.submit.rangeOutstanding(3*NativeAdrenoSubmitRangeQueues,NativeAdrenoSubmitRangeQueues));
            p.submit.resume();
            /* The replayed jobs complete in fence order; range 3 has its whole depth again. */
            complete(limit+2,0);
            CHECK(p.submit.retireCompleted()==kIOReturnSuccess && p.submit.outstanding()==1);
            for(uint32_t n=0;n<limit;++n)CHECK(extSubmit(p,3,n,8,&fence)==kIOReturnSuccess && fence==limit+4+n);
            CHECK(extSubmit(p,3,limit,8,&fence)==kIOReturnBusy);
            complete(2*limit+3,cp.regs[0x0807]);
            CHECK(p.submit.waitAll(&ringclock,1000)==kIOReturnSuccess && p.submit.outstanding()==0 && p.object.deviceReferences()==1);
            CHECK(p.submit.detach()==kIOReturnSuccess);
            ++cases;
        }
        /* The external client is innocent (range 0's job hangs in front of it): all N of its jobs, reserved and shared, are replayed
         * with their own fences and complete one by one; nothing of range 3 is faulted. */
        {
            Path p;CHECK(exposed(p)==kIOReturnSuccess);
            CHECK(p.submit.attachReplayStore(extStore,NativeAdrenoSubmitReplayStoreWords)==kIOReturnSuccess);
            extSetting(limit);
            uint32_t fence=0;
            CHECK(extSubmit(p,0,0,5,&fence)==kIOReturnSuccess && fence==1);   /* the culprit */
            for(uint32_t n=0;n<limit;++n)CHECK(extSubmit(p,3,n,8,&fence)==kIOReturnSuccess && fence==2+n);
            CHECK(extSubmit(p,5,0,9,&fence)==kIOReturnSuccess && fence==limit+2);
            NativeAdrenoRanges ranges;uint32_t oldest=0;
            CHECK(p.submit.halt(&ranges,&oldest)==kIOReturnSuccess && oldest==0);
            NativeAdrenoSubmitPlan plan{};
            CHECK(p.submit.plan(true,&plan)==kIOReturnSuccess && plan.mode==NativeAdrenoSubmitPlanReplay && !plan.fallback);
            CHECK(plan.culprit_range==0 && plan.culprit_fence==1 && plan.culprit_context==5 && plan.restart==1 && plan.failed==1);
            CHECK(plan.replay_jobs==limit+1 && plan.replay_ranges.jobs(3)==limit && plan.replay_ranges.jobs(5)==1 && plan.replay_ranges.jobs(0)==0);
            CHECK(plan.fault_ranges==NativeAdrenoRangeBit(0) && plan.first_replay==2 && plan.last_replay==limit+2);
            uint32_t last=0,replayed=0;
            CHECK(p.ring.recover(&last,&plan.restart)==kIOReturnSuccess && last==limit+2);
            CHECK(p.submit.replay(&replayed)==kIOReturnSuccess && replayed==limit+1 && p.submit.outstanding()==limit+1);
            p.submit.resume();
            CHECK(extSubmit(p,3,limit,8,&fence)==kIOReturnBusy);   /* still N deep after the replay */
            for(uint32_t f=2;f<=limit+2;++f) {
                complete(f,0);
                CHECK(p.submit.retireCompleted()==kIOReturnSuccess && p.submit.outstanding()==limit+2-f);
            }
            for(uint32_t n=0;n<limit;++n)CHECK(extSubmit(p,3,n,8,&fence)==kIOReturnSuccess && fence==limit+3+n);
            complete(2*limit+2,cp.regs[0x0807]);
            CHECK(p.submit.waitAll(&ringclock,1000)==kIOReturnSuccess && p.object.deviceReferences()==1);
            CHECK(p.submit.detach()==kIOReturnSuccess);
            ++cases;
        }
    }
    extSetting(0);
    return cases;
}

/* machdep.piano_adreno_submit_retry (W-133 follow-up): the per-reason counters and the transient state, and the sysctl's fields. */
static NativeAdrenoSubmitRetryInfo retries(const NativeAdrenoSubmit &submit)
{
    NativeAdrenoSubmitRetryInfo info;
    submit.retryInfo(info);
    return info;
}
static bool onlyReason(const NativeAdrenoSubmitRetryInfo &info,NativeAdrenoSubmitRetryReason reason,uint64_t count)
{
    for(unsigned i=0;i<NativeAdrenoRetryReasons;++i)if(info.reasons[i]!=(i==reason?count:0))return false;
    return true;
}
static void displayLeaseBlocksIssue()
{
    using F=pianodisplay::LeaseFailure;
    const auto savedKopt=native_adreno_kopt;
    NativeAdrenoMemory::setKopt(savedKopt|NativeAdrenoKoptImportPreflight);
    Path p;CHECK(exposed(p)==kIOReturnSuccess);
    NativeAdrenoMemory backing,alias;
    constexpr uint64_t iova=0x802000, aliasIova=0x804000;
    constexpr size_t bytes=8192;
    void *task=reinterpret_cast<void *>(2);
    CHECK(backing.importTask(task,0x4000,bytes,40,bytes)==kIOReturnSuccess);
    auto *surface=IOMemoryDescriptor::withAddressRange(0x8000,bytes,kIODirectionInOut|kIOMemoryMapperNone,task);
    CHECK(surface && surface->prepare()==kIOReturnSuccess);
    const auto refusal=[&](F expected,uint32_t usage=0) {
        pianodisplay::LeaseDiagnostic diagnostic;
        CHECK(!p.vm.beginDisplayLease(surface,&diagnostic));
        CHECK(diagnostic.failure==expected && diagnostic.usage==usage);
    };
    refusal(F::firstUnmapped);
    const auto original=surface->physical_base;
    surface->physical_base=0;
    refusal(F::firstMissing);
    surface->physical_base=original+1;
    refusal(F::firstAlign);
    surface->physical_base=backing.spans()[0].physical;
    uint64_t handle=0,aliasHandle=0;
    CHECK(p.vm.map(&backing,0,iova,1,0,2,&handle)==kIOReturnSuccess);
    refusal(F::mappingWritable,1);
    CHECK(p.vm.unmap(handle)==kIOReturnSuccess);
    CHECK(p.vm.map(&backing,0,iova,3,0,2,&handle)==kIOReturnSuccess);
    surface->bytes=4096;
    refusal(F::importLength,3);
    surface->bytes=bytes;
    const auto nextPhysical=fixture.next_physical;
    fixture.next_physical=surface->physical_base;
    CHECK(alias.importTask(task,0xa000,bytes,40,bytes)==kIOReturnSuccess);
    fixture.next_physical=nextPhysical;
    CHECK(p.vm.map(&alias,0,aliasIova,3,0,2,&aliasHandle)==kIOReturnSuccess);
    refusal(F::firstAlias);  // somebody else can reach these pages
    CHECK(p.vm.unmap(aliasHandle)==kIOReturnSuccess);

    const pianodisplay::Fence target{2,1ull<<63,0,1,1};
    uint32_t fence=0,retry=7;
    const NativeAdrenoSubmitBuffer ib{p.handle,0x800000,4096};
    CHECK(p.submit.submit(&ib,1,0,&fence)==kIOReturnSuccess && fence==1);
    CHECK(!adrenodisplay::canAcquire({2,1ull<<63,0,p.ring.lastSubmitted(),fencemem[1]},target));
    complete(1,cp.regs[0x0807]);
    CHECK(p.submit.retireCompleted()==kIOReturnSuccess);
    struct IssueLock {
        std::mutex locks[3];
        std::atomic<unsigned> attempts{0};
        NativeAdrenoVm *vm=nullptr;
        NativeAdrenoMemory *ending=nullptr;   /* its lease ends just before the Ring lock's attempt number endAt */
        unsigned endAt=0;
    } issue;
    const NativeAdrenoSubmitLocks locks{&issue,[](void *cookie,NativeAdrenoSubmitLock which) {
        auto &lock=*static_cast<IssueLock *>(cookie);
        if(which==NativeAdrenoSubmitLockRing && ++lock.attempts==lock.endAt)lock.vm->endDisplayLease(lock.ending);
        lock.locks[which].lock();
    },[](void *cookie,NativeAdrenoSubmitLock which) {
        static_cast<IssueLock *>(cookie)->locks[which].unlock();
    }};
    CHECK(p.submit.attachLocks(&locks)==kIOReturnSuccess);
    IOReturn blocked=kIOReturnSuccess;
    std::thread writer;
    {
        NativeAdrenoSubmitGuard ring(&p.submit,NativeAdrenoSubmitLockRing);
        CHECK(adrenodisplay::canAcquire({2,1ull<<63,0,p.ring.lastSubmitted(),fencemem[1]},target));
        const unsigned attempts=issue.attempts;
        writer=std::thread([&] {
            blocked=p.submit.submit(&ib,1,0,&fence,&retry,0,NativeAdrenoRingSourceExternal,
#ifdef ADRENO830_MACOS
                                    nullptr,
#endif
                                    nullptr,{0x800000,0x4000});
        });
        while(issue.attempts==attempts)std::this_thread::yield();
        CHECK(p.ring.lastSubmitted()==1);
        CHECK(p.vm.beginDisplayLease(surface)==&backing && backing.displayLease().effective());
        refusal(F::bufferHeld,3);  // exactly one lease per backing
    }
    writer.join();
    CHECK(blocked==NativeAdrenoSubmitRetry);
    CHECK(backing.makeWriteCombined()==kIOReturnBusy && backing.release()==kIOReturnBusy);
    CHECK(!fence && !retry && p.ring.lastSubmitted()==1 && !backing.displayLease().effective());
    CHECK(p.vm.unmap(handle)==kIOReturnBusy && p.vm.holdJob(handle)==kIOReturnBusy);
    CHECK(p.vm.map(&alias,0,aliasIova,3,0,2,&aliasHandle)==kIOReturnBusy && !aliasHandle);
    CHECK(p.submit.submit(&ib,1,0,&fence,&retry,0,NativeAdrenoRingSourceExternal,
#ifdef ADRENO830_MACOS
                          nullptr,
#endif
                          nullptr,{0x800000,0x2000})==kIOReturnSuccess && fence==2);  // independent window
    p.vm.endDisplayLease(&backing);
    p.vm.endDisplayLease(&backing);
    CHECK(!backing.displayLease().held());
    /* The display can end its lease after holdJob() refused the BO and before submit() is back under Ring. That is still a lease in
     * the way: a retry, never the Busy that names a fence of the caller's own. */
    CHECK(p.vm.beginDisplayLease(surface)==&backing);
    issue.vm=&p.vm;issue.ending=&backing;issue.endAt=issue.attempts+2;
    const NativeAdrenoSubmitBuffer leased{handle,iova,4096};
    const auto stats=p.submit.stats();
    CHECK(p.submit.submit(&leased,1,0,&fence,&retry)==NativeAdrenoSubmitRetry && !fence && !retry);
    CHECK(!backing.displayLease().held() && p.submit.stats().retries==stats.retries+1 && p.submit.stats().busy==stats.busy);
    CHECK(onlyReason(retries(p.submit),NativeAdrenoRetryLease,2));   /* the writer's lease refusal above, then this one */
    CHECK(backing.deviceReferences()==1 && p.submit.stats().submissions==stats.submissions);
    issue.endAt=0;
    CHECK(p.submit.submit(&ib,1,0,&fence)==kIOReturnSuccess && fence==3);
    complete(3,cp.regs[0x0807]);
    CHECK(p.submit.retireCompleted()==kIOReturnSuccess && p.submit.detach()==kIOReturnSuccess);
    CHECK(p.ring.wait(3,&ringclock,0,nullptr)==NativeAdrenoRingFenceComplete);
    CHECK(p.vm.unmap(handle)==kIOReturnSuccess && p.vm.unmap(p.handle)==kIOReturnSuccess);
    CHECK(p.ring.detach()==kIOReturnSuccess && p.vm.detach()==kIOReturnSuccess);
    CHECK(ArmSmmu4KFaultStreams(&smmuio,&streams,&route_result)==ArmSmmu4KSuccess);
    CHECK(backing.release()==kIOReturnSuccess && alias.release()==kIOReturnSuccess && p.object.release()==kIOReturnSuccess);
    CHECK(p.tables.retireAfterQuiescence()==kIOReturnSuccess && p.tables.release()==kIOReturnSuccess);
    CHECK(surface->complete()==kIOReturnSuccess);
    surface->release();
    NativeAdrenoMemory::setKopt(savedKopt);
}

static void retryFields()
{
    NativeAdrenoSubmitRetryInfo info{};
    for(unsigned i=0;i<NativeAdrenoRetryReasons;++i)info.reasons[i]=10+i;
    info.transient_bytes=20;info.transient_peak=21;info.limit=22;info.pressure=NativeAdrenoPressureUrgent;
    std::string line;
    uint64_t value=0;
    for(unsigned field=0;field<NativeAdrenoSubmitRetryFields;++field) {
        const char *name=NativeAdrenoSubmitRetryField(info,field,value);
        CHECK(name);
        line+=(field?" ":"")+std::string(name)+"="+std::to_string(value);
    }
    CHECK(line=="transient=10 ring=11 slot=12 power=13 recovery=14 lease=15 gate=16 transient_bytes=20 transient_peak=21 limit=22 "
                "pressure=2");
    CHECK(!NativeAdrenoSubmitRetryField(info,NativeAdrenoSubmitRetryFields,value));
    /* The shell's own answers (a power transition, a recovery in progress) count through noteRetry. */
    NativeAdrenoSubmit submit;
    submit.noteRetry(NativeAdrenoRetryPower);submit.noteRetry(NativeAdrenoRetryPower);
    CHECK(onlyReason(retries(submit),NativeAdrenoRetryPower,2));
    std::puts("PASS: submit retry reasons: sysctl fields in order, shell-noted reasons");
}

static void transientOverlap()
{
    Path p;CHECK(exposed(p)==kIOReturnSuccess);
    constexpr uint64_t MiB=1u<<20;
    uint32_t pressure=NativeAdrenoPressureNormal,fence=0,retry=0;
    const NativeAdrenoSubmitBuffer buffer{p.handle,0x800000,4096};
    const auto issue=[&](uint32_t range,uint64_t bytes) {
        return p.submit.submit(&buffer,1,range*NativeAdrenoSubmitRangeQueues,&fence,&retry,range,NativeAdrenoRingSourceExternal
#ifdef ADRENO830_MACOS
            ,nullptr
#endif
            ,nullptr,{},nullptr,nullptr,bytes);
    };
    const auto info=[&](bool render_server=false) {
        NativeAdrenoAbiTransientInfo result{};
        p.submit.transientInfo(render_server,result);
        return result;
    };
    p.submit.configureTransientOverlap(100*MiB,nullptr);
    CHECK(info().pressure==NativeAdrenoPressureCritical && !info().overlap_bytes);
    p.submit.configureTransientOverlap(100*MiB,&pressure);
    extSetting(5);
    CHECK(info().job_slots==5 && info(true).job_slots==NativeAdrenoSubmitSharedJobs+1);
    extSetting(1);
    CHECK(info().job_slots==1);
    extSetting(0);
    CHECK(issue(1,48*MiB)==kIOReturnSuccess && fence==1);
    CHECK(issue(2,48*MiB)==kIOReturnSuccess && fence==2 && info().inflight_bytes==96*MiB);
    CHECK(issue(3,48*MiB)==NativeAdrenoSubmitRetry && !fence && retry==1 && info().inflight_bytes==96*MiB);
    {
        const auto r=retries(p.submit);
        CHECK(onlyReason(r,NativeAdrenoRetryTransient,1) && r.transient_bytes==96*MiB && r.transient_peak==96*MiB &&
              r.limit==100*MiB && r.pressure==NativeAdrenoPressureNormal);
    }
    complete(1,0);
    CHECK(issue(3,48*MiB)==kIOReturnSuccess && fence==3 && info().inflight_bytes==96*MiB);
    pressure=NativeAdrenoPressureWarning;
    CHECK(info().overlap_bytes==50*MiB && issue(4,4*MiB)==NativeAdrenoSubmitRetry && retry==2);
    CHECK(retries(p.submit).limit==50*MiB && retries(p.submit).pressure==NativeAdrenoPressureWarning);
    pressure=NativeAdrenoPressureCritical;
    CHECK(!info().overlap_bytes && issue(4,120*MiB)==NativeAdrenoSubmitRetry && retry==2);
    CHECK(onlyReason(retries(p.submit),NativeAdrenoRetryTransient,3) && !retries(p.submit).limit);
    complete(3,cp.regs[0x0807]);
    CHECK(issue(4,120*MiB)==kIOReturnSuccess && fence==4 && info().inflight_bytes==120*MiB);
    CHECK(issue(5,MiB)==NativeAdrenoSubmitRetry && retry==4 && info().inflight_bytes==120*MiB);
    complete(4,cp.regs[0x0807]);
    CHECK(p.submit.retireCompleted()==kIOReturnSuccess && !info().inflight_bytes);
    /* The peak is the largest charge since boot; it outlives the retirement. */
    CHECK(onlyReason(retries(p.submit),NativeAdrenoRetryTransient,4) && !retries(p.submit).transient_bytes &&
          retries(p.submit).transient_peak==120*MiB);
    cp.fail_publish=cp.publish+1;
    CHECK(issue(2,48*MiB)==kIOReturnIOError && p.submit.poisoned() && info().inflight_bytes==48*MiB);
    uint32_t last=0;NativeAdrenoRanges ranges;
    CHECK(p.ring.recover(&last)==kIOReturnSuccess && p.submit.recover(&ranges)==kIOReturnSuccess);
    CHECK(!info().inflight_bytes && p.object.deviceReferences()==1 && p.submit.detach()==kIOReturnSuccess);
    std::puts("PASS: shared transient overlap, pressure, sole submission, and recovery accounting");
}

int main()
{
    displayLeaseBlocksIssue();
    transientOverlap();
    retryFields();
    unsigned cases=0;
    /* One validated indirect-buffer submission: exact ring words, one WPTR write, a job reference, no SMMU access, no cache
     * maintenance, no TLB invalidation (ARCHITECTURE 5.4). */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        NativeAdrenoSubmitBuffer buffer{p.handle,0x800000,4096};
        uint32_t fence=0,retry=7;
        const unsigned smmu=mf.calls,cache=fixture.cache_calls,physical=fixture.physical_calls,wptr_writes=(unsigned)cp.writes.size();
        mmio[(CB+0x618)/4]=0xffffffffu;   /* TLBIALL: must stay untouched */
#ifdef ADRENO830_MACOS
        /* machdep.piano_adreno_submit_spans: the submit's prepare, its one hold and the relock; nothing retired yet. */
        NativeAdrenoSubmitSpanTotals spans0,spans1,spans2;
        NativeAdrenoSpanRead(spans0);
#endif
        CHECK(p.submit.submit(&buffer,1,0,&fence,&retry,5)==kIOReturnSuccess && fence==1 && retry==0);
#ifdef ADRENO830_MACOS
        NativeAdrenoSpanRead(spans1);
        const auto delta=[](const NativeAdrenoSubmitSpanTotals &a,const NativeAdrenoSubmitSpanTotals &b,NativeAdrenoSubmitSpan span,
                            uint64_t calls,uint64_t items) {
            return b.calls[span]-a.calls[span]==calls && b.items[span]-a.items[span]==items && b.ticks[span]>=a.ticks[span];
        };
        CHECK(delta(spans0,spans1,NativeAdrenoSpanPrepare,1,0) && delta(spans0,spans1,NativeAdrenoSpanHold,1,1) &&
              delta(spans0,spans1,NativeAdrenoSpanRelock,1,0));
        CHECK(delta(spans0,spans1,NativeAdrenoSpanRelease,0,0) && delta(spans0,spans1,NativeAdrenoSpanCharge,0,0) &&
              delta(spans0,spans1,NativeAdrenoSpanSurface,0,0));
        /* The hold loop runs inside the prepare: its ticks never exceed the prepare's. */
        CHECK(spans1.ticks[NativeAdrenoSpanHold]-spans0.ticks[NativeAdrenoSpanHold]<=
              spans1.ticks[NativeAdrenoSpanPrepare]-spans0.ticks[NativeAdrenoSpanPrepare]);
#endif
        CHECK(mf.calls==smmu && fixture.cache_calls==cache && fixture.physical_calls==physical && mmio[(CB+0x618)/4]==0xffffffffu);
        CHECK(cp.writes.size()==wptr_writes+1 && cp.writes.back()==0x0807);
        const uint32_t ib=NativeAdrenoRingPrologueWords+NativeAdrenoRingResetWords+NativeAdrenoRingBarrierWords;   /* the first submission enters a fresh context */
        CHECK(cp.regs[0x0807]==after(0,1,true));
        CHECK((ringmem[ib]>>16&0x7fu)==0x3f && (ringmem[ib]&0x3fffu)==3);
        CHECK(ringmem[ib+1]==0x800000 && ringmem[ib+2]==0 && ringmem[ib+3]==1024);
        CHECK(p.object.deviceReferences()==2); /* mapping + job */
        CHECK(p.submit.outstanding()==1 && p.submit.stats().references_held==1 && p.submit.issued(1) && !p.submit.issued(2));
        CHECK(!p.vm.idle(p.handle) && p.vm.unmap(p.handle)==kIOReturnBusy);
        CHECK(p.submit.detach()==kIOReturnBusy);
        CHECK(p.submit.wait(1,&ringclock,1000)==kIOReturnTimeout && p.submit.stats().timeouts==1);
        CHECK(p.submit.wait(1,&ringclock,0)==kIOReturnTimeout && p.submit.stats().timeouts==2);   /* timeout 0 checks once */
        CHECK(!p.submit.completed(1));
        complete(1,cp.regs[0x0807]);
        CHECK(p.submit.completed(1) && p.submit.wait(1,&ringclock,1000)==kIOReturnSuccess);
        CHECK(p.submit.outstanding()==0 && p.submit.stats().completed==1);
#ifdef ADRENO830_MACOS
        /* The waiter retired its own job: one release of its one pin, the relock after it, one W-097 charge; no new submit span. */
        NativeAdrenoSpanRead(spans2);
        CHECK(delta(spans1,spans2,NativeAdrenoSpanRelease,1,1) && delta(spans1,spans2,NativeAdrenoSpanReleaseRelock,1,0) &&
              delta(spans1,spans2,NativeAdrenoSpanCharge,1,0) && delta(spans1,spans2,NativeAdrenoSpanPrepare,0,0));
        for(unsigned span=0;span<NativeAdrenoSpans;++span)CHECK(NativeAdrenoSpanName(span));
        CHECK(!NativeAdrenoSpanName(NativeAdrenoSpans) && std::string(NativeAdrenoSpanName(NativeAdrenoSpanReleaseRelock))=="release_relock");
#endif
        CHECK(p.object.deviceReferences()==1 && p.submit.stats().references_retired==1 && p.vm.idle(p.handle));
        CHECK(p.submit.wait(1,&ringclock,1000)==kIOReturnSuccess); /* retired job: the CP passed it */
        CHECK(p.submit.wait(2,&ringclock,1000)==kIOReturnBadArgument); /* never submitted */
        /* The same client again: no context entry; another client: the entry again. */
        const uint32_t second=cp.regs[0x0807];
        CHECK(p.submit.submit(&buffer,1,0,&fence,nullptr,5)==kIOReturnSuccess && fence==2 && cp.regs[0x0807]==after(second,1,false));
        CHECK(p.ring.prologueSkips()==1);
        complete(2,cp.regs[0x0807]);
        const uint32_t third=cp.regs[0x0807];
        CHECK(p.submit.submit(&buffer,1,8,&fence,nullptr,6)==kIOReturnSuccess && fence==3 && cp.regs[0x0807]==after(third,1,true));
        complete(3,cp.regs[0x0807]);
        CHECK(p.submit.retireCompleted()==kIOReturnSuccess && p.submit.outstanding()==0 && p.object.deviceReferences()==1);
        CHECK(p.submit.detach()==kIOReturnSuccess);
        ++cases;
    }
    /* Refusals precede references, ring bytes and WPTR updates. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        const uint32_t wptr=cp.regs[0x0807];
        uint32_t fence=0;
        CHECK(p.submit.submit(nullptr,1,0,&fence)==kIOReturnBadArgument);
        NativeAdrenoSubmitBuffer zero[1]={{p.handle,0x800000,0}};
        CHECK(p.submit.submit(zero,1,0,&fence)==kIOReturnBadArgument);
        NativeAdrenoSubmitBuffer unaligned[1]={{p.handle,0x800000,4098}};
        CHECK(p.submit.submit(unaligned,1,0,&fence)==kIOReturnBadArgument);
        NativeAdrenoSubmitBuffer wrong[1]={{p.handle,0x802000,4096}};
        CHECK(p.submit.submit(wrong,1,0,&fence)==kIOReturnBadArgument);
        NativeAdrenoSubmitBuffer overrun[1]={{p.handle,0x800000,8192+4}};
        CHECK(p.submit.submit(overrun,1,0,&fence)==kIOReturnBadArgument);
        NativeAdrenoSubmitBuffer unknown[1]={{p.handle+7,0x800000,4096}};
        CHECK(p.submit.submit(unknown,1,0,&fence)==kIOReturnBadArgument);
        NativeAdrenoSubmitBuffer good[1]={{p.handle,0x800000,4096}};
        CHECK(p.submit.submit(good,1,NativeAdrenoSubmitRangeLimit*NativeAdrenoSubmitRangeQueues,&fence)==kIOReturnBadArgument);
        for(auto &b:many)b={p.handle,0x800000,4096};
        CHECK(p.submit.submit(many,NativeAdrenoSubmitMaxBuffers+1,0,&fence)==kIOReturnBadArgument);
        CHECK(p.submit.submit(good,1,0,nullptr)==kIOReturnBadArgument);
        CHECK(p.object.deviceReferences()==1 && cp.regs[0x0807]==wptr && p.submit.outstanding()==0 && !fence);
        /* Duplicate buffers share one device reference. */
        NativeAdrenoSubmitBuffer twice[2]={{p.handle,0x800000,4096},{p.handle,0x800000,4096}};
        CHECK(p.submit.submit(twice,2,0,&fence)==kIOReturnSuccess);
        CHECK(p.object.deviceReferences()==2 && cp.regs[0x0807]==after(0,2,true));
        complete(1,cp.regs[0x0807]);
        CHECK(p.submit.wait(1,&ringclock,100)==kIOReturnSuccess && p.object.deviceReferences()==1);
        CHECK(p.submit.detach()==kIOReturnSuccess);
        ++cases;
    }
    /* Job slots (ARCHITECTURE 5.4): a pool (slot 0 is range 0's, the others hold any other range's first job) and 12 shared ones, which
     * range 0 also takes; any other range has at most one job in flight. There are more ranges than pool slots (UniXNU-piano, W-091):
     * with the pool full a range with nothing in flight is told to sleep on the next fence, never Busy. Completed jobs free their
     * slots on demand, without a wait. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
#ifdef ADRENO830_MACOS
        CHECK(NativeAdrenoSubmitPoolJobs==64 && NativeAdrenoSubmitSharedJobs==12 && NativeAdrenoSubmitJobs==76);
#else
        CHECK(NativeAdrenoSubmitPoolJobs==32 && NativeAdrenoSubmitSharedJobs==12 && NativeAdrenoSubmitJobs==44);
#endif
        NativeAdrenoSubmitBuffer buffer{p.handle,0x800000,256};
        uint32_t fence=0,last=0;
        for(uint32_t n=1;n<=1+NativeAdrenoSubmitSharedJobs;++n) {
            CHECK(p.submit.submit(&buffer,1,3,&fence,nullptr,5)==kIOReturnSuccess && fence==n);   /* range 0, queue 3 */
            last=fence;
        }
        const uint32_t busy=p.submit.stats().busy;
        CHECK(p.submit.submit(&buffer,1,0,&fence)==kIOReturnBusy && !fence && p.submit.stats().busy==busy+1);
        CHECK(onlyReason(retries(p.submit),NativeAdrenoRetrySlot,1));
        CHECK(p.submit.rangeOutstanding(0,8) && p.submit.queueOutstanding(3) && !p.submit.queueOutstanding(0));
        /* Other ranges, far apart in number and more of them than any table ever had, take the pool while range 0 holds the shared
         * slots (any queue of the range). */
        const auto far=[](uint32_t n) {return n*433+n%7;};
        const auto queueOf=[&](uint32_t n) {return far(n)*NativeAdrenoSubmitRangeQueues+n%NativeAdrenoSubmitRangeQueues;};
        for(uint32_t n=1;n<NativeAdrenoSubmitPoolJobs;++n)
            CHECK(p.submit.submit(&buffer,1,queueOf(n),&fence,nullptr,5+n)==kIOReturnSuccess && fence==last+n);
        CHECK(p.submit.outstanding()==NativeAdrenoSubmitJobs);
        CHECK(p.submit.rangeOutstanding(far(NativeAdrenoSubmitPoolJobs-1)*NativeAdrenoSubmitRangeQueues,NativeAdrenoSubmitRangeQueues));
        /* A range other than 0 never has two in flight; one with none waits for the next fence. */
        CHECK(p.submit.submit(&buffer,1,queueOf(1),&fence,nullptr,6)==kIOReturnBusy);
        uint32_t retry=0;
        CHECK(p.submit.submit(&buffer,1,65535*NativeAdrenoSubmitRangeQueues,&fence,&retry,99)==NativeAdrenoSubmitRetry && !fence && retry==1);
        complete(1,0);   /* a shared slot's job: the pool is still full */
        CHECK(p.submit.submit(&buffer,1,65535*NativeAdrenoSubmitRangeQueues,&fence,&retry,99)==NativeAdrenoSubmitRetry && retry==2);
        CHECK(onlyReason(retries(p.submit),NativeAdrenoRetrySlot,4));   /* range 0's Busy, range 1's Busy, two retries */
        CHECK(p.submit.outstanding()==NativeAdrenoSubmitJobs-1);
        CHECK(p.submit.submit(&buffer,1,3,&fence,nullptr,5)==kIOReturnSuccess);   /* range 0 takes it back */
        /* The CP passes the pool's first job too: its slot comes back at the next submission without any wait() (one sweep). */
        complete(last+1,0);
        const uint32_t sweeps=p.submit.stats().sweeps;
        CHECK(p.submit.submit(&buffer,1,65535*NativeAdrenoSubmitRangeQueues,&fence,nullptr,99)==kIOReturnSuccess &&
              p.submit.stats().sweeps==sweeps+1);
        CHECK(p.submit.outstanding()==NativeAdrenoSubmitPoolJobs && p.object.deviceReferences()==1+NativeAdrenoSubmitPoolJobs);
        complete(fence,cp.regs[0x0807]);
        CHECK(p.submit.waitAll(&ringclock,1000)==kIOReturnSuccess && p.submit.outstanding()==0 && p.object.deviceReferences()==1);
        CHECK(p.submit.detach()==kIOReturnSuccess);
        ++cases;
    }
    /* Ring room (ARCHITECTURE 5.4): the ring full for a caller with work in flight is Busy; for a caller with nothing in flight it
     * is NativeAdrenoSubmitRetry with the fence that frees room, and the bounded retry loop either gets in once the CP consumed
     * or turns into Busy after 200 ms; it is never kIOReturnNoResources. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        for(auto &b:many)b={p.handle,0x800000,256};
        uint32_t fence=0,retry=0;
        /* 13 frames of 128 IBs from range 0 (its reserved and the twelve shared slots), the read pointer still at 0. */
        uint32_t at=0;
        for(uint32_t n=1;n<=1+NativeAdrenoSubmitSharedJobs;++n) {
            CHECK(p.submit.submit(many,NativeAdrenoSubmitMaxBuffers,0,&fence,nullptr,5)==kIOReturnSuccess && fence==n);
            at=after(at,NativeAdrenoSubmitMaxBuffers,n==1);
        }
        CHECK(cp.regs[0x0807]==at);
        /* Range 1 fits once more; range 2 then finds no room, and has nothing in flight. */
        CHECK(p.submit.submit(many,NativeAdrenoSubmitMaxBuffers,8,&fence,nullptr,6)==kIOReturnSuccess && fence==14);
        const uint32_t wptr=cp.regs[0x0807];
        const unsigned references=p.object.deviceReferences();
        CHECK(p.submit.submit(many,NativeAdrenoSubmitMaxBuffers,16,&fence,&retry,7)==NativeAdrenoSubmitRetry && !fence && retry==1);
        CHECK(cp.regs[0x0807]==wptr && p.object.deviceReferences()==references && p.submit.stats().retries==1);
        CHECK(onlyReason(retries(p.submit),NativeAdrenoRetryRing,1));
        /* Range 0 (work in flight) is told Busy for the same reason (here: no slot first). */
        CHECK(p.submit.submit(many,NativeAdrenoSubmitMaxBuffers,0,&fence,&retry)==kIOReturnBusy);
        {
            const auto r=retries(p.submit);
            CHECK(r.reasons[NativeAdrenoRetryRing]==1 && r.reasons[NativeAdrenoRetrySlot]==1 && !r.reasons[NativeAdrenoRetryTransient]);
        }
        /* The retry loop: the first sleep sees the CP finish fence 1 and consume its words; the submission then gets in. */
        uint64_t fake=0;unsigned sleeps=0,calls=0;
        IOReturn status=NativeAdrenoSubmitWithRetry(
            [&](uint32_t *r) {++calls;return p.submit.submit(many,NativeAdrenoSubmitMaxBuffers,16,&fence,r,7);},
            [&](uint32_t f,uint64_t deadline) {++sleeps;CHECK(f==1 && deadline==200000);complete(1,after(0,NativeAdrenoSubmitMaxBuffers,true));fake+=100;},
            [&] {return fake;});
        CHECK(status==kIOReturnSuccess && fence==15 && calls==2 && sleeps==1);
        /* Nothing frees room: after 200 ms the caller gets Busy (Turnip then retries), never an error. */
        fake=0;sleeps=0;calls=0;
        status=NativeAdrenoSubmitWithRetry(
            [&](uint32_t *r) {++calls;return p.submit.submit(many,NativeAdrenoSubmitMaxBuffers,24,&fence,r,8);},
            [&](uint32_t f,uint64_t) {++sleeps;CHECK(f==2);fake+=50000;},
            [&] {return fake;});
        CHECK(status==kIOReturnBusy && sleeps==4 && calls==5 && !fence);
        /* A loop that never sees the internal status: it passes every other answer through at once. */
        calls=0;
        status=NativeAdrenoSubmitWithRetry([&](uint32_t *) {++calls;return kIOReturnBadArgument;},[&](uint32_t,uint64_t) {CHECK(0);},
            [&] {return fake;});
        CHECK(status==kIOReturnBadArgument && calls==1);
        complete(15,cp.regs[0x0807]);
        CHECK(p.submit.waitAll(&ringclock,1000)==kIOReturnSuccess && p.submit.outstanding()==0);
        CHECK(p.submit.detach()==kIOReturnSuccess);
        ++cases;
    }
    /* Teardown waits poll with the clock's idle hook between zero-timeout checks: a range's own jobs only. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        NativeAdrenoSubmitBuffer buffer{p.handle,0x800000,256};
        uint32_t fence=0;
        CHECK(p.submit.submit(&buffer,1,0,&fence,nullptr,5)==kIOReturnSuccess && fence==1);
        CHECK(p.submit.submit(&buffer,1,8,&fence,nullptr,6)==kIOReturnSuccess && fence==2);
        idles=0;
        CHECK(p.submit.waitRange(8,8,&ringclock,3000)==kIOReturnTimeout && idles==3);
        complete(1,0);
        CHECK(p.submit.waitRange(0,8,&ringclock,3000)==kIOReturnSuccess && p.submit.outstanding()==1);
        CHECK(p.submit.waitRange(8,8,nullptr,3000)==kIOReturnTimeout);
        complete(2,cp.regs[0x0807]);
        CHECK(p.submit.waitRange(8,8,&ringclock,0)==kIOReturnSuccess && p.submit.outstanding()==0);
        CHECK(p.submit.detach()==kIOReturnSuccess);
        ++cases;
    }
    /* M10 recovery: halt snapshots the ranges with work in flight under the ring lock and stops new submissions (Busy for a range
     * with work in flight, the internal retry for the others); recover drops every job after the GPU restart; resume reopens. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        NativeAdrenoSubmitBuffer buffer{p.handle,0x800000,256};
        uint32_t fence=0,retry=9;NativeAdrenoRanges ranges;
        CHECK(p.submit.submit(&buffer,1,0,&fence,nullptr,5)==kIOReturnSuccess);
        CHECK(p.submit.submit(&buffer,1,24,&fence,nullptr,8)==kIOReturnSuccess && fence==2);
        complete(1,0);   /* fence 1 passed before the hang: not lost */
        CHECK(p.submit.halt(&ranges)==kIOReturnSuccess && ranges==rangeSet(1u<<3) && p.submit.halted());
        CHECK(p.submit.submit(&buffer,1,24,&fence,&retry)==kIOReturnBusy);
        CHECK(p.submit.submit(&buffer,1,8,&fence,&retry)==NativeAdrenoSubmitRetry && retry==0);
        CHECK(onlyReason(retries(p.submit),NativeAdrenoRetryRecovery,2));
        const unsigned locks_before=cp.barriers;(void)locks_before;
        CHECK(p.object.deviceReferences()==2);
        uint32_t last=0;
        CHECK(p.ring.recover(&last)==kIOReturnSuccess && last==2);
        CHECK(p.submit.recover(&ranges)==kIOReturnSuccess && ranges==rangeSet(1u<<3) && p.submit.stats().abandoned==1);
        CHECK(p.object.deviceReferences()==1 && p.submit.outstanding()==0);
        p.submit.resume();
        CHECK(!p.submit.halted() && p.submit.submit(&buffer,1,8,&fence,nullptr,6)==kIOReturnSuccess && fence==3);
        complete(3,cp.regs[0x0807]);
        CHECK(p.submit.waitAll(&ringclock,1000)==kIOReturnSuccess);
        CHECK(p.submit.detach()==kIOReturnSuccess);
        ++cases;
    }
    /* The hang's culprit (2026-10-30): halt names the range of the job the CP stands in, the lowest fence past the completed one, whatever
     * the slot order; ranges up to 31 fit the 32-bit masks; nothing in flight names none. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        NativeAdrenoSubmitBuffer buffer{p.handle,0x800000,256};
        uint32_t fence=0,oldest=0;NativeAdrenoRanges ranges;
        CHECK(p.submit.submit(&buffer,1,0,&fence,nullptr,5)==kIOReturnSuccess && fence==1);      /* range 0, passed below */
        CHECK(p.submit.submit(&buffer,1,31*8+2,&fence,nullptr,9)==kIOReturnSuccess && fence==2); /* range 31: where the CP stands */
        CHECK(p.submit.submit(&buffer,1,5*8,&fence,nullptr,6)==kIOReturnSuccess && fence==3);    /* range 5, behind it */
        CHECK(p.submit.submit(&buffer,1,1,&fence,nullptr,5)==kIOReturnSuccess && fence==4);      /* range 0 again, a shared slot */
        complete(1,0);
        CHECK(p.submit.halt(&ranges,&oldest)==kIOReturnSuccess && ranges==rangeSet(1u<<31|1u<<5|1u) && oldest==31);
        uint32_t last=0;
        CHECK(p.ring.recover(&last)==kIOReturnSuccess && p.submit.recover(&ranges)==kIOReturnSuccess && p.submit.outstanding()==0);
        p.submit.resume();
        CHECK(p.submit.halt(&ranges,&oldest)==kIOReturnSuccess && !ranges && oldest==UINT32_MAX);
        p.submit.resume();
        CHECK(p.submit.detach()==kIOReturnSuccess);
        ++cases;
    }
    /* A poisoned object retires nothing at the halt: the jobs the CP already passed and the poisoned commit's job (fence 0, never
     * issued) are not where the CP stands and are never named, so with nothing in flight after the completed fence there is no
     * culprit (it used to be the poisoned commit's range, or a passed one). They still count in the ranges, as recover() drops them. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        NativeAdrenoSubmitBuffer buffer{p.handle,0x800000,256};
        uint32_t fence=0,oldest=0,last=0;NativeAdrenoRanges ranges;
        CHECK(p.submit.submit(&buffer,1,2*8,&fence,nullptr,5)==kIOReturnSuccess && fence==1);
        CHECK(p.submit.submit(&buffer,1,3*8,&fence,nullptr,6)==kIOReturnSuccess && fence==2);
        complete(2,cp.regs[0x0807]);   /* passed, not retired */
        cp.fail_publish=cp.publish+1;
        CHECK(p.submit.submit(&buffer,1,4*8,&fence,nullptr,7)==kIOReturnIOError && !fence && p.submit.poisoned());
        CHECK(p.submit.halt(&ranges,&oldest)==kIOReturnSuccess && ranges==rangeSet(1u<<4|1u<<3|1u<<2) && oldest==UINT32_MAX);
        CHECK(p.ring.recover(&last)==kIOReturnSuccess && p.submit.recover(&ranges)==kIOReturnSuccess && ranges==rangeSet(1u<<4|1u<<3|1u<<2));
        p.submit.resume();
        CHECK(p.submit.detach()==kIOReturnSuccess);
        ++cases;
    }
    /* The same with a job still in flight after the completed fence: the CP stands in that one, whatever was passed or poisoned. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        NativeAdrenoSubmitBuffer buffer{p.handle,0x800000,256};
        uint32_t fence=0,oldest=0,last=0;NativeAdrenoRanges ranges;
        CHECK(p.submit.submit(&buffer,1,2*8,&fence,nullptr,5)==kIOReturnSuccess && fence==1);
        CHECK(p.submit.submit(&buffer,1,3*8,&fence,nullptr,6)==kIOReturnSuccess && fence==2);
        CHECK(p.submit.submit(&buffer,1,5*8,&fence,nullptr,8)==kIOReturnSuccess && fence==3);
        complete(2,cp.regs[0x0807]);
        cp.fail_publish=cp.publish+1;
        CHECK(p.submit.submit(&buffer,1,4*8,&fence,nullptr,7)==kIOReturnIOError && p.submit.poisoned());
        CHECK(p.submit.halt(&ranges,&oldest)==kIOReturnSuccess && ranges==rangeSet(1u<<5|1u<<4|1u<<3|1u<<2) && oldest==5);
        CHECK(p.ring.recover(&last)==kIOReturnSuccess && p.submit.recover(&ranges)==kIOReturnSuccess);
        p.submit.resume();
        CHECK(p.submit.detach()==kIOReturnSuccess);
        ++cases;
    }
    {
        /* UniXNU-piano (W-091): the last place of the 48-bit address space (range 26212) and the last range there is, in every set
         * (halt, recover, the fence history). Not counted in the cases. */
        uint32_t fence=0,oldest=0,last=0;NativeAdrenoRanges ranges;
        Path q;CHECK(exposed(q)==kIOReturnSuccess);
        const NativeAdrenoRanges both=NativeAdrenoRangeBit(26212)|NativeAdrenoRangeBit(65535);
        NativeAdrenoSubmitBuffer top{q.handle,0x800000,256};
        CHECK(q.submit.submit(&top,1,26212*8+7,&fence,nullptr,9)==kIOReturnSuccess && fence==1);
        CHECK(q.submit.submit(&top,1,65535*8,&fence,nullptr,7)==kIOReturnSuccess && fence==2);
        CHECK(q.submit.submit(&top,1,65536*8,&fence,nullptr,7)==kIOReturnBadArgument);   /* past the last range */
        CHECK(q.submit.rangesInFlight(0,2,&ranges)==kIOReturnSuccess && ranges==both && ranges.only()==UINT32_MAX);
        CHECK(q.submit.rangesInFlight(1,2,&ranges)==kIOReturnSuccess && ranges.only()==65535);
        CHECK(q.submit.halt(&ranges,&oldest)==kIOReturnSuccess && ranges==both && oldest==26212);
        CHECK(q.ring.recover(&last)==kIOReturnSuccess && q.submit.recover(&ranges)==kIOReturnSuccess && ranges==both && q.submit.outstanding()==0);
        q.submit.resume();
        CHECK(q.submit.detach()==kIOReturnSuccess);
    }
    /* A commit that poisons the ring retains every reference and disables execbuf until recover(). */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        cp.fail_publish=cp.publish+1;
        NativeAdrenoSubmitBuffer buffer{p.handle,0x800000,4096};
        uint32_t fence=0;
        CHECK(p.submit.submit(&buffer,1,0,&fence)==kIOReturnIOError);
        CHECK(!fence && p.submit.poisoned() && p.ring.poisoned());
        CHECK(p.submit.outstanding()==1 && p.submit.stats().poisoned_jobs==1);
        CHECK(p.object.deviceReferences()==2); /* never retired */
        CHECK(p.submit.detach()==kIOReturnBusy && p.submit.wait(1,&ringclock,10)==kIOReturnNotReady);
        CHECK(p.submit.submit(&buffer,1,0,&fence)==kIOReturnNotReady && p.submit.retireCompleted()==kIOReturnNotReady);
        CHECK(p.ring.detach()==kIOReturnBusy && p.vm.detach()==kIOReturnBusy);
        CHECK(p.object.release()==kIOReturnBusy);
        NativeAdrenoRanges ranges;uint32_t last=0;
        CHECK(p.ring.recover(&last)==kIOReturnSuccess && !p.ring.poisoned());
        CHECK(p.submit.recover(&ranges)==kIOReturnSuccess && ranges==rangeSet(1u) && !p.submit.poisoned() && p.object.deviceReferences()==1);
        CHECK(p.submit.submit(&buffer,1,0,&fence)==kIOReturnSuccess && fence==1);
        complete(1,cp.regs[0x0807]);
        CHECK(p.submit.waitAll(&ringclock,1000)==kIOReturnSuccess && p.submit.detach()==kIOReturnSuccess);
        ++cases;
    }
    /* Ring protects reservations and commits. Retire keeps ownership while a sweep drops Ring. */
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        int depth[3]{},taken[3]{};
        struct LockDepth {int (&depth)[3],(&taken)[3];} state{depth,taken};
        const NativeAdrenoSubmitLocks locks={&state,
            [](void *cookie,NativeAdrenoSubmitLock w) {
                auto &state=*static_cast<LockDepth *>(cookie);
                CHECK(!state.depth[w]);++state.depth[w];++state.taken[w];
            },
            [](void *cookie,NativeAdrenoSubmitLock w) {
                auto &state=*static_cast<LockDepth *>(cookie);
                CHECK(state.depth[w]==1);--state.depth[w];
            }};
        CHECK(p.submit.attachLocks(&locks)==kIOReturnSuccess);
        NativeAdrenoSubmitLocks broken=locks;broken.unlock=nullptr;
        CHECK(p.submit.attachLocks(&broken)==kIOReturnBadArgument);
        NativeAdrenoSubmitBuffer buffer{p.handle,0x800000,256};
        uint32_t fence=0;
        CHECK(p.submit.submit(&buffer,1,0,&fence,nullptr,5)==kIOReturnSuccess && taken[0]==2 && !taken[1] && !taken[2]);
        CHECK(p.submit.attachLocks(nullptr)==kIOReturnBusy);   /* not while a job is outstanding */
        CHECK(p.submit.wait(fence,&ringclock,2000)==kIOReturnTimeout && taken[0]>=3 && !depth[0]);   /* no lock while idle */
        complete(1,cp.regs[0x0807]);
        CHECK(p.submit.rangeOutstanding(0,8) && p.submit.retireCompleted()==kIOReturnSuccess && !p.submit.rangeOutstanding(0,8));
        {NativeAdrenoSubmitGuard guard(&p.submit,NativeAdrenoSubmitLockMemory);CHECK(depth[1]==1);}
        CHECK(!depth[0] && !depth[1] && !depth[2] && taken[2]);
        CHECK(p.submit.attachLocks(nullptr)==kIOReturnSuccess && p.submit.detach()==kIOReturnSuccess);
        ++cases;
    }
    /* A refused attach leaves both peers untouched. */
    {
        Path p;NativeAdrenoRing ring;NativeAdrenoSubmit submit;
        CHECK(submit.attach(nullptr,&ring)==kIOReturnBadArgument);
        CHECK(submit.attach(&p.vm,nullptr)==kIOReturnBadArgument);
        CHECK(submit.detach()==kIOReturnNotReady && submit.recover(nullptr)==kIOReturnNotReady && submit.halt(nullptr)==kIOReturnNotReady);
        CHECK(submit.submit(nullptr,1,0,nullptr)==kIOReturnBadArgument && !submit.issued(1) && !submit.lastSubmitted());
        ++cases;
    }
    /* M14 P0: the client range of every fence the object issued (rangesInFlight, the page-fault attribution of ARCHITECTURE 4.12.3),
     * kept after the job retires, forgotten 64 fences later; a fence it did not issue is unknown. The source goes through to the
     * ring's stamp (the queue meter's job attribution), external unless the caller names the render server. */
    unsigned historyCases=0;
    {
        Path p;CHECK(exposed(p)==kIOReturnSuccess);
        static std::vector<uint32_t> flags;
        flags.clear();
        const NativeAdrenoRingWaiter waiter={nullptr,
            [](void *,uint32_t,uint32_t,uint32_t *observed)->IOReturn {*observed=fencemem[1];return kIOReturnTimeout;},
            [](void *,uint32_t,uint32_t f) {flags.push_back(f);}};
        p.ring.setWaiter(&waiter);
        constexpr uint32_t R=NativeAdrenoRingSourceRender,E=NativeAdrenoRingSourceExternal,C=NativeAdrenoRingStampContext;
        NativeAdrenoSubmitBuffer buffer{p.handle,0x800000,256};
        uint32_t fence=0;NativeAdrenoRanges ranges;
        CHECK(p.submit.submit(&buffer,1,0,&fence,nullptr,5,R)==kIOReturnSuccess && fence==1);       /* range 0, the render server */
        CHECK(p.submit.submit(&buffer,1,3*8+1,&fence,nullptr,6)==kIOReturnSuccess && fence==2);     /* range 3 */
        CHECK(p.submit.submit(&buffer,1,1,&fence,nullptr,5,R)==kIOReturnSuccess && fence==3);       /* range 0 again */
        CHECK(p.submit.submit(&buffer,1,5*8,&fence,nullptr,7,E)==kIOReturnSuccess && fence==4);     /* range 5 */
        CHECK(flags==(std::vector<uint32_t>{R|C,E|C,R|C,E|C}));   /* every one a client switch */
        CHECK(p.submit.rangesInFlight(0,4,&ranges)==kIOReturnSuccess && ranges==rangeSet(1u|1u<<3|1u<<5));
        CHECK(p.submit.rangesInFlight(1,2,&ranges)==kIOReturnSuccess && ranges==rangeSet(1u<<3));   /* only fence 2 in flight */
        CHECK(p.submit.rangesInFlight(3,4,&ranges)==kIOReturnSuccess && ranges==rangeSet(1u<<5));
        CHECK(p.submit.rangesInFlight(4,4,&ranges)==kIOReturnSuccess && !ranges);         /* nothing in flight */
        CHECK(p.submit.rangesInFlight(4,3,&ranges)==kIOReturnUnsupported && !ranges);    /* a fence past the issued one */
        CHECK(p.submit.rangesInFlight(0,4,nullptr)==kIOReturnBadArgument);
        /* The kernel's own submission straight into the ring: its fence is not this object's. */
        const uint32_t nop[1]={0};
        uint32_t own=0;
        CHECK(p.ring.submit(nop,1,&own)==kIOReturnSuccess && own==5 && flags.back()==NativeAdrenoRingSourceKernel);
        CHECK(p.submit.rangesInFlight(3,5,&ranges)==kIOReturnUnsupported && !ranges);
        /* Retired jobs keep their entry; 64 later fences push the old ones out. */
        complete(5,cp.regs[0x0807]);
        CHECK(p.submit.retireCompleted()==kIOReturnSuccess && p.submit.outstanding()==0);
        CHECK(p.submit.rangesInFlight(1,2,&ranges)==kIOReturnSuccess && ranges==rangeSet(1u<<3));
        for(uint32_t n=0;n<64;++n) {
            CHECK(p.submit.submit(&buffer,1,2*8,&fence,nullptr,9)==kIOReturnSuccess);
            complete(fence,cp.regs[0x0807]);
            CHECK(p.submit.retireCompleted()==kIOReturnSuccess);
        }
        CHECK(fence==69 && p.submit.rangesInFlight(5,69,&ranges)==kIOReturnSuccess && ranges==rangeSet(1u<<2));   /* 64 fences of range 2 */
        CHECK(p.submit.rangesInFlight(1,2,&ranges)==kIOReturnUnsupported);   /* forgotten: its entry holds fence 66 */
        CHECK(p.submit.rangesInFlight(4,69,&ranges)==kIOReturnUnsupported);  /* 65 fences */
        p.ring.setWaiter(nullptr);
        CHECK(p.submit.detach()==kIOReturnSuccess);
        /* A new attachment forgets the old one's fences (the ring it gets may number them anew). */
        CHECK(p.submit.attach(&p.vm,&p.ring)==kIOReturnSuccess);
        CHECK(p.submit.rangesInFlight(68,69,&ranges)==kIOReturnUnsupported && !ranges);
        CHECK(p.submit.detach()==kIOReturnSuccess);
        NativeAdrenoSubmit idle;
        CHECK(idle.rangesInFlight(0,1,&ranges)==kIOReturnNotReady && !ranges);
        ++historyCases;
    }
    const unsigned extCases=extInflightCases();
    std::printf("PASS: %u ext-inflight cases (machdep.piano_gpu_ext_inflight 0/1/2/4/6, 7 and 100 as 6: an external range N deep in "
        "its reserved slot and the newest N - 1 shared slots, Busy past N, again after its oldest fence; a lowered N drains; several "
        "external ranges share only the newest five, range 0 keeps its slot and seven shared ones; replay and culprit isolation 4 and "
        "6 deep)\n",extCases);
    std::printf("PASS: %u fence history cases (the client range of each issued fence for the page-fault attribution: in-flight "
        "intervals, empty, past the issued fence, a kernel fence unknown, kept after retirement, forgotten after 64 and by a new "
        "attachment, more than 64 refused) and the stamp source passed through\n",historyCases);
    std::printf("PASS: %u execbuf cases over software SMMU/CP peers: exact framed IB packet and fence with no SMMU access, cache "
        "maintenance or TLBI on submit; 9 pre-reference refusals; a pool of job slots for any range and Busy only with work in "
        "flight; ring-full retry within 200 ms; teardown waits; halt/recover/resume; the hang's culprit range by fence (never a passed "
        "or poisoned job); poisoned-commit retention; lock hooks\n",cases);
}
/* Physical-page maintenance (imported BOs): record it; no host page is touched. */
/* Host double: the page attribute change of user BOs has no host equivalent (no host page is touched). */
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool){return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{return spans && count && reset?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!physical || !bytes || ((physical|bytes)&4095) || op>NativeAdrenoInvalidate)std::abort();
    ++fixture.physical_calls;fixture.physical_bytes+=bytes;return kIOReturnSuccess;
}
