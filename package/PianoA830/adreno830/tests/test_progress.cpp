/* SPDX-License-Identifier: MIT */
/* Exact completion per queue: the progress page a client maps read-only (NativeAdrenoAbiProgress), written by the real submit
 * object at its own retirement and discard points. The real ring, VM, submit object and user-client core run over register peers.
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp NativeAdrenoSubmit.cpp NativeAdrenoUserClient.cpp NativeAdrenoTimer.cpp Adreno830Status.cpp */
#include "XnuMemoryFixture.h"
#include "NativeAdrenoUserClient.h"
#define task_t mach_host_task_t   /* the fixture has its own */
#include <mach/mach.h>
#include <mach/mach_vm.h>
#undef task_t
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>
#undef PAGE_SIZE
#define PAGE_SIZE 4096    /* the tablet's kernel: the record takes several of its pages */
#include "NativeAdrenoProgress.h"
static_assert(sizeof(NativeAdrenoAbiProgress)>PAGE_SIZE);
#undef PAGE_SIZE
#define PAGE_SIZE 16384   /* this host's page: the protection case maps the memory for real */
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}++checks;}while(0)
static unsigned checks;
#define SMMU_BYTES 0x40000
#define CB 0x22000
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out) {*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *,size_t,NativeAdrenoCacheOperation) {return kIOReturnSuccess;}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *,size_t,bool) {return kIOReturnSuccess;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *,size_t,uint32_t *) {return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t,size_t,NativeAdrenoCacheOperation) {return kIOReturnSuccess;}
extern "C" int proc_selfpid(void);
int proc_selfpid(void) {return 100;}

/* The ring's 64-bit issue count, to start a case just before the 32-bit fence wraps (four billion submissions away). */
static uint64_t &issuedOf(NativeAdrenoRing &);
template<uint64_t NativeAdrenoRing::*Member> struct Reach {friend uint64_t &issuedOf(NativeAdrenoRing &ring) {return ring.*Member;}};
template struct Reach<&NativeAdrenoRing::issued_>;

static uint32_t mmio[SMMU_BYTES/4];
static int cookie;
static int mread32(void *,size_t at,uint32_t *v) {*v=mmio[at/4];return 0;}
static int mread64(void *,size_t at,uint64_t *v) {std::memcpy(v,mmio+at/4,8);return 0;}
static int mwrite32(void *,size_t at,uint32_t v) {mmio[at/4]=v;return 0;}
static int mwrite64(void *,size_t at,uint64_t v) {std::memcpy(mmio+at/4,&v,8);return 0;}
static int mbarrier(void *) {return 0;}
static uint32_t cpregs[0x10000];
static uint64_t clock_us;
static int cwrite(void *,uint32_t reg,uint32_t v) {cpregs[reg]=v;return 0;}
static int cread(void *,uint32_t reg,uint32_t *v) {*v=cpregs[reg];return 0;}
static int cbarrier(void *) {return 0;}
static int cpublish(void *,const volatile uint32_t *,size_t) {return 0;}
static int cacquire(void *,volatile uint32_t *,size_t) {return 0;}
static uint64_t cnow(void *) {return clock_us;}
static int cidle(void *) {clock_us+=1000;return 0;}
static uint32_t ringmem[8192],fencemem[1024],store[NativeAdrenoSubmitReplayStoreWords];
static NativeAdrenoRingIo ringio{&cookie,cwrite,cread,cbarrier,nullptr,nullptr,nullptr};
static NativeAdrenoRingCache ringcache{&cookie,cpublish,cacquire};
static NativeAdrenoRingClock ringclock{&cookie,cnow,cidle};
enum : uint64_t {Base=0x800000,ArenaBytes=0x10000,Window=0x8000};

