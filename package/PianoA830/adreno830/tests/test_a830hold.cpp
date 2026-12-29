/* SPDX-License-Identifier: MIT */
/* host-test: A830Dcvs.cpp A830PowerState.cpp A830Recovery.cpp platform/sm8750/Sm8750Tsens.c
 * GPU compute hold (W-396, A830ComputeHold.h; NativeAdrenoMethodComputeHold's kernel side below the IOKit wrapper), on the register
 * model with the DCVS's service thread run from deadline to deadline as the kernel's thread runs it. Both passes: the lease table
 * (the highest of the live leases, a slot back at its end, 16 owners and no more); the calls' arguments (a level, MHz, the two
 * zeros, the 10 s bound, before the DCVS runs); the floor in the DCVS's vote (several connections: the highest; a close and a zero
 * give it back at the next tick; a 10 s lease falls back at 10 s; the knob, thermal and guard ceilings still cap it; a fixed level
 * stays fixed); no P1 slumber while a lease applies, the quiet time counted again from its end, a GPU asleep woken by the call,
 * a failed wake left to the recovery; with IFPC one OOB_GPU reference for however many leases, back at the last release and at
 * the end, not asked again on every tick after the GMU refused, given back before a slumber's S2 and forgotten by a recovery; the
 * service thread's deadlines (no spinning for a lease) and a lease taken while it is on its way into the slumber; the state line.
 * ADRENO830_MACOS pass: suspend() and resume() during a lease (never kIOReturnBusy for the lease, the exact entry sequence, no wake
 * and no reference while shut, the rest of a lease in force again after the resume, one that ended meanwhile not), the board's
 * sleep marker without the gate, the external ceiling, the active-idle vote and the host's idle votes kept away for the lease. */
#include "A830PowerFakes.h"
#include "A830Profile.h"
#include "NativeAdrenoABI.h"
#include <cstring>

/* The wire record and its bound are the kernel side's (NativeAdrenoPublish.cpp passes the two words on as they come). */
static_assert(NativeAdrenoMethodComputeHold==26 && sizeof(NativeAdrenoAbiComputeHold)==8 &&
              offsetof(NativeAdrenoAbiComputeHold,mhz_or_level)==0 && offsetof(NativeAdrenoAbiComputeHold,hold_ms)==4 &&
              uint32_t(NativeAdrenoAbiComputeHoldMaxMs)==uint32_t(A830ComputeHoldMaxMs),"the ComputeHold record");

static A830PowerState gPower;
static A830Recovery gRecovery;
static A830Dcvs gDcvs;

static uint32_t gTsens[9];
static uint32_t tsensRead(void *,uint32_t offset)
{
    const uint32_t n=(offset-0xa0)/4;
    return n>=1 && n<=8?gTsens[n]:0;
}
static const Sm8750TsensIo gTsensIo={nullptr,tsensRead};

static constexpr uint64_t Ms=1000000ull;
static constexpr uint64_t A=0xa001,B=0xb002,C=0xc003;   /* three connections (the wrapper passes its object's address) */

