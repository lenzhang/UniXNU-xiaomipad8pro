/* SPDX-License-Identifier: MIT */
/* host-test: A830PowerState.cpp A830Recovery.cpp A830Smmu.cpp A830Dcvs.cpp platform/sm8750/Sm8750Tsens.c NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp NativeAdrenoSubmit.cpp
 * UniXNU-piano (2026-11-22, private 20261122-render/ANALYSIS.md "ONE change"; Linux msm recover_worker as the behaviour reference): the
 * replaying GPU recovery end to end on the host. The real A830Recovery orchestration (over A830PowerFakes' register model and
 * operation log) drives the real NativeAdrenoRing, NativeAdrenoVm and NativeAdrenoSubmit (over test_submit's software SMMU and CP
 * peers); the publish shell's begin / plan / replay / end and its per-connection fault counters (NativeAdrenoStatus) and per-name hang
 * rows (NativeAdrenoClientRecord, NativeAdrenoOpenRefusal) are modelled as NativeAdrenoPublish.cpp does them. Checked: the operation
 * order (no fault at the gate, the plan after the GMU is forced off, S6 at the restart fence, the replay after the interrupt restore),
 * the ring positions and words of every replayed job (its own fence in the framed fence, the context entry waiting for the fence
 * replayed before it), the fences (the culprit's passes at the restart, the others only as the CP completes them, the numbering goes
 * on), the per-client fault state (the culprit's connection alone; WindowServer's never), the culprit (the job at the final completed
 * fence + 1, after the CP moved on past the halt; none for a driver-own cause or with nothing in flight), the hold packet, repeated
 * hangs from the same culprit (its connection barred at NativeAdrenoHangLimit, its name never refused), a hang inside
 * a replayed job, the fallbacks to failing every job (poisoned, a kernel fence among them, no ring room), a replay the ring refuses
 * (final at S6.0x18), and the A/B switch (adreno830_recovery_set_replay(0): the old fail-all, WindowServer faulted). */
#include "A830PowerFakes.h"
#include "A830Qualification.h"
#include "A830Smmu.h"
#include "A830SmmuModel.h"
#include "AdrenoPM4.h"
#include "NativeAdrenoABI.h"
#include "NativeAdrenoDispatch.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoPublish.h"
#include <cstring>
#include <memory>

/* gpu-gap A/B's switches and counters (Adreno830Status.h): defined here, this test doubles Adreno830Status.cpp itself
 * (A830PowerFakes.h provides the status functions). Both switches off: today's behaviour. */
volatile uint32_t adreno830_ext_inflight=0;
volatile uint64_t adreno830_gap_event_wakes=0,adreno830_gap_slice_wakes=0,adreno830_gap_wait_max_us=0,adreno830_gap_irq_missed=0;
volatile uint32_t adreno830_gap_jobs_peak=0;

IOReturn NativeAdrenoQueryCpu4K(NativeAdrenoCpuState *out)
{CHECK(out);*out={};return kIOReturnSuccess;}
IOReturn NativeAdrenoMaintainOwnedPages(void *mapping,size_t bytes,NativeAdrenoCacheOperation op)
{
    CHECK(mapping && bytes && !(((uintptr_t)mapping|bytes)&4095));
    CHECK(op==NativeAdrenoClean || op==NativeAdrenoCleanInvalidate || op==NativeAdrenoInvalidate);
    ++fixture.cache_calls;
    return kIOReturnSuccess;
}
/* test_submit's doubles: the page attribute change and physical maintenance have no host equivalent (no host page is touched). */
IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans,size_t count,bool)
{return spans && count?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans,size_t count,uint32_t *reset)
{return spans && count && reset?kIOReturnSuccess:kIOReturnBadArgument;}
IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t physical,size_t bytes,NativeAdrenoCacheOperation op)
{
    if(!physical || !bytes || ((physical|bytes)&4095) || op>NativeAdrenoInvalidate)std::abort();
    ++fixture.physical_calls;fixture.physical_bytes+=bytes;return kIOReturnSuccess;
}

/* ---- test_submit's software SMMU and CP peers ------------------------------------------------------------------------------ */
#define SMMU_BYTES 0x40000
#define CB 0x22000
static uint32_t mmio[SMMU_BYTES/4];
static ArmSmmu4KIo smmuio;
static ArmSmmu4KStreamState streams;
static ArmSmmu4KStream routes[2]={{2,0},{4,1}};
static ArmSmmu4KStreamResult route_result;
static ArmSmmu4KContextConfig context;
static ArmSmmu4KContextImage context_image;
static int smmuCookie;
static int mread32(void *c,size_t at,uint32_t *v) {CHECK(c==&smmuCookie && at%4==0 && at<=SMMU_BYTES-4);*v=mmio[at/4];return 0;}
static int mread64(void *c,size_t at,uint64_t *v) {CHECK(c==&smmuCookie && at%8==0 && at<=SMMU_BYTES-8);std::memcpy(v,mmio+at/4,8);return 0;}
static int mwrite32(void *c,size_t at,uint32_t v) {CHECK(c==&smmuCookie && at%4==0 && at<=SMMU_BYTES-4);mmio[at/4]=v;return 0;}
static int mwrite64(void *c,size_t at,uint64_t v) {CHECK(c==&smmuCookie && at%8==0 && at<=SMMU_BYTES-8);std::memcpy(mmio+at/4,&v,8);return 0;}
static int mbarrier(void *c) {CHECK(c==&smmuCookie);return 0;}
struct CpPeer {
    std::vector<uint32_t> regs;
    unsigned publish=0,fail_publish=0;
    CpPeer():regs(0x10000,0){}
};
static CpPeer cp;
static uint64_t clockUs=0;
static int cwrite(void *c,uint32_t reg,uint32_t v)
{
    CHECK(c==&cp && reg<cp.regs.size());
    cp.regs[reg]=v;
    return 0;
}
static int cread(void *c,uint32_t reg,uint32_t *v) {CHECK(c==&cp && v && reg<cp.regs.size());*v=cp.regs[reg];return 0;}
static int cbarrier(void *c) {CHECK(c==&cp);return 0;}
static int cpublish(void *c,const volatile uint32_t *w,size_t bytes)
{CHECK(c==&cp && w && bytes && bytes<=32768 && !(bytes&3));++cp.publish;return cp.publish==cp.fail_publish;}
static int cacquire(void *c,volatile uint32_t *w,size_t bytes) {CHECK(c==&cp && w && bytes>=8 && bytes<=4096);return 0;}
static uint64_t cnow(void *c) {CHECK(c==&cp);return clockUs;}
static int cidle(void *c) {CHECK(c==&cp);clockUs+=1000;return 0;}
static uint32_t ringmem[8192],fencemem[1024];
static uint32_t replayStore[NativeAdrenoSubmitReplayStoreWords];   /* the publish shell's heap store (native_adreno_publish) */
static NativeAdrenoRingIo ringio{&cp,cwrite,cread,cbarrier,nullptr,nullptr,nullptr};
static NativeAdrenoRingCache ringcache{&cp,cpublish,cacquire};
static NativeAdrenoRingClock ringclock{&cp,cnow,cidle};
enum : uint64_t {RingIova=0x100000,MemptrsIova=0x108000,BufferIova=0x800000};
enum : uint32_t {Wptr=0x0807};

struct World {
    NativeAdrenoMemory tables,object;
    ArmSmmu4KLiveArena arena;
    ArmSmmu4KLiveState state{};
    ArmSmmu4KLiveVisibility visibility;
    NativeAdrenoVm vm;
    NativeAdrenoRing ring;
    NativeAdrenoSubmit submit;
    uint64_t handle=0;
};
static World *W;
static IOReturn expose(World &p)
{
    std::memset(mmio,0,sizeof(mmio));streams=ArmSmmu4KStreamState{};
    smmuio=ArmSmmu4KIo{&smmuCookie,SMMU_BYTES,mread32,mread64,mwrite32,mwrite64,mbarrier};
    mmio[0x20/4]=(1u<<30)|(1u<<27)|(4u<<9)|8;
    mmio[0x24/4]=0x40000010;mmio[0x28/4]=0x1433;mmio[0]=0x436;
    for(unsigned i=0;i<8;++i)mmio[(0xc00+4*i)/4]=0x20000;
    mmio[0x800/4]=1u<<31|9;mmio[0xc00/4]=3;
    cp=CpPeer{};clockUs=0;
    std::memset(ringmem,0xef,sizeof(ringmem));std::memset(fencemem,0,sizeof(fencemem));
    if(p.tables.allocate(32*4096,40,true,32*4096))return kIOReturnNoMemory;
    if(NativeAdrenoPrepareSmmuMemory(&p.tables,32,40,0x800000,65536,0,16,&p.arena,&p.state,&p.visibility))return kIOReturnBadArgument;
    context=ArmSmmu4KContextConfig{};
    context.lower=&p.arena.config;context.lower_tables=&p.state.tables;context.id0=mmio[0x20/4];context.id2=mmio[0x28/4];
    context.asid=1;context.coherent_walk=1;context.stall_on_fault=0;context.continue_after_fault=1;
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
    if(p.vm.map(&p.object,0,BufferIova,3,0,2,&p.handle))return kIOReturnBadArgument;
    if(p.ring.attach(&ringio,&ringcache,ringmem,sizeof(ringmem),RingIova,fencemem,sizeof(fencemem),MemptrsIova))return kIOReturnBadArgument;
    if(const IOReturn r=p.submit.attach(&p.vm,&p.ring))return r;
    std::memset(replayStore,0xa5,sizeof(replayStore));
    return p.submit.attachReplayStore(replayStore,NativeAdrenoSubmitReplayStoreWords);
}
/* The CP finished everything up to fence (BR and BV) and consumed the ring up to rptr. */
static void complete(uint32_t fence,uint32_t rptr) {fencemem[1]=fence;fencemem[3]=fence;fencemem[0]=rptr;}

/* ---- the publish shell, as NativeAdrenoPublish.cpp does it ------------------------------------------------------------------- */
static A830PowerState gPower;
static A830Recovery gRecovery;
static const char *const kRenderServer="WindowServer";
enum : uint32_t {WS=0,HOG=3,BENCH=7};
static uint32_t queueOf(uint32_t range) {return range*NativeAdrenoSubmitRangeQueues;}
static uint32_t contextOf(uint32_t range) {return range==WS?5:range==HOG?8:range==BENCH?9:20+range;}
constexpr uint32_t KernelContext=99;
constexpr uint32_t ShellRanges=32;   /* the places this shell can fill */
struct Shell {
    NativeAdrenoStatus kernel;
    NativeAdrenoStatus status[ShellRanges];
    const char *names[ShellRanges]{};
    NativeAdrenoClientRecord records[8]{};
    NativeAdrenoSubmitPlan plan{};
    NativeAdrenoRanges orphans;
    bool replaying=false,lost=false;
    unsigned begins=0,beginsReplay=0,plans=0,replays=0;
    NativeAdrenoClientRecord *record(const char *name)
    {
        for(auto &r:records) {if(r.name[0] && NativeAdrenoClientRecordIs(r,name))return &r;}
        for(auto &r:records)if(!r.name[0]) {std::strncpy(r.name,name,sizeof r.name-1);return &r;}
        return nullptr;
    }
    /* NativeAdrenoPublish.cpp chargeCulpritLocked: a client other than the render server gets one hang against its name. */
    void charge(bool chargeCulprit,uint32_t culprit)
    {
        if(!chargeCulprit || culprit>=ShellRanges || !names[culprit] || !std::strcmp(names[culprit],kRenderServer))return;
        if(NativeAdrenoClientRecord *r=record(names[culprit]))++r->hangs;
    }
    void fault(const NativeAdrenoRanges &ranges)
    {
        ranges.each([&](uint32_t s) {status[s].pauseForRecovery();});
    }
    /* native_adreno_new_user_client's policy for a name (no cap, no loss here unless lost). */
    IOReturn open(const char *)
    {
        return NativeAdrenoOpenRefusal(lost,0,0);
    }
    uint64_t faults(uint32_t range) const {return status[range].faults();}
} gShell;
static uint32_t opFailInflightW(void *) {gOps.hit("failInflight");return W->ring.outstanding();}
static void opGateW(void *,uint8_t gate,uint8_t cause)
{
    gOps.gates.push_back(gate);gOps.gateCauses.push_back(cause);gOps.hit("gate:"+std::to_string(gate));
    if(gate==A830GateRecovering) {
        NativeAdrenoRanges ranges;uint32_t oldest=UINT32_MAX;
        CHECK(W->submit.halt(&ranges,&oldest)==kIOReturnSuccess);
        gShell.replaying=gRecovery.replaying();
        if(gShell.replaying)++gShell.beginsReplay;
        else {
            /* native_adreno_recovery_begin: whoever had a job in flight is faulted, whatever the cause. */
            ++gShell.begins;
            gShell.charge(A830FaultBlamesClient(cause),oldest);
            gShell.fault(ranges);
        }
    } else if(gate==A830GateOpen) {
        if(!gShell.replaying) {NativeAdrenoRanges abandoned;CHECK(W->submit.recover(&abandoned)==kIOReturnSuccess);}
        for(uint32_t range=0;range<ShellRanges;++range) {
            auto &s=gShell.status[range];
            s.noteSuspend();
            if(!gShell.orphans.has(range))s.revive();
        }
        gShell.kernel.revive();
        W->submit.resume();
        gShell.lost=false;
        gShell.replaying=false;
    } else {
        for(uint32_t range=0;range<ShellRanges;++range) {
            gShell.status[range].loseContext();
            W->submit.cancelContext(contextOf(range));
        }   /* native_adreno_device_lost */
        gShell.kernel.loseContext();
        W->submit.cancelContext(KernelContext);
        gShell.lost=true;gShell.replaying=false;
    }
}
static uint32_t opPlanW(void *,uint8_t cause,uint32_t *restart)
{
    gOps.hit("plan");
    *restart=W->ring.lastSubmitted();
    NativeAdrenoSubmitPlan p{};
    const bool blame=A830FaultBlamesClient(cause) && !gShell.lost;
    CHECK(W->submit.plan(blame,&p,gRecovery.snapshot().clientExitFaultFence())==kIOReturnSuccess);
    *restart=p.restart;
    gShell.plan=p;++gShell.plans;
    gShell.charge(blame,p.culprit_fence?p.culprit_range:UINT32_MAX);
    if(p.culprit_fence && p.culprit_context!=KernelContext && p.culprit_range!=WS &&
       gShell.status[p.culprit_range].noteHang(gEnv.now/1000))W->submit.cancelContext(p.culprit_context);
    if(p.mode==NativeAdrenoSubmitPlanFailAll && !gShell.lost)return A830RecoveryPlanUnavailable;
    if(!gShell.lost && p.culprit_fence) {
        if(p.culprit_context==KernelContext)gShell.kernel.pauseForRecovery();
        else {
            CHECK(p.culprit_context==contextOf(p.culprit_range));
            gShell.status[p.culprit_range].pauseForRecovery();
        }
    }
    return p.failed;
}
static IOReturn opReplayW(void *,uint32_t *replayed)
{
    gOps.hit("replay");++gShell.replays;
    return W->submit.replay(replayed);
}
/* opCpStart's work on the ring: recover at the restart fence, then start the CP. */
static IOReturn opCpStartW(void *,uint32_t fence,uint16_t *step)
{
    gOps.fence=fence;
    const IOReturn r=gOps.hit("cpStart");
    if(r) {*step=gOps.failStep;return r;}
    uint32_t last=0;
    CHECK(W->ring.recover(&last,&fence)==kIOReturnSuccess && last==W->ring.lastSubmitted());
    return kIOReturnSuccess;
}
static uint32_t opLastSubmittedW(void *) {return W->ring.lastSubmitted();}
static uint32_t opRetiredW(void *) {return fencemem[1];}
static A830PowerOps powerOps()
{
    A830PowerOps ops=gPowerOps;
    ops.cpStart=opCpStartW;ops.lastSubmitted=opLastSubmittedW;ops.retired=opRetiredW;
    return ops;
}
static A830IbState bvIbs;
static uint32_t gpuFaultStatus;
static void snapshotW(void *context,A830HangSnapshot *snapshot)
{
    gRecoveryOps.snapshot(context,snapshot);
    snapshot->smmuFsr[0]=gpuFaultStatus;
}

