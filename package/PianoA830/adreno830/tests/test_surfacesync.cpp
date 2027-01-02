/* SPDX-License-Identifier: MIT */
/* A CPU lock of an IOSurface waits for the GPU jobs that write it (NativeAdrenoSurfaceSync.h): the real user client core, submit
 * object, ring, fence and IOSurface side over the SMMU model, a CP driven by hand and a model of IOSurface's device caches.
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoSmmuContext.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp A830Rings.cpp NativeAdrenoSubmit.cpp NativeAdrenoUserClient.cpp NativeAdrenoTimer.cpp A830Fence.cpp A830Irq.cpp Adreno830Status.cpp tests/A830HostSched.cpp */
#include "XnuMemoryFixture.h"
#include "../A830Emergency.h"
#include "A830FakeGpu.h"
#include "A830Fence.h"
#include "A830HostSched.h"
#include "A830SmmuModel.h"
#include "JobsDone.h"
#include "NativeAdrenoSmmuContext.h"
#include "NativeAdrenoUserClient.h"
#include "../../../include/PianoDisplayProducer.h"
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out) {*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *,size_t,NativeAdrenoCacheOperation) {return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t,size_t,NativeAdrenoCacheOperation) {return kIOReturnSuccess;}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *,size_t,bool) {return kIOReturnSuccess;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *,size_t,uint32_t *) {return kIOReturnSuccess;}
static int runningProcess=100;
extern "C" int proc_selfpid(void) {return runningProcess;}
struct IOLock {std::mutex mutex;};
static IOLock *IOLockAlloc() {return new IOLock;}
static void IOLockLock(IOLock *lock) {lock->mutex.lock();}
static void IOLockUnlock(IOLock *lock) {lock->mutex.unlock();}
static void IOLog(const char *,...) {}
#include "../NativeAdrenoSurfaceSync.cpp"
#include "HostIOSurface.h"
/* What the mirror's engine names of IOKit, as this file's surfaces and the fixture's user memory. */
class OSObject {
    HostSurface *surface() {return reinterpret_cast<HostSurface *>(this);}
public:
    void retain() {std::lock_guard<std::mutex> held(surface()->lock);++surface()->references;}
    void release() {surface()->asSurface()->release();}
};
task_t const hostTask=reinterpret_cast<task_t>(0x7c);
struct HostWordsMemory : IOMemoryDescriptor {
    static HostWordsMemory *inTaskWithOptions(task_t,unsigned options,size_t bytes,size_t align)
    {
        return static_cast<HostWordsMemory *>(withAddressRange(uint64_t(std::aligned_alloc(align,bytes)),bytes,options|kIOMemoryMapperNone,hostTask));
    }
    void *getBytesNoCopy() {return reinterpret_cast<void *>(address);}
};
#define IOBufferMemoryDescriptor HostWordsMemory
#include "../A830Mirror.h"
#undef IOBufferMemoryDescriptor

namespace {
/* The GPU thread checks retirement while the producer submits. Counting must not synchronize them. */
std::atomic<unsigned> checks{0};
#define EXPECT(x) do {if(!(x)) {std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}checks.fetch_add(1,std::memory_order_relaxed);} while(0)
constexpr uint64_t page=4096,Aperture=UINT64_C(64)<<30,Window=0x100000000;
const void *const TaskA=reinterpret_cast<void *>(0x7a),*const TaskB=reinterpret_cast<void *>(0x7b);

template<class F> bool eventually(F &&f)
{
    const auto limit=std::chrono::steady_clock::now()+std::chrono::seconds(10);
    while(std::chrono::steady_clock::now()<limit) {if(f())return true;std::this_thread::sleep_for(std::chrono::microseconds(200));}
    return f();
}
void settle() {std::this_thread::sleep_for(std::chrono::milliseconds(30));}

/* The GPU: the rings, whose jobs end when the test says so, and the driver state the publish shell adds (the reset epoch, the recovery
 * gate, the loss). */
struct Gpu {
    A830SmmuModel model;
    FakeCp cp;
    NativeAdrenoVm vm;
    NativeAdrenoSubmit submit;
    A830Fence fence;
    std::vector<uint32_t> packets=std::vector<uint32_t>(NativeAdrenoSubmitReplayStoreWords);
    pianodisplay::Epoch epoch;
    std::atomic<bool> recovering{false},lost{false};
    std::atomic<uint64_t> skew_us{0};   /* moves the waiter's clock ahead (the stall detector) */
    std::atomic<uint64_t> still_us{0};  /* the waiter's clock without the host's own time, which a busy host lets run between two looks */
    std::atomic<uint32_t> moved{0};     /* the command processor got on within a job (A830Fence::progress) */
    NativeAdrenoRingClock clock{nullptr,[](void *) {return uint64_t(0);},[](void *) {return 0;}};
    std::recursive_mutex locks[3];      /* those the publish shell attaches to the submit object */

    /* Every job up to it is over. */
    uint32_t completed() const {return submit.line().lowWater();}
    bool over(uint32_t seq) const {return submit.line().passed(seq);}
    /* The CP wrote the fences of all jobs up to seq after its cache clean, and the interrupt woke the waiters. */
    void complete(uint32_t seq)
    {
        {
            const NativeAdrenoSubmitGuard ring(&submit,NativeAdrenoSubmitLockRing);
            EXPECT(jobsDone(cp,submit,seq));
        }
        fence.signal(a830Now());
    }
    /* The GPU stops and starts again. What had not ended runs again, but for the job it stood in, if that is to blame. */
    void reset() {recovering=true;epoch.beginReset();fence.wakeAll();}
    uint32_t restart(bool blame=false)
    {
        NativeAdrenoSubmitRewind out;
        EXPECT(!submit.halt() && !submit.rewind(blame,&out));
        cp.hang_at=0;
        cp.recover();
        submit.resume();
        return out.culprit_fence;
    }
    void running(uint32_t issued) {epoch.endReset(issued);recovering=false;fence.wakeAll();}
};
Gpu *gpu;

std::atomic<unsigned> stallLines{0},stallReleases{0},sleeps{0};
std::mutex stallLock;
NativeAdrenoSurfaceStalled lastStall{};
uint64_t waiterNow()
{
    const uint64_t still=gpu->still_us.load();
    return (still?still:a830AbsToNs(a830Now())/1000)+gpu->skew_us.load();
}
/* Only pass() moves the waiter's clock while this lives. */
struct StillClock {
    StillClock() {gpu->still_us=a830AbsToNs(a830Now())/1000;}
    ~StillClock() {gpu->still_us=0;}
};
const NativeAdrenoSurfaceWaiter waiter={
    [](uint32_t fence) {
        return NativeAdrenoSurfaceLook(fence,gpu->epoch,[] {return gpu->recovering.load();},[] {return gpu->lost.load();},
            [](uint32_t job,bool *over) {*over=gpu->over(job);return true;});
    },
    [] {return NativeAdrenoSurfaceProgress{gpu->epoch.read(),gpu->completed(),gpu->moved.load()};},
    [](uint32_t fence,NativeAdrenoSurfaceJob seen) {
        ++sleeps;
        if(seen==NativeAdrenoSurfaceJob::running)gpu->fence.pause(fence);
        else a830SleepUs(200);
    },
    waiterNow,
    [](const NativeAdrenoSurfaceStalled &s) {
        ++(s.released?stallReleases:stallLines);
        std::lock_guard<std::mutex> held(stallLock);
        lastStall=s;
    }};
HostRegistryEntry accelerator{0x100000a11};

void boot()
{
    auto *g=gpu=new Gpu;
    static int cookie;
    static const ArmSmmu4KStream routes[2]={{0,0},{3,1}};
    g->model.boot(91);
    uint64_t root=0;
    NativeAdrenoVmPagedConfig paged;
    paged.input_bits=36;paged.output_bits=36;paged.aperture=Aperture;
    EXPECT(!g->vm.preparePaged(paged,&root) && root);
    static ArmSmmu4KConfig pool;
    static ArmSmmu4KResult tables;
    static ArmSmmu4KContextConfig context;
    pool={36,36,root,size_t(Aperture/page)};
    tables={root,0xff44,1,0,4u-(36u-12u+8u)/9u,0};
    context={.lower=&pool,.upper=nullptr,.lower_tables=&tables,.upper_tables=nullptr,
        .id0=0,.id2=0,.asid=1,.coherent_walk=1,.stall_on_fault=0,.continue_after_fault=1};
    static NativeAdrenoSmmuProgrammer programmer;
    programmer={&cookie,&g->model.io,0x4C017E18,0x40000015,0x5511,
        [](void *,unsigned,const ArmSmmu4KStream *) {return kIOReturnSuccess;},
        [](void *,unsigned,const ArmSmmu4KContextImage *,uint64_t,NativeAdrenoSmmuProgramReport *) {return kIOReturnSuccess;},
        [](void *,unsigned,const ArmSmmu4KStream *) {return kIOReturnSuccess;},
        [](void *,unsigned,const ArmSmmu4KStream *,size_t) {return kIOReturnSuccess;},
        [](void *,unsigned,const ArmSmmu4KStream *,size_t) {return kIOReturnSuccess;},
        [](void *,unsigned) {return kIOReturnSuccess;}};
    static NativeAdrenoSmmuBinding binding;
    binding={&programmer,&context,0,A830SmmuModel::cb(0),routes,2};
    EXPECT(!g->vm.attachPaged(binding,1000));
    EXPECT(!g->vm.reserveWindow(0,0x100000) && !g->vm.reserveWindow(0x4000000,0xC00000));
    a830HostClock(nullptr);   /* the waiters' time is the real one, */
    a830HostManualCalls(false);   /* and the events' thread call runs by itself */
    g->vm.setFenceSource(&g->submit.line());
    const NativeAdrenoSubmitLocks locks={g,
        [](void *c,NativeAdrenoSubmitLock which) {static_cast<Gpu *>(c)->locks[which].lock();},
        [](void *c,NativeAdrenoSubmitLock which) {static_cast<Gpu *>(c)->locks[which].unlock();}};
    EXPECT(!g->submit.attachReplayStore(g->packets.data(),g->packets.size()) && !g->submit.attachLocks(&locks));
    EXPECT(!g->submit.attach(&g->vm,&g->cp.rings));
    A830FenceConfig config{};
    config.memptrs=g->cp.memptrs(A830Rings::Desktop);config.line=&g->submit.line();config.watchdog_period_ms=3600000;
    EXPECT(g->fence.start(config)==kIOReturnSuccess);
    EXPECT(!NativeAdrenoSurfaceSyncStart(&accelerator,[]() -> IOSurfaceRoot * {return hostSurfaces.asRoot();},&waiter));
}

/* A process with a GPU connection. */
struct Process {
    const void *task;
    uint64_t base;
    NativeAdrenoUserClient client;
    uint64_t ib=0,next=1;