static void boot(A830DcvsConfig config=A830DcvsConfig{},const A830PowerConfig &power=A830PowerConfig{},const A830DcvsOps &ops=gDcvsOps)
{
    resetAll();
    gQueuePower=&gPower;
    for(unsigned n=1;n<=8;++n)gTsens[n]=(uint32_t(n==3?450:410)&0xfffu)|1u<<21;   /* 45 C: no thermal limit of the design loop */
    CHECK(gPower.init(power,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    CHECK(gRecovery.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,gRecoveryOps,&gPower)==kIOReturnSuccess);
    gPower.start(config.initialLevel,config.initialBus);
    CHECK(gDcvs.init(config,kTable,gIo,gPowerEnv,ops,&gPower,&gRecovery,&gTsensIo)==kIOReturnSuccess);
    CHECK(gDcvs.start()==kIOReturnSuccess);
    if(power.ifpc) {   /* the GMU at its IFPC idle level with GX off: what a slumber's S3 waits for */
        gHw.at(A830PowerWinGmu,M(A8XX_GMUCX_RPMH_POWER_STATE))=A830_GMU_RPMH_POWER_STATE_IFPC;
        gHw.at(A830PowerWinGmu,M(A8XX_GMUCX_GFX_PWR_CLK_STATUS))=A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF;
    }
}

/* The service thread: a tick now, then one at each deadline the last tick gave, and one at the end. Returns the ticks. */
static unsigned run(uint64_t ms)
{
    const uint64_t end=gEnv.now+ms*Ms;
    unsigned ticks=0;
    for(;;) {
        const uint64_t next=gDcvs.serviceTick(gEnv.now);
        ++ticks;
        CHECK(!gEnv.locked && ticks<100000);
        if(gEnv.now>=end)break;
        gEnv.now=next>gEnv.now?(next<end?next:end):gEnv.now+Ms;
    }
    return ticks;
}
/* A call, as the wrapper makes it; it must have woken the service thread, which then runs. */
static IOReturn hold(uint64_t owner,uint32_t mhzOrLevel,uint32_t holdMs,bool wakes=true)
{
    const unsigned before=gEnv.wakes;
    const IOReturn result=adreno830_compute_hold(owner,mhzOrLevel,holdMs);
    CHECK(!gEnv.locked && (gEnv.wakes>before)==wakes);
    gDcvs.serviceTick(gEnv.now);
    return result;
}
static void close(uint64_t owner,bool had=true)
{
    const unsigned before=gEnv.wakes;
    adreno830_compute_hold_release(owner);
    CHECK(!gEnv.locked && (gEnv.wakes>before)==had);
    gDcvs.serviceTick(gEnv.now);
}
static A830ComputeHoldState state()
{
    A830ComputeHoldState s;
    CHECK(adreno830_compute_hold_state(&s)==0);
    return s;
}
static A830DcvsConfig wide()
{
    A830DcvsConfig c;
    c.acd=true;c.initialLevel=1;c.initialBus=2;   /* ACD on: the whole table, 160..900 MHz */
    return c;
}

static void testTable()
{
    A830ComputeHold t;
    uint64_t next=7,last=7;
    uint32_t leases=7;
    CHECK(t.level(0,&next,&last,&leases)==0 && !next && !last && !leases && !t.has(A));
    CHECK(t.set(A,3,10*Ms,0) && t.set(B,7,4*Ms,0) && t.set(C,5,6*Ms,0));
    CHECK(t.level(0,&next,&last,&leases)==7 && next==4*Ms && last==10*Ms && leases==3);
    CHECK(t.level(4*Ms-1)==7 && t.level(4*Ms,&next)==5 && next==6*Ms);     /* a lease is over at its end */
    CHECK(t.level(6*Ms)==3 && t.level(10*Ms-1)==3 && t.level(10*Ms,&next,&last,&leases)==0 && !next && !last && !leases);
    CHECK(t.set(A,2,20*Ms,0) && t.level(0)==7 && t.level(6*Ms)==2 && t.level(19*Ms)==2);   /* a call replaces its owner's lease */
    CHECK(t.release(B) && !t.release(B) && !t.has(B) && t.level(0,nullptr,nullptr,&leases)==5 && leases==2);
    /* The end is kept in whole milliseconds, rounded up: never shorter than asked. */
    CHECK(t.set(B,9,5*Ms+1,0) && t.level(5*Ms+1)==9 && t.level(6*Ms-1)==9 && t.level(6*Ms)==2);
    /* 16 owners; the 17th waits for a release or for a lease's end, and an owner's own renewal always has its slot. */
    t.reset();
    for(uint64_t owner=1;owner<=A830ComputeHoldLeases;++owner)CHECK(t.set(owner,uint8_t(owner),(owner<=2?50:100)*Ms,0));
    CHECK(!t.set(99,11,100*Ms,0) && !t.has(99) && t.level(0,nullptr,nullptr,&leases)==16 && leases==16);
    CHECK(t.set(5,1,100*Ms,0) && t.level(0)==16);
    CHECK(t.release(16) && t.set(99,11,100*Ms,0) && !t.set(98,11,100*Ms,0));
    CHECK(t.set(98,12,100*Ms,50*Ms) && !t.has(1) && t.has(2) && t.set(97,13,100*Ms,50*Ms) && !t.has(2) && !t.set(96,1,100*Ms,50*Ms));
    CHECK(!t.release(1) && t.level(50*Ms,nullptr,nullptr,&leases)==15 && leases==16);
    /* The line of machdep.piano_gpu_compute_hold. */
    const A830ComputeHoldState s={2,7,607,9500,1,1,12,3,1,2,4,5};
    char line[A830ComputeHoldLineBytes];
    const int n=A830ComputeHoldLine(line,sizeof line,0,s);
    CHECK(n>0 && size_t(n)<sizeof line && !std::strcmp(line,"status 0 leases 2 level 7 mhz 607 remaining_ms 9500 in_force 1 oob 1 "
          "sets 12 releases 3 refused 1 wakes 2 oob_takes 4 oob_failures 5\n"));
    const A830ComputeHoldState most={~0u,~0u,~0u,~0u,~0u,~0u,~0u,~0u,~0u,~0u,~0u,~0u};
    CHECK(size_t(A830ComputeHoldLine(line,sizeof line,-1,most))<sizeof line);
}

static void testFloor()
{
    boot(wide());
    run(2000);
    CHECK(gDcvs.level()==1 && gDcvs.ceiling()==11 && gPower.computeHoldLevel(gEnv.now)==0);
    /* Several connections: the highest floor, each until its own end. */
    const uint64_t t0=gEnv.now;
    CHECK(hold(A,607,10000)==kIOReturnSuccess && gDcvs.level()==7 && gOps.votes.back().first==7);
    CHECK(hold(B,9,2000)==kIOReturnSuccess && gDcvs.level()==9);
    CHECK(hold(C,1100,500)==kIOReturnSuccess && gDcvs.level()==11);          /* above the table: its top */
    A830ComputeHoldState s=state();
    CHECK(s.leases==3 && s.level==11 && s.mhz==900 && s.remainingMs>9990 && s.remainingMs<=10000 && s.inForce==1 && !s.oob);
    CHECK(s.sets==3 && !s.releases && !s.refused && !s.wakes && !s.oobTakes && !s.oobFailures);
    run(499);
    CHECK(gDcvs.level()==11);
    run(2);
    CHECK(gDcvs.level()==9 && state().leases==2);                            /* C's 500 ms are over */
    /* A close gives its floor back at once; so does a zero in either field; an owner without a lease changes nothing. */
    close(B);
    CHECK(gDcvs.level()==7 && state().releases==1);
    close(B,false);
    CHECK(hold(B,10,3000)==kIOReturnSuccess && gDcvs.level()==10);
    CHECK(hold(B,0,3000)==kIOReturnSuccess && gDcvs.level()==7);
    CHECK(hold(B,10,3000)==kIOReturnSuccess && gDcvs.level()==10);
    CHECK(hold(B,10,0)==kIOReturnSuccess && gDcvs.level()==7 && state().releases==3);
    CHECK(hold(B,0,0,false)==kIOReturnSuccess && state().releases==3);
    /* A call replaces its connection's lease: lower, and shorter. */
    CHECK(hold(B,8,5000)==kIOReturnSuccess && gDcvs.level()==8);
    CHECK(hold(B,2,100)==kIOReturnSuccess && gDcvs.level()==7);
    run(101);
    CHECK(state().leases==1);
    /* 10 s after its call A's lease is over and the clock is the idle GPU's again: at that tick, not at a later one. */
    gEnv.now=t0+9999*Ms;
    gDcvs.serviceTick(gEnv.now);
    CHECK(gDcvs.level()==7 && state().remainingMs==1);
    const uint64_t due=gDcvs.serviceTick(gEnv.now);
    CHECK(due>=t0+10000*Ms && due<t0+10001*Ms);
    gEnv.now=due;
    gDcvs.serviceTick(gEnv.now);
    s=state();
    CHECK(gDcvs.level()==1 && !s.leases && !s.level && !s.mhz && !s.remainingMs && !s.inForce);
    /* The arguments. */
    CHECK(hold(A,7,A830ComputeHoldMaxMs+1,false)==kIOReturnBadArgument && hold(A,7,~0u,false)==kIOReturnBadArgument && !state().leases);
    CHECK(hold(A,0,A830ComputeHoldMaxMs+1,false)==kIOReturnBadArgument);
    CHECK(hold(A,3,A830ComputeHoldMaxMs)==kIOReturnSuccess && gDcvs.level()==3);     /* a GMU level */
    CHECK(hold(A,16,1000)==kIOReturnSuccess && gDcvs.level()==11);                  /* one of a longer table: this one's top */
    CHECK(hold(A,17,1000)==kIOReturnSuccess && gDcvs.level()==1);                   /* 17 MHz: the lowest level at or above */
    CHECK(hold(A,161,1000)==kIOReturnSuccess && gDcvs.level()==2);
    CHECK(hold(A,900,1000)==kIOReturnSuccess && gDcvs.level()==11);
    CHECK(hold(A,~0u,1000)==kIOReturnSuccess && gDcvs.level()==11);                 /* no overflow into a low level */
    CHECK(hold(A,4294968,1)==kIOReturnSuccess && gDcvs.level()==11);
    run(2);
    CHECK(gDcvs.level()==1);
    /* 16 connections hold; the 17th is refused until one of them is gone. */
    for(uint64_t owner=1;owner<=A830ComputeHoldLeases;++owner)CHECK(hold(owner,2,owner==16?1000:8000)==kIOReturnSuccess);
    CHECK(hold(A,9,1000,false)==kIOReturnNoResources && gDcvs.level()==2 && state().refused==1 && state().leases==16);
    CHECK(hold(7,5,8000)==kIOReturnSuccess && gDcvs.level()==5);
    close(3);
    CHECK(hold(A,9,1000)==kIOReturnSuccess && gDcvs.level()==9 && hold(B,9,1000,false)==kIOReturnNoResources);
    run(1001);                                                                      /* owner 16's and A's are over */
    CHECK(hold(B,9,1000)==kIOReturnSuccess && hold(C,9,1000)==kIOReturnSuccess && state().leases==16);
    run(8000);
    CHECK(!state().leases && gDcvs.level()==1);
    /* Work under a lease: the governor may ask for more, never for less than the floor. */
    CHECK(hold(A,6,10000)==kIOReturnSuccess && gDcvs.level()==6);
    for(unsigned i=0;i<40;++i) {
        gEnv.now+=16*Ms;
        gHw.busyTicks+=uint64_t(A830_XO_HZ)*16/1000;
        gDcvs.noteSubmit();++gOps.lastSubmitted;gOps.retired=gOps.lastSubmitted;
        gDcvs.serviceTick(gEnv.now);
        CHECK(gDcvs.level()>=6);
    }
    CHECK(gDcvs.level()==11);
    run(3000);
    CHECK(gDcvs.level()==6);
    close(A);
    CHECK(gDcvs.level()==1);
}

static void testCeilings()
{
    /* The knob ceiling (ACD off: 734 MHz). */
    A830DcvsConfig c;c.initialLevel=1;
    boot(c);
    run(2000);
    CHECK(gDcvs.ceiling()==9 && hold(A,900,10000)==kIOReturnSuccess && gDcvs.level()==9);
    /* The guard's limit, at once. */
    gPower.latchGuardLimit(1);
    run(20);
    CHECK(gDcvs.level()==1 && state().inForce==1);
    gPower.releaseGuardLimit();
    run(1100);
    CHECK(gDcvs.level()==9);
#ifdef ADRENO830_MACOS
    /* The external ceiling (Low Power Mode, PianoThermal, the battery's): below the lease, and gone again. */
    adreno830_dcvs_set_ceiling(222000);
    run(20);
    CHECK(gDcvs.level()==2);
    CHECK(hold(A,900,10000)==kIOReturnSuccess && hold(B,11,10000)==kIOReturnSuccess && gDcvs.level()==2);   /* a renewal does not lift it */
    adreno830_dcvs_set_ceiling(0);
    run(20);
    CHECK(gDcvs.level()==9);
#endif
    /* The thermal ceiling: a lease taken under it gets the ceiling; a ceiling that comes down during a lease takes the clock with it
     * and no vote goes above it; the lease has the rest back when the ceiling rises. */
    static uint8_t thermalCap;
    A830DcvsOps ops=gDcvsOps;
    ops.qualificationThermal=[](void *) -> uint64_t {return (1ull<<40)|thermalCap;};
    c=wide();c.qualificationR3b=true;
    thermalCap=4;
    boot(c,{},ops);
    run(2000);
    CHECK(gDcvs.level()==1 && gDcvs.ceiling()==4);
    size_t votes=gOps.votes.size();
    CHECK(hold(A,900,10000)==kIOReturnSuccess && gDcvs.level()==4);
    run(3000);
    CHECK(gDcvs.level()==4 && state().level==11 && state().mhz==900);   /* the line shows what was asked for */
    thermalCap=2;
    run(1100);
    CHECK(gDcvs.level()==2 && gDcvs.ceiling()==2);
    CHECK(hold(A,900,10000)==kIOReturnSuccess && gDcvs.level()==2);
    for(size_t i=votes;i<gOps.votes.size();++i)CHECK(gOps.votes[i].first<=4);
    votes=gOps.votes.size();
    run(3000);
    for(size_t i=votes;i<gOps.votes.size();++i)CHECK(gOps.votes[i].first<=2);
    thermalCap=11;
    run(1100);
    CHECK(gDcvs.level()==11);
    close(A);
    CHECK(gDcvs.level()==1);
    /* A fixed level (no governor) stays fixed. */
    c=A830DcvsConfig{};c.governor=false;c.fixedLevel=3;
    boot(c);
    run(500);
    const uint8_t fixed=gDcvs.level();
    CHECK(hold(A,900,5000)==kIOReturnSuccess && gDcvs.level()==fixed && state().inForce==1);
    run(6000);
    CHECK(gDcvs.level()==fixed && !state().leases);
}

static A830PowerConfig p1(bool ifpc=false)
{
    A830PowerConfig p;
    p.slumber=A830SlumberFull;p.idleMs=100;p.touchPrewake=false;p.ifpc=ifpc;   /* the 100 ms P1 */
    return p;
}

static void testSlumber()
{
    /* Without a lease the quiet GPU slumbers after its 100 ms. */
    boot(wide(),p1());
    run(120);
    CHECK(gPower.phase()==A830PowerSlumber && gPower.stats().entries==1);
    /* A lease taken on the sleeping GPU wakes it in the call, as a submission would have to. */
    gOps.calls.clear();
    CHECK(hold(A,7,3000)==kIOReturnSuccess && gPower.phase()==A830PowerActive && gOps.count("gmuStart")==1);
    CHECK(gPower.stats().wakes==1 && state().wakes==1 && gDcvs.level()==7);
    /* No slumber while it applies, with no submission at all; the thread does not spin for it. */
    const unsigned ticks=run(2999);
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().entries==1 && gPower.stats().aborts==0 && gDcvs.level()==7 && ticks<200);
    /* The quiet time counts from the lease's end. */
    run(2);
    CHECK(!state().leases && gPower.phase()==A830PowerActive);
    run(96);
    CHECK(gPower.phase()==A830PowerActive);
    run(8);
    CHECK(gPower.phase()==A830PowerSlumber && gPower.stats().entries==2);
    /* Renewed every 2 s for 5 s, as a client does: up for the 30 s, and down 100 ms after the close. */
    CHECK(hold(A,7,5000)==kIOReturnSuccess && gPower.phase()==A830PowerActive);
    for(unsigned i=0;i<15;++i) {
        run(2000);
        CHECK(hold(A,7,5000)==kIOReturnSuccess);
    }
    CHECK(gPower.phase()==A830PowerActive && gPower.stats().entries==2 && state().wakes==2 && state().sets==17);
    close(A);
    run(96);
    CHECK(gPower.phase()==A830PowerActive);
    run(8);
    CHECK(gPower.phase()==A830PowerSlumber && gPower.stats().entries==3);
    /* A lease does not replace the submission's own reference: work still wakes and holds the GPU as before. */
    CHECK(gPower.acquire()==kIOReturnSuccess && gPower.holders()==1);
    gPower.release();
    CHECK(hold(B,5,1000)==kIOReturnSuccess && gPower.holders()==0 && !gPower.inFlight());
    /* An explicit slumber is not the service thread's: it goes down under a lease, and the next renewal brings the GPU back. */
    CHECK(gPower.enterSlumber(A830SlumberFull)==kIOReturnSuccess && gPower.phase()==A830PowerSlumber);
    run(300);
    CHECK(gPower.phase()==A830PowerSlumber && state().leases==1);
    CHECK(hold(B,5,1000)==kIOReturnSuccess && gPower.phase()==A830PowerActive && state().wakes==3);
    close(B);
    run(120);
    CHECK(gPower.phase()==A830PowerSlumber);
    /* A wake that fails goes to the recovery as any wake does; the lease stands and applies once the GPU is back. */
    gOps.fail["gmuStart"]=kIOReturnTimeout;
    const unsigned failures=gPower.stats().failures;
    CHECK(adreno830_compute_hold(A,9,4000)==kIOReturnSuccess && gPower.stats().failures==failures+1 && !gEnv.locked);
    CHECK(gPower.phase()==A830PowerRecovering && state().leases==1 && state().wakes==3);
    run(50);
    CHECK(gPower.phase()==A830PowerActive && gRecovery.stats().recoveries==1 && gDcvs.level()==9);
    close(A);
}

