/* SPDX-License-Identifier: MIT */
/* W-097 (UniXNU-piano 2026-12-23): the GPU usage Activity Monitor shows, over the real VM, rings and execbuf code (SubmitRig.h). The
 * submit object charges each retiring job's start -> done span (A830CpTiming.h) to the connection that submitted it, and
 * NativeAdrenoUsage.h turns that into the registry figures. What a job is charged that lay in the middle while another ring's ran is
 * test_preempt.cpp's (shares).
 *   1. the span of one slot: exact ticks and nanoseconds, the tag, the order, the 48-bit wrap, the 10 s limit;
 *   2. the accounting at a retire (the interrupt's retireCompleted, a fenced wait, a teardown's waitRange): per owner, monotonic,
 *      untimed jobs counted apart (no stamps, stamps out of order, no slots attached), nothing for a job without an owner;
 *   3. a slot that jobs on another ring took while the job ran: 63 or more fences behind the newest it counts untimed;
 *   4. fault recovery: the culprit counts untimed; a job that runs again is charged that run;
 *   5. a client's death: its jobs keep charging its status until they retire, and none does later;
 *   6. Device Utilization % (nativeadrenousage::Utilization) and the refresh limit (Due);
 *   7. the published figures against the readers: SafeEjectGPU's apps_under_service (IOAccelSubmitter2 path) and Activity Monitor's
 *      per-process GPU % and GPU Time, from the keys and values the kernel publishes;
 *   8. submit, the CP, the retire and a registry reader racing on real threads.
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp A830Rings.cpp NativeAdrenoSubmit.cpp Adreno830Status.cpp tests/A830HostSched.cpp */
#include "SubmitRig.h"
#include "JobsDone.h"
#include "NativeAdrenoUsage.h"
#include <atomic>
#include <string>
#include <thread>

namespace ct=a830cptiming;
static constexpr uint64_t ns(uint64_t ticks) {return ct::TicksToNs(ticks);}
/* A slot as the CP writes it: the three counter stamps (CP_REG_TO_MEM, 64-bit), the tag last (CP_MEM_WRITE). */
static void stamp(volatile uint32_t *slots,uint32_t seq,uint64_t start,uint64_t end,uint64_t done)
{
    auto *slot=reinterpret_cast<volatile uint64_t *>(slots+ct::SlotWords*(seq&(ct::Slots-1)));
    slot[ct::StartWord/2]=start;slot[ct::EndWord/2]=end;slot[ct::DoneWord/2]=done;
}
static void tag(volatile uint32_t *slots,uint32_t seq) {slots[ct::SlotWords*(seq&(ct::Slots-1))+ct::TagWord]=seq;}

/* Jobs whose stamps the test writes itself, one after the other on the desktop's ring; nobody retires them but who is asked to. */
struct Told {
    SubmitRig rig;
    Told() {rig.cp.irq=[this] {rig.cp.rings.look();};}
    uint32_t job(uint32_t range,const NativeAdrenoStatus *owner)
    {
        const NativeAdrenoSubmitBuffer buffer{rig.handle,SubmitRig::Va,256};
        uint32_t fence=0;
        CHECK(!rig.submit->submit(&buffer,1,range*NativeAdrenoSubmitRangeQueues,&fence,nullptr,100+range,NativeAdrenoRingSourceRender
#ifdef ADRENO830_MACOS
            ,nullptr
#endif
            ,owner) && fence);
        return fence;
    }
    void stamps(uint32_t seq,uint64_t start,uint64_t end,uint64_t done) {stamp(rig.cp.timing(),seq,start,end,done);}
    void ran(uint32_t seq,uint64_t start,uint64_t ticks) {stamps(seq,start,start+ticks/2,start+ticks);tag(rig.cp.timing(),seq);}
    void complete(uint32_t fence) {CHECK(jobsDone(rig.cp,*rig.submit,fence));}
};