    Process(const void *who,unsigned slot,const NativeAdrenoSurfaceOps *ops=&native_adreno_surface_ops)
        : task(who),base(Window+slot*0x10000000ull)
    {
        EXPECT(!client.open(NativeAdrenoAbiVersion,&gpu->vm,&gpu->submit,36,36,NativeAdrenoClientMinObjects));
        EXPECT(!client.setScope(slot*NativeAdrenoAbiMaxQueues,base,0x10000000));
        client.setSurfaceOps(ops);
        NativeAdrenoAbiBoAlloc request{page,12,0};
        NativeAdrenoAbiBoAllocReply reply{};
        EXPECT(!client.allocBo(&request,&reply,&gpu->clock));
        ib=reply.handle;
        map(ib,base,3);
    }
    void map(uint64_t handle,uint64_t iova,uint32_t permissions)
    {
        NativeAdrenoAbiBoMap request{handle,iova,permissions,0,2,0};
        NativeAdrenoAbiBoMapReply reply{};
        EXPECT(!client.mapBo(&request,&reply));
    }
    IOReturn import(uint64_t surface,uint64_t *handle)
    {
        const NativeAdrenoAbiBoImport request{0x10000000+next*0x10000,2*page,surface};
        NativeAdrenoAbiBoAllocReply reply{};
        const IOReturn status=client.importBo(&request,const_cast<void *>(task),&reply);
        *handle=reply.handle;
        return status;
    }
    uint64_t surface(uint32_t id,uint32_t permissions=3)
    {
        uint64_t handle=0;
        EXPECT(!import(id,&handle) && handle);
        map(handle,base+0x10000*next++,permissions);
        return handle;
    }
    struct Use {uint64_t handle;bool write;};
    /* manifest: complete, incomplete, or absent (the pin table alone names the surfaces). */
    enum Manifest {Complete,Incomplete,Absent};
    IOReturn trySubmit(std::initializer_list<Use> uses,Manifest manifest,uint32_t *fence)
    {
        NativeAdrenoSubmitCommands commands{};
        commands.buffer_count=1;
        commands.buffers[0]={ib,base,16};
        uint64_t pins[16];
        uint32_t pin_count=0;
        for(const auto &use:uses) {
            pins[pin_count++]=use.handle;
            if(manifest==Absent)continue;
            commands.accesses[commands.access_count++]={use.handle,0,2u|uint32_t(use.write?NativeAdrenoAccessFlagWrite:NativeAdrenoAccessFlagRead),0};
        }
        if(manifest!=Absent)commands.manifest_flags=NativeAdrenoManifestFlagHasManifest|
            (manifest==Complete?uint32_t(NativeAdrenoManifestFlagComplete):0u);
        uint8_t wire[NativeAdrenoAbiSubmitJobHeaderBytes+sizeof(NativeAdrenoAbiSubmitBuffer)+16*sizeof(NativeAdrenoAbiSubmitAccess)+sizeof pins];
        const size_t bytes=size_t(NativeAdrenoEncodeSubmitJob(commands,pins,pin_count,0,wire,sizeof wire));
        NativeAdrenoPinTable table;
        IOReturn status=table.prepare(wire,bytes,gpu->submit,client.capacity());
        NativeAdrenoAbiSubmitReply reply{};
        if(!status)status=client.dispatch(NativeAdrenoMethodSubmitJob,wire,bytes,&reply,sizeof reply,&gpu->clock,&table);
        *fence=uint32_t(reply.fence);
        return status;
    }
    uint32_t submit(std::initializer_list<Use> uses,Manifest manifest=Complete)
    {
        uint32_t fence=0;
        const IOReturn status=trySubmit(uses,manifest,&fence);
        if(status)std::fprintf(stderr,"Submit: %#x\n",unsigned(status));
        EXPECT(!status && fence);
        return fence;
    }
    void reap(uint32_t fence)
    {
        const NativeAdrenoAbiWaitFence wait{fence,0};
        EXPECT(!client.waitFence(&wait,&gpu->clock));
    }
    IOReturn free(uint64_t handle)
    {
        const NativeAdrenoAbiBoFree request{handle};
        return client.freeBo(&request);
    }
    void exit() {EXPECT(!client.releaseAll(&gpu->clock,0));}
};

constexpr uint64_t mirrorBase=UINT64_C(16)<<30;
}
/* NativeAdrenoOwnClient.h over the same core: a connection that is the render server's for the rings and waits by itself. */
struct NativeAdrenoOwnClient {
    NativeAdrenoUserClient core;
    std::mutex lock;
    std::atomic<bool> closed{false};
};
IOReturn native_adreno_own_open(IOService *,task_t,NativeAdrenoOwnClient **out)
{
    auto *c=*out=new NativeAdrenoOwnClient;
    EXPECT(!c->core.open(NativeAdrenoAbiVersion,&gpu->vm,&gpu->submit,36,36,NativeAdrenoClientMinObjects));
    c->core.setRenderServer(true);
    EXPECT(!c->core.setScope(2*NativeAdrenoAbiMaxQueues,mirrorBase,UINT64_C(8)<<30));
    c->core.setSurfaceOps(&native_adreno_surface_ops);
    static NativeAdrenoAbiDeviceInfo info;
    info.chip_id=0x44050001;info.va_size=UINT64_C(1)<<36;
    EXPECT(!c->core.attachDeviceInfo(&info));
    return kIOReturnSuccess;
}
IOReturn native_adreno_own_call(NativeAdrenoOwnClient *c,uint32_t method,const void *input,size_t bytes,void *output,size_t output_bytes)
{
    if(method!=NativeAdrenoMethodWaitFence) {
        std::lock_guard<std::mutex> held(c->lock);
        if(c->closed)return kIOReturnNotReady;
        NativeAdrenoPinTable table;
        const bool job=method==NativeAdrenoMethodSubmitJob;
        if(job)if(const IOReturn status=table.prepare(input,bytes,gpu->submit,c->core.capacity()))return status;
        return c->core.dispatch(method,input,bytes,output,output_bytes,&gpu->clock,job?&table:nullptr);
    }
    NativeAdrenoAbiWaitFence wait=*static_cast<const NativeAdrenoAbiWaitFence *>(input);
    wait.timeout_ns=0;
    for(;;) {
        {
            std::lock_guard<std::mutex> held(c->lock);
            if(c->closed)return kIOReturnNotReady;
            const IOReturn status=c->core.waitFence(&wait,&gpu->clock);
            if(status!=kIOReturnTimeout)return status;
        }
        a830SleepUs(200);
    }
}
IOReturn native_adreno_own_import(NativeAdrenoOwnClient *c,IOMemoryDescriptor *memory,const NativeAdrenoAbiBoImport *request,
    NativeAdrenoAbiBoAllocReply *reply)
{
    std::lock_guard<std::mutex> held(c->lock);
    if(c->closed)return kIOReturnNotReady;
    return c->core.importBo(request,const_cast<void *>(TaskA),reply,memory);
}
void native_adreno_own_close(NativeAdrenoOwnClient *c) {c->closed=true;}
/* The publish shell keeps the core until its last job is over. */
void native_adreno_own_release(NativeAdrenoOwnClient *c)
{
    gpu->complete(gpu->submit.line().lastSubmitted());
    EXPECT(!c->core.releaseAll(&gpu->clock,0));
    delete c;
}
namespace {

/* A thread that locks a surface; done() once it holds the lock. */
struct Locker {
    std::atomic<bool> finished{false};
    std::thread thread;
    Locker(HostSurface *surface,bool reader=true) : thread([this,surface,reader] {surface->cpuLock(reader);finished=true;}) {}
    ~Locker() {thread.join();}
    bool done() const {return finished;}
    bool returns() {return eventually([this] {return done();});}
    bool waits() {settle();return !done();}
};
bool returnsAtOnce(HostSurface *surface,bool reader=true) {Locker locker(surface,reader);return locker.returns();}

NativeAdrenoSurfaceSyncStats stats()
{
    NativeAdrenoSurfaceSyncStats s;
    native_adreno_surface_sync_stats(&s);
    return s;
}

void fenceRules()
{
    using F=NativeAdrenoSurfaceFences;
    uint32_t v=0;
    F::raise(&v,5);EXPECT(v==5);
    F::raise(&v,4);EXPECT(v==5);                      /* issued first, noted second */
    F::raise(&v,9);EXPECT(v==9);
    v=0xfffffffe;F::raise(&v,3);EXPECT(v==3);         /* the sequence wrapped */
    v=3;F::raise(&v,0xfffffffe);EXPECT(v==3);
    v=10;F::raise(&v,10+0x90000000u);EXPECT(v==10+0x90000000u);   /* unused for more than half the range */
    using J=NativeAdrenoSurfaceJob;
    /* A reset that starts, runs or passes around the look at the job: it says nothing. */
    struct Epoch {
        uint32_t values[2];
        mutable unsigned reads=0;
        uint32_t read() const {return values[reads++];}
    };
    const auto look=[](uint32_t before,uint32_t after) {
        return NativeAdrenoSurfaceLook(7,Epoch{{before,after}},[] {return false;},[] {return false;},
            [](uint32_t,bool *over) {*over=true;return true;});
    };
    EXPECT(NativeAdrenoSurfaceLook(7,Epoch{{4,4}},[] {return false;},[] {return false;},[](uint32_t,bool *) {return true;})==J::running);
    EXPECT(look(4,4)==J::done && look(4,5)==J::resetting && look(5,5)==J::resetting && look(4,6)==J::resetting);
    EXPECT(NativeAdrenoSurfaceWait(waiter,1,0,0).us==0);
}

/* Another process' read lock returns when the last writer retired: not at the first one, not for a signal, not before. */
void lastWriter()
{
    auto *surface=hostSurfaces.create(10,{TaskA});
    EXPECT(returnsAtOnce(surface) && returnsAtOnce(surface,false));   /* no cache yet */
    EXPECT(!surface->registry_id);
    Process a(TaskA,0);
    const uint64_t bo=a.surface(10);
    EXPECT(hostSurfaces.live_caches==1 && !surface->current && returnsAtOnce(surface));
    const uint32_t first=a.submit({{bo,true}}),last=a.submit({{bo,true}});
    EXPECT(surface->registry_id==accelerator.id);
    EXPECT(surface->current && surface->seed==2 && surface->volatileKeepsPixels());   /* the seed moved for each job */
    {
        Locker reader(surface);
        EXPECT(reader.waits());
        gpu->complete(first);
        EXPECT(reader.waits());
        a830HostAbort(reader.thread.get_id());
        EXPECT(reader.waits());
        gpu->complete(last);
        EXPECT(reader.returns());
    }
    EXPECT(!surface->current && returnsAtOnce(surface) && returnsAtOnce(surface,false));
    /* The next frame arms it again. */
    const uint32_t next=a.submit({{bo,true}});
    EXPECT(surface->current && surface->seed==3);
    {
        Locker one(surface),two(surface),three(surface,false);
        EXPECT(one.waits() && !two.done() && !three.done());
        gpu->complete(next);
        EXPECT(one.returns() && two.returns() && three.returns());
    }
    a.reap(next);
    EXPECT(hostSurfaces.surfaces[10]->caches[0]->references==1);   /* each lock gave its reference back */
    a.exit();
    EXPECT(!hostSurfaces.live_caches && surface->references==1);
    surface->asSurface()->release();
}

/* IOSurfaceGetSeed as the system's own GPU driver moves it (M5 Pro, macOS 27.2, render, blit and compute): by one for each command
 * buffer that writes the surface, before its Submit returns, whether or not a CPU lock came between; never for a job that reads it. A
 * client that compares seeds must see every frame of a video or a preview that no CPU touches. */
void seeds()
{
    auto *surface=hostSurfaces.create(11,{TaskA,TaskB}),*other=hostSurfaces.create(12,{TaskA});
    Process a(TaskA,0),b(TaskB,1);
    const uint64_t bo=a.surface(11),plane=a.surface(11),second=a.surface(12),seen=b.surface(11);
    EXPECT(!surface->seed && !other->seed);                /* an import writes nothing */
    uint32_t last=0;
    for(unsigned frame=1;frame<=5;++frame) {
        last=a.submit({{bo,true}});
        EXPECT(surface->seed==frame && surface->current && surface->volatileKeepsPixels() && !other->seed);
    }
    for(unsigned i=0;i<3;++i)last=b.submit({{seen,false}});   /* a compositor samples it */
    EXPECT(surface->seed==5);
    gpu->complete(last);
    EXPECT(surface->seed==5);                              /* neither retirement nor a read lock is a write */
    EXPECT(returnsAtOnce(surface) && surface->seed==5);
    last=a.submit({{bo,true},{plane,true}});               /* two imports of one surface in one job: one write */
    EXPECT(surface->seed==6 && !other->seed);
    last=a.submit({{bo,true},{second,true}});
    EXPECT(surface->seed==7 && other->seed==1);
    last=b.submit({{seen,true}});                          /* another process writes it */
    EXPECT(surface->seed==8);
    /* A job without a complete manifest (the compute engine's): a write it names is a write. What it may have written only holds a
     * locker, however many such jobs there are: the program that reads a surface with them must not see it change. */
    last=a.submit({{bo,true},{second,false}},Process::Incomplete);
    EXPECT(surface->seed==9 && other->seed==1);
    for(const auto manifest:{Process::Absent,Process::Incomplete})last=a.submit({{bo,false},{second,false}},manifest);
    EXPECT(surface->seed==9 && other->seed==1);
    {
        Locker reader(surface);
        EXPECT(reader.waits());
        gpu->complete(last);
        EXPECT(reader.returns());
    }
    last=a.submit({{bo,false}},Process::Absent);           /* the lock took the current cache: it must hold the next locker */
    EXPECT(surface->seed==10 && surface->current);
    gpu->complete(last);
    /* A conservative write hint cannot turn a read-only mapping into a writer. */
    const auto fixed=b.surface(11,1);
    EXPECT(returnsAtOnce(surface));
    for(const auto manifest:{Process::Complete,Process::Incomplete}) {
        last=b.submit({{fixed,true}},manifest);
        EXPECT(surface->seed==10 && !surface->current && returnsAtOnce(surface));
        gpu->complete(last);
    }
    last=a.submit({{bo,true},{plane,true}},Process::Incomplete);
    EXPECT(surface->seed==11 && surface->current);
    gpu->complete(last);
    a.exit();b.exit();
    surface->asSurface()->release();other->asSurface()->release();
    EXPECT(!hostSurfaces.live_caches && !hostSurfaces.live_surfaces);
}

/* One job, several surfaces: written ones hold readers, a read one only writers. An undeclared job counts as writing whatever it
 * can write. */
void severalSurfaces()
{
    HostSurface *s[4];
    for(unsigned i=0;i<4;++i)s[i]=hostSurfaces.create(20+i,{TaskA,TaskB});
    Process a(TaskA,0);
    const uint64_t color=a.surface(20),depth=a.surface(21),texture=a.surface(22),fixed=a.surface(23,1);
#ifdef ADRENO830_MACOS
    NativeAdrenoSubmitSpanTotals before,after;
    NativeAdrenoSpanRead(before);
#endif
    const uint32_t f1=a.submit({{color,true},{depth,true},{texture,false}});
#ifdef ADRENO830_MACOS
    /* machdep.piano_adreno_submit_spans: one surface span for the submit; the complete manifest's two writes and the three pinned
     * surfaces are five submitted() notes. */
    NativeAdrenoSpanRead(after);
    EXPECT(after.calls[NativeAdrenoSpanSurface]-before.calls[NativeAdrenoSpanSurface]==1 &&
           after.items[NativeAdrenoSpanSurface]-before.items[NativeAdrenoSpanSurface]==5);
#endif
    EXPECT(s[0]->current && s[1]->current && !s[2]->current);
    {
        EXPECT(returnsAtOnce(s[2]) && returnsAtOnce(s[3]) && returnsAtOnce(s[3],false));
        Locker r0(s[0]),r1(s[1]),w2(s[2],false);
        EXPECT(r0.waits() && !r1.done() && !w2.done());
        gpu->complete(f1);
        EXPECT(r0.returns() && r1.returns() && w2.returns());
    }
    for(const auto manifest:{Process::Absent,Process::Incomplete}) {
        const uint32_t f=a.submit({{texture,false},{fixed,false}},manifest);
        EXPECT(s[2]->current && !s[3]->current);
        Locker r2(s[2]);
        EXPECT(returnsAtOnce(s[3]) && r2.waits());
        gpu->complete(f);
        EXPECT(r2.returns());
        a.reap(f);
    }
    a.exit();
    for(auto *surface:s)surface->asSurface()->release();
    EXPECT(!hostSurfaces.live_caches && !hostSurfaces.live_surfaces);
}

/* Two processes draw into one surface; a stream of frames does not hold a reader beyond the frame it found. */
void consecutiveWriters()
{
    auto *surface=hostSurfaces.create(30,{TaskA,TaskB});
    Process a(TaskA,0),b(TaskB,1);
    const uint64_t boA=a.surface(30),boB=b.surface(30);
    EXPECT(hostSurfaces.live_caches==1);              /* one cache and one set of fences for both */
    const uint32_t f1=a.submit({{boA,true}}),f2=b.submit({{boB,true}});
    {
        Locker reader(surface);
        EXPECT(reader.waits());
        gpu->complete(f1);
        EXPECT(reader.waits());
        const uint32_t f3=a.submit({{boA,true}});     /* while the reader waits for f2 */
        EXPECT(surface->current);
        gpu->complete(f2);
        EXPECT(reader.returns());
        Locker next(surface);
        EXPECT(next.waits());
        gpu->complete(f3);
        EXPECT(next.returns());
        a.reap(f3);
    }
    b.reap(f2);
    a.exit();
    EXPECT(hostSurfaces.live_caches==1 && returnsAtOnce(surface));
    b.exit();
    surface->asSurface()->release();
    EXPECT(!hostSurfaces.live_caches && !hostSurfaces.live_surfaces);
}

/* A reset runs again what had not ended: nobody gets past before that is over. */
void recovery()
{
    auto *surface=hostSurfaces.create(40,{TaskA});
    Process a(TaskA,0);
    const uint64_t bo=a.surface(40);
    const uint32_t f=a.submit({{bo,true}});
    {
        Locker reader(surface);
        EXPECT(reader.waits());
        gpu->reset();
        EXPECT(reader.waits());
        EXPECT(!gpu->restart());                      /* the job is in line again */
        EXPECT(reader.waits());
        gpu->running(f);
        EXPECT(reader.waits());
        gpu->complete(f);
        EXPECT(reader.returns());
    }
    a.reap(f);
    /* The job the GPU hung in is given up, and the end of the reset releases the reader. */
    const uint32_t gone=a.submit({{bo,true}});
    {
        Locker reader(surface);
        EXPECT(reader.waits());
        gpu->cp.hang_at=uint32_t(a.base>>8);
        gpu->cp.run();
        gpu->reset();
        EXPECT(gpu->restart(true)==gone);
        EXPECT(reader.waits());
        gpu->running(gone);
        EXPECT(reader.returns());
    }
    const NativeAdrenoAbiWaitFence wait{gone,0};
    EXPECT(a.client.waitFence(&wait,&gpu->clock)==NativeAdrenoAbiFenceDiscarded);
    /* Lost for good; a loss that a recovery still works on is not final. */
    const uint32_t never=a.submit({{bo,true}});
    {
        Locker reader(surface);
        gpu->recovering=true;gpu->lost=true;gpu->fence.wakeAll();
        EXPECT(reader.waits());
        gpu->recovering=false;
        EXPECT(reader.returns());
        gpu->lost=false;
    }
    gpu->complete(never);
    a.reap(never);
    a.exit();
    surface->asSurface()->release();
}

/* The writer's process dies with its frame in flight: the reader still gets the whole frame, then everything is freed. */
void processDeath()
{
    auto *surface=hostSurfaces.create(50,{TaskA});
    auto a=std::make_unique<Process>(TaskA,0);
    const uint64_t bo=a->surface(50);
    const uint32_t f=a->submit({{bo,true}});
    surface->asSurface()->release();                  /* its last user reference; the import keeps the surface */
    EXPECT(hostSurfaces.live_surfaces==1);
    {
        Locker reader(surface);
        EXPECT(reader.waits());
        EXPECT(a->client.releaseAll(&gpu->clock,0));  /* refused while the job runs (the publish shell keeps the core) */
        EXPECT(reader.waits() && hostSurfaces.live_caches==1);
        ++surface->references;                        /* the reader's own */
        gpu->complete(f);
        EXPECT(reader.returns());
    }
    a->exit();
    EXPECT(!hostSurfaces.live_caches && surface->references==1);
    surface->asSurface()->release();
    EXPECT(!hostSurfaces.live_surfaces);
}

/* The last import goes while a locker leaves its wait and an event is signalled: whoever is last frees the record, none uses it after. */
void lastImportUnderLockers()
{
    enum : unsigned {Rounds=300};
    HostEvent event;
    Process a(TaskA,0);
    for(unsigned round=1;round<=Rounds;++round) {
        auto *surface=hostSurfaces.create(55,{TaskA});
        const uint64_t bo=a.surface(55);
        const uint32_t f=a.submit({{bo,true}});
        EXPECT(!surface->signalEvent(&event,round));
        {
            Locker reader(surface),writer(surface,false);
            if(round%3)std::this_thread::yield();
            gpu->complete(f);
            a.reap(f);
            EXPECT(!a.free(bo));
            EXPECT(reader.returns() && writer.returns());
        }
        EXPECT(surface->caches.empty() && !surface->current && surface->references==1);
        surface->asSurface()->release();
    }
    EXPECT(eventually([&] {return event.value==Rounds && event.references==1;}));
    a.exit();
    EXPECT(!hostSurfaces.live_surfaces && !hostSurfaces.live_caches);
}

/* An import that names a surface gets its cache or is refused whole. */
void imports()
{
    auto *surface=hostSurfaces.create(60,{TaskA});
    Process a(TaskA,0),b(TaskB,1),plain(TaskA,2,nullptr);
    const size_t live=b.client.liveObjects(),metadata=fixture.metadata.size();
    const auto before=stats();
    uint64_t handle=1;
    EXPECT(b.import(60,&handle)==kIOReturnNotFound && !handle);       /* not b's */
    EXPECT(a.import(61,&handle)==kIOReturnNotFound && !handle);       /* nobody's */
    EXPECT(a.import(UINT64_C(1)<<32|60,&handle)==kIOReturnUnsupported);
    EXPECT(plain.import(60,&handle)==kIOReturnUnsupported);
    EXPECT(b.client.liveObjects()==live && fixture.metadata.size()==metadata && !hostSurfaces.live_caches && surface->references==1);
    EXPECT(stats().refused==before.refused+2);
    EXPECT(!plain.import(0,&handle) && handle && !plain.free(handle));
    fixture.metadata_fail=true;
    EXPECT(attach(60,2*page,const_cast<void *>(TaskA),reinterpret_cast<void **>(&handle))==kIOReturnNoMemory);
    fixture.metadata_fail=false;
    EXPECT(!hostSurfaces.live_caches && surface->references==1);
    /* Two imports of one surface; the free of one keeps the other's. */
    const uint64_t one=a.surface(60),two=a.surface(60);
    EXPECT(surface->caches.size()==1 && surface->caches[0]->references==2);
    const uint32_t f=a.submit({{two,true}});
    EXPECT(surface->current);
    gpu->complete(f);a.reap(f);
    EXPECT(!a.free(one) && surface->caches[0]->references==1);
    EXPECT(!a.free(two) && surface->caches.empty() && !surface->current && surface->references==1);
    a.exit();b.exit();plain.exit();
    surface->asSurface()->release();
}

/* The mirror's engine (A830Mirror.h) over this core, as NativeAdrenoPublish.cpp's connection of its own is one. */
struct Mirror {
    enum : uint32_t {Width=32,Height=8,Row=256};
    A830Mirror engine;
    unsigned answers=0;
    Mirror() {EXPECT(!engine.start(nullptr,const_cast<task_t>(TaskA)) && engine.ready());}
    ~Mirror() {engine.stop();}
    /* A surface IOSurface lends out: its memory is the surface's own, whoever imports it. */
    static MirrorSurface surface(HostSurface *of,IOMemoryDescriptor *memory)
    {
        MirrorSurface s{};
        s.object=reinterpret_cast<OSObject *>(of);s.memory=memory;s.id=of->id;
        MirrorFacts f{};
        f.format=0x42475241;f.width=Width;f.height=Height;f.pitch=Row;f.bytes=f.memoryBytes=2*page;
        EXPECT(!mirrorPlace(s,f,Width,Height,false));
        return s;
    }
    static MirrorJob job(const MirrorSurface &from,const MirrorSurface &to)
    {
        MirrorJob j{};
        j.q.width=j.q.targetWidth=Width;j.q.height=j.q.targetHeight=Height;
        j.from=from;j.to=to;
        EXPECT(!mirrorGeometry(j) && !mirrorFormats(j));
        return j;
    }
};
void mirrorCopies()
{
    auto *panel=hostSurfaces.create(80,{TaskA}),*screen=hostSurfaces.create(81,{TaskA});
    auto *memory=IOMemoryDescriptor::withAddressRange(0x50000000,2*page,3|kIOMemoryMapperNone,hostTask);
    auto *target=IOMemoryDescriptor::withAddressRange(0x50100000,2*page,3|kIOMemoryMapperNone,hostTask);
    Process server(TaskA,0);
    server.client.setRenderServer(true);
    const uint64_t drawn=server.surface(80),shown=server.surface(81,1);
    {
        Mirror m;
        const MirrorSurface from=Mirror::surface(panel,memory),to=Mirror::surface(screen,target);
        /* Behind the frame that draws the panel and before whoever reads the picture, by the request alone. */
        const uint32_t frame=server.submit({{drawn,true}});
        MirrorJob one=Mirror::job(from,to);
        EXPECT(!m.engine.send(one) && one.fence && screen->current);
        const uint32_t next=server.submit({{drawn,true}}),reader=server.submit({{shown,false}});
        const auto desktop=[](uint32_t fence) {   /* its number on the desktop's ring */
            unsigned ring=0;
            uint32_t number=0;
            EXPECT(gpu->submit.line().on(fence,&ring,&number) && ring==A830Rings::Desktop);
            return number;
        };
        const uint32_t first=desktop(frame);
        EXPECT(desktop(uint32_t(one.fence))==first+1);
        {
            Locker other(screen);
            EXPECT(other.waits());
            gpu->complete(frame);
            EXPECT(other.waits());
            gpu->complete(uint32_t(one.fence));
            EXPECT(other.returns());
        }
        EXPECT(desktop(next)==first+2 && desktop(reader)==first+3);
        EXPECT(!m.engine.finish(one));
        m.engine.done(one);
        gpu->complete(reader);
        for(uint32_t f:{frame,next,reader})server.reap(f);
        /* The panel's memory is read, the screen's is written, and both stay for the next frame. */
        EXPECT(memory->wires()==1 && target->wires()==1);
        const unsigned imported=fixture.prepared;
        MirrorJob two=Mirror::job(from,to);
        EXPECT(!m.engine.send(two) && fixture.prepared==imported);
        /* Nobody else has the surface any more: it stays until its job is over. */
        const int held=int(screen->references);
        EXPECT(!m.engine.rest() && int(screen->references)==held && memory->wires()==1 && target->wires()==1);
        gpu->complete(uint32_t(two.fence));
        EXPECT(!m.engine.finish(two) && !m.engine.rest());   /* not over before done() */
        m.engine.done(two);
        EXPECT(m.engine.rest() && !memory->wires() && !target->wires());
        /* The GPU hung in a copy: that one is lost, its callback says so, and the next one is made. */
        MirrorJob gone=Mirror::job(from,to);
        EXPECT(!m.engine.send(gone));
        std::atomic<IOReturn> end{1};
        std::thread waits([&] {end=m.engine.finish(gone);});
        settle();
        EXPECT(end==1);
        gpu->cp.hang_at=uint32_t((mirrorBase+(gone.place-1)*512)>>8);
        gpu->cp.run();
        gpu->reset();
        EXPECT(gpu->restart(true)==gone.fence);
        gpu->running(uint32_t(gone.fence));
        waits.join();
        EXPECT(end==kIOReturnIOError);
        m.engine.done(gone);
        MirrorJob after=Mirror::job(from,to);
        EXPECT(!m.engine.send(after));
        gpu->complete(uint32_t(after.fence));
        EXPECT(!m.engine.finish(after));
        m.engine.done(after);
        /* A surface WindowServer does not know: refused, nothing stays behind. */
        auto *strange=hostSurfaces.create(82,{TaskB});
        MirrorJob no=Mirror::job(from,Mirror::surface(strange,target));
        EXPECT(m.engine.send(no)==kIOReturnNotFound && !no.fence);
        m.engine.done(no);
        EXPECT(strange->references==1 && strange->caches.empty());
        strange->asSurface()->release();
        /* The connection closes under a job in line. */
        MirrorJob last=Mirror::job(from,to);
        EXPECT(!m.engine.send(last));
        m.engine.close();
        EXPECT(m.engine.finish(last)==kIOReturnNotReady);
        m.engine.done(last);
        gpu->complete(uint32_t(last.fence));
    }
    server.exit();
    EXPECT(memory->references()==1 && target->references()==1 && !memory->wires() && !target->wires());
    memory->release();target->release();
    EXPECT(panel->references==1 && screen->references==1);
    panel->asSurface()->release();screen->asSurface()->release();
}

/* Which surfaces are the display's own (W-220, NativeAdrenoScanout.h): asked at every hand-over, true for the frame the display reads
 * next and for nothing else. */
struct Scanout {
    enum : uint32_t {First=62,Count=5,Desktop=0,Cursor=1};
    HostSurface *surfaces[Count];
    uint64_t handles[Count];
    Process server{TaskA,0},client{TaskB,1};
    uint64_t client_handles[Count]={};