struct Client {
    NativeAdrenoUserClient core;
    NativeAdrenoStatus status;
    NativeAdrenoProgressPage memory;
    const NativeAdrenoAbiProgress *page=nullptr;
    uint64_t code=0,iova=0;
    unsigned trips=0;   /* WaitFence calls */
    void map()
    {
        IOOptionBits options=0;
        IOBufferMemoryDescriptor *d=memory.share(status,&options);
        CHECK(d && options==(kIOMapAnywhere|kIOMapReadOnly) && d->getLength()>=sizeof(NativeAdrenoAbiProgress));
        page=static_cast<const NativeAdrenoAbiProgress *>(d->getBytesNoCopy());
        d->release();   /* the box keeps its own reference */
    }
    uint32_t submit(uint64_t queue=0,int line=__builtin_LINE())
    {
        NativeAdrenoSubmitCommands commands{};
        commands.buffer_count=1;commands.queue=queue;commands.buffers[0]={code,iova,1024};
        NativeAdrenoAbiSubmitReply reply{};
        const IOReturn status_=core.submit(&commands,&reply,&ringclock);
        if(status_)std::fprintf(stderr,"submit from line %d: %#x\n",line,unsigned(status_));
        CHECK(status_==kIOReturnSuccess && reply.fence);
        return uint32_t(reply.fence);
    }
    IOReturn ask(uint64_t fence,uint64_t timeout_ns=0)
    {
        const NativeAdrenoAbiWaitFence request{fence,timeout_ns};
        ++trips;
        return core.waitFence(&request,&ringclock);
    }
    bool succeeded(uint64_t fence,uint64_t queue=0) const {return NativeAdrenoAbiFenceSucceeded(page,queue,fence)!=0;}
    /* A client's question: the page first, else the kernel. */
    IOReturn wait(uint64_t fence,uint64_t queue=0,uint64_t timeout_ns=0)
    {return succeeded(fence,queue)?kIOReturnSuccess:ask(fence,timeout_ns);}
};
struct Rig {
    ArmSmmu4KStreamState streams{};
    ArmSmmu4KStream routes[2]={{2,0},{4,1}};
    ArmSmmu4KStreamResult routed;
    ArmSmmu4KIo io{&cookie,SMMU_BYTES,mread32,mread64,mwrite32,mwrite64,mbarrier};
    ArmSmmu4KContextConfig context{};
    ArmSmmu4KContextImage image;
    NativeAdrenoMemory tables;
    ArmSmmu4KLiveArena arena;
    ArmSmmu4KLiveState state{};
    ArmSmmu4KLiveVisibility visibility;
    NativeAdrenoVm vm;
    NativeAdrenoRing ring;
    NativeAdrenoSubmit submit;
    Client a,b;   /* the render server's range, and an external client's */
    explicit Rig(uint64_t issued=0)
    {
        std::memset(mmio,0,sizeof mmio);std::memset(cpregs,0,sizeof cpregs);std::memset(fencemem,0,sizeof fencemem);clock_us=0;
        mmio[0x20/4]=(1u<<30)|(1u<<27)|(4u<<9)|8;mmio[0x24/4]=0x40000010;mmio[0x28/4]=0x1433;mmio[0]=0x436;
        for(unsigned i=0;i<8;++i)mmio[(0xc00+4*i)/4]=0x20000;
        mmio[0x800/4]=1u<<31|9;mmio[0xc00/4]=3;
        CHECK(!tables.allocate(32*4096,40,true,32*4096));
        CHECK(!NativeAdrenoPrepareSmmuMemory(&tables,32,40,Base,ArenaBytes,0,16,&arena,&state,&visibility));
        context.lower=&arena.config;context.lower_tables=&state.tables;context.id0=mmio[0x20/4];context.id2=mmio[0x28/4];
        context.asid=1;context.coherent_walk=1;context.continue_after_fault=1;
        ArmSmmu4KContextConfig actual=context;
        CHECK(ArmSmmu4KEncodeContext(&actual,&image)==ArmSmmu4KSuccess);
        mmio[0x1008/4]=image.cbar;mmio[0x1808/4]=image.cba2r;
        mmio[CB/4]=image.sctlr;mmio[(CB+0x10)/4]=image.tcr2;mmio[(CB+0x30)/4]=image.tcr;
        std::memcpy(mmio+(CB+0x20)/4,&image.ttbr0,8);std::memcpy(mmio+(CB+0x28)/4,&image.ttbr1,8);mmio[(CB+0x38)/4]=image.mair0;
        CHECK(!ArmSmmu4KAttachStreams(&io,&streams,routes,2,2,&context,&routed));
        NativeAdrenoVmRegion lower={&tables,&arena,&state};
        CHECK(!vm.attach(&io,&context,&streams,&lower,nullptr,1024,1000));
        vm.setFenceSource(&fencemem[1]);
        CHECK(!ring.attach(&ringio,&ringcache,ringmem,sizeof ringmem,0x100000,fencemem,sizeof fencemem,0x108000));
        if(issued) {issuedOf(ring)=issued;fencemem[1]=fencemem[3]=uint32_t(issued);}
        CHECK(!submit.attach(&vm,&ring) && !submit.attachReplayStore(store,NativeAdrenoSubmitReplayStoreWords));
        open(a,0);open(b,1);
    }
    void open(Client &c,uint32_t place)
    {
        c.iova=Base+place*Window;
        CHECK(!c.core.open(NativeAdrenoAbiVersion,&vm,&submit,&ring,32,36));
        CHECK(!c.core.setScope(place*NativeAdrenoAbiMaxQueues,c.iova,Window) && !c.core.attachStatus(&c.status));
        const NativeAdrenoAbiBoAlloc alloc{4096,12,0};NativeAdrenoAbiBoAllocReply allocated{};
        CHECK(!c.core.allocBo(&alloc,&allocated));c.code=allocated.handle;
        const NativeAdrenoAbiBoMap map{c.code,c.iova,3,0,2,0};NativeAdrenoAbiBoMapReply mapped{};
        CHECK(!c.core.mapBo(&map,&mapped));
        c.map();
    }
    /* The CP passed everything up to fence and consumed the ring. */
    void complete(uint32_t fence) {fencemem[1]=fencemem[3]=fence;fencemem[0]=cpregs[0x0807];}
    /* The CP stands after done; charge: its next job hung. The recovery discards what it must and replays the rest. */
    NativeAdrenoSubmitPlan recover(bool charge)
    {
        NativeAdrenoSubmitPlan plan{};
        uint32_t last=0;
        CHECK(!submit.halt(nullptr) && !submit.plan(charge,&plan) && !ring.recover(&last,&plan.restart));
        CHECK(!submit.replay(nullptr));
        for(Client *c:{&a,&b})c->status.revive();   /* native_adreno_recovery_end */
        submit.resume();
        return plan;
    }
    ~Rig()
    {
        complete(ring.lastSubmitted());
        for(Client *c:{&a,&b})if(c->core.capacity())CHECK(!c->core.releaseAll(&ringclock,1000));
        CHECK(!submit.outstanding() && !tables.retireAfterQuiescence() && !tables.release());
    }
};

