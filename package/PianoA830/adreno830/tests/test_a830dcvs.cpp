/* SPDX-License-Identifier: MIT */
/* host-test: A830Dcvs.cpp A830PowerState.cpp A830Recovery.cpp platform/sm8750/Sm8750Tsens.c
 * The DCVS of ARCHITECTURE 4.16 replayed on busy traces: the GMU XO busy counter of the register model advances by
 * busy x window, the virtual clock by one window per service tick. Checked: the level a load's work asks for and when it is given
 * up (A830Governor.h; its frames are test_gpudesk's), idle to the floor after 64 ms, resume, the touch boost (525 MHz until 300 ms
 * after the last touch), the ACD and knob ceilings, fixed mode,
 * votes only on change and failed votes kept, no register access while the GMU sleeps, MDP underruns (host
 * floor and bus-max), the hang watchdog cadence, and the once-a-second status rows.
 * The design profile's thermal loop (2026-10-30) runs against a first-order heat model of the GPU hotspot fed into the
 * tsens2 model (each level heats toward its own steady temperature under load, plus heat from elsewhere): sustained load
 * settles at the target within one level, the trend holds the ceiling while it falls, the 5 C band holds it in between,
 * 525 MHz is the floor outside the 95 C emergency (389 MHz at once, back to the floor one level per 500 ms below 90 C),
 * recovery one level per 2 s, pagani-gpu-ttarget, 607 MHz without readings and the top at once from a cool first reading,
 * and the hooks PaganiArmCpu reads (adreno830_thermal_state, adreno830_cpu_hint). */
#include "A830PowerFakes.h"
#include "A830FrameTrace.h"
#ifdef ADRENO830_MACOS
#include "../../board/PianoGpuInputs.h"
#include "../../../PianoThermal/GpuActiveFloor.h"
#endif

static A830PowerState gPower;
static A830Recovery gRecovery;
static A830Dcvs gDcvs;

static uint32_t gTsens[9];
static unsigned gTsensReads;
static uint32_t tsensRead(void *,uint32_t offset)
{
    ++gTsensReads;
    const uint32_t n=(offset-0xa0)/4;
    return n>=1 && n<=8?gTsens[n]:0;
}
static const Sm8750TsensIo gTsensIo={nullptr,tsensRead};
static void temperature(int deci)
{
    for(unsigned n=1;n<=8;++n)gTsens[n]=(uint32_t(n==3?deci:deci-40)&0xfffu)|1u<<21;
}

static constexpr uint64_t WindowNs=16000000ull;

static void boot(A830DcvsConfig config=A830DcvsConfig{},bool sensors=true,const A830PowerConfig &power=A830PowerConfig{},
                 const A830DcvsOps &ops=gDcvsOps,const A830PowerEnv &env=gPowerEnv,const A830DcvsTable &table=kTable)
{
    resetAll();
    gTsensReads=0;
    gQueuePower=&gPower;
    temperature(450);
    CHECK(gPower.init(power,gIo,env,gPowerOps)==kIOReturnSuccess);
    CHECK(gRecovery.init(A830RecoveryConfig{},gIo,env,gPowerOps,gRecoveryOps,&gPower)==kIOReturnSuccess);
    gPower.start(config.initialLevel,config.initialBus);
    CHECK(gDcvs.init(config,table,gIo,env,ops,&gPower,&gRecovery,sensors?&gTsensIo:nullptr)==kIOReturnSuccess);
    CHECK(gDcvs.start()==kIOReturnSuccess);
}

/* One window of `busy` permille; `submit` adds a submission (and retires it at once). */
static void step(uint32_t busy,bool submit=true,uint64_t ns=WindowNs)
{
    gEnv.now+=ns;
    gHw.busyTicks+=uint64_t(A830_XO_HZ)*ns/1000000000ull*busy/1000;
    if(submit) {gDcvs.noteSubmit();++gOps.lastSubmitted;gOps.retired=gOps.lastSubmitted;}
    gDcvs.serviceTick(gEnv.now);
}
static void steps(unsigned n,uint32_t busy,bool submit=true) {for(unsigned i=0;i<n;++i)step(busy,submit);}

#ifdef ADRENO830_MACOS
static void testContactWake()
{
    static bool lit;
    A830DcvsOps ops=gDcvsOps;
    ops.inputAllowed=[] {return lit;};
    A830DcvsConfig c;c.touchBoostKhz=607000;c.touchHoldMs=120;
    constexpr uint64_t ms=1000000;
    for(unsigned cap:{0u,342000u}) {
        lit=true;
        boot(c,true,{},ops);
        gPower.setLiveSlumber(5000);
        steps(250,0,false);
        CHECK(gPower.phase()==A830PowerActive);   // four seconds reading
        steps(70,0,false);
        CHECK(gPower.phase()==A830PowerSlumber && !gPower.cxOn());
        const unsigned wakes=gEnv.wakes;
        lit=false;
        CHECK(adreno830_dcvs_boost(0,0)==0 && gEnv.wakes==wakes);
        lit=true;
        gPower.systemSleep();
        CHECK(adreno830_dcvs_boost(0,0)==0 && gEnv.wakes==wakes);
        gPower.systemWake();
        CHECK(adreno830_dcvs_boost(0,0)==0);
        lit=false;   // display off between input and DCVS service
        gDcvs.serviceTick(gEnv.now);
        lit=true;
        gDcvs.serviceTick(gEnv.now);
        CHECK(gPower.phase()==A830PowerSlumber && !gDcvs.stats().touches);
        adreno830_dcvs_set_ceiling(cap);
        const uint64_t begin=gEnv.now;
        const unsigned before=gEnv.wakes,locks=gEnv.locks;
        CHECK(adreno830_dcvs_boost(0,0)==0 && gEnv.wakes>before && gEnv.locks==locks);
        CHECK(gPower.phase()==A830PowerSlumber && gEnv.now==begin);   // no synchronous wake
        gDcvs.serviceTick(begin);
        const unsigned level=cap?3:7;
        CHECK(!gOps.lastSubmitted && gPower.phase()==A830PowerActive && gPower.stats().touchWakes==1);
        CHECK(gOps.lastArgs.level==level && gDcvs.level()==level);
        gEnv.now=begin+119*ms;
        CHECK(gDcvs.serviceTick(gEnv.now)==begin+120*ms && gDcvs.level()==level);
        step(0,false,ms);
        CHECK(gDcvs.level()==1);
        adreno830_dcvs_set_ceiling(0);
    }
    // A touch while still awake has its own expiry, even during a longer launch hint.
    CHECK(adreno830_dcvs_boost_capped(342,500,525)==0);
    CHECK(adreno830_dcvs_boost(0,0)==0);
    step(0,false,ms);
    CHECK(gDcvs.level()==6);
    step(0,false,120*ms);
    CHECK(gDcvs.level()==3);
    CHECK(adreno830_dcvs_boost(0,0)==0);
    step(0,false,ms);
    CHECK(gDcvs.level()==6);
    lit=false;
    step(0,false,ms);
    CHECK(gDcvs.level()==3);   // dark cancels just the touch floor
    lit=true;

    /* A finger down, a 150 ms pause, a 2 s scroll whose frames load the GPU by 17 %: alone the governor resumes it at 700 MHz and is
     * under 607 MHz soon after; the drivers' refresh (PianoContactBoost.h, one per 64 ms) keeps 607 MHz to its end, a ceiling still
     * wins, then it drops. */
    for(unsigned refresh:{0u,1u}) {
        boot(c,true,{},ops);
        steps(100,0,false);
        CHECK(adreno830_dcvs_boost(0,0)==0);
        step(170,true,8*ms);
        CHECK(gDcvs.level()>=7);
        for(unsigned i=0;i<19;++i)step(0,false,8*ms);
        CHECK(gDcvs.level()==1);                  /* the pause outlived the first floor */
        const uint32_t boosts=gDcvs.stats().touchBoosts;
        unsigned low=0;
        for(unsigned i=0;i<250;++i) {
            if(refresh && i%8==0)CHECK(adreno830_dcvs_boost(0,0)==0);
            if(i==200)adreno830_dcvs_set_ceiling(342000);
            step(170,true,8*ms);
            if(i==200)CHECK(gDcvs.level()<=3);
            if(i==220)adreno830_dcvs_set_ceiling(0);
            low+=i>=(refresh?0u:50u) && i<200 && gDcvs.level()<7;
        }
        CHECK(refresh?!low && gDcvs.level()==7 && gDcvs.stats().touchBoosts==boosts+1:low==150);
        for(unsigned i=0;i<16;++i)step(0,false,8*ms);
        CHECK(gDcvs.level()==1);                  /* no floor 128 ms after the last movement */
    }
}

/* The dark turn runs late in the tick: the 100 ms it sets count from that tick, not from the deadline the 5 s lit time left. */
static void testDarkSlumberDeadline()
{
    static bool dark;
    dark=false;
    A830DcvsOps ops=gDcvsOps;
    ops.idleTick=[](void *,uint64_t,bool,uint64_t)->uint64_t {gPower.setLiveSlumber(dark?100:5000);return 0;};
    boot(A830DcvsConfig{},true,{},ops);
    constexpr uint64_t ms=1000000;
    steps(20,0,false);
    CHECK(gPower.phase()==A830PowerActive);
    dark=true;
    const uint64_t begin=gEnv.now;
    uint64_t due=begin;
    while(gPower.phase()==A830PowerActive && due<begin+2000*ms) {
        gEnv.now=due;
        due=gDcvs.serviceTick(due);
    }
    CHECK(gPower.phase()==A830PowerSlumber && gEnv.now-begin<=110*ms);
}

static void testSlumberEventWait()
{
    uint32_t generation=0;
    A830PowerEnv parked=gPowerEnv;
    parked.wakeGeneration=&generation;
    parked.waitIfUnchanged=[](void *,uint64_t,uint32_t) {};
    A830PowerConfig power;
    power.slumber=A830SlumberCxKeep;
    power.touchPrewake=true;   // parked even with native contact wake enabled
    constexpr uint64_t minute=60000000000ull;
    unsigned wakes[2]={};
    for(unsigned trial=0;trial<2;++trial) {
        boot(A830DcvsConfig{},false,power,gDcvsOps,trial?parked:gPowerEnv);
        steps(55,0,false);
        CHECK(gPower.phase()==A830PowerSlumber);
        const uint64_t limit=gEnv.now+minute;
        uint64_t due=gDcvs.serviceTick(gEnv.now);
        while(due<=limit) {
            ++wakes[trial];
            gEnv.now=due;
            due=gDcvs.serviceTick(gEnv.now);
        }
        if(!trial)continue;
        CHECK(due==A830Dcvs::NoDeadline);
        const uint64_t submitAt=limit+13;
        gEnv.now=submitAt;
        const unsigned before=gEnv.wakes;
        CHECK(gPower.acquire()==kIOReturnSuccess);
        ++gOps.lastSubmitted;  // outstanding fence
        gDcvs.noteSubmit();
        gPower.release();
        CHECK(gEnv.wakes>before && gPower.phase()==A830PowerActive && gEnv.now==submitAt);
        const uint64_t next=gDcvs.serviceTick(gEnv.now);
        CHECK(next>gEnv.now && next<=gEnv.now+WindowNs && gPower.inFlight());
    }
    std::printf("slumbered DCVS timer wakes/min: %u -> %u\n",wakes[0],wakes[1]);
    // Status and slumber rows arm independent one-second deadlines on different phases.
    CHECK(wakes[0]==120 && wakes[1]==0);
}
#endif

/* Settle the thermal cap, then finish with light work at the floor. */
static void settle()
{
    constexpr unsigned light=A830Governor::ResumeWindows+A830Governor::Windows+1;   /* the resume, then what it asked for */
    steps(108-light,0,false);   /* 108 in all: where in the status second the tests begin */
    CHECK(gDcvs.level()==1 && gDcvs.ceiling()==9);
    steps(light,100);
    CHECK(gDcvs.level()==1);
}

/* Windows with one submission left in flight: the GPU is in use, so nothing ends in idle. */
static void hold(bool on) {if(on)++gOps.lastSubmitted;else gOps.retired=gOps.lastSubmitted;}

static void testBusyCounterWindows()
{
    constexpr uint64_t Ms=1000000;
    boot();
    settle();
    const auto before=gDcvs.stats().windows;
    const auto busyBefore=gDcvs.stats().busyNs;
    // Model one in-flight fence over a 16 ms window, with two 1 ms bursts of actual GPU work.
#ifdef ADRENO830_MACOS
    const uint64_t previousLoad=adreno830_dcvs_load();
#endif
    ++gOps.lastSubmitted;
    gDcvs.noteSubmit();
    step(1000,false,Ms);
    step(0,false,5*Ms);
    step(1000,false,Ms);
    CHECK(gDcvs.stats().windows==before && gDcvs.stats().busyNs==busyBefore);
#ifdef ADRENO830_MACOS
    CHECK(adreno830_dcvs_load()==previousLoad);
#endif
    step(0,false,9*Ms);
    CHECK(gDcvs.stats().windows==before+1 && gDcvs.stats().busyNs==busyBefore+2*Ms);
    step(0,false);
    CHECK(gDcvs.stats().windows==before+2 && gDcvs.stats().busyNs==busyBefore+2*Ms);
    gOps.retired=gOps.lastSubmitted;

    // A counter reset with no intervening inactive service tick must not make a quiet window look saturated.
    gHw.busyTicks=0;
    step(0,false);
    const auto resetCharge=gDcvs.stats().busyNs-busyBefore-2*Ms;
    std::printf("busy counter: 2 ms charged in the 16 ms split-job window, 0 ms while the fence is still pending, "
                "%llu ns charged on counter reset\n",static_cast<unsigned long long>(resetCharge));
    CHECK(resetCharge==0 && gDcvs.stats().windows==before+2 && gDcvs.level()==1);
#ifdef ADRENO830_MACOS
    CHECK(adreno830_dcvs_load()==0);
#endif
    step(125);
    CHECK(gDcvs.stats().windows==before+3 && gDcvs.stats().busyNs==busyBefore+4*Ms);
#ifdef ADRENO830_MACOS
    const auto load=PianoGpuLoad::recent(adreno830_dcvs_load(),gEnv.now/Ms);
    CHECK(load.busyPermille==20 && load.loadPermille==3); // 2 ms at 160 MHz on a 900 MHz table
#endif
}