static IOReturn readPipeW(void *context,uint8_t pipe,uint32_t reg,uint32_t *value)
{
    if(pipe!=A8XX_PIPE_BV)return gRecoveryOps.readPipe(context,pipe,reg,value);
    switch(reg) {
    case A8XX_CP_IB1_BASE: *value=uint32_t(bvIbs.ib1Base);break;
    case A8XX_CP_IB1_BASE_HI: *value=uint32_t(bvIbs.ib1Base>>32);break;
    case A8XX_CP_IB1_REM_SIZE: *value=bvIbs.ib1Rem;break;
    case A8XX_CP_IB2_BASE: *value=uint32_t(bvIbs.ib2Base);break;
    case A8XX_CP_IB2_BASE_HI: *value=uint32_t(bvIbs.ib2Base>>32);break;
    case A8XX_CP_IB2_REM_SIZE: *value=bvIbs.ib2Rem;break;
    default: return kIOReturnBadArgument;
    }
    return kIOReturnSuccess;
}
static const A830RecoveryOps kReplayOps={nullptr,opFailInflightW,opGateW,gRecoveryOps.fenceSignal,gRecoveryOps.irqRestore,
    readPipeW,snapshotW,opPlanW,opReplayW,nullptr,nullptr,nullptr,nullptr,
    [](void *) {return W->submit.hasCancelledJobs();}};

struct ReplaySmmuCx {
    A830SmmuModel model;
    A830SmmuHostPlatform irq;
    A830Smmu smmu;

    static IOReturn powerOff(void *context,uint32_t *warnings)
    {
        auto &cx=*static_cast<ReplaySmmuCx *>(context);
        cx.smmu.suspendFaults();
        CHECK(!cx.irq.lines[0].enabled && !cx.irq.lines[1].enabled && cx.model.terminate_resumes==1);
        cx.model.powered=false;
        cx.irq.deliverPending(710);
        cx.irq.deliverPending(712);
        return opPowerOff(nullptr,warnings);
    }
    static IOReturn powerOn(void *context)
    {
        auto &cx=*static_cast<ReplaySmmuCx *>(context);
        CHECK(!cx.model.powered && !cx.irq.lines[0].enabled && !cx.irq.lines[1].enabled);
        cx.model.boot(51);
        return opPowerOn(nullptr);
    }
    static IOReturn restore(void *context)
    {
        auto &cx=*static_cast<ReplaySmmuCx *>(context);
        CHECK(!cx.irq.lines[0].enabled && !cx.irq.lines[1].enabled);
        cx.irq.deliverPending(710);  // A pending primary callback must ignore the cold register contents.
        cx.irq.deliverPending(712);
        CHECK(cx.smmu.irqCount(0)==0 && cx.smmu.irqCount(2)==0);
        return opSmmu(nullptr)?kIOReturnIOError:cx.smmu.restore();
    }
};

/* A fresh world: WindowServer (range 0, context 5), the hog (range 3, context 8), the innocent bench (range 7, context 9). */
static void boot(bool replay=true,uint32_t watchdogMs=A830InstalledWatchdogMs,ReplaySmmuCx *cx=nullptr)
{
    resetAll();
    bvIbs={};
    gpuFaultStatus=0;
    delete W;W=new World;
    CHECK(expose(*W)==kIOReturnSuccess);
    gShell=Shell{};
    gShell.names[WS]=kRenderServer;gShell.names[HOG]="PianoGpuHog";gShell.names[BENCH]="PianoGpuBench";
    A830PowerOps ops=powerOps();
    if(cx) {
        ops.context=cx;
        ops.prepareCxCollapse=[](void *) {return gOps.hit("prepareCxCollapse");};
        ops.cxPowerOn=ReplaySmmuCx::powerOn;
        ops.cxPowerOff=ReplaySmmuCx::powerOff;
        ops.smmuRestore=ReplaySmmuCx::restore;
    }
    CHECK(gPower.init(A830PowerConfig{},gIo,gPowerEnv,ops)==kIOReturnSuccess);
    A830RecoveryConfig config;config.replay=replay;config.watchdogLimitMs=watchdogMs;
    CHECK(gRecovery.init(config,gIo,gPowerEnv,ops,kReplayOps,&gPower)==kIOReturnSuccess);
    gPower.start(4,3);
    gHw.at(A830PowerWinGpu,G(A8XX_RBBM_STATUS))=0x00800004u;
    adreno830_recovery_set_replay(1);
}
/* One job of range r: n IBs of 256 bytes at BufferIova + 256 * k. */
static uint32_t submitJob(uint32_t range,uint32_t n=1,IOReturn want=kIOReturnSuccess,uint32_t queue=0)
{
    NativeAdrenoSubmitBuffer buffers[NativeAdrenoSubmitMaxBuffers];
    for(uint32_t i=0;i<n;++i)buffers[i]={W->handle,BufferIova+256u*(i%32),256};
    uint32_t fence=0;
    CHECK(W->submit.submit(buffers,n,queueOf(range)+queue,&fence,nullptr,contextOf(range),
                           range==WS?NativeAdrenoRingSourceRender:NativeAdrenoRingSourceExternal,
#ifdef ADRENO830_MACOS
                           nullptr,
#endif
                           &gShell.status[range])==want);
    return fence;
}
static uint32_t wptr() {return cp.regs[Wptr];}
static void later() {gEnv.now+=31ull*1000000000;}   /* outside the "3rd within 60 s" window of the previous recovery */
/* The framed submission at ring index at: n IBs (the hold first when held), its fence in the scratch write and the BR timestamp, the
 * context entry (reset) waiting for waitFor; returns the index after it. */
static uint32_t checkFramed(uint32_t at,bool reset,uint32_t n,uint32_t seq,uint32_t waitFor,bool held=false,uint64_t iova=BufferIova)
{
    if(reset) {
        CHECK((ringmem[at+2]>>16&0x7fu)==0x14 && (ringmem[at+2]&0x3fffu)==4);   /* CP_WAIT_TIMESTAMP on the memptrs fence */
        CHECK(ringmem[at+3]==0 && ringmem[at+4]==uint32_t(MemptrsIova+4) && ringmem[at+6]==waitFor);
    }
    uint32_t user=at+NativeAdrenoRingPrologueWords+(reset?NativeAdrenoRingResetWords+NativeAdrenoRingBarrierWords:0);
    if(held) {
        CHECK((ringmem[user]>>16&0x7fu)==0x14 && (ringmem[user]&0x3fffu)==4);   /* the hold: CP_WAIT_TIMESTAMP ... */
        CHECK(ringmem[user+1]==0 && ringmem[user+2]==uint32_t(uint64_t(MemptrsIova)+NativeAdrenoSubmitHoldOffset) && ringmem[user+3]==0 &&
              ringmem[user+4]==1);   /* ... for >= 1 on a word nothing writes */
        CHECK(fencemem[NativeAdrenoSubmitHoldOffset/4]==0);
        user+=NativeAdrenoSubmitHoldWords;
    }
    for(uint32_t i=0;i<n;++i) {
        CHECK((ringmem[user+4*i]>>16&0x7fu)==0x3f && ringmem[user+4*i+1]==uint32_t(iova+256u*(i%32)) && ringmem[user+4*i+3]==64);
    }
    const uint32_t fence=user+4*n;
    CHECK(ringmem[fence+1]==seq && ringmem[fence+26]==seq);
    return fence+NativeAdrenoRingFramedFenceWords;
}

static void testSharedBackingAcrossIssueAndRecovery()
{
    boot();
    constexpr uint64_t writerIova=BufferIova+0x4000,readerIova=BufferIova+0x8000;
    constexpr uint64_t writerAddress=0x20000000,readerAddress=0x30000000;
    const uint64_t sharedPage=fixture.next_physical;
    const unsigned importCount=fixture.imports_live;
    NativeAdrenoMemory writerBacking,readerBacking;
    fixture.task_range={reinterpret_cast<task_t>(0x77),writerAddress,sharedPage};
    CHECK(!writerBacking.importTask(fixture.task_range.task,writerAddress,4096,40,4096));
    fixture.task_range={reinterpret_cast<task_t>(0x88),readerAddress,sharedPage};
    CHECK(!readerBacking.importTask(fixture.task_range.task,readerAddress,4096,40,4096));
    fixture.task_range={};
    CHECK(writerBacking.spans()[0].physical==readerBacking.spans()[0].physical);
    uint64_t writerHandle=0,readerHandle=0;
    CHECK(!W->vm.map(&writerBacking,0,writerIova,3,0,2,&writerHandle));
    CHECK(!W->vm.map(&readerBacking,0,readerIova,3,0,2,&readerHandle));
    const NativeAdrenoSubmitBuffer writerView{writerHandle,writerIova,256};
    const NativeAdrenoSubmitBuffer reader{readerHandle,readerIova,256};
    const auto issue=[&](const NativeAdrenoSubmitBuffer &view,uint32_t range) {
        uint32_t fence=0;
        CHECK(!W->submit.submit(&view,1,queueOf(range),&fence,nullptr,contextOf(range)));
        return fence;
    };

    const uint32_t prefix=issue(writerView,HOG);
    const uint32_t beforeAt=wptr();
    const uint32_t before=issue(reader,WS);
    CHECK(before==prefix+1 && wptr()==checkFramed(beforeAt,true,1,before,prefix,false,readerIova));
    complete(before,wptr());
    CHECK(!W->submit.retireCompleted());

    const uint32_t writer=issue(writerView,HOG);
    const uint32_t readerAt=wptr();
    const uint32_t after=issue(reader,WS);
    CHECK(writer==before+1 && after==writer+1);
    CHECK(wptr()==checkFramed(readerAt,true,1,after,writer,false,readerIova));
    CHECK(W->vm.unmap(writerHandle)==kIOReturnBusy && W->vm.unmap(readerHandle)==kIOReturnBusy);
    CHECK(!gRecovery.recover(A830FaultWatchdog,0));
    CHECK(gShell.plan.culprit_fence==writer && gShell.plan.first_replay==after && gShell.plan.replay_jobs==1);
    CHECK(wptr()==checkFramed(0,true,1,after,writer,false,readerIova));
    CHECK(W->submit.wait(writer,&ringclock,0)==NativeAdrenoAbiFenceDiscarded);
    CHECK(W->submit.wait(after,&ringclock,0)==kIOReturnTimeout);
    CHECK(!W->vm.unmap(writerHandle) && !writerBacking.release());
    CHECK(W->vm.unmap(readerHandle)==kIOReturnBusy && readerBacking.release()==kIOReturnBusy);
    CHECK(readerBacking.deviceReferences()==2 && fixture.imports_live==importCount+1);
    complete(after,wptr());
    CHECK(!W->submit.wait(after,&ringclock,0) && !W->vm.unmap(readerHandle));
    CHECK(!readerBacking.release() && fixture.imports_live==importCount);
}

