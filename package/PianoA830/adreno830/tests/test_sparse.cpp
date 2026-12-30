/* SPDX-License-Identifier: MIT */
/* Sparse objects (NativeAdrenoVmSparse.inc): the real user-client core and paged VM over the SMMU model and a model of the TLB it
 * invalidates (test_gpuvm.cpp's).
 *  - what a kernel answers: the flag, the page of zeros the SMMU is told of with the first object, and nothing before; no CPU view;
 *  - bind, bind again and unbind, many ranges at once and past 512 pages, awake, asleep and in a reset; what is refused changes nothing;
 *  - memory freed while bound stays until its last page goes, whichever side goes first, and at the connection's end;
 *  - bound memory is not parked and not purged; parked memory comes back to be bound;
 *  - four thousand random steps against a model, with the tables audited and no TLB entry differing from them at any job.
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoSmmuContext.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp A830Rings.cpp NativeAdrenoSubmit.cpp NativeAdrenoUserClient.cpp NativeAdrenoTimer.cpp Adreno830Status.cpp tests/A830HostSched.cpp */
#include "XnuMemoryFixture.h"
#include "../A830Emergency.h"
#include "../Adreno830Status.h"
#include "A830SmmuModel.h"
#include "JobsDone.h"
#include "NativeAdrenoPlaces.h"
#include "NativeAdrenoSmmuContext.h"
#include "NativeAdrenoUserClient.h"
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <vector>
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out) {*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *,size_t,NativeAdrenoCacheOperation) {return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t,size_t,NativeAdrenoCacheOperation) {return kIOReturnSuccess;}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *,size_t,bool) {return kIOReturnSuccess;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *,size_t,uint32_t *) {return kIOReturnSuccess;}
extern "C" int proc_selfpid(void) {return 100;}
#undef CHECK   /* A830FakeCp.h's */
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)

#ifndef ADRENO830_MACOS
int main() {std::puts("PASS: sparse objects are a macOS build's");}
#else
namespace {
constexpr unsigned InputBits=48;
constexpr uint64_t Page=4096,Pages=UINT64_C(0x0000fffffffff000);
using Budget=NativeAdrenoGpuBudget;
enum class Phase {Awake,Asleep,Reset} phase;

struct Gpu {
    A830SmmuModel model;
    NativeAdrenoSmmuProgrammer programmer;
    NativeAdrenoSmmuContext smmu;
    NativeAdrenoVm vm;
    NativeAdrenoSubmit submit;
    Budget budget;
    const NativeAdrenoPlaceMap places{UINT64_C(1)<<InputBits};
    FakeCp cp;   /* its rings; complete() says how far it got */
    std::vector<uint32_t> packets=std::vector<uint32_t>(NativeAdrenoSubmitReplayStoreWords);
    std::deque<uint32_t> jobs;   /* the fences of those in the CP */
    /* The TLB: what the GPU translated and nothing invalidated since. */
    std::map<uint64_t,uint64_t> tlb;
    unsigned asids=0;
    size_t vals=0;
    unsigned lookups=0;