static void testIfpcBusyAndResidency()
{
    A830PowerConfig power;power.ifpc=true;
    boot(A830DcvsConfig{},true,power);
    settle();
    const uint64_t busy=gDcvs.stats().busyNs;
    const uint32_t epoch=gPower.gmuEpoch();
    auto &state=gHw.at(A830PowerWinGmu,M(A8XX_GMUCX_RPMH_POWER_STATE));
    auto &clocks=gHw.at(A830PowerWinGmu,M(A8XX_GMUCX_GFX_PWR_CLK_STATUS));
    auto &entries=gHw.at(A830PowerWinGmu,M(A8XX_GMUCX_POWER_COUNTER_XOCLK_L_4));
    state=A830_GMU_RPMH_POWER_STATE_IFPC;
    clocks=A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF;
    entries=1;
    // One status period per step: the macOS build pauses quiet windows, and its status tick samples IFPC instead.
    const uint64_t gap=1000000000ull;
    step(0,false,gap);
    step(0,false,gap);
    const auto sample=gPower.ifpcResidency();
    CHECK(sample.offSamples==2 && sample.offNsMin==gap && gDcvs.stats().busyNs==busy);
    CHECK(sample.entriesTotalMin==1 && sample.samples>=sample.offSamples);
    ++entries;  // An entire unobserved wake+collapse invalidates the otherwise identical off interval.
    step(0,false,gap);
    CHECK(gPower.ifpcResidency().offNsMin==sample.offNsMin && gPower.ifpcResidency().entriesTotalMin==2);
    state=A830_GMU_RPMH_POWER_STATE_ACTIVE;
    clocks=0;
    step(0);    // The submission ends the idle: that window only rebaselines the busy counter.
    step(875);
    CHECK(gDcvs.level()==9 && gPower.votedLevel()==9 && gOps.votes.back().first==9);
    CHECK(gDcvs.stats().busyNs==busy+14000000 && gPower.gmuEpoch()==epoch);
    CHECK(gOps.count("gmuStart")==0 && gOps.count("oobSet")==0);

    // The next sample sees a GMU restart with a same-or-higher counter and the same voted level.
    state=A830_GMU_RPMH_POWER_STATE_IFPC;
    clocks=A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF;
    CHECK(gPower.enterSlumber(A830SlumberCxKeep)==kIOReturnSuccess);
    CHECK(gPower.acquire()==kIOReturnSuccess && gPower.gmuEpoch()==epoch+1);
    gPower.release();
    gHw.busyTicks+=A830_XO_HZ; // Numerically monotonic across the modeled restart.
    step(0,false);
    CHECK(gDcvs.stats().busyNs==busy+14000000 && gPower.ifpcResidency().offNsMin==sample.offNsMin);
    // A new GMU boot's counter counts whole (the model keeps its 2; the hardware restarts from 0): 2 + 2.
    CHECK(gPower.ifpcResidency().entriesTotalMin==4);
    step(125);
    CHECK(gDcvs.stats().busyNs==busy+16000000);
    std::printf("PASS: IFPC samples bound residency and preserve XOCLK0 work through a DCVS vote, P1 rebaselines the epoch\n");
}

static void testLevels()
{
    boot();
    CHECK(gDcvs.levelAtLeast(160000)==1 && gDcvs.levelAtLeast(525000)==6 && gDcvs.levelAtLeast(526000)==7 &&
          gDcvs.levelAtLeast(2000000)==11 && gDcvs.levelAtMost(607000)==7 && gDcvs.levelAtMost(388999)==3 &&
          gDcvs.levelAtMost(100)==1 && gDcvs.khz(9)==734000 && gDcvs.khz(0)==0 && gDcvs.khz(12)==0);
    CHECK(gDcvs.floorLevel()==1 && gDcvs.busOf(7)==6 && gDcvs.busOf(0)==0);
    /* Ceilings: 734 MHz while ACD is off, even with an explicit higher maximum; ACD on: the table top or the knob. */
    A830DcvsConfig c;c.maxMhz=900;c.maxGiven=true;
    boot(c);steps(100,0,false);
    CHECK(gDcvs.ceiling()==9);
    c.acd=true;boot(c);steps(100,0,false);
    CHECK(gDcvs.ceiling()==11);
    c.maxGiven=false;c.maxMhz=734;boot(c);steps(100,0,false);
    CHECK(gDcvs.ceiling()==11);
    c.maxGiven=true;c.maxMhz=660;boot(c);steps(100,0,false);
    CHECK(gDcvs.ceiling()==8);
    gDcvs.setAcd(false);
    CHECK(gDcvs.ceiling()==8);
    c=A830DcvsConfig{};c.minMhz=300;c.maxMhz=500;c.maxGiven=true;boot(c);steps(100,0,false);
    CHECK(gDcvs.floorLevel()==3 && gDcvs.ceiling()==5 && gDcvs.level()==3);
    /* Bad tables. */
    A830Dcvs d;
    Adreno830Level bad[2]={{300000,0x40,2,4,6,0,0},{200000,0x40,2,4,6,0,0}};
    CHECK(d.init(A830DcvsConfig{},A830DcvsTable{bad,2,kDdr,12},gIo,gPowerEnv,gDcvsOps,&gPower,nullptr,nullptr)==kIOReturnBadArgument);
    bad[1]={400000,0x40,2,9,6,0,0};
    CHECK(d.init(A830DcvsConfig{},A830DcvsTable{bad,2,kDdr,12},gIo,gPowerEnv,gDcvsOps,&gPower,nullptr,nullptr)==kIOReturnBadArgument);
    A830DcvsOps ops=gDcvsOps;ops.perfVote=nullptr;
    CHECK(d.init(A830DcvsConfig{},kTable,gIo,gPowerEnv,ops,&gPower,nullptr,nullptr)==kIOReturnBadArgument);
    /* AB quantization (KGSL): 1/65536 of top x 4 channels, [15:8] = 1. */
    CHECK(A830Dcvs::abQuantize(0,18597656)==0x100u);
    CHECK(A830Dcvs::abQuantize(18597656u*2,18597656)==(0x8000u<<16|0x100u));
    CHECK(A830Dcvs::abQuantize(0xffffffffu,18597656)==(0xfffeu<<16|0x100u));
    CHECK(A830Dcvs::abQuantize(1,18597656)==(1u<<16|0x100u));
    CHECK(A830Dcvs::abQuantize(5,0)==A830_HFI_BW_NO_AB);
}

static void testCapReleaseKeepsDemandBound()
{
    for(const bool windowDue:{false,true}) {
        A830DcvsConfig config;
        config.minMhz=443;config.qualificationR3b=true;
        A830DcvsOps ops=gDcvsOps;
        ops.qualificationThermal=[](void *) -> uint64_t {return (1ull<<40)|9u;}; // healthy snapshot from the last guard round
        boot(config,false,A830PowerConfig{},ops);
        gPower.setQualificationLease(gEnv.now+1000000000ull);
        gPower.setQualificationCeiling(3,gDcvs.busOf(3));
        steps(8,0);  // light work: the demand is the 443 MHz floor's
        CHECK(gDcvs.level()==3 && gDcvs.khz(gDcvs.floorLevel())==443000);

        gPower.setQualificationCeiling(4,gDcvs.busOf(4));
        unsigned capChecks=0;
        gPower.qualificationGuard([](void *context,uint64_t,A830ExitContext source) {
            // Let the first DCVS lookup see 389 MHz, then release to 734 MHz.
            if(source==A830ExitContext::Dcvs && ++*static_cast<unsigned *>(context)==2)
                gPower.setQualificationCeiling(9,gDcvs.busOf(9));
        },&capChecks);
        const size_t votes=gOps.votes.size();
        const uint32_t windows=gDcvs.stats().windows;
        step(0,true,windowDue?WindowNs:1000000);
        gPower.qualificationGuard(nullptr,nullptr);

        CHECK(capChecks>=2 && gPower.qualificationCap()==9);
        CHECK(gDcvs.stats().windows==windows+(windowDue?1u:0u));
        CHECK(gOps.votes.size()==votes+1 && gDcvs.khz(gOps.votes.back().first)<=443000);
        step(0,true,1000000);
        CHECK(gDcvs.level()==5 && gDcvs.khz(gOps.votes.back().first)==443000);
    }
}

/* The work's ask: the level that makes a window's busy share 75 % while a display shows frames (45 % after 70 ms without one), of
 * the last six windows the most; a full window asks for twice the clock. */
static void stepShown(uint32_t busy)
{
    gDcvs.noteFrame(gEnv.now+WindowNs-1000000,gEnv.now+WindowNs,0,0);
    step(busy);
}
static void stepsShown(unsigned n,uint32_t busy) {for(unsigned i=0;i<n;++i)stepShown(busy);}

static void testWork()
{
    boot();
    settle();
    /* Displayed frames keep the 75 % target: 160 MHz at 88 % asks for 187 MHz, 222 at 88 % for 260, and so on to the ACD-off ceiling. */
    const uint8_t expected[]={2,3,5,6,8,9,9};
    for(uint8_t want:expected) {stepShown(880);CHECK(gDcvs.level()==want);}
    /* The vote: GX_BW_PERF_VOTE {level, bus | 0xFFFF0000}, sent only on a change. */
    CHECK(gOps.votes.back().first==9 && gOps.votes.back().second==(0xffff0000u|8));
    const size_t votes=gOps.votes.size();
    stepsShown(5,880);
    CHECK(gOps.votes.size()==votes && gDcvs.stats().votes==votes);
    /* The work ends: its last window counts for five more, then the light one's ask at once. */
    stepsShown(5,200);
    CHECK(gDcvs.level()==9);
    stepShown(200);
    CHECK(gDcvs.level()==2);   /* 734 MHz at 20 %: 196 MHz */
    /* Without a frame on any display for 70 ms, waited work targets 45 % busy: 160 MHz at 88 % asks for 313 MHz (level 3), then 669 MHz (level 9). */
    boot();settle();
    const uint8_t alone[]={3,9,9};
    for(uint8_t want:alone) {step(880);CHECK(gDcvs.level()==want);}
    /* A full window says only that there is more: twice the clock. */
    boot();settle();
    stepShown(900);
    CHECK(gDcvs.level()==3);
    stepShown(1000);
    CHECK(gDcvs.level()==9);
    /* Idle: 64 ms without submission and nothing in flight -> the floor at once. */
    steps(10,950);
    CHECK(gDcvs.level()==9);
    steps(3,0,false);
    CHECK(gDcvs.level()==9 && !gDcvs.isIdle());
    step(0,false);
    CHECK(gDcvs.level()==1 && gDcvs.isIdle());
    /* Work still in flight is not idle. */
    boot();settle();
    steps(10,950);
    hold(true);
    steps(10,1000,false);
    CHECK(gDcvs.level()==9 && !gDcvs.isIdle());
}

/* A second submission after a quiet window, up to and including the tick that would declare idle. */
static void testResumeAfterQuiet()
{
    for(unsigned gapMs:{17u,64u}) {
        boot();
        settle();
        steps(6,0,false);
        step(0);
        CHECK(gDcvs.level()==9);
        step(0,false);
        CHECK(!gDcvs.isIdle() && gDcvs.level()==1);
        const unsigned wakes=gEnv.wakes;
        step(0,true,gapMs*1000000ull-WindowNs);
        CHECK(gEnv.wakes==wakes+1 && !gDcvs.isIdle() && gDcvs.level()==9);
        steps(4,0,false);
        CHECK(gDcvs.isIdle() && gDcvs.level()==1);
    }
}

static void testBoosts()
{
    boot();
    settle();
    /* The first submission after idle wakes the thread; it starts at 700 MHz or more and stays for ResumeWindows windows with work. */
    steps(6,0,false);
    CHECK(gDcvs.level()==1 && gDcvs.isIdle());
    const uint32_t resumes=gDcvs.stats().resumes;
    const unsigned wakes=gEnv.wakes;
    gEnv.now+=1000000;
    gDcvs.noteSubmit();
    ++gOps.lastSubmitted;gOps.retired=gOps.lastSubmitted;
    CHECK(gEnv.wakes==wakes+1);
    gDcvs.serviceTick(gEnv.now);
    CHECK(gDcvs.level()==9 && gDcvs.policyLevel()==9 && gDcvs.stats().resumes==resumes+1 && gDcvs.stats().lastResumeLevel==9);
    gDcvs.noteSubmit();
    CHECK(gEnv.wakes==wakes+1);   /* and no later one does */
    steps(A830Governor::ResumeWindows-1,10);
    CHECK(gDcvs.level()==9);
    step(10);
    CHECK(gDcvs.level()==1);
    /* Without the adreno830_dcvs_submit() hook a new ring seqno counts as the submission. */
    steps(6,0,false);
    CHECK(gDcvs.level()==1 && gDcvs.isIdle());
    ++gOps.lastSubmitted;gOps.retired=gOps.lastSubmitted;
    gEnv.now+=1000000;
    gDcvs.serviceTick(gEnv.now);
    CHECK(gDcvs.level()==9 && gDcvs.stats().resumes==resumes+2);
    steps(A830Governor::ResumeWindows,10);
    CHECK(gDcvs.level()==1);
    /* Consecutive sub-window pauses decay stale asks so short browser wakes do not stay pinned at top clock. */
    A830Governor decay;
    decay.window(10000000,1050000,950);
    const uint32_t peak=decay.khz();
    CHECK(peak>=1100000);
    decay.pause();
    CHECK(decay.khz()==peak);               /* max(most, ResumeKhz), not doubled */
    for(unsigned i=0;i<A830Governor::Windows;++i)decay.pause();
    CHECK(decay.khz()==A830Governor::ResumeKhz);
    /* Touch: 525 MHz for 300 ms after the last. */
    pagani_input_touch_events=pagani_input_touch_events+1;
    step(10);
    CHECK(gDcvs.level()==6 && gDcvs.stats().touchBoosts==1);
    steps(10,10);
    pagani_input_touch_events=pagani_input_touch_events+1;   /* extends the hold */
    steps(18,10);
    CHECK(gDcvs.level()==6 && gDcvs.stats().touchBoosts==1 && gDcvs.stats().touches==2);
    steps(2,10);
    CHECK(gDcvs.level()==1);
    /* Boosts never pass the ceiling: the 105 C emergency (389 MHz, g4) beats the touch boost. */
    temperature(1060);
    pagani_input_touch_events=pagani_input_touch_events+1;
    step(100);
    CHECK(gDcvs.level()==4 && gDcvs.ceiling()==4);
}