/* The mic-ns3b case, fixed: a hang in the hog's job while WindowServer and the bench have work behind it. */
static void testReplay()
{
    boot();
    const uint32_t f1=submitJob(WS);                                  /* 1: done before the hang */
    CHECK(W->submit.armHold(NativeAdrenoRangeBit(HOG))==kIOReturnSuccess && W->submit.holdArmed()==NativeAdrenoRangeBit(HOG));
    const uint32_t hogAt=wptr();
    const uint32_t f2=submitJob(HOG,2);                               /* 2: the CP stops in it */
    CHECK(!W->submit.holdArmed() && W->submit.heldFence()==f2 && W->submit.stats().holds==1);
    checkFramed(hogAt,true,2,f2,f1,true);
    const uint32_t f3=submitJob(WS,3),f4=submitJob(BENCH),f5=submitJob(WS);   /* 3, 4, 5 behind it */
    CHECK(f1==1 && f2==2 && f3==3 && f4==4 && f5==5 && W->object.deviceReferences()==6);
    complete(f1,0);
    const uint64_t wsBefore=gShell.faults(WS);
    CHECK(gRecovery.recover(A830FaultWatchdog,0x7E57)==kIOReturnSuccess);
    /* Order: nobody faulted at the gate, no failInflight; the plan after the GMU is off; S6 at the culprit's fence; the replay after
     * the fence signal and the interrupt restore, before the gate opens. */
    std::vector<std::string> ops;
    for(const auto &c:gOps.calls)if(c!="readPipe")ops.push_back(c);
    const std::vector<std::string> expected={"gate:1","snapshot","gmuForceOff","plan","gmuStart","cpStart","secureResume","irq:27:on",
                                             "fenceSignal","irqRestore","replay","gate:0"};
    CHECK(ops==expected && gShell.begins==0 && gShell.beginsReplay==1);
    CHECK(gOps.fence==f2 && fencemem[1]==f2 && fencemem[3]==f2);
    /* Plan: the culprit is the hog's job (done + 1), its connection alone is faulted, the others are replayed. */
    const NativeAdrenoSubmitPlan &p=gShell.plan;
    CHECK(p.mode==NativeAdrenoSubmitPlanReplay && p.done==f1 && p.issued==f5 && p.restart==f2 && p.culprit_range==HOG &&
          p.culprit_fence==f2 && p.fault_ranges==NativeAdrenoRangeBit(HOG) && p.failed==1);
    CHECK(p.replay_jobs==3 && p.replay_ranges==(NativeAdrenoRangeBit(WS)|NativeAdrenoRangeBit(BENCH)) && p.replay_ranges.jobs(WS)==2 &&
          p.replay_ranges.jobs(BENCH)==1 && p.first_replay==f3 && p.last_replay==f5);
    CHECK(gShell.faults(HOG)==1 && gShell.faults(WS)==wsBefore && gShell.faults(BENCH)==0);
    CHECK(gShell.records[0].hangs==1 && NativeAdrenoClientRecordIs(gShell.records[0],"PianoGpuHog"));
    /* Ring: the numbering did not move; each replayed job at its place with its own fence, a context entry for the first and at each
     * change of client, waiting for the fence before it (the restart, then the jobs replayed). */
    CHECK(W->ring.lastSubmitted()==f5 && W->ring.replays()==3);
    uint32_t at=checkFramed(0,true,3,f3,f2);
    at=checkFramed(at,true,1,f4,f3);
    at=checkFramed(at,true,1,f5,f4);
    CHECK(wptr()==at);
    /* Fences: the culprit's passed at the restart (its waiter wakes to its fault, its references went); the others wait for the CP. */
    CHECK(!W->submit.completed(f2) && !W->submit.completed(f3) && W->object.deviceReferences()==4);
    CHECK(W->submit.wait(f1,&ringclock,0,&gShell.status[WS])==kIOReturnSuccess);
    CHECK(W->submit.wait(f2,&ringclock,0,&gShell.status[HOG])==NativeAdrenoAbiFenceDiscarded);
    CHECK(W->submit.wait(f3,&ringclock,0)==kIOReturnTimeout && W->submit.outstanding()==3);
    const NativeAdrenoSubmitStats s=W->submit.stats();
    CHECK(s.replayed==3 && s.skipped==1 && s.abandoned==0 && s.fallbacks==0);
    CHECK(gRecovery.stats().replayRecoveries==1 && gRecovery.stats().jobsReplayed==3 && gRecovery.stats().jobsFailed==1 &&
          gRecovery.stats().recoveries==1 && !gRecovery.lost());
    /* The CP runs the replayed jobs: WindowServer's frames complete with their own fences. */
    complete(f3,0);
    CHECK(W->submit.wait(f3,&ringclock,0)==kIOReturnSuccess && W->object.deviceReferences()==3);
    complete(f5,at);
    CHECK(W->submit.waitAll(&ringclock,1000)==kIOReturnSuccess && W->submit.outstanding()==0 && W->object.deviceReferences()==1);
    /* Submissions go on, the numbering continues, and the next job from WindowServer's context has no context entry. */
    const uint32_t f6=submitJob(WS);
    CHECK(f6==f5+1 && wptr()==checkFramed(at,false,1,f6,0));
    complete(f6,wptr());
    CHECK(W->submit.waitAll(&ringclock,1000)==kIOReturnSuccess);
    CHECK(gShell.faults(WS)==wsBefore && gShell.status[WS].suspends()==1);
}

/* The places of the aperture each build runs with. */
#ifdef ADRENO830_MACOS
static const NativeAdrenoPlaceMap places(UINT64_C(1)<<48);
#else
static const NativeAdrenoPlaceMap places(UINT64_C(16)<<30);
#endif
static uint64_t windowOf(unsigned place) {return places.window(place).start;}
constexpr uint64_t Outside=0x7c90000000;   /* in no place's window in either build */
static bool containPageFault(const A830SmmuFault &sample)
{
    uint32_t counts[NativeAdrenoFaultVerdicts]{};
    const unsigned farSlot=NativeAdrenoFaultNote(places,&W->submit,sample.far,sample.completed,sample.issued,
        sample.sampled && !sample.polled,counts);
    if(farSlot!=NativeAdrenoNoPlace) {
        gShell.status[farSlot].noteFault();
        return false;
    }
    if(!sample.sampled || sample.completed==sample.issued)return false;
    struct Fault {const A830SmmuFault &sample;unsigned farSlot;};
    Fault fault{sample,farSlot};
    return gRecovery.recoverPageFault(sample.far,sample.recoveries,&fault,[](void *context,const uint64_t (&ibs)[4],bool idleIbs) {
        const auto &fault=*static_cast<Fault *>(context);
        unsigned owner=NativeAdrenoFaultIbSlot(places,fault.farSlot,ibs);
        const uint32_t single=idleIbs?W->submit.singleInFlightContext(fault.sample.completed,fault.sample.issued,owner):0;
        return owner!=NativeAdrenoNoPlace && (!idleIbs || single==contextOf(owner)) &&
            W->submit.cancelFaultedContext(contextOf(owner),fault.sample.completed,fault.sample.issued,gShell.status[owner]);
    });
}

static void testPageFaultIbOwner()
{
    constexpr unsigned FaultSlot=12;
    constexpr uint64_t outside=Outside;
    CHECK(places.at(outside)==NativeAdrenoNoPlace);
    const auto writeBrIbs=[](uint64_t ib1,uint64_t ib2) {
        gPipeRegs[A8XX_CP_IB1_BASE]=uint32_t(ib1);
        gPipeRegs[A8XX_CP_IB1_BASE_HI]=uint32_t(ib1>>32);
        gPipeRegs[A8XX_CP_IB1_REM_SIZE]=ib1?7022:0;
        gPipeRegs[A8XX_CP_IB2_BASE]=uint32_t(ib2);
        gPipeRegs[A8XX_CP_IB2_BASE_HI]=uint32_t(ib2>>32);
        gPipeRegs[A8XX_CP_IB2_REM_SIZE]=ib2?2336:0;
    };
    const auto pageFault=[&](uint64_t far,uint32_t completed,uint32_t issued,uint32_t recoveries=0) {
        A830SmmuFault sample{};
        sample.far=far;sample.completed=completed;sample.issued=issued;sample.recoveries=recoveries;
        sample.sampled=sample.polled=1;
        return containPageFault(sample);
    };

    boot(false);
    const uint32_t render=submitJob(WS),owner=submitJob(FaultSlot),peer=submitJob(BENCH);
    writeBrIbs(windowOf(FaultSlot)+0x2c40000,windowOf(FaultSlot)+0x91393c);
    bvIbs={windowOf(WS),0,0,0}; // BV left an inactive IB base from an earlier job.
    CHECK(!pageFault(outside,0,render)); // The candidate had yet to submit at the sampled fence.
    gRecovery.report(A830FaultWatchdog,0);
    CHECK(pageFault(outside,0,peer));
    CHECK(gRecovery.stats().lastCause==A830FaultPageFault && !gRecovery.pending() && !gRecovery.lost());
    CHECK(gRecovery.pageFaultRecovers()==1 && gRecovery.pageFaultChargedSingle()==0);
    CHECK(render<owner && owner<peer && !gShell.status[FaultSlot].recoveryPending() && gShell.faults(FaultSlot)==1);
    CHECK(!gShell.faults(WS) && !gShell.faults(BENCH) && gShell.plan.failed==1 && gShell.plan.replay_jobs==2);
    CHECK(W->submit.wait(owner,&ringclock,0,&gShell.status[FaultSlot])==NativeAdrenoAbiFenceDiscarded);
    CHECK(W->submit.wait(render,&ringclock,0,&gShell.status[WS])==kIOReturnTimeout);
    writeBrIbs(windowOf(WS),0);
    CHECK(!pageFault(outside,0,peer)); // A queued record predating the reset cannot charge the replayed owner.
    complete(peer,wptr());
    CHECK(!W->submit.wait(render,&ringclock,0,&gShell.status[WS]));
    CHECK(!W->submit.wait(peer,&ringclock,0,&gShell.status[BENCH]));
    CHECK(!gShell.faults(WS) && !gShell.faults(BENCH) && submitJob(WS)==peer+1);

    boot();
    submitJob(FaultSlot);
    const uint32_t issued=submitJob(WS);
    writeBrIbs(windowOf(FaultSlot),0);
    bvIbs={0,windowOf(WS),0,1};
    CHECK(!pageFault(outside,0,issued) && !gRecovery.pending() && !W->submit.hasCancelledJobs());
    writeBrIbs(0,0);
    bvIbs={};
    CHECK(!pageFault(outside,0,issued) && !gShell.faults(FaultSlot) && !gShell.faults(WS));
    gOps.fail["gmuStart"]=kIOReturnTimeout;
    gRecovery.report(A830FaultWatchdog,0);
    CHECK(gRecovery.runPending()==kIOReturnTimeout && gRecovery.lost());
    CHECK(gRecovery.stats().lastCause==A830FaultWatchdog && gShell.status[WS].contextLost());

    boot();
    const uint32_t renderDone=submitJob(WS);
    const uint32_t faultIssued=submitJob(FaultSlot);
    writeBrIbs(windowOf(FaultSlot),0);
    CHECK(!pageFault(windowOf(WS),0,faultIssued));
    CHECK(gShell.faults(WS)==1 && !gShell.status[WS].contextLost() && !gShell.faults(FaultSlot));
    complete(renderDone,0);
    CHECK(!pageFault(outside,0,faultIssued)); // A completed fence advanced since discovery.
    CHECK(!W->submit.hasCancelledJobs() && !gRecovery.stats().recoveries);
}

static void testPageFaultIdleIbs()
{
    const uint64_t wsBase=windowOf(WS)+0x8000000;
    for(bool twoClients:{false,true}) {
        boot();
        const uint32_t done=submitJob(BENCH);
        complete(done,wptr());
        const uint32_t frame=submitJob(WS);
        const uint32_t issued=twoClients?submitJob(BENCH):frame;
        A830SmmuFault sample{};
        sample.far=Outside+0x2340000;sample.fsr=0x402;sample.fsynr0=0xa0000;sample.fsynr1=3;
        sample.sampled=sample.polled=1;sample.completed=done;sample.issued=issued;
        gpuFaultStatus=sample.fsr;
        gHw.at(A830PowerWinGpu,G(A8XX_UCHE_CLIENT_PF))=0x81;   // BR_SP
        // Both pipes retain IB addresses, including one from the already retired client.
        gPipeRegs[A8XX_CP_IB1_BASE]=uint32_t(wsBase+0x9ff8);
        gPipeRegs[A8XX_CP_IB1_BASE_HI]=uint32_t(wsBase>>32);
        gPipeRegs[A8XX_CP_IB1_REM_SIZE]=0;
        gPipeRegs[A8XX_CP_IB2_BASE]=uint32_t(wsBase+0xeb000);
        gPipeRegs[A8XX_CP_IB2_BASE_HI]=uint32_t(wsBase>>32);
        gPipeRegs[A8XX_CP_IB2_REM_SIZE]=0;
        bvIbs={windowOf(BENCH)+0xebff8,0,0,0};
        const uint64_t begin=gEnv.now;
        CHECK(!gRecovery.watchdogTick(begin));

        if(twoClients) {
            CHECK(!containPageFault(sample) && gStatus.recovering.empty() && !gRecovery.pending());
            CHECK(!gShell.faults(WS) && !gShell.faults(BENCH) && !W->submit.hasCancelledJobs());
            CHECK(gRecovery.recoverEvents()==0 && gRecovery.pageFaultChargedSingle()==0);
            for(uint64_t ms=500;ms<2000;ms+=500)
                CHECK(!gRecovery.watchdogTick(gEnv.now=begin+ms*1000000));
            CHECK(gRecovery.watchdogTick(gEnv.now=begin+2000000000ull) && gRecovery.pending());
            CHECK(!gRecovery.runPending() && gRecovery.stats().lastCause==A830FaultWatchdog);
            CHECK(gRecovery.recoverEvents()==1 && gRecovery.pageFaultRecovers()==0);
            continue;
        }

        // A live IB with no usable base still rules out the idle-IB fallback.
        bvIbs.ib2Rem=1;
        CHECK(!containPageFault(sample) && !W->submit.hasCancelledJobs());
        bvIbs.ib2Rem=0;
        CHECK(containPageFault(sample));
        CHECK(gEnv.now-begin<100000000ull && !gStatus.recovering.empty() && !gRecovery.pending());
        CHECK(gRecovery.stats().lastCause==A830FaultPageFault && gRecovery.snapshot().detail==sample.far);
        CHECK(!gRecovery.lost() && gRecovery.stats().watchdogHangs==0);
        CHECK(gRecovery.recoverEvents()==1 && gRecovery.pageFaultRecovers()==1 && gRecovery.pageFaultChargedSingle()==1);
        CHECK(gShell.faults(WS)==1 && !gShell.faults(BENCH) && !gShell.status[WS].contextLost());
        CHECK(W->submit.wait(frame,&ringclock,0,&gShell.status[WS])==NativeAdrenoAbiFenceDiscarded);
        const uint32_t next=submitJob(WS);
        complete(next,wptr());
        CHECK(W->submit.wait(next,&ringclock,0,&gShell.status[WS])==kIOReturnSuccess);
    }
}