    void invalidated()
    {
        if(asids!=model.tlbiasid) {asids=model.tlbiasid;tlb.clear();}
        for(;vals<model.tlbival.size();++vals)tlb.erase((model.tlbival[vals]&((UINT64_C(1)<<36)-1))<<12);
    }
    /* The GPU works on these addresses now: it translates with what its TLB holds, and everything the TLB holds must still be so. */
    void run(const std::vector<uint64_t> &addresses)
    {
        invalidated();
        for(const uint64_t at:addresses) {
            const uint64_t leaf=vm.pagedLeaf(at);
            CHECK(leaf&1);
            const auto held=tlb.emplace(at,leaf).first;
            CHECK(held->second==leaf);
            ++lookups;
        }
        for(const auto &held:tlb)CHECK(vm.pagedLeaf(held.first)==held.second);
    }
    void complete(size_t count)
    {
        if(!count)return;
        const uint32_t last=jobs[count-1];
        jobs.erase(jobs.begin(),jobs.begin()+long(count));
        /* one that was given up while it waited for a ring is over with a retirement */
        if(!jobsDone(cp,submit,last))CHECK(!submit.retireCompleted() && jobsDone(cp,submit,last));
    }
    void sleep() {if(phase==Phase::Awake && jobs.empty()) {phase=Phase::Asleep;model.powered=false;cp.asleep=true;}}   /* the model exits on an access now */
    void wake() {model.powered=true;cp.asleep=false;phase=Phase::Awake;}
};
Gpu *gpu;
uint64_t clockUs,zeros;
unsigned discards;
IOReturn discardAnswer;
NativeAdrenoMemory zeroPage;
const NativeAdrenoRingClock ringClock{nullptr,[](void *) {return clockUs;},[](void *) {clockUs+=1000;return 0;}};

void boot()
{
    static const ArmSmmu4KStream routes[2]={{0,0},{3,1}};
    Gpu &g=*(gpu=new Gpu);
    adreno830_ext_inflight=5;   /* as the board boots */
    g.model.boot(91);
    const auto stream=[](void *,unsigned,const ArmSmmu4KStream *) -> IOReturn {return kIOReturnUnsupported;};
    const auto streams=[](void *,unsigned,const ArmSmmu4KStream *,size_t) -> IOReturn {return kIOReturnSuccess;};
    g.programmer={nullptr,&g.model.io,0x4C017E18,0x40000015,0x5511,stream,
        [](void *,unsigned,const ArmSmmu4KContextImage *,uint64_t,NativeAdrenoSmmuProgramReport *) -> IOReturn {return kIOReturnUnsupported;},
        stream,streams,streams,[](void *,unsigned) -> IOReturn {return kIOReturnUnsupported;}};
    NativeAdrenoVmPagedConfig config;
    config.input_bits=InputBits;config.output_bits=36;config.aperture=UINT64_C(1)<<InputBits;
    uint64_t root=0;
    CHECK(!g.vm.preparePaged(config,&root));
    CHECK(!g.smmu.preparePaged(root,config.aperture,NativeAdrenoSmmuContext::MaxLeaves,0,1,4000,36,InputBits));
    const NativeAdrenoSmmuBinding binding{&g.programmer,g.smmu.configHandle(),0,A830SmmuModel::cb(0),routes,2};
    CHECK(!g.vm.attachPaged(binding,262144) && !g.vm.reserveWindow(0,0x100000));
    CHECK(!zeroPage.allocate(Page,36,true,Page));
    zeros=zeroPage.spans()[0].physical;
    g.vm.setFenceSource(&g.submit.line());
    CHECK(!g.submit.attachReplayStore(g.packets.data(),g.packets.size()) && !g.submit.attach(&g.vm,&g.cp.rings));
}
void power(bool sparse)
{
    gpu->vm.setPower({[] {return phase==Phase::Awake;},[] {},[] {return phase==Phase::Asleep;},
        sparse?[](uint64_t page) -> IOReturn {CHECK(page==zeros);++discards;return discardAnswer;}:(IOReturn (*)(uint64_t))nullptr});
}

struct Process {
    NativeAdrenoUserClient client;
    NativeAdrenoClientWindow window;
    explicit Process(unsigned place):window(gpu->places.window(place))
    {
        CHECK(!client.open(NativeAdrenoAbiVersion,&gpu->vm,&gpu->submit,InputBits,36));
        CHECK(!client.setScope(place*NativeAdrenoAbiMaxQueues,window.start,window.bytes));
        client.setGpuBudget(&gpu->budget,false);
    }
    IOReturn alloc(uint64_t pages,uint32_t tag,uint64_t *handle)
    {
        const NativeAdrenoAbiBoAlloc request{pages*Page,tag?12u:16u,tag};   /* W-412: only a 64 KiB aligned request takes runs */
        NativeAdrenoAbiBoAllocReply made{};
        const IOReturn status=client.dispatch(NativeAdrenoMethodBoAlloc,&request,sizeof request,&made,sizeof made,&ringClock);
        *handle=made.handle;
        return status;
    }
    IOReturn map(uint64_t handle,uint64_t at)
    {
        const NativeAdrenoAbiBoMap request{handle,window.start+at*Page,3,0,2,0};
        NativeAdrenoAbiBoMapReply mapped{};
        return client.dispatch(NativeAdrenoMethodBoMap,&request,sizeof request,&mapped,sizeof mapped,&ringClock);
    }
    IOReturn free(uint64_t handle,uint64_t *sequence=nullptr)
    {
        const NativeAdrenoAbiBoFree request{handle};
        NativeAdrenoAbiBoFreeReply reply{};
        const IOReturn status=client.dispatch(NativeAdrenoMethodBoFree,&request,sizeof request,&reply,sizeof reply,&ringClock);
        if(sequence)*sequence=reply.sequence;
        return status;
    }
    IOReturn bind(uint64_t sparse,uint64_t memory,const std::vector<NativeAdrenoAbiBindRange> &ranges)
    {
        NativeAdrenoAbiBoBind request{};
        request.handle=sparse;request.memory=memory;request.count=uint32_t(ranges.size());
        for(size_t i=0;i<ranges.size() && i<NativeAdrenoAbiMaxBindRanges;++i)request.ranges[i]=ranges[i];
        return client.dispatch(NativeAdrenoMethodBoBind,&request,sizeof request,nullptr,0,&ringClock);
    }
    uint64_t leaf(uint64_t at) {return gpu->vm.pagedLeaf(window.start+at*Page)&Pages;}
    /* A job in this buffer that reads these pages. */
    uint32_t work(uint64_t handle,uint64_t at,const std::vector<uint64_t> &pages,const Process *target=nullptr)
    {
        gpu->wake();
        NativeAdrenoSubmitCommands request{};
        request.buffer_count=1;request.buffers[0]={handle,window.start+at*Page,1024};
        NativeAdrenoAbiSubmitReply reply{};
        if(gpu->jobs.size()==2)gpu->complete(1);
        CHECK(!client.submit(&request,&reply,&ringClock));
        gpu->jobs.push_back(uint32_t(reply.fence));
        std::vector<uint64_t> addresses;
        for(uint64_t page:pages)addresses.push_back((target?target:this)->window.start+page*Page);
        gpu->run(addresses);
        return uint32_t(reply.fence);
    }
    uint64_t physical(uint64_t handle,uint64_t page)
    {
        const NativeAdrenoMemory &m=*client.memoryOf(handle);
        for(size_t i=0;i<m.spanCount();++i)
            if(page*Page-m.spans()[i].offset<m.spans()[i].bytes)return m.spans()[i].physical+page*Page-m.spans()[i].offset;
        CHECK(0);return 0;
    }
};
void audit()
{
    ArmSmmu4KPagedAuditResult result{};
    CHECK(!gpu->vm.poisoned() && !gpu->vm.auditTables(&result) && !gpu->model.violations && !gpu->model.aborts);
}

void answers()
{
    Process p(3);
    NativeAdrenoAbiParams params{};
    uint64_t handle=0;
    const auto flag=[&] {CHECK(!p.client.query(&params));return (params.flags&NativeAdrenoParamsSparse)!=0;};
    /* No page of zeros, or an SMMU without the region: as a kernel that never heard of it. */
    power(true);
    CHECK(!flag() && p.alloc(4,NativeAdrenoBoAllocSparse,&handle)==kIOReturnUnsupported && !handle);
    CHECK(!gpu->vm.fillNull(zeroPage) && flag());
    power(false);
    CHECK(!flag() && p.alloc(4,NativeAdrenoBoAllocSparse,&handle)==kIOReturnUnsupported && !handle && !gpu->budget.inUse());
    /* Told with the first object only, and asked again as long as it does not take it. */
    power(true);
    CHECK(flag() && !discards);
    discardAnswer=kIOReturnUnsupported;
    CHECK(p.alloc(4,NativeAdrenoBoAllocSparse,&handle)==kIOReturnUnsupported && !handle && discards==1);
    discardAnswer=kIOReturnSuccess;
    CHECK(!p.alloc(4,NativeAdrenoBoAllocSparse,&handle) && discards==2);
    uint64_t other=0,memory=0;
    CHECK(!p.alloc(4,NativeAdrenoBoAllocSparse,&other) && discards==2 && !p.free(other));
    CHECK(gpu->budget.inUse()==NativeAdrenoMemory::sparseBytes(4*Page) && p.client.liveObjects()==1);
    const NativeAdrenoAbiBoCpuMap view{handle};NativeAdrenoAbiBoCpuMapReply viewed{};
    CHECK(p.client.dispatch(NativeAdrenoMethodBoCpuMap,&view,sizeof view,&viewed,sizeof viewed,&ringClock)==kIOReturnUnsupported);
    /* Not yet mapped, then zeros. */
    CHECK(!p.alloc(2,0,&memory) && p.bind(handle,memory,{{0,0,1,0}})==kIOReturnBadArgument);
    CHECK(!p.map(handle,100));
    for(unsigned i=0;i<4;++i)CHECK(p.leaf(100+i)==zeros);
    audit();
    /* What is refused changes nothing. */
    CHECK(p.bind(handle,memory,{{4,0,1,0}})==kIOReturnBadArgument && p.bind(handle,memory,{{3,0,2,0}})==kIOReturnBadArgument &&
        p.bind(handle,memory,{{0,1,2,0}})==kIOReturnBadArgument && p.bind(handle,memory,{{0,0,0,0}})==kIOReturnBadArgument &&
        p.bind(handle,memory,{{1,0,1,0},{0,1,1,0}})==kIOReturnBadArgument && p.bind(handle,memory,{{0,0,2,0},{1,0,1,0}})==kIOReturnBadArgument &&
        p.bind(handle,memory,{{0,0,1,1}})==kIOReturnBadArgument && p.bind(handle,memory,{})==kIOReturnBadArgument &&
        p.bind(handle,0,{{0,1,1,0}})==kIOReturnBadArgument && p.bind(memory,handle,{{0,0,1,0}})==kIOReturnBadArgument &&
        p.bind(handle,handle,{{0,0,1,0}})==kIOReturnBadArgument && p.bind(handle,999,{{0,0,1,0}})==kIOReturnBadArgument &&
        p.bind(handle,memory,{{0xffffffff,0,2,0}})==kIOReturnBadArgument && p.bind(handle,memory,{{0,0xffffffff,2,0}})==kIOReturnBadArgument);
    NativeAdrenoAbiBoImport import{0x40000000,Page,0};NativeAdrenoAbiBoAllocReply imported{};
    CHECK(!p.client.importBo(&import,reinterpret_cast<void *>(2),&imported));
    CHECK(p.bind(handle,imported.handle,{{0,0,1,0}})==kIOReturnBadArgument && !p.free(imported.handle));
    Process stranger(4);
    CHECK(stranger.bind(handle,0,{{0,0,1,0}})==kIOReturnBadArgument && !stranger.client.releaseAll(&ringClock,1000));
    for(unsigned i=0;i<4;++i)CHECK(p.leaf(100+i)==zeros);
    CHECK(!p.client.memoryOf(memory)->deviceReferences());
    audit();
    CHECK(!p.client.releaseAll(&ringClock,1000) && !gpu->budget.inUse());
}

void binding(bool chunked)
{
    Process p(3);
    uint64_t sparse=0,a=0,b=0,ib=0;
    CHECK(!p.alloc(2000,NativeAdrenoBoAllocSparse,&sparse) && !p.map(sparse,1000));
    fixture.contiguous_limit=chunked?0:Page;
    native_adreno_contig_backoff[0]=0;   /* W-412: the run before without chunks holds the asking back for 5 s */
    CHECK(!p.alloc(1200,0,&a) && !p.alloc(8,0,&b) && !p.alloc(1,0,&ib) && !p.map(ib,0) && !p.map(b,10));
    fixture.contiguous_limit=0;
    CHECK(p.client.memoryOf(a)->chunked()==chunked);
    auto &model=gpu->model;
    /* A page at a time by address, more than 512 by ASID; one sync each. */
    size_t vals=model.tlbival.size();
    unsigned asids=model.tlbiasid,syncs=model.tlbsync;
    CHECK(!p.bind(sparse,b,{{0,4,2,0},{5,0,1,0}}));
    CHECK(model.tlbival.size()==vals+6 && model.tlbiasid==asids && model.tlbsync==syncs+1);
    CHECK(p.leaf(1000)==p.physical(b,4) && p.leaf(1001)==p.physical(b,5) && p.leaf(1002)==zeros && p.leaf(1005)==p.physical(b,0));
    CHECK(!p.bind(sparse,a,{{0,0,1200,0}}));
    CHECK(model.tlbiasid==asids+1 && model.tlbsync==syncs+2);
    for(unsigned i=0;i<1200;++i)CHECK(p.leaf(1000+i)==p.physical(a,i));
    CHECK(p.client.memoryOf(b)->deviceReferences()==1 && p.client.memoryOf(a)->deviceReferences()==1200);
    audit();
    /* One page of memory in many places, and a page bound to itself again. */
    CHECK(!p.bind(sparse,b,{{0,3,1,0},{1,3,1,0},{7,3,1,0}}) && !p.bind(sparse,b,{{1,3,1,0}}));
    CHECK(p.leaf(1000)==p.leaf(1007) && p.client.memoryOf(b)->deviceReferences()==4);
    audit();
    /* A job sees what is bound when it is submitted, a sleeping GPU's TLB is emptied before the next one. */
    p.work(ib,0,{1000,1001,1002,1300});
    gpu->complete(1);
    gpu->sleep();
    vals=model.tlbival.size();asids=model.tlbiasid;
    CHECK(phase==Phase::Asleep && !p.bind(sparse,0,{{0,0,3,0}}) && !p.bind(sparse,a,{{300,0,1,0}}) && model.tlbival.size()==vals && model.tlbiasid==asids);
    p.work(ib,0,{1000,1001,1002,1300});
    CHECK(p.leaf(1000)==zeros && p.leaf(1300)==p.physical(a,0) && model.tlbiasid==asids+1);
    gpu->complete(1);
    /* A reset owns the SMMU: later. */
    phase=Phase::Reset;
    const uint32_t before=p.client.memoryOf(a)->deviceReferences();
    CHECK(p.bind(sparse,a,{{0,0,3,0}})==kIOReturnBusy && p.leaf(1000)==zeros && p.client.memoryOf(a)->deviceReferences()==before);
    phase=Phase::Awake;
    audit();
    /* Bound memory stays where it is; memory that was parked comes back. */
    CHECK(!p.bind(sparse,0,{{0,0,2000,0}}) && p.client.memoryOf(a)->deviceReferences()==0);
    CHECK(!p.bind(sparse,b,{{9,7,1,0}}));
    p.client.reclaim(false);
    CHECK(p.client.memoryOf(a)->parked()==!chunked && !p.client.memoryOf(b)->parked() && p.leaf(1009)==p.physical(b,7));
    const NativeAdrenoAbiBoSetPurgeable give{b,NativeAdrenoPurgeableVolatile,0};NativeAdrenoAbiBoSetPurgeableReply state{};
    CHECK(p.client.dispatch(NativeAdrenoMethodBoSetPurgeable,&give,sizeof give,&state,sizeof state,&ringClock)==kIOReturnBusy);
    CHECK(!p.bind(sparse,a,{{0,0,1,0}}) && !p.client.memoryOf(a)->parked() && p.leaf(1000)==p.physical(a,0));
    audit();
    CHECK(!p.client.releaseAll(&ringClock,1000) && !gpu->budget.inUse());
}

void lifetimes()
{
    Process p(3);
    uint64_t sparse=0,other=0,memory=0,ib=0;
    const auto start=[&](uint64_t at=0) {
        CHECK(!p.alloc(8,NativeAdrenoBoAllocSparse,&sparse) && !p.map(sparse,at+100) && !p.alloc(8,NativeAdrenoBoAllocSparse,&other) && !p.map(other,at+200));
        CHECK(!p.alloc(4,0,&memory) && !p.map(memory,at+300) && !p.bind(sparse,memory,{{0,0,4,0}}) && !p.bind(other,memory,{{2,1,2,0}}));
    };
    CHECK(!p.alloc(1,0,&ib) && !p.map(ib,0));
    const uint64_t rest=gpu->budget.inUse(),two=2*NativeAdrenoMemory::sparseBytes(8*Page);
    /* The memory first: off its own addresses at once, gone with the last page. */
    start();
    uint64_t physical=p.physical(memory,1),sequence=1;
    CHECK(!p.free(memory,&sequence) && !sequence && !p.leaf(300) && p.free(memory)==kIOReturnBadArgument);
    CHECK(p.leaf(101)==physical && gpu->budget.inUse()==rest+two+4*Page && p.client.liveObjects()==4);
    uint64_t next=0;
    CHECK(!p.alloc(4,0,&next) && !p.map(next,300) && !p.free(next));
    CHECK(p.bind(sparse,memory,{{0,0,1,0}})==kIOReturnBadArgument && !p.bind(sparse,0,{{0,0,8,0}}) && p.client.liveObjects()==4);
    CHECK(!p.free(other) && p.client.liveObjects()==2 && gpu->budget.inUse()==rest+two/2 && !p.free(sparse) && gpu->budget.inUse()==rest);
    /* The sparse object first. */
    start();
    CHECK(!p.free(sparse) && !p.free(other) && p.client.memoryOf(memory)->deviceReferences()==1 && !p.free(memory) && gpu->budget.inUse()==rest);
    /* With a job in the CP: both retire in the order they were freed, the memory's address before the sparse object's. */
    start();
    p.work(memory,300,{100,101,202,300});
    CHECK(!p.free(memory,&sequence) && sequence && !p.free(sparse,&sequence) && !p.free(other,&sequence) && sequence==3);
    CHECK(p.client.liveObjects()==4 && p.leaf(300));
    gpu->complete(1);p.client.reclaimRetired();
    CHECK(p.client.liveObjects()==1 && gpu->budget.inUse()==rest && !p.leaf(300) && !p.leaf(100));
    audit();
    /* At the end of the connection, in either order of the slots. */
    start();
    CHECK(!p.free(memory));
    start(1000);
    CHECK(!p.client.releaseAll(&ringClock,1000) && !gpu->budget.inUse());
    audit();
}

void inFlight()
{
    Process p(3),other(4);
    uint64_t sparse=0,backing=0,ib=0,replacement=0;
    CHECK(!p.alloc(1,NativeAdrenoBoAllocSparse,&sparse) && !p.map(sparse,100));
    CHECK(!p.alloc(1,0,&ib) && !p.map(ib,0) && !p.alloc(1,0,&replacement));
    CHECK(!p.alloc(1,0,&backing) && !p.bind(sparse,backing,{{0,0,1,0}}));
    uint64_t otherIb=0;
    other.client.setRenderServer(true);
    CHECK(!other.alloc(1,0,&otherIb) && !other.map(otherIb,0));
    const auto old=p.leaf(100);
    CHECK(!p.free(backing));
    const auto budget=gpu->budget.inUse();
    const auto mapping=gpu->vm.handleAt(p.window.start+100*Page);
    const auto busy=[&] {
        CHECK(p.bind(sparse,0,{{0,0,1,0}})==kIOReturnBusy);
        CHECK(p.bind(sparse,replacement,{{0,0,1,0}})==kIOReturnBusy);
        CHECK(p.leaf(100)==old && p.client.liveObjects()==4 && gpu->budget.inUse()==budget);
        CHECK(!p.client.memoryOf(replacement)->deviceReferences());
    };
    CHECK(!gpu->vm.holdJob(mapping));
    busy();
    CHECK(!gpu->vm.retireJobAfterCompletion(mapping));
    p.client.submitBegin();
    busy();
    p.client.submitEnd();
    /* No output buffer: Busy leaves the handle usable. Let a second
     * indirect job land before the first retires, then retry the free. */
    const NativeAdrenoAbiBoFree request{sparse};
    const auto retry=[&] {
        CHECK(p.client.dispatch(NativeAdrenoMethodBoFree,&request,sizeof request,nullptr,0,&ringClock)==kIOReturnBusy);
        CHECK(p.client.mapped(sparse) && p.leaf(100)==old && gpu->budget.inUse()==budget);
    };
    p.work(ib,0,{100});
    retry();
    p.work(ib,0,{100});
    gpu->complete(1);
    retry();
    /* The job holds only the IB. */
    busy();
    gpu->complete(1);
    /* Both rings read the owner's page. Only the IB of each connection
     * is submitted. Once the owner's fence passes, the peer still holds
     * the old translation in the shared TLB. */
    const auto own=p.work(ib,0,{100}),peer=other.work(otherIb,0,{100},&p);
    unsigned a=0,b=0;uint32_t number=0;
    CHECK(gpu->submit.line().on(own,&a,&number) && gpu->submit.line().on(peer,&b,&number) && a!=b);
    gpu->complete(1);
    busy();
    retry();
    CHECK(gpu->submit.outstanding()==1 && gpu->tlb.count(p.window.start+100*Page));
    gpu->complete(1);

    /* Try admission from the other connection inside the real TLBSYNC. */
    struct Attempt {Process &peer;uint64_t ib;unsigned tries;} attempt{other,otherIb,0};
    gpu->model.on_read_cookie=&attempt;
    gpu->model.on_read32=[](void *cookie,size_t offset) {
        if(offset!=A830SmmuModel::cb(0)+0x7f4)return;
        auto &attempt=*static_cast<Attempt *>(cookie);
        NativeAdrenoSubmitCommands job{};
        job.buffer_count=1;job.buffers[0]={attempt.ib,attempt.peer.window.start,1024};
        NativeAdrenoAbiSubmitReply reply{};
        CHECK(attempt.peer.client.submit(&job,&reply,&ringClock)==NativeAdrenoSubmitRetry && !reply.fence);
        ++attempt.tries;
    };
    CHECK(!p.bind(sparse,replacement,{{0,0,1,0}}) && p.leaf(100)==p.physical(replacement,0));
    CHECK(attempt.tries && p.client.liveObjects()==3 && gpu->budget.inUse()==budget-Page);
    attempt.tries=0;
    other.work(otherIb,0,{100},&p);
    uint64_t sequence=0;
    CHECK(!p.free(sparse,&sequence) && sequence && !p.client.mapped(sparse));
    p.client.reclaimRetired();
    CHECK(p.client.retiring()==1 && p.leaf(100)==p.physical(replacement,0) && !attempt.tries);
    gpu->complete(1);
    p.client.reclaimRetired();
    CHECK(attempt.tries && !p.client.retiring() && !p.leaf(100));
    gpu->model.on_read32=nullptr;gpu->model.on_read_cookie=nullptr;
    CHECK(!other.client.releaseAll(&ringClock,1000) && !p.client.releaseAll(&ringClock,1000) && !gpu->budget.inUse());
    audit();
}

/* A recursive drain can finish on the host stack but overflow a kernel stack.
 * Observe the range of real frame addresses even with ASan's fake stack. */
void bulkUnbind()
{
    constexpr uint32_t count=1024;
    Process p(3);
    uint64_t sparse=0;
    CHECK(!p.alloc(count,NativeAdrenoBoAllocSparse,&sparse) && !p.map(sparse,100));
    const auto baseline=gpu->budget.inUse();
    for(uint32_t i=0;i<count;++i) {
        uint64_t memory=0;
        CHECK(!p.alloc(1,0,&memory) && !p.bind(sparse,memory,{{i,0,1,0}}) && !p.free(memory));
    }
    CHECK(p.client.liveObjects()==count+1 && gpu->budget.inUse()==baseline+count*Page);
    static uintptr_t low,high;
    low=UINTPTR_MAX;high=0;
    fixture.release_hook=[] {
        const auto frame=reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
        low=std::min(low,frame);high=std::max(high,frame);
    };
    const unsigned released=fixture.released;
    CHECK(!p.bind(sparse,0,{{0,0,count,0}}));
    fixture.release_hook=nullptr;
    CHECK(fixture.released-released==count && low<=high && high-low<=2048);
    CHECK(p.client.liveObjects()==1 && gpu->budget.inUse()==baseline);
    for(uint32_t i=0;i<count;++i)CHECK(p.leaf(100+i)==zeros);
    CHECK(!p.client.releaseAll(&ringClock,1000) && !gpu->budget.inUse());
    audit();
}

/* Random steps against a model of what every page of the sparse objects holds. */
void random(unsigned steps)
{
    struct Memory {uint64_t handle,at;std::vector<uint64_t> physical;};
    struct Sparse {uint64_t handle,at;std::vector<uint64_t> holds;};
    std::mt19937 dice(20261228);
    const auto below=[&](size_t n) {return size_t(dice()%n);};
    Process p(5);
    std::vector<Memory> memories;
    std::vector<Sparse> objects;
    uint64_t ib=0,place=16,binds=0,refused=0,jobs=0;
    CHECK(!p.alloc(1,0,&ib) && !p.map(ib,0));
    for(unsigned step=0;step<steps;++step) {
        switch(below(12)) {
        case 0:
            if(objects.size()<6) {
                Sparse o{0,place,std::vector<uint64_t>(1+below(700),zeros)};
                CHECK(!p.alloc(o.holds.size(),NativeAdrenoBoAllocSparse,&o.handle) && !p.map(o.handle,o.at));
                place+=o.holds.size()+below(600);objects.push_back(o);
            }
            break;
        case 1:
            if(memories.size()<8) {
                Memory m{0,0,{}};
                const size_t pages=1+below(300);
                CHECK(!p.alloc(pages,0,&m.handle));
                if(below(2)) {CHECK(!p.map(m.handle,place));m.at=place;place+=pages;}
                for(size_t i=0;i<pages;++i)m.physical.push_back(p.physical(m.handle,i));
                memories.push_back(m);
            }
            break;
        case 2:
            if(!objects.empty() && !below(4)) {
                const size_t i=below(objects.size());
                CHECK(!p.free(objects[i].handle));objects.erase(objects.begin()+long(i));
            }
            break;
        case 3:
            if(!memories.empty() && !below(4)) {
                const size_t i=below(memories.size());
                CHECK(!p.free(memories[i].handle));memories.erase(memories.begin()+long(i));
            }
            break;
        case 4: gpu->complete(gpu->jobs.size());gpu->sleep();break;
        case 5: if(phase==Phase::Awake) {gpu->complete(gpu->jobs.size());phase=Phase::Reset;} break;
        case 6: if(phase==Phase::Reset)phase=Phase::Awake; break;
        case 7: {
            std::vector<uint64_t> reads;
            for(const auto &o:objects)for(unsigned i=0;i<20;++i)reads.push_back(o.at+below(o.holds.size()));
            p.work(ib,0,reads);++jobs;
            break;
        }
        default:
            if(objects.empty())break;
            Sparse &o=objects[below(objects.size())];
            const Memory *m=memories.empty() || !below(3)?nullptr:&memories[below(memories.size())];
            std::vector<NativeAdrenoAbiBindRange> ranges;
            for(size_t page=below(o.holds.size()),n=1+below(5);n && page<o.holds.size();--n) {
                const size_t from=m?below(m->physical.size()):0,room=std::min(o.holds.size()-page,m?m->physical.size()-from:o.holds.size());
                const uint32_t pages=uint32_t(1+below(room));
                ranges.push_back({uint32_t(page),uint32_t(from),pages,0});page+=pages+below(20);
            }
            IOReturn status=p.bind(o.handle,m?m->handle:0,ranges);
            if(phase==Phase::Reset) {CHECK(status==kIOReturnBusy);++refused;break;}
            if(!gpu->jobs.empty()) {
                CHECK(status==kIOReturnBusy);
                gpu->complete(gpu->jobs.size());
                status=p.bind(o.handle,m?m->handle:0,ranges);
            }
            CHECK(!status);++binds;
            for(const auto &r:ranges)for(uint32_t i=0;i<r.pages;++i)o.holds[r.page+i]=m?m->physical[r.memory_page+i]:zeros;
        }
        if(phase==Phase::Reset && below(2))phase=Phase::Awake;
        for(const auto &o:objects)for(unsigned i=0;i<4;++i) {const size_t page=below(o.holds.size());CHECK(p.leaf(o.at+page)==o.holds[page]);}
        if(step%64==0)audit();
    }
    phase=Phase::Awake;gpu->model.powered=true;gpu->cp.asleep=false;
    for(const auto &o:objects)for(size_t page=0;page<o.holds.size();++page)CHECK(p.leaf(o.at+page)==o.holds[page]);
    audit();
    gpu->complete(gpu->jobs.size());
    CHECK(!p.client.releaseAll(&ringClock,1000) && !gpu->budget.inUse());
    std::printf("random: %llu bindings, %llu while a reset had the SMMU, %llu jobs, %u translations\n",(unsigned long long)binds,
        (unsigned long long)refused,(unsigned long long)jobs,gpu->lookups);
    CHECK(binds>steps/4 && refused && jobs>steps/20);
}
}
int main()
{
    fixture.mode=ScatterUnlessContiguous;
    boot();
    gpu->budget.init(UINT64_C(8)<<30);
    answers();binding(false);binding(true);lifetimes();inFlight();bulkUnbind();random(4000);
    CHECK(!gpu->vm.objectCount());
    std::puts("PASS: sparse objects: capability and refusals, bind/rebind/unbind awake, asleep and in a reset, memory kept by its last page, "
        "4000 random steps against a model");
}
#endif