/* ---- The design profile's thermal loop (ARCHITECTURE 4.16, 2026-10-30) --------------------------------------------------- */

/* A first-order heat model of the GPU hotspot: each window it moves toward the steady temperature of the level the GPU ran at
 * in that window (scaled by the window's busy), plus heat from elsewhere (the CPU clusters), with time constant tauS; the
 * hottest sensor reads it (the others 4 C less, temperature()). Steady temperatures by GMU level at full load: g7 (607 MHz)
 * 77 C and g8 (660 MHz) 81 C bracket the 80 C target; 900 MHz would end at 98 C. `wobble` adds a deterministic +-0.3 C
 * sensor ripple. */
struct HeatModel {
    double celsius=45,ambient=40,extra=0,tauS=2.0;
    double steady[12]={0,48,52,58,62,66,72,77,81,86,92,98};
    bool wobble=false;
    unsigned windows=0;
};
static HeatModel gHeat;
struct HeatTrace {
    uint8_t minCeiling=255,maxCeiling=0,minLevel=255;
    double minC=1000,maxC=-1000;
    unsigned changes=0;
    uint8_t last=0;
    void note(uint8_t ceiling,uint8_t level,double celsius)
    {
        if(ceiling<minCeiling)minCeiling=ceiling;
        if(ceiling>maxCeiling)maxCeiling=ceiling;
        if(level<minLevel)minLevel=level;
        if(celsius<minC)minC=celsius;
        if(celsius>maxC)maxC=celsius;
        if(last && ceiling!=last)++changes;
        last=ceiling;
    }
};
static const bool gTraceHeat=std::getenv("A830_HEAT_TRACE")!=nullptr;
static void heatStep(uint32_t busy,HeatTrace *trace=nullptr)
{
    const double load=gHeat.ambient+gHeat.extra+(gHeat.steady[gDcvs.level()]-gHeat.ambient)*busy/1000.0;
    gHeat.celsius+=(load-gHeat.celsius)*(double(WindowNs)/1e9)/gHeat.tauS;
    const double ripple=gHeat.wobble?0.3*(int((gHeat.windows*7)%5)-2)/2.0:0.0;
    ++gHeat.windows;
    temperature(int((gHeat.celsius+ripple)*10+0.5));
    step(busy);
    if(trace)trace->note(gDcvs.ceiling(),gDcvs.level(),gHeat.celsius);
    if(gTraceHeat && !(gHeat.windows%32))
        std::fprintf(stderr,"t=%6.2fs T=%5.1f filt=%4d trend=%2d ceil=%2u level=%2u\n",gHeat.windows*0.016,gHeat.celsius,
                     gDcvs.stats().filteredDeci,int(gDcvs.stats().trend),gDcvs.ceiling(),gDcvs.level());
}
/* `n` windows at a temperature moving linearly from `from` to `to` (deci-C). */
static void ramp(int from,int to,unsigned n,uint32_t busy=950)
{
    for(unsigned i=1;i<=n;++i) {temperature(from+(to-from)*int(i)/int(n));step(busy);}
}
static unsigned heatCases;

/* Sustained full load from cold, against the heat model: 900 MHz bursts would end at 98 C; the loop takes the ceiling down
 * one level per 500 ms while the filtered reading is above 80 C and not falling, waits while it falls, and the ceiling then
 * stays within one level with the hotspot 5 C under the target to 1 C above it; never near the emergency, never below the
 * 525 MHz floor. A faster hotspot (1 s) with sensor ripple settles the same way. */
static void testThermalSettle()
{
    for(const double tau:{2.0,1.0}) {
        A830DcvsConfig c;c.acd=true;c.thermalTargetDeci=800;   /* ACD on: the table top, 900 MHz; the 80 C target the model brackets */
        boot(c);
        gHeat=HeatModel{};gHeat.tauS=tau;gHeat.wobble=tau<2.0;
        steps(100,0,false);
        CHECK(gDcvs.ceiling()==11 && gDcvs.thermalCeiling()==11 && gDcvs.level()==1 && !gDcvs.stats().limiting);
        HeatTrace early,late;
        for(unsigned i=0;i<1875;++i)heatStep(1000,&early);   /* 30 s */
        for(unsigned i=0;i<3750;++i)heatStep(1000,&late);    /* 60 s more */
        if(gTraceHeat)std::fprintf(stderr,"tau %.1f: early ceiling %u-%u %.1f-%.1f C, late ceiling %u-%u %.1f-%.1f C, %u changes\n",
                                   tau,early.minCeiling,early.maxCeiling,early.minC,early.maxC,late.minCeiling,late.maxCeiling,
                                   late.minC,late.maxC,late.changes);
        /* The transient: 85.2 C at its peak with the 2 s hotspot, 88.5 C with the 1 s one, far under the 105 C emergency. */
        CHECK(early.maxCeiling==11 && early.minCeiling>=6 && early.maxC<90.0 && gDcvs.stats().emergencies==0);
        CHECK(late.maxCeiling-late.minCeiling<=1 && late.minCeiling>=7 && late.maxCeiling<=8 && late.minLevel>=7);
        CHECK(late.minC>=75.0 && late.maxC<=81.5);
        CHECK(gDcvs.stats().thermalDowns>=3 && gDcvs.stats().thermalCaps==1 && gDcvs.ceiling()<11);
        /* The load ends: the hotspot cools, at least 5 C under the target the ceiling climbs one level per 2 s back to the top. */
        HeatTrace idle;
        for(unsigned i=0;i<2500;++i)heatStep(100,&idle);     /* 40 s at 10 % busy */
        CHECK(gDcvs.ceiling()==11 && idle.minCeiling>=7 && gDcvs.stats().thermalUps>=3 && !gDcvs.stats().limiting);
        ++heatCases;
    }
    /* Levels that straddle the band: 607 MHz settles at 73 C (in the band below), 660 MHz at 83 C (above the target). No level
     * holds the target, so the loop cycles, and it cycles between those two levels only. */
    A830DcvsConfig c;c.acd=true;c.thermalTargetDeci=800;
    boot(c);
    gHeat=HeatModel{};gHeat.steady[7]=73;gHeat.steady[8]=83;
    steps(100,0,false);
    HeatTrace warmup,cycle;
    for(unsigned i=0;i<1875;++i)heatStep(1000,&warmup);
    for(unsigned i=0;i<7500;++i)heatStep(1000,&cycle);       /* 2 minutes */
    if(gTraceHeat)std::fprintf(stderr,"straddling levels: ceiling %u-%u %.1f-%.1f C, %u changes\n",cycle.minCeiling,
                               cycle.maxCeiling,cycle.minC,cycle.maxC,cycle.changes);
    CHECK(cycle.minCeiling==7 && cycle.maxCeiling==8 && cycle.changes>=4 && cycle.minC>=72.0 && cycle.maxC<=83.5);
    ++heatCases;
}

/* The discrete rules on exact readings: down per trend window above the target while rising or steady, held while falling,
 * held in the 5 C band, never below the floor; up one level per 2 s of the band below; the emergency; unreadable sensors. */
static void testThermalRules()
{
    A830DcvsConfig c;c.acd=true;c.thermalTargetDeci=800;   /* the rules on an 80 C target (the default is 95 C) */
    boot(c);
    steps(100,0,false);
    CHECK(gDcvs.ceiling()==11 && gDcvs.stats().trend==0);
    /* 90 C, steady: one level per trend window (32 windows of 16 ms), 900 -> 832 -> 734 MHz. */
    const uint32_t downs=gDcvs.stats().thermalDowns;
    temperature(900);
    unsigned n=0;
    while(gDcvs.ceiling()==11 && n<40) {step(950);++n;}
    CHECK(gDcvs.ceiling()==10 && n<=33 && gDcvs.stats().trend==1);
    steps(31,950);
    CHECK(gDcvs.ceiling()==10);
    steps(2,950);
    CHECK(gDcvs.ceiling()==9 && gDcvs.stats().thermalDowns==downs+2 && gDcvs.stats().trend==0 && gDcvs.level()==9);
    /* Falling (90 -> 82 C over 4 s, 1 C per trend window): the ceiling holds; steady again at 82 C it goes on down to the
     * 525 MHz floor (g6) and stays there however hot it is outside an emergency. */
    ramp(900,820,250);
    CHECK(gDcvs.ceiling()==9 && gDcvs.stats().trend==-1);
    steps(32*3+8,950);
    CHECK(gDcvs.ceiling()==6);
    temperature(940);
    steps(32*10,950);
    CHECK(gDcvs.ceiling()==6 && gDcvs.level()==6 && !gDcvs.stats().emergency && gDcvs.stats().limiting);
    /* The band (75-80 C): neither up nor down. */
    temperature(780);
    steps(32*10,950);
    CHECK(gDcvs.ceiling()==6);
    /* At least 5 C under the target: up one level per 2 s (125 windows) of it, the dwell starting when the filtered reading
     * entered the band below. */
    const uint32_t ups=gDcvs.stats().thermalUps;
    temperature(740);
    steps(120,950);
    CHECK(gDcvs.ceiling()==6);
    steps(15,950);
    CHECK(gDcvs.ceiling()==7 && gDcvs.stats().thermalUps==ups+1);
    steps(110,950);
    CHECK(gDcvs.ceiling()==7);
    steps(20,950);
    CHECK(gDcvs.ceiling()==8);
    /* Leaving the band below restarts the dwell. */
    temperature(770);
    steps(60,950);
    temperature(740);
    steps(120,950);
    CHECK(gDcvs.ceiling()==8);
    steps(15,950);
    CHECK(gDcvs.ceiling()==9);
    /* Emergency: 105 C takes 389 MHz (g4) in the same window, whatever the trend; it holds through the 5 C hysteresis; below
     * 100 C the ceiling returns to the floor one level per 500 ms, then the loop goes on from there. */
    temperature(1055);
    step(950);
    CHECK(gDcvs.ceiling()==4 && gDcvs.level()==4 && gDcvs.stats().emergencies==1 && gDcvs.stats().zone==Sm8750ThermalCritical);
    temperature(1005);
    steps(32*8,950);
    CHECK(gDcvs.ceiling()==4 && gDcvs.level()==4);
    temperature(995);
    step(950);
    CHECK(gDcvs.ceiling()==4);
    /* Out of the emergency but still at or above the stock 95 C trip: held (smooth-1220 round 7: the 500 ms way back to the floor
     * started at 99.5 C before, which the stock step_wise does not do). */
    steps(32*4,950);
    CHECK(gDcvs.ceiling()==4);
    temperature(940);   /* under the trip: back to the floor one level per 500 ms (the first step is due at once) */
    step(950);
    CHECK(gDcvs.ceiling()==5);
    steps(32,950);
    CHECK(gDcvs.ceiling()==6);
    steps(32*4,950);
    CHECK(gDcvs.ceiling()==6 && gDcvs.stats().emergencies==1);
    temperature(600);
    steps(130,950);
    CHECK(gDcvs.ceiling()==7);
    steps(125*4,950);
    CHECK(gDcvs.ceiling()==11 && !gDcvs.stats().limiting);
    step(950);
    CHECK(gDcvs.level()==11);
    ++heatCases;
    /* Readings lost for good: macOS applies the unreadable limit immediately. */
    for(unsigned s=1;s<=8;++s)gTsens[s]&=~(1u<<21);
    steps(7,950);
#ifdef ADRENO830_MACOS
    CHECK(gDcvs.ceiling()==7);
#else
    CHECK(gDcvs.ceiling()==11);
#endif
    steps(2,950);
    CHECK(gDcvs.ceiling()==7 && gDcvs.stats().zone==Sm8750ThermalUnknown);
    steps(300,950);
    CHECK(gDcvs.ceiling()==7 && gDcvs.level()==7);
    temperature(500);
    step(950);
#ifdef ADRENO830_MACOS
    CHECK(gDcvs.ceiling()==7);
    steps(125*9,950);
#endif
    CHECK(gDcvs.ceiling()==11);
    /* macOS holds the emergency ceiling through a fault and until a complete sample clears it. */
    boot(c);
    steps(100,0,false);
    temperature(1060);
    step(950);
    CHECK(gDcvs.ceiling()==4);
    for(unsigned s=1;s<=8;++s)gTsens[s]&=~(1u<<21);
    steps(8,950);
    CHECK(gDcvs.ceiling()==4 && gDcvs.stats().zone==Sm8750ThermalUnknown);
#ifdef ADRENO830_MACOS
    steps(300,950);
    CHECK(gDcvs.ceiling()==4 && gDcvs.stats().emergency);
    temperature(1000);
    steps(32,950);
    CHECK(gDcvs.ceiling()==4 && gDcvs.stats().emergency);
    temperature(500);
    steps(125*2,950);
#else
    CHECK(!gDcvs.stats().emergency);
    steps(32*3+2,950);
#endif
    CHECK(gDcvs.ceiling()==7);
#ifndef ADRENO830_MACOS
    steps(100,950);
    CHECK(gDcvs.ceiling()==7 && gDcvs.level()==7);
#endif
    /* A warm first reading (78 C) leaves the start-up cap (607 MHz) in place: the loop works from it. */
    boot(c);
    temperature(780);
    steps(32*10,950);
    CHECK(gDcvs.ceiling()==7);
    temperature(830);
    steps(65,950);
    CHECK(gDcvs.ceiling()==6);
    /* No sensors at all, or sensors that never report VALID: 607 MHz for good, whatever the load. */
    boot(A830DcvsConfig{},false);
    steps(100,0,false);
    steps(200,1000);
    CHECK(gDcvs.ceiling()==7 && gDcvs.level()==7 && gTsensReads==0 && !gDcvs.stats().limiting);
    boot();
    for(unsigned s=1;s<=8;++s)gTsens[s]&=~(1u<<21);
    steps(100,0,false);
    steps(200,1000);
    CHECK(gDcvs.ceiling()==7 && gDcvs.stats().zone==Sm8750ThermalUnknown);
    ++heatCases;
    /* pagani-gpu-ttarget: 70 C moves the whole loop down by 10 C. */
    A830DcvsConfig cool=c;cool.thermalTargetDeci=700;
    boot(cool);
    steps(100,0,false);
    CHECK(gDcvs.ceiling()==11);
    temperature(720);
    steps(33,950);
    CHECK(gDcvs.ceiling()==10);
    temperature(660);
    steps(32*8,950);
    CHECK(gDcvs.ceiling()==10);
    temperature(640);
    steps(135,950);
    CHECK(gDcvs.ceiling()==11);
    /* The heat model under full load with an 85 C target: the loop holds one level higher than at 80 C (660 MHz, 81 C). At 70 C
     * the 525 MHz floor (72 C at full load) would win: the floor is kept outside an emergency whatever the target. */
    A830DcvsConfig warm=c;warm.thermalTargetDeci=850;
    boot(warm);
    gHeat=HeatModel{};
    steps(100,0,false);
    HeatTrace settle,held;
    for(unsigned i=0;i<1875;++i)heatStep(1000,&settle);
    for(unsigned i=0;i<3750;++i)heatStep(1000,&held);
    if(gTraceHeat)std::fprintf(stderr,"target 85: held ceiling %u-%u %.1f-%.1f C\n",held.minCeiling,held.maxCeiling,held.minC,
                               held.maxC);
    CHECK(held.maxCeiling-held.minCeiling<=1 && held.minCeiling>=8 && held.minC>=80.0 && held.maxC<=86.5);
    boot(cool);
    gHeat=HeatModel{};
    steps(100,0,false);
    HeatTrace floor70;
    for(unsigned i=0;i<1875;++i)heatStep(1000);
    for(unsigned i=0;i<1875;++i)heatStep(1000,&floor70);
    CHECK(floor70.minCeiling==6 && floor70.maxCeiling==6 && floor70.maxC<=72.5 && gDcvs.stats().emergencies==0);
    ++heatCases;
}