static void completion()
{
    Rig r;
    CHECK(!r.a.succeeded(0) && !r.a.succeeded(1));
    const uint32_t f1=r.a.submit(),f2=r.a.submit(),f3=r.a.submit(),other=r.b.submit();
    /* Issued is not completed, and the page moves only once the kernel looked. */
    CHECK(!r.a.succeeded(f1) && r.a.ask(f1)==kIOReturnTimeout);
    r.complete(f2);
    CHECK(!r.a.succeeded(f1));
    CHECK(!r.submit.retireCompleted());
    CHECK(r.a.succeeded(f1) && r.a.succeeded(f2) && !r.a.succeeded(f3) && r.a.ask(f3)==kIOReturnTimeout);
    /* Isolation: another connection's page and another queue of this one say nothing about these fences. */
    CHECK(!r.b.succeeded(f1) && !r.b.succeeded(other) && !r.a.succeeded(f1,1));
    CHECK(r.a.page->generation && r.b.page->generation && r.a.page->generation!=r.b.page->generation);
    /* A fence nobody issued, and arguments no fence can be. */
    CHECK(!r.a.succeeded(other+1) && !r.a.succeeded(uint64_t(f1)+(UINT64_C(1)<<32)) && !r.a.succeeded(f1,NativeAdrenoAbiMaxQueues) &&
          !NativeAdrenoAbiFenceSucceeded(nullptr,0,f1));
    r.complete(other);
    /* The waiter that gets there before the retire worker publishes for its older jobs as well. */
    CHECK(r.a.ask(f3)==kIOReturnSuccess && r.a.succeeded(f3) && r.b.succeeded(other));
}
/* Draining n finished jobs, as Direct's retire_prefix does it: the newest fence first, then every older one, whose outcome a
 * recovery can make its own. Before the page each of them was a call. */
static void trips()
{
    enum : unsigned {Jobs=7};
    unsigned before=0,after=0,late=0;
    for(const bool page:{false,true}) {
        Rig r;
        uint32_t fences[Jobs];
        for(auto &fence:fences)fence=r.a.submit();
        r.complete(fences[Jobs-1]);
        r.a.trips=0;
        const auto ask=[&](uint32_t fence) {return page?r.a.wait(fence):r.a.ask(fence);};
        CHECK(ask(fences[Jobs-1])==kIOReturnSuccess);
        for(unsigned i=0;i+1<Jobs;++i)CHECK(ask(fences[i])==kIOReturnSuccess);
        (page?after:before)=r.a.trips;
        r.a.trips=0;
        for(const auto fence:fences)CHECK(ask(fence)==kIOReturnSuccess);   /* a late wait */
        if(page)late=r.a.trips;else CHECK(r.a.trips==Jobs);
    }
    std::printf("trips for %u finished jobs: %u before the page, %u with it; asked again later: %u, %u\n",Jobs,before,after,Jobs,late);
    CHECK(before==Jobs && after==1 && !late);
}
/* A job of queue 0 hangs; a later job of queue 1 on the same connection succeeds and overtakes it. One high-water mark for the
 * connection would call the failed one done. */