    Scanout()
    {
        for(uint32_t i=0;i<Count;++i) {
            surfaces[i]=hostSurfaces.create(First+i,{TaskA,TaskB});
            handles[i]=server.surface(First+i);
        }
    }
    ~Scanout()
    {
        server.exit();client.exit();
        for(auto *surface:surfaces)surface->asSurface()->release();
        for(uint32_t lane=0;lane<NativeAdrenoScanout::Lanes;++lane)NativeAdrenoSurfaceScanout(nullptr,lane);
        EXPECT(!hostSurfaces.live_caches);
    }
    bool handOver(unsigned i,const void *task=TaskA)
    {
        bool shown=true;
        EXPECT(!NativeAdrenoSurfaceShown(First+i,const_cast<void *>(task),&shown));
        return shown;
    }
    void draw(unsigned i) {const uint32_t f=server.submit({{handles[i],true}});gpu->complete(f);server.reap(f);}
    void clientDraws(unsigned i)
    {
        if(!client_handles[i])client_handles[i]=client.surface(First+i);
        runningProcess=200;
        const uint32_t f=client.submit({{client_handles[i],true}});
        runningProcess=100;
        gpu->complete(f);client.reap(f);
    }
    void swap(unsigned i,uint32_t lane=Desktop) {NativeAdrenoSurfaceScanout(surfaces[i]->asSurface(),lane);}
    /* A frame of the desktop: handed over, drawn, swapped. Whether it was the display's. */
    bool frame(unsigned i,unsigned flushes=1)
    {
        bool shown=true;
        while(flushes--) {shown=handOver(i) && shown;draw(i);}
        swap(i);
        return shown;
    }
};

void scanoutRotation()
{
    Scanout s;
    /* Drawing is not showing; each surface's first frame is no display's yet. */
    EXPECT(!s.handOver(0));
    s.draw(0);
    EXPECT(!s.handOver(0));
    s.swap(0);
    EXPECT(!s.frame(1));
    for(unsigned i=0;i<6;++i)EXPECT(s.frame(i&1));
    /* Several flushes make one frame, handed over before or after their jobs are issued. */
    EXPECT(s.frame(0,3) && s.frame(1,3));
    s.draw(0);
    EXPECT(s.handOver(0));
    s.swap(0);
    /* Two frames in flight, of three surfaces. The first one is over when the second one is handed over. */
    s.swap(2);s.swap(0);s.swap(1);s.swap(2);
    EXPECT(s.handOver(0) && s.handOver(1) && !s.handOver(0));
    s.draw(0);s.draw(1);s.swap(0);s.swap(1);
    EXPECT(s.frame(2) && s.frame(0));
    /* The cursor's layer turns over its own surfaces beside the desktop's. */
    s.swap(3,Scanout::Cursor);s.swap(4,Scanout::Cursor);
    EXPECT(s.handOver(1) && s.handOver(3) && s.handOver(1) && !s.handOver(4));
    /* A swap that shows the same surface again starts another frame and moves nothing. */
    s.swap(1);s.swap(1);
    EXPECT(!s.handOver(1) && s.handOver(2));
}

void scanoutReuse()
{
    Scanout s;
    for(unsigned i=0;i<6;++i)s.frame(i%3);
    /* A picture in the surface on the screen; the next frame of the desktop is not touched by it. */
    EXPECT(!s.handOver(2));
    s.draw(2);
    EXPECT(s.frame(0) && s.frame(1));
    /* A picture in a surface that was written for no swap, once another frame came between. */
    s.draw(2);
    EXPECT(s.frame(0) && !s.handOver(2));
    s.swap(2);
    /* A picture in a surface that the desktop no longer uses. */
    for(unsigned i=0;i<=NativeAdrenoScanout::Turns;++i)s.swap(i&1);
    EXPECT(!s.handOver(2) && s.frame(1) && s.frame(0));
}

void scanoutEnds()
{
    /* A mode change, or the display went off and on (NativeGopDisplay ends the lane at each). */
    Scanout s;
    s.frame(0);s.frame(1);
    EXPECT(s.frame(0) && s.frame(1));
    s.swap(3,Scanout::Cursor);s.swap(4,Scanout::Cursor);
    NativeAdrenoSurfaceScanout(nullptr,Scanout::Desktop);
    EXPECT(!s.handOver(0) && !s.handOver(1) && s.handOver(3));
    EXPECT(!s.frame(0) && !s.frame(1) && s.frame(0) && s.frame(1));
    /* The desktop moves to another pool of surfaces: none of the old one is the display's from its first swap on. */
    s.swap(2);
    EXPECT(!s.handOver(0) && !s.handOver(1));
    s.swap(3);
    EXPECT(s.frame(2) && !s.handOver(0));
    /* A pool that keeps a surface of the old one: that one starts over as well. */
    EXPECT(s.frame(3) && s.frame(2));
    s.swap(4);
    EXPECT(!s.handOver(3) && !s.handOver(2));
    /* The new pool comes round without its first surface: that one is out. */
    NativeAdrenoSurfaceScanout(nullptr,Scanout::Desktop);
    s.swap(2);s.swap(3);s.swap(4);s.swap(3);
    EXPECT(!s.handOver(2) && s.handOver(4));
    /* A surface no connection imported takes its turn too. */
    auto *unknown=hostSurfaces.create(90,{TaskA});
    NativeAdrenoSurfaceScanout(nullptr,Scanout::Desktop);
    s.frame(0);s.frame(4);
    EXPECT(s.frame(0) && s.frame(4) && s.handOver(0));
    NativeAdrenoSurfaceScanout(unknown->asSurface(),Scanout::Desktop);
    EXPECT(!s.handOver(0) && !s.handOver(4) && unknown->caches.empty() && unknown->references==1);
    unknown->asSurface()->release();
    /* A lane there is not. */
    s.swap(0,NativeAdrenoScanout::Lanes);
    NativeAdrenoSurfaceScanout(nullptr,NativeAdrenoScanout::Lanes);
    EXPECT(!s.handOver(0));
}

void scanoutOtherProcess()
{
    Scanout s;
    s.frame(0);s.frame(1);
    EXPECT(s.frame(0) && s.frame(1));
    /* It wrote before the render server, or after it. */
    s.clientDraws(0);
    EXPECT(!s.handOver(0));
    s.draw(0);
    EXPECT(!s.handOver(0));
    s.swap(0);
    EXPECT(s.handOver(1));
    s.draw(1);s.clientDraws(1);
    EXPECT(!s.handOver(1));
    s.swap(1);
    /* Its pixels were shown: the render server's next frame there waits once more. */
    EXPECT(s.frame(0) && !s.frame(1) && s.frame(0));
    /* It asks for a surface the render server drew. */
    runningProcess=200;
    EXPECT(!s.handOver(1,TaskB));
    runningProcess=100;
    EXPECT(s.frame(1));
}

void scanoutImports()
{
    auto *surface=hostSurfaces.create(62,{TaskA,TaskB}),*other=hostSurfaces.create(63,{TaskA});
    const auto ask=[](uint32_t id,const void *task) {
        bool shown=true;
        const IOReturn status=NativeAdrenoSurfaceShown(id,const_cast<void *>(task),&shown);
        EXPECT(!status || !shown);
        return status?int(status):int(shown);
    };
    const auto turnOver=[&] {
        NativeAdrenoSurfaceScanout(surface->asSurface(),0);
        NativeAdrenoSurfaceScanout(other->asSurface(),0);
    };
    const int none=int(kIOReturnNotFound);
    Process a(TaskA,0),b(TaskB,1);
    /* Without an import there is no record: a swap leaves none behind. */
    turnOver();
    EXPECT(ask(62,TaskA)==none && ask(64,TaskA)==none && surface->caches.empty() && surface->references==1);
    const uint64_t one=a.surface(62),plain=a.surface(63);
    EXPECT(ask(62,TaskA)==0 && ask(63,TaskA)==0);
    turnOver();
    EXPECT(ask(62,TaskA)==1 && ask(62,TaskB)==1 && ask(63,TaskA)==0 && ask(63,TaskB)==none);
    EXPECT(surface->caches.size()==1 && surface->caches[0]->references==1 && surface->references==2);
    /* It lasts while any connection imports the surface, and no longer. */
    const uint64_t two=b.surface(62);
    EXPECT(!a.free(one) && ask(62,TaskB)==1);
    EXPECT(!b.free(two) && ask(62,TaskA)==none && surface->caches.empty() && surface->references==1);
    const uint64_t again=a.surface(62);
    EXPECT(ask(62,TaskA)==0);
    EXPECT(!a.free(again) && !a.free(plain));
    a.exit();b.exit();
    NativeAdrenoSurfaceScanout(nullptr,0);
    surface->asSurface()->release();other->asSurface()->release();
    EXPECT(!hostSurfaces.live_caches);
}

/* The waiter's clock moves on by `seconds`, and the waiter has looked at it. */
void pass(double seconds)
{
    gpu->skew_us+=uint64_t(seconds*1000000);
    const unsigned looks=sleeps;
    EXPECT(eventually([&] {return sleeps>=looks+2 || stallReleases;}));
}

/* A driver that is stuck: said once after 5 s without progress, given up after 10. */
void stall()
{
    const StillClock still;
    auto *surface=hostSurfaces.create(70,{TaskA});
    Process a(TaskA,0);
    const uint64_t bo=a.surface(70);
    const uint32_t f=a.submit({{bo,true}});
    const auto before=stats();
    {
        Locker reader(surface);
        EXPECT(reader.waits());
        pass(4.5);EXPECT(!stallLines);
        pass(1);EXPECT(stallLines==1 && lastStall.surface_id==70 && lastStall.fence==f && lastStall.writer==100 &&
            lastStall.stuck_us>=5000000 && lastStall.stuck_us<7000000);
        pass(3);EXPECT(stallLines==1 && !stallReleases && !reader.done());
        gpu->skew_us+=2000000;
        EXPECT(reader.returns() && stallLines==1 && stallReleases==1 && lastStall.fence==f);
    }
    const auto after=stats();
    EXPECT(after.stalls==before.stalls+1 && after.released==before.released+1 && after.longest_us>=10000000);
    stallLines=stallReleases=0;
    gpu->complete(f);a.reap(f);a.exit();
    surface->asSurface()->release();
}

/* Slow work is no stall, however long it takes: jobs that each need seconds, one job in which only the command processor moves, resets
 * that follow each other. A lost device ends the wait at once. */
void slowProgress()
{
    const StillClock still;
    auto *surface=hostSurfaces.create(71,{TaskA}),*other=hostSurfaces.create(72,{TaskA});
    Process a(TaskA,0);
    const uint64_t bo=a.surface(71),busy=a.surface(72);
    const auto before=stats();
    uint32_t earlier[4],f=0;
    for(auto &fence:earlier)fence=a.submit({{busy,true}});
    f=a.submit({{bo,true}});
    {
        Locker reader(surface);
        EXPECT(reader.waits());
        for(const uint32_t fence:earlier) {pass(4.5);gpu->complete(fence);pass(0);}      /* 18 s */
        for(unsigned i=0;i<4;++i) {pass(4.5);++gpu->moved;pass(0);}                      /* 36 s */
        for(unsigned i=0;i<2;++i) {
            pass(4.5);
            gpu->reset();pass(4.5);
            EXPECT(!gpu->restart());
            gpu->running(f);pass(0);
        }                                                                                /* 54 s */
        EXPECT(!stallLines && !stallReleases && !reader.done());
        gpu->complete(f);
        EXPECT(reader.returns());
    }
    const auto after=stats();
    EXPECT(after.stalls==before.stalls && after.released==before.released && after.longest_us>=54000000);
    a.reap(f);
    const uint32_t never=a.submit({{bo,true}});
    {
        Locker reader(surface);
        EXPECT(reader.waits());
        pass(4.5);
        gpu->lost=true;gpu->fence.wakeAll();
        EXPECT(reader.returns() && !stallLines && !stallReleases);
        gpu->lost=false;
    }
    gpu->complete(never);a.reap(never);a.exit();
    surface->asSurface()->release();other->asSurface()->release();
}

/* Presenting on finish: the call answers at once, the event is signalled when the frame is over, whatever becomes of the frame. */
void events()
{
    auto *surface=hostSurfaces.create(73,{TaskA});
    HostEvent event;
    const auto balanced=[&] {return eventually([&] {return event.references==1;});};
    EXPECT(!surface->signalEvent(&event,1) && event.value==1);            /* never drawn into by the GPU */
    auto a=std::make_unique<Process>(TaskA,0);
    const uint64_t bo=a->surface(73);
    const auto before=stats();
    const uint32_t f1=a->submit({{bo,true}});
    EXPECT(!surface->signalEvent(&event,2));
    const uint32_t f2=a->submit({{bo,true}});
    EXPECT(!surface->signalEvent(&event,3) && surface->current);
    settle();
    EXPECT(event.value==1 && event.references==3);
    {
        Locker reader(surface);                       /* a lock still finds the current cache */
        EXPECT(reader.waits());
        gpu->complete(f1);
        EXPECT(eventually([&] {return event.value==2;}) && reader.waits() && event.value==2);
        gpu->complete(f2);
        EXPECT(eventually([&] {return event.value==3;}) && reader.returns() && balanced());
    }
    a->reap(f1);a->reap(f2);
    const uint32_t f3=a->submit({{bo,true}});
    gpu->complete(f3);
    EXPECT(!surface->signalEvent(&event,4) && event.value==4 && balanced());   /* over already: signalled before the call returns */
    a->reap(f3);
    EXPECT(stats().events==before.events+3 && stats().events_waited==before.events_waited+2);
    /* A job that only reads the frame does not hold it back. */
    const uint32_t drawn=a->submit({{bo,true}}),read=a->submit({{bo,false}});
    EXPECT(!surface->signalEvent(&event,5));
    settle();
    EXPECT(event.value==4);
    gpu->complete(drawn);
    EXPECT(eventually([&] {return event.value==5;}) && balanced());
    gpu->complete(read);
    a->reap(drawn);a->reap(read);
    /* Refused calls signal nothing: the caller presents at once. */
    const uint32_t f4=a->submit({{bo,true}});
    EXPECT(surface->signalEvent(&event,6,1)==kIOReturnUnsupported);
    fixture.metadata_fail=true;
    EXPECT(surface->signalEvent(&event,6)==kIOReturnNoMemory);
    fixture.metadata_fail=false;
    /* A reset: not before the job is done again. */
    EXPECT(!surface->signalEvent(&event,7));
    gpu->reset();
    settle();
    EXPECT(event.value==5 && !gpu->restart());
    gpu->running(f4);
    settle();
    EXPECT(event.value==5);
    gpu->complete(f4);
    EXPECT(eventually([&] {return event.value==7;}) && balanced());
    a->reap(f4);
    /* A loss and a stall let the frame go. */
    const uint32_t f5=a->submit({{bo,true}});
    EXPECT(!surface->signalEvent(&event,8));
    settle();
    EXPECT(event.value==7);
    gpu->lost=true;gpu->fence.wakeAll();
    EXPECT(eventually([&] {return event.value==8;}) && balanced() && !stallLines && !stallReleases);
    gpu->lost=false;
    EXPECT(!surface->signalEvent(&event,9));
    settle();
    pass(6);EXPECT(event.value==8 && stallLines==1 && lastStall.surface_id==73 && lastStall.fence==f5);
    pass(5);EXPECT(eventually([&] {return event.value==9;}) && balanced() && stallReleases==1);
    EXPECT(eventually([&] {return stats().stalls==before.stalls+1;}) && stats().released==before.released+1);
    stallLines=stallReleases=0;
    /* The process and its surface are gone before the event's turn comes. */
    EXPECT(!surface->signalEvent(&event,10));
    surface->asSurface()->release();
    gpu->recovering=true;
    gpu->complete(f5);
    a->reap(f5);a->exit();
    EXPECT(!hostSurfaces.live_surfaces && !hostSurfaces.live_caches && event.value==9);
    gpu->recovering=false;
    EXPECT(eventually([&] {return event.value==10;}) && balanced());
}

/* The whole promise under load: whoever locks after a Submit returned, or sees the frame's event, sees that job's pixels, all of them.
 * Two processes draw into three surfaces, a GPU thread retires in order, readers in other threads lock and look; a reset now and
 * then. */
void load()
{
    enum : unsigned {Surfaces=3,Lines=16,Frames=1500};
    struct Target {HostSurface *surface;uint64_t bo[2];std::atomic<uint32_t> submitted{0};uint32_t pixels[Lines]{};HostEvent presented;} target[Surfaces];
    Process a(TaskA,0),b(TaskB,1);
    Process *who[2]={&a,&b};
    for(unsigned i=0;i<Surfaces;++i) {
        target[i].surface=hostSurfaces.create(80+i,{TaskA,TaskB});
        target[i].bo[0]=a.surface(80+i);target[i].bo[1]=b.surface(80+i);
    }
    struct Job {uint32_t fence;unsigned mask;};
    std::vector<Job> queue;
    std::mutex queued;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> locks{0};
    std::thread gpuThread([&] {
        std::mt19937 random(1);
        unsigned jobs=0;
        while(!stop) {
            Job job{};
            {
                std::lock_guard<std::mutex> g(queued);
                if(!queue.empty()) {job=queue.front();queue.erase(queue.begin());}
            }
            if(!job.fence) {std::this_thread::yield();continue;}
            const bool reset=++jobs%200==0;
            for(unsigned line=0;line<Lines;++line) {
                if(reset && line==Lines/2) {
                    /* Half drawn: a reset, then the job again. */
                    gpu->reset();
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    EXPECT(!gpu->restart());
                    gpu->running(job.fence);
                }
                for(unsigned i=0;i<Surfaces;++i)if(job.mask&(1u<<i))__atomic_store_n(&target[i].pixels[line],job.fence,__ATOMIC_RELAXED);
                if(random()%8==0)std::this_thread::yield();
            }
            gpu->complete(job.fence);
        }
    });
    std::vector<std::thread> readers;
    for(unsigned r=0;r<3;++r)readers.emplace_back([&,r] {
        std::mt19937 random(10+r);
        while(!stop) {
            auto &t=target[random()%Surfaces];
            uint32_t promised;
            if(random()%4==0)promised=uint32_t(t.presented.value);        /* no lock: the frame is on the screen */
            else {
                promised=t.submitted.load(std::memory_order_acquire);
                t.surface->cpuLock(random()%4!=0);
            }
            for(const uint32_t &line:t.pixels) {
                const uint32_t pixel=__atomic_load_n(&line,__ATOMIC_RELAXED);
                if(int32_t(pixel-promised)<0) {
                    std::fprintf(stderr,"a lock returned with fence %u where %u was promised\n",pixel,promised);
                    std::exit(1);
                }
            }
            ++locks;
        }
    });
    std::mt19937 random(2);
    uint32_t last[2]={};
    for(unsigned frame=0;frame<Frames;++frame) {
        const unsigned p=random()&1,mask=1+random()%7;
        EXPECT(eventually([&] {return int32_t(gpu->submit.lastSubmitted()-gpu->completed())<3;}));
        for(unsigned c=0;c<2;++c)if(last[c] && gpu->over(last[c]) && !gpu->recovering) {
            const NativeAdrenoAbiWaitFence wait{last[c],0};
            (void)who[c]->client.waitFence(&wait,&gpu->clock);
            last[c]=0;
        }
        uint32_t fence=0;
        const uint64_t other=target[(random()&1)].bo[p];
        const auto use=[&](unsigned i) {return Process::Use{target[i].bo[p],bool(mask&(1u<<i))};};
        const auto manifest=random()%8?Process::Complete:Process::Absent;
        IOReturn status;
        do {
            status=who[p]->trySubmit({use(0),use(1),use(2),{other,false}},manifest,&fence);
            if(status)std::this_thread::sleep_for(std::chrono::microseconds(50));
        } while(status==NativeAdrenoSubmitRetry || status==kIOReturnBusy);
        EXPECT(!status && fence);
        last[p]=fence;
        {
            std::lock_guard<std::mutex> g(queued);
            queue.push_back({fence,mask});                                /* it runs whatever the process does next */
        }
        for(unsigned i=0;i<Surfaces;++i) {
            if(!(mask&(1u<<i)))continue;
            target[i].submitted.store(fence,std::memory_order_release);   /* "scheduled" */
            EXPECT(!target[i].surface->signalEvent(&target[i].presented,fence));
            EXPECT(target[i].surface->volatileKeepsPixels());
        }
    }
    EXPECT(eventually([&] {return gpu->completed()==gpu->submit.lastSubmitted() && !gpu->recovering;}));
    stop=true;
    gpuThread.join();
    for(auto &reader:readers)reader.join();
    EXPECT(locks>100 && !stallLines && !stallReleases);
    for(auto &t:target)EXPECT(eventually([&] {return t.presented.value==t.submitted && t.presented.references==1;}));
    a.exit();b.exit();
    for(auto &t:target) {
        EXPECT(t.surface->references==1 && t.surface->caches.empty());
        t.surface->asSurface()->release();
    }
}

/* machdep.piano_gpu_frames through real Submits: whose surface, whose read, whose GPU time (the rules: test_frameledger.cpp). */
void frameLedger()
{
    auto &ledger=native_adreno_frame_ledger;
    const NativeAdrenoRingWaiter meter{&gpu->fence,A830Fence::ringWaiter,A830Fence::ringStamp};
    for(unsigned ring=0;ring<A830Rings::Count;++ring)gpu->cp.rings[ring].setWaiter(&meter);
    HostSurface *s[3];
    for(unsigned i=0;i<3;++i)s[i]=hostSurfaces.create(90+i,{TaskA,TaskB});
    const uint64_t app=ledger.open(100,"Maps",false,gpu->fence.queueSeen()),ws=ledger.open(200,"WindowServer",true,gpu->fence.queueSeen());
    Process a(TaskA,0),b(TaskB,1);
    a.client.setFrameRow(app);
    b.client.setRenderServer(true);b.client.setFrameRow(ws);
    EXPECT(b.client.source()==(NativeAdrenoRingSourceRender|NativeAdrenoFrameRowOf(ws)<<NativeAdrenoRingRowShift));
    const uint64_t draw[2]={a.surface(90),a.surface(91)},read[2]={b.surface(90),b.surface(91)},own=b.surface(92),atlas=a.surface(92);
    const auto of=[&](uint64_t row,NativeAdrenoFrameCount what) {return ledger.rowCount(NativeAdrenoFrameRowOf(row),what);};
    const auto late=ledger.totalOf(NativeAdrenoFrameLateReads);
    for(unsigned i=0;i<10;++i) {
        gpu->complete(a.submit({{draw[i%2],true},{atlas,false}}));
        gpu->complete(a.submit({{draw[i%2],true}}));
        gpu->complete(b.submit({{own,true},{read[i%2],false}}));
    }
    EXPECT(of(app,NativeAdrenoFramePictures)==10 && of(app,NativeAdrenoFrameRead)==10 && !of(app,NativeAdrenoFrameReplaced));
    EXPECT(of(app,NativeAdrenoFrameWrites)==16 && of(app,NativeAdrenoFramePrivateWrites)==4 && !of(app,NativeAdrenoFrameUnlisted));
    EXPECT(!of(ws,NativeAdrenoFramePictures) && !of(ws,NativeAdrenoFrameWrites));
    EXPECT(of(app,NativeAdrenoFrameJobs)==20 && of(ws,NativeAdrenoFrameJobs)==10 && of(app,NativeAdrenoFrameTicks) && of(ws,NativeAdrenoFrameTicks));
    /* The app reads its own surface back; without a complete manifest nothing says what was written: neither is a picture or a read. */
    gpu->complete(a.submit({{draw[0],false}}));
    gpu->complete(a.submit({{draw[0],true}},Process::Incomplete));
    gpu->complete(b.submit({{read[0],false}},Process::Absent));
    EXPECT(of(app,NativeAdrenoFramePictures)==10 && of(app,NativeAdrenoFrameRead)==10 && !of(app,NativeAdrenoFrameReread));
    EXPECT(of(app,NativeAdrenoFrameUnlisted)==1 && of(ws,NativeAdrenoFrameUnlisted)==1);
    gpu->complete(b.submit({{read[0],false},{read[1],false}}));
    EXPECT(of(app,NativeAdrenoFrameReread)==2 && ledger.totalOf(NativeAdrenoFrameLateReads)==late);
    /* A reset: the job counts when it is done again, and the pictures go on. */
    const auto jobs=of(app,NativeAdrenoFrameJobs),ticks=of(app,NativeAdrenoFrameTicks);
    const uint32_t lost=a.submit({{draw[0],true}});
    gpu->reset();EXPECT(!gpu->restart());gpu->running(lost);
    gpu->complete(lost);
    EXPECT(of(app,NativeAdrenoFrameJobs)==jobs+1 && of(app,NativeAdrenoFrameTicks)>ticks);
    const uint32_t after=b.submit({{read[0],false}});
    gpu->complete(after);
    EXPECT(of(app,NativeAdrenoFramePictures)==11 && of(app,NativeAdrenoFrameRead)==11);
    /* Delay a two-plane WS write across a newer Submit on the other connection. The shared writer fence is
     * already newer when both planes arrive, but each job still moves the seed just once. */
    struct Note {void *surface;uint32_t fence;NativeAdrenoSurfaceUse use;uint32_t source;};
    static std::vector<Note> delayed;
    auto ops=native_adreno_surface_ops;
    ops.submitted=[](void *surface,uint32_t fence,NativeAdrenoSurfaceUse use,uint32_t source) {delayed.push_back({surface,fence,use,source});};
    gpu->complete(a.submit({{draw[0],true}}));
    const auto plane=b.surface(90);
    const auto seed=s[0]->seed;
    b.client.setSurfaceOps(&ops);
    const auto cover=b.submit({{read[0],true},{plane,true}});
    b.client.setSurfaceOps(&native_adreno_surface_ops);
    const auto newer=a.submit({{draw[0],true}});
    EXPECT(!delayed.empty() && delayed.front().use==NativeAdrenoSurfaceUse::Writes && delayed.front().fence==cover && newer==cover+1);
    for(auto n:delayed)native_adreno_surface_ops.submitted(n.surface,n.fence,n.use,n.source);
    EXPECT(s[0]->seed==seed+2);
    EXPECT(native_adreno_surface_ops.writer(delayed.front().surface)==newer);
    delayed.clear();
    gpu->complete(newer);
    gpu->complete(b.submit({{read[0],false}}));
    EXPECT(of(app,NativeAdrenoFramePictures)==12 && of(app,NativeAdrenoFrameRead)==12 && !of(app,NativeAdrenoFrameReplaced));
    /* Swaps the display admitted; an ended chain is none. */
    const auto admitted=ledger.totalOf(NativeAdrenoFrameAdmitted);
    NativeAdrenoSurfaceScanout(s[2]->asSurface(),0);NativeAdrenoSurfaceScanout(nullptr,0);
    EXPECT(ledger.totalOf(NativeAdrenoFrameAdmitted)==admitted+1);
    /* The surfaces go away with an unread picture in one. */
    a.reap(a.submit({{draw[1],true}})-1);
    gpu->complete(gpu->submit.lastSubmitted());
    a.exit();b.exit();
    EXPECT(of(app,NativeAdrenoFrameFreed)==1);
    ledger.close(app,gpu->submit.lastSubmitted());ledger.close(ws,gpu->submit.lastSubmitted());
    for(auto *surface:s)surface->asSurface()->release();
    for(unsigned ring=0;ring<A830Rings::Count;++ring)gpu->cp.rings[ring].setWaiter(nullptr);
}
}