/* smooth-1220 round 7: the stock GPU die trip on a heat ramp. The stock DT steps the GPU cooling device one state per 4 ms poll
 * while a gpuss zone is at or above 95 C and rising (step_wise), over all its states. On the default config (95 C target) no window
 * may read at or above 95 C without the thermal ceiling under the top, each rising window above it takes one more level, a steady
 * hot reading holds (no recovery), and the 525 MHz loop floor does not stop it; below the trip the ordinary loop recovers. */
static void testStockGpuTripRamp()
{
    A830DcvsConfig c;c.acd=true;   /* the default 95 C target */
    boot(c);
    steps(100,0,false);
    temperature(600);
    steps(20,950);
    CHECK(gDcvs.ceiling()==11 && !gDcvs.stats().limiting);
    const uint8_t floorLevel=6;   /* the 525 MHz loop floor */
    unsigned hotWindows=0,lastCeiling=gDcvs.ceiling();
    for(int d=900;d<=1040;d+=2) {   /* +0.2 C per window to 104 C: below the 105 C emergency */
        temperature(d);step(950);
        if(d>=A830StockGpuTripDeci) {
            ++hotWindows;
            CHECK(gDcvs.thermalCeiling()<11 && gDcvs.stats().limiting);
            CHECK(gDcvs.ceiling()==unsigned(lastCeiling>1?lastCeiling-1:1));   /* rising: one level per window */
        }
        lastCeiling=gDcvs.ceiling();
    }
    CHECK(hotWindows>=40 && gDcvs.ceiling()==1 && gDcvs.ceiling()<floorLevel && gDcvs.stats().emergencies==0);
    steps(125*3,950);   /* 6 s steady at 104 C: held, no recovery */
    CHECK(gDcvs.ceiling()==1);
    temperature(800);   /* cool: the loop climbs back */
    steps(125*12,950);
    CHECK(gDcvs.ceiling()==11 && !gDcvs.stats().limiting);
    /* pagani-gpu-ttarget 100 C does not move the stock trip. */
    A830DcvsConfig high=c;high.thermalTargetDeci=1000;
    boot(high);
    steps(100,0,false);
    temperature(600);steps(20,950);
    temperature(940);step(950);
    temperature(960);step(950);
    CHECK(gDcvs.ceiling()==10);
    ++heatCases;
}

/* What PaganiArmCpu's governor reads: adreno830_thermal_state (deci-C and A830Thermal* flags: a usable reading, the thermal
 * ceiling holding the GPU below its knob/ACD ceiling, the emergency; 0 while asleep, lost or before S10) and adreno830_cpu_hint
 * (the accepted submissions). The DCVS row's thermal field is stored once a second in the design profile only. */
static void testThermalHooks()
{
    resetAll();
    {
        uint32_t flags=7;
        A830Dcvs idle;
        CHECK(idle.thermalState(&flags)==0 && flags==0);
    }
    A830DcvsConfig c;c.acd=true;c.thermalTargetDeci=800;
    boot(c);
    uint32_t flags=0;
    steps(100,0,false);
    CHECK(adreno830_thermal_state(&flags)==450 && flags==A830ThermalValid && adreno830_thermal_state(nullptr)==450);
    temperature(900);
    steps(33,950);
    CHECK(adreno830_thermal_state(&flags)==900 && flags==(A830ThermalValid|A830ThermalLimiting));
    temperature(1062);
    step(950);
    CHECK(adreno830_thermal_state(&flags)==1062 && flags==(A830ThermalValid|A830ThermalLimiting|A830ThermalEmergency));
    /* Status rows once a second: target 80 C, the trend code, the emergency flag. */
    steps(70,950);
    CHECK(!gStatus.thermal.empty() && gStatus.thermal.back()[0]==800 && gStatus.thermal.back()[2]==int32_t(A830StatusThermalEmergency));
    temperature(450);
    steps(70,950);
    CHECK(gStatus.thermal.back()[2]==0 && gStatus.thermal.back()[1]==int32_t(A830StatusTrendFalling));
    steps(200,950);
    CHECK(gStatus.thermal.back()[1]==int32_t(A830StatusTrendSteady));
    /* Asleep (slumber): no reading, no limit for the CPU; the last temperature stays. */
    A830PowerConfig keep;keep.slumber=A830SlumberCxKeep;
    boot(c,true,keep);
    temperature(900);
    steps(10,500);
    steps(33,500);
    CHECK(adreno830_thermal_state(&flags)==900 && (flags&A830ThermalLimiting));
    steps(40,0,false);
    CHECK(gPower.phase()==A830PowerSlumber && adreno830_thermal_state(&flags)==900 && flags==0);
    /* No usable reading: no flag at all (the 607 MHz cap is not heat). */
    boot(c,false);
    steps(50,950);
    CHECK(gDcvs.ceiling()==7 && adreno830_thermal_state(&flags)==0 && flags==0);
    /* The annibale profile: its 160 MHz hold is a limit as well; it stores no DCVS-row field. */
    adreno830_profile_value=A830ProfileAnnibale;
    A830DcvsConfig a;a.initialLevel=1;a.initialBus=2;
    boot(a);
    steps(70,950);
    CHECK(adreno830_thermal_state(&flags)==450 && flags==A830ThermalValid && gStatus.thermal.empty());
    temperature(720);
    step(950);
    CHECK(adreno830_thermal_state(&flags)==720 && flags==(A830ThermalValid|A830ThermalLimiting));
    adreno830_profile_value=A830ProfileDesign;
    /* adreno830_cpu_hint: the accepted submissions as the status block counts them. */
    adreno830_status.submits=0x100000005ull;
    CHECK(adreno830_cpu_hint()==5u);
    adreno830_status.submits=0x100000006ull;
    CHECK(adreno830_cpu_hint()==6u);
    ++heatCases;
}

static void testFixed()
{
    A830DcvsConfig c;c.governor=false;c.fixedLevel=9;
    boot(c);
    /* S10: one vote of pagani-gpu-perf, under the start-up thermal cap (unknown zone: 607 MHz). */
    CHECK(gOps.votes.size()==1 && gOps.votes[0].first==7 && gDcvs.level()==7);
    steps(100,1000);
    CHECK(gDcvs.level()==9 && gOps.votes.size()==2);   /* g9 once the first reading (45 C) lifts the thermal ceiling */
    steps(100,0,false);
    CHECK(gDcvs.level()==9);   /* no idle drop in fixed mode */
    temperature(1070);
    step(500);
    CHECK(gDcvs.level()==4);
    /* pagani-gpu-perf above the ACD ceiling is clamped. */
    c.fixedLevel=11;
    boot(c);steps(200,100);
    CHECK(gDcvs.level()==9);
}

static void testVotesAndSleep()
{
    boot();
    settle();
    gOps.fail["perfVote"]=kIOReturnTimeout;
    const unsigned attempts=gOps.count("perfVote");
    step(880);
    CHECK(gDcvs.level()==1 && gDcvs.stats().voteFailures==1 && adreno830_status.vote_failures==1);
    /* Not on every tick, but with the next window's decision. */
    step(880,true,1000000);
    CHECK(gDcvs.level()==1 && gOps.count("perfVote")==attempts+1);
    step(880);
    CHECK(gDcvs.level()>1 && gOps.count("perfVote")==attempts+2 && adreno830_status.votes==gDcvs.stats().votes);
    /* GMU asleep (CX-keeping slumber): no register read, the target only recorded for HFI M9. */
    A830PowerConfig keep;keep.slumber=A830SlumberCxKeep;
    boot(A830DcvsConfig{},true,keep);
    steps(10,500);
    steps(30,0,false);   /* 250 ms quiet: slumber */
    CHECK(gPower.phase()==A830PowerSlumber && gPower.targetLevel()==1);
#ifndef ADRENO830_MACOS
    CHECK(gDcvs.serviceTick(gEnv.now)<=gEnv.now+WindowNs);   /* asleep, the touch counter is still read every window */
#else
    CHECK(gDcvs.serviceTick(gEnv.now)>gEnv.now+WindowNs);    /* macOS uses event-driven input pre-wake without 16 ms slumber polling */
#endif
    gOps.calls.clear();
    pagani_input_touch_events=pagani_input_touch_events+1;   /* pre-wake at the touch level (g6, bus 4) */
    gEnv.now+=1000000;
    gDcvs.serviceTick(gEnv.now);
    CHECK(gPower.phase()==A830PowerActive && gOps.lastArgs.level==6 && gOps.lastArgs.bus==4 && gDcvs.level()==6);
    /* Asleep again; target changes are recorded without a vote and without MMIO. */
    steps(40,0,false);
    CHECK(gPower.phase()==A830PowerSlumber);
    const size_t quiet=gHw.log.size(),quietVotes=gOps.votes.size();
    steps(100,0,false);
    CHECK(gHw.log.size()==quiet && gOps.votes.size()==quietVotes && gPower.targetLevel()==1);
    /* The ring's queue period is still taken once a second while asleep (the row then reads " | q -"). */
    CHECK(gOps.queueRows>=2 && !gOps.queueAwake.back() && gOps.queueRows==gOps.memoryRows);
}

static void testUnderruns()
{
    A830DcvsConfig c;c.hostFloorKbps=kDdr[3];c.hostBootKbps=kDdr[11];
    boot(c);
    settle();
    steps(10,880);
    CHECK(gDcvs.level()==9 && gDcvs.bus()==8);
    adreno830_dcvs_underruns(1);
    steps(70,880);
    /* First growth: host DDR floor up to level 6; bus unchanged. */
    CHECK(gOps.hostDdr.size()==1 && gOps.hostDdr[0]==kDdr[6] && gDcvs.bus()==8 && adreno830_status.underruns==1);
    adreno830_dcvs_underruns(3);
    steps(70,880);
    /* Second consecutive growth: bus-max (g9: 10). */
    CHECK(gDcvs.bus()==10 && gDcvs.stats().busMaxEntries==1 && gOps.votes.back().second==(0xffff0000u|10));
    /* 10 s without growth: bus back, floor back to pagani-gpu-ddr-floor. */
    steps(700,880);
    CHECK(gDcvs.bus()==8 && gOps.hostDdr.back()==kDdr[3]);
    /* Default floor (= boot level 11 >= level 6): no host vote at all. */
    A830DcvsConfig standard;standard.hostFloorKbps=standard.hostBootKbps=kDdr[11];
    boot(standard);
    settle();
    adreno830_dcvs_underruns(5);
    steps(70,500);
    CHECK(gOps.hostDdr.empty());
}

/* The frame timeline's GpuFreq: each vote the GMU acknowledged, and the load once a second while the GPU is up; and its GpuFrame: what the
 * governor learns of a frame. */