/* 1. The span of one slot. */
static unsigned spanCases()
{
    unsigned checks=0;
    alignas(8) uint32_t slots[ct::Slots*ct::SlotWords]={};
    const auto stamps=[&](uint32_t seq,uint64_t start,uint64_t end,uint64_t done) {stamp(slots,seq,start,end,done);};
    const auto ran=[&](uint32_t seq,uint64_t start,uint64_t ticks) {stamp(slots,seq,start,start+ticks/2,start+ticks);tag(slots,seq);};
    uint64_t ticks=0;
    CHECK(ct::TicksToNs(192)==10000 && ct::TicksToNs(19200000)==1000000000ull && ct::TicksToNs(1)==52);++checks;
    ran(5,1000,1920);
    CHECK(ct::Busy(slots,5,&ticks) && ticks==1920 && ns(ticks)==100000);++checks;
    CHECK(!ct::Busy(slots,69,&ticks) && !ct::Busy(slots,6,&ticks) && !ct::Busy(nullptr,5,&ticks) && !ct::Busy(slots,5,nullptr));++checks;
    stamps(5,1000,3000,2000);   /* end after done: not a span */
    CHECK(!ct::Busy(slots,5,&ticks));++checks;
    stamps(5,3000,3500,2000);   /* done before start: wraps to ~2^48 ticks, far past the limit */
    CHECK(!ct::Busy(slots,5,&ticks));++checks;
    stamps(5,ct::kCounterMask-99,ct::kCounterMask-49,92);   /* across the 48-bit wrap */
    CHECK(ct::Busy(slots,5,&ticks) && ticks==192);++checks;
    stamps(5,uint64_t(0xabcd)<<48|1000,uint64_t(0x1234)<<48|1500,2920);   /* bits above the counter's 48 are not the counter's */
    CHECK(ct::Busy(slots,5,&ticks) && ticks==1920);++checks;
    const uint64_t limit=uint64_t(ct::CounterHz)*ct::LimitSeconds;
    stamps(5,0,0,limit);
    CHECK(!ct::Busy(slots,5,&ticks));++checks;
    stamps(5,0,0,limit-1);
    CHECK(ct::Busy(slots,5,&ticks) && ticks==limit-1);++checks;
    return checks;
}

/* 2. The accounting at a retire. */
static unsigned retireCases()
{
    unsigned checks=0;
    Told p;
    NativeAdrenoSubmit &submit=*p.rig.submit;
    NativeAdrenoStatus a,b;
    const uint32_t fa=p.job(1,&a),fb=p.job(2,&b);
    p.ran(fa,1000,1920);p.ran(fb,3000,192);
    p.complete(fb);
    CHECK(!a.gpuNs() && !b.gpuNs());++checks;   /* nothing before the retire */
    p.rig.retire();
    CHECK(a.gpuNs()==100000 && b.gpuNs()==10000 && !a.untimed() && !b.untimed());++checks;
    /* A fenced wait retires and charges the same way; the figure only grows. */
    uint32_t f=p.job(1,&a);
    p.ran(f,5000,384);p.complete(f);
    CHECK(submit.wait(f,nullptr,0,&a)==kIOReturnSuccess && a.gpuNs()==120000);++checks;
    /* A teardown's waitRange retires through the same pass. */
    f=p.job(2,&b);
    p.ran(f,6000,1920);p.complete(f);
    CHECK(submit.waitRange(2*NativeAdrenoSubmitRangeQueues,NativeAdrenoSubmitRangeQueues,nullptr,0,102)==kIOReturnSuccess);
    CHECK(b.gpuNs()==110000);++checks;
    /* No stamps (the slot holds another job's tag): untimed, no time. */
    p.complete(p.job(1,&a));p.rig.retire();
    CHECK(a.untimed()==1 && a.gpuNs()==120000);++checks;
    /* Stamps out of order (end after done): untimed. */
    f=p.job(1,&a);
    p.stamps(f,100,900,500);tag(p.rig.cp.timing(),f);p.complete(f);p.rig.retire();
    CHECK(a.untimed()==2 && a.gpuNs()==120000);++checks;
    /* A job without an owner (a kernel connection's): nobody is charged. */
    f=p.job(3,nullptr);
    p.ran(f,7000,1920);p.complete(f);p.rig.retire();
    CHECK(a.gpuNs()==120000 && b.gpuNs()==110000 && a.untimed()==2 && !b.untimed());++checks;
    /* Without timing slots every job counts untimed. */
    submit.attachTiming(nullptr);
    f=p.job(2,&b);
    p.ran(f,8000,192);p.complete(f);p.rig.retire();
    CHECK(b.untimed()==1 && b.gpuNs()==110000);++checks;
    /* The last submission's time is the publish shell's (one mach time per accepted submission): a store, the newest wins. */
    CHECK(!a.submitted());a.noteSubmitted(77);a.noteSubmitted(78);
    CHECK(a.submitted()==78 && p.rig.settled());++checks;
    return checks;
}

