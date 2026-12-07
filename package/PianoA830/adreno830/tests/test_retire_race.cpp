/* SPDX-License-Identifier: MIT */
/* The completion path against UniXNU/Adreno740 PR #37 "unlocked retire" (merge fabdf173f; 8d36d1afe, 44bedf06b), UniXNU-piano
 * 2026-12-08. Upstream's completion pass runs dc civac (acquireDeviceWrites over the BOs a retired job wrote) under the driver
 * lock; PR #37 splits it in two: beginRetireCompleted() collects and pins under the lock, the cache maintenance runs unlocked,
 * finishRetireCompleted() releases under it again, submit() answers Busy meanwhile, and imported BOs of other VMs stay out of the
 * unlocked pass.
 * Ours has nothing to move. NativeAdrenoSubmit::retireCompleted(), wait() and waitRange() hold the Ring lock across
 * NativeAdrenoVm::retireJobAfterCompletion() alone, which drops the job's device reference and its last-use fence: no cache
 * maintenance (NativeAdrenoMemory::acquireDeviceWrites has two callers, unmap() and acquireImported(), and only tests call the
 * second). The maintenance a BO gets is at its map, before a submission (the maintained list) and, for an own BO the CPU sees
 * cacheable, at its unmap. This test pins that: a later change that puts cache maintenance under the Ring lock at a retire fails
 * here, and is the place the two-phase retire of PR #37 belongs. It then races retireCompleted() and wait() against submits and
 * VM reads on the one ring, the Ring lock a real mutex (waitRange() retires through the same locked pass as retireCompleted()):
 * no use-after-free (the sanitizers), no fence lost or retired twice, every reference retired once, and the imported BO never
 * maintained at a submit or a retire.
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp NativeAdrenoSubmit.cpp Adreno830Status.cpp */
#include "XnuMemoryFixture.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoKopt.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
#define SMMU_BYTES 0x40000
#define CB 0x22000
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out)
{CHECK(out);*out={};return kIOReturnSuccess;}
/* The last cache operation each maintenance double was asked for (the checks name the operation, not only its count). The owned
 * double also sees the page tables' cleans (one per table transaction), so it keeps the calls over one BO of the test's apart. */
static NativeAdrenoCacheOperation last_physical_op=NativeAdrenoClean;
static const void *owned_filter=nullptr;
static unsigned owned_filtered=0;
static NativeAdrenoCacheOperation owned_filtered_op=NativeAdrenoClean;
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{
    CHECK(mapping && bytes && !(((uintptr_t)mapping|bytes)&4095));
    CHECK(op==NativeAdrenoClean || op==NativeAdrenoCleanInvalidate || op==NativeAdrenoInvalidate);
    if(mapping==owned_filter) {owned_filtered_op=op;++owned_filtered;}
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
    return at+NativeAdrenoRingPrologueWords+(reset?NativeAdrenoRingResetWords:0)+4*n+NativeAdrenoRingFramedFenceWords;
}
/* The CP finished everything up to fence (and consumed the ring up to rptr). */
static void complete(uint32_t fence,uint32_t rptr)
{
    fencemem[1]=fence;fencemem[0]=rptr;
}

/* ---------------------------------------------------------------------------------------------------------------------------------
 * The BO kinds a job can reference, at coherence level 0 (every GPU mapping non-cacheable: the most maintenance the driver has).
 * exposed() mapped the own write-combined BO (p.object, read/write at kOwnWcIova: the default user BO). */