static void testFrameTimeline()
{
    static unsigned votes,loads;
    static uint32_t vote[2],load[3];
    votes=loads=0;
    boot();
    a830TraceSink=[](uint32_t kind,uint32_t a,uint32_t b,uint32_t c) {
        CHECK(kind==kPianoTraceGpuFreq);
        if(c>>16) {++votes;vote[0]=a;vote[1]=c&0xff;CHECK(!b);}
        else {++loads;load[0]=a;load[1]=b;load[2]=c&0xff;}
    };
    steps(200,950);
    CHECK(votes && vote[1]==gPower.votedLevel() && vote[0]==gDcvs.khz(gPower.votedLevel())/1000);
    CHECK(loads>=2 && load[1]>=940 && load[1]<=950 && load[0]==gDcvs.khz(load[2])/1000);
    static unsigned frames;
    static uint32_t frame[3];
    frames=0;
    a830TraceSink=[](uint32_t kind,uint32_t a,uint32_t b,uint32_t c) {
        if(kind==kPianoTraceGpuFrame) {++frames;frame[0]=a;frame[1]=b;frame[2]=c;}
    };
    const uint64_t begin=gEnv.now;
    const uint32_t mhz=gDcvs.khz(gDcvs.level())/1000;
    ++gOps.lastSubmitted;gDcvs.noteSubmit();
    gDcvs.noteFenceDeadline(gOps.lastSubmitted,begin+8000000,8333333);
    gEnv.now+=5000000;
    gOps.retired=gOps.lastSubmitted;
    gOps.runs[gOps.retired]={begin,begin+5000000};
    step(300,false);   /* the window that takes it */
    CHECK(frames==1 && frame[0]==mhz && frame[1]==5000 && frame[2]==8000);
    a830TraceSink=nullptr;
}

static void testServiceAndStatus()
{
    boot();
    gOps.lastSubmitted=10;gOps.retired=10;
    settle();
    /* Once a second: DCVS row with residency (levels 1..11), memory row, fault poll, and the ring's queue period stored
     * after the memory row and before the DCVS row publishes it. */
    CHECK(gStatus.dcvs.size()>=1 && gStatus.memory.size()>=1 && gOps.polls>=1);
    CHECK(gOps.queueRows==gStatus.memory.size() && gOps.queueRows==gStatus.dcvs.size());
    for(size_t i=0;i<gOps.queueOrder.size();++i)CHECK(gOps.queueOrder[i].first==i+1 && gOps.queueOrder[i].second==i);
    const auto &row=gStatus.dcvs.back();
    CHECK(row[4]==160 && row[5]==734 && row[6]==1 && row[7]==11 && gStatus.residency.size()==11);
    steps(700,0,false);
    unsigned sum=0;
    for(uint16_t permille:gStatus.residency)sum+=permille;
    /* Idle and the isolated light work spend the window at the floor, but for the 128 ms of 10 s the light work resumed at and the
     * six windows that remember it. */
    CHECK(sum>=990 && sum<=1000 && gStatus.residency[0]>=970 && gStatus.residency[8]<=13);
    /* Watchdog cadence: work in flight without progress -> a recovery 500 ms after the look that saw it first, by the service thread. */
    gOps.lastSubmitted=12;gOps.retired=11;
    const uint64_t stuck=gEnv.now;
    while(!gRecovery.stats().recoveries && gEnv.now-stuck<2000000000ull)step(800,false);
    CHECK(gEnv.now-stuck>=500000000ull && gEnv.now-stuck<=800000000ull);
    CHECK(gRecovery.stats().recoveries==1 && gRecovery.stats().watchdogHangs==1);
    /* A reported fault is recovered by the next service tick. */
    adreno830_recovery_report(A830FaultCpHwError,0);
    step(100);
    CHECK(gRecovery.stats().recoveries==2 && !gRecovery.pending());
    /* The deadline never lies in the past. */
    CHECK(gDcvs.serviceTick(gEnv.now)>gEnv.now);
    /* The thread starts once through the environment. */
    resetAll();
    A830PowerState p;A830Dcvs d;
    CHECK(p.init(A830PowerConfig{},gIo,gThreadEnv,gPowerOps)==kIOReturnSuccess);
    p.start(2,2);
    CHECK(d.init(A830DcvsConfig{},kTable,gIo,gThreadEnv,gDcvsOps,&p,nullptr,nullptr)==kIOReturnSuccess);
    CHECK(d.start()==kIOReturnSuccess && gEnv.threads==1 && d.start()==kIOReturnBusy);
}

/* The annibale profile (A830Profile.h; kernel-sequences 13, section 14 rows 24 and 38): the governor of the cases above,
 * under a 342 MHz ceiling that only an explicit pagani-gpu-dcvs-max lifts; the 70/60 C rule (160 MHz while any sensor is
 * at 70 C or no usable reading exists, back at once below 60 C) instead of the 85/95 C caps; bw without 0xFFFF0000; and a
 * vote the GMU does not acknowledge ends the changes for the boot. */
static void testAnnibale()
{
    adreno830_profile_value=A830ProfileAnnibale;
    A830DcvsConfig c;c.initialLevel=1;c.initialBus=2;   /* the {1, 1, 2} first vote of S5 */
    boot(c);
    CHECK(gDcvs.stats().annibale && gDcvs.ceiling()==3 && gDcvs.level()==1);   /* cool until read: only the 342 MHz knob ceiling */
    steps(20,950);
    CHECK(gDcvs.level()==3 && gDcvs.ceiling()==3 && !gDcvs.stats().thermalHot);
    CHECK(gOps.votes.back().first==3 && gOps.votes.back().second==3u);   /* g3, bw = its bus level 3 alone */
    for(const auto &vote:gOps.votes)CHECK(!(vote.second&0xffff0000u));
    pagani_input_touch_events=pagani_input_touch_events+1;   /* the touch boost stays under 342 MHz */
    step(100);
    CHECK(gDcvs.level()==3 && gDcvs.stats().touchBoosts==1);
    steps(70,500);
    CHECK(gStatus.dcvs.size()>=1 && gStatus.dcvs.back()[4]==160 && gStatus.dcvs.back()[5]==342);
    /* pagani-gpu-dcvs-max lifts it (still 734 MHz at most with ACD off); ACD on without it: still 342 MHz. */
    A830DcvsConfig lifted=c;lifted.maxGiven=true;lifted.maxMhz=607;
    boot(lifted);steps(20,950);
    CHECK(gDcvs.ceiling()==7 && gDcvs.level()==7);
    lifted.maxMhz=900;
    boot(lifted);steps(30,950);
    CHECK(gDcvs.ceiling()==9 && gDcvs.level()==9);
    A830DcvsConfig acd=c;acd.acd=true;
    boot(acd);steps(20,950);
    CHECK(gDcvs.ceiling()==3);
    /* Thermal: 70.0 C -> 160 MHz at once; 65 C still held; below 60 C the ceiling is back at once (no 500 ms steps). */
    boot(c);steps(20,950);
    temperature(700);
    step(950);
    CHECK(gDcvs.ceiling()==1 && gDcvs.level()==1 && gDcvs.stats().thermalHot && gDcvs.stats().thermalCaps==1);
    temperature(650);
    steps(40,950);
    CHECK(gDcvs.ceiling()==1 && gDcvs.level()==1);
    temperature(599);
    step(950);
    CHECK(gDcvs.ceiling()==3 && !gDcvs.stats().thermalHot);
    step(950);
    CHECK(gDcvs.level()==3);
    temperature(699);   /* 69.9 C: not hot */
    steps(5,950);
    CHECK(gDcvs.ceiling()==3);
    temperature(900);   /* the design's 85 C cap would be 607 MHz; annibale holds 160 MHz */
    step(950);
    CHECK(gDcvs.ceiling()==1 && gDcvs.stats().zone==Sm8750ThermalHot);
    /* No usable reading: no sensors at all, or sensors that lose VALID. */
    boot(c,false);
    steps(5,950);
    CHECK(gDcvs.ceiling()==1 && gDcvs.level()==1 && gTsensReads==0 && gDcvs.stats().thermalHot);
    boot(c);steps(20,950);
    for(unsigned n=1;n<=8;++n)gTsens[n]&=~(1u<<21);
    steps(4,950);
#ifdef ADRENO830_MACOS
    CHECK(gDcvs.ceiling()==1 && gDcvs.level()==1);
#else
    CHECK(gDcvs.ceiling()==3 && gDcvs.level()==3);
#endif
    steps(10,950);
    CHECK(gDcvs.ceiling()==1 && gDcvs.level()==1 && gDcvs.stats().zone==Sm8750ThermalUnknown);
#ifdef ADRENO830_MACOS
    // Losing the hottest zone cannot use the remaining cool values to clear the hold.
    temperature(599);
    steps(20,950);
    CHECK(gDcvs.ceiling()==3);
    temperature(730);
    step(950);
    temperature(400);
    gTsens[3]&=~Sm8750TsensValidBit;
    steps(20,950);
    CHECK(gDcvs.ceiling()==1 && gDcvs.stats().thermalHot);
    temperature(600);
    step(950);
    CHECK(gDcvs.ceiling()==1);
    temperature(599);
    steps(20,950);
    CHECK(gDcvs.ceiling()==3 && !gDcvs.stats().thermalHot);
    // A newly written slot caps pending wake/target votes before another governor service tick.
    adreno830_dcvs_set_ceiling(160000);
    gPower.setTarget(3,3);
    CHECK(gPower.targetLevel()==1 && gPower.targetBus()==2);
    adreno830_dcvs_set_ceiling(0);
#endif
    /* An unacknowledged vote ends the changes: no retry within the stop's delay, the target stays the level the GMU has. */
    boot(c);
    gOps.fail["perfVote"]=kIOReturnTimeout;
    steps(3,950);
    CHECK(gDcvs.level()==1 && gDcvs.stats().voteFailures==1 && gDcvs.stats().votesStopped && gPower.targetLevel()==1 &&
          gPower.targetBus()==2 && adreno830_status.vote_failures==1);
    const unsigned attempts=gOps.count("perfVote");
    steps(200,950);
    temperature(800);steps(10,950);temperature(450);steps(10,950);
    CHECK(gOps.count("perfVote")==attempts && gDcvs.level()==1 && gPower.targetLevel()==1);
    /* gpu-nolatch: the stop is no longer for the boot - VoteStopRetryNs later the vote path tries again, and a GMU that
     * acknowledges once more resumes the changes (one that fails again re-stops for another delay). */
    gEnv.now+=A830Dcvs::VoteStopRetryNs;
    gOps.fail.erase("perfVote");
    steps(3,950);
    CHECK(gOps.count("perfVote")==attempts+1 && gDcvs.level()>1 && gPower.targetLevel()>1);
    /* Fixed mode (pagani-gpu-dcvs=0): pagani-gpu-perf under the 342 MHz ceiling, voted at once. */
    A830DcvsConfig fixed=c;fixed.governor=false;fixed.fixedLevel=7;
    boot(fixed);
    CHECK(gOps.votes.size()==1 && gOps.votes[0].first==3 && gOps.votes[0].second==3u && gDcvs.level()==3);
    adreno830_profile_value=A830ProfileDesign;
}

/* pagani-gpu-maxlevel (A830DcvsConfig::maxLevel; in the annibale profile S0 then hands over the whole DT table, as kTable
 * here): the knob ceiling is GMU level n, beyond the table its top; an explicit pagani-gpu-dcvs-max lowers it; the ACD-off
 * 734 MHz ceiling and the thermal rules stay. The governor is the one above: at 99 % busy 160 -> 342 -> 734 MHz in
 * two windows, every vote with the level's DT bus (alone, annibale), the 70/60 C hold of the annibale profile intact. */
static unsigned maxLevelCases;
static void testMaxLevel()
{
    adreno830_profile_value=A830ProfileAnnibale;
    A830DcvsConfig c;c.initialLevel=1;c.initialBus=2;c.maxLevel=9;
    boot(c);
    CHECK(gDcvs.ceiling()==9 && gDcvs.level()==1);
    step(990);   /* the first window only takes the busy sample */
    CHECK(gDcvs.level()==1);
    const uint8_t ramp[][2]={{3,3},{9,8}};   /* GMU level, its DT bus */
    for(const auto &want:ramp) {
        step(990);
        CHECK(gDcvs.level()==want[0] && gDcvs.bus()==want[1]);
        CHECK(gOps.votes.back().first==want[0] && gOps.votes.back().second==uint32_t(want[1]));   /* bus alone, no 0xFFFF0000 */
    }
    steps(70,990);
    CHECK(gDcvs.level()==9 && gStatus.dcvs.size()>=1 && gStatus.dcvs.back()[4]==160 && gStatus.dcvs.back()[5]==734);
    /* The annibale thermal hold stays: 70 C -> 160 MHz at once, below 60 C the ceiling level 9 is back at once. */
    temperature(700);
    step(990);
    CHECK(gDcvs.ceiling()==1 && gDcvs.level()==1 && gDcvs.stats().thermalHot);
    temperature(599);
    step(990);step(990);
    CHECK(gDcvs.ceiling()==9 && gDcvs.level()>=3 && !gDcvs.stats().thermalHot);
    /* Ceilings: a lower level; beyond the table its top, under the ACD-off 734 MHz until ACD runs; dcvs-max lowers it. */
    c.maxLevel=5;boot(c);steps(30,990);
    CHECK(gDcvs.ceiling()==5 && gDcvs.level()==5);
    c.maxLevel=16;boot(c);steps(30,990);
    CHECK(gDcvs.ceiling()==9 && gDcvs.level()==9);
    c.acd=true;boot(c);steps(30,990);
    CHECK(gDcvs.ceiling()==11 && gDcvs.level()==11);
    gDcvs.setAcd(false);
    CHECK(gDcvs.ceiling()==9);
    c.acd=false;c.maxLevel=11;c.maxGiven=true;c.maxMhz=607;boot(c);steps(30,990);
    CHECK(gDcvs.ceiling()==7 && gDcvs.level()==7);
    /* Fixed mode (pagani-gpu-dcvs=0) under the level ceiling. */
    A830DcvsConfig fixed;fixed.initialLevel=1;fixed.initialBus=2;fixed.maxLevel=9;fixed.governor=false;fixed.fixedLevel=11;
    boot(fixed);
    CHECK(gOps.votes.size()==1 && gOps.votes[0].first==9 && gOps.votes[0].second==8u && gDcvs.level()==9);
    /* Without the knob the annibale ceiling is 342 MHz again. */
    c=A830DcvsConfig{};c.initialLevel=1;c.initialBus=2;boot(c);steps(30,990);
    CHECK(gDcvs.ceiling()==3 && gDcvs.level()==3);
    /* The design profile: n is its ceiling too (the unknown-zone thermal cap of 607 MHz first, then level n). */
    adreno830_profile_value=A830ProfileDesign;
    A830DcvsConfig d;d.maxLevel=7;boot(d);steps(100,0,false);
    CHECK(gDcvs.ceiling()==7);
    d.maxLevel=16;boot(d);steps(100,0,false);
    CHECK(gDcvs.ceiling()==9);
    maxLevelCases+=9;
}