/* 3. The slots go round by the fence while a long job is on an application's ring: the desktop's take its slot, and what is in it when it
 * ends is no span of its own. seq and seq + 64 share one; across the numbers' rollover, which skips 0, seq and seq + 63. */
static unsigned reuseCases()
{
    unsigned checks=0;
    constexpr uint64_t Ms=1000000;
    for(const uint32_t before:{0u,0xffffffc0u}) {
        SubmitRig p;
        p.submit->line().seed(before);
        NativeAdrenoStatus three[3],desktop;
        uint32_t fence[3];
        for(uint32_t i=0;i<3;++i) {fence[i]=p.job(1+i,0,1+i,&three[i]);p.cp.lasts[SubmitRig::Tag+1+i]=20*Ms;}
        CHECK(fence[0]==before+1);
        p.cp.work(5*Ms);
        unsigned jobs=0;
        const auto newest=[&] {return p.submit->lastSubmitted();};
        while(NativeAdrenoFenceDistance(fence[0],newest())<ct::Slots-1) {
            const uint32_t f=p.job(0,0,10,&desktop);
            ++jobs;
            for(unsigned i=0;i<1000 && p.open(f);++i)if(!p.cp.stepped())p.cp.pass(100000);
            CHECK(p.ok(f));
        }
        for(const uint32_t f:fence)CHECK(p.open(f));
        p.cp.work();
        /* 63 behind the newest is the margin the hole at the rollover needs. */
        CHECK(p.ok(fence[0]) && three[0].untimed()==1 && !three[0].gpuNs());++checks;
        /* the others are charged their own 20 ms and what the machine paused in them, not the 60 all three took */
        for(unsigned i=1;i<3;++i)CHECK(!three[i].untimed() && three[i].gpuNs()>=19*Ms && three[i].gpuNs()<=26*Ms);
        ++checks;
        CHECK(!desktop.untimed() && desktop.gpuNs() && desktop.gpuNs()<jobs*Ms && p.settled());++checks;
    }
    return checks;
}

/* 4. Fault recovery: the job the CP passed is charged, the culprit counts untimed, and another program's runs again and is charged that
 * run (its first left only a start stamp). */
static unsigned recoveryCases()
{
    unsigned checks=0;
    Told p;
    NativeAdrenoStatus passed,culprit,innocent;
    const uint32_t one=p.job(0,&passed),two=p.job(3,&culprit);
    p.ran(one,1000,384);
    p.stamps(two,2000,2100,0);
    p.complete(one);
    const uint32_t three=p.job(5,&innocent);
    NativeAdrenoSubmitRewind rewound=p.rig.recover(true);
    CHECK(rewound.culprit_fence==two && rewound.others==1 && passed.gpuNs()==ns(384) && !passed.untimed());++checks;
    CHECK(p.rig.gone(two) && culprit.untimed()==1 && !culprit.gpuNs());++checks;
    p.ran(three,9000,1920);p.complete(three);p.rig.retire();
    CHECK(innocent.gpuNs()==ns(1920) && !innocent.untimed() && p.rig.settled());++checks;
    return checks;
}