static void overtaken()
{
    Rig r;
    NativeAdrenoAbiQueueReply queue{};
    CHECK(!r.a.core.createQueue(&queue) && queue.queue==1);
    const uint32_t before=r.a.submit(),hung=r.a.submit(),sibling=r.a.submit(1),behind=r.a.submit(),last=r.a.submit(1),client=r.b.submit();
    r.complete(before);
    const NativeAdrenoSubmitPlan plan=r.recover(true);
    CHECK(plan.mode==NativeAdrenoSubmitPlanReplay && plan.culprit_fence==hung && plan.replay_jobs==3);
    r.complete(client);
    CHECK(!r.submit.retireCompleted());
    CHECK(r.a.succeeded(sibling,1) && r.a.succeeded(last,1) && r.b.succeeded(client));
    CHECK(r.a.page->queues[1].completed>=hung && !r.a.page->queues[1].discarded && !r.b.page->queues[0].discarded);
    CHECK(!r.a.succeeded(hung) && !r.a.succeeded(behind));
    /* The exact error, as often as it is asked for, and after newer work of the same queue completed. */
    for(unsigned round=0;round<3;++round) {
        CHECK(r.a.wait(before)==kIOReturnSuccess);
        CHECK(r.a.wait(hung)==NativeAdrenoAbiFenceDiscarded && r.a.wait(behind)==NativeAdrenoAbiFenceDiscarded);
        const uint32_t next=r.a.submit();
        r.complete(next);
        CHECK(!r.submit.retireCompleted() && r.a.succeeded(next) && !r.a.succeeded(hung) && !r.a.succeeded(behind));
    }
    CHECK(!r.a.core.closeQueue(&(const NativeAdrenoAbiQueue &)queue));
}
/* A reset for no client's fault replays the innocent jobs under their own fences: pending until they really ran, then complete. */
static void replayed()
{
    Rig r;
    const uint32_t done=r.a.submit(),stood=r.a.submit(),next=r.a.submit();
    r.complete(done);
    const NativeAdrenoSubmitPlan plan=r.recover(false);
    CHECK(plan.replay_jobs==2 && !plan.failed && r.a.succeeded(done));   /* the plan saw it pass */
    CHECK(!r.a.succeeded(stood) && r.a.wait(stood)==kIOReturnTimeout);
    r.complete(next);
    CHECK(r.a.wait(next)==kIOReturnSuccess && r.a.succeeded(stood) && !r.a.page->queues[0].discarded);
    /* Final loss, then a revive: every job in flight is discarded, and nothing of it reads as done. */
    const uint32_t lost=r.a.submit(),lost2=r.a.submit();
    uint32_t last=0;
    CHECK(!r.submit.halt(nullptr) && !r.ring.recover(&last) && last==lost2 && !r.submit.recover(nullptr));
    r.submit.resume();
    CHECK(!r.submit.retireCompleted());
    CHECK(!r.a.succeeded(lost) && !r.a.succeeded(lost2) && r.a.wait(lost)==NativeAdrenoAbiFenceDiscarded &&
          r.a.wait(lost2)==NativeAdrenoAbiFenceDiscarded);
}
static void wrap()
{
    Rig r(UINT64_C(0xfffffffd));
    std::vector<uint32_t> fences;
    for(unsigned i=0;i<5;++i)fences.push_back(r.a.submit());
    CHECK(fences[0]==0xfffffffe && fences[1]==UINT32_MAX && fences[2]==1 && fences[4]==3);   /* zero is no fence */
    r.complete(fences[1]);
    CHECK(!r.submit.retireCompleted() && r.a.succeeded(fences[0]) && r.a.succeeded(fences[1]) && !r.a.succeeded(fences[2]));
    /* The first fence past the wrap hangs. */
    CHECK(r.recover(true).culprit_fence==fences[2]);
    const uint32_t after=r.a.submit();
    r.complete(after);
    CHECK(r.a.wait(after)==kIOReturnSuccess && r.a.page->queues[0].completed>UINT32_MAX);
    CHECK(r.a.succeeded(after) && r.a.wait(fences[1])==kIOReturnSuccess);
    for(const uint32_t fence:{fences[2],fences[3],fences[4]})CHECK(!r.a.succeeded(fence) && r.a.wait(fence)==NativeAdrenoAbiFenceDiscarded);
    /* Half the range back is ambiguous in 32 bits: never the page's to answer. */
    CHECK(!r.a.succeeded(uint32_t(after+0x80000000u)) && !r.a.succeeded(uint32_t(after+1)));
}
/* A job is unfinished while everybody else goes nearly once around the 32 bits, and its queue gets another one then. Once the old one is
 * over, a client that starts from what completed takes the new one's fence for one from just before it. */