/* park() before a timed reset: from the next tick the lowest level and its bus, whatever the load, the touch or the wake
 * boost asks for, and for the rest of the boot; the C hook reaches the running governor. */
/* The screen rule through the service thread (pagani-screenoff bit 1): the thread reads PaganiPanel's pagani_screen_state each
 * tick; with the display off the GPU sleeps after its quiet second and the thread then wakes only for its status period (no
 * touch polling every window); touches on the dark display neither boost nor wake; the thread wakes the GPU at the touch level once
 * the word says on; without the rule the word changes nothing. */
static void testScreen()
{
    A830PowerConfig rule;rule.screenSlumber=A830SlumberCxKeep;
    boot(A830DcvsConfig{},true,rule);
    settle();
    pagani_screen_state=0;
    steps(200,0,false);
    CHECK(gPower.phase()==A830PowerActive);   /* P0 with the display on: never asleep */
    pagani_screen_state=1;                    /* off (one change) */
    steps(55,0,false);
    CHECK(gPower.phase()==A830PowerActive && gPower.screenOff());
    steps(10,0,false);
    CHECK(gPower.phase()==A830PowerSlumber && gPower.screenSlept() && gPower.stats().screenEntries==1);
    /* Asleep and dark: the next deadline is the status period, not the next window. */
    const uint64_t next=gDcvs.serviceTick(gEnv.now);
    CHECK(next>gEnv.now+WindowNs);
    /* Dark touches: no boost, no wake, not counted. */
    const uint32_t touches=gDcvs.stats().touches,boosts=gDcvs.stats().touchBoosts;
    pagani_input_touch_events=pagani_input_touch_events+3;
    steps(20,0,false);
    CHECK(gPower.phase()==A830PowerSlumber && gDcvs.stats().touches==touches && gDcvs.stats().touchBoosts==boosts &&
          gPower.stats().touchWakes==0);
    pagani_screen_state=2;                    /* on again */
    gOps.calls.clear();
    gEnv.now+=1000000;
    gDcvs.serviceTick(gEnv.now);
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().screenWakes==1 && gOps.lastArgs.level==6 && gOps.lastArgs.bus==4);
    CHECK(gOps.count("gmuStart")==1 && gDcvs.level()==6);
    /* Touches with the display on boost as before. */
    pagani_input_touch_events=pagani_input_touch_events+1;
    step(100);
    CHECK(gDcvs.stats().touches==touches+1);
    /* Off again, then a submission while dark wakes it; it sleeps again after the next quiet second. */
    pagani_screen_state=3;
    steps(70,0,false);
    CHECK(gPower.phase()==A830PowerSlumber && gPower.stats().screenEntries==2);
    CHECK(gPower.acquire()==kIOReturnSuccess && gPower.phase()==A830PowerActive);
    gDcvs.noteSubmit();++gOps.lastSubmitted;gOps.retired=gOps.lastSubmitted;
    gPower.release();
    steps(70,0,false);
    CHECK(gPower.phase()==A830PowerSlumber && gPower.stats().screenEntries==3);
    pagani_screen_state=4;
    steps(2,0,false);
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().screenWakes==2);

    /* Without the rule: the word changes nothing (P0 stays up, dark touches boost as ever). */
    boot();
    settle();
    pagani_screen_state=5;
    const uint32_t lit=gDcvs.stats().touches;
    pagani_input_touch_events=pagani_input_touch_events+1;
    steps(200,0,false);
    CHECK(gPower.phase()==A830PowerActive && !gPower.screenOff() && gDcvs.stats().touches==lit+1);
    pagani_screen_state=0;
}

static void testPark()
{
    boot();
    settle();
    steps(4,950);
    CHECK(gDcvs.level()==9);
    gDcvs.park();
    step(950);
    CHECK(gDcvs.level()==1 && gDcvs.ceiling()==1 && gOps.votes.back().first==1 &&
          gOps.votes.back().second==(0xffff0000u|kTable.levels[0].bus));
    pagani_input_touch_events=pagani_input_touch_events+1;
    steps(20,1000);
    CHECK(gDcvs.level()==1);
    adreno830_dcvs_park();   /* a second park (the hook) changes nothing */
    steps(2,1000);
    CHECK(gDcvs.level()==1 && gDcvs.ceiling()==1);
}

/* boost342 (piano-gpu-boost, GPU-DAILY.md): a boost floor from any thread for its hold, the highest of overlapping requests until the
 * latest end, the input default (0: the touch boost's level and hold), a GMU level or MHz, every ceiling winning (the annibale 342). */
static void testBoostRequests()
{
    adreno830_profile_value=A830ProfileAnnibale;
    A830DcvsConfig c;c.initialLevel=1;c.initialBus=2;
    boot(c);                                  /* the daily default: annibale, ceiling 342 (level 3) */
    steps(100,0,false);
    CHECK(gDcvs.level()==1 && gDcvs.ceiling()==3);
    CHECK(adreno830_dcvs_boost(0,0)==0);      /* the input boost: 734 MHz for 300 ms, capped at 342 */
    step(0,false);
    CHECK(gDcvs.level()==3 && gDcvs.stats().boostRequests==1);
    steps(17,0,false);                        /* 288 ms later still held */
    CHECK(gDcvs.level()==3);
    steps(3,0,false);
    CHECK(gDcvs.level()==1);                  /* ended after its 300 ms */
    CHECK(adreno830_dcvs_boost(2,1000)==0);   /* GMU level 2 (222 MHz) for 1 s */
    step(0,false);
    CHECK(gDcvs.level()==2);
    CHECK(adreno830_dcvs_boost(342,100)==0);  /* a higher, shorter one: 342 until the longer end */
    step(0,false);
    CHECK(gDcvs.level()==3);
    steps(70,0,false);                        /* past the 1 s end */
    CHECK(gDcvs.level()==1);
    CHECK(adreno830_dcvs_boost(607,200)==0);  /* above the ceiling: the ceiling wins */
    step(0,false);
    CHECK(gDcvs.level()==3);
#ifdef ADRENO830_MACOS
    steps(20,0,false);
    adreno830_dcvs_set_ceiling(222000);       /* Low Power Mode style slot below the boost */
    CHECK(adreno830_dcvs_boost(342,500)==0);
    step(0,false);
    CHECK(gDcvs.level()<=2);
    adreno830_dcvs_set_ceiling(0);
#endif
}

/* Input events (piano-gpu-boost param1 = 0 and adreno830_dcvs_input_boost) count as touches: the touch boost and, asleep with
 * the pre-wake on, an event-driven wake; on the native path no 16 ms touch poll is scheduled. */
static void testInputEvents()
{
    adreno830_profile_value=A830ProfileAnnibale;
    A830DcvsConfig c;c.initialLevel=1;c.initialBus=2;
    boot(c);
    steps(100,0,false);
    CHECK(gDcvs.level()==1);
    const uint32_t touches=gDcvs.stats().touches,boosts=gDcvs.stats().touchBoosts;
    const unsigned wakes=gEnv.wakes;
    CHECK(adreno830_dcvs_boost(0,0)==0);
    CHECK(gEnv.wakes>wakes);                      /* the request wakes the DCVS thread */
    step(0,false);
    CHECK(gDcvs.stats().touches==touches+1 && gDcvs.stats().touchBoosts==boosts+1);
    CHECK(gDcvs.level()==3);                      /* 734 MHz touch boost under the annibale 342 MHz ceiling */
    adreno830_dcvs_input_boost();
    step(0,false);
    CHECK(gDcvs.stats().touches==touches+2);
    CHECK(gDcvs.stats().touchBoosts==boosts+1);   /* still inside the 300 ms hold */
    steps(20,0,false);
    CHECK(gDcvs.level()==1);                      /* the hold ended on time */
#ifdef ADRENO830_MACOS
    A830PowerConfig p;p.slumber=A830SlumberCxKeep;p.touchPrewake=true;
    boot(c,true,p);
    steps(25,0,false);                            /* 400 ms quiet: slumber (idleMs 250) */
    CHECK(gPower.phase()==A830PowerSlumber);
    const uint64_t next=gDcvs.serviceTick(gEnv.now);
    CHECK(next>gEnv.now+WindowNs);                /* the old 16 ms touch poll is gone on the native path */
    const unsigned tw=gPower.stats().touchWakes;
    adreno830_dcvs_input_boost();
    gDcvs.serviceTick(gEnv.now);
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().touchWakes==tw+1);
    steps(25,0,false);
    CHECK(gPower.phase()==A830PowerSlumber);
    CHECK(adreno830_dcvs_boost(0,0)==0);          /* piano-gpu-boost param1 = 0 pre-wakes from slumber too */
    gDcvs.serviceTick(gEnv.now);
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().touchWakes==tw+2);
#endif
    adreno830_profile_value=A830ProfileDesign;
}

/* machdep.piano_gpu_busy: the 80 ms burst boundary, submissions inside a burst at the lowest level, busy time at the lowest level, and
 * the frames: line. */
static void testCounters()
{
    adreno830_profile_value=A830ProfileAnnibale;
    uint64_t a[5],b[5],k[7];
    A830DcvsConfig c;c.initialLevel=1;c.initialBus=2;
    boot(c);
    steps(100,0,false);
    CHECK(gDcvs.level()==1 && adreno830_dcvs_busy(a)==0);
    step(100);                                /* a burst begins, resumed at the 342 MHz ceiling */
    CHECK(gDcvs.level()==3);
    steps(30,100);                            /* a light 60 fps stream: 34 MHz of work */
    CHECK(gDcvs.level()==1 && adreno830_dcvs_busy(b)==0);
    CHECK(b[3]-a[3]==1 && b[2]-a[2]==31 && b[4]-a[4]==30-A830Governor::ResumeWindows);   /* all but the burst's first and the resume's windows at 160 */
    CHECK(b[0]>a[0] && b[1]-a[1]>(b[0]-a[0])*7/10);
    CHECK(adreno830_dcvs_frames(k)==0);
    const A830DcvsStats &st=gDcvs.stats();
    CHECK(k[0]==0 && k[1]==0 && k[2]==st.windows && k[2]>0 && k[3]==st.votes && k[4]==0 && k[5]==1 && k[6]==0);
    adreno830_profile_value=A830ProfileDesign;
}

/* gpu/fullopp1: a boost's cap (Android's launch: a 443 MHz floor and a cap for the hold, the lowest cap of overlapping requests, gone
 * when the hold ends). */
static void testBoostCap()
{
    adreno830_profile_value=A830ProfileAnnibale;
    A830DcvsConfig c;c.initialLevel=1;c.initialBus=2;c.maxLevel=11;c.maxMhz=900;c.maxGiven=true;c.acd=true;
    boot(c);
    steps(20,0,false);
    CHECK(gDcvs.level()==1 && gDcvs.ceiling()==11);
    CHECK(adreno830_dcvs_boost_capped(443,500,100)==-2 && adreno830_dcvs_boost_capped(443,500,1200)==-2);
    CHECK(adreno830_dcvs_boost_capped(443,500,832)==0);
    step(0,false);
    CHECK(gDcvs.level()==5 && gDcvs.ceiling()==10 && gDcvs.boostCap(gEnv.now)==832000);
    steps(6,1000);
    CHECK(gDcvs.level()==10);                                  /* saturated under the cap */
    CHECK(adreno830_dcvs_boost_capped(443,100,967)==0);       /* a later, higher cap: the lower one stays until the later end */
    step(1000);
    CHECK(gDcvs.ceiling()==10 && gDcvs.boostCap(gEnv.now)==832000);
    steps(30,1000);                                            /* past the hold: no cap, the top again */
    CHECK(gDcvs.boostCap(gEnv.now)==0 && gDcvs.ceiling()==11 && gDcvs.level()==11);
    CHECK(adreno830_dcvs_boost(443,500)==0);                  /* the plain boost: no cap */
    step(1000);
    CHECK(gDcvs.boostCap(gEnv.now)==0 && gDcvs.ceiling()==11);
    adreno830_profile_value=A830ProfileDesign;
}

/* What the first submission after idle asks for goes under the thermal and guard limits of that moment. */
static void testResumeCaps()
{
    static uint8_t thermalCap;
    A830DcvsOps ops=gDcvsOps;
    ops.qualificationThermal=[](void *) -> uint64_t {return (1ull<<40)|thermalCap;};
    A830DcvsConfig c;
    c.acd=true;c.initialLevel=1;c.qualificationR3b=true;
    for(uint8_t hardCap:{0,1}) {
        thermalCap=11;
        boot(c,true,{},ops);
        steps(12,1000);
        CHECK(gDcvs.level()==11);
        steps(125,0,false);
        CHECK(gDcvs.level()==1 && !gDcvs.stats().resumes);
        thermalCap=4;
        if(hardCap)gPower.latchGuardLimit(hardCap);
        const uint8_t cap=hardCap?hardCap:thermalCap;
        const size_t votes=gOps.votes.size();
        step(1000);
        CHECK(gDcvs.level()==cap && gDcvs.policyLevel()>cap && gDcvs.stats().lastResumeLevel==cap);
        CHECK(gDcvs.stats().resumes==1);
        for(size_t i=votes;i<gOps.votes.size();++i)CHECK(gOps.votes[i].first<=cap);
        steps(8,1000);
        CHECK(gDcvs.level()==cap);
    }

    // On the design thermal loop, a submit between windows must also sample the current ceiling.
    c.qualificationR3b=false;
    boot(c);
    steps(12,1000);
    CHECK(gDcvs.level()==11);
    steps(125,0,false);
    const uint32_t windows=gDcvs.stats().windows;
    temperature(1060);
    gDcvs.noteSubmit();
    gDcvs.serviceTick(gEnv.now);
    CHECK(gDcvs.stats().windows==windows && gDcvs.level()==4 && gDcvs.stats().lastResumeLevel==4);
}

