/* SPDX-License-Identifier: MIT */
/* host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoSmmuContext.cpp
 * UniXNU-piano (2026-12-23, W-025): the VM's two locks over the paged VM, the IOKit doubles and the A830 SMMU model. The table lock
 * covers map, unmap, park, trim and every walk over the mapping slots; the records lock the submit path's per-buffer work (describe,
 * holdJobs, retireJobs, cleanForSubmission, the display retire request, idle). What it shows:
 *  - a submission's calls finish while another thread's map is stopped inside its table transaction (it would wait for the whole
 *    transaction under one lock: int-134's 135 ms map), and none of them waits at all;
 *  - an unmap stopped inside its TLB sync already hid its record: a hold or describe of it is refused at once, never granted
 *    while its leaves are going;
 *  - under TSan (`--threads`, THREADED in run-host-tests.py): submitters, mappers, an unmapper racing the holds of one BO, the tick's
 *    trim and the slot walks on several threads; a BO is unmapped only with no hold, every hold is retired, every reference back.
 * No hardware is touched. */
#include "XnuMemoryFixture.h"
#include "A830SmmuModel.h"
#include "NativeAdrenoVm.h"
#include "NativeAdrenoSmmuContext.h"
#include "NativeAdrenoMeter.h"
#include "NativeAdrenoKopt.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <thread>
#include <vector>
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)