static void testWatchdogAllowsLongJob()
{
    boot();
    const uint32_t job=submitJob(WS);
    const uint64_t begin=gEnv.now;
    for(uint64_t ms=0;ms<=1500;ms+=500)
        CHECK(!gRecovery.watchdogTick(gEnv.now=begin+ms*1000000) && !gRecovery.pending());
    complete(job,wptr());
    CHECK(!gRecovery.watchdogTick(gEnv.now=begin+2000000000ull));
    CHECK(W->submit.wait(job,&ringclock,0,&gShell.status[WS])==kIOReturnSuccess && !gRecovery.recoverEvents());
}

/* A kernel client and a user connection can share queue range zero. */
static void testSharedRangeContextLoss()
{
    boot();
    const uint32_t first=submitJob(WS);
    NativeAdrenoSubmitBuffer buf{W->handle,BufferIova,256};
    auto &kernel=gShell.kernel;
    auto &renderer=gShell.status[WS];
    auto put=[&](uint32_t context,NativeAdrenoStatus &owner,uint32_t *fence) {
        return W->submit.submit(&buf,1,queueOf(WS),fence,nullptr,context,NativeAdrenoRingSourceExternal,
#ifdef ADRENO830_MACOS
            nullptr,
#endif
            &owner);
    };
    uint32_t innocent=0,tail=0;
    CHECK(!put(KernelContext,kernel,&innocent) && !put(contextOf(WS),renderer,&tail));
    unsigned range=NativeAdrenoNoPlace;
    CHECK(W->submit.singleInFlightContext(0,first,range)==contextOf(WS) && range==WS);
    CHECK(!W->submit.singleInFlightContext(0,tail,range));
    CHECK(!gRecovery.recover(A830FaultWatchdog,0));
    CHECK(gShell.plan.culprit_context==contextOf(WS) && gShell.plan.culprit_fence==first &&
          gShell.plan.failed==2 && gShell.plan.replay_jobs==1 && W->submit.stats().abandoned==1);
    CHECK(!renderer.contextLost() && !renderer.recoveryPending() && !kernel.contextLost() && renderer.faults()==1);
    CHECK(W->submit.wait(first,&ringclock,0,&renderer)==NativeAdrenoAbiFenceDiscarded);
    CHECK(W->submit.wait(tail,&ringclock,0,&renderer)==NativeAdrenoAbiFenceDiscarded);
    CHECK(W->submit.wait(innocent,&ringclock,0,&kernel)==kIOReturnTimeout);
    uint32_t next=0;
    CHECK(!put(contextOf(WS),renderer,&next) && next==tail+1);
    complete(next,wptr());
    CHECK(!W->submit.wait(innocent,&ringclock,0,&kernel) && !W->submit.wait(next,&ringclock,0,&renderer));
    // A kernel job in the same queue range must never charge WindowServer.
    boot();
    CHECK(!put(KernelContext,kernel,&innocent) && !put(contextOf(WS),renderer,&tail));
    CHECK(!gRecovery.recover(A830FaultWatchdog,0));
    CHECK(!kernel.contextLost() && !kernel.recoveryPending() && kernel.faults()==1 &&
          !renderer.contextLost() && gShell.plan.replay_jobs==1);
    complete(tail,wptr());
    CHECK(!W->submit.wait(tail,&ringclock,0,&renderer));
}

/* The CP completed the first job between the halt and the forced power-off. */
static void testCulpritAfterHalt()
{
    boot();
    const uint32_t f1=submitJob(WS),f2=submitJob(BENCH),f3=submitJob(WS);
    gOps.during=[&](const std::string &name) {if(name=="gmuForceOff")complete(f1,0);};
    CHECK(gRecovery.recover(A830FaultHang,1)==kIOReturnSuccess);
    gOps.during=nullptr;
    const NativeAdrenoSubmitPlan &p=gShell.plan;
    CHECK(p.done==f1 && p.retired==1 && p.culprit_range==BENCH && p.culprit_fence==f2 && p.restart==f2 && p.replay_jobs==1 &&
          p.first_replay==f3 && gOps.fence==f2);
    CHECK(gShell.faults(BENCH)==1 && gShell.faults(WS)==0);
    checkFramed(0,true,1,f3,f2);
    complete(f3,0);
    CHECK(W->submit.waitAll(&ringclock,1000)==kIOReturnSuccess && W->object.deviceReferences()==1);
    /* WindowServer itself the culprit: its connection is faulted (Linux charges the hung submit's queue whoever it is), but never a
     * hang against the render server's name; its later job is replayed. */
    later();
    const uint32_t f4=submitJob(WS),f5=submitJob(BENCH);
    CHECK(gRecovery.recover(A830FaultCpHwError,2)==kIOReturnSuccess);
    CHECK(gShell.plan.culprit_range==WS && gShell.plan.culprit_fence==f4 && gShell.plan.first_replay==f5);
    CHECK(gShell.faults(WS)==1 && gShell.faults(BENCH)==1 && gShell.open(kRenderServer)==kIOReturnSuccess);
    CHECK(gShell.record(kRenderServer) && gShell.record(kRenderServer)->hangs==0);
}

/* A driver-own cause (GMU, HFI, fenced write, slumber, wake): no culprit, the CP restarts at the completed fence and every job in
 * flight, the one it stood in included, is replayed; nobody is faulted. Nothing in flight (the gpu-daily3c injections): nothing to
 * plan, nobody faulted, the restart at the newest fence. */
static void testDriverCauseAndIdle()
{
    boot();
    const uint32_t f1=submitJob(WS),f2=submitJob(BENCH),f3=submitJob(HOG);
    complete(f1,0);
    CHECK(gRecovery.recover(A830FaultGmu,0)==kIOReturnSuccess);
    const NativeAdrenoSubmitPlan &p=gShell.plan;
    CHECK(p.mode==NativeAdrenoSubmitPlanReplay && p.culprit_range==UINT32_MAX && !p.culprit_fence && p.restart==f1 && !p.failed &&
          !p.fault_ranges && p.replay_jobs==2 && p.first_replay==f2 && p.last_replay==f3 && gOps.fence==f1);
    CHECK(gShell.faults(WS)==0 && gShell.faults(BENCH)==0 && gShell.faults(HOG)==0);
    uint32_t at=checkFramed(0,true,1,f2,f1);
    checkFramed(at,true,1,f3,f2);
    complete(f3,0);
    CHECK(W->submit.waitAll(&ringclock,1000)==kIOReturnSuccess);
    later();
    CHECK(gRecovery.recover(A830FaultWatchdog,3)==kIOReturnSuccess);
    CHECK(gShell.plan.mode==NativeAdrenoSubmitPlanReplay && !gShell.plan.culprit_fence && !gShell.plan.replay_jobs &&
          gShell.plan.restart==f3 && gOps.fence==f3 && W->ring.replays()==2);
    CHECK(gShell.faults(WS)==0 && gShell.faults(BENCH)==0 && gShell.faults(HOG)==0 && gRecovery.stats().jobsFailed==0);
}

/* Repeated hangs from the same culprit: each time only its connection is faulted and the others are replayed; its name stays
 * welcome however often. The third failure of the driver's own within 60 s is final (A830Recovery) and the device loss faults every
 * connection; the hangs of clients in between do not count. */
static void testRepeatedCulprit()
{
    boot();
    for(unsigned round=1;round<=2;++round) {
        CHECK(gShell.open("PianoGpuHog")==kIOReturnSuccess);
        CHECK(W->submit.armHold(NativeAdrenoRangeBit(HOG))==kIOReturnSuccess);
        const uint32_t hog=submitJob(HOG),ws=submitJob(WS),bench=submitJob(BENCH);
        complete(hog-1,0);
        gRecovery.report(A830FaultWatchdog,round);
        if(round==1)CHECK(!gRecovery.runPending());
        else {
            // The crashing process closes before the service thread runs. The hang still goes into its row.
            CHECK(W->submit.cancelContext(contextOf(HOG)));
            CHECK(!gRecovery.recoverClientExit() && !gRecovery.pending());
        }
        CHECK(gShell.plan.culprit_range==HOG && gShell.plan.culprit_fence==hog && gShell.plan.replay_jobs==2);
        CHECK(gShell.faults(HOG)==round && gShell.faults(WS)==0 && gShell.faults(BENCH)==0);
        complete(bench,0);
        CHECK(W->submit.waitAll(&ringclock,1000)==kIOReturnSuccess && ws==hog+1);
        later();
    }
    CHECK(gShell.record("PianoGpuHog")->hangs==2);
    CHECK(gShell.open("PianoGpuHog")==kIOReturnSuccess && gShell.open("PianoGpuBench")==kIOReturnSuccess &&
          gShell.open(kRenderServer)==kIOReturnSuccess);
    CHECK(gRecovery.stats().replayRecoveries==2 && gRecovery.stats().jobsReplayed==4);
    /* Three GMU faults within 60 s, each beside a hang of another connection: the hangs cost nothing, the third fault is final, nothing
     * restarts, every connection is faulted (the device is lost). */
    boot();
    for(unsigned round=1;round<=3;++round) {
        const uint32_t culprit=round==1?HOG:round==2?BENCH:HOG+1;
        const uint32_t hog=submitJob(culprit),ws=submitJob(WS);
        complete(hog-1,0);
        gOps.calls.clear();
        CHECK(gRecovery.recover(A830FaultWatchdog,round)==kIOReturnSuccess);
        gOps.calls.clear();
        const IOReturn r=gRecovery.recover(A830FaultGmu,round);
        if(round<3) {
            CHECK(r==kIOReturnSuccess && gShell.faults(WS)==0 && gShell.faults(culprit)==1);
            complete(ws,0);CHECK(W->submit.waitAll(&ringclock,1000)==kIOReturnSuccess);
            gEnv.now+=10ull*1000000000;
        } else {
            CHECK(r==A830ReturnNotResponding && gRecovery.lost() && gOps.count("plan")==0 && gOps.count("gmuStart")==0 &&
                  gOps.count("failInflight")==1 && gOps.gates.back()==A830GateLost);
            CHECK(W->submit.wait(ws,&ringclock,0,&gShell.status[WS])==NativeAdrenoReturnNotResponding);
            CHECK(gShell.lost && gShell.faults(WS)==1 && gShell.open("PianoGpuBench")==NativeAdrenoReturnNotResponding);
        }
    }
}

/* A connection whose jobs hang three times, each within 60 s of the last, takes no more work: the others keep the GPU. Hangs further
 * apart, and the render server's, do not count. */
static void testRepeatedCulpritRefused()
{
    adreno830_ext_inflight=6;
    boot();
    for(unsigned round=1;round<=NativeAdrenoHangLimit;++round) {
        const uint32_t hog=submitJob(HOG),behind=submitJob(HOG,1,kIOReturnSuccess,round/NativeAdrenoHangLimit),frame=submitJob(WS),job=submitJob(BENCH);
        complete(hog-1,0);
        CHECK(gRecovery.recover(A830FaultWatchdog,round)==kIOReturnSuccess);
        CHECK(gShell.status[HOG].contextLost()==(round==NativeAdrenoHangLimit) && !gShell.status[HOG].recoveryPending());
        complete(job,wptr());
        CHECK(W->submit.waitAll(&ringclock,1000)==kIOReturnSuccess && W->object.deviceReferences()==1);
        auto *hogStatus=&gShell.status[HOG];
        CHECK(W->submit.wait(behind,&ringclock,0,hogStatus)==(round==NativeAdrenoHangLimit?NativeAdrenoReturnNotResponding:NativeAdrenoAbiFenceDiscarded));
        CHECK(W->submit.wait(behind,&ringclock,0)==NativeAdrenoAbiFenceDiscarded);   /* the last round: on another queue, gone too */
        CHECK(W->submit.wait(frame,&ringclock,0,&gShell.status[WS])==kIOReturnSuccess);
        CHECK(W->submit.wait(job,&ringclock,0,&gShell.status[BENCH])==kIOReturnSuccess);
        gEnv.now+=10ull*1000000000;
    }
    CHECK(submitJob(HOG,1,NativeAdrenoReturnNotResponding)==0 && !gRecovery.lost());
    const uint32_t frame=submitJob(WS),job=submitJob(BENCH);
    complete(job,wptr());
    CHECK(W->submit.wait(frame,&ringclock,0,&gShell.status[WS])==kIOReturnSuccess && !gShell.faults(WS) && !gShell.faults(BENCH));
    /* A driver-cause recovery reopens every other connection, never this one. */
    later();later();
    CHECK(gRecovery.recover(A830FaultGmu,1)==kIOReturnSuccess);
    CHECK(submitJob(HOG,1,NativeAdrenoReturnNotResponding)==0 && submitJob(BENCH));

    for(const uint32_t range:{uint32_t(HOG),uint32_t(WS)}) {   /* the controls: far apart, and the render server */
        boot();
        for(unsigned round=1;round<=NativeAdrenoHangLimit+1;++round) {
            const uint32_t hung=submitJob(range);
            complete(hung-1,0);
            CHECK(gRecovery.recover(A830FaultWatchdog,round)==kIOReturnSuccess);
            if(range==HOG) {later();later();}
        }
        CHECK(!gShell.status[range].contextLost() && submitJob(range));
    }
    adreno830_ext_inflight=0;
}

/* A hang inside a replayed job: the next recovery names that job (it is now at the completed fence + 1), faults its connection, and
 * replays the rest again with their own fences, the context entry waiting for the new restart. */