#ifdef ADRENO830_MACOS
/* An idle GPU costs the thread its status period and nothing more: 2 s without work take 2 windows, 20 lone submissions their own. */
static void testIdleCost()
{
    constexpr uint64_t Ms=1000000;
    boot();
    steps(20,950);
    uint64_t next=gDcvs.serviceTick(gEnv.now);
    unsigned ticks=0;
    const auto advance=[&](uint64_t until) {
        while(next<until) {
            CHECK(next>=gEnv.now);
            gEnv.now=next;++ticks;
            next=gDcvs.serviceTick(gEnv.now);
        }
        gEnv.now=until;
    };
    advance(gEnv.now+100*Ms);
    CHECK(gDcvs.isIdle() && gDcvs.level()==1);
    const uint32_t parked=gDcvs.stats().windows;
    ticks=0;
    advance(gEnv.now+2000*Ms);
    CHECK(gDcvs.stats().windows==parked+2 && ticks<=4);   /* the status rows, and A830PowerState's own look */
    const uint64_t base=gEnv.now;
    const uint32_t first=gDcvs.stats().windows,resumes=gDcvs.stats().resumes;
    for(unsigned frame=0;frame<20;++frame) {
        advance(base+frame*500*Ms);
        const unsigned notifications=gEnv.wakes;
        ++gOps.lastSubmitted;
        gDcvs.noteSubmit();
        CHECK(gEnv.wakes==notifications+1);
        next=gDcvs.serviceTick(gEnv.now);
        gHw.busyTicks+=A830_XO_HZ/1000;
        advance(gEnv.now+2*Ms);
        gOps.retired=gOps.lastSubmitted;
    }
    advance(base+10000*Ms);
    std::printf("idle DCVS: %u windows for 20 lone submissions in 10 s\n",gDcvs.stats().windows-first);
    CHECK(gDcvs.stats().resumes==resumes+20 && gDcvs.stats().windows-first<=20*5+10);
}

static void testActiveIdleMin()
{
    adreno830_profile_value=A830ProfileAnnibale;
    constexpr uint64_t Window=8000000ull;   /* two to a DCVS window, eight to its idle time */
    A830DcvsConfig c;
    c.minMhz=222;c.maxLevel=7;c.qualification607=true;c.qualificationR3b=true;
    A830DcvsOps ops=gDcvsOps;
    ops.qualificationThermal=[](void *) -> uint64_t {return (1ull<<40)|7;};

    boot(c,true,{},ops);
    for(unsigned i=0;i<10;++i)step(0,false,Window);
    CHECK(gDcvs.level()==2 && gDcvs.bus()==2);
    const unsigned locks=gEnv.locks;
    CHECK(gPower.acquire()==kIOReturnSuccess && gEnv.locks==locks);
    gPower.release();

    c.activeIdleMin=true;
    boot(c,true,{},ops);
    gPower.setQualificationCeiling(7,6);
    gPower.setQualificationLease(gEnv.now+100*Window);
    for(unsigned i=0;i<7;++i)step(0,false,Window);
    step(0,false,Window-1);
    CHECK(gPower.votedLevel()==2);
    step(0,false,1);
    CHECK(gPower.phase()==A830PowerActive && gDcvs.level()==1 && gDcvs.floorLevel()==2);
    CHECK(gPower.targetLevel()==2 && gPower.targetBus()==2); // Keep the next M9 at the capped demand floor.

    adreno830_dcvs_set_ceiling(160000);
    const size_t voteCount=gOps.votes.size();
    CHECK(gPower.acquire()==kIOReturnSuccess && gPower.votedLevel()==1 && gOps.votes.size()==voteCount);
    gPower.release();
    adreno830_dcvs_set_ceiling(0);

    CHECK(gPower.acquire()==kIOReturnSuccess);
    CHECK(gPower.holders()==1 && gPower.votedLevel()==2 && gPower.votedBus()==2);
    CHECK(gOps.votes.size()==voteCount+1 && gOps.votes.back().first==2 && gDcvs.level()==1); // ACK before dispatch or a service tick.
    gPower.release();
    const unsigned wakes=gEnv.wakes;
    const uint32_t lowSubmits=gDcvs.stats().lowSubmits;
    gDcvs.noteSubmit();
    step(100,true,1000000);
    CHECK(gEnv.wakes>wakes && gDcvs.level()==7 && gDcvs.stats().lowSubmits==lowSubmits);
    for(unsigned i=0;i<12;++i)step(1000,true,Window);
    CHECK(gDcvs.level()==7 && gDcvs.bus()==6);
    for(unsigned i=0;i<7;++i)step(0,false,Window);
    CHECK(gDcvs.level()>1);
    for(unsigned i=0;i<2;++i)step(0,false,Window);
    CHECK(gDcvs.level()==1 && gOps.votes.back().first==1 && gOps.votes.back().second==2);
    CHECK(gOps.hostDdr.empty() && gPower.stats().entries==0);

    CHECK(gPower.acquire()==kIOReturnSuccess);
    CHECK(gPower.votedLevel()==2);
    step(0,false,1000000);
    CHECK(gDcvs.level()==2); // A holder may be about to submit.
    gPower.release();
    ++gOps.lastSubmitted; // Queue work without the submission hook.
    const uint32_t resumes=gDcvs.stats().resumes;
    step(0,false,Window);
    CHECK(gDcvs.level()==7 && gDcvs.stats().resumes==resumes+1); // The ring seqno also resumes the previous vote.
    for(unsigned i=0;i<24;++i)step(0,false,Window);
    CHECK(gDcvs.level()==2 && gPower.inFlight());
    const uint64_t delayedTick=gEnv.now+Window;
    gEnv.now=delayedTick+9*Window;
    gOps.retired=gOps.lastSubmitted;
    gDcvs.serviceTick(delayedTick);
    for(unsigned i=0;i<7;++i)step(0,false,Window);
    CHECK(gDcvs.level()==2); // A long-running job starts its quiet interval at retirement.
    step(0,false,Window);
    CHECK(gDcvs.level()==1);

    gDcvs.requestBoost(525000,30);
    step(0,false,1000000);
    CHECK(gDcvs.level()==6);
    step(0,false,4*Window);
    CHECK(gDcvs.level()==1); // Boost expires between stretched windows.
    adreno830_dcvs_set_ceiling(342000);
    gDcvs.requestBoost(607000,30);
    step(1000,true,Window);
    CHECK(gDcvs.level()==3);
    gPower.holdQualificationLow(true);
    step(1000,true,Window);
    CHECK(gDcvs.level()==1 && gDcvs.bus()==2); // A thermal low hold still wins over all demand/boosts.
    gPower.holdQualificationLow(false);
    adreno830_dcvs_set_ceiling(0);
    gPower.setQualificationLease(gEnv.now);
    step(1000,true,Window);
    CHECK(gPower.guardLimit()==1 && !gPower.qualificationBlocked() && gDcvs.level()<=3);

    static bool takeHolder;
    A830PowerEnv race=gPowerEnv;
    race.lock=[](void *context) {
        if(takeHolder) {
            takeHolder=false;
            CHECK(gPower.acquire()==kIOReturnSuccess);
        }
        envLock(context);
    };
    boot(c,true,{},ops,race);
    for(unsigned i=0;i<7;++i)step(0,false,Window);
    takeHolder=true;
    step(0,false,Window);
    CHECK(gPower.holders()==1 && gPower.votedLevel()==2 && gOps.votes.empty());
    gPower.release();

    boot(c,true,{},ops);
    gPower.qualificationGuard([](void *,uint64_t,A830ExitContext) {},nullptr);
    gRecovery.qualification(nullptr,nullptr);
    gRecovery.qualificationR3b();gRecovery.qualificationDaily();
    for(unsigned i=0;i<8;++i)step(0,false,Window);
    CHECK(gPower.votedLevel()==1);
    gOps.fail["perfVote"]=kIOReturnTimeout;
    CHECK(gPower.acquire()==A830ReturnNotResponding && !gPower.holders());
    CHECK(gRecovery.pending() && gPower.qualificationBlocked() && gDcvs.stats().voteFailures==1);
    step(0,false,1000000);
    CHECK(!gRecovery.pending() && !gPower.qualificationBlocked() && gPower.qualificationLatched() && gRecovery.stats().recoveries==1);
    CHECK(gPower.acquire()==kIOReturnSuccess && gPower.votedLevel()==2);
    gPower.release();

    boot(c,true,{},ops);
    for(unsigned i=0;i<8;++i)step(0,false,Window);
    CHECK(gPower.votedLevel()==1 && gPower.enterSlumber(A830SlumberCxKeep)==kIOReturnSuccess);
    CHECK(gPower.phase()==A830PowerSlumber);
    CHECK(gPower.acquire()==kIOReturnSuccess && gPower.phase()==A830PowerActive);
    CHECK(gOps.lastArgs.level==7 && gOps.lastArgs.bus==6 && gPower.votedLevel()==7);   // the resume, under the 607 MHz ceiling
    gPower.release();

    c.governor=false;c.fixedLevel=3;
    boot(c,true,{},ops);
    for(unsigned i=0;i<10;++i)step(0,false,Window);
    CHECK(gDcvs.level()==3 && gDcvs.floorLevel()==2);

    // W-409: active demand floor 342 MHz (GMU level 3, bus 3) still drops to 160 MHz (level 1, bus 2) at active idle after 64 ms
    // and restores level 3 (bus 3) synchronously on acquire() before dispatch.
    c.governor=true;c.minMhz=342;c.activeIdleMin=true;
    boot(c,true,{},ops);
    gPower.setQualificationCeiling(7,6);
    gPower.setQualificationLease(gEnv.now+100*Window);
    for(unsigned i=0;i<7;++i)step(0,false,Window);
    step(0,false,Window-1);
    CHECK(gPower.votedLevel()==3 && gDcvs.floorLevel()==3);
    step(0,false,1);
    CHECK(gPower.phase()==A830PowerActive && gDcvs.level()==1 && gPower.votedLevel()==1 && gPower.votedBus()==2);
    CHECK(gPower.targetLevel()==3 && gPower.targetBus()==3);
    const size_t restoreVotes=gOps.votes.size();
    CHECK(gPower.acquire()==kIOReturnSuccess);
    CHECK(gPower.holders()==1 && gPower.votedLevel()==3 && gPower.votedBus()==3 && gOps.votes.size()==restoreVotes+1);
    gPower.release();
    gDcvs.noteSubmit();
    step(100,true,1000000);
    CHECK(gDcvs.level()>=3);
    for(unsigned i=0;i<18;++i)step(50,true,Window);   // past the 128 ms resume burst, light active frames settle at level 3 (342 MHz)
    CHECK(gDcvs.level()==3 && gDcvs.bus()==3);
    for(unsigned i=0;i<9;++i)step(0,false,Window);    // 64+ ms quiet drops back to 160 MHz (level 1)
    CHECK(gDcvs.level()==1 && gPower.votedLevel()==1);
    adreno830_profile_value=A830ProfileDesign;
}

/* The busy traces recorded on pad1 under the installed Step 82 (a 734 MHz burst cap, smooth-1220 round 7), where every real load averaged
 * 30-63 % busy at 734 MHz. A governor change must pass them: the bench still reaches and holds the top.
 * Model: each sample is one 16 ms window. The bench is GPU-bound (its busy does not fall with the clock: more clock, more frames);
 * the display loads carry fixed work per window (busy x recorded MHz / replayed MHz, at most 100 %). */
#include "dcvs_traces_82.h"
struct Replay82 {unsigned windows=0,maxMhz=0,atLeast967=0,lateWindows=0,lateAtLeast967=0;uint32_t votes=0;uint64_t khz=0;};
static constexpr Adreno830Level kPianoLevels[]=PIANO_GPU_BIN2_LEVELS;
static constexpr uint32_t kPianoDdr[]=PIANO_GPU_DDR_KBPS;
static constexpr A830DcvsTable kPianoTable={kPianoLevels,PIANO_GPU_BIN2_COUNT,kPianoDdr,PIANO_GPU_DDR_KBPS_COUNT};
static void bootPiano()
{
    A830DcvsConfig c;
    c.acd=true;c.initialLevel=1;
    gDcvs={};
    boot(c,true,{},gDcvsOps,gPowerEnv,kPianoTable);
}
template<size_t N>
static Replay82 replay82(const DcvsTraceSample (&trace)[N],bool gpuBound)
{
    bootPiano();
    steps(40,0,false);
    const uint32_t votes=gDcvs.stats().votes;
    Replay82 r;
    for(size_t i=0;i<N;++i) {
        const unsigned now=gDcvs.khz(gDcvs.level())/1000;
        uint32_t busy=trace[i].busy;
        if(!gpuBound && now)busy=uint32_t(std::min<uint64_t>(1000,uint64_t(busy)*trace[i].mhz/now));
        step(busy,busy>0);
        const unsigned mhz=gDcvs.khz(gDcvs.level())/1000;
        ++r.windows;r.khz+=gDcvs.khz(gDcvs.level());
        if(mhz>r.maxMhz)r.maxMhz=mhz;
        if(mhz>=967)++r.atLeast967;
        if(i>=N/2) {++r.lateWindows;if(mhz>=967)++r.lateAtLeast967;}
    }
    r.votes=gDcvs.stats().votes-votes;
    return r;
}