/* The cache and page-attribute doubles: counters only, and a stop for the thread a test names (atomics: called on every thread). */
static std::atomic<unsigned> cacheCalls,physicalCalls;
static std::atomic<std::thread::id> stopThread;
static std::atomic<bool> stopped,released;
static void stopHere()
{
    if(stopThread.load()!=std::this_thread::get_id())return;
    stopped=true;
    const auto limit=std::chrono::steady_clock::now()+std::chrono::seconds(10);   /* a waiter that never finishes fails below */
    while(!released && std::chrono::steady_clock::now()<limit)std::this_thread::yield();
}
IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out) {CHECK(out);*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation)
{
    CHECK(mapping && bytes && !(((uintptr_t)mapping|bytes)&4095));
    ++cacheCalls;return kIOReturnSuccess;
}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    CHECK(physical && bytes && !((physical|bytes)&4095) && op<=NativeAdrenoInvalidate);
    ++physicalCalls;stopHere();   /* an import's publication when mapped: inside the map's table transaction */
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool)
{return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{return spans && count && reset?kIOReturnSuccess:kIOReturnBadArgument;}

static A830SmmuModel model;
static std::atomic<bool> stopInSync;
static int tableRead32(void *cookie,size_t at,uint32_t *v)
{
    if((at&0xFFF)==0x7F4 && stopInSync)stopHere();   /* an unmap's TLBSYNC, under the table lock */
    return A830SmmuModel::read32(cookie,at,v);
}
static ArmSmmu4KIo tableIo;
static IOReturn verify(void *,unsigned bank,const ArmSmmu4KStream *s,size_t n) {CHECK(bank==0 && s && n==2);return kIOReturnSuccess;}
static IOReturn faultStreams(void *,unsigned,const ArmSmmu4KStream *,size_t) {CHECK(0);return kIOReturnSuccess;}
static IOReturn unused(void *,unsigned,const ArmSmmu4KStream *) {CHECK(0);return kIOReturnUnsupported;}
static IOReturn unusedProgram(void *,unsigned,const ArmSmmu4KContextImage *,uint64_t,NativeAdrenoSmmuProgramReport *) {CHECK(0);return 1;}
static IOReturn unusedDisable(void *,unsigned) {CHECK(0);return kIOReturnUnsupported;}
static NativeAdrenoSmmuProgrammer programmer;
static const ArmSmmu4KStream routes[2]={{0,0},{3,1}};
static unsigned checks;
#define OK(x) do {CHECK(x);++checks;} while(0)

struct Paged {
    NativeAdrenoVm vm;
    NativeAdrenoSmmuContext smmu;
    uint64_t root=0;
};
static IOReturn up(Paged &p)
{
    model.boot(25);
    tableIo=model.io;tableIo.read32=tableRead32;
    programmer={nullptr,&tableIo,0x4C017E18,0x40000015,0x5511,unused,unusedProgram,unused,verify,faultStreams,unusedDisable};
    NativeAdrenoVmPagedConfig c;
    c.input_bits=36;c.output_bits=36;c.aperture=UINT64_C(64)<<30;
    IOReturn status=p.vm.preparePaged(c,&p.root);
    if(status)return status;
    const size_t leaves=std::min(size_t(c.aperture/4096),size_t(NativeAdrenoSmmuContext::MaxLeaves));
    status=p.smmu.preparePaged(p.root,c.aperture,leaves,0,1,4000,c.output_bits,c.input_bits);
    if(status)return status;
    const NativeAdrenoSmmuBinding binding{&programmer,p.smmu.configHandle(),0,A830SmmuModel::cb(0),routes,2};
    status=p.vm.attachPaged(binding,1000);
    if(!status)status=p.vm.reserveWindow(0,0x100000);
    return status;
}
static void down(Paged &p)
{
    size_t retired=0;
    CHECK(!p.vm.trimTables(&retired) && !p.vm.poisoned() && p.vm.objectCount()==0 && !p.vm.detach() && !p.vm.releasePaged());
}
static IOReturn map(NativeAdrenoVm &vm,NativeAdrenoMemory *m,uint64_t iova,unsigned perms,uint64_t *handle)
{
#ifdef ADRENO830_MACOS
    NativeAdrenoVmRefusal r{};
    return vm.mapClient(m,iova,perms,0,2,handle,&r);
#else
    return vm.mapClient(m,iova,perms,0,2,handle);
#endif
}
static constexpr uint64_t Base=UINT64_C(0x100000000),Step=0x100000;
static void *const Task=reinterpret_cast<void *>(2);

/* A submission's calls while another thread's map is stopped inside its table transaction (the import's publication) and while
 * an unmap is stopped inside its TLB sync. */
static void submitBesideTableWork()
{
    Paged p;
    CHECK(up(p)==kIOReturnSuccess);
    NativeAdrenoMemory own,shared,slow;
    CHECK(!own.allocateUser(4*4096,40,4*4096,true));
    CHECK(!shared.importTask(Task,0x20000000,2*4096,40,2*4096));   /* GPU-read-only import: on the maintained list */
    CHECK(!slow.importTask(Task,0x30000000,4096,40,4096));
    uint64_t handles[2]={};
    CHECK(!map(p.vm,&own,Base,3,&handles[0]) && !map(p.vm,&shared,Base+Step,ArmSmmu4KRead,&handles[1]));
    OK(p.vm.maintainedCount()==1);
    for(unsigned i=0;i<Adreno830WaitKinds;++i)native_adreno_meter_waits[i]=0;
    native_adreno_vm_now_us=[] {static std::atomic<uint64_t> us;return us+=1000;};
    const uint32_t kopt=native_adreno_kopt;native_adreno_kopt=kopt|NativeAdrenoKoptMeter;

    /* 1. A map stopped in its table transaction: describe, holds, the submission's maintenance, the display request, retirement. */
    stopped=false;released=false;
    uint64_t slowHandle=0;
    std::thread mapper([&] {
        stopThread=std::this_thread::get_id();
        CHECK(!map(p.vm,&slow,Base+2*Step,ArmSmmu4KRead,&slowHandle) && slowHandle);
    });
    while(!stopped)std::this_thread::yield();
    uint64_t iova=0;size_t bytes=0;unsigned permissions=0,before=physicalCalls;size_t held=0;bool maintained=false;
    OK(!p.vm.describe(handles[1],&iova,&bytes,&permissions) && iova==Base+Step && bytes==2*4096 && permissions==ArmSmmu4KRead);
    OK(!p.vm.holdJobs(handles,2,&held) && held==2 && own.deviceReferences()==2 && shared.deviceReferences()==2);
    OK(!p.vm.cleanForSubmission(&maintained) && maintained && physicalCalls>before);   /* the import published again */
    OK(!p.vm.requestDisplayRetire(handles,2,nullptr,0) && !p.vm.idle(handles[0]));
    uint64_t retire[2]={handles[0],handles[1]};
    OK(!p.vm.retireJobs(retire,2,0) && own.deviceReferences()==1 && shared.deviceReferences()==1 && p.vm.idle(handles[0]));
    OK(stopped && !released);   /* all of it while the map was still inside */
    OK(!native_adreno_meter_waits[Adreno830WaitVmRecords] && !native_adreno_meter_waits[Adreno830WaitVm]);
    released=true;mapper.join();stopThread=std::thread::id();
    OK(p.vm.maintainedCount()==2 && slow.deviceReferences()==1);

    /* 2. An unmap stopped in its TLB sync: its record is gone for the submit path at once. */
    stopped=false;released=false;stopInSync=true;
    std::thread unmapper([&] {stopThread=std::this_thread::get_id();CHECK(!p.vm.unmap(handles[1]));});
    while(!stopped)std::this_thread::yield();
    OK(p.vm.holdJobs(&handles[1],1,&held)==kIOReturnBadArgument && !held && shared.deviceReferences()==1);
    OK(p.vm.describe(handles[1],&iova,&bytes,&permissions)==kIOReturnBadArgument && !p.vm.idle(handles[1]));
    OK(!p.vm.holdJobs(handles,1,&held) && held==1);
    OK(stopped && !released);
    released=true;unmapper.join();stopThread=std::thread::id();stopInSync=false;
    OK(shared.deviceReferences()==0 && p.vm.maintainedCount()==1);
    /* holdJobs stops at the first refusal, *held the handles before it; retireJobs keeps what it could not retire. */
    uint64_t list[3]={handles[0],handles[1],slowHandle};
    OK(p.vm.holdJobs(list,3,&held)==kIOReturnBadArgument && held==1 && own.deviceReferences()==3);
    OK(p.vm.retireJobs(list,3,0)==2 && list[0]==handles[1] && list[1]==slowHandle);   /* own retired; the gone one and an unheld one stay */
    OK(own.deviceReferences()==2);
    uint64_t last[1]={handles[0]};
    OK(!p.vm.retireJobs(last,1,0) && own.deviceReferences()==1 && p.vm.unmap(handles[0])==kIOReturnSuccess);
    native_adreno_vm_now_us=nullptr;native_adreno_kopt=kopt;
    CHECK(!p.vm.unmap(slowHandle));
    CHECK(!own.release() && !shared.release() && !slow.release());
    down(p);
}

/* result_ is the VM's one last-operation slot: unmap cleared it before it took the table lock, racing a map inside its table
 * transaction and a reader of lastResult(). One map stopped in its table transaction while an unmap starts, and lastResult()
 * read beside maps and unmaps on another thread; every early return still clears it (a refused unmap, a detached VM). */
static void resultAccess()
{
    Paged p;
    CHECK(up(p)==kIOReturnSuccess);
    NativeAdrenoMemory own,slow;
    CHECK(!own.allocateUser(2*4096,40,2*4096,true));
    CHECK(!slow.importTask(Task,0x30000000,2*4096,40,2*4096));   /* an import: its publication is the map's stop point */
    uint64_t ownHandle=0;
    OK(!map(p.vm,&own,Base,3,&ownHandle) && ownHandle);
    OK(p.vm.lastResult().complete && p.vm.lastResult().completed_spans==own.spanCount());
    /* A refused unmap still clears the last result: no stale span count or completion. */
    OK(p.vm.unmap(ownHandle+100)==kIOReturnBadArgument && !p.vm.lastResult().complete && !p.vm.lastResult().completed_spans &&
       !p.vm.lastResult().operation && !p.vm.lastResult().quarantine);
    OK(!p.vm.unmap(ownHandle) && p.vm.lastResult().complete && p.vm.lastResult().completed_spans==own.spanCount());

    /* lastResult() read while another thread maps and unmaps. */
    std::atomic<bool> go{false},done{false};
    std::atomic<unsigned> reads{0},completes{0};
    std::atomic<uint64_t> spansRead{0};
    std::thread reader([&] {
        while(!go.load())std::this_thread::yield();
        do {
            const NativeAdrenoVmResult result=p.vm.lastResult();
            ++reads;if(result.complete)++completes;spansRead.fetch_add(result.completed_spans,std::memory_order_relaxed);
        } while(!done.load());
    });
    go=true;
    for(unsigned i=0;i<32;++i) {
        uint64_t handle=0;
        CHECK(!map(p.vm,&own,Base,3,&handle) && handle);
        CHECK(!p.vm.unmap(handle));
    }
    done=true;reader.join();
    OK(reads.load()>0 && completes.load()>0 && spansRead.load()>0 && p.vm.lastResult().complete &&
       p.vm.lastResult().completed_spans==own.spanCount());

    /* An unmap starting while a map is stopped in its table transaction (holding the VM lock): the unmap's result_ clear and
     * the map's result_ writes are the two sides of the race. */
    CHECK(!map(p.vm,&own,Base,3,&ownHandle) && ownHandle);
    uint64_t slowHandle=0;
    stopped=false;released=false;
    std::thread mapper([&] {
        stopThread=std::this_thread::get_id();
        CHECK(!map(p.vm,&slow,Base+Step,ArmSmmu4KRead,&slowHandle) && slowHandle);
    });
    while(!stopped)std::this_thread::yield();
    std::atomic<bool> started{false};
    IOReturn unmapped=kIOReturnSuccess;
    std::thread unmapper([&] {started=true;unmapped=p.vm.unmap(ownHandle);});
    while(!started.load())std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::microseconds(1000));   /* the clear runs before the waiter takes the lock */
    released=true;mapper.join();stopThread=std::thread::id();
    unmapper.join();
    OK(unmapped==kIOReturnSuccess && p.vm.lastResult().complete &&
       p.vm.lastResult().completed_spans==own.spanCount());

    CHECK(!p.vm.unmap(slowHandle));
    CHECK(!own.release() && !slow.release());
    down(p);
    /* The detached VM clears the last result on a refused unmap too, and says NotReady. */
    CHECK(p.vm.unmap(ownHandle)==kIOReturnNotReady && !p.vm.lastResult().complete && !p.vm.lastResult().completed_spans &&
          !p.vm.lastResult().operation && !p.vm.lastResult().quarantine);
    /* Detach freed the table lock: a refused unmap still clears result_ and lastResult() still reads it, so the two sides
     * race on a detached VM (and on one never attached). */
    std::atomic<bool> dgo{false},dstarted{false},ddone{false};
    std::atomic<unsigned> dreads{0},dclears{0};
    std::thread dreader([&] {
        while(!dgo.load())std::this_thread::yield();
        dstarted=true;
        do {
            const NativeAdrenoVmResult result=p.vm.lastResult();
            ++dreads;if(!result.complete && !result.completed_spans)++dclears;
        } while(!ddone.load());
    });
    dgo=true;
    while(!dstarted.load())std::this_thread::yield();
    for(unsigned i=0;i<4096;++i) CHECK(p.vm.unmap(ownHandle)==kIOReturnNotReady);
    ddone=true;dreader.join();
    OK(dreads.load()>0 && dclears.load()==dreads.load());
    OK(p.vm.lastResult().complete==false && !p.vm.lastResult().completed_spans && !p.vm.lastResult().operation &&
       !p.vm.lastResult().quarantine);
}

