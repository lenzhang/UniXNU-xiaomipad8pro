/* SPDX-License-Identifier: MIT */
/* UniXNU-piano (2026-12-23, W-091): the connections' places over their whole life. The registry (NativeAdrenoPlaceRegistry.h) and the
 * map (NativeAdrenoPlaces.h) under the real user-client core, submit object, ring and paged VM, over the SMMU model and a CP that
 * completes in ring order. The shell here is the publish shell's part of a connection's life, in its order and under its locks
 * (NativeAdrenoPublish.cpp mount, clientClose, closeCore, reapOrphans, which need IOKit): a connection's lock, then the registry's; a
 * close waits for the submit in progress; a core that still holds objects stays in its place as an orphan until a reap frees it.
 *  - 500 connections open at once, then opened and closed in random order, each with a BO mapped at an edge of its window and jobs;
 *  - every place of the aperture taken: the next open is refused, counted, changes nothing, and works again after one close;
 *  - a connection that dies with its job in the CP: its place and pages stay until the job is resolved, by its fence or by a recovery
 *    that replays the others' jobs, and nobody else gets either meanwhile; one that dies while it waits for ring room;
 *  - open / allocate / map / submit / close on several threads with the reaper, the trim and lock-free readers (`--threads`, which the
 *    runner also builds with TSan);
 *  - W-091 review P1, the table budget (NativeAdrenoTableBudget.h) over all of it: failed imports and allocations in a loop take no new
 *    entry and wire nothing more; connections up to the budget, the next one refused, counted and noted once; a connection's growth
 *    refused while its objects stay; every charge back after a close, a reap and the end (the budget at 0). */