namespace {
constexpr size_t kKindBytes=8192;
/* Inside the fixture's 64 KiB region [0x800000, 0x810000): two pages each. */
constexpr uint64_t kOwnWcIova=0x800000,kOwnCachedIova=0x802000,kImportRwIova=0x804000,kImportRoIova=0x806000;
constexpr uint32_t kRaceJobs=512;
struct Kinds {
    NativeAdrenoMemory own_cached,import_rw,import_ro;
    uint64_t h_own_cached=0,h_import_rw=0,h_import_ro=0;   /* the VM's mapping handles */
    /* Explicit attributes, as the kernel's own map() takes them: read/write (3) or read only (1), never write-back, outer shareable. */
    IOReturn map(Path &p)
    {
        void *task=reinterpret_cast<void *>(3);
        IOReturn status=own_cached.allocate(kKindBytes,40,false,kKindBytes);
        /* From here the owned double counts the calls over this BO's CPU view alone (its zero fill at the allocation came first). */
        owned_filter=own_cached.mapping();owned_filtered=0;
        if(!status)status=import_rw.importTask(task,0x4000,kKindBytes,40,kKindBytes);
        if(!status)status=import_ro.importTask(task,0xa000,kKindBytes,40,kKindBytes);
        if(!status)status=p.vm.map(&own_cached,0,kOwnCachedIova,3,0,2,&h_own_cached);
        if(!status)status=p.vm.map(&import_rw,0,kImportRwIova,3,0,2,&h_import_rw);
        if(!status)status=p.vm.map(&import_ro,0,kImportRoIova,1,0,2,&h_import_ro);
        return status;
    }
};
/* The Ring lock as a real mutex for the threads below (the publish shell's g.ring_lock). */
struct RaceLock {std::mutex mutex;};
static void raceLock(void *cookie,NativeAdrenoSubmitLock which)
{
    CHECK(which==NativeAdrenoSubmitLockRing);
    static_cast<RaceLock *>(cookie)->mutex.lock();
}
static void raceUnlock(void *cookie,NativeAdrenoSubmitLock which)
{
    CHECK(which==NativeAdrenoSubmitLockRing);
    static_cast<RaceLock *>(cookie)->mutex.unlock();
}
struct RaceResult {
    unsigned checks=0,jobs=0,busy=0,retries=0,retires=0,waits=0,wait_timeouts=0,completes=0,probes=0;
};
}

/* 1. Where a BO's cache maintenance is (and is not): at its map, before a submission, at its unmap of an own BO the CPU sees
 * cacheable; never at a retire, whichever entry point retires the job. */