/* 5. A client's death. */
static unsigned deathCases()
{
    unsigned checks=0;
    Told p;
    auto *dead=new NativeAdrenoStatus;
    NativeAdrenoStatus other,next;
    const auto reaped=[&] {return p.rig.submit->waitRange(4*NativeAdrenoSubmitRangeQueues,NativeAdrenoSubmitRangeQueues,nullptr,0,104);};
    const uint32_t fd=p.job(4,dead),fo=p.job(5,&other);
    /* The connection closes with its job in flight: its teardown's wait gives up (the publish shell keeps the core as an orphan). */
    CHECK(reaped()==kIOReturnTimeout);
    p.ran(fd,1000,1920);p.ran(fo,4000,192);p.complete(fo);
    /* The orphan's sweep (reapOrphans: releaseAll's zero-timeout waitRange) retires it, charging the closed connection's status. */
    CHECK(reaped()==kIOReturnSuccess && dead->gpuNs()==ns(1920) && other.gpuNs()==ns(192));++checks;
    delete dead;   /* what reapOrphans does once releaseAll succeeded */
    /* The job slot of range 4 serves the next connection there: only its status is charged. */
    for(unsigned i=0;i<10;++i) {
        const uint32_t f=p.job(4,&next);
        p.ran(f,10000+i*1000,192);p.complete(f);p.rig.retire();
    }
    CHECK(next.gpuNs()==10*ns(192) && !next.untimed() && p.rig.settled());++checks;
    return checks;
}

/* 6. Device Utilization % and the refresh limit. */
static unsigned utilizationCases()
{
    using nativeadrenousage::Utilization;
    constexpr uint64_t ms=nativeadrenousage::kMsNs;
    unsigned checks=0;
    Utilization u;
    CHECK(u.sample(10000*ms,0,455)==46 && !u.lastFromRing());++checks;   /* the first read: the governor's last 100 ms */
    CHECK(u.sample(11000*ms,500*ms,0)==50 && u.lastFromRing());++checks;   /* a reader once a second gets its own second */
    CHECK(u.sample(12000*ms,750*ms,0)==25);++checks;
    CHECK(u.sample(12300*ms,850*ms,999)==27);++checks;   /* a reader in between: 0.9 s or more back ([11 s, 12.3 s]: 350 / 1300) */
    CHECK(u.sample(13000*ms,950*ms,999)==20);++checks;   /* the once-a-second reader still gets [12 s, 13 s]: 12.3 s is too young */
    CHECK(u.sample(13050*ms,951*ms,0)==19);++checks;   /* within a step of the last (no checkpoint): [12 s, 13.05 s], 201 / 1050 */
    CHECK(u.sample(14000*ms,1950*ms,0)==100);++checks;   /* busy all the way (clamped at 100) */
    CHECK(u.sample(14000*ms+1,4000*ms,0)==100);++checks;   /* a busy past the span is clamped, never above 100 */
    CHECK(u.sample(21000*ms,4000*ms,123)==12 && !u.lastFromRing());++checks;   /* every usable checkpoint older than 5 s */
    CHECK(u.sample(22000*ms,4500*ms,0)==50 && u.lastFromRing());++checks;
    CHECK(u.sample(23000*ms,100*ms,777)==78 && !u.lastFromRing());++checks;   /* the busy went back (a new governor): over again */
    CHECK(u.sample(24000*ms,600*ms,0)==50);++checks;
    CHECK(Utilization::Percent(1,3)==33 && Utilization::Percent(2,3)==67 && Utilization::Percent(5,0)==0 &&
          Utilization::Percent(1,200)==1 && Utilization::Percent(1,201)==0);++checks;
    uint64_t at=0;
    CHECK(nativeadrenousage::Due(&at,1000*ms) && at==1000*ms);++checks;
    CHECK(!nativeadrenousage::Due(&at,1099*ms) && at==1000*ms);++checks;
    CHECK(nativeadrenousage::Due(&at,1100*ms) && at==1100*ms);++checks;
    CHECK(nativeadrenousage::Due(&at,900*ms) && at==900*ms);++checks;   /* a clock behind the last refresh refreshes */
    return checks;
}