int main()
{
    __atomic_store_n(&adreno830_ext_inflight,6u,__ATOMIC_RELAXED);   /* several jobs of a process in flight */
    boot();
    fenceRules();
    lastWriter();
    seeds();
    severalSurfaces();
    consecutiveWriters();
    recovery();
    processDeath();
    lastImportUnderLockers();
    imports();
    mirrorCopies();
    scanoutRotation();
    scanoutReuse();
    scanoutEnds();
    scanoutOtherProcess();
    scanoutImports();
    stall();
    slowProgress();
    events();
    load();
    frameLedger();
    EXPECT(!hostSurfaces.live_surfaces && !hostSurfaces.live_caches);
    const auto s=stats();
    EXPECT(s.attached==s.detached && s.waits && s.locks>=s.waits);
    gpu->fence.stopWatchdog();
    a830HostShutdown();
    const auto total=checks.load(std::memory_order_relaxed);
    std::printf("PASS: CPU locks of imported IOSurfaces: %u checks: held until the last writer retired, by signal neither, a seed for every write, several "
        "surfaces per job, undeclared jobs, consecutive writers of two processes, replay, discard and loss, a dead writer, the last import freed under lockers, refused "
        "imports, a stall reported and released, slow work never, the mirror's copies between the frame they show and their reader, events signalled on finish, reference balance, the frame ledger, and %u jobs against three readers with resets\n",total>4000?4000:total,1500u);
}