static void longOutstanding()
{
    Rig r(UINT64_C(0x80000000));
    const uint32_t old=r.a.submit();
    r.submit.line().skip(UINT64_C(0x16fffffff));
    const uint32_t pending=r.a.submit();
    CHECK(old==0x80000001u && pending==0x70000000u);
    CHECK(!r.a.succeeded(old) && r.a.wait(old)==kIOReturnTimeout);   /* nor is it forgotten */
    r.submit.line().skip(UINT64_C(0x170000009));
    const uint32_t newer=r.b.submit(),newest=r.a.submit();
    CHECK(newer==0x7000000au && newest==0x7000000bu && r.a.page->issued==UINT64_C(0x17000000b) && r.b.page->issued==UINT64_C(0x17000000a));
    unsigned ring=0;uint32_t number=0;
    CHECK(r.submit.line().on(old,&ring,&number));
    r.gpu.finished(ring,number);
    CHECK(r.a.wait(old)==kIOReturnSuccess && r.a.page->queues[0].completed==old);
    CHECK(!r.a.succeeded(pending) && r.a.wait(pending)==kIOReturnTimeout && !r.a.succeeded(newest) && r.a.wait(newest)==kIOReturnTimeout);
    r.complete(newest);
    CHECK(!r.submit.retireCompleted() && r.a.succeeded(pending) && r.a.succeeded(newest) && r.b.succeeded(newer));
    CHECK(r.a.page->queues[0].completed==UINT64_C(0x17000000b));
}
/* The oldest job hangs until its own number comes again: only the old one is lost, and each client hears of its own. */
static void sameNumber()
{
    Rig r;
    const uint32_t old=r.a.submit();
    r.gpu.hang_at=uint32_t(r.a.iova>>8);
    r.gpu.run();
    r.submit.line().skip(UINT64_C(0x100000000));
    const uint32_t young=r.b.submit();
    CHECK(old==1 && young==1 && r.a.wait(old)==kIOReturnTimeout && r.b.wait(young)==kIOReturnTimeout);
    CHECK(r.recover(true).culprit_fence==old && !r.submit.retireCompleted());
    CHECK(r.submit.discarded(1) && !r.submit.discarded(UINT64_C(0x100000001)));
    CHECK(!r.a.succeeded(old) && r.a.wait(old)==NativeAdrenoAbiFenceDiscarded && r.b.wait(young)==kIOReturnTimeout);
    r.complete(young);
    CHECK(!r.submit.retireCompleted() && r.b.wait(young)==kIOReturnSuccess && r.a.wait(old)==NativeAdrenoAbiFenceDiscarded);
}
/* A queue stands still while the others go once, then twice around: what it completed is no proof for the number it gets next. */
static void idleQueue()
{
    Rig r;
    const uint32_t first=r.a.submit();
    r.complete(first);
    CHECK(!r.submit.retireCompleted() && first==1 && r.a.succeeded(first));
    for(uint64_t turn=1;turn<=2;++turn) {
        r.submit.line().skip(turn<<32);
        const uint32_t again=r.a.submit();
        CHECK(again==first && !r.a.succeeded(again) && r.a.wait(again)==kIOReturnTimeout);
        CHECK(!r.a.succeeded(again+1) && !r.a.succeeded(UINT32_MAX));   /* completed is a whole turn behind both */
        r.complete(again);
        CHECK(!r.submit.retireCompleted() && r.a.succeeded(again) && r.a.page->queues[0].completed==(turn<<32|1));
    }
}
/* The writer's order against a reader that is not stopped: a fence it reads as succeeded was never discarded. */
static void publication()
{
    enum : uint64_t {Fences=400000};
    alignas(64) static NativeAdrenoAbiProgress page;
    NativeAdrenoStatus status;
    status.attachProgress(&page,1);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> wrong{0},seen{0};
    const auto discarded=[](uint64_t fence) {return fence%3==0;};
    std::thread reader([&] {
        while(!stop.load(std::memory_order_relaxed)) {
            const uint64_t near=__atomic_load_n(&page.queues[2].completed,__ATOMIC_RELAXED);
            for(uint64_t fence=near>2?near-2:1;fence<near+3;++fence)if(NativeAdrenoAbiFenceSucceeded(&page,2,fence)) {
                ++seen;
                if(discarded(fence))++wrong;
            }
        }
    });
    for(uint64_t fence=1;fence<=Fences;++fence) {
        status.noteIssued(fence);
        if(discarded(fence))status.noteDiscarded(2,fence);
        else status.noteCompleted(2,fence);
        if(!(fence&1023))std::this_thread::yield();
    }
    while(!seen.load())std::this_thread::yield();
    stop=true;reader.join();
    CHECK(!wrong.load() && page.queues[2].completed==Fences && page.queues[2].discarded==Fences-1);
    /* A late, older report never moves a record back. */
    status.noteCompleted(2,5);status.noteDiscarded(2,3);
    CHECK(page.queues[2].completed==Fences && page.queues[2].discarded==Fences-1);
}
static std::recursive_mutex locks[3];
static void lockRing(void *,NativeAdrenoSubmitLock which) {locks[which].lock();}
static void unlockRing(void *,NativeAdrenoSubmitLock which) {locks[which].unlock();}
/* The retire worker and a waiter after the same jobs: each terminal record is claimed once, whoever comes first. */
static void retiredOnce()
{
    Rig r;
    const NativeAdrenoSubmitLocks hooks{nullptr,lockRing,unlockRing};
    CHECK(!r.submit.attachLocks(&hooks));
    std::atomic<uint32_t> round{0},finished{0};
    enum : uint32_t {Rounds=300,Jobs=4};
    std::thread worker([&] {
        for(uint32_t at=1;at<=Rounds;++at) {
            while(round.load(std::memory_order_acquire)<at)std::this_thread::yield();
            if(r.submit.retireCompleted())std::abort();
            finished.store(at,std::memory_order_release);
        }
    });
    for(uint32_t at=1;at<=Rounds;++at) {
        uint32_t fences[Jobs];
        for(auto &fence:fences)fence=r.a.submit();
        r.complete(fences[Jobs-1]);
        round.store(at,std::memory_order_release);
        for(const auto fence:fences)CHECK(r.a.wait(fence)==kIOReturnSuccess);
        while(finished.load(std::memory_order_acquire)<at)std::this_thread::yield();
    }
    worker.join();
    const NativeAdrenoSubmitStats stats=r.submit.stats();
    CHECK(stats.completed==Rounds*Jobs && stats.references_held==stats.references_retired && !r.submit.outstanding());
    CHECK(!r.submit.attachLocks(nullptr));
}
/* What the client gets is one read-only entry: neither its map options nor vm_protect makes it writable. The mapping is made by
 * this host's kernel from an entry with the rights XNU gives the descriptor's direction. */