static void testReplay82Traces()
{
    struct Case {const char* name;Replay82 r;};
    const Case cases[]={{"bench",replay82(kTrace82Bench,true)},{"caspin",replay82(kTrace82Caspin,false)},
                        {"appsgrid",replay82(kTrace82Appsgrid,false)},{"weather",replay82(kTrace82Weather,false)}};
    for(const auto& k:cases)
        std::printf("replay82 %-8s max %u MHz, mean %u MHz, >=967 %u%% (second half %u%%), %u votes in %u windows\n",k.name,k.r.maxMhz,
                    unsigned(k.r.khz/k.r.windows/1000),100*k.r.atLeast967/k.r.windows,100*k.r.lateAtLeast967/k.r.lateWindows,
                    k.r.votes,k.r.windows);
    const auto& bench=cases[0].r;
    CHECK(bench.maxMhz==1100 && bench.lateAtLeast967*100>=bench.lateWindows*90);
}

/* PianoThermal's CPU floor reads the load of the whole table's clock: a desktop burst never sets it, a benchmark at the top does. */
static void testGpuLoadOnPianoTable()
{
    bootPiano();
    steps(40,0,false);
    pianothermal::perf::GpuActiveFloor floor;
    const auto tick=[&](uint32_t busy,bool shown=false) {
        if(shown)gDcvs.noteFrame(gEnv.now+WindowNs-1000000,gEnv.now+WindowNs,0,0);
        step(busy);
        const uint64_t nowMs=gEnv.now/1000000;
        const auto load=PianoGpuLoad::recent(adreno830_dcvs_load(),nowMs);
        floor.update(nowMs,load.loadPermille,false);
    };
    const auto busyOf=[](uint32_t workMhz) {
        const uint64_t busy=uint64_t(workMhz)*1000000u/gDcvs.khz(gDcvs.level());
        return busy<1000?uint32_t(busy):1000u;
    };
    unsigned cpuPins=0,quietMhz=0;
    for(unsigned cycle=0;cycle<2;++cycle) {
        for(unsigned i=0;i<150;++i) {tick(busyOf(715),true);cpuPins+=floor.on();}
        for(unsigned i=0;i<150;++i) {
            tick(busyOf(198),true);
            cpuPins+=floor.on();
            if(i>=30) {quietMhz=gDcvs.khz(gDcvs.level())/1000;CHECK(quietMhz==342);}
        }
    }
    CHECK(cpuPins==0);
    steps(40,0,false);
    unsigned benchmarkTop=0,benchmarkPins=0,shippedRequests=0,legacyRequests=0,engaged=0;
    for(unsigned i=0;i<100;++i) {
        tick(980);
        const bool atTop=gDcvs.khz(gDcvs.level())==1100000;
        benchmarkTop+=atTop;
        if(i>=3)CHECK(atTop);
        if(i>=15)benchmarkPins+=floor.on();
        /* Since 2026-12-20 (Step 81) the floor engages as before but ships with target 0: no CPU request; the A/B target -1
         * reproduces the old 3,532 MHz request on exactly the engaged windows. */
        engaged+=floor.on();
        shippedRequests+=pianothermal::perf::gpuFloorRequestMhz(floor.on(),true,pianothermal::perf::kGpuFloorShippedMhz,3532)!=0;
        legacyRequests+=pianothermal::perf::gpuFloorRequestMhz(floor.on(),true,pianothermal::perf::kGpuFloorLegacy,3532)==3532;
    }
    CHECK(benchmarkTop>=97 && benchmarkPins==85);
    CHECK(shippedRequests==0 && legacyRequests==engaged && engaged>=benchmarkPins);
    std::printf("piano 1,100 MHz table: 198 MHz of desktop work at %u MHz, %u/600 CPU-floor windows on; benchmark %u/100 GPU windows at "
                "1,100 MHz, %u/85 steady CPU-floor windows on\n",quietMhz,cpuPins,benchmarkTop,benchmarkPins);
}
#endif

/* gpu-thermal-latch (2026-12-06): the annibale 70/60 C hold with per-zone validity (Sm8750TsensZonesFilter). One gpuss zone that
 * stops reporting while the others read 40-50 C no longer holds 160 MHz: its last value is held for the 2 s bound (125 windows)
 * and then it is "no data"; a real 70 C on a live zone still holds at once and below 60 C releases at once; a zone lost hot stays
 * held while the live zones read 60 C or more; fewer than 4 live zones is still "no usable reading" (macOS: 160 MHz). */
static unsigned zoneFaultCases;
static void testAnnibaleZoneFault()
{
    adreno830_profile_value=A830ProfileAnnibale;
    A830DcvsConfig c;c.initialLevel=1;c.initialBus=2;c.maxGiven=true;c.maxMhz=607;
    boot(c);steps(20,950);
    CHECK(gDcvs.ceiling()==7 && gDcvs.level()==7);
    gTsens[5]&=~Sm8750TsensValidBit;                 /* zone gpuss-4 dead for good, the others at 41-45 C */
    unsigned held=0;
    for(unsigned i=0;i<3750;++i) {step(950);held+=gDcvs.ceiling()==1;}   /* 60 s */
    CHECK(held==0 && gDcvs.level()==7 && !gDcvs.stats().thermalHot);
    CHECK(gDcvs.stats().faultedZones==0x10 && gDcvs.stats().zoneEpisodes==1 && gDcvs.stats().zoneExclusions==1);
    ++zoneFaultCases;
    temperature(700);gTsens[5]&=~Sm8750TsensValidBit;   /* 70 C on a live zone: held at once */
    step(950);
    CHECK(gDcvs.ceiling()==1 && gDcvs.stats().thermalHot);
    temperature(650);gTsens[5]&=~Sm8750TsensValidBit;steps(40,950);
    CHECK(gDcvs.ceiling()==1);
    temperature(599);gTsens[5]&=~Sm8750TsensValidBit;step(950);   /* below 60 C on every live zone: back at once */
    CHECK(gDcvs.ceiling()==7 && !gDcvs.stats().thermalHot);
    ++zoneFaultCases;
    /* the hottest zone (gpuss-2, sensor 3) vanishes at 73 C while the others read 69 C: held past the bound; once they cool the
     * stale value is dropped and the hold releases */
    temperature(730);step(950);
    CHECK(gDcvs.ceiling()==1);
    gTsens[3]&=~Sm8750TsensValidBit;steps(200,950);
    CHECK(gDcvs.ceiling()==1 && gDcvs.stats().thermalHot);
    temperature(500);gTsens[3]&=~Sm8750TsensValidBit;step(950);
    CHECK(gDcvs.ceiling()==7 && !gDcvs.stats().thermalHot && (gDcvs.stats().faultedZones&0x4));
    /* review P1: the excluded zone stays out when the live zones warm again (65 C, below the 70 C hold): its stale 73 C must not
     * come back and hold 160 MHz */
    temperature(650);gTsens[3]&=~Sm8750TsensValidBit;steps(100,950);
    CHECK(gDcvs.ceiling()==7 && !gDcvs.stats().thermalHot && (gDcvs.stats().faultedZones&0x4));
    ++zoneFaultCases;
    /* review P0: 5 zones lost at 66 C with 3 live zones at 62-65 C: held values do not make a quorum (macOS: the unreadable hold) */
    temperature(500);steps(2,950);
    temperature(660);steps(2,950);
    for(unsigned n=1;n<=5;++n)gTsens[n]&=~Sm8750TsensValidBit;
    steps(200,950);
#ifdef ADRENO830_MACOS
    CHECK(gDcvs.ceiling()==1 && gDcvs.stats().thermalHot);
#endif
    ++zoneFaultCases;
    temperature(500);step(950);                       /* it reads again: joins in, nothing faulted */
    CHECK(gDcvs.stats().faultedZones==0 && gDcvs.ceiling()==7);
    ++zoneFaultCases;
    /* fewer than 4 live zones: no usable reading */
    for(unsigned n=1;n<=5;++n)gTsens[n]&=~Sm8750TsensValidBit;
    steps(200,950);
#ifdef ADRENO830_MACOS
    CHECK(gDcvs.ceiling()==1 && gDcvs.level()==1);
#else
    CHECK(gDcvs.ceiling()==7);
#endif
    temperature(450);steps(2,950);
    CHECK(gDcvs.ceiling()==7);
    ++zoneFaultCases;
}

#ifdef ADRENO830_MACOS
// The saved W-141 G counters cover many flips. Replay their interval means at the measured flip spacing (work, so a higher clock is
// less busy): one frame per interval, begun at the last flip and wanted at its own.
static int replayW141()
{
    unsigned total=0,late=0,votes=0;
    uint64_t khzNs=0,ns=0;
    for(unsigned row=0;row<12;++row) {
        bootPiano();
        steps(40,0,false);
        unsigned frames=0,previous=0;
        const uint32_t votesBefore=gDcvs.stats().votes;
        uint64_t rowKhzNs=0,rowNs=0;
        for(;;) {
            unsigned us,tick,busy;
            CHECK(std::scanf("%u%u%u",&us,&tick,&busy)==3);
            if(!us)break;
            CHECK(tick>previous && busy<=1000 && us>2000);
            previous=tick;
            const uint64_t span=uint64_t(us)*1000,begin=gEnv.now;
            ++gOps.lastSubmitted;gDcvs.noteSubmit();
            gDcvs.serviceTick(gEnv.now);
            if(busy)gDcvs.noteFenceDeadline(gOps.lastSubmitted,begin+span);
            // The trace's busy time at its 734 MHz.
            const uint32_t khz=gDcvs.khz(gDcvs.level());
            const uint64_t work=span*busy/1000*734000/khz;
            for(uint64_t at=0;at<span;) {
                const uint64_t part=std::min<uint64_t>(span-at,WindowNs/4),run=at<work?std::min(part,work-at):0;
                gEnv.now+=part;at+=part;
                gHw.busyTicks+=uint64_t(A830_XO_HZ)*run/1000000000ull;
                if(at>=work && gOps.retired!=gOps.lastSubmitted) {
                    gOps.retired=gOps.lastSubmitted;
                    gOps.runs[gOps.retired]={begin,begin+work};
                }
                rowKhzNs+=uint64_t(gDcvs.khz(gDcvs.level()))*part;rowNs+=part;
                gDcvs.serviceTick(gEnv.now);
            }
            gOps.retired=gOps.lastSubmitted;
            ++frames;
        }
        CHECK(frames>0);
        const unsigned rowVotes=gDcvs.stats().votes-votesBefore;
        steps(20,0,false);
        CHECK(gDcvs.level()==gDcvs.floorLevel() && gDcvs.bus()==gDcvs.busOf(gDcvs.level()));   // no vote outlives the work
        std::printf("%c%u frames=%u late=%u votes=%u mhz=%llu\n",row%2?'B':'A',1+row/2,frames,gDcvs.stats().lateFrames,rowVotes,
                    static_cast<unsigned long long>(rowKhzNs/rowNs/1000));
        total+=frames;late+=gDcvs.stats().lateFrames;votes+=rowVotes;khzNs+=rowKhzNs/1000;ns+=rowNs;
    }
    std::printf("W-141 frames=%u late=%u votes=%u mhz=%llu\n",total,late,votes,static_cast<unsigned long long>(khzNs/ns));
    return 0;
}
#endif

int main(int argc,char **argv)
{
    /* The design profile for the cases written for it; testAnnibale switches to the annibale one (the boot default). */
    adreno830_profile_value=A830ProfileDesign;
#ifdef ADRENO830_MACOS
    if(argc==2 && !std::strcmp(argv[1],"--w141"))return replayW141();
#else
    (void)argc;(void)argv;
#endif
    testLevels();
    testBusyCounterWindows();
    testIfpcBusyAndResidency();
    testCapReleaseKeepsDemandBound();
    testWork();
    testResumeAfterQuiet();
    testBoosts();
    testThermalSettle();
    testThermalRules();
    testStockGpuTripRamp();
    testThermalHooks();
    testFixed();
    testVotesAndSleep();
    testUnderruns();
    testFrameTimeline();
    testServiceAndStatus();
    testAnnibale();
    testAnnibaleZoneFault();
    testMaxLevel();
    testBoostRequests();
    testInputEvents();
    testCounters();
    testBoostCap();
    adreno830_profile_value=A830ProfileDesign;
    testResumeCaps();
#ifdef ADRENO830_MACOS
    testContactWake();
    testDarkSlumberDeadline();
    testSlumberEventWait();
    testIdleCost();
    testActiveIdleMin();
    testGpuLoadOnPianoTable();
    testReplay82Traces();
#endif
    adreno830_profile_value=A830ProfileDesign;
    testScreen();
    testPark();
    std::printf("PASS: A830 DCVS on busy and temperature traces: the level the work asks for and its six windows, idle 64 ms, resume, touch, "
                "ACD ceiling; design thermal loop: %u heat cases (full load settles within one level 5 C "
                "under the 80 C target to 1 C above it for 1 s and 2 s hotspots, levels straddling the band cycle between those "
                "two only, down per 500 ms above it unless falling, the "
                "5 C band, the 525 MHz floor, 389 MHz at 105 C and back to the floor per 500 ms below 100 C, up per 2 s, "
                "pagani-gpu-ttarget, 607 MHz without readings, the top from a cool first reading, "
                "adreno830_thermal_state and adreno830_cpu_hint), fixed "
                "mode, votes on change, sleep without MMIO, underrun floor and bus-max, watchdog, status; "
                "annibale profile: 342 MHz unless pagani-gpu-dcvs-max, 160 MHz at 70 C or unreadable until below 60 C, bw "
                "without 0xFFFF0000, an unacknowledged vote ends the changes; pagani-gpu-maxlevel: %u ceiling cases (ramp "
                "160/342/734 MHz with the DT bus, level n, the top beyond the table under ACD off, dcvs-max, thermal "
                "hold, fixed mode, design); "
                "the screen rule through the service thread (PaganiPanel's word, dark touches "
                "ignored, no window polling while dark, on again at the touch level); the pad1 traces of Step 82 (%u checks)\n",
                heatCases,maxLevelCases,gChecks);
    return 0;
}
