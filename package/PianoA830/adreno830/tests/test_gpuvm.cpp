/* SPDX-License-Identifier: MIT */
/* GPU memory under many windows: the real user-client core, submit object, ring, paged VM, surface side and memory budget, over the
 * SMMU model, a model of the TLB it invalidates, a CP that completes when told to and a model of IOSurface's device caches.
 *  - a sleeping GPU: a buffer is freed and its address given to another without one SMMU access; the first job after the wake sees the
 *    new pages. While a reset owns the SMMU a free is refused and changes nothing;
 *  - the budget: 75 % of the memory, a part of it kept for the render server; an IOSurface counted once for the app and the render
 *    server; parked memory not counted; a refusal that costs nothing, and room again after a reclaim;
 *  - churn: apps and the render server make, share, use and free synthetic surfaces and buffers at reused addresses in random order,
 *    while the GPU sleeps and wakes, the fence sequence wraps, apps die with jobs in the CP and memory runs out. After every step the
 *    budget is what an independent count says; at every job no TLB entry differs from the tables; at the end nothing is left.
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoSmmuContext.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp A830Rings.cpp NativeAdrenoSubmit.cpp NativeAdrenoUserClient.cpp NativeAdrenoTimer.cpp Adreno830Status.cpp tests/A830HostSched.cpp */
#include "XnuMemoryFixture.h"
#include "../A830Emergency.h"
#include "../Adreno830Status.h"
#include "A830SmmuModel.h"
#include "JobsDone.h"
#include "NativeAdrenoPlaces.h"
#include "NativeAdrenoSmmuContext.h"
#include "NativeAdrenoUserClient.h"
#include "../../../include/PianoDisplayProducer.h"
#include <algorithm>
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
struct IOLock {std::mutex mutex;};
static IOLock *IOLockAlloc() {return new IOLock;}
static void IOLockLock(IOLock *lock) {lock->mutex.lock();}
static void IOLockUnlock(IOLock *lock) {lock->mutex.unlock();}
static void IOLog(const char *,...) {}
#include "../NativeAdrenoSurfaceSync.cpp"
#include "HostIOSurface.h"
#undef CHECK   /* A830FakeCp.h's */
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)

