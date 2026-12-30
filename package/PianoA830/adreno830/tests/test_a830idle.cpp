/* SPDX-License-Identifier: MIT */
/* host-test: A830Dcvs.cpp A830PowerState.cpp A830Recovery.cpp platform/sm8750/Sm8750Tsens.c
 * UniXNU-piano: the GPU's idle policy (A830Idle.h, piano-gpu-idle). Both passes: the display scanout's DDR floor on piano's bus
 * table, the idle votes' state machine (down after the quiet time, up at the next submission or when the GPU is not quiet, a failure
 * ends them), which transitions get a line. ADRENO830_MACOS pass: the DCVS without its wake boost keeps an isolated frame, the login
 * screen's frames and a light 120 Hz desktop at the floor, its idle window stretches to 250 ms and the first submission still wakes the
 * service thread (16 ms windows again), the idle tick hook sees quiet and the newest submission, and a failed P1 slumber (entry or wake)
 * ends P1 for the boot. The idle rails' TCS: test_sm8750_rpmh. */
#include "A830PowerFakes.h"
#include "A830Idle.h"
#include <cstdio>

static void testScanoutLevel()
{
    CHECK(A830DdrLevelForPeak(kDdr,12,0)==0);
    CHECK(A830DdrLevelForPeak(kDdr,12,4257792)==3);
    CHECK(A830DdrLevelForPeak(kDdr,12,6671875)==5);
    CHECK(A830DdrLevelForPeak(kDdr,12,UINT32_MAX)==11);
    CHECK(A830DdrLevelForPeak(nullptr,0,4257792)==0);
}

static void testVotes()
{
    constexpr uint64_t Ms=1000000;
    A830IdleVotes v;
    uint64_t next=0;
    const uint64_t t0=100*Ms;
    CHECK(v.step(t0+500*Ms,true,t0,1000,&next)==A830IdleKeep && next==t0+1000*Ms);
    CHECK(v.step(t0+999*Ms,false,t0,1000,&next)==A830IdleKeep && next==0);      /* work in flight: no deadline, no change */
    CHECK(v.step(t0,true,t0+5,1000,&next)==A830IdleKeep && next==t0+5+1000*Ms); /* stamped after now was read */
    CHECK(v.step(t0+1000*Ms,true,t0,1000,&next)==A830IdleDown);
    v.done(A830IdleDown,true,t0+1000*Ms,t0);
    CHECK(v.down && v.downs==1);
    CHECK(v.step(t0+60000*Ms,true,t0,1000,&next)==A830IdleKeep && next==0);     /* still quiet: held */
    CHECK(v.step(t0+60001*Ms,true,t0+60000*Ms,1000,&next)==A830IdleUp);         /* a submission */
    v.done(A830IdleUp,true,t0+60001*Ms,t0+60000*Ms);
    CHECK(!v.down && v.ups==1);
    CHECK(v.step(t0+61001*Ms,true,t0+60000*Ms,1000,&next)==A830IdleDown);
    v.done(A830IdleDown,true,t0+61001*Ms,t0+60000*Ms);
    CHECK(v.step(t0+61002*Ms,false,t0+60000*Ms,1000,&next)==A830IdleUp);        /* not quiet (a recovery): up */
    v.done(A830IdleUp,false,t0+61002*Ms,t0+60000*Ms);
    CHECK(v.blocked && v.down && v.failures==1);
    CHECK(v.step(t0+61003*Ms,true,t0+61003*Ms,1000,&next)==A830IdleUp);          /* recorded down: Up is tried again on activity */
    v.done(A830IdleUp,true,t0+61003*Ms,t0+61003*Ms);
    CHECK(!v.down && v.step(t0+90000*Ms,true,t0+61003*Ms,1000,&next)==A830IdleKeep);   /* blocked: never down again */
    A830IdleVotes w;
    CHECK(w.step(t0+1000*Ms,true,t0,1000,&next)==A830IdleDown);
    w.done(A830IdleDown,false,t0+1000*Ms,t0);
    CHECK(w.blocked && !w.down && w.step(t0+5000*Ms,true,t0,1000,&next)==A830IdleKeep);
    unsigned logged=0;
    for(uint32_t n=0;n<=1000;++n)logged+=A830IdleLogged(n)?1:0;
    CHECK(logged==8+3 && A830IdleLogged(10) && !A830IdleLogged(9) && !A830IdleLogged(0));   /* 1..8, 10, 100, 1000 */
}