static void testIfpc()
{
    /* Without IFPC there is no GX collapse to hold off: no OOB request at all. */
    boot(wide());
    CHECK(hold(A,7,1000)==kIOReturnSuccess);
    run(1100);
    CHECK(gOps.count("oobSet")==0 && gOps.count("oobClear")==0 && !state().oobTakes);

    boot(wide(),[] {A830PowerConfig p;p.ifpc=true;return p;}());
    run(500);
    CHECK(gPower.ifpcActive() && gOps.oobDepth==0 && gOps.count("oobSet")==0);
    /* One reference for however many leases and renewals, taken in the first call. */
    CHECK(adreno830_compute_hold(A,7,2000)==kIOReturnSuccess && gOps.oobDepth==1 && state().oob==1);
    CHECK(hold(B,9,2000)==kIOReturnSuccess && hold(A,7,2000)==kIOReturnSuccess && gOps.oobDepth==1 && gOps.count("oobSet")==1);
    run(500);
    CHECK(gOps.oobDepth==1 && gOps.count("oobSet")==1);
    /* A scoped GX reader's reference is its own. */
    CHECK(gPower.accessBegin(true) && gOps.oobDepth==2);
    gPower.accessEnd(true);
    CHECK(gOps.oobDepth==1);
    /* Back with the last lease, in the call. */
    adreno830_compute_hold_release(A);
    CHECK(gOps.oobDepth==1);
    adreno830_compute_hold_release(B);
    CHECK(gOps.oobDepth==0 && gOps.count("oobClear")==2 && !state().oob && state().oobTakes==1);
    /* Back at the lease's end, on the service thread. */
    CHECK(hold(A,7,1000)==kIOReturnSuccess && gOps.oobDepth==1);
    run(999);
    CHECK(gOps.oobDepth==1);
    run(2);
    CHECK(gOps.oobDepth==0 && state().oobTakes==2 && !state().oob);
    /* The GMU refuses: the lease stands without it, and it is asked again by the next call, not by every tick. */
    gOps.fail["oobSet"]=kIOReturnTimeout;
    unsigned sets=gOps.count("oobSet");
    CHECK(hold(A,7,3000)==kIOReturnSuccess && gOps.oobDepth==0 && gDcvs.level()==7);
    run(1000);
    CHECK(gOps.count("oobSet")==sets+1 && state().oobFailures==1 && !state().oob && state().inForce==1);
    CHECK(hold(A,7,3000)==kIOReturnSuccess && gOps.oobDepth==1 && gOps.count("oobSet")==sets+2 && state().oob==1);
    /* A recovery forgets the reference without a register write (the GMU restart drops every reference); the lease has a new one
     * when the GPU is back. */
    sets=gOps.count("oobSet");
    const unsigned clears=gOps.count("oobClear");
    CHECK(gPower.beginRecovery()==kIOReturnSuccess && gOps.count("oobClear")==clears && !state().oob);
    run(100);
    CHECK(gOps.count("oobSet")==sets);
    gOps.oobDepth=0;                                   /* A830Gmu's count after its force-off and start */
    gPower.endRecovery(true,1,2);
    run(10);
    CHECK(gOps.oobDepth==1 && state().oob==1 && gOps.count("oobSet")==sets+1 && gDcvs.level()==7);
    /* A lost GPU: nothing to give back. */
    gPower.markLost();
    adreno830_compute_hold_release(A);
    CHECK(gOps.count("oobClear")==clears && !state().oob && !state().leases);

    /* A slumber's S3 waits for the GMU's idle level, which it cannot reach under a reference: the lease's goes back first. */
    boot(wide(),p1(true));
    CHECK(hold(A,7,5000)==kIOReturnSuccess && gOps.oobDepth==1);
    run(1000);
    CHECK(gPower.phase()==A830PowerActive && gOps.oobDepth==1);
    gOps.calls.clear();
    CHECK(gPower.enterSlumber(A830SlumberFull)==kIOReturnSuccess && gPower.phase()==A830PowerSlumber && gOps.oobDepth==0);
    CHECK(gOps.calls.size()>3 && gOps.calls[0]=="oobClear" && gOps.calls[1]=="oobSet" && !state().oob);
    /* The renewal wakes it and holds GX again; the bring-up's own reference is not the lease's. */
    CHECK(hold(A,7,5000)==kIOReturnSuccess && gPower.phase()==A830PowerActive && gOps.oobDepth==1 && state().oob==1);
    /* An entry that gives up (the GPU still busy) leaves the GPU up; the service thread takes the reference again. */
    gHw.at(A830PowerWinGpu,G(A8XX_RBBM_STATUS))=A8XX_RBBM_STATUS_BUSY_MASK;
    CHECK(gPower.enterSlumber(A830SlumberFull)==kIOReturnBusy && gPower.phase()==A830PowerActive && gOps.oobDepth==0);
    gHw.at(A830PowerWinGpu,G(A8XX_RBBM_STATUS))=0;
    run(1);
    CHECK(gOps.oobDepth==1 && state().oob==1);
    /* At the lease's end: the reference back, then the P1 slumber after its quiet time. */
    close(A);
    CHECK(gOps.oobDepth==0);
    run(120);
    CHECK(gPower.phase()==A830PowerSlumber && gOps.oobDepth==0);
}