/* 7. The published figures against their readers. */
struct Entry {
    std::vector<std::string> classes;   /* the class chain, as IOObjectConformsTo walks it */
    std::string creator;                /* IOUserClientCreator: IOCopyLogNameForPID's "pid %d, " + the process name */
    std::map<std::string,uint64_t> numbers;
};
static bool conforms(const Entry &e,const char *name)
{
    for(const auto &c:e.classes)if(c==name)return true;
    return false;
}
struct App {uint64_t gpu=0,last=0;};
/* SafeEjectGPU apps_under_service (27.3): the IOGPUDeviceUserClient and IOAccelDevice2 paths first, then IOAccelSubmitter2's: the
 * creator scanned "pid %lu, %[^\n]" (both fields), the reader's own pid skipped, accumulatedGPUTime summed and lastSubmittedTime
 * the newest per pid, a missing key 0. */
static std::map<unsigned long,App> appsUnderService(const std::vector<Entry> &children,unsigned long self)
{
    std::map<unsigned long,App> apps;
    for(const auto &e:children) {
        if(conforms(e,"IOGPUDeviceUserClient") || conforms(e,"IOAccelDevice2") || !conforms(e,"IOAccelSubmitter2"))continue;
        unsigned long pid=0;char name[256];
        if(std::sscanf(e.creator.c_str(),"pid %lu, %255[^\n]",&pid,name)!=2 || pid==self)continue;
        const auto gpu=e.numbers.find("accumulatedGPUTime"),last=e.numbers.find("lastSubmittedTime");
        App &app=apps[pid];
        app.gpu+=gpu==e.numbers.end()?0:gpu->second;
        const uint64_t when=last==e.numbers.end()?0:last->second;
        if(when>app.last)app.last=when;
    }
    return apps;
}
static Entry client(int pid,const char *name,const NativeAdrenoStatus &status)
{
    Entry e{{"AGXDeviceUserClient",nativeadrenousage::kSubmitterClass,"IOUserClient","IOService"},{},{}};
    char creator[64];
    std::snprintf(creator,sizeof creator,"pid %d, %s",pid,name);
    e.creator=creator;
    nativeadrenousage::ClientProperties(status,[&](const char *key,uint64_t value) {e.numbers[key]=value;});
    return e;
}
static unsigned readerCases()
{
    unsigned checks=0;
    /* The names, byte for byte, as the 27.3 SafeEjectGPU binary has them. */
    CHECK(!std::strcmp(nativeadrenousage::kPerformanceStatistics,"PerformanceStatistics") &&
          !std::strcmp(nativeadrenousage::kDeviceUtilization,"Device Utilization %") &&
          !std::strcmp(nativeadrenousage::kAccumulatedGpuTime,"accumulatedGPUTime") &&
          !std::strcmp(nativeadrenousage::kLastSubmittedTime,"lastSubmittedTime") &&
          !std::strcmp(nativeadrenousage::kSubmitterClass,"IOAccelSubmitter2"));++checks;
    CHECK(nativeadrenousage::clientKey("accumulatedGPUTime") && nativeadrenousage::clientKey("lastSubmittedTime") &&
          !nativeadrenousage::clientKey("accumulatedGPUTim") && !nativeadrenousage::clientKey("lastSubmittedTimes") &&
          !nativeadrenousage::clientKey(nullptr) && nativeadrenousage::keyIs("PerformanceStatistics","PerformanceStatistics") &&
          !nativeadrenousage::keyIs("Performance","PerformanceStatistics"));++checks;
    /* Three connections of two processes, charged by the real submit and retire path. */
    Told p;
    NativeAdrenoStatus ws1,ws2,maps;
    const auto second=[&](uint64_t ws1Ticks,uint64_t ws2Ticks,uint64_t mapsTicks,uint64_t mach) {
        uint32_t f=0;
        f=p.job(0,&ws1);p.ran(f,1000,ws1Ticks);ws1.noteSubmitted(mach);
        f=p.job(1,&ws2);p.ran(f,1000,ws2Ticks);ws2.noteSubmitted(mach+5);
        f=p.job(2,&maps);p.ran(f,1000,mapsTicks);maps.noteSubmitted(mach+9);
        p.complete(f);
        p.rig.retire();
    };
    const auto table=[&] {
        return std::vector<Entry>{client(100,"WindowServer",ws1),client(100,"WindowServer",ws2),client(200,"Maps",maps),
            client(300,"Activity Monitor",maps)};   /* the reader's own connection: skipped */
    };
    second(1920,960,5760,24000000);
    const auto first=appsUnderService(table(),300);
    CHECK(first.size()==2 && first.at(100).gpu==ns(1920)+ns(960) && first.at(200).gpu==ns(5760));++checks;
    CHECK(first.at(100).last==24000005 && first.at(200).last==24000009);++checks;   /* the newest per pid, mach time */
    second(3840,0,1920,48000000);
    const auto next=appsUnderService(table(),300);
    /* Activity Monitor: share = the pid's delta / every pid's delta x Device Utilization %; GPU Time = accumulatedGPUTime / 1e9. */
    const double utilization=40;
    const double dws=double(next.at(100).gpu-first.at(100).gpu),dmaps=double(next.at(200).gpu-first.at(200).gpu);
    CHECK(dws==double(ns(3840)) && dmaps==double(ns(1920)));++checks;
    const double wsShare=dws/(dws+dmaps)*utilization,mapsShare=dmaps/(dws+dmaps)*utilization;
    CHECK(wsShare>26.66 && wsShare<26.67 && mapsShare>13.33 && mapsShare<13.34);++checks;
    CHECK(double(next.at(100).gpu)/1e9==double(ns(1920)+ns(960)+ns(3840))/1e9 && next.at(100).gpu==350000);++checks;   /* 0.00035 s */
    /* A missing figure (a connection opened, nothing refreshed yet) reads as 0 and adds nothing; an empty creator name is skipped. */
    Entry fresh{{"AGXDeviceUserClient","IOAccelSubmitter2"},"pid 400, Fresh",{}};
    Entry nameless{{"AGXDeviceUserClient","IOAccelSubmitter2"},"pid 401, ",{{"accumulatedGPUTime",5}}};
    Entry plain{{"PianoGLSurfaceClient","IOUserClient"},"pid 402, GL",{{"accumulatedGPUTime",5}}};
    const auto odd=appsUnderService({fresh,nameless,plain},300);
    CHECK(odd.size()==1 && odd.at(400).gpu==0 && odd.at(400).last==0);++checks;
    CHECK(p.rig.settled());
    return checks;
}