static void protection()
{
    NativeAdrenoStatus status;
    auto box=std::make_unique<NativeAdrenoProgressPage>();
    IOOptionBits options=0,again=0;
    IOBufferMemoryDescriptor *d=box->share(status,&options);
    CHECK(d && d->direction==kIODirectionOut && box->share(status,&again)==d && again==options);
    d->release();
    const IOOptionBits asked=0;   /* a client that asks for no read-only mapping */
    CHECK(((options&~kIOMapUserOptionsMask)|(asked&kIOMapUserOptionsMask))&kIOMapReadOnly);
    /* Whatever cache mode the client asks for (the Direct plugin: copyback), the mapping is made and the entry left alone. */
    for(unsigned mode=0;mode<=kIOMapCacheMask>>kIOMapCacheShift;++mode) {
        IOVirtualAddress where=0;
        const IOOptionBits flags=(options&~kIOMapUserOptionsMask)|kIOMapAnywhere|(mode<<kIOMapCacheShift);
        CHECK(d->doMap(nullptr,&where,flags)==kIOReturnSuccess && !d->null_handle_stores);
    }
    CHECK(!d->entryWritable());
    auto *kernel=static_cast<NativeAdrenoAbiProgress *>(d->getBytesNoCopy());
    for(size_t i=8;i<PAGE_SIZE;++i)CHECK(!reinterpret_cast<const unsigned char *>(kernel)[i]);   /* no kernel byte leaks */
    memory_object_size_t bytes=PAGE_SIZE;
    mach_port_t entry=MACH_PORT_NULL;
    CHECK(uintptr_t(kernel)%PAGE_SIZE==0);
    const vm_prot_t grants=VM_PROT_READ|(d->entryWritable()?VM_PROT_WRITE:0);
    CHECK(mach_make_memory_entry_64(mach_task_self(),&bytes,memory_object_offset_t(uintptr_t(kernel)),grants,&entry,MACH_PORT_NULL)==KERN_SUCCESS);
    mach_vm_address_t at=0;
    CHECK(mach_vm_map(mach_task_self(),&at,PAGE_SIZE,0,VM_FLAGS_ANYWHERE,entry,0,FALSE,VM_PROT_READ|VM_PROT_WRITE,VM_PROT_ALL,
                      VM_INHERIT_NONE)!=KERN_SUCCESS);
    CHECK(mach_vm_map(mach_task_self(),&at,PAGE_SIZE,0,VM_FLAGS_ANYWHERE,entry,0,FALSE,VM_PROT_READ,VM_PROT_READ,VM_INHERIT_NONE)==KERN_SUCCESS);
    CHECK(mach_vm_protect(mach_task_self(),at,PAGE_SIZE,FALSE,VM_PROT_READ|VM_PROT_WRITE)!=KERN_SUCCESS);
    const auto *client=reinterpret_cast<const NativeAdrenoAbiProgress *>(at);
    status.noteIssued(7);status.noteCompleted(0,7);
    CHECK(NativeAdrenoAbiFenceSucceeded(client,0,7));   /* the same memory */
    status.closeProgress();
    CHECK(!client->generation && client->queues[0].completed==7 && !NativeAdrenoAbiFenceSucceeded(client,0,7));
    CHECK(mach_vm_deallocate(mach_task_self(),at,PAGE_SIZE)==KERN_SUCCESS && mach_port_deallocate(mach_task_self(),entry)==KERN_SUCCESS);
    /* The client's own reference outlives the connection's. */
    const unsigned released=fixture.released;
    box.reset();
    CHECK(fixture.released==released && d->references==1);
    d->release();
    CHECK(fixture.released==released+1);
    /* No memory for the page: the client asks the kernel, as before. */
    NativeAdrenoProgressPage none;
    fixture.allocation_fail=true;
    CHECK(!none.share(status,&options));
    fixture.allocation_fail=false;
}
/* A client closes with a job in flight: its page says nothing from then on, and its orphaned jobs may still retire. */
static void closedClient()
{
    Rig r;
    const uint32_t done=r.b.submit();
    r.complete(done);
    CHECK(!r.submit.retireCompleted() && r.b.succeeded(done));
    const uint32_t late=r.b.submit();
    r.b.status.closeProgress();
    CHECK(!r.b.succeeded(done) && r.b.core.releaseAll(&ringclock,0)==kIOReturnTimeout);
    r.complete(late);
    CHECK(!r.submit.retireCompleted() && !r.b.succeeded(late) && !r.b.succeeded(done));
    CHECK(!r.b.core.releaseAll(&ringclock,0) && !r.b.core.capacity());
}
/* A client that maps the page after its first jobs passed, or never: those fences are the kernel's to answer, as before. */
static void lateMap()
{
    Rig r;
    NativeAdrenoUserClient plain;
    NativeAdrenoStatus status;
    NativeAdrenoProgressPage memory;
    CHECK(!r.b.core.releaseAll(&ringclock,0));
    CHECK(!plain.open(NativeAdrenoAbiVersion,&r.vm,&r.submit,&r.ring,32,36) &&
          !plain.setScope(NativeAdrenoAbiMaxQueues,r.b.iova,Window) && !plain.attachStatus(&status));
    const NativeAdrenoAbiBoAlloc alloc{4096,12,0};NativeAdrenoAbiBoAllocReply bo{};
    CHECK(!plain.allocBo(&alloc,&bo));
    const NativeAdrenoAbiBoMap map{bo.handle,r.b.iova,3,0,2,0};NativeAdrenoAbiBoMapReply mapped{};
    CHECK(!plain.mapBo(&map,&mapped));
    NativeAdrenoSubmitCommands commands{};
    commands.buffer_count=1;commands.buffers[0]={bo.handle,r.b.iova,1024};
    NativeAdrenoAbiSubmitReply first{},second{};
    CHECK(!plain.submit(&commands,&first,&ringclock));
    r.complete(uint32_t(first.fence));
    NativeAdrenoAbiWaitFence ask{first.fence,0};
    CHECK(!plain.waitFence(&ask,&ringclock));
    IOOptionBits options=0;
    IOBufferMemoryDescriptor *d=memory.share(status,&options);
    CHECK(d);
    const auto *page=static_cast<const NativeAdrenoAbiProgress *>(d->getBytesNoCopy());
    d->release();
    CHECK(!NativeAdrenoAbiFenceSucceeded(page,0,first.fence) && !plain.waitFence(&ask,&ringclock));
    CHECK(!plain.submit(&commands,&second,&ringclock));
    r.complete(uint32_t(second.fence));
    CHECK(!r.submit.retireCompleted() && NativeAdrenoAbiFenceSucceeded(page,0,second.fence) && NativeAdrenoAbiFenceSucceeded(page,0,first.fence));
    CHECK(!plain.releaseAll(&ringclock,0));
}