/* Everyone at once: submitters over a set of long-lived BOs and one BO that an unmapper keeps mapping again, mappers of their own BOs,
 * the tick's trim and the slot walks. */
static unsigned threads(unsigned rounds)
{
    Paged p;
    CHECK(up(p)==kIOReturnSuccess);
    constexpr unsigned Shared=8,Submitters=4,Mappers=2,Own=6,Least=32;   /* the submitters go on until both kinds of table work ran */
    std::unique_ptr<NativeAdrenoMemory[]> shared(new NativeAdrenoMemory[Shared]),own(new NativeAdrenoMemory[Mappers*Own]);
    uint64_t handles[Shared]={};
    for(unsigned i=0;i<Shared;++i) {
        CHECK(i&1?!shared[i].importTask(Task,0x20000000+i*0x100000,2*4096,40,2*4096):!shared[i].allocateUser(2*4096,40,2*4096,true));
        CHECK(!map(p.vm,&shared[i],Base+i*Step,i&1?ArmSmmu4KRead:3,&handles[i]));
    }
    for(unsigned i=0;i<Mappers*Own;++i)
        CHECK(i%3?!own[i].allocateUser(3*4096,40,3*4096,true):!own[i].importTask(Task,0x40000000+i*0x100000,3*4096,40,3*4096));
    NativeAdrenoMemory churn;
    CHECK(!churn.allocateUser(4096,40,4096,true));
    std::atomic<uint64_t> churnHandle{0};
    std::atomic<bool> working{true};
    std::atomic<unsigned> jobs{0},refusedHolds{0},unmaps{0},busy{0},maps{0};
    std::vector<std::thread> pool;
    for(unsigned t=0;t<Submitters;++t)pool.emplace_back([&,t] {
        std::mt19937 random(10+t);
        const auto limit=std::chrono::steady_clock::now()+std::chrono::seconds(60);
        for(unsigned round=0;round<rounds || ((unmaps<Least || maps<Least) && std::chrono::steady_clock::now()<limit);++round) {
            uint64_t list[Shared+1];size_t count=0;
            for(unsigned i=0;i<Shared;++i)if(random()&1)list[count++]=handles[i];
            const size_t steady=count;
            if(const uint64_t h=churnHandle.load())list[count++]=h;
            for(size_t i=0;i<count;++i) {
                uint64_t iova=0;size_t bytes=0;unsigned permissions=0;
                const IOReturn status=p.vm.describe(list[i],&iova,&bytes,&permissions);
                CHECK(i<steady?!status && bytes==2*4096:!status || status==kIOReturnBadArgument);   /* only the churned BO goes away */
            }
            size_t held=0;
            const IOReturn status=p.vm.holdJobs(list,count,&held);
            if(status) {CHECK(status==kIOReturnBadArgument && held==steady && count==steady+1);++refusedHolds;}
            CHECK(!p.vm.cleanForSubmission());
            CHECK(!p.vm.retireJobs(list,held,0));
            ++jobs;
        }
    });
    pool.emplace_back([&] {   /* the unmapper: the churned BO comes and goes; an unmap while it is held is Busy */
        while(working.load()) {
            uint64_t h=0;
            CHECK(!map(p.vm,&churn,Base+Shared*Step,3,&h));
            churnHandle=h;
            std::this_thread::yield();
            IOReturn status;
            while((status=p.vm.unmap(h))==kIOReturnBusy) {++busy;std::this_thread::yield();}
            CHECK(!status && churn.deviceReferences()==0);
            churnHandle.compare_exchange_strong(h,0);++unmaps;
        }
    });
    for(unsigned m=0;m<Mappers;++m)pool.emplace_back([&,m] {
        std::mt19937 random(50+m);
        uint64_t mine[Own]={};
        while(working.load()) {
            const unsigned i=random()%Own;
            NativeAdrenoMemory &bo=own[m*Own+i];
            if(mine[i]) {CHECK(!p.vm.unmap(mine[i]));mine[i]=0;continue;}
            CHECK(!map(p.vm,&bo,Base+UINT64_C(0x10000000)*(m+1)+i*Step,i%3?3:ArmSmmu4KRead,&mine[i]));++maps;
            std::this_thread::yield();
        }
        for(uint64_t h:mine)if(h)CHECK(!p.vm.unmap(h));
    });
    pool.emplace_back([&] {   /* the tick and the readers that walk the slots */
        unsigned spin=0;
        while(working.load()) {
            size_t retired=0;
            CHECK(!p.vm.trimTables(&retired));
            CHECK(p.vm.handleAt(Base+3*Step)==handles[3]);
            ArmSmmu4KPagedAuditResult audit{};   /* the whole tree against the records: they agree at every table-lock boundary */
            if(spin%8==0)CHECK(!p.vm.auditTables(&audit) && audit.why==ArmSmmu4KPagedAuditOk);
            (void)p.vm.maintainedCount();(void)p.vm.mappedBytes();
            if(++spin%16==0)std::this_thread::yield();
        }
    });
    for(unsigned t=0;t<Submitters;++t)pool[t].join();
    working=false;
    for(size_t t=Submitters;t<pool.size();++t)pool[t].join();
    for(unsigned i=0;i<Shared;++i)CHECK(shared[i].deviceReferences()==1 && !p.vm.unmap(handles[i]) && !shared[i].release());
    for(unsigned i=0;i<Mappers*Own;++i)CHECK(own[i].deviceReferences()==0 && !own[i].release());
    CHECK(churn.deviceReferences()==0 && !churn.release() && !p.vm.poisoned() && unmaps>=Least && maps>=Least);
    down(p);
    std::printf("%u submissions on %u threads beside %u maps, %u churned unmaps (%u Busy while held, %u holds refused once it went), "
        "the trim and the slot walks; ",jobs.load(),Submitters+Mappers+2,maps.load(),unmaps.load(),busy.load(),refusedHolds.load());
    return jobs;
}

int main(int argc,char **argv)
{
    const bool many=argc>1 && !std::strcmp(argv[1],"--threads");
    submitBesideTableWork();
    resultAccess();
    std::printf("PASS: VM locks (W-025): %u checks: a submission's describe, holds, maintenance, display request and retirement "
        "beside a map stopped in its table transaction, without a wait; an unmap stopped in its TLB sync already hid its record; ",checks);
    threads(many?4000:400);
    std::printf("every reference back\n");
    return 0;
}