static unsigned maintenanceSites()
{
    Path p;CHECK(exposed(p)==kIOReturnSuccess);
    Kinds k;
    unsigned cache=fixture.cache_calls,physical=fixture.physical_calls,checks=0;
    CHECK(k.map(p)==kIOReturnSuccess);
    /* The cacheable own BO: cleaned and invalidated once, at its map. Both imports at their maps too: the GPU-written one cleaned and
     * invalidated first, the read-only one last (cleaned). The maps' table transactions clean their table page as well: not counted. */
    CHECK(owned_filtered==1 && owned_filtered_op==NativeAdrenoCleanInvalidate);++checks;
    CHECK(fixture.physical_calls==physical+k.import_rw.spanCount()+k.import_ro.spanCount() &&
          last_physical_op==NativeAdrenoClean);++checks;
    CHECK(p.vm.maintainedCount()==2);++checks;   /* the read-only import and the cacheable own BO: what a submission cleans */
    const NativeAdrenoSubmitBuffer all[4]={{p.handle,kOwnWcIova,4096},{k.h_own_cached,kOwnCachedIova,4096},
                                           {k.h_import_rw,kImportRwIova,4096},{k.h_import_ro,kImportRoIova,4096}};
    uint32_t fence=0;
    cache=fixture.cache_calls;physical=fixture.physical_calls;owned_filtered=0;
    CHECK(p.submit.submit(all,4,0,&fence)==kIOReturnSuccess && fence==1 && cp.regs[0x0807]==after(0,4,true));
    CHECK(owned_filtered==1 && owned_filtered_op==NativeAdrenoClean &&
          fixture.physical_calls==physical+k.import_ro.spanCount());++checks;   /* the submission's clean, under the Ring lock */
    /* retireCompleted(): the fence interrupt's retire call (Adreno830Start's irqRetire) and the DCVS tick's fallback. */
    cache=fixture.cache_calls;physical=fixture.physical_calls;owned_filtered=0;
    complete(1,cp.regs[0x0807]);
    CHECK(p.submit.retireCompleted()==kIOReturnSuccess);
    CHECK(fixture.cache_calls==cache && fixture.physical_calls==physical && !owned_filtered);++checks;   /* the retire: no cache maintenance at all */
    CHECK(p.submit.outstanding()==0 && p.submit.stats().completed==1 && p.submit.stats().references_retired==4);++checks;
    CHECK(p.object.deviceReferences()==1 && k.own_cached.deviceReferences()==1 && k.import_rw.deviceReferences()==1 &&
          k.import_ro.deviceReferences()==1);++checks;   /* the mappings' references alone */
    CHECK(p.vm.idle(p.handle) && p.vm.idle(k.h_own_cached) && p.vm.idle(k.h_import_rw) && p.vm.idle(k.h_import_ro));++checks;
    /* wait(): the fenced wait releases the completed job itself. */
    CHECK(p.submit.submit(all,4,8,&fence)==kIOReturnSuccess && fence==2);
    cache=fixture.cache_calls;physical=fixture.physical_calls;owned_filtered=0;
    complete(2,cp.regs[0x0807]);
    CHECK(p.submit.wait(2,&ringclock,1000)==kIOReturnSuccess);
    CHECK(fixture.cache_calls==cache && fixture.physical_calls==physical && !owned_filtered);++checks;
    /* waitRange(): a teardown's wait of every job (waitAll) reaps on its way. */
    CHECK(p.submit.submit(all,4,16,&fence)==kIOReturnSuccess && fence==3);
    cache=fixture.cache_calls;physical=fixture.physical_calls;owned_filtered=0;
    complete(3,cp.regs[0x0807]);
    CHECK(p.submit.waitAll(&ringclock,1000)==kIOReturnSuccess);
    CHECK(fixture.cache_calls==cache && fixture.physical_calls==physical && !owned_filtered);++checks;
    const NativeAdrenoSubmitStats stats=p.submit.stats();
    CHECK(stats.submissions==3 && stats.completed==3 && stats.references_held==12 && stats.references_retired==12);++checks;
    /* The unmap is where an own BO the CPU sees cacheable drops the lines the GPU's writes made stale: once, the whole BO, an
     * invalidate only. Never an import (either direction), never a write-combined BO. (The unmaps' table transactions clean their
     * table page: the counts here are the BO's alone.) */
    physical=fixture.physical_calls;owned_filtered=0;
    CHECK(p.vm.unmap(k.h_import_rw)==kIOReturnSuccess && p.vm.unmap(k.h_import_ro)==kIOReturnSuccess &&
          p.vm.unmap(p.handle)==kIOReturnSuccess);
    CHECK(fixture.physical_calls==physical && !owned_filtered);++checks;
    CHECK(p.vm.unmap(k.h_own_cached)==kIOReturnSuccess && owned_filtered==1 &&
          owned_filtered_op==NativeAdrenoInvalidate);++checks;
    CHECK(p.submit.detach()==kIOReturnSuccess && p.ring.wait(3,&ringclock,0,nullptr)==NativeAdrenoRingFenceComplete);
    CHECK(p.ring.detach()==kIOReturnSuccess && p.vm.detach()==kIOReturnSuccess);
    CHECK(ArmSmmu4KFaultStreams(&smmuio,&streams,&route_result)==ArmSmmu4KSuccess);
    CHECK(k.own_cached.release()==kIOReturnSuccess && k.import_rw.release()==kIOReturnSuccess &&
          k.import_ro.release()==kIOReturnSuccess && p.object.release()==kIOReturnSuccess);
    CHECK(p.tables.retireAfterQuiescence()==kIOReturnSuccess && p.tables.release()==kIOReturnSuccess);
    return checks;
}

/* 2. Retire racing submit on the one ring, with the Ring lock a real mutex: a client submits (the external ranges' queues), the CP
 * completes in order (the memptrs page), the fence interrupt's retire call and a fenced wait retire, and a fourth thread reads
 * the VM's and the submit object's answers meanwhile. */