static void testHangDuringReplay()
{
    boot();
    const uint32_t f1=submitJob(HOG),f2=submitJob(WS),f3=submitJob(BENCH),f4=submitJob(WS);
    CHECK(gRecovery.recover(A830FaultWatchdog,1)==kIOReturnSuccess);
    CHECK(gShell.plan.culprit_fence==f1 && gShell.plan.replay_jobs==3 && gShell.faults(HOG)==1);
    /* The CP completes WindowServer's replayed frame, then stops in the bench's replayed job. */
    complete(f2,0);
    later();
    CHECK(gRecovery.recover(A830FaultWatchdog,2)==kIOReturnSuccess);
    const NativeAdrenoSubmitPlan &p=gShell.plan;
    CHECK(p.done==f2 && p.retired==0 && p.culprit_range==BENCH && p.culprit_fence==f3 && p.restart==f3 && p.replay_jobs==1 &&
          p.first_replay==f4 && p.last_replay==f4 && gOps.fence==f3);
    CHECK(gShell.faults(BENCH)==1 && gShell.faults(WS)==0 && gShell.faults(HOG)==1);
    checkFramed(0,true,1,f4,f3);
    CHECK(W->ring.lastSubmitted()==f4 && W->submit.outstanding()==1);
    complete(f4,0);
    CHECK(W->submit.waitAll(&ringclock,1000)==kIOReturnSuccess && W->object.deviceReferences()==1);
    CHECK(W->submit.wait(f1,&ringclock,0)==NativeAdrenoAbiFenceDiscarded);
    CHECK(W->submit.wait(f2,&ringclock,0)==kIOReturnSuccess);
    CHECK(W->submit.wait(f3,&ringclock,0)==NativeAdrenoAbiFenceDiscarded);
    CHECK(W->submit.wait(f4,&ringclock,0)==kIOReturnSuccess);
    CHECK(gRecovery.stats().replayRecoveries==2 && gRecovery.stats().jobsReplayed==4 && gRecovery.stats().jobsFailed==2);
}

/* When the jobs cannot be replayed the plan falls back to the old fail-all: restart at the newest fence, every connection with a job
 * in flight faulted, every job dropped. A kernel submission among them (nothing would complete its fence), a poisoned submit
 * object, jobs that would not fit the ring again. */
static void testFallbacks()
{
    boot();
    const uint32_t f1=submitJob(HOG);
    uint32_t kernelFence=0;const uint32_t nop[2]={0x70100001u,0};
    CHECK(W->ring.submit(nop,2,&kernelFence)==kIOReturnSuccess && kernelFence==f1+1);
    const uint32_t f3=submitJob(WS);
    CHECK(gRecovery.recover(A830FaultWatchdog,1)==kIOReturnNotReady && gRecovery.lost());
    CHECK(gShell.plan.mode==NativeAdrenoSubmitPlanFailAll && gShell.plan.fallback==NativeAdrenoSubmitFallbackGap &&
          gShell.plan.restart==f3 && gShell.plan.culprit_range==HOG &&
          gShell.plan.fault_ranges==(NativeAdrenoRangeBit(HOG)|NativeAdrenoRangeBit(WS)) && gShell.plan.failed==2);
    CHECK(gShell.faults(WS)==1 && gShell.faults(HOG)==1 && W->submit.outstanding()==2 &&
          !W->ring.replays() && W->submit.stats().fallbacks==1);
    CHECK(!gRecovery.recoverClientExit() && !gRecovery.lost() && !W->submit.outstanding() &&
          W->object.deviceReferences()==1 && W->submit.stats().abandoned==2);
    /* The CP stood in a kernel submission (fence done + 1 is no client's job): nobody is the culprit, nobody's name is charged, every
     * job fails (nothing would complete the kernel's fence). */
    boot();
    CHECK(W->ring.submit(nop,2,&kernelFence)==kIOReturnSuccess && kernelFence==1);
    const uint32_t g2=submitJob(HOG),g3=submitJob(WS);
    CHECK(gRecovery.recover(A830FaultHang,1)==kIOReturnNotReady && gRecovery.lost());
    CHECK(gShell.plan.fallback==NativeAdrenoSubmitFallbackGap && gShell.plan.culprit_range==UINT32_MAX && !gShell.plan.culprit_fence &&
          gShell.plan.restart==g3 && g2==2 && gShell.faults(HOG)==1 && gShell.faults(WS)==1);
    CHECK(!gShell.record("PianoGpuHog")->hangs);
    /* No replay store (the shell's heap allocation failed): nothing is kept, every job in flight fails. The store attaches only while
     * no job is outstanding, and only whole. */
    boot();
    CHECK(W->submit.replayStore() && W->submit.attachReplayStore(nullptr,0)==kIOReturnSuccess && !W->submit.replayStore());
    submitJob(HOG);submitJob(WS);
    CHECK(W->submit.attachReplayStore(replayStore,NativeAdrenoSubmitReplayStoreWords)==kIOReturnBusy);
    CHECK(gRecovery.recover(A830FaultWatchdog,1)==kIOReturnNotReady && gRecovery.lost());
    CHECK(gShell.plan.fallback==NativeAdrenoSubmitFallbackNoStore && gShell.plan.mode==NativeAdrenoSubmitPlanFailAll &&
          gShell.faults(WS)==1 && gShell.faults(HOG)==1 && W->submit.outstanding()==2 && W->ring.replays()==0);
    CHECK(!gRecovery.recoverClientExit() && !gRecovery.lost() && !W->submit.outstanding());
    CHECK(W->submit.attachReplayStore(replayStore,NativeAdrenoSubmitReplayStoreWords-1)==kIOReturnBadArgument &&
          W->submit.attachReplayStore(replayStore,NativeAdrenoSubmitReplayStoreWords)==kIOReturnSuccess);
    /* A commit that poisoned the ring: WindowServer has that job's error, the bench's job is intact and runs. */
    boot();
    const uint32_t intact=submitJob(BENCH);
    cp.fail_publish=cp.publish+1;
    submitJob(WS,1,kIOReturnIOError);
    CHECK(W->submit.poisoned());
    CHECK(gRecovery.recover(A830FaultWptrFence,1)==kIOReturnSuccess && !gRecovery.lost());
    CHECK(gShell.plan.mode==NativeAdrenoSubmitPlanReplay && !gShell.plan.fallback && !gShell.plan.failed &&
          gShell.plan.replay_jobs==1 && gShell.plan.first_replay==intact && !gShell.faults(WS) && !gShell.faults(BENCH));
    complete(intact,wptr());
    CHECK(W->submit.waitAll(&ringclock,1000)==kIOReturnSuccess && !W->submit.poisoned() && !W->submit.outstanding() &&
          W->object.deviceReferences()==1);
    /* No room: WindowServer's thirteen frames of 128 IBs, the bench's and one of 30 IBs fill the ring (7942 of 8192 words); with the
     * margin they would not fit again. */
    boot();
    for(uint32_t i=0;i<1+NativeAdrenoSubmitSharedJobs;++i)submitJob(WS,NativeAdrenoSubmitMaxBuffers);
    submitJob(BENCH,NativeAdrenoSubmitMaxBuffers);
    const uint32_t last=submitJob(9,30);
    CHECK(last==15 && wptr()==7942);
    CHECK(gRecovery.recover(A830FaultGmu,1)==kIOReturnNotReady && gRecovery.lost());
    CHECK(gShell.plan.fallback==NativeAdrenoSubmitFallbackRoom && gShell.plan.restart==last && gShell.faults(WS)==1 &&
          gShell.faults(BENCH)==1 && W->submit.outstanding()==15);
    /* UniXNU-piano (2026-12-13): the replay's room counts the CP-side timing's words too (NativeAdrenoRing::timingWords, 16 a
     * job). The same frames with 8 IBs on the last job (7854 words) fit again as they are and, the ring bound to the timing (240
     * words more for the fifteen jobs, 8094), do not. */
    boot();
    for(uint32_t i=0;i<1+NativeAdrenoSubmitSharedJobs;++i)submitJob(WS,NativeAdrenoSubmitMaxBuffers);
    submitJob(BENCH,NativeAdrenoSubmitMaxBuffers);
    submitJob(9,8);
    CHECK(wptr()==7854 && wptr()+NativeAdrenoRingGapWords+256<=8192);   /* 256: the plan's replay margin */
    CHECK(gRecovery.recover(A830FaultGmu,1)==kIOReturnSuccess && gShell.plan.mode==NativeAdrenoSubmitPlanReplay &&
          gShell.plan.replay_jobs==15);
    boot();CHECK(W->ring.setTiming(0x302800)==kIOReturnSuccess && W->ring.timingWords()==NativeAdrenoRingTimingWords);
    for(uint32_t i=0;i<1+NativeAdrenoSubmitSharedJobs;++i)submitJob(WS,NativeAdrenoSubmitMaxBuffers);
    submitJob(BENCH,NativeAdrenoSubmitMaxBuffers);
    const uint32_t timedLast=submitJob(9,8);
    CHECK(wptr()==7854+15*NativeAdrenoRingTimingWords && wptr()+NativeAdrenoRingGapWords+256>8192);
    CHECK(gRecovery.recover(A830FaultGmu,1)==kIOReturnNotReady && gRecovery.lost() &&
          gShell.plan.fallback==NativeAdrenoSubmitFallbackRoom && gShell.plan.restart==timedLast);
    CHECK(W->ring.setTiming(0)==kIOReturnSuccess && !W->ring.timing());   /* the frames after are as before */
    /* The same frames with room to spare replay (thirteen of 32 IBs). */
    boot();
    for(uint32_t i=0;i<1+NativeAdrenoSubmitSharedJobs;++i)submitJob(WS,32);
    CHECK(gRecovery.recover(A830FaultGmu,1)==kIOReturnSuccess);
    CHECK(gShell.plan.mode==NativeAdrenoSubmitPlanReplay && gShell.plan.replay_jobs==1+NativeAdrenoSubmitSharedJobs &&
          gShell.faults(WS)==0);
    /* Only the first replayed job carries the context entry: they are all WindowServer's. */
    uint32_t at=0;
    for(uint32_t f=1;f<=1+NativeAdrenoSubmitSharedJobs;++f)at=checkFramed(at,f==1,32,f,f-1);
    CHECK(wptr()==at);
}

/* A replay the ring refuses (its publication fails: poisoned) makes the loss final at S6, step A830RecoveryStepReplay. */
static void testReplayFailure()
{
    boot();
    submitJob(HOG);submitJob(WS);
    gOps.during=[&](const std::string &name) {if(name=="replay")cp.fail_publish=cp.publish+1;};
    CHECK(gRecovery.recover(A830FaultWatchdog,1)==kIOReturnIOError);
    gOps.during=nullptr;
    CHECK(gRecovery.lost() && gOps.gates.back()==A830GateLost && gRecovery.stats().failures==1 && gRecovery.stats().lostStep==A830RecoveryStepReplay);
    CHECK(gStatus.lost.back()[0]==A830SCp && gStatus.lost.back()[1]==A830RecoveryStepReplay && gShell.lost);
}

/* The A/B switch: adreno830_recovery_set_replay(0) (piano-gpu-recovery-replay=0) or config.replay false is the old behaviour on the same
 * hang: the gate pauses every connection with a job in flight, failInflight, no plan, no replay, S6 at the newest fence,
 * every job discarded. Read at each recovery's start: it switches back on the same boot. */
static void testAbSwitch()
{
    for(int how=0;how<2;++how) {
        boot(how==1?false:true);
        if(how==0)adreno830_recovery_set_replay(0);
        CHECK(adreno830_recovery_replay_mode()==(how==0?0u:1u));
        const uint32_t f1=submitJob(HOG),f2=submitJob(WS);
        CHECK(gRecovery.recover(A830FaultWatchdog,1)==kIOReturnSuccess);
        CHECK(!gRecovery.replaying() && gOps.count("failInflight")==1 && gOps.count("plan")==0 && gOps.count("replay")==0 &&
              gOps.fence==f2 && gShell.begins==1);
        CHECK(gShell.faults(WS)==1 && gShell.faults(HOG)==1 && W->submit.outstanding()==0 && W->ring.replays()==0);
        CHECK(W->submit.wait(f1,&ringclock,0,&gShell.status[HOG])==NativeAdrenoAbiFenceDiscarded);
        CHECK(W->submit.wait(f2,&ringclock,0,&gShell.status[WS])==NativeAdrenoAbiFenceDiscarded);
        CHECK(!gShell.status[WS].recoveryPending() && !gShell.status[HOG].recoveryPending());
        CHECK(gShell.records[0].hangs==1);   /* the culprit's name is charged in both modes */
        adreno830_recovery_set_replay(1);
        if(how==0) {
            later();
            submitJob(HOG);const uint32_t f4=submitJob(WS);
            CHECK(gRecovery.recover(A830FaultWatchdog,2)==kIOReturnSuccess && gRecovery.replaying() && gShell.plan.first_replay==f4 &&
                  gShell.faults(WS)==1 && gShell.faults(HOG)==2);
        }
    }
    /* A final loss without a recovery attempt never replays (declareLost): every connection is faulted. */
    boot();
    submitJob(WS);
    gRecovery.declareLost(A830FaultGmu,0,kIOReturnTimeout);
    CHECK(!gRecovery.replaying() && gShell.begins==1 && gShell.lost && gOps.count("plan")==0);
    /* The replay ops come as a pair. */
    A830RecoveryOps half=kReplayOps;half.replay=nullptr;
    A830Recovery r;
    CHECK(r.init(A830RecoveryConfig{},gIo,gPowerEnv,powerOps(),half,&gPower)==kIOReturnBadArgument);
}

/* The 16:56 capture boundary on the host: retain WindowServer's context and
 * backing object across another process's open, submit and exit at the hard cap. */