#ifndef ADRENO830_MACOS
int main() {std::puts("PASS: GPU memory under many windows is a macOS build's");}
#else
namespace {
constexpr unsigned InputBits=48;
constexpr uint64_t Page=4096,Pages=UINT64_C(0x0000fffffffff000);
using Budget=NativeAdrenoGpuBudget;
enum class Phase {Awake,Asleep,Reset} phase;

/* What the board gives the VM, the ring and the submit object. One for the process: the surface side keeps its lock and root. */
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
uint64_t clockUs;
const NativeAdrenoRingClock ringClock{nullptr,[](void *) {return clockUs;},[](void *) {clockUs+=1000;return 0;}};
HostRegistryEntry accelerator{0x100000a11};

void boot()
{
    static const ArmSmmu4KStream routes[2]={{0,0},{3,1}};
    Gpu &g=*(gpu=new Gpu);
    adreno830_ext_inflight=5;   /* as the board boots */
    g.model.boot(91);
    g.programmer={nullptr,&g.model.io,0x4C017E18,0x40000015,0x5511,
        [](void *,unsigned,const ArmSmmu4KStream *) -> IOReturn {return kIOReturnUnsupported;},
        [](void *,unsigned,const ArmSmmu4KContextImage *,uint64_t,NativeAdrenoSmmuProgramReport *) -> IOReturn {return kIOReturnUnsupported;},
        [](void *,unsigned,const ArmSmmu4KStream *) -> IOReturn {return kIOReturnUnsupported;},
        [](void *,unsigned,const ArmSmmu4KStream *,size_t) -> IOReturn {return kIOReturnSuccess;},
        [](void *,unsigned,const ArmSmmu4KStream *,size_t) -> IOReturn {return kIOReturnSuccess;},
        [](void *,unsigned) -> IOReturn {return kIOReturnUnsupported;}};
    NativeAdrenoVmPagedConfig config;
    config.input_bits=InputBits;config.output_bits=36;config.aperture=UINT64_C(1)<<InputBits;
    uint64_t root=0;
    CHECK(!g.vm.preparePaged(config,&root));
    CHECK(!g.smmu.preparePaged(root,config.aperture,NativeAdrenoSmmuContext::MaxLeaves,0,1,4000,36,InputBits));
    const NativeAdrenoSmmuBinding binding{&g.programmer,g.smmu.configHandle(),0,A830SmmuModel::cb(0),routes,2};
    CHECK(!g.vm.attachPaged(binding,262144));
    g.vm.setFenceSource(&g.submit.line());
    CHECK(!g.submit.attachReplayStore(g.packets.data(),g.packets.size()) && !g.submit.attach(&g.vm,&g.cp.rings));
    g.vm.setPower({[] {return phase==Phase::Awake;},[] {},[] {return phase==Phase::Asleep;}});
    static NativeAdrenoSurfaceWaiter waiter{};
    CHECK(!NativeAdrenoSurfaceSyncStart(&accelerator,[]() -> IOSurfaceRoot * {return hostSurfaces.asRoot();},&waiter));
}

/* A process with a connection, as mount makes it, and what the test knows of its buffers. */
struct Process {
    struct Bo {uint64_t handle,iova;uint32_t surface;unsigned pages;bool parked;};
    NativeAdrenoUserClient client;
    unsigned place;
    bool server;
    NativeAdrenoClientWindow window;
    std::vector<Bo> bos;
    std::vector<bool> taken=std::vector<bool>(64);   /* addresses, 4 pages apart: few, so that they are used again at once */
    uint64_t next=1;