/* gpu-votes-follow (A830Idle.h): the host's own peak is the idle base or the CPU step, never the GPU's bus (the GMU votes that). */
static void testFollowNeed()
{
    auto need=[](uint32_t cpu,uint32_t step=2400,uint8_t topLevel=11) {return A830FollowNeedOf(5,topLevel,cpu,step);};
    CHECK(need(0).ddrLevel==5 && need(0).reason==A830FollowDisplay && need(2399).ddrLevel==5);
    /* At the threshold level 8; 800 MHz above it the top; 0 = no CPU input */
    CHECK(need(2400).ddrLevel==8 && need(2400).reason==A830FollowCpu);
    CHECK(need(3199).ddrLevel==8 && need(3200).ddrLevel==11 && need(3200).reason==A830FollowCpuTop);
    CHECK(need(4000,0).ddrLevel==5);
    /* Never above the boot vote S5 left */
    CHECK(need(3200,2400,9).ddrLevel==9 && need(2400,2400,6).ddrLevel==6 && need(0,2400,4).ddrLevel==4);
    /* The CPU switch's values */
    CHECK(A830FollowCpuValid(0) && A830FollowCpuValid(1000) && A830FollowCpuValid(5000) && !A830FollowCpuValid(999) &&
          !A830FollowCpuValid(5001) && !A830FollowCpuValid(1));
}
#ifdef ADRENO830_MACOS
static A830PowerState gPower;
static A830Recovery gRecovery;
static A830Dcvs gDcvs;
static unsigned gIdleTicks,gIdleQuiet;
static uint64_t gIdleLast;
static uint8_t gNotedLevel=0xff;
static unsigned gNotes;
static uint32_t gNotedAverage;
static void noteLevel(void *,uint8_t level,uint32_t avgKbps) {gNotedLevel=level;gNotedAverage=avgKbps;++gNotes;}
static uint64_t idleTick(void *,uint64_t,bool quiet,uint64_t lastSubmit)
{
    /* gpu-votes-follow: the level is noted right before each idle tick */
    CHECK(!gNotes || gNotedLevel!=0xff);
    ++gIdleTicks;
    gIdleQuiet+=quiet?1:0;
    gIdleLast=lastSubmit;
    return 0;
}
static constexpr uint64_t WindowNs=16000000ull;