static void testCappedWindowCapture()
{
    boot();gRecovery.qualification(nullptr,nullptr);
    A830Qualification guard;guard.init(&gPower,&gRecovery,true);guard.daily();
    const uint32_t existing=submitJob(WS);
    guard.fault(A830QualSensor,gEnv.now);
    CHECK(guard.reason()==A830QualSensor && gPower.qualificationEffectiveCap()==1);
    CHECK(adreno830_recovery_gate()==A830GateOpen && gPower.acquire()==kIOReturnSuccess);
    CHECK(gShell.open("PianoGpuBench")==kIOReturnSuccess);
    const uint32_t client=submitJob(BENCH);
    gPower.release();
    CHECK(W->submit.cancelContext(contextOf(BENCH)));
    const unsigned pins=W->object.deviceReferences();
    gOps.fail["gmuStart"]=kIOReturnTimeout; // an unnecessary reset would lose the device
    CHECK(gRecovery.recoverClientExit()==kIOReturnSuccess);
    CHECK(W->object.deviceReferences()==pins && !gOps.count("gmuForceOff"));
    CHECK(adreno830_recovery_gate()==A830GateOpen && gPower.acquire()==kIOReturnSuccess);
    const uint32_t capture=submitJob(WS);
    complete(capture,wptr());
    CHECK(W->submit.wait(capture,&ringclock,0)==kIOReturnSuccess);
    CHECK(W->submit.waitRange(queueOf(BENCH),NativeAdrenoSubmitRangeQueues,&ringclock,0,contextOf(BENCH))==kIOReturnSuccess);
    gPower.release();
    CHECK(W->submit.completed(existing) && W->submit.wait(client,&ringclock,0)==kIOReturnSuccess &&
          W->object.deviceReferences()==1);
    CHECK(!gShell.faults(WS) && !gShell.lost && !gRecovery.lost() && !gRecovery.stats().recoveries);
    CHECK(!W->submit.hasCancelledJobs() && guard.reason()==A830QualSensor);
    gPower.qualificationGuard(nullptr,nullptr);
    gPower.qualificationResume(nullptr,nullptr);
}

static void testClientExitRecovery()
{
    for(bool beforeCancel:{true,false}) {
        boot();
        const uint32_t dead=submitJob(BENCH),live=submitJob(WS);
        if(beforeCancel)complete(dead,wptr());
        CHECK(W->submit.cancelContext(contextOf(BENCH))==!beforeCancel);
        if(!beforeCancel)complete(dead,wptr());
        // No IRQ retirement has run yet. The recovery check must reap the passed fence itself.
        gOps.fail["gmuStart"]=kIOReturnTimeout;
        CHECK(gRecovery.recoverClientExit()==kIOReturnSuccess);
        CHECK(!gOps.count("gmuForceOff") && !gRecovery.stats().recoveries && !gRecovery.lost());
        CHECK(W->submit.outstanding()==1 && !W->submit.completed(live) && W->object.deviceReferences()==2);
        complete(live,wptr());
        CHECK(!W->submit.retireCompleted());
    }

    boot(false);
    adreno830_recovery_set_replay(0);
    const uint32_t dead=submitJob(WS),live=submitJob(BENCH),tail=submitJob(WS);
    const uint64_t began=clockUs;
    CHECK(W->submit.waitRange(queueOf(WS),NativeAdrenoSubmitRangeQueues,&ringclock,NativeAdrenoClientCloseTimeoutUs,
                            contextOf(WS))==kIOReturnTimeout);
    CHECK(clockUs-began==2000000);
    CHECK(W->submit.cancelContext(contextOf(WS)) && W->object.deviceReferences()==4);
    CHECK(gRecovery.recoverClientExit()==kIOReturnSuccess);
    CHECK(gRecovery.stats().lastCause==A830FaultClientExit && gRecovery.stats().recoveries==1);
    CHECK(gOps.index("gmuForceOff")<gOps.index("plan") && gOps.index("replay")<gOps.index("gate:0"));
    CHECK(gShell.plan.failed==2 && gShell.plan.replay_jobs==1 && !gShell.plan.fault_ranges);
    CHECK(gShell.faults(BENCH)==0 && W->object.deviceReferences()==2 && W->submit.outstanding()==1);
    CHECK(!W->submit.hasCancelledJobs() && !W->submit.completed(dead));
    CHECK(gRecovery.recoverClientExit()==kIOReturnSuccess && gShell.beginsReplay==1);
    complete(tail,wptr());
    CHECK(W->submit.wait(live,&ringclock,0)==kIOReturnSuccess && W->object.deviceReferences()==1);

    boot();
    const uint32_t lostFrame=submitJob(WS),exiting=submitJob(BENCH);
    auto &renderer=gShell.status[WS];
    gRecovery.declareLost(A830FaultHang,0,kIOReturnTimeout);
    CHECK(gShell.open(kRenderServer)==NativeAdrenoReturnNotResponding && gRecovery.lost());
    const uint64_t faults=renderer.faults();
    CHECK(faults && renderer.contextLost() &&
          W->submit.wait(lostFrame,&ringclock,0,&renderer)==NativeAdrenoReturnNotResponding);
    CHECK(submitJob(WS,1,NativeAdrenoReturnNotResponding)==0);
    gShell.orphans=gShell.orphans|NativeAdrenoRangeBit(BENCH);
    CHECK(W->submit.cancelContext(contextOf(BENCH)) && gRecovery.recoverClientExit()==kIOReturnSuccess);
    CHECK(!gRecovery.lost() && !renderer.contextLost() && renderer.faults()==faults);
    CHECK(!W->submit.outstanding() && W->object.deviceReferences()==1 && gRecovery.stats().revives==1);
    CHECK(W->submit.wait(lostFrame,&ringclock,0,&renderer)==NativeAdrenoAbiFenceDiscarded);
    CHECK(W->submit.wait(exiting,&ringclock,0)==NativeAdrenoAbiFenceDiscarded);
    CHECK(gShell.status[BENCH].contextLost());
    const uint32_t nextFrame=submitJob(WS);
    CHECK(nextFrame==exiting+1 && W->object.deviceReferences()==2);
    complete(nextFrame,wptr());
    CHECK(W->submit.wait(nextFrame,&ringclock,0,&renderer)==kIOReturnSuccess);
    CHECK(!W->submit.outstanding() && W->object.deviceReferences()==1);
}

/* A process that exits costs no other process its work. A replay runs a job from its beginning, and a compute job that has already
 * written over its own input gives a wrong result the second time. So a dead job waiting behind another process's running job asks
 * for no reset: it keeps its DMA references, and the reset comes once the CP stands in the dead job itself (the once-a-second orphan
 * tick asks again). Every job behind that one has not started. */
static void testExitBehindRunningJob()
{
    adreno830_ext_inflight=6;   /* several jobs of one app at a time, as the product runs */
    for(const uint32_t seed:{0u,UINT32_MAX-1,UINT32_MAX})for(const bool deadRuns:{false,true}) {
        boot();
        if(seed)W->ring.seedFence(seed);
        const uint32_t running=submitJob(BENCH),dead=submitJob(HOG),peer=submitJob(BENCH),frame=submitJob(WS);
        CHECK(W->submit.cancelContext(contextOf(HOG)) && W->object.deviceReferences()==5);
        CHECK(gRecovery.recoverClientExit()==kIOReturnSuccess);
        CHECK(!gRecovery.stats().recoveries && !gOps.count("gmuForceOff") && !gShell.beginsReplay);
        CHECK(W->submit.outstanding()==4 && W->object.deviceReferences()==5);   /* the dead job's memory stays pinned */
        CHECK(W->submit.wait(running,&ringclock,0,&gShell.status[BENCH])==kIOReturnTimeout);
        complete(running,0);
        CHECK(W->submit.wait(running,&ringclock,0,&gShell.status[BENCH])==kIOReturnSuccess);
        if(deadRuns) {
            /* It ends by itself before the tick: no reset at all. */
            complete(dead,0);
            CHECK(gRecovery.recoverClientExit()==kIOReturnSuccess && !gRecovery.stats().recoveries);
            CHECK(!W->submit.hasCancelledJobs() && W->object.deviceReferences()==3);
        } else {
            /* The tick finds the CP in the dead job: the reset drops that job alone, and nothing that started runs again. */
            CHECK(gRecovery.recoverClientExit()==kIOReturnSuccess);
            CHECK(gRecovery.stats().recoveries==1 && gRecovery.stats().lastCause==A830FaultClientExit);
            CHECK(gShell.plan.done==running && gShell.plan.failed==1 && gShell.plan.replay_jobs==2);
            CHECK(gShell.plan.first_replay==peer && gShell.plan.last_replay==frame && !gShell.plan.fault_ranges);
            CHECK(W->submit.wait(dead,&ringclock,0)==NativeAdrenoAbiFenceDiscarded && W->object.deviceReferences()==3);
        }
        CHECK(W->submit.wait(running,&ringclock,0,&gShell.status[BENCH])==kIOReturnSuccess);
        CHECK(W->submit.wait(peer,&ringclock,0,&gShell.status[BENCH])==kIOReturnTimeout);
        complete(frame,wptr());
        CHECK(W->submit.wait(peer,&ringclock,0,&gShell.status[BENCH])==kIOReturnSuccess);
        CHECK(W->submit.wait(frame,&ringclock,0,&gShell.status[WS])==kIOReturnSuccess);
        CHECK(!gShell.faults(BENCH) && !gShell.faults(WS) && W->object.deviceReferences()==1);
    }
    /* The render server's place has to be free for its successor, and every client of the desktop goes with it: no waiting. */
    boot();
    const uint32_t running=submitJob(BENCH),dead=submitJob(WS);
    CHECK(W->submit.cancelContext(contextOf(WS)) && gRecovery.recoverClientExit()==kIOReturnSuccess);
    CHECK(gRecovery.stats().recoveries==1 && gShell.plan.replay_jobs==1 && gShell.plan.first_replay==running);
    CHECK(W->submit.wait(dead,&ringclock,0)==NativeAdrenoAbiFenceDiscarded);
    adreno830_ext_inflight=0;
}

/* A hang takes the rest of the queue it happened on. The connection's other queues are separate timelines: their jobs run and their
 * waits close once. A connection that is gone loses the jobs of every queue. */
static void testSiblingQueueSurvives()
{
    adreno830_ext_inflight=6;
    for(const bool closed:{false,true}) {
        boot();
        const uint32_t before=submitJob(HOG,1,kIOReturnSuccess,1),guilty=submitJob(HOG);
        const uint32_t sibling=submitJob(HOG,1,kIOReturnSuccess,1),chained=submitJob(HOG),other=submitJob(HOG,1,kIOReturnSuccess,7);
        const uint32_t frame=submitJob(WS);
        complete(before,0);
        if(closed)CHECK(W->submit.cancelContext(contextOf(HOG)));
        CHECK(gRecovery.recover(A830FaultWatchdog,1)==kIOReturnSuccess);
        const NativeAdrenoSubmitPlan &p=gShell.plan;
        CHECK(p.culprit_fence==guilty && p.culprit_context==contextOf(HOG) && p.fault_ranges==NativeAdrenoRangeBit(HOG));
        CHECK(p.failed==(closed?4u:2u) && p.replay_jobs==(closed?1u:3u) && p.last_replay==frame);
        CHECK(W->object.deviceReferences()==(closed?2u:4u));
        auto *hog=&gShell.status[HOG];
        CHECK(W->submit.wait(before,&ringclock,0,hog)==kIOReturnSuccess);
        for(const uint32_t fence:{guilty,chained})CHECK(W->submit.wait(fence,&ringclock,0,hog)==NativeAdrenoAbiFenceDiscarded);
        for(const uint32_t fence:{sibling,other})
            CHECK(W->submit.wait(fence,&ringclock,0,hog)==(closed?NativeAdrenoAbiFenceDiscarded:kIOReturnTimeout));
        complete(frame,wptr());
        for(const uint32_t fence:{sibling,other})
            CHECK(W->submit.wait(fence,&ringclock,0,hog)==(closed?NativeAdrenoAbiFenceDiscarded:kIOReturnSuccess));
        for(const uint32_t fence:{guilty,chained})CHECK(W->submit.wait(fence,&ringclock,0,hog)==NativeAdrenoAbiFenceDiscarded);
        CHECK(W->submit.wait(frame,&ringclock,0,&gShell.status[WS])==kIOReturnSuccess);
        CHECK(!W->submit.outstanding() && W->object.deviceReferences()==1 && !gShell.faults(WS));
    }
    adreno830_ext_inflight=0;
}

/* The dead job the exit found at the head can still end while the reset begins. The next one is then innocent, and a fault in it is
 * dropped, not run again. */
static void testClientExitWithFaultedHead()
{
    for(bool headRetires:{false,true}) {
        boot();
        const uint32_t rendered=submitJob(WS);
        const uint32_t exiting=submitJob(HOG),faulted=submitJob(WS,2);
        const uint32_t peer=submitJob(BENCH),nextFrame=submitJob(WS);
        complete(rendered,0);
        gPipeRegs[A8XX_CP_IB1_BASE]=uint32_t(BufferIova);
        gPipeRegs[A8XX_CP_IB1_REM_SIZE]=0; // The shader fault can outlast the BR command fetch.
        gpuFaultStatus=0x400u|A830_SMMU_FSR_TF;
        CHECK(W->submit.cancelContext(contextOf(HOG)));
        CHECK(W->object.deviceReferences()==5);
        gOps.during=[&](const std::string &name) {
            if(name=="gate:1")complete(exiting,0);
            if(name=="gmuForceOff" && headRetires)complete(faulted,0);
        };
        CHECK(gRecovery.recoverClientExit()==kIOReturnSuccess && !gRecovery.lost());
        gOps.during=nullptr;
        CHECK(gRecovery.stats().lastCause==A830FaultClientExit);
        CHECK(gShell.plan.replay_jobs==2 && gShell.plan.first_replay==peer && gShell.plan.last_replay==nextFrame);
        CHECK(gShell.plan.failed==(headRetires?0u:1u) && !gShell.plan.fault_ranges);
        CHECK(!gShell.faults(WS) && !gShell.faults(BENCH) && W->object.deviceReferences()==3);
        CHECK(W->submit.wait(exiting,&ringclock,0)==kIOReturnSuccess);
        CHECK(W->submit.wait(faulted,&ringclock,0,&gShell.status[WS])==
              (headRetires?kIOReturnSuccess:NativeAdrenoAbiFenceDiscarded));
        CHECK(W->submit.wait(peer,&ringclock,0,&gShell.status[BENCH])==kIOReturnTimeout);
        complete(nextFrame,wptr());
        CHECK(W->submit.wait(peer,&ringclock,0,&gShell.status[BENCH])==kIOReturnSuccess);
        CHECK(W->submit.wait(nextFrame,&ringclock,0,&gShell.status[WS])==kIOReturnSuccess);
        CHECK(W->object.deviceReferences()==1);
    }
}

