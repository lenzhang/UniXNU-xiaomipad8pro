/* SPDX-License-Identifier: MIT */
/* The completion path against UniXNU/Adreno740 PR #37 "unlocked retire" (merge fabdf173f; 8d36d1afe, 44bedf06b), UniXNU-piano
 * 2026-12-08. The submit object serializes sweeps and recovery while it drops job references outside the Ring lock, and does no cache
 * maintenance on retirement: what a BO gets is at its map, before a submission, and at the unmap of a CPU-cacheable own BO. Race
 * retireCompleted() and wait() against submits on all rings and VM reads: every reference retires once, and no fence is dropped.
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp A830Rings.cpp NativeAdrenoSubmit.cpp Adreno830Status.cpp tests/A830HostSched.cpp */
#include "SubmitRig.h"
#include <atomic>
#include <thread>

namespace {
using Operations=std::vector<NativeAdrenoCacheOperation>;
constexpr size_t Bytes=8192;
constexpr uint64_t CachedIova=SubmitRig::FreeVa,WrittenIova=SubmitRig::FreeVa+0x2000,ReadIova=SubmitRig::FreeVa+0x4000;
constexpr uint32_t Jobs=512;

/* The kinds of BO a job can reference, at coherence level 0 (every GPU mapping non-cacheable: the most maintenance the driver has). The
 * rig's own object is the default user BO, write-combined. */
struct Kinds {
    NativeAdrenoMemory cached,written,read;   /* an own BO the CPU sees cacheable; imports the GPU writes, and only reads */
    uint64_t handles[3]={};
    explicit Kinds(SubmitRig &p)
    {
        void *task=reinterpret_cast<void *>(3);
        CHECK(!cached.allocate(Bytes,40,false,Bytes) && !written.importTask(task,0x4000,Bytes,40,Bytes) && !read.importTask(task,0xa000,Bytes,40,Bytes));
        rigCache={};
        CHECK(!p.vm.map(&cached,0,CachedIova,3,0,2,&handles[0]) && !p.vm.map(&written,0,WrittenIova,3,0,2,&handles[1]) &&
              !p.vm.map(&read,0,ReadIova,1,0,2,&handles[2]));
    }
    Operations ofCached() const {const auto at=rigCache.owned.find(cached.mapping());return at==rigCache.owned.end()?Operations{}:at->second;}
};

unsigned maintenanceSites()
{
    unsigned checks=0;
    SubmitRig p;
    Kinds k(p);
    p.cp.irq=[&] {p.cp.rings.look();};
    CHECK((k.ofCached()==Operations{NativeAdrenoCleanInvalidate}));++checks;
    CHECK(rigCache.physical.size()==k.written.spanCount()+k.read.spanCount() && rigCache.physical.back()==NativeAdrenoClean);++checks;
    CHECK(p.vm.maintainedCount()==2);++checks;   /* the read-only import and the cacheable own BO: what a submission cleans */
    const NativeAdrenoSubmitBuffer all[4]={{p.handle,SubmitRig::Va,4096},{k.handles[0],CachedIova,4096},{k.handles[1],WrittenIova,4096},
                                           {k.handles[2],ReadIova,4096}};
    const auto idle=[&] {return p.settled() && k.cached.deviceReferences()==1 && k.written.deviceReferences()==1 && k.read.deviceReferences()==1;};
    for(unsigned way=0;way<3;++way) {
        uint32_t fence=0;
        rigCache={};
        CHECK(p.submit->submit(all,4,way*NativeAdrenoSubmitRangeQueues,&fence)==kIOReturnSuccess && fence==way+1);
        CHECK((k.ofCached()==Operations{NativeAdrenoClean}) && rigCache.physical.size()==k.read.spanCount() && !idle());++checks;
        p.cp.run();
        rigCache={};
        /* the fence interrupt's retire call, a client's fenced wait, a teardown's wait */
        CHECK((way==0?p.submit->retireCompleted():way==1?p.submit->wait(fence,nullptr,0):p.submit->waitAll(nullptr,0))==kIOReturnSuccess);
        CHECK(rigCache.owned.empty() && rigCache.physical.empty() && idle());++checks;
    }
    const NativeAdrenoSubmitStats stats=p.submit->stats();
    CHECK(stats.submissions==3 && stats.completed==3 && stats.references_held==12 && stats.references_retired==12);++checks;
    CHECK(!p.vm.unmap(k.handles[1]) && !p.vm.unmap(k.handles[2]) && rigCache.physical.empty() && k.ofCached().empty());++checks;
    CHECK(!p.vm.unmap(k.handles[0]) && (k.ofCached()==Operations{NativeAdrenoInvalidate}));++checks;
    CHECK(!k.cached.release() && !k.written.release() && !k.read.release());
    return checks;
}

struct Counts {unsigned busy=0,retries=0,retires=0,waits=0,timeouts=0,steps=0,probes=0;};
Counts retireRacingSubmit()
{
    SubmitRig p;
    Kinds k(p);
    /* Only the two BOs nothing maintains per submission stay, so any maintenance during the race would be a submit's or a retire's own. */
    CHECK(!p.vm.unmap(k.handles[2]) && !p.vm.unmap(k.handles[0]) && !k.read.release() && !k.cached.release());
    rigCache={};
    p.cp.irq=[&] {p.cp.rings.look();};
    Counts n;
    std::atomic<uint32_t> newest{0};
    std::atomic<bool> submitting{true};
    std::atomic<int> failure{0};
    const NativeAdrenoSubmitBuffer two[2]={{p.handle,SubmitRig::Va,4096},{k.handles[1],WrittenIova,4096}};
    const auto running=[&] {return !failure.load() && (submitting.load(std::memory_order_acquire) || p.submit->outstanding());};
    std::thread submitter([&] {
        for(unsigned jobs=0;jobs<Jobs;) {
            uint32_t fence=0,retry=0;
            const uint32_t range=jobs%8;
            const IOReturn status=p.submit->submit(two,2,range*NativeAdrenoSubmitRangeQueues,&fence,&retry,100+range,
                range?NativeAdrenoRingSourceExternal:NativeAdrenoRingSourceRender);
            if(status==kIOReturnSuccess) {newest.store(fence,std::memory_order_release);++jobs;continue;}
            if(status==kIOReturnBusy)++n.busy;
            else if(status==NativeAdrenoSubmitRetry)++n.retries;
            else {failure.store(int(status));break;}
            std::this_thread::yield();
        }
        submitting.store(false,std::memory_order_release);
    });
    std::thread gpu([&] {
        while(running()) {
            bool ended=false;
            {
                NativeAdrenoSubmitGuard held(p.submit.get(),NativeAdrenoSubmitLockRing);   /* the machine is not made for two threads */
                ended=p.cp.step();
                p.cp.rings.look();
                p.cp.pass(ended?0:100000);
            }
            n.steps+=ended;
            std::this_thread::yield();
        }
    });
    std::thread retirer([&] {
        /* The fence interrupt's retire call and, now and then, a fenced wait: until every job is retired. */
        while(running()) {
            if(const IOReturn status=p.submit->retireCompleted()) {failure.store(int(status));break;}
            const uint32_t fence=newest.load(std::memory_order_acquire);
            if(fence && !(++n.retires&7u)) {
                const IOReturn waited=p.submit->wait(fence,nullptr,0);
                if(waited==kIOReturnTimeout)++n.timeouts;
                else if(waited) {failure.store(int(waited));break;}
                else ++n.waits;
            }
            std::this_thread::yield();
        }
    });
    std::thread prober([&] {
        /* What a client's thread reads while another's job retires: the VM's idle and last-use answers, the submit object's. */
        while(running()) {
            (void)p.vm.idle(p.handle);(void)p.vm.idle(k.handles[1]);(void)p.vm.lastUse(k.handles[1]);
            if(const uint32_t fence=newest.load(std::memory_order_acquire))(void)p.submit->completed(fence);
            ++n.probes;
            std::this_thread::yield();
        }
    });
    submitter.join();gpu.join();retirer.join();prober.join();
    CHECK(!failure.load());
    p.retire();
    const NativeAdrenoSubmitStats stats=p.submit->stats();
    CHECK(stats.submissions==Jobs && stats.completed==Jobs && n.steps==Jobs && p.cp.ran.size()==2*Jobs);   /* every one ran and retired, once */
    CHECK(stats.references_held==2*Jobs && stats.references_retired==2*Jobs && !stats.poisoned_jobs && !stats.abandoned);
    CHECK(p.submit->lastSubmitted()==Jobs && p.settled() && k.written.deviceReferences()==1);
    for(uint32_t fence=1;fence<=Jobs;++fence)CHECK(p.submit->completed(fence));
    CHECK(p.vm.idle(p.handle) && p.vm.idle(k.handles[1]));
    CHECK(rigCache.owned.empty() && rigCache.physical.empty());
    CHECK(!p.vm.unmap(k.handles[1]) && rigCache.physical.empty() && !k.written.release());
    return n;
}
}

int main()
{
    const unsigned level=NativeAdrenoVm::coherence();
    NativeAdrenoVm::setCoherence(NativeAdrenoCoherenceOff);
    const unsigned sites=maintenanceSites();
    const Counts n=retireRacingSubmit();
    NativeAdrenoVm::setCoherence(level);
    std::printf("PASS: a retire does no cache maintenance (%u checks); retire racing submit on four rings: %u jobs (%u Busy, %u retries), %u "
        "retires, %u fenced waits (%u timeouts), %u concurrent reads; no fence lost or retired twice, every reference retired once\n",
        sites,Jobs,n.busy,n.retries,n.retires,n.waits,n.timeouts,n.probes);
}