/* The power state machine by itself, ticked at the deadlines it gives (no DCVS above it). */
static bool gRaceHold;
static void testPowerAlone()
{
    const auto start=[](const A830PowerConfig &config,const A830PowerEnv &env) {
        resetAll();
        CHECK(gPower.init(config,gIo,env,gPowerOps)==kIOReturnSuccess);
        gPower.start(2,2);
        if(config.ifpc) {
            gHw.at(A830PowerWinGmu,M(A8XX_GMUCX_RPMH_POWER_STATE))=A830_GMU_RPMH_POWER_STATE_IFPC;
            gHw.at(A830PowerWinGmu,M(A8XX_GMUCX_GFX_PWR_CLK_STATUS))=A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF;
        }
    };
    /* Its own deadline is the lease's end: the reference goes back there, not at the next idle look 250 ms on. */
    A830PowerConfig c;c.ifpc=true;
    start(c,gPowerEnv);
    CHECK(gPower.setComputeHold(0,7,1000)==kIOReturnBadArgument && gPower.setComputeHold(A,0,1000)==kIOReturnBadArgument);
    CHECK(gPower.setComputeHold(A,7,0)==kIOReturnBadArgument && gPower.setComputeHold(A,7,A830ComputeHoldMaxMs+1)==kIOReturnBadArgument);
    CHECK(!gPower.releaseComputeHold(A) && !gPower.releaseComputeHold(0) && gEnv.locks==0);   /* a close without a lease: no mutex */
    const uint64_t t0=gEnv.now;
    CHECK(gPower.setComputeHold(A,7,1130)==kIOReturnSuccess && gOps.oobDepth==1);
    uint64_t next=0;
    CHECK(gPower.computeHoldLevel(gEnv.now,&next)==7 && next>=t0+1130*Ms && next<t0+1131*Ms);
    uint64_t gone=0;
    for(unsigned i=0;i<100 && !gone;++i) {
        const uint64_t due=gPower.tick(gEnv.now);
        CHECK(due>gEnv.now);
        if(!gOps.oobDepth)gone=gEnv.now;
        else gEnv.now=due;
    }
    CHECK(gone>=t0+1130*Ms && gone<t0+1131*Ms && gPower.computeHoldLevel(gEnv.now,&next)==0 && !next);
    CHECK(gPower.releaseComputeHold(A) && !gPower.releaseComputeHold(A));   /* its slot, until given back or taken over */

    /* A lease taken while the service thread is on its way into the slumber (the caller has the mutex first): no entry. */
    A830PowerEnv race=gPowerEnv;
    race.lock=[](void *context) {
        if(gRaceHold) {
            gRaceHold=false;
            CHECK(gPower.setComputeHold(A,7,1000)==kIOReturnSuccess);
        }
        envLock(context);
    };
    c=A830PowerConfig{};c.slumber=A830SlumberFull;c.idleMs=100;
    start(c,race);
    gPower.tick(gEnv.now);
    gEnv.now+=100*Ms;
    gRaceHold=true;
    gPower.tick(gEnv.now);
    CHECK(!gRaceHold && gPower.phase()==A830PowerActive && gPower.stats().entries==0 && gOps.calls.empty() && !gEnv.locked);
    gEnv.now+=999*Ms;
    gPower.tick(gEnv.now);
    CHECK(gPower.phase()==A830PowerActive);
    gEnv.now+=1*Ms;
    gPower.tick(gEnv.now);                     /* the lease over: the quiet time from here */
    gEnv.now+=99*Ms;
    gPower.tick(gEnv.now);
    CHECK(gPower.phase()==A830PowerActive);
    gEnv.now+=2*Ms;
    gPower.tick(gEnv.now);
    CHECK(gPower.phase()==A830PowerSlumber && gPower.stats().entries==1);
}