/* Replay at the ring level: a fence outside (after, lastSubmitted] is refused, the numbering never moves, and ring.recover's restart
 * past the last issued fence is ignored (every waiter wakes). */
static void testRingReplay()
{
    boot();
    const uint32_t f1=submitJob(WS),f2=submitJob(BENCH);
    const uint32_t words[4]={0x70ffc003u,0,0,0};
    uint32_t last=0,restart=f2+5;
    CHECK(W->ring.recover(&last,&restart)==kIOReturnSuccess && last==f2 && fencemem[1]==f2);
    restart=f1;
    CHECK(W->ring.recover(&last,&restart)==kIOReturnSuccess && fencemem[1]==f1 && fencemem[3]==f1 && fencemem[0]==0);
    CHECK(W->ring.replayFramed(words,4,f1,f1)==kIOReturnBadArgument);       /* not after `after` */
    CHECK(W->ring.replayFramed(words,4,f2+1,f1)==kIOReturnBadArgument);     /* never issued */
    CHECK(W->ring.replayFramed(words,4,0,f1)==kIOReturnBadArgument);
    CHECK(W->ring.replayFramed(words,4,f2,f1,NativeAdrenoRingSourceExternal)==kIOReturnSuccess && W->ring.lastSubmitted()==f2);
    CHECK(wptr()==NativeAdrenoRing::framedWords(4,true) && NativeAdrenoRing::framedWords(4,false)==4+NativeAdrenoRingPrologueWords+
          NativeAdrenoRingFramedFenceWords);
    CHECK(ringmem[6]==f1 && ringmem[NativeAdrenoRingPrologueWords+NativeAdrenoRingResetWords+NativeAdrenoRingBarrierWords+4+1]==f2);
    /* A hold on a memptrs page too small for its word is refused; disarming always works. */
    static uint32_t ring2[2048],fence2[16];
    static NativeAdrenoRing r2;
    static NativeAdrenoSubmit s2;
    CHECK(r2.attach(&ringio,&ringcache,ring2,sizeof ring2,0x200000,fence2,sizeof fence2,0x208000)==kIOReturnSuccess);
    CHECK(s2.attach(&W->vm,&r2)==kIOReturnSuccess);
    CHECK(s2.armHold(NativeAdrenoRangeBit(HOG))==kIOReturnUnsupported && s2.armHold({})==kIOReturnSuccess && !s2.holdArmed());
    CHECK(W->submit.armHold(NativeAdrenoRangeBit(HOG))==kIOReturnSuccess && W->submit.armHold({})==kIOReturnSuccess &&
          !W->submit.holdArmed());
}

/* lead/v131y7 (gpu/recover2 merged onto the R3b daily line of gpu/sustain1): the replay also runs in the guard's daily mode (the daily
 * line's recovery: a client's hang never closes the qualification; the GMU restarts at level 1 / bus 2), with the same outcome as
 * testReplay: the culprit alone faulted, WindowServer's and the bench's jobs replayed, not lost, no unsafe exit; and never in the
 * strict qualification mode (R3b without daily), whose recovery keeps failing every job in flight (the gate's old fault-all). */
static unsigned gUnsafeExits;
static void unsafeExit(void *,A830ExitOrigin) {++gUnsafeExits;}
static void testDailyLine()
{
    boot();
    gUnsafeExits=0;
    gRecovery.qualification(unsafeExit,nullptr);gRecovery.qualificationR3b();gRecovery.qualificationDaily();
    const uint32_t f1=submitJob(WS);
    CHECK(W->submit.armHold(NativeAdrenoRangeBit(HOG))==kIOReturnSuccess);
    const uint32_t f2=submitJob(HOG),f3=submitJob(WS),f4=submitJob(BENCH);
    complete(f1,0);
    const uint64_t wsBefore=gShell.faults(WS);
    CHECK(gRecovery.recover(A830FaultWatchdog,0x7E57)==kIOReturnSuccess);
    CHECK(gShell.begins==0 && gShell.beginsReplay==1 && gOps.count("failInflight")==0 && gOps.count("plan")==1 && gOps.count("replay")==1);
    const NativeAdrenoSubmitPlan &p=gShell.plan;
    CHECK(p.mode==NativeAdrenoSubmitPlanReplay && p.culprit_range==HOG && p.culprit_fence==f2 && p.restart==f2 && p.replay_jobs==2 &&
          p.first_replay==f3 && p.last_replay==f4);
    CHECK(gShell.faults(HOG)==1 && gShell.faults(WS)==wsBefore && gShell.faults(BENCH)==0);
    CHECK(gRecovery.stats().replayRecoveries==1 && gRecovery.stats().jobsReplayed==2 && gRecovery.stats().recoveries==1 &&
          !gRecovery.lost() && gUnsafeExits==0 && gRecovery.replaying());
    complete(f4,0);
    CHECK(W->submit.waitAll(&ringclock,1000)==kIOReturnSuccess && W->submit.outstanding()==0);
    /* strict mode: no replay; every job in flight failed at the gate (WindowServer faulted), as before gpu/recover2 */
    boot();
    gUnsafeExits=0;
    gRecovery.qualification(unsafeExit,nullptr);gRecovery.qualificationR3b();
    submitJob(HOG);submitJob(WS);
    gRecovery.recover(A830FaultWatchdog,1);
    CHECK(!gRecovery.replaying() && gShell.beginsReplay==0 && gShell.begins==1 && gOps.count("plan")==0 && gOps.count("replay")==0);
    CHECK(gShell.faults(WS)>=1 && W->ring.replays()==0);   /* WindowServer faulted with the rest (the old fail-all) */
}

static void testDailyColdRecovery()
{
    auto cx=std::make_unique<ReplaySmmuCx>();
    boot(true,2000,cx.get());
    cx->model.boot(50);
    auto config=A830SmmuBoardConfig(cx->model,cx->irq,&adreno830_status);
    config.platform.fences=[](void *,uint32_t *completed,uint32_t *issued) {
        *completed=fencemem[1];*issued=W->ring.lastSubmitted();
    };
    A830Smmu &smmu=cx->smmu;
    CHECK(!smmu.init(config) && !smmu.survey(nullptr) && !smmu.resetBank(0) && !smmu.resetBank(2) && smmu.attachIrqs()==2);
    for(const auto route:{smmu.gmuStream(),smmu.gpuStream()}) {
        const ArmSmmu4KContextImage image{0x1f300,1,0x80803520,0x38011,0xff44,0,0x1167,0,
                                         uint64_t(route.cb+1)<<48|0x9a000000,0};
        CHECK(!smmu.claimStream(route) && !smmu.programContext(route.cb,image,0x303,0,nullptr) && !smmu.routeStream(route));
    }
    gUnsafeExits=0;
    gRecovery.qualification(unsafeExit,nullptr);
    gRecovery.qualificationR3b();
    gRecovery.qualificationDaily();
    const uint32_t done=submitJob(WS),stalled=submitJob(HOG),innocent=submitJob(WS);
    complete(done,0);
    const uint64_t wsBefore=gShell.faults(WS);
    gOps.fail["gmuForceOff"]=kIOReturnIOError;   // pad1's logged force-off result
    cx->model.stallFault(0,2,0x10002000,0);
    cx->model.fault(2,8,0x60003000,5);
    gRecovery.report(A830FaultWatchdog,0);
    CHECK(gRecovery.runPending()==kIOReturnSuccess && !gRecovery.lost());
    CHECK(gOps.count("cxPowerOff")==1 && gOps.count("cxPowerOn")==1 && gOps.lastArgs.cxLost);
    CHECK(cx->irq.lines[0].enabled && cx->irq.lines[1].enabled && smmu.routesIntact());
    std::vector<A830SmmuFault> faults;
    CHECK(smmu.drainFaults([](void *out,const A830SmmuFault &fault) {
        static_cast<std::vector<A830SmmuFault> *>(out)->push_back(fault);
    },&faults)==2);
    CHECK(faults[0].terminated && faults[0].polled && faults[0].far==0x10002000 &&
          faults[0].completed==done && faults[0].issued==innocent);
    CHECK(faults[1].cb==2 && faults[1].polled && faults[1].sid==5 && faults[1].far==0x60003000);
    CHECK(smmu.watchdogFaultCount(0)==1 && smmu.watchdogFaultCount(2)==1 && !adreno830_status.irq_off);
    CHECK(fencemem[1]==stalled && gRecovery.stats().jobsReplayed==1 && gRecovery.stats().recoveries==1);
    CHECK(gShell.faults(HOG)==1 && gShell.faults(WS)==wsBefore && gShell.open("New client")==kIOReturnSuccess && !gUnsafeExits);
    complete(innocent,wptr());
    CHECK(W->submit.waitAll(&ringclock,1000)==kIOReturnSuccess);
    CHECK(submitJob(WS)==innocent+1);
}

static void testPriorityRecoveryAndSlumber()
{
    boot();
    using Dispatch=NativeAdrenoDispatch<NativeAdrenoSubmitJobs>;
    Dispatch queue;
    int app=0,compositor=0,bench=0,other=0;
    constexpr unsigned PeerRange=8;
    Dispatch::Connection hog{&app},ws{&compositor},peer{&bench},secondPeer{&other};
    for(auto *connection:{&hog,&peer,&secondPeer})connection->service.add(200);
    Dispatch::Request hung{&hog},display{&ws},ordinary{&peer},second{&secondPeer};
    queue.setOwner(&compositor);
    auto untimed=[](uint32_t,bool) {return Dispatch::Timing{};};
    auto append=[&](Dispatch::Request &request) {queue.append(request,clockUs,[](auto *) {});};
    auto publish=[&](Dispatch::Request &request,uint32_t range) {
        queue.retire(fencemem[1],untimed);
        CHECK(queue.select(request)==Dispatch::Publish);
        CHECK(gPower.acquire()==kIOReturnSuccess && gPower.phase()==A830PowerActive);
        const uint32_t seq=submitJob(range);
        gPower.release();
        queue.finish(seq,false,clockUs);
        return seq;
    };
    append(hung);
    CHECK(publish(hung,HOG)==1);
    append(ordinary);
    append(display);
    CHECK(publish(display,WS)==2);
    CHECK(publish(ordinary,BENCH)==3);
    append(second);
    CHECK(publish(second,PeerRange)==4 && queue.depth()==3 && queue.outstandingUs()==600);
    append(ordinary);
    append(display);
    CHECK(gPower.holders()==0 && W->submit.outstanding()==4 && W->ring.lastSubmitted()==4);
    CHECK(gPower.enterSlumber(A830SlumberFull)==kIOReturnBusy && gPower.phase()==A830PowerActive);

    // Only published work belongs to recovery. The parked jobs acquire
    // fresh fences and follow the replayed display and ordinary jobs.
    queue.pause();
    gRecovery.report(A830FaultWatchdog,0);
    CHECK(gRecovery.runPending()==kIOReturnSuccess && !gRecovery.lost());
    CHECK(fencemem[1]==1 && W->ring.lastSubmitted()==4 && gRecovery.stats().jobsReplayed==3);
    queue.resume(fencemem[1]);
    CHECK(queue.depth()==2 && queue.outstandingUs()==400);
    const uint32_t displayEnd=checkFramed(0,true,1,2,1);
    const uint32_t benchEnd=checkFramed(displayEnd,true,1,3,2);
    CHECK(wptr()==checkFramed(benchEnd,true,1,4,3));
    CHECK(W->submit.wait(1,&ringclock,0)==NativeAdrenoAbiFenceDiscarded);
    CHECK(W->submit.wait(2,&ringclock,0)==kIOReturnTimeout);
    CHECK(queue.next()==&display && gPower.holders()==0);
    complete(2,displayEnd);
    CHECK(queue.retire(fencemem[1],untimed) && queue.depth()==2 && queue.outstandingUs()==400);
    CHECK(W->submit.wait(2,&ringclock,0)==kIOReturnSuccess && W->submit.wait(3,&ringclock,0)==kIOReturnTimeout);
    complete(3,benchEnd);
    CHECK(queue.retire(fencemem[1],untimed) && queue.depth()==1 && queue.outstandingUs()==200);
    CHECK(W->submit.wait(3,&ringclock,0)==kIOReturnSuccess && W->submit.wait(4,&ringclock,0)==kIOReturnTimeout);
    complete(4,wptr());
    CHECK(queue.retire(fencemem[1],untimed) && queue.depth()==0 && queue.outstandingUs()==0);
    CHECK(W->submit.wait(4,&ringclock,0)==kIOReturnSuccess && W->submit.outstanding()==0);

    // The pending software work carries neither a power holder nor DMA
    // references. It survives collapse and the winner wakes before WPTR.
    gHw.at(A830PowerWinGpu,G(A8XX_RBBM_STATUS))=0;
    CHECK(gPower.enterSlumber(A830SlumberFull)==kIOReturnSuccess && gPower.phase()==A830PowerSlumber);
    CHECK(publish(display,WS)==5 && gOps.count("cpStart")==2);
    CHECK(publish(ordinary,BENCH)==6 && !queue.next());
    complete(5,0);
    CHECK(W->submit.wait(5,&ringclock,0)==kIOReturnSuccess);
    CHECK(W->submit.wait(6,&ringclock,0)==kIOReturnTimeout);
    complete(6,wptr());
    CHECK(W->submit.wait(6,&ringclock,0)==kIOReturnSuccess);
    CHECK(!W->submit.outstanding() && !gPower.holders());
    std::puts("PASS: mixed dispatch queue survives hang/replay and full slumber, with fresh in-order fences after wake");
}