static void boot(A830DcvsConfig config,const A830PowerConfig &power=A830PowerConfig{},bool hook=false)
{
    resetAll();
    CHECK(gPower.init(power,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    CHECK(gRecovery.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,gRecoveryOps,&gPower)==kIOReturnSuccess);
    gPower.start(config.initialLevel,config.initialBus);
    A830DcvsOps ops=gDcvsOps;
    if(hook) {ops.idleTick=idleTick;ops.noteLevel=noteLevel;}
    CHECK(gDcvs.init(config,kTable,gIo,gPowerEnv,ops,&gPower,&gRecovery,nullptr)==kIOReturnSuccess);
    CHECK(gDcvs.start()==kIOReturnSuccess);
    gIdleTicks=gIdleQuiet=0;gIdleLast=0;gNotedLevel=0xff;gNotes=0;
}

/* One window of `busy` permille; `submit` adds a submission (and retires it at once). Returns the next deadline. */
static uint64_t step(uint32_t busy,bool submit,uint64_t ns=WindowNs)
{
    gEnv.now+=ns;
    gHw.busyTicks+=uint64_t(A830_XO_HZ)*ns/1000000000ull*busy/1000;
    if(submit) {gDcvs.noteSubmit();++gOps.lastSubmitted;gOps.retired=gOps.lastSubmitted;}
    return gDcvs.serviceTick(gEnv.now);
}

static void testDcvsFloor()
{
    A830DcvsConfig config;
    config.initialLevel=1;config.initialBus=2;
    boot(config);
    for(int i=0;i<10;++i)step(0,false);
    for(int i=0;i<10;++i)step(0,false,100000000ull);   /* quiet for a second */
    CHECK(gDcvs.level()==1);
    /* An idle GPU has no window but the status row's. */
    const uint32_t windows=gDcvs.stats().windows;
    for(int i=0;i<10;++i)step(0,false);
    CHECK(gDcvs.stats().windows<=windows+1);
    /* An isolated frame after idle woke the thread and has 700 MHz or more (the unreadable sensors' 607 MHz here) until a window has
     * measured it: light, it goes back to the floor. */
    const unsigned wakes=gEnv.wakes;
    const uint64_t next=step(150,true,1000000ull);
    CHECK(gEnv.wakes==wakes+1 && next<=gEnv.now+WindowNs && gDcvs.level()==7);   /* and the windows are 16 ms again */
    step(20,false);
    CHECK(gDcvs.level()==1 && gDcvs.stats().resumes==1);
    /* A saturated load still climbs. */
    for(int i=0;i<4;++i)step(950,true);
    CHECK(gDcvs.level()>1);
    /* Sparse login frames, 96 ms apart: the floor but for the window each resumes at. */
    boot(config);
    for(int i=0;i<20;++i)step(0,false,100000000ull);
    unsigned above=0;
    for(int frame=0;frame<100;++frame) {
        step(50,true);
        above+=gDcvs.level()>1?1:0;
        for(int i=0;i<5;++i) {step(0,false);above+=gDcvs.level()>1?1:0;}
    }
    CHECK(above==100);
    boot(config);
    step(0,true);step(0,true);
    for(int i=0;i<200;++i) {
        gDcvs.noteFrame(gEnv.now+WindowNs-1000000,gEnv.now+WindowNs,0,0);
        step(640,true);
        CHECK(gDcvs.level()==1);
    }
    /* Without display frames for 70 ms, the same 64 % busy work targets 45 % (BusyAlone) and leaves the floor. */
    for(int i=0;i<6;++i)step(640,true);
    CHECK(gDcvs.level()>1);
}

static void testIdleHook()
{
    A830DcvsConfig config;
    config.initialLevel=1;config.initialBus=2;
    boot(config,A830PowerConfig{},true);
    step(0,true);
    CHECK(gIdleTicks>=1 && gIdleQuiet>=1 && gIdleLast==gEnv.now);
    const unsigned quiet=gIdleQuiet;
    gOps.lastSubmitted+=1;   /* in flight */
    step(500,false);
    CHECK(gIdleQuiet==quiet);
    gOps.retired=gOps.lastSubmitted;
    step(0,false);
    CHECK(gIdleQuiet==quiet+1);
    /* gpu-votes-follow: the DCVS hands the hook its level before every idle tick; a saturated load climbs and the noted level with it
     * (the higher of the DCVS's and the acknowledged one) */
    CHECK(gNotes==gIdleTicks && gNotedLevel==gDcvs.level());
    for(int i=0;i<6;++i)step(950,true);
    CHECK(gDcvs.level()>1 && gNotedLevel>=gDcvs.level() && gNotedLevel>=gPower.votedLevel() && gNotes==gIdleTicks);
}

/* The DRAM average the host is told is the last window's work: a quarter of the rate of the bus it ran at (Linux a6xx_gmu.c), over four
 * channels, times its busy share. A deadline raises the GMU's bus, the peak, at once and leaves the average to the work that follows;
 * a thermal ceiling lowers both; no work, a restarted GMU and a GPU that is not up state none. */
static void testWorkAverage()
{
    A830DcvsConfig config;
    config.initialLevel=1;config.initialBus=2;
    boot(config,A830PowerConfig{},true);
    auto work=[](uint8_t bus,uint32_t busy) {return uint32_t(uint64_t(kDdr[bus])*busy/1000);};
    step(0,true);
    CHECK(gNotedLevel==1 && gNotedAverage==0);
    step(500,true);
    CHECK(gNotedAverage==work(2,500));
    uint8_t ran=0;
    for(int i=0;i<8;++i) {ran=gDcvs.bus();step(950,true);CHECK(gNotedAverage==work(ran,950));}
    const uint32_t hot=gNotedAverage;
    CHECK(ran>=3 && hot>work(2,1000));
    adreno830_dcvs_set_ceiling(160000);
    step(950,true);
    CHECK(gNotedLevel==1 && (gOps.votes.back().second&0xffu)==2);      /* the peak at once, through the GMU */
    step(950,true);
    CHECK(gNotedAverage==work(2,950) && gNotedAverage<hot);
    adreno830_dcvs_set_ceiling(0);
    for(int i=0;i<12;++i)step(0,false);
    CHECK(gNotedAverage==0);
    ++gOps.lastSubmitted;
    adreno830_dcvs_fence_deadline(gOps.lastSubmitted,gEnv.now+8000000ull);
    gDcvs.serviceTick(gEnv.now);
    CHECK((gOps.votes.back().second&0xffu)>2 && gNotedLevel==gOps.votes.back().first && gNotedAverage==0);
    ran=gDcvs.bus();
    step(700,false,4000000ull);
    gOps.retired=gOps.lastSubmitted;
    step(700,true,12000000ull);
    CHECK(gNotedAverage>0 && gNotedAverage<=work(ran,1000));
    gPower.lock();CHECK(gPower.beginRecovery()==kIOReturnSuccess);gPower.unlock();
    gDcvs.serviceTick(gEnv.now+=1000000);
    CHECK(gNotedLevel==0 && gNotedAverage==0);
    gPower.lock();gPower.endRecovery(true,1,2);gPower.unlock();
    gDcvs.serviceTick(gEnv.now+=1000000);
    CHECK(gNotedLevel==1 && gNotedAverage==0);
}

/* The external ceiling (adreno830_dcvs_set_ceiling: PianoThermal's passive trip, later Low Power Mode): it wakes the thread once per
 * change, holds the governor and every boost under it from the next tick, below the table means the lowest level, 0 gives the other
 * ceilings back, and one set before S10 holds from the first vote of the fixed mode. */
static void testCeiling()
{
    A830DcvsConfig config;
    config.initialLevel=1;config.initialBus=2;
    boot(config);
    for(int i=0;i<10;++i)step(950,true);
    CHECK(gDcvs.level()>=5 && gDcvs.externalCeiling()==0);
    const unsigned wakes=gEnv.wakes;
    adreno830_dcvs_set_ceiling(342000);
    adreno830_dcvs_set_ceiling(342000);
    CHECK(gEnv.wakes==wakes+1);
    step(950,true);
    CHECK(gDcvs.externalCeiling()==3 && gDcvs.ceiling()==3 && gDcvs.level()==3 && gOps.votes.back().first==3);
    for(int i=0;i<20;++i) {step(950,true);CHECK(gDcvs.level()<=3);}
    adreno830_dcvs_set_ceiling(1);
    step(950,true);
    CHECK(gDcvs.ceiling()==1 && gDcvs.level()==1);
    adreno830_dcvs_set_ceiling(0);
    for(int i=0;i<10;++i)step(950,true);
    CHECK(gDcvs.externalCeiling()==0 && gDcvs.level()>3);
    /* Fixed mode (pagani-gpu-dcvs=0, perf level 9), the ceiling set before the DCVS starts: the start's vote is under it. */
    adreno830_dcvs_set_ceiling(443000);
    A830DcvsConfig fixed;
    fixed.governor=false;fixed.fixedLevel=9;fixed.initialLevel=1;fixed.initialBus=2;
    boot(fixed);
    CHECK(!gOps.votes.empty() && gOps.votes[0].first==5 && gDcvs.externalCeiling()==5);
    step(0,false);
    CHECK(gDcvs.level()==5);
    adreno830_dcvs_set_ceiling(0);
    step(0,false);
    CHECK(gDcvs.level()==gDcvs.ceiling() && gDcvs.level()>5);
}

static uint32_t gSinkCause;
static void sink(void *,uint8_t cause,uint64_t) {gSinkCause=cause;}
static void runPower(unsigned ms)
{
    const uint64_t end=gEnv.now+uint64_t(ms)*1000000;
    while(gEnv.now<end) {
        const uint64_t next=gPower.tick(gEnv.now);
        gEnv.now=next>gEnv.now && next<end?next:gEnv.now+1000000;
    }
}

static void testSlumberBlocked()
{
    A830PowerConfig power;power.slumber=A830SlumberFull;power.idleMs=1000;power.touchPrewake=false;
    resetAll();gSinkCause=0;
    CHECK(gPower.init(power,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    gPower.setFaultSink(sink,nullptr);
    gPower.start(1,2);
    gOps.fail["rsccSleep"]=kIOReturnTimeout;
    runPower(1100);
    CHECK(gPower.phase()==A830PowerRecovering && gSinkCause==A830FaultSlumber && gPower.stats().slumberBlocked);
    gPower.lock();CHECK(gPower.beginRecovery()==kIOReturnSuccess);gPower.endRecovery(true,1,2);gPower.unlock();
    gOps.calls.clear();
    runPower(5000);
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().entries==0 && gOps.calls.empty());
    /* A failed wake: the same. */
    resetAll();gSinkCause=0;
    CHECK(gPower.init(power,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    gPower.setFaultSink(sink,nullptr);
    gPower.start(1,2);
    runPower(1100);
    CHECK(gPower.phase()==A830PowerSlumber && !gPower.stats().slumberBlocked);
    gOps.fail["gmuStart"]=kIOReturnTimeout;
    CHECK(gPower.acquire()!=kIOReturnSuccess);
    CHECK(gPower.phase()==A830PowerRecovering && gSinkCause==A830FaultWake && gPower.stats().slumberBlocked);
    gPower.lock();gPower.beginRecovery();gPower.endRecovery(true,1,2);gPower.unlock();
    const uint32_t entries=gPower.stats().entries;
    runPower(5000);
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().entries==entries);
    /* Without a failure P1 sleeps and wakes again and again. */
    resetAll();
    CHECK(gPower.init(power,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    gPower.setFaultSink(sink,nullptr);
    gPower.start(1,2);
    for(int i=0;i<3;++i) {
        runPower(1100);
        CHECK(gPower.phase()==A830PowerSlumber);
        CHECK(gPower.acquire()==kIOReturnSuccess);
        gPower.release();
    }
    CHECK(gPower.stats().entries==3 && gPower.stats().wakes==3 && !gPower.stats().slumberBlocked);
}

/* gpu-slumber (2026-11-29): mode 1's full slumber as a run-time switch on a boot that configured no P1 (the daily line: P0). Off:
 * P0 as before however long the quiet. On: the full slumber (S1..S10) after the switch's quiet time, counted from
 * the newest activity; GX off or still on after S9 counted; a submission wakes it with the RSC wake and the CX restore; a new quiet time at once; off while asleep leaves it asleep until the next submission and then no more; a failed entry ends
 * it for the boot; a boot-configured P1 is not changed by the switch; without the cycle operations the switch does nothing. */
static void submitOne() {++gOps.lastSubmitted;gOps.retired=gOps.lastSubmitted;}
static void testLiveSlumber()
{
    A830PowerConfig power;power.touchPrewake=false;
    resetAll();gSinkCause=0;
    CHECK(gPower.init(power,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    gPower.setFaultSink(sink,nullptr);
    gPower.start(2,2);
    CHECK(gPower.liveSlumberMs()==0);
    runPower(5000);
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().entries==0 && gOps.calls.empty() && gHw.log.empty());   /* off */
    gPower.setLiveSlumber(1000);
    CHECK(gPower.liveSlumberMs()==1000);
    submitOne();
    runPower(900);
    CHECK(gPower.phase()==A830PowerActive && gOps.calls.empty());   /* the quiet counts from the newest submission */
    gHw.at(A830PowerWinGmu,M(A8XX_GMUCX_GFX_PWR_CLK_STATUS))=A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF;
    runPower(200);
    CHECK(gPower.phase()==A830PowerSlumber && !gPower.cxOn() && gPower.cxLost() && gPower.rsccSlept());
    const std::vector<std::string> entry={"oobSet","irq:01:off","oobClear","hfi:33:00000000:00000000","rsccSleep","irq:27:off","cxPowerOff"};
    CHECK(gOps.calls==entry);
    CHECK(gPower.stats().entries==1 && gPower.stats().gxOffSeen==1 && gPower.stats().gxStillOn==0);
    CHECK(gHw.readAny(A830PowerWinGmu,M(A8XX_GMUCX_GFX_PWR_CLK_STATUS)));
    CHECK(!gPower.accessBegin(false));   /* asleep: short readers refused */
    /* A submission: CX up, the SMMU, the CX timer and the firmware restored, the RSC wake. */
    gOps.calls.clear();
    CHECK(gPower.acquire()==kIOReturnSuccess && gPower.phase()==A830PowerActive);
    const std::vector<std::string> wake={"cxPowerOn","smmuRestore","cxTimerSeed","gmuStart","cpStart","secureResume","irq:27:on"};
    CHECK(gOps.calls==wake && gOps.lastArgs.rsccWake && gOps.lastArgs.cxLost && gPower.stats().wakes==1);
    gPower.release();
    /* GX still on after the next entry: counted, nothing else changes. */
    gHw.at(A830PowerWinGmu,M(A8XX_GMUCX_GFX_PWR_CLK_STATUS))=0;
    runPower(1100);
    CHECK(gPower.phase()==A830PowerSlumber && gPower.stats().entries==2 && gPower.stats().gxStillOn==1);
    CHECK(gPower.acquire()==kIOReturnSuccess);
    gPower.release();
    /* A new quiet time takes effect at the next look. */
    gPower.setLiveSlumber(3000);
    runPower(1100);
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().entries==2);
    runPower(2000);
    CHECK(gPower.phase()==A830PowerSlumber && gPower.stats().entries==3);
    /* Off while asleep: it stays asleep (no wake for the switch), the next submission wakes it, then P0. */
    gPower.setLiveSlumber(0);
    runPower(3000);
    CHECK(gPower.phase()==A830PowerSlumber && gPower.stats().wakes==2);
    CHECK(gPower.acquire()==kIOReturnSuccess && gPower.phase()==A830PowerActive && gPower.stats().wakes==3);
    gPower.release();
    gOps.calls.clear();
    runPower(10000);
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().entries==3 && gOps.calls.empty() && !gPower.stats().slumberBlocked);
    /* A failed entry under the switch: the recovery takes the GPU, P1 off for the boot although the switch stays on. */
    gPower.setLiveSlumber(1000);
    gOps.fail["rsccSleep"]=kIOReturnTimeout;
    submitOne();
    runPower(1100);
    CHECK(gPower.phase()==A830PowerRecovering && gSinkCause==A830FaultSlumber && gPower.stats().slumberBlocked &&
          gPower.stats().failures==1);
    gPower.lock();CHECK(gPower.beginRecovery()==kIOReturnSuccess);gPower.endRecovery(true,1,2);gPower.unlock();
    gOps.calls.clear();
    runPower(5000);
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().entries==3 && gOps.calls.empty() && gPower.liveSlumberMs()==1000);
    /* A failed wake under the switch: the same. */
    resetAll();gSinkCause=0;
    CHECK(gPower.init(power,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    gPower.setFaultSink(sink,nullptr);
    gPower.start(2,2);
    gPower.setLiveSlumber(500);
    runPower(600);
    CHECK(gPower.phase()==A830PowerSlumber);
    gOps.fail["gmuStart"]=kIOReturnTimeout;
    CHECK(gPower.acquire()!=kIOReturnSuccess);
    CHECK(gPower.phase()==A830PowerRecovering && gSinkCause==A830FaultWake && gPower.stats().slumberBlocked);
    /* init clears the switch (a fresh boot). */
    resetAll();
    CHECK(gPower.init(power,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess && gPower.liveSlumberMs()==0);
    /* A boot-configured P1 is the boot's: the switch changes neither its mode nor its quiet time. */
    A830PowerConfig full;full.slumber=A830SlumberFull;full.idleMs=250;full.touchPrewake=false;
    resetAll();
    CHECK(gPower.init(full,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    gPower.setFaultSink(sink,nullptr);
    gPower.start(2,2);
    gPower.setLiveSlumber(5000);
    runPower(300);
    CHECK(gPower.phase()==A830PowerSlumber && gOps.count("cxPowerOff")==1 && !gPower.cxOn());
    /* Without the cycle operations (a P0 boot may bind none): the switch does nothing. */
    A830PowerOps ops=gPowerOps;ops.gmuStart=nullptr;ops.rsccSleep=nullptr;
    resetAll();
    CHECK(gPower.init(power,gIo,gPowerEnv,ops)==kIOReturnSuccess);
    gPower.start(2,2);
    gPower.setLiveSlumber(1000);
    runPower(5000);
    CHECK(gPower.phase()==A830PowerActive && gOps.calls.empty() && gPower.stats().entries==0);
}
#endif

/* gpu-slumber: the switch's values (both passes): 0 off, 1 = piano-gpu-idle-ms (clamped to 100..60000), 100..60000 itself, the rest
 * refused (the out value untouched on a refusal). */
static void testP1Values()
{
    uint32_t ms=77;
    CHECK(A830IdleP1Ms(A830IdleP1Default(false),1000,&ms)==0 && ms==5000);
    CHECK(A830DarkSlumber(true,true,ms)==100 && A830DarkSlumber(false,true,ms)==5000);
    CHECK(A830IdleP1Ms(A830IdleP1Default(true),750,&ms)==0 && ms==750);
    CHECK(A830IdleP1Ms(0,1000,&ms)==0 && ms==0);
    CHECK(A830IdleP1Ms(1,1000,&ms)==0 && ms==1000);
    CHECK(A830IdleP1Ms(1,50,&ms)==0 && ms==100 && A830IdleP1Ms(1,90000,&ms)==0 && ms==60000);
    CHECK(A830IdleP1Ms(100,1000,&ms)==0 && ms==100 && A830IdleP1Ms(60000,1000,&ms)==0 && ms==60000);
    CHECK(A830IdleP1Ms(250,1000,&ms)==0 && ms==250);
    ms=77;
    CHECK(A830IdleP1Ms(2,1000,&ms)==-1 && A830IdleP1Ms(99,1000,&ms)==-1 && A830IdleP1Ms(60001,1000,&ms)==-1 &&
          A830IdleP1Ms(0xffffffffu,1000,&ms)==-1 && ms==77);
    CHECK(A830IdleP1Ms(1,1000,nullptr)==0);
}

/* UniXNU-piano (idle-power): mode 1's run-time switch. The mask in force per mode, and what the tick does with step's answer. */
static void testLiveVotes()
{
    CHECK(A830IdleVotesMask(0,3)==0 && A830IdleVotesMask(1,0)==0 && A830IdleVotesMask(1,1)==A830IdleVotesRails &&
          A830IdleVotesMask(1,2)==A830IdleVotesDdr && A830IdleVotesMask(1,0xff)==A830IdleVotesAll);
    CHECK(A830IdleVotesMask(2,0)==A830IdleVotesAll && A830IdleVotesMask(2,1)==A830IdleVotesAll);   /* mode 2: its own, whole */
    bool again=true;
    /* Off and up: step's Down is not taken, Keep stays. */
    CHECK(A830IdleLiveAction(A830IdleDown,false,0,0,&again)==A830IdleKeep && !again);
    CHECK(A830IdleLiveAction(A830IdleKeep,false,0,0,&again)==A830IdleKeep && !again);
    /* On: step decides. */
    CHECK(A830IdleLiveAction(A830IdleDown,false,3,0,&again)==A830IdleDown && !again);
    CHECK(A830IdleLiveAction(A830IdleKeep,true,3,3,&again)==A830IdleKeep && !again);
    CHECK(A830IdleLiveAction(A830IdleUp,true,1,1,&again)==A830IdleUp && !again);
    /* Switched off under votes that are down: back up although step keeps, and no further look. */
    CHECK(A830IdleLiveAction(A830IdleKeep,true,0,3,&again)==A830IdleUp && !again);
    /* The mask changed under votes that are down: up, then at once again for the new mask. */
    again=false;
    CHECK(A830IdleLiveAction(A830IdleKeep,true,1,3,&again)==A830IdleUp && again);
    again=false;
    CHECK(A830IdleLiveAction(A830IdleUp,true,2,1,&again)==A830IdleUp && again);
    CHECK(A830IdleLiveAction(A830IdleKeep,true,0,1,nullptr)==A830IdleUp);
    /* The whole sequence against the state machine: on at t0+5 s of quiet -> Down at the first look; off -> Up; on again -> Down. */
    const uint64_t Ms=1000000ull,t0=7000000000ull;
    A830IdleVotes v;
    uint64_t next=0;
    uint32_t applied=0;
    A830IdleAction a=A830IdleLiveAction(v.step(t0+5000*Ms,true,t0,1000,&next),v.down,0,applied,&again);
    CHECK(a==A830IdleKeep && !v.down);
    a=A830IdleLiveAction(v.step(t0+5250*Ms,true,t0,1000,&next),v.down,A830IdleVotesRails,applied,&again);
    CHECK(a==A830IdleDown);
    v.done(a,true,t0+5250*Ms,t0);applied=A830IdleVotesRails;
    a=A830IdleLiveAction(v.step(t0+6000*Ms,true,t0,1000,&next),v.down,0,applied,&again);
    CHECK(a==A830IdleUp && !again);
    v.done(a,true,t0+6000*Ms,t0);applied=0;
    CHECK(!v.down && v.downs==1 && v.ups==1 && !v.blocked);
    a=A830IdleLiveAction(v.step(t0+6250*Ms,true,t0,1000,&next),v.down,A830IdleVotesAll,applied,&again);
    CHECK(a==A830IdleDown);
}

/* piano-dark-idle bit 1 (A830Idle.h): the display-off mode's settings in force and
 * the service thread's parked deadline. */
static void testDarkPolicy()
{
    CHECK(A830DarkSlumber(true,true,0)==A830DarkSlumberMs && A830DarkSlumber(true,true,5000)==A830DarkSlumberMs);
    CHECK(A830DarkSlumber(true,false,0)==0 && A830DarkSlumber(false,true,250)==250 && A830DarkSlumber(false,true,0)==0);
    CHECK(A830DarkVotesMask(true,0)==A830IdleVotesDdr && A830DarkVotesMask(true,1)==A830IdleVotesAll && A830DarkVotesMask(false,1)==1);
    CHECK(A830DarkVotesMask(true,7)==A830IdleVotesAll && A830DarkVotesMask(false,0)==0);
    const uint64_t s=1000000000ull,now=10*s,next=now+s;
    CHECK(A830DarkParkDeadline(false,true,true,now,next,0)==next);
    CHECK(A830DarkParkDeadline(true,false,true,now,next,0)==next && A830DarkParkDeadline(true,true,false,now,next,0)==next);
    CHECK(A830DarkParkDeadline(true,true,true,now,next,0)==now+60*s);
    CHECK(A830DarkParkDeadline(true,true,true,now,next,now+5*s)==now+5*s);       /* an idle-votes deadline before it */
    CHECK(A830DarkParkDeadline(true,true,true,now,next,now+500000000ull)==next);  /* never earlier than the tick's own */
    CHECK(A830DarkParkDeadline(true,true,true,now,now+90*s,0)==now+90*s);
}
#ifdef ADRENO830_MACOS
/* The DCVS service thread with the park on: its 1 s status look while lit-slumbering; parked (60 s) while dark-slumbering; a submission
 * (the GPU awake) ends it; off again: the 1 s look. */
static void testDarkPark()
{
    A830DcvsConfig config;
    config.initialLevel=1;config.initialBus=2;
    A830PowerConfig power;power.touchPrewake=false;
    boot(config,power);
    gPower.setLiveSlumber(A830DarkSlumberMs);
    for(int i=0;i<100 && gPower.phase()!=A830PowerSlumber;++i)step(0,false,10000000ull);
    CHECK(gPower.phase()==A830PowerSlumber);
    uint64_t next=step(0,false,1000000ull);
    CHECK(next<=gEnv.now+1000000000ull && gDcvs.darkParks()==0);
    gDcvs.setDarkPark(true);
    next=step(0,false,1000000ull);
    CHECK(next>=gEnv.now+60000000000ull && gDcvs.darkParks()==1);
    CHECK(gPower.acquire()==kIOReturnSuccess);
    gPower.release();
    next=step(0,true,1000000ull);
    CHECK(gPower.phase()==A830PowerActive && next<gEnv.now+2000000000ull);
    gDcvs.setDarkPark(false);
    for(int i=0;i<100 && gPower.phase()!=A830PowerSlumber;++i)step(0,false,10000000ull);
    CHECK(gPower.phase()==A830PowerSlumber);
    next=step(0,false,1000000ull);
    CHECK(next<=gEnv.now+1000000000ull && gDcvs.darkParks()==1);
    gPower.setLiveSlumber(0);
}
#endif

int main()
{
    adreno830_profile_value=A830ProfileDesign;
    resetAll();
    testScanoutLevel();
    testVotes();
    testLiveVotes();
    testP1Values();
    testFollowNeed();
    testDarkPolicy();
#ifdef ADRENO830_MACOS
    testDarkPark();
    testDcvsFloor();
    testIdleHook();
    testWorkAverage();
    testCeiling();
    testSlumberBlocked();
    testLiveSlumber();
    std::printf("PASS: GPU idle policy: exact DDR peak to table index, the idle votes' state machine and "
                "its lines; DCVS warm resume (an isolated frame, the login screen and a light 120 Hz desktop at the floor), "
                "the parked sampler and its wake, the idle tick hook, the external ceiling (one wake per change, the next tick, the lowest "
                "level below the table, cleared by 0, before S10 in fixed mode), a failed P1 slumber or wake ends P1 for the boot; "
                "mode 1's full slumber switch (off = P0, S1..S10 after its quiet time, GX off/on counted, the RSC-wake restart, a "
                "new time at once, off while asleep, a failure ends it, a boot P1 unchanged); the host's own DDR peak (idle base and CPU step), and the level and DRAM average of the GPU's work noted before each idle tick (%u checks)\n",gChecks);
#else
    std::printf("PASS: GPU idle policy helpers: the DDR peak index, the idle votes' state machine and its lines, the slumber switch's values, "
                "the host's own DDR peak (idle base and CPU step) (%u checks)\n",gChecks);
#endif
    return 0;
}