/* 8. Racing threads: one submitter for two connections, the CP, the interrupt's retire, and a reader of the registry figures. */
static unsigned raceCases(unsigned *jobs_out)
{
    unsigned checks=0;
    SubmitRig p;
    constexpr uint32_t kJobs=600;
    NativeAdrenoStatus owners[2];
    uint64_t expect[2]={};
    std::atomic<bool> submitting{true};
    std::atomic<int> failure{0};
    std::atomic<uint64_t> reads{0};
    nativeadrenousage::Utilization utilization;
    uint64_t refreshedAt=0;
    unsigned refreshes=0;
    /* Job k (fence k + 1) is owners[k % 2]'s, all on the desktop's ring. */
    const NativeAdrenoSubmitBuffer buffer{p.handle,SubmitRig::Va,256};
    std::thread submitter([&] {
        for(uint32_t k=0;k<kJobs;) {
            uint32_t fence=0;
            const IOReturn status=p.submit->submit(&buffer,1,(1+k%2)*NativeAdrenoSubmitRangeQueues,&fence,nullptr,1+k%2,NativeAdrenoRingSourceRender
#ifdef ADRENO830_MACOS
                ,nullptr
#endif
                ,&owners[k%2]);
            if(status==kIOReturnSuccess) {owners[k%2].noteSubmitted(k+1);++k;continue;}
            if(status!=kIOReturnBusy && status!=NativeAdrenoSubmitRetry) {failure.store(int(status));break;}
            std::this_thread::yield();
        }
        submitting.store(false,std::memory_order_release);
    });
    std::thread gpu([&] {
        for(uint32_t done=0;done<kJobs && !failure.load();) {
            {
                NativeAdrenoSubmitGuard held(p.submit.get(),NativeAdrenoSubmitLockRing);
                if(p.cp.step()) {
                    uint64_t ticks=0;
                    if(!ct::Busy(p.cp.timing(),++done,&ticks))failure.store(-2);
                    expect[(done-1)%2]+=ns(ticks);
                    continue;
                }
            }
            std::this_thread::yield();
        }
    });
    const auto running=[&] {return !failure.load() && (submitting.load(std::memory_order_acquire) || p.submit->outstanding());};
    std::thread retirer([&] {
        while(running()) {
            if(const IOReturn status=p.submit->retireCompleted()) {failure.store(int(status));break;}
            std::this_thread::yield();
        }
    });
    std::thread reader([&] {
        uint64_t seen[2]={},last[2]={};
        for(uint64_t now=1;running() || now==1;now+=37) {
            for(unsigned i=0;i<2;++i) {
                const uint64_t gpuTime=owners[i].gpuNs(),when=owners[i].submitted();
                if(gpuTime<seen[i] || when<last[i])failure.store(-1);   /* each figure only grows */
                seen[i]=gpuTime;last[i]=when;
            }
            if(nativeadrenousage::Due(&refreshedAt,now*nativeadrenousage::kMsNs)) {
                ++refreshes;
                (void)utilization.sample(now*nativeadrenousage::kMsNs,(owners[0].gpuNs()+owners[1].gpuNs())/1000,0);
            }
            reads.fetch_add(1,std::memory_order_relaxed);
            std::this_thread::yield();
        }
    });
    submitter.join();gpu.join();retirer.join();reader.join();
    CHECK(failure.load()==0);
    p.retire();
    CHECK(expect[0] && expect[1] && owners[0].gpuNs()==expect[0] && owners[1].gpuNs()==expect[1]);++checks;   /* every job once, to its owner */
    CHECK(!owners[0].untimed() && !owners[1].untimed());++checks;
    CHECK(owners[0].submitted()==kJobs-1 && owners[1].submitted()==kJobs);++checks;
    CHECK(p.submit->stats().completed==kJobs && reads.load()>0 && refreshes>0 && p.settled());++checks;
    *jobs_out=kJobs;
    return checks;
}

int main()
{
    const unsigned spans=spanCases(),retires=retireCases(),reuse=reuseCases(),recovery=recoveryCases(),death=deathCases();
    const unsigned utilization=utilizationCases(),readers=readerCases();
    unsigned jobs=0;
    const unsigned race=raceCases(&jobs);
    std::printf("PASS: GPU usage (W-097): %u span checks, %u retire checks (per owner, monotonic, untimed apart), %u slot-reuse checks (63 "
        "behind while the desktop's ring went on, across the fence rollover), %u recovery checks, %u client-death checks, %u "
        "utilization/refresh checks, %u reader checks, %u race checks over %u jobs on 4 threads\n",
        spans,retires,reuse,recovery,death,utilization,readers,race,jobs);
    return 0;
}