#ifdef ADRENO830_MACOS
static const std::vector<std::string> kFullEntry={"oobSet","irq:01:off","oobClear","hfi:33:00000000:00000000","rsccSleep",
                                                  "irq:27:off","cxPowerOff"};

static void testSuspend()
{
    A830PowerState::SuspendInfo info{};
    /* P0, no IFPC: a lease is no holder and no work in flight; the suspend goes down at once with its usual sequence. */
    boot(wide());
    run(500);
    CHECK(hold(A,9,10000)==kIOReturnSuccess && gDcvs.level()==9);
    gOps.calls.clear();
    CHECK(gPower.suspend(500000,&info)==kIOReturnSuccess && info.waitedUs<1000 && !info.alreadyAsleep && gOps.calls==kFullEntry);
    CHECK(gPower.phase()==A830PowerSlumber && gPower.suspended() && !gEnv.locked);
    /* Shut: the lease is kept but not in force; its renewal wakes nothing and takes nothing. */
    A830ComputeHoldState s=state();
    CHECK(s.leases==1 && s.level==9 && !s.inForce && !s.oob && gPower.computeHoldLevel(gEnv.now)==0);
    gOps.calls.clear();
    CHECK(adreno830_compute_hold(A,9,10000)==kIOReturnSuccess && adreno830_compute_hold(B,11,10000)==kIOReturnSuccess);
    run(3000);
    CHECK(gOps.calls.empty() && gPower.phase()==A830PowerSlumber && state().leases==2 && !state().wakes);
    /* The resume: up, and the rest of the leases applies again. */
    CHECK(gPower.resume(true,nullptr)==kIOReturnSuccess && gPower.phase()==A830PowerActive && !gPower.suspended());
    run(1);
    CHECK(state().inForce==1 && gDcvs.level()==11);
    run(6990);
    CHECK(gDcvs.level()==11 && gPower.stats().entries==1);
    run(20);
    CHECK(gDcvs.level()==1 && !state().leases);

    /* With IFPC and P1: the lease's OOB_GPU reference goes back before the entry's own S2, for each of many cycles. */
    boot(wide(),p1(true));
    for(unsigned i=0;i<20;++i) {
        CHECK(hold(A,9,10000)==kIOReturnSuccess && gOps.oobDepth==1 && gPower.phase()==A830PowerActive);
        run(300);
        gOps.calls.clear();
        CHECK(gPower.suspend(500000,&info)==kIOReturnSuccess && info.waitedUs<1000 && gOps.oobDepth==0 && !state().oob);
        CHECK(gOps.calls[0]=="oobClear" && gOps.calls[1]=="oobSet" && gPower.phase()==A830PowerSlumber);
        run(500);
        CHECK(gOps.oobDepth==0 && gPower.phase()==A830PowerSlumber);
        /* The resume makes no GMU request of its own: it wakes the service thread, which takes the reference again for a lease
         * that outlived the sleep. */
        const unsigned wakes=gEnv.wakes;
        gOps.calls.clear();
        CHECK(gPower.resume(true,nullptr)==kIOReturnSuccess && gOps.count("oobSet")==0 && gEnv.wakes>wakes && !gEnv.locked);
        gDcvs.serviceTick(gEnv.now);
        CHECK(gOps.oobDepth==1 && state().oob==1 && gDcvs.level()==9);
    }
    CHECK(gPower.stats().entries==20 && gPower.stats().wakes==20 && gPower.stats().failures==0 && gPower.stats().aborts==0);
    /* A lease that ended while the system slept is not restored. */
    CHECK(hold(A,9,1000)==kIOReturnSuccess);
    CHECK(gPower.suspend(500000,&info)==kIOReturnSuccess);
    gEnv.now+=1500*Ms;
    CHECK(gPower.resume(true,nullptr)==kIOReturnSuccess && !state().leases);
    run(1);
    CHECK(gDcvs.level()==1 && gOps.oobDepth==0 && !state().oob);
    /* Left asleep by the resume: the lease applies with the next wake, here its own renewal's. */
    CHECK(hold(A,9,10000)==kIOReturnSuccess);
    CHECK(gPower.suspend(500000,&info)==kIOReturnSuccess);
    CHECK(gPower.resume(false,nullptr)==kIOReturnSuccess && gPower.phase()==A830PowerSlumber && gOps.oobDepth==0);
    run(300);
    CHECK(gPower.phase()==A830PowerSlumber && state().leases==1);
    CHECK(hold(A,9,10000)==kIOReturnSuccess && gPower.phase()==A830PowerActive && gOps.oobDepth==1 && gDcvs.level()==9);
    /* What refused a suspend before still does (a holder), and the lease is as it was when the gate reopens. */
    CHECK(gPower.acquire()==kIOReturnSuccess);
    CHECK(gPower.suspend(200000,&info)==kIOReturnBusy && !gPower.suspended() && gOps.oobDepth==1 && state().oob==1);
    gPower.release();
    run(1);
    CHECK(gOps.oobDepth==1 && state().inForce==1 && gDcvs.level()==9);
    CHECK(gPower.suspend(200000,&info)==kIOReturnSuccess && gOps.oobDepth==0);
    CHECK(gPower.resume(true,nullptr)==kIOReturnSuccess);
    close(A);
    CHECK(gOps.oobDepth==0);

    /* The board's sleep marker without the gate (piano-gpu-suspend off: the GPU is left as it is): the reference goes back at the
     * marker, or GX would stay up for the whole sleep; nothing takes it while the marker is set; back after the wake. */
    boot(wide(),[] {A830PowerConfig p;p.ifpc=true;return p;}());
    CHECK(hold(A,9,10000)==kIOReturnSuccess && gOps.oobDepth==1);
    gPower.systemSleep();
    CHECK(gOps.oobDepth==0 && !state().oob && !state().inForce && state().leases==1 && !gEnv.locked);
    CHECK(adreno830_compute_hold(A,9,10000)==kIOReturnSuccess && gOps.oobDepth==0);
    run(2000);
    CHECK(gOps.oobDepth==0 && gDcvs.level()==1);
    const unsigned wakes=gEnv.wakes;
    gPower.systemWake();
    CHECK(gEnv.wakes==wakes+1);
    gDcvs.serviceTick(gEnv.now);
    CHECK(gOps.oobDepth==1 && state().inForce==1 && gDcvs.level()==9);
    close(A);
    gPower.systemSleep();
    gPower.systemWake();
    CHECK(gEnv.wakes==wakes+2 && gOps.oobDepth==0);   /* the close's wake; none from a wake without a lease */
}