static RaceResult retireRacingSubmit()
{
    Path p;CHECK(exposed(p)==kIOReturnSuccess);
    Kinds k;CHECK(k.map(p)==kIOReturnSuccess);
    /* Only the two BOs nothing maintains per submission stay mapped (the write-combined own BO and the GPU-written import), so
     * any maintenance during the race would be a submit's or a retire's own doing. */
    CHECK(p.vm.unmap(k.h_import_ro)==kIOReturnSuccess && p.vm.unmap(k.h_own_cached)==kIOReturnSuccess);
    CHECK(k.import_ro.release()==kIOReturnSuccess && k.own_cached.release()==kIOReturnSuccess);
    RaceLock ring;
    owned_filter=nullptr;   /* the first part's BO is gone: the owned double counts everything again, and nothing is to come */
    const NativeAdrenoSubmitLocks hooks{&ring,raceLock,raceUnlock};
    CHECK(p.submit.attachLocks(&hooks)==kIOReturnSuccess);
    const unsigned cache=fixture.cache_calls,physical=fixture.physical_calls;
    struct Race {
        std::atomic<uint32_t> newest{0};        /* the newest fence the submitter holds */
        std::atomic<bool> submitting{true};
        std::atomic<int> failure{0};
        unsigned busy=0,retries=0,retires=0,waits=0,wait_timeouts=0,completes=0,probes=0;
    } race;
    const NativeAdrenoSubmitBuffer two[2]={{p.handle,kOwnWcIova,4096},{k.h_import_rw,kImportRwIova,4096}};
    RaceResult result;
    std::thread submitter([&] {
        unsigned jobs=0;
        for(;jobs<kRaceJobs;) {
            uint32_t fence=0,retry=0;
            const IOReturn status=p.submit.submit(two,2,(jobs%8)*NativeAdrenoSubmitRangeQueues,&fence,&retry);
            if(status==kIOReturnSuccess) {race.newest.store(fence,std::memory_order_release);++jobs;continue;}
            if(status==kIOReturnBusy)++race.busy;                      /* the range's job slots are in flight */
            else if(status==NativeAdrenoSubmitRetry)++race.retries;    /* the ring is full */
            else {race.failure.store(int(status),std::memory_order_relaxed);break;}
            std::this_thread::yield();
        }
        result.jobs=jobs;
        race.submitting.store(false,std::memory_order_release);
    });
    std::thread completer([&] {
        /* The CP: in order and together, the ring space and the completed fence as it publishes them (the memptrs page). */
        uint32_t done=0;
        for(;;) {
            uint32_t newest=0,rptr=0;
            {
                NativeAdrenoSubmitGuard held(&p.submit,NativeAdrenoSubmitLockRing);
                newest=p.ring.lastSubmitted();rptr=cp.regs[0x0807];   /* the WPTR the last submission wrote */
            }
            if(newest==done) {
                if(!race.submitting.load(std::memory_order_acquire))break;
                std::this_thread::yield();
                continue;
            }
            std::this_thread::yield();   /* the packets take their time */
            __atomic_store_n(&fencemem[0],rptr,__ATOMIC_RELEASE);
            __atomic_store_n(&fencemem[1],newest,__ATOMIC_RELEASE);
            done=newest;++race.completes;
        }
    });
    const auto done=[&] {
        return !race.failure.load(std::memory_order_relaxed) &&
               (race.submitting.load(std::memory_order_acquire) || p.submit.outstanding());
    };
    std::thread retirer([&] {
        /* The fence interrupt's retire call and, now and then, a fenced wait: until every job is retired. */
        while(done()) {
            const IOReturn status=p.submit.retireCompleted();
            if(status) {race.failure.store(int(status),std::memory_order_relaxed);break;}
            ++race.retires;
            const uint32_t fence=race.newest.load(std::memory_order_acquire);
            if(fence && !(race.retires&7u)) {
                const IOReturn waited=p.submit.wait(fence,&ringclock,2000);
                if(waited==kIOReturnTimeout)++race.wait_timeouts;
                else if(waited!=kIOReturnSuccess) {race.failure.store(int(waited),std::memory_order_relaxed);break;}
                else ++race.waits;
            }
            std::this_thread::yield();
        }
    });
    std::thread prober([&] {
        /* What a client's thread reads while another's job retires: the VM's idle and last-use answers, the submit object's. */
        while(done()) {
            (void)p.vm.idle(p.handle);(void)p.vm.idle(k.h_import_rw);(void)p.vm.lastUse(k.h_import_rw);
            (void)p.submit.outstanding();
            const uint32_t fence=race.newest.load(std::memory_order_acquire);
            if(fence)(void)p.submit.completed(fence);
            ++race.probes;
            std::this_thread::yield();
        }
    });
    submitter.join();completer.join();retirer.join();prober.join();
    CHECK(race.failure.load()==0 && result.jobs==kRaceJobs);
    (void)p.submit.retireCompleted();
    const NativeAdrenoSubmitStats stats=p.submit.stats();
    CHECK(stats.submissions==kRaceJobs && stats.completed==kRaceJobs);++result.checks;   /* every fence issued retired, none twice */
    CHECK(stats.references_held==2*kRaceJobs && stats.references_retired==2*kRaceJobs);++result.checks;   /* each reference once */
    CHECK(stats.poisoned_jobs==0 && stats.abandoned==0 && !p.submit.poisoned());++result.checks;
    CHECK(p.submit.outstanding()==0 && p.submit.lastSubmitted()==kRaceJobs);++result.checks;
    for(uint32_t fence=1;fence<=kRaceJobs;++fence)CHECK(p.submit.completed(fence));
    CHECK(p.object.deviceReferences()==1 && k.import_rw.deviceReferences()==1);++result.checks;   /* the mappings' alone */
    CHECK(p.vm.idle(p.handle) && p.vm.idle(k.h_import_rw) && !p.vm.lastUse(p.handle) && !p.vm.lastUse(k.h_import_rw));++result.checks;
    /* No cache maintenance under the Ring lock anywhere in the race: the imported BO was maintained at neither a submit nor a retire. */
    CHECK(fixture.cache_calls==cache && fixture.physical_calls==physical);++result.checks;
    CHECK(p.vm.unmap(k.h_import_rw)==kIOReturnSuccess && p.vm.unmap(p.handle)==kIOReturnSuccess);
    CHECK(fixture.physical_calls==physical);++result.checks;   /* nor at the import's unmap (the unmaps clean their table page) */
    CHECK(p.submit.detach()==kIOReturnSuccess && p.ring.wait(kRaceJobs,&ringclock,0,nullptr)==NativeAdrenoRingFenceComplete);
    CHECK(p.ring.detach()==kIOReturnSuccess && p.vm.detach()==kIOReturnSuccess);
    CHECK(ArmSmmu4KFaultStreams(&smmuio,&streams,&route_result)==ArmSmmu4KSuccess);
    CHECK(k.import_rw.release()==kIOReturnSuccess && p.object.release()==kIOReturnSuccess);
    CHECK(p.tables.retireAfterQuiescence()==kIOReturnSuccess && p.tables.release()==kIOReturnSuccess);
    result.busy=race.busy;result.retries=race.retries;result.retires=race.retires;result.waits=race.waits;
    result.wait_timeouts=race.wait_timeouts;result.completes=race.completes;result.probes=race.probes;
    return result;
}