/* Frees the kernel finishes (NativeAdrenoAbiBoFreeReply). */
struct Bo {uint64_t handle,iova;};
static Bo mappedBo(Client &c,unsigned page)
{
    const NativeAdrenoAbiBoAlloc alloc{4096,12,0};NativeAdrenoAbiBoAllocReply bo{};
    CHECK(!c.core.allocBo(&alloc,&bo));
    const NativeAdrenoAbiBoMap map{bo.handle,c.iova+page*4096ull,3,0,2,0};NativeAdrenoAbiBoMapReply mapped{};
    CHECK(!c.core.mapBo(&map,&mapped));
    return {bo.handle,map.iova};
}
static IOReturn mapAt(Client &c,uint64_t handle,uint64_t iova)
{
    const NativeAdrenoAbiBoMap map{handle,iova,3,0,2,0};NativeAdrenoAbiBoMapReply mapped{};
    return c.core.mapBo(&map,&mapped);
}
static uint64_t give(Client &c,uint64_t handle)
{
    const NativeAdrenoAbiBoFree request{handle};NativeAdrenoAbiBoFreeReply reply{UINT64_MAX};
    CHECK(c.core.dispatch(NativeAdrenoMethodBoFree,&request,sizeof request,&reply,sizeof reply,&ringclock)==kIOReturnSuccess);
    return reply.sequence;
}
/* What native_adreno_retire_completed does after a fence interrupt. */
static void retire(Rig &r)
{
    CHECK(!r.submit.retireCompleted());
    for(Client *c:{&r.a,&r.b})if(c->core.retiring())c->core.reclaimRetired();
}
static void acceptedFree()
{
    Rig r;
    Client &c=r.a;
    const Bo first=mappedBo(c,1),second=mappedBo(c,2),idle=mappedBo(c,3);
    CHECK(give(c,idle.handle)==0 && !c.core.retiring());   /* nothing in flight: released by the call */
    const uint32_t f1=c.submit();
    /* A client that passes no reply keeps the answer it had. */
    const NativeAdrenoAbiBoFree request{first.handle};
    CHECK(c.core.dispatch(NativeAdrenoMethodBoFree,&request,sizeof request,nullptr,0,&ringclock)==kIOReturnBusy && c.core.mapped(first.handle));
    uint8_t wrong[16];
    CHECK(c.core.dispatch(NativeAdrenoMethodBoFree,&request,sizeof request,wrong,4,&ringclock)==kIOReturnBadArgument &&
          c.core.dispatch(NativeAdrenoMethodBoFree,&request,sizeof request,nullptr,8,&ringclock)==kIOReturnBadArgument);
    const size_t live=c.core.liveObjects();
    const unsigned released=fixture.released;
    CHECK(give(c,first.handle)==1 && give(c,second.handle)==2 && c.core.retiring()==2 && !c.page->reclaimed);
    /* The handles are gone, the memory and its addresses are not. */
    CHECK(c.core.freeBo(&request)==kIOReturnBadArgument && !c.core.mapped(first.handle) && !c.core.tokenOf(first.handle));
    CHECK(fixture.released==released && c.core.liveObjects()==live);
    const NativeAdrenoAbiBoAlloc alloc{4096,12,0};NativeAdrenoAbiBoAllocReply next{};
    CHECK(!c.core.allocBo(&alloc,&next) && next.handle!=first.handle && mapAt(c,next.handle,first.iova)!=kIOReturnSuccess);
    const uint32_t f2=c.submit();   /* cannot name the objects: does not hold them */
    r.complete(f1);
    retire(r);
    CHECK(c.page->reclaimed==2 && !c.core.retiring() && fixture.released==released+2 && r.submit.outstanding());
    CHECK(!mapAt(c,next.handle,first.iova));   /* address reuse, once published */
    CHECK(!r.b.page->reclaimed);
    /* Only the oldest of two is due: the page says one, and the other's addresses stay taken. */
    const Bo older=mappedBo(c,4),newer=mappedBo(c,5);
    CHECK(give(c,older.handle)==3);   /* f2 may use it */
    const uint32_t f3=c.submit();
    CHECK(give(c,newer.handle)==4);
    r.complete(f2);
    retire(r);
    CHECK(c.page->reclaimed==3 && c.core.retiring()==1 && c.ask(f2)==kIOReturnSuccess);
    CHECK(!c.core.allocBo(&alloc,&next) && mapAt(c,next.handle,newer.iova)!=kIOReturnSuccess && !mapAt(c,next.handle,older.iova));
    r.complete(f3);
    retire(r);
    CHECK(c.page->reclaimed==4 && !c.core.retiring());
}
/* The kernel, not a client's timer, finishes a free behind steady work; how many calls that takes. */
static void freeTrips()
{
    unsigned refused=0,accepted=0;
    for(const bool reply:{false,true}) {
        Rig r;
        const Bo bo=mappedBo(r.a,1);
        const NativeAdrenoAbiBoFree request{bo.handle};
        uint32_t fence=r.a.submit();
        unsigned calls=0;
        bool gone=false;
        for(unsigned job=0;job<4 && !gone;++job) {
            if(reply) {if(!calls) {++calls;CHECK(give(r.a,bo.handle)==1);}}
            else {
                ++calls;
                CHECK(r.a.core.freeBo(&request)==kIOReturnBusy && r.a.core.mapped(bo.handle));
            }
            const uint32_t next=r.a.submit();
            r.complete(fence);fence=next;
            retire(r);
            if(reply)gone=r.a.page->reclaimed==1;
        }
        r.complete(fence);
        if(!reply) {
            ++calls;
            gone=r.a.core.freeBo(&request)==kIOReturnSuccess;
        }
        CHECK(gone && !r.a.core.mapped(bo.handle));
        (reply?accepted:refused)=calls;
    }
    std::printf("BoFree calls for one object in use: %u refused and asked again, %u accepted\n",refused,accepted);
    CHECK(refused==5 && accepted==1);
}
static void freesHeld()
{
    Rig r;
    Client &c=r.a;
    /* A CPU lease is the client's own: refused, and still its object. */
    const Bo leased=mappedBo(c,1),shown=mappedBo(c,2),behind=mappedBo(c,3);
    const NativeAdrenoAbiBoCpuMap cpu{leased.handle};NativeAdrenoAbiBoCpuMapReply view{};
    CHECK(!c.core.cpuMap(&cpu,&view));
    const NativeAdrenoAbiBoFree free{leased.handle};NativeAdrenoAbiBoFreeReply reply{};
    CHECK(c.core.freeBo(&free,&reply)==kIOReturnBusy && !reply.sequence && c.core.mapped(leased.handle));
    /* Taken before a job was issued, it outlasts that job: completion ends no CPU view. */
    const uint32_t under=c.submit();
    r.complete(under);
    retire(r);
    CHECK(c.succeeded(under) && c.core.freeBo(&free,&reply)==kIOReturnBusy && !reply.sequence && c.core.mapped(leased.handle));
    const NativeAdrenoAbiBoCpuUnmap unmap{leased.handle,view.token,0};
    CHECK(!c.core.cpuUnmap(&unmap) && !give(c,leased.handle));
    /* The display's last use: kept until its lease ends, and a later free keeps its place in the order. */
    NativeAdrenoMemory *const memory=c.core.memoryOf(shown.handle);
    CHECK(memory->displayLease().begin());
    const uint32_t fence=c.submit();
    CHECK(give(c,shown.handle)==1 && give(c,behind.handle)==2);
    r.complete(fence);
    retire(r);
    CHECK(!c.page->reclaimed && c.core.retiring()==2 && !memory->displayLease().effective());   /* it was asked to let go */
    memory->displayLease().end();
    retire(r);
    CHECK(c.page->reclaimed==2 && !c.core.retiring());
    /* A Submit in progress may still land a job that began before the free. */
    const Bo late=mappedBo(c,1);
    c.core.submitBegin();
    CHECK(give(c,late.handle)==3);
    retire(r);
    CHECK(c.page->reclaimed==2);
    const uint32_t landed=c.submit();
    c.core.submitEnd();
    retire(r);
    CHECK(c.page->reclaimed==2);
    r.complete(landed);
    /* A pass that could not take the connection's lock is made up for by its next allocation. */
    CHECK(!r.submit.retireCompleted() && c.core.retiring()==1);
    const NativeAdrenoAbiBoAlloc alloc{4096,12,0};NativeAdrenoAbiBoAllocReply next{};
    CHECK(!c.core.allocBo(&alloc,&next) && c.page->reclaimed==3 && !c.core.retiring());
}
/* A recovery discards the job that held the object, and a close takes what is still queued. */
static void freesLost()
{
    Rig r;
    const Bo bo=mappedBo(r.a,1),other=mappedBo(r.b,1),last=mappedBo(r.b,2);
    const uint32_t hung=r.a.submit(),client=r.b.submit();
    CHECK(give(r.a,bo.handle)==1 && give(r.b,other.handle)==1);
    CHECK(r.recover(true).culprit_fence==hung);
    for(Client *c:{&r.a,&r.b})c->core.reclaimRetired();
    CHECK(r.a.page->reclaimed==1 && !r.b.page->reclaimed);   /* the replayed job still reaches its object */
    CHECK(give(r.b,last.handle)==2);
    const unsigned released=fixture.released;
    r.b.status.closeProgress();
    CHECK(r.b.core.releaseAll(&ringclock,0)==kIOReturnTimeout && fixture.released==released && r.b.core.retiring()==2);
    r.complete(client);
    CHECK(!r.b.core.releaseAll(&ringclock,0) && !r.b.core.capacity() && !r.b.core.retiring() && fixture.released==released+3);
    CHECK(!r.b.page->reclaimed);
}

int main()
{
    completion();trips();overtaken();replayed();wrap();longOutstanding();sameNumber();idleQueue();publication();retiredOnce();protection();closedClient();lateMap();
    acceptedFree();freeTrips();freesHeld();freesLost();
    std::puts("PASS: progress page: completion per queue and connection, a sibling past a failed fence, exact errors kept, replay, "
              "revive, fence wrap, publication order, one claim per job, read-only mapping, closed client, late map; accepted frees: handle gone, address after the page says so, order, lease, "
              "display use, submit in progress, recovery, close");
    return 0;
}