struct IdleCall {uint64_t now;bool quiet;};
static std::vector<IdleCall> gIdleCalls;
static uint64_t opIdleTick(void *,uint64_t now,bool quiet,uint64_t) {gIdleCalls.push_back({now,quiet});return 0;}

static void testIdleVotes()
{
    /* The host's idle votes (A830Idle.h) are taken down for a quiet GPU: not while a lease applies. */
    A830DcvsOps ops=gDcvsOps;
    ops.idleTick=opIdleTick;
    boot(wide(),{},ops);
    gIdleCalls.clear();
    run(500);
    CHECK(!gIdleCalls.empty());
    for(const IdleCall &call:gIdleCalls)CHECK(call.quiet);
    gIdleCalls.clear();
    const uint64_t t0=gEnv.now;
    CHECK(hold(A,7,2000)==kIOReturnSuccess);
    run(3000);
    bool before=false,after=false;
    for(const IdleCall &call:gIdleCalls) {
        if(call.now<t0+2000*Ms) {CHECK(!call.quiet);before=true;}
        if(call.now>=t0+2001*Ms) {CHECK(call.quiet);after=true;}
    }
    CHECK(before && after);

    /* The active-idle vote (the lowest level below the demand floor after the idle time): not under a lease, and a lease taken
     * after it restores the clock at the next tick. */
    adreno830_profile_value=A830ProfileAnnibale;
    A830DcvsConfig c;
    c.minMhz=222;c.maxLevel=7;c.qualification607=true;c.qualificationR3b=true;c.activeIdleMin=true;
    ops=gDcvsOps;
    ops.qualificationThermal=[](void *) -> uint64_t {return (1ull<<40)|7;};
    boot(c,{},ops);
    gPower.setQualificationCeiling(7,6);
    gPower.setQualificationLease(gEnv.now+60000*Ms);
    run(200);
    CHECK(gDcvs.level()==1 && gDcvs.floorLevel()==2 && gPower.votedLevel()==1);
    CHECK(hold(A,5,3000)==kIOReturnSuccess && gDcvs.level()==5 && gPower.votedLevel()==5);
    for(unsigned i=0;i<290;++i) {
        run(10);
        CHECK(gDcvs.level()==5);
    }
    run(101);
    CHECK(gDcvs.level()==2 && !state().leases);                             /* the lease over: the demand floor */
    run(40);
    CHECK(gDcvs.level()==2);
    run(40);
    CHECK(gDcvs.level()==1 && gPower.votedLevel()==1);                      /* and the idle time, counted from its end */
    CHECK(hold(A,2,1000)==kIOReturnSuccess && gDcvs.level()==2);            /* the demand floor itself, held */
    run(900);
    CHECK(gDcvs.level()==2);
    close(A);
    run(200);
    CHECK(gDcvs.level()==1);
    adreno830_profile_value=A830ProfileDesign;
}
#endif