#include "XnuMemoryFixture.h"
#include "A830SmmuModel.h"
#include "NativeAdrenoPlaceRegistry.h"
#include "NativeAdrenoTableBudget.h"
#include "NativeAdrenoSmmuContext.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoUserClient.h"
#include "NativeAdrenoVm.h"
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <vector>
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::fflush(stderr);std::_Exit(1);}}while(0)
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out) {CHECK(out);*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{CHECK(mapping && bytes && !((uintptr_t(mapping)|bytes)&4095) && op<=NativeAdrenoInvalidate);return kIOReturnSuccess;}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool) {return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{return spans && count && reset?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{CHECK(physical && bytes && !((physical|bytes)&4095) && op<=NativeAdrenoInvalidate);return kIOReturnSuccess;}

#ifdef ADRENO830_MACOS
constexpr unsigned InputBits=48,Crowd=500;     /* 26213 places */
constexpr char Process[]="System Settings",Server[]="WindowServer";
#else
constexpr unsigned InputBits=34,Crowd=31;      /* the 16 GiB table: 31 for a listed process, slot 0 the render server's */
constexpr char Process[]="PosterBoard",Server[]="backboardd";
#endif
constexpr uint64_t Page=4096;

/* The GPU: the SMMU model, and a CP that takes the ring's doorbell (WPTR, one a job) and completes in order when told to. */
static A830SmmuModel model;
static NativeAdrenoSmmuProgrammer programmer;
static const ArmSmmu4KStream routes[2]={{0,0},{3,1}};
static struct Cp {
    std::vector<uint32_t> regs=std::vector<uint32_t>(0x10000,0);
    uint32_t ring[8192]{},fences[1024]{};
    uint32_t next=0;                    /* the last job's fence */
    std::vector<uint32_t> ends;         /* the ring index each job ends at, by fence - 1; under lock */
    std::mutex lock;
    std::atomic<uint32_t> issued{0},done{0};
    /* The jobs up to fence are finished. */
    void complete(uint32_t fence)
    {
        uint32_t end;
        {std::lock_guard<std::mutex> held(lock);CHECK(fence && fence<=ends.size());end=ends[fence-1];}
        __atomic_store_n(&fences[0],end,__ATOMIC_RELEASE);
        __atomic_store_n(&fences[1],fence,__ATOMIC_RELEASE);
        done.store(fence,std::memory_order_release);
    }
    void completeAll() {if(const uint32_t all=issued.load(std::memory_order_acquire))complete(all);}
} cp;
static int cpWrite(void *,uint32_t reg,uint32_t value)
{
    cp.regs[reg]=value;
    if(reg==0x0807) {   /* the doorbell, under the Ring lock */
        std::lock_guard<std::mutex> held(cp.lock);
        cp.ends.push_back(value);
        cp.issued.store(uint32_t(cp.ends.size()),std::memory_order_release);
    }
    return 0;
}
static int cpRead(void *,uint32_t reg,uint32_t *value) {*value=cp.regs[reg];return 0;}
static const NativeAdrenoRingIo ringIo{nullptr,cpWrite,cpRead,[](void *) {return 0;},nullptr,nullptr,nullptr};
static const NativeAdrenoRingCache ringCache{nullptr,[](void *,const volatile uint32_t *,size_t) {return 0;},
    [](void *,volatile uint32_t *,size_t) {return 0;}};
static uint64_t nowUs()
{return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());}
static const NativeAdrenoRingClock ringClock{nullptr,[](void *) {return nowUs();},
    [](void *) {std::this_thread::sleep_for(std::chrono::microseconds(20));return 0;}};

/* The publish shell's CoreBox: its fixed bytes are charged to the table budget before it exists (mount) and given back with it. */
struct Core {
    NativeAdrenoUserClient core;
    NativeAdrenoStatus status;
    NativeAdrenoTableBudget *budget=nullptr;
    ~Core() {if(budget)budget->give(sizeof(Core));}
};
static std::atomic<unsigned> budgetNotes{0};   /* the budget's refusal notes (the kext's log line) */
struct Connection;
struct Record {uint32_t opens,refusals;};      /* zero bytes when the place gets its memory; read without the lock */
typedef NativeAdrenoPlaceRegistry<Connection,Core,Record> Places;
struct Connection {
    std::mutex lock;
    std::condition_variable submitsDone;
    Core *box=nullptr;
    unsigned place=NativeAdrenoNoPlace,submits=0;
    std::atomic<bool> closing{false};
    bool server=false;
};
/* The publish shell's registry, its three locks and the parts of a connection's life that touch them. */
struct Shell {
    std::mutex lock,submitLocks[4];   /* the registry's; one per NativeAdrenoSubmitLock */
    NativeAdrenoVm vm;
    NativeAdrenoSmmuContext smmu;
    NativeAdrenoRing ring;
    NativeAdrenoSubmit submit;
    Places places;
    NativeAdrenoTableBudget budget;   /* the shell's gTables: 256 MiB, as with 16 GiB of memory */
    std::atomic<unsigned> waits{0},reaped{0};   /* submits that found the job pool full; orphans that released everything */
    std::vector<uint32_t> scratch=std::vector<uint32_t>(size_t(1)<<16);
    NativeAdrenoSubmitLocks locks{submitLocks,[](void *c,NativeAdrenoSubmitLock which) {static_cast<std::mutex *>(c)[which].lock();},
        [](void *c,NativeAdrenoSubmitLock which) {static_cast<std::mutex *>(c)[which].unlock();}};

    void up()
    {
        model.boot(91);
        programmer={nullptr,&model.io,0x4C017E18,0x40000015,0x5511,
            [](void *,unsigned,const ArmSmmu4KStream *) -> IOReturn {return kIOReturnUnsupported;},
            [](void *,unsigned,const ArmSmmu4KContextImage *,uint64_t,NativeAdrenoSmmuProgramReport *) -> IOReturn {return kIOReturnUnsupported;},
            [](void *,unsigned,const ArmSmmu4KStream *) -> IOReturn {return kIOReturnUnsupported;},
            [](void *,unsigned,const ArmSmmu4KStream *,size_t) -> IOReturn {return kIOReturnSuccess;},
            [](void *,unsigned,const ArmSmmu4KStream *,size_t) -> IOReturn {return kIOReturnSuccess;},
            [](void *,unsigned) -> IOReturn {return kIOReturnUnsupported;},false};
        for(uint32_t &reg:cp.regs)reg=0;
        std::memset(cp.ring,0,sizeof cp.ring);std::memset(cp.fences,0,sizeof cp.fences);
        cp.ends.clear();cp.issued=0;cp.done=0;
        NativeAdrenoVmPagedConfig config;
        config.input_bits=InputBits;config.output_bits=36;config.aperture=UINT64_C(1)<<InputBits;
        config.alias_scratch=scratch.data();config.alias_scratch_entries=scratch.size();
        uint64_t root=0;
        CHECK(!vm.preparePaged(config,&root));
        CHECK(!smmu.preparePaged(root,config.aperture,NativeAdrenoSmmuContext::MaxLeaves,0,1,4000,36,InputBits));
        const NativeAdrenoSmmuBinding binding{&programmer,smmu.configHandle(),0,A830SmmuModel::cb(0),routes,2};
        CHECK(!vm.attachPaged(binding,262144));
        CHECK(!ring.attach(&ringIo,&ringCache,cp.ring,sizeof cp.ring,0x100000,cp.fences,sizeof cp.fences,0x108000));
        vm.setFenceSource(&cp.fences[1]);
        CHECK(!submit.attach(&vm,&ring) && !submit.attachLocks(&locks));
        budget.note=[](uint64_t,uint64_t,uint64_t) {++budgetNotes;};
        budget.init(UINT64_C(16)<<30);
        CHECK(budget.most()==UINT64_C(256)<<20);
        CHECK(places.prepare(NativeAdrenoPlaceMap(UINT64_C(1)<<InputBits),&budget) && budget.inUse()==places.bytes());
    }
    /* What the budget must hold: the registry, and every connection's and orphan's fixed bytes and tables. */
    uint64_t charged()
    {
        std::lock_guard<std::mutex> held(lock);
        uint64_t bytes=places.bytes();
        places.each([&](unsigned,Places::Place &at) {
            if(const Core *box=at.orphan?at.orphan:at.connection?at.connection->box:nullptr)bytes+=sizeof(Core)+box->core.tableBytes();
        });
        return bytes;
    }
    /* Nothing of any connection is left: no BO, no reference, no table but the root. */
    void down()
    {
        CHECK(!places.live() && !places.orphans() && !submit.outstanding());
        places.each([](unsigned,Places::Place &) {CHECK(!"a place still held");});
        NativeAdrenoVmPagedStats stats;
        for(unsigned tick=0;tick<100000;++tick) {
            size_t retired=0;
            CHECK(!vm.trimTables(&retired));
            vm.pagedStats(&stats);
            if(!retired && !stats.trim_pending)break;
        }
        CHECK(!vm.objectCount() && !vm.mappedBytes() && !vm.poisoned() && stats.table_pages==1 && !stats.records && !vm.auditTables());
        CHECK(!submit.attachLocks(nullptr) && !submit.detach() && !vm.detach() && !vm.releasePaged());
        CHECK(budget.inUse()==places.bytes() && budget.peak()>=budget.inUse());   /* every connection gave back its charge */
        places.release();
        CHECK(!places.prepared() && fixture.live.empty() && fixture.metadata.empty() && !budget.inUse());
    }
    void reapLocked()
    {
        if(places.orphans())places.each([&](unsigned place,Places::Place &at) {
            if(!at.orphan || at.orphan->core.releaseAll(&ringClock,0)!=kIOReturnSuccess)return;
            delete at.orphan;places.reaped(place);++reaped;
        });
    }
    unsigned reap() {std::lock_guard<std::mutex> held(lock);const unsigned before=reaped;reapLocked();return reaped-before;}
    IOReturn open(Connection &c,const char *name)
    {
        if(!budget.charge(sizeof(Core)))return kIOReturnNoResources;   /* mount: the fixed objects first */
        std::unique_ptr<Core> box(new Core);
        box->budget=&budget;
        CHECK(!box->core.setTableBudget(&budget));
        std::lock_guard<std::mutex> held(lock);
        c.server=!std::strcmp(name,Server);
        reapLocked();
        const unsigned place=places.pick(c.server,name);
        if(place==NativeAdrenoNoPlace) {places.refuse();return kIOReturnNoResources;}
        if(!places.reach(place))return places.overBudget()?kIOReturnNoResources:kIOReturnNoMemory;
        const NativeAdrenoClientWindow window=places.map().window(place);
        IOReturn status=box->core.open(NativeAdrenoAbiVersion,&vm,&submit,&ring,InputBits,36,NativeAdrenoClientMaxObjects);
        if(status)return status;   /* kIOReturnNoResources: the table budget */
        CHECK(!box->core.attachStatus(&box->status));
        status=box->core.setScope(place*NativeAdrenoAbiMaxQueues,window.start,window.bytes);
#ifdef ADRENO830_MACOS
        if(!status)status=box->core.setObjectLimit(places.map().objectLimit(place));
#endif
        CHECK(!status);
        box->core.setRenderServer(c.server);
        c.box=box.release();c.place=place;c.submits=0;c.closing=false;
        places.connect(place,&c);
        __atomic_fetch_add(&places.at(place)->opens,1u,__ATOMIC_RELAXED);
        return kIOReturnSuccess;
    }
    /* What releaseAll answered: kIOReturnSuccess: the place is free; else the core stays there as an orphan, its jobs cancelled. */
    IOReturn close(Connection &c,uint32_t timeout_us)
    {
        CHECK(!c.closing.exchange(true));
        std::unique_lock<std::mutex> own(c.lock);
        c.submitsDone.wait(own,[&] {return !c.submits;});
        const IOReturn status=c.box->core.releaseAll(&ringClock,timeout_us);
        std::lock_guard<std::mutex> held(lock);
        if(status)(void)c.box->core.cancelJobs();
        places.disconnect(c.place,status?c.box:nullptr);
        if(!status)delete c.box;
        c.box=nullptr;
        return status;
    }
    IOReturn submitJob(Connection &c,uint64_t handle,uint64_t iova,uint32_t *fence)
    {
        NativeAdrenoSubmitCommands request{};
        request.buffer_count=1;request.buffers[0]={handle,iova,1024};
        NativeAdrenoAbiSubmitReply reply{};
        std::unique_lock<std::mutex> own(c.lock);
        if(c.closing)return kIOReturnAborted;
        ++c.submits;
        IOReturn status;
        for(;;) {
            status=c.box->core.submit(&request,&reply,&ringClock);
            if(status!=NativeAdrenoSubmitRetry)break;
            own.unlock();
            ++waits;std::this_thread::yield();
            own.lock();
            if(c.closing) {status=kIOReturnAborted;break;}
        }
        if(!--c.submits && c.closing)c.submitsDone.notify_all();
        *fence=uint32_t(reply.fence);
        return status;
    }
    /* One page at an address of the connection's window. */
    uint64_t bo(Connection &c,uint64_t iova,IOReturn want=kIOReturnSuccess)
    {
        std::lock_guard<std::mutex> own(c.lock);
        NativeAdrenoAbiBoAlloc alloc{Page,12,0};NativeAdrenoAbiBoAllocReply made{};
        CHECK(!c.box->core.allocBo(&alloc,&made,&ringClock) && made.handle);
        NativeAdrenoAbiBoMap map{made.handle,iova,3,0,2,0};NativeAdrenoAbiBoMapReply mapped{};
        CHECK(c.box->core.mapBo(&map,&mapped)==want);
        return made.handle;
    }
};

/* The place an open must get, from a plain set of the taken ones: the lowest free one a process may have. */
static unsigned expected(const Places &places,const std::set<unsigned> &taken)
{
    for(unsigned place=1;place<places.map().count();++place)if(!taken.count(place))return place;
    return NativeAdrenoNoPlace;
}
static unsigned randomOrder()
{
    std::unique_ptr<Shell> shell(new Shell);
    shell->up();
    Shell &s=*shell;
    std::mt19937 random(0x91);
    struct Client {Connection connection;uint64_t handle=0,iova=0,physical=0;};
    std::vector<std::unique_ptr<Client>> live;
    std::set<unsigned> taken;
    unsigned opened=0,closed=0,jobs=0;
    Client server;
    CHECK(!s.open(server.connection,Server) && server.connection.place==0);
    const auto one=[&] {
        std::unique_ptr<Client> c(new Client);
        const unsigned want=expected(s.places,taken);
        CHECK(!s.open(c->connection,Process) && c->connection.place==want && s.places.connection(want)==&c->connection);
        taken.insert(want);++opened;
        const NativeAdrenoClientWindow window=s.places.map().window(want);
        c->iova=random()&1?window.start:window.start+window.bytes-Page;
        c->handle=s.bo(c->connection,c->iova);
        const NativeAdrenoMemory *memory=c->connection.box->core.memoryOf(c->handle);
        c->physical=memory->spans()[0].physical;
        /* only inside its own window: the next page after it and WindowServer's window are refused */
        if(!(opened%50)) {
            for(uint64_t outside:{window.start+window.bytes,window.start-Page,s.places.map().window(0).start}) {
                const uint64_t h=s.bo(c->connection,outside,kIOReturnBadArgument);
                NativeAdrenoAbiBoFree drop{h};
                CHECK(!c->connection.box->core.freeBo(&drop));
            }
        }
        live.push_back(std::move(c));
    };
    const auto work=[&](Client &c) {
        uint32_t fence=0;
        for(;;) {
            NativeAdrenoSubmitCommands request{};
            request.buffer_count=1;request.buffers[0]={c.handle,c.iova,1024};
            NativeAdrenoAbiSubmitReply reply{};
            const IOReturn status=c.connection.box->core.submit(&request,&reply,&ringClock);
            /* the pool of job slots is full, or this connection's own share of them */
            if(status==NativeAdrenoSubmitRetry || status==kIOReturnBusy) {cp.complete(cp.done+1);continue;}
            CHECK(!status && reply.fence);fence=uint32_t(reply.fence);break;
        }
        CHECK(s.submit.issued(fence));
        ++jobs;
    };
    const auto drop=[&](size_t index) {
        Client &c=*live[index];
        const unsigned place=c.connection.place;
        const uint64_t iova=c.iova;
        cp.completeAll();
        CHECK(!s.close(c.connection,1000000) && !s.places.connection(place) && !s.places.orphan(place) && !s.vm.pagedLeaf(iova));
        taken.erase(place);++closed;
        live.erase(live.begin()+long(index));
    };
    for(unsigned i=0;i<Crowd;++i)one();
    CHECK(s.places.live()==Crowd+1 && s.places.peak()==Crowd+1 && s.places.connection(Crowd)==&live.back()->connection &&
          s.places.reached()>=Crowd+1);
    for(auto &c:live)work(*c);   /* more ranges than the submit object has job slots: each waits its turn, none is refused */
    for(auto &c:live) {
        const uint64_t leaf=s.vm.pagedLeaf(c->iova);
        CHECK((leaf&UINT64_C(0x0000fffffffff000))==c->physical && s.places.map().at(c->iova)==c->connection.place);
    }
    CHECK(!s.vm.auditTables());
    while(closed<2*Crowd || opened<3*Crowd) {
        const bool more=opened<3*Crowd && (live.empty() || (live.size()<Crowd && random()&1));
        if(more) {one();if(random()&1)work(*live.back());}
        else if(!live.empty()) {
            const size_t index=random()%live.size();
            if(random()&1)work(*live[index]);
            drop(index);
        }
        CHECK(s.places.live()==live.size()+1 && !s.places.orphans());
        if(!(opened%97)) {
            unsigned seen=0;
            s.places.each([&](unsigned place,Places::Place &at) {
                CHECK(at.connection && !at.orphan && at.connection->place==place && (!place || taken.count(place)));++seen;
            });
            CHECK(seen==live.size()+1 && !s.vm.auditTables());
        }
    }
    while(!live.empty())drop(random()%live.size());
    CHECK(s.places.peak()==Crowd+1 && !s.places.refused());
    CHECK(!s.close(server.connection,0));
    s.down();
    std::printf("%u connections at once, %u opened and closed in random order with %u jobs; ",Crowd,opened,jobs);
    return opened;
}

/* Every place there is. */
static void exhaustion()
{
    std::unique_ptr<Shell> shell(new Shell);
    shell->up();
    Shell &s=*shell;
    const unsigned most=s.places.map().count();
    std::vector<std::unique_ptr<Connection>> all;
    all.emplace_back(new Connection);
    CHECK(!s.open(*all[0],Server) && !all[0]->place);
    {   /* no memory for the next block of places: that open is refused, the ones there are stay; with memory it works */
        const size_t before=s.places.bytes();
        CHECK(!s.places.reach(most) && !s.places.reach(NativeAdrenoNoPlace) && s.places.bytes()==before);
        NativeAdrenoBlocks<uint64_t,64> data;
        CHECK(data.prepare(200) && data.reach(1));
        data[63]=7;fixture.metadata_fail=true;
        CHECK(!data.reach(65) && data.reached()==64 && data[63]==7);
        fixture.metadata_fail=false;
        CHECK(data.reach(65) && data.reached()==128 && data[63]==7 && !data[64] && !data.reach(300) && data.reached()==256);
        data.release();
    }
    for(unsigned place=1;place<most;++place) {
        all.emplace_back(new Connection);
        CHECK(!s.open(*all.back(),Process) && all.back()->place==place);
    }
    CHECK(s.places.live()==most && s.places.pick(false,Process)==NativeAdrenoNoPlace && s.places.pick(true,Server)==NativeAdrenoNoPlace);
    /* the last place works like any other */
    const NativeAdrenoClientWindow last=s.places.map().window(most-1);
    const uint64_t iova=last.start+last.bytes-Page,handle=s.bo(*all.back(),iova);
    uint32_t fence=0;
    CHECK(!s.submitJob(*all.back(),handle,iova,&fence) && fence && s.vm.pagedLeaf(iova));
    cp.completeAll();
    /* full: a clean refusal, whoever asks; nothing else moves */
    Connection late;
    const size_t bytes=s.places.bytes();
    for(unsigned again=0;again<3;++again)CHECK(s.open(late,Process)==kIOReturnNoResources && !late.box);
    CHECK(s.open(late,Server)==kIOReturnNoResources && s.places.refused()==4 && s.places.live()==most && s.places.bytes()==bytes &&
          s.vm.objectCount()==1 && s.vm.pagedLeaf(iova));
    CHECK(s.budget.inUse()==s.charged() && !s.budget.refusals());   /* every place fits in the budget; the refusals were the places' */
    /* one goes: exactly its place is free again */
    const unsigned middle=most/2;
    CHECK(!s.close(*all[middle],0) && !s.open(late,Process) && late.place==middle && s.open(*all[middle],Process)==kIOReturnNoResources);
    CHECK(!s.close(late,0) && !s.open(*all[middle],Process) && all[middle]->place==middle);
    for(auto &c:all)CHECK(!s.close(*c,1000000));
    CHECK(s.places.peak()==most && s.places.refused()==5);
    s.down();
    std::printf("all %u places taken, the next open refused; ",most);
}

/* Dies with its job in the CP. How the job ends: by its fence (the CP was only slow), or by a recovery. */
static void dyingClient(bool hangs)
{
    std::unique_ptr<Shell> shell(new Shell);
    shell->up();
    Shell &s=*shell;
    std::vector<uint32_t> store(NativeAdrenoSubmitReplayStoreWords);
    CHECK(!s.submit.attachReplayStore(store.data(),store.size()));
    Connection dead,other,next;
    std::vector<std::unique_ptr<Connection>> below;   /* the dying one's place is past the submit object's pool of ranges (macOS) */
    const unsigned at=std::min<unsigned>(s.places.map().count()-4,300);
    for(unsigned place=1;place<at;++place) {below.emplace_back(new Connection);CHECK(!s.open(*below.back(),Process));}
    CHECK(!s.open(dead,Process) && dead.place==at && !s.open(other,Process) && other.place==at+1);
    const uint64_t deadIova=s.places.map().window(at).start,otherIova=s.places.map().window(at+1).start;
    const uint64_t deadBo=s.bo(dead,deadIova),otherBo=s.bo(other,otherIova);
    uint32_t first=0,second=0,third=0;   /* the dead one's job, then one each of two others */
    CHECK(!s.submitJob(dead,deadBo,deadIova,&first) && !s.submitJob(other,otherBo,otherIova,&second) && second==first+1);
    /* The process is gone, its job is not: an orphan in its place, its page still mapped and wired. */
    const size_t pages=fixture.live.size();
    CHECK(s.close(dead,1000)==kIOReturnTimeout && !dead.box);
    CHECK(s.places.live()==at && s.places.orphans()==1 && s.places.orphan(at) && !s.places.connection(at));
    CHECK(s.vm.pagedLeaf(deadIova) && fixture.live.size()==pages && s.submit.hasCancelledJobs());
    CHECK(!s.reap() && s.places.orphan(at) && s.budget.inUse()==s.charged());   /* the orphan keeps its tables, and their charge */
    CHECK(!s.open(next,Process) && next.place==at+2);   /* not the orphan's place */
    const uint64_t nextIova=s.places.map().window(at+2).start,nextBo=s.bo(next,nextIova);
    CHECK(!s.submitJob(next,nextBo,nextIova,&third) && third==second+1);
    const size_t held=fixture.live.size();
    if(!hangs)cp.complete(first);
    else {   /* the CP stops in the dead one's job: halt, plan, restart the ring, replay the innocent jobs */
        NativeAdrenoRanges inFlight;
        CHECK(!s.submit.halt(&inFlight) &&
              inFlight==(NativeAdrenoRangeBit(at)|NativeAdrenoRangeBit(at+1)|NativeAdrenoRangeBit(at+2)));
        NativeAdrenoSubmitPlan plan{};
        CHECK(!s.submit.plan(false,&plan) && plan.replay_ranges==(NativeAdrenoRangeBit(at+1)|NativeAdrenoRangeBit(at+2)) &&
              plan.replay_jobs==2 && plan.failed==1);
        uint32_t stopped=0,replayed=0;
        CHECK(!s.ring.recover(&stopped,&plan.restart) && stopped==third);
        CHECK(!s.submit.replay(&replayed) && replayed==2 && !s.submit.hasCancelledJobs());
        s.submit.resume();
    }
    const uint64_t orphanCharge=s.budget.inUse();
    CHECK(s.reap()==1 && !s.places.orphans() && !s.places.orphan(at) && !s.vm.pagedLeaf(deadIova) && fixture.live.size()==held-1);
    CHECK(s.budget.inUse()==s.charged() && s.budget.inUse()<orphanCharge);   /* the reap gave back the dead one's charge */
    /* the place is the next one's, with an empty window; the others never noticed */
    Connection heir;
    CHECK(!s.open(heir,Process) && heir.place==at && !heir.box->core.liveObjects() && !heir.box->core.windowPeak());
    CHECK(s.vm.pagedLeaf(otherIova) && s.vm.pagedLeaf(nextIova) && !other.box->status.faults() && !next.box->status.faults() &&
          s.submit.outstanding()==2);
    const uint32_t end=s.ring.writeIndex();
    __atomic_store_n(&cp.fences[0],end,__ATOMIC_RELEASE);__atomic_store_n(&cp.fences[1],third,__ATOMIC_RELEASE);
    cp.done=third;
    CHECK(!s.submit.wait(third,&ringClock,1000) && !s.submit.retireCompleted() && !s.submit.outstanding());
    for(Connection *c:{&other,&next,&heir})CHECK(!s.close(*c,1000));
    for(auto &c:below)CHECK(!s.close(*c,1000));
    CHECK(!s.submit.attachReplayStore(nullptr,0));
    s.down();
}
/* Dies while its thread waits for a job slot: other connections' jobs hold the whole pool and the CP does not move. The close ends the
 * wait, and there is nothing to reap. (Upstream has no more places than slots: nobody waits for one there.) */
static void dyingInSubmit()
{
    std::unique_ptr<Shell> shell(new Shell);
    shell->up();
    Shell &s=*shell;
    std::vector<std::unique_ptr<Connection>> busy;
    if(s.places.map().count()>NativeAdrenoSubmitPoolJobs) {
        for(unsigned i=1;i<NativeAdrenoSubmitPoolJobs;++i) {
            busy.emplace_back(new Connection);
            Connection &c=*busy.back();
            uint32_t fence=0;
            CHECK(!s.open(c,Process));
            const uint64_t iova=s.places.map().window(c.place).start,handle=s.bo(c,iova);
            CHECK(!s.submitJob(c,handle,iova,&fence) && fence==i);
        }
        Connection c;
        CHECK(!s.open(c,Process));
        const unsigned place=c.place;
        const uint64_t iova=s.places.map().window(place).start,handle=s.bo(c,iova);
        IOReturn result=kIOReturnSuccess;
        std::thread process([&] {uint32_t fence=0;result=s.submitJob(c,handle,iova,&fence);});
        while(s.waits<3)std::this_thread::yield();
        CHECK(!s.close(c,0) && !s.places.orphans() && !s.places.connection(place));
        process.join();
        CHECK(result==kIOReturnAborted && s.submit.outstanding()==busy.size());
        cp.completeAll();
        for(auto &b:busy)CHECK(!s.close(*b,1000));
    }
    s.down();
}

/* Connections come, work and die on several threads while the CP completes, the tick reaps and trims, and others read. */
static unsigned threads()
{
    std::unique_ptr<Shell> shell(new Shell);
    shell->up();
    Shell &s=*shell;
    constexpr unsigned Workers=6,Rounds=16,Held=24,Growth=100;
    std::atomic<bool> working{true};
    std::atomic<unsigned> opened{0},orphaned{0},refused{0},jobs{0};
    std::thread gpu([&] {
        std::mt19937 random(7);
        for(;;) {
            const uint32_t issued=cp.issued.load(std::memory_order_acquire),done=cp.done.load(std::memory_order_acquire);
            if(issued!=done)cp.complete(done+1+random()%(issued-done));
            else if(!working.load(std::memory_order_acquire))break;
            if(random()&1)std::this_thread::yield();
        }
    });
    std::thread tick([&] {
        while(working.load(std::memory_order_acquire)) {
            s.reap();
            CHECK(!s.submit.retireCompleted() && !s.vm.trimTables());
            std::this_thread::yield();
        }
    });
    std::thread reader([&] {   /* the fault path and the sysctls: a place's record and the count without the registry's lock */
        uint64_t seen=0;
        while(working.load(std::memory_order_acquire)) {
            const unsigned reached=s.places.reached();
            CHECK(reached<=s.places.map().count());
            for(unsigned place=0;place<reached;++place)seen+=__atomic_load_n(&s.places.at(place)->opens,__ATOMIC_RELAXED);
            (void)s.places.map().at(seen*Page);(void)s.submit.outstanding();(void)s.vm.mappedBytes();
            CHECK(s.budget.inUse()<=s.budget.most() && s.budget.peak()<=s.budget.most());   /* the sysctl's figures, lock free */
            std::this_thread::yield();
        }
    });
    std::thread grower([&] {   /* more than one block of places at once: the registry grows while the others read it */
        std::vector<std::unique_ptr<Connection>> held;
        while(held.size()<Growth) {
            std::unique_ptr<Connection> c(new Connection);
            const IOReturn status=s.open(*c,Process);
            if(status==kIOReturnNoResources) {++refused;break;}
            CHECK(!status);++opened;held.push_back(std::move(c));
            std::this_thread::yield();
        }
        for(auto &c:held)CHECK(!s.close(*c,0));
    });
    std::vector<std::thread> workers;
    for(unsigned w=0;w<Workers;++w)workers.emplace_back([&,w] {
        std::mt19937 random(100+w);
        for(unsigned round=0;round<Rounds;++round) {
            Connection held[Held];
            for(Connection &c:held) {
                const IOReturn status=s.open(c,Process);
                if(status==kIOReturnNoResources) {++refused;continue;}   /* upstream's table is small enough to be full here */
                CHECK(!status);++opened;
                const NativeAdrenoClientWindow window=s.places.map().window(c.place);
                const uint64_t iova=window.start+(random()%64)*Page,handle=s.bo(c,iova);
                /* one thread of the process submits; another may take the connection down meanwhile */
                std::atomic<bool> started{false};
                std::thread process([&,count=1+random()%6] {
                    uint32_t last=0;
                    for(unsigned job=0;job<count;) {
                        uint32_t fence=0;
                        const IOReturn result=s.submitJob(c,handle,iova,&fence);
                        started=true;
                        if(result==kIOReturnAborted)break;
                        if(result==kIOReturnBusy) {CHECK(last && !s.submit.wait(last,&ringClock,10000000));continue;}   /* its share is in flight */
                        CHECK(!result && fence);last=fence;++job;++jobs;
                    }
                });
                const bool dies=random()&1;
                if(dies) {
                    while(!started)std::this_thread::yield();
                    if(s.close(c,0))++orphaned;
                }
                process.join();
            }
            for(Connection &c:held)if(c.box && s.close(c,random()&1?1000000:0))++orphaned;
        }
    });
    for(auto &w:workers)w.join();
    grower.join();
    working=false;
    gpu.join();tick.join();reader.join();
    cp.completeAll();
    s.reap();
    CHECK(s.reaped==orphaned && s.places.peak()<=s.places.map().count());
#ifdef ADRENO830_MACOS
    CHECK(opened==Workers*Rounds*Held+Growth && !refused && !s.places.refused() && s.places.reached()>64);
#endif
    s.down();
    std::printf("open, submit, close, reap, trim and readers on %u threads: %u connections, %u jobs, %u died with work in flight; ",
        Workers*2+4,opened.load(),jobs.load(),orphaned.load());
    return opened;
}

/* W-091 review P1: what one connection wires for its tables, and all of them. */
static void tableBudget()
{
    std::unique_ptr<Shell> shell(new Shell);
    shell->up();
    Shell &s=*shell;
    void *const task=reinterpret_cast<void *>(0x77);
    const auto alloc=[](Connection &c,IOReturn want=kIOReturnSuccess) {
        std::lock_guard<std::mutex> own(c.lock);
        NativeAdrenoAbiBoAlloc request{Page,12,0};NativeAdrenoAbiBoAllocReply reply{};
        CHECK(c.box->core.allocBo(&request,&reply,&ringClock)==want && !reply.handle==!!want);
        return reply.handle;
    };
    const auto release=[](Connection &c,uint64_t handle) {
        std::lock_guard<std::mutex> own(c.lock);
        const NativeAdrenoAbiBoFree request{handle};
        CHECK(!c.box->core.freeBo(&request));
    };
    /* the review's loop: imports whose wiring fails and allocations without memory, each a call that takes an entry and fails */
    const auto failures=[&](Connection &c,unsigned count) {
        std::lock_guard<std::mutex> own(c.lock);
        NativeAdrenoUserClient &core=c.box->core;
        const NativeAdrenoAbiBoImport import{0x20000000,2*Page};
        const NativeAdrenoAbiBoAlloc request{Page,12,0};
        for(unsigned i=0;i<count;++i) {
            NativeAdrenoAbiBoAllocReply reply{};
            fixture.prepare_fail=true;
            CHECK(core.importBo(&import,task,&reply)==kIOReturnIOError && !reply.handle);
            fixture.prepare_fail=false;fixture.allocation_fail=true;
            CHECK(core.allocBo(&request,&reply,&ringClock)==kIOReturnNoMemory && !reply.handle);
            fixture.allocation_fail=false;
        }
    };
    Connection c;
    CHECK(!s.open(c,Process));
    NativeAdrenoUserClient &core=c.box->core;
    failures(c,1);   /* the first takes the connection's first block of entries and its index */
    const size_t tables=core.tableBytes();
    const uint64_t wired=s.budget.inUse(),live=fixture.live.size(),metadata=fixture.metadata.size();
    CHECK(tables && wired==s.charged() && !core.liveObjects());
    failures(c,20000);   /* more than the 16384 entries a connection has */
    CHECK(core.tableBytes()==tables && s.budget.inUse()==wired && fixture.live.size()==live && fixture.metadata.size()==metadata &&
          !core.liveObjects() && !core.earlyReuses());
    const uint64_t first=alloc(c);
    CHECK(core.tokenOf(first)==1 && core.tableBytes()==tables);   /* the next object is the first entry's */
    release(c,first);
    /* From the freed slots: once NativeAdrenoClientSlotQuarantine objects came after it, the oldest freed slot is the next one's, and
     * failed calls give it back first: the next object still gets it, its handle one generation on. */
    native_adreno_slot_handles=1;
    for(unsigned i=0;i<NativeAdrenoClientSlotQuarantine;++i)release(c,alloc(c));
    const size_t grown=core.tableBytes();
    failures(c,20000);
    CHECK(core.tableBytes()==grown && s.budget.inUse()==s.charged() && !core.earlyReuses());
    const uint64_t again=alloc(c);
    CHECK(core.tokenOf(again)==1 && again>>32==2 && core.tableBytes()==grown);
    native_adreno_slot_handles=0;
    release(c,again);
    CHECK(!s.close(c,0) && s.budget.inUse()==s.places.bytes());   /* the close gave back its tables and its fixed bytes */

    /* Connections up to the budget: one costs its fixed bytes and tables with an object; the next open is refused cleanly. */
    const uint64_t registry=s.budget.inUse();
    {
        Connection probe;
        CHECK(!s.open(probe,Process));
        release(probe,s.bo(probe,s.places.map().window(probe.place).start));
        CHECK(!s.close(probe,0) && s.budget.inUse()==registry);
    }
    Connection one;
    CHECK(!s.open(one,Process));
    const uint64_t firstBo=s.bo(one,s.places.map().window(one.place).start),cost=s.budget.inUse()-registry;
    constexpr unsigned Fit=8;
    s.budget.limit=registry+Fit*cost+1;
    std::vector<std::unique_ptr<Connection>> crowd;
    std::vector<uint64_t> iovas;
    for(unsigned i=1;i<Fit;++i) {
        crowd.emplace_back(new Connection);
        Connection &next=*crowd.back();
        CHECK(!s.open(next,Process));
        iovas.push_back(s.places.map().window(next.place).start+Page);
        (void)s.bo(next,iovas.back());
    }
    CHECK(s.budget.inUse()==registry+Fit*cost && s.budget.inUse()==s.charged());
    const unsigned notes=budgetNotes,places=s.places.live();
    Connection refused;
    CHECK(s.open(refused,Process)==kIOReturnNoResources && !refused.box && s.budget.refusals()==1 && budgetNotes==notes+1);
    CHECK(s.places.live()==places && !s.places.refused() && s.budget.inUse()==registry+Fit*cost);   /* nothing else moved */
    for(uint64_t iova:iovas)CHECK(s.vm.pagedLeaf(iova));
    /* A connection's growth refused: a full first block of entries, the index's next size over the budget; its objects stay. The
     * entries and index it has are its own: freeing one makes room for the next object at no charge. */
    std::vector<uint64_t> held{firstBo};
    while(held.size()<NativeAdrenoClientMinObjects)held.push_back(alloc(one));
    CHECK(alloc(one,kIOReturnNoResources)==0 && one.box->core.liveObjects()==NativeAdrenoClientMinObjects && s.budget.refusals()==2);
    release(one,held.back());held.pop_back();
    held.push_back(alloc(one));   /* no budget for a fresh block: the freed slot early (as without memory for one) */
    CHECK(one.box->core.liveObjects()==NativeAdrenoClientMinObjects && one.box->core.earlyReuses()==1 && s.budget.refusals()==3 &&
          s.budget.inUse()==s.charged() && s.budget.inUse()<=s.budget.most());
    for(size_t i=1;i<held.size();++i)release(one,held[i]);
    /* one close: its charge comes back, and the refused open works */
    CHECK(!s.close(*crowd.back(),0) && s.budget.inUse()==registry+(Fit-1)*cost);
    crowd.pop_back();
    CHECK(!s.open(refused,Process) && s.budget.refusals()==3);
    for(auto &next:crowd)CHECK(!s.close(*next,0));
    CHECK(!s.close(refused,0) && !s.close(one,0) && s.budget.inUse()==registry);
    s.budget.limit=s.budget.share(UINT64_C(16)<<30);
    CHECK(s.budget.peak()<=s.budget.most());
    s.down();
    std::printf("%u failed imports and allocations wired nothing (%zu table bytes before and after), %u connections up to a budget of "
        "%llu bytes and the next refused, a connection's growth refused with its objects kept, every charge back; ",
        4*20000,grown,Fit,(unsigned long long)(registry+Fit*cost+1));
}

int main(int argc,char **argv)
{
    std::printf("PASS: the places' life: ");
    const bool only=argc>1 && !std::strcmp(argv[1],"--threads");
    if(!only) {
        randomOrder();
        exhaustion();
        tableBudget();
    }
    dyingClient(false);dyingClient(true);dyingInSubmit();
    std::printf("a connection that dies with its job in the CP keeps its place and pages until the fence or a recovery resolves it; ");
    threads();
    std::printf("every BO, table and place back\n");
    return 0;
}