    explicit Process(unsigned at):place(at),server(!at),window(gpu->places.window(at))
    {
        CHECK(!client.open(NativeAdrenoAbiVersion,&gpu->vm,&gpu->submit,InputBits,36));
        CHECK(!client.setScope(place*NativeAdrenoAbiMaxQueues,window.start,window.bytes));
        client.setRenderServer(server);client.setSurfaceOps(&native_adreno_surface_ops);
        client.setGpuBudget(&gpu->budget,server);
    }
    const void *task() const {return reinterpret_cast<const void *>(uintptr_t(0x700+place));}
    size_t slot() const {for(size_t i=0;i<taken.size();++i)if(!taken[i])return i;return taken.size();}
    IOReturn make(unsigned pages,uint32_t surface)
    {
        const size_t at=slot();
        if(at==taken.size())return kIOReturnBusy;
        NativeAdrenoAbiBoAllocReply made{};
        IOReturn status;
        if(surface) {
            const NativeAdrenoAbiBoImport request{0x10000000+next++*0x100000,pages*Page,surface};
            status=client.importBo(&request,const_cast<void *>(task()),&made);
        } else {
            const NativeAdrenoAbiBoAlloc request{pages*Page,12,0};
            status=client.allocBo(&request,&made,&ringClock);
        }
        if(status) {CHECK(!made.handle);return status;}
        const uint64_t iova=window.start+at*4*Page;
        NativeAdrenoAbiBoMap map{made.handle,iova,3,0,2,0};NativeAdrenoAbiBoMapReply mapped{};
        CHECK(!client.mapBo(&map,&mapped));
        for(auto &bo:bos)bo.parked=false;   /* a map takes the connection's parked memory back */
        taken[at]=true;bos.push_back({made.handle,iova,surface,pages,false});
        return kIOReturnSuccess;
    }
    IOReturn drop(size_t index)
    {
        const Bo bo=bos[index];
        const NativeAdrenoAbiBoFree request{bo.handle};
        const IOReturn status=client.freeBo(&request);
        if(status)return status;
        CHECK(!gpu->vm.pagedLeaf(bo.iova));
        taken[size_t((bo.iova-window.start)/(4*Page))]=false;bos.erase(bos.begin()+long(index));
        return status;
    }
    /* A job over all of its buffers; the shell wakes the GPU first. */
    IOReturn work(uint32_t *fence=nullptr)
    {
        if(bos.empty())return kIOReturnSuccess;
        gpu->wake();
        NativeAdrenoSubmitCommands request{};
        request.buffer_count=1;request.buffers[0]={bos[0].handle,bos[0].iova,1024};
        NativeAdrenoAbiSubmitReply reply{};
        const IOReturn status=client.submit(&request,&reply,&ringClock);
        if(status) {   /* no slot: the buffers it had taken back by then stay so */
            for(auto &bo:bos)bo.parked=client.memoryOf(bo.handle)->parked();
            return status;
        }
        gpu->jobs.push_back(uint32_t(reply.fence));
        std::vector<uint64_t> all;
        for(auto &bo:bos) {bo.parked=false;for(unsigned i=0;i<bo.pages;++i)all.push_back(bo.iova+i*Page);}
        gpu->run(all);
        if(fence)*fence=uint32_t(reply.fence);
        return status;
    }
    void park() {client.reclaim(false);for(auto &bo:bos)bo.parked=true;}
};

/* What the budget must hold: every buffer once, every surface once, nothing parked. */
template<class All> uint64_t counted(const All &processes)
{
    uint64_t pages=0;
    std::map<uint32_t,unsigned> surfaces;
    for(const auto &p:processes)if(p)for(const auto &bo:p->bos)if(!bo.parked) {
        if(bo.surface)surfaces[bo.surface]=bo.pages;else pages+=bo.pages;
    }
    for(const auto &s:surfaces)pages+=s.second;
    return pages*Page;
}

void sleeping()
{
    Gpu &g=*gpu;
    g.budget.init(UINT64_C(16)<<30);
    Process app(1);
    CHECK(!app.make(2,0) && !app.make(4,0));
    const uint64_t iova=app.bos[0].iova,old=g.vm.pagedLeaf(iova);
    CHECK(!app.work());
    g.complete(g.jobs.size());
    CHECK(g.tlb.count(iova));
    NativeAdrenoVmPagedStats before,after;
    g.vm.pagedStats(&before);
    const unsigned writes=g.model.writes;
    g.sleep();
    CHECK(phase==Phase::Asleep && !app.drop(0) && !app.make(2,0) && app.bos[1].iova==iova);
    CHECK(g.model.writes==writes);
    CHECK((g.vm.pagedLeaf(iova)&Pages)!=(old&Pages) && g.tlb.at(iova)==old);   /* the TLB still has the freed page */
    CHECK(!app.work());                                                        /* and run() finds it gone */
    g.vm.pagedStats(&after);
    CHECK(after.deferred==before.deferred+1 && after.settles==before.settles+1);
    CHECK(!app.work());   /* once is enough */
    g.vm.pagedStats(&after);
    CHECK(after.settles==before.settles+1);
    g.complete(g.jobs.size());
    /* a reset: the SMMU is not ours, the GPU may still walk the tables */
    phase=Phase::Reset;
    const unsigned held=g.model.writes;
    CHECK(app.drop(0)==kIOReturnBusy && g.vm.pagedLeaf(app.bos[0].iova) && g.model.writes==held);
    g.wake();
    CHECK(!app.drop(0) && !app.drop(0) && !app.client.releaseAll(&ringClock,0));
    CHECK(!g.budget.inUse() && !g.vm.objectCount() && !g.vm.auditTables());
}

/* W-393: the limit an administrator sets (machdep.piano_gpu_memory_limit_mib). */
void limits()
{
    constexpr uint64_t MiB=Budget::MiB,tablet=UINT64_C(23598)<<20;
    Budget b{};
    CHECK(!b.set(8192*MiB) && !b.most());                                       /* nothing before init */
    b.init(tablet);
    CHECK(b.managedBytes()==tablet && b.most()==19456*MiB && Budget::lowest()==4096*MiB && Budget::highest(tablet)==21550*MiB);
    CHECK(!b.set(4095*MiB) && !b.set(21551*MiB) && !b.set(8192*MiB+4096) && !b.set(0) && !b.set(UINT64_MAX) && b.most()==19456*MiB);
    CHECK(b.set(21550*MiB) && b.most()==21550*MiB && b.set(4096*MiB) && b.most()==4096*MiB);
    /* a limit below what is held takes nothing back and refuses the next charge; the old limit takes it again */
    CHECK(b.set(8192*MiB) && b.charge(6000*MiB,Budget::For::App) && b.set(4096*MiB) && b.inUse()==6000*MiB);
    CHECK(!b.charge(MiB,Budget::For::App) && !b.charge(MiB,Budget::For::Render) && b.refusals()==2);
    CHECK(b.set(8192*MiB) && b.charge(MiB,Budget::For::App));
    b.give(6001*MiB,Budget::For::App);
    CHECK(!b.inUse());
    /* the render server's reserve stays inside a set limit */
    CHECK(b.set(4096*MiB) && !b.charge(4096*MiB-Budget::ReserveBytes+MiB,Budget::For::App) &&
          b.charge(4096*MiB-Budget::ReserveBytes,Budget::For::App) && b.charge(Budget::ReserveBytes,Budget::For::RenderOwn));
    /* the default: three quarters up to 16 GiB, all but 4 GiB above, never a step down as the memory grows */
    uint64_t before=0;
    for(uint64_t mib=1024;mib<=65536;mib+=64) {
        const uint64_t share=Budget::share(mib*MiB);
        CHECK(share>=before && share>=4096*MiB && share%(256*MiB)==0 && (mib<6144 || share<=(mib-2048)*MiB));
        CHECK(mib<=16384?share==(std::max<uint64_t>(std::min(mib*3/4,mib>2048?mib-2048:0)/256*256,4096))*MiB:share==(mib-4096)/256*256*MiB);
        CHECK(Budget::highest(mib*MiB)>=Budget::lowest() && (mib<6144 || (Budget::highest(mib*MiB)==(mib-2048)*MiB && share<=Budget::highest(mib*MiB))));
        before=share;
    }
}

void budget()
{
    Gpu &g=*gpu;
    /* 16 pages past the reserve */
    g.budget.limit=Budget::ReserveBytes+16*Page;
    Process server(0),app(1);
    HostSurface *shared=hostSurfaces.create(7,{app.task(),server.task()});
    CHECK(!app.make(4,7) && g.budget.inUse()==4*Page);
    CHECK(!server.make(4,7) && g.budget.inUse()==4*Page);   /* the same pages */
    CHECK(!app.make(4,0) && !app.make(4,0) && !app.make(4,0) && g.budget.inUse()==16*Page);
    const size_t live=fixture.live.size();
    const unsigned imports=fixture.imports_live;
    CHECK(app.make(1,0)==kIOReturnNoResources && fixture.live.size()==live);
    CHECK(app.client.lastAllocRefusal().why==NativeAdrenoAllocWhyBudget && g.budget.refusals()==1);
    HostSurface *other=hostSurfaces.create(8,{app.task(),server.task()});
    const unsigned caches=hostSurfaces.live_caches;
    CHECK(app.make(1,8)==kIOReturnNoResources && fixture.imports_live==imports && hostSurfaces.live_caches==caches);
    CHECK(app.client.lastAllocRefusal().why==NativeAdrenoAllocWhyBudget && app.client.lastAllocRefusal().d==Budget::ReserveBytes);
    /* the render server has its reserve: a window's import, and its own buffer, which uses it up, so that apps have as much as before */
    CHECK(!server.make(1,8) && g.budget.inUse()==17*Page && !server.drop(1) && g.budget.inUse()==16*Page);
    CHECK(!server.make(2,0) && g.budget.inUse()==18*Page && g.budget.kept()==Budget::ReserveBytes-2*Page);
    CHECK(app.make(1,0)==kIOReturnNoResources && !app.drop(3) && !app.make(4,0) && app.make(1,0)==kIOReturnNoResources);
    /* a reclaim parks the idle app: its memory is room for another, and its next job takes it back whatever is in use then */
    Process next(2);
    CHECK(next.make(4,0)==kIOReturnNoResources);
    app.park();
    CHECK(g.budget.inUse()==6*Page);   /* the surface stays: the render server shows it */
    CHECK(!next.make(4,0) && !app.work() && g.budget.inUse()==22*Page);
    g.complete(g.jobs.size());
    /* the render server's import goes first, then the app's */
    CHECK(!server.drop(0) && g.budget.inUse()==22*Page);
    for(Process *p:{&app,&next,&server})CHECK(!p->client.releaseAll(&ringClock,0));
    CHECK(!g.budget.inUse() && !g.budget.render_own && g.budget.kept()==Budget::ReserveBytes && !g.vm.objectCount());
    shared->asSurface()->release();other->asSurface()->release();
    CHECK(!hostSurfaces.live_caches && !hostSurfaces.live_surfaces);
}

/* Returns the operations done. */
unsigned churn(unsigned steps)
{
    Gpu &g=*gpu;
    constexpr unsigned Apps=6;
    g.budget.limit=Budget::ReserveBytes+160*Page;
    const uint64_t refused=g.budget.refusals();
    const size_t live=fixture.live.size();   /* the boot's own */
    std::mt19937 random(0x1227);
    std::vector<std::unique_ptr<Process>> all(1+Apps),orphans;
    for(unsigned p=0;p<all.size();++p)all[p].reset(new Process(p));
    std::map<uint32_t,HostSurface *> surfaces;
    uint32_t id=100;
    unsigned made=0,freed=0,deaths=0,sleeps=0,wraps=0,reclaims=0,jobs=0,busy=0;
    CHECK(!g.submit.outstanding());
    g.submit.line().seed(UINT32_MAX-steps/16);
    uint32_t last=g.submit.line().lastSubmitted();
    const auto complete=[&](size_t count) {g.complete(count);CHECK(!g.submit.retireCompleted());};
    const auto make=[&](Process &p,unsigned pages,uint32_t surface) {
        IOReturn status=p.make(pages,surface);
        if(status==kIOReturnNoResources) {   /* the shell's reclaim and one more try */
            ++reclaims;
            for(auto &idle:all)if(idle && !idle->server && idle.get()!=&p) {
                const uint64_t before=g.budget.inUse();
                idle->client.reclaim(false);
                /* what the core did is what its buffers say: parked, or untouched while a job may use them */
                for(auto &bo:idle->bos)bo.parked=idle->client.memoryOf(bo.handle)->parked();
                CHECK(g.budget.inUse()<=before);
            }
            status=p.make(pages,surface);
        }
        if(!status)++made;
        CHECK(!status || status==kIOReturnNoResources || status==kIOReturnBusy);
        return status;
    };
    for(unsigned step=0;step<steps;++step) {
        Process &p=*all[random()%all.size()];
        switch(random()%16) {
        case 0:case 1:case 2:(void)make(p,1+random()%4,0);break;
        case 3:case 4:case 5: {   /* a window: the app's import and the render server's */
            if(p.server || surfaces.size()>40)break;
            const uint32_t surface=id++;
            surfaces[surface]=hostSurfaces.create(surface,{p.task(),all[0]->task()});
            const unsigned pages=1+random()%4;
            if(!make(p,pages,surface))(void)make(*all[0],pages,surface);
            break;
        }
        case 6:case 7:case 8:case 9:case 10: {
            if(p.bos.empty())break;
            const IOReturn status=p.drop(random()%p.bos.size());
            CHECK(!status || (status==kIOReturnBusy && !g.jobs.empty()));
            if(status)++busy;else ++freed;
            break;
        }
        case 11:case 12: {
            const IOReturn status=p.work();
            if(status==NativeAdrenoSubmitRetry || status==kIOReturnBusy) {complete(g.jobs.size());break;}
            CHECK(!status);++jobs;
            const uint32_t now=g.submit.line().lastSubmitted();
            if(now<last)++wraps;
            last=now;
            break;
        }
        case 13:complete(g.jobs.empty()?0:1+random()%g.jobs.size());break;
        case 14:complete(g.jobs.size());g.sleep();if(phase==Phase::Asleep)++sleeps;break;
        case 15: {   /* an app dies, perhaps with a job in the CP; its place is free again when its memory is */
            if(p.server || random()%4)break;
            ++deaths;
            const unsigned place=p.place;
            if(!p.bos.empty())(void)p.work();
            if(p.client.releaseAll(&ringClock,0)) {
                /* What still waited for a ring is over at once, what is on one when the GPU has passed it. */
                const bool running=p.client.cancelJobs();
                orphans.push_back(std::move(all[place]));
                CHECK(counted(all)<=g.budget.inUse());
                if(running) {CHECK(orphans.back()->client.releaseAll(&ringClock,0));complete(g.jobs.size());}
                CHECK(!orphans.back()->client.releaseAll(&ringClock,0));
                orphans.clear();
            }
            all[place].reset(new Process(place));
            break;
        }
        }
        /* a surface nobody imports any more goes with its last window */
        for(auto s=surfaces.begin();s!=surfaces.end();) {
            bool used=false;
            for(const auto &q:all)for(const auto &bo:q->bos)used|=bo.surface==s->first;
            if(used) {++s;continue;}
            s->second->asSurface()->release();s=surfaces.erase(s);
        }
        CHECK(g.budget.inUse()==counted(all) && hostSurfaces.live_caches==surfaces.size());
        size_t objects=0;
        for(const auto &q:all)for(const auto &bo:q->bos)objects+=!bo.parked;
        CHECK(g.vm.objectCount()==objects && !g.vm.poisoned());
        if(!(step%512))CHECK(!g.vm.auditTables());
        if(!(step%64) && phase==Phase::Awake)CHECK(!g.vm.trimTables());
    }
    complete(g.jobs.size());
    for(auto &p:all)CHECK(!p->client.releaseAll(&ringClock,0));
    for(auto &s:surfaces)s.second->asSurface()->release();
    NativeAdrenoVmPagedStats stats;
    g.vm.pagedStats(&stats);
    CHECK(!g.budget.inUse() && !g.budget.render_own && !hostSurfaces.live_caches && !hostSurfaces.live_surfaces);
    CHECK(!g.vm.objectCount() && !g.vm.mappedBytes() && !g.vm.auditTables() && fixture.live.size()==live && !fixture.imports_live);
    CHECK(wraps==1 && sleeps>50 && deaths>50 && stats.deferred>50 && stats.settles && g.budget.refusals()>refused);
    CHECK(made>steps/8 && jobs>steps/16);
    std::printf("%u buffers and imports made, %u freed (%u more refused while a job ran), %u jobs over the fence wrap, %u sleeps with %llu "
        "deferred unmaps and %llu invalidations, %u apps died, %u reclaims\n",made,freed,busy,jobs,sleeps,(unsigned long long)stats.deferred,
        (unsigned long long)stats.settles,deaths,reclaims);
    return made+freed;
}
}

int main()
{
    boot();
    sleeping();
    limits();
    budget();
    const unsigned operations=churn(20000);
    CHECK(operations>5000);
    std::printf("PASS: GPU memory under many windows: unmaps of a sleeping GPU settled by its next job, one budget with the render server's "
        "reserve and each surface once, its default and an administrator's limit, %u operations with sleeps, a fence wrap, dying apps and refusals leave nothing\n",operations);
}
#endif