int main()
{
    resetAll();
    adreno830_profile_value=A830ProfileDesign;
    /* Before the DCVS runs: not ready, and the line says so. */
    A830ComputeHoldState s;
    std::memset(&s,0xff,sizeof s);
    CHECK(adreno830_compute_hold(A,7,1000)==kIOReturnNotReady && adreno830_compute_hold_state(&s)==-1 && !s.leases && !s.sets);
    adreno830_compute_hold_release(A);
    testTable();
    testFloor();
    testCeilings();
    testSlumber();
    testIfpc();
    testPowerAlone();
#ifdef ADRENO830_MACOS
    testSuspend();
    testIdleVotes();
    std::printf("PASS: GPU compute hold (W-396): the lease table, the arguments, the floor of several connections under the knob, "
                "guard, external and thermal ceilings, a close and a zero at once, 10 s and back, no P1 slumber and no active-idle "
                "or host idle vote under a lease, the wake by the call, one OOB_GPU reference with IFPC given back before a "
                "slumber's S2 and forgotten by a recovery; suspend() and resume() during a lease never Busy for it, the rest of "
                "the lease after the resume, the sleep marker without the gate (%u checks)\n",gChecks);
#else
    std::printf("PASS: GPU compute hold (W-396): the lease table, the arguments, the floor of several connections under the knob, "
                "guard and thermal ceilings, a close and a zero at once, 10 s and back, no P1 slumber under a lease, the wake by "
                "the call, one OOB_GPU reference with IFPC given back before a slumber's S2 and forgotten by a recovery "
                "(%u checks)\n",gChecks);
#endif
    return 0;
}