static void testTerminateThenRecover()
{
    const uint32_t oldProfile=adreno830_profile_value;
    adreno830_profile_value=A830ProfileAnnibale;
    boot();
    A830Smmu smmu;
    auto smmuModel=std::make_unique<A830SmmuModel>();
    auto &model=*smmuModel;
    A830SmmuHostPlatform host;
    model.boot(29);
    auto config=A830SmmuBoardConfig(model,host,&adreno830_status);
    config.platform.fences=[](void *,uint32_t *completed,uint32_t *issued) {
        *completed=fencemem[1];
        *issued=W->ring.lastSubmitted();
    };
    CHECK(!smmu.init(config) && !smmu.survey(nullptr));
    CHECK(!smmu.resetBank(0) && !smmu.resetBank(2) && smmu.attachIrqs()==2);
    ArmSmmu4KContextImage image{0x1f300,1,0x80803520,0x38011,0xff44,0,0x1167,0,uint64_t(1)<<48|0x9a000000,0};
    CHECK(!smmu.programContext(0,image,0x303,0,nullptr));
    constexpr uint32_t bank=A830SmmuModel::cb(0);
    constexpr uint32_t fsr=bank+A830_SMMU_CB_FSR;
    constexpr uint64_t far=0x101003f3f8000;
    model.at(fsr)=0; // Model fault syndromes below describe transactions after bring-up.
    CHECK(model.at(bank)==0x167); // Terminate mode, HUPCF and CFIE set.
    const auto inject=[&](uint32_t fence,bool stalled) {
        if(stalled)model.stallFault(0,0x402,far,0);
        else model.fault(0,0x402,far,0);
        model.at(bank+A830_SMMU_CB_FSYNR0)=0xa0000;
        model.at(bank+A830_SMMU_CB_FSYNR1)=3;
        CHECK(host.fire(710)==1 && model.at(fsr)==0 && !model.stalled[0]);
        A830SmmuFault seen{};
        CHECK(smmu.drainFaults([](void *out,const A830SmmuFault &fault) {
            *static_cast<A830SmmuFault *>(out)=fault;
        },&seen)==1);
        CHECK(seen.terminated && !seen.polled && seen.sampled && seen.completed!=fence && seen.issued==fence);
        CHECK(seen.cb==0 && seen.far==far && seen.fsr==(stalled?0x40000402u:0x402u));
        CHECK(seen.fsynr0==0xa0000 && seen.fsynr1==3);
        return seen;
    };

    for(unsigned i=0;i<10;++i) {
        const uint32_t frame=submitJob(WS);
        smmu.watchdog();
        complete(frame,wptr());
        CHECK(!W->submit.wait(frame,&ringclock,0,&gShell.status[WS]));
    }
    CHECK(!smmu.watchdogFaultCount(0) && !smmu.irqCount(0));

    for(unsigned i=0;i<5;++i) {
        const uint32_t frame=submitJob(WS);
        const uint64_t begin=gEnv.now;
        CHECK(!gRecovery.watchdogTick(begin));
        const auto fault=inject(frame,i%2);
        CHECK(model.terminate_resumes==(i+1)/2);
        CHECK(!gRecovery.pending() && !gRecovery.recoverEvents() && !gShell.lost);
        complete(frame,wptr());
        CHECK(!W->submit.wait(frame,&ringclock,0,&gShell.status[WS]));
        unsigned range=NativeAdrenoNoPlace;
        CHECK(W->submit.singleInFlightContext(fault.completed,fault.issued,range)==contextOf(WS) && range==WS);
        CHECK(!gShell.faults(WS) && !gRecovery.watchdogTick(gEnv.now=begin+2000000000ull));
        smmu.watchdog();
        CHECK(!smmu.watchdogFaultCount(0) && smmu.drainFaults(nullptr,nullptr)==0);
    }
    CHECK(smmu.bankState(0)->terminated==5 && gRecovery.recoveries()==0 && gStatus.recovering.empty());

    // A silent line leaves the stalled fault latched until the slow watchdog samples it.
    const uint32_t silent=submitJob(WS);
    model.stallFault(0,0x2,far,0);
    host.clock+=1000000;
    model.on_read_cookie=&host;
    model.on_read32=[](void *cookie,size_t at) {
        // A racing primary IRQ declines ownership while the watchdog owns the bank.
        if(at==fsr)CHECK(static_cast<A830SmmuHostPlatform *>(cookie)->fire(710)==1);
    };
    smmu.watchdog();
    model.on_read32=nullptr;
    CHECK(smmu.irqCount(0)==5 && smmu.watchdogFaultCount(0)==1);
    A830SmmuFault watched{};
    auto capture=[](void *out,const A830SmmuFault &fault) {*static_cast<A830SmmuFault *>(out)=fault;};
    CHECK(smmu.drainFaults(capture,&watched)==1 && watched.polled && watched.firstWatchdogFault &&
          watched.terminated && watched.issued==silent && watched.far==far);
    CHECK(!model.at(fsr) && !model.stalled[0] && model.at(bank)==0x167 && host.lines[0].enabled);
    CHECK(!(adreno830_status.irq_off&(A830SmmuIrqOffGpu|A830SmmuIrqOffGmu)));
    smmu.watchdog();
    CHECK(smmu.drainFaults(nullptr,nullptr)==0 && !gRecovery.pending());
    complete(silent,wptr());
    CHECK(!W->submit.wait(silent,&ringclock,0,&gShell.status[WS]));
    std::puts("PASS: watchdog terminates and records a silent-line fault once; normal IRQ delivery can resume");

    /* The render server's frames hang one after the other: each costs that frame, never the GPU. */
    for(unsigned i=0;i<3;++i) {
        const uint32_t frame=submitJob(WS);
        const uint64_t begin=gEnv.now;
        CHECK(!gRecovery.watchdogTick(begin));
        inject(frame,false);
        CHECK(!gRecovery.pending() && gRecovery.recoveries()==i);
        CHECK(!gRecovery.watchdogTick(gEnv.now=begin+1999000000ull));
        CHECK(gRecovery.watchdogTick(gEnv.now=begin+2000000000ull));
        CHECK(gRecovery.runPending()==kIOReturnSuccess);
        CHECK(gShell.plan.culprit_fence==frame && gShell.plan.culprit_context==contextOf(WS));
        CHECK(gShell.faults(WS)==i+1 && !gShell.faults(BENCH) && !gRecovery.lost());
    }
    CHECK(smmu.bankState(0)->terminated==9 && gRecovery.recoveries()==3 && !gRecovery.lostEvents());
    /* The driver's own failures use up the budget. The loss reopens by itself when the first one is a window old. */
    const uint64_t windowEnd=gEnv.now+60000000000ull;
    for(unsigned i=0;i<3;++i)CHECK(gRecovery.recover(A830FaultGmu,i)==(i<2?kIOReturnSuccess:A830ReturnNotResponding));
    CHECK(gRecovery.lost() && gRecovery.recoveries()==5 && gRecovery.lostEvents()==1);
    CHECK(!gRecovery.reviveTick(gEnv.now=windowEnd-1));
    CHECK(gRecovery.reviveTick(gEnv.now=windowEnd));
    CHECK(gRecovery.recoveries()==6 && gRecovery.recoverEvents()==7 && gRecovery.lostEvents()==1 &&
          gRecovery.stats().revives==1 && !gRecovery.lost() && !gShell.status[WS].contextLost());
    const uint32_t frame=submitJob(WS);
    complete(frame,wptr());
    CHECK(!W->submit.wait(frame,&ringclock,0,&gShell.status[WS]));
    adreno830_profile_value=oldProfile;
}

static void testWatchdogRollover()
{
    for(const uint32_t done:{UINT32_MAX-1,UINT32_MAX}) {
        boot(true,10000);
        W->ring.seedFence(done);
        const uint32_t culprit=submitJob(HOG);
        const uint32_t renderer=submitJob(WS);
        const uint32_t browser=submitJob(BENCH);
        CHECK(culprit==(done==UINT32_MAX?1:UINT32_MAX));
        CHECK(renderer==(done==UINT32_MAX?2:1) && browser==renderer+1);
        NativeAdrenoRanges ranges;
        CHECK(W->submit.rangesInFlight(done,browser,&ranges)==kIOReturnSuccess &&
            ranges==(NativeAdrenoRangeBit(HOG)|NativeAdrenoRangeBit(WS)|NativeAdrenoRangeBit(BENCH)));
        const uint64_t begin=gEnv.now;
        for(unsigned ms=0;ms<10000;ms+=500) {
            gEnv.now=begin+uint64_t(ms)*1000000;
            CHECK(!gRecovery.watchdogTick(gEnv.now) && !gRecovery.pending());
        }
        gEnv.now=begin+10000000000ull;
        CHECK(gRecovery.watchdogTick(gEnv.now) && gRecovery.pending());
        CHECK(adreno830_recovery_report_pending() && adreno830_recovery_gate()==A830GateRecovering);
        gOps.during=[&](const std::string &op) {
            if(op=="cpStart" || op=="replay") {
                CHECK(W->submit.wait(renderer,&ringclock,0,&gShell.status[WS])==kIOReturnTimeout);
                CHECK(W->submit.wait(culprit,&ringclock,0,&gShell.status[HOG])==kIOReturnTimeout);
                CHECK(!gPower.accessBegin(false));
#ifdef ADRENO830_MACOS
                if(op=="cpStart") {
                    A830PowerState::SuspendInfo info{};
                    CHECK(gPower.suspend(1000,&info)==A830ReturnNotResponding && !gPower.suspended());
                    CHECK(!gPower.resume(true,nullptr) && gPower.phase()==A830PowerRecovering);
                }
#endif
            }
        };
        /* The cap drops immediately before restart, while the power target
         * still describes the burst that was interrupted. */
        gPower.setQualificationExternal(2,2);
        CHECK(gPower.targetLevel()==4 && gRecovery.runPending()==kIOReturnSuccess);
        gOps.during=nullptr;
        CHECK(!adreno830_recovery_report_pending());
        CHECK(gPower.votedLevel()==2 && gPower.votedBus()==2 && gOps.lastArgs.level==2);
        CHECK(gShell.faults(HOG)==1 && !gShell.faults(WS) && !gShell.faults(BENCH));
        CHECK(gShell.plan.culprit_fence==culprit && gShell.plan.replay_jobs==2 && W->ring.replays()==2);
        CHECK(W->submit.wait(renderer,&ringclock,0)==kIOReturnTimeout && W->submit.outstanding()==2);
        CHECK(W->vm.unmap(W->handle)==kIOReturnBusy);
        complete(browser,W->ring.writeIndex());
        CHECK(!W->submit.wait(renderer,&ringclock,0,&gShell.status[WS]));
        CHECK(W->submit.wait(culprit,&ringclock,0,&gShell.status[HOG])==NativeAdrenoAbiFenceDiscarded);
        CHECK(W->submit.waitAll(&ringclock,0)==kIOReturnSuccess && W->object.deviceReferences()==1);
#ifdef ADRENO830_MACOS
        gHw.at(A830PowerWinGpu,G(A8XX_RBBM_STATUS))=0; // The CP peer is idle after completing both frames.
        CHECK(!gPower.suspend(1000,nullptr) && gPower.suspended());
        CHECK(!gPower.resume(true,nullptr) && !gPower.suspended() && gPower.phase()==A830PowerActive);
#endif
        const uint32_t after=submitJob(BENCH);
        CHECK(after==browser+1);
        complete(after,W->ring.writeIndex());
        CHECK(W->submit.waitAll(&ringclock,0)==kIOReturnSuccess);
        CHECK(W->vm.unmap(W->handle)==kIOReturnSuccess && W->object.deviceReferences()==0);
    }
}

int main()
{
    adreno830_profile_value=A830ProfileDesign;
    testCappedWindowCapture();
    testReplay();
    testSharedBackingAcrossIssueAndRecovery();
    testPageFaultIbOwner();
    testPageFaultIdleIbs();
    testWatchdogAllowsLongJob();
    testCulpritAfterHalt();
    testSharedRangeContextLoss();
    testDriverCauseAndIdle();
    testRepeatedCulprit();
    testRepeatedCulpritRefused();
    testHangDuringReplay();
    testFallbacks();
    testReplayFailure();
    testAbSwitch();
    testClientExitRecovery();
    testExitBehindRunningJob();
    testSiblingQueueSurvives();
    testClientExitWithFaultedHead();
    testRingReplay();
    testDailyLine();
    testDailyColdRecovery();
    testPriorityRecoveryAndSlumber();
    testWatchdogRollover();
    testTerminateThenRecover();
    delete W;W=nullptr;
    std::printf("PASS: A830 recovery replay end to end: culprit alone faulted (WindowServer kept), innocent jobs replayed with their own "
                "fences and context entries, S6 at the restart fence, the hold packet, culprit on the final fence, driver causes "
                "replay all, a connection barred after %u hangs in 60 s, third driver fault in 60 s final, hang during replay, poisoned/gap/room "
                "fallbacks, replay failure at S6.0x18, A/B switch, client-exit cancellation and reopen, no reset while an exited process's job waits behind another's, sibling queues kept, "
                "R3b daily vs strict, "
                "10 s watchdog on both sides of fence rollover, "
                "capped restart vote, page-fault IB and single-client attribution, 2 s watchdog bound and 1.5 s job, "
                "SMMU IRQ and slow watchdog, fault capture across CX collapse and restore, 3 no-progress hangs, driver loss and timed reopen (%u checks)\n",
                unsigned(NativeAdrenoHangLimit),gChecks);
    return 0;
}