int main()
{
    const unsigned level=NativeAdrenoVm::coherence();
    NativeAdrenoVm::setCoherence(NativeAdrenoCoherenceOff);
    const unsigned sites=maintenanceSites();
    const RaceResult race=retireRacingSubmit();
    NativeAdrenoVm::setCoherence(level);
    std::printf("PASS: the retire holds the Ring lock across no cache maintenance (%u checks: an own write-combined BO, an own cacheable "
        "BO, a GPU-written and a read-only import at coherence level 0 are maintained at their map, before a submission and at the "
        "unmap of the cacheable own BO, never by retireCompleted, wait or waitRange); retire racing submit passed: %u jobs (%u Busy, %u "
        "ring-full retries), %u retires, %u fenced waits (%u timeouts), %u completions, %u concurrent VM and submit reads; no fence lost "
        "or retired twice, every reference retired once, the imported BO maintained at no submit and no retire\n",
        sites,race.jobs,race.busy,race.retries,race.retires,race.waits,race.wait_timeouts,race.completes,race.probes);
    return 0;
}

/* Host doubles: the page attribute change of user BOs has no host equivalent (no host page is touched); the physical-page
 * maintenance is recorded, with the last operation of each kind, and touches no host page either. */
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool){return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{return spans && count && reset?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!physical || !bytes || ((physical|bytes)&4095) || op>NativeAdrenoInvalidate)std::abort();
    last_physical_op=op;
    ++fixture.physical_calls;fixture.physical_bytes+=bytes;return kIOReturnSuccess;
}
