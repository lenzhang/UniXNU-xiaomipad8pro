// SPDX-License-Identifier: BSD-2-Clause-Patent
/* host-test: A830Dcvs.cpp A830PowerState.cpp A830Recovery.cpp platform/sm8750/Sm8750Tsens.c
 * The clock the DCVS picks for a desk that draws frames for a 120 Hz panel (GpuDesk.h), on Piano's fused bin 2 and in its profile:
 * the frames shown, the clock over time, idle and resume, votes the GMU refuses, the boosts and the ceilings. Cases of
 * yzddmr6/onepluspad-2pro-macos drivers/soc/gpu/tests/opp-policy.cpp (NOTICE.md); Piano's own are the bin 2 table, the display's reports
 * (what they cost, the ones that say nothing, other refresh rates), video rates, compute beside the desk and the ceilings. */
#include "GpuDesk.h"
#ifndef ADRENO830_MACOS   /* the ceilings are the macOS build's (adreno830_dcvs_set_ceiling), the only one that ships */
int main() {resetAll();std::puts("PASS: nothing to run without ADRENO830_MACOS");}
#else
#include "A830Profile.h"
#include "../../board/PianoGpuInputs.h"

static constexpr Adreno830Level kBin2[]=PIANO_GPU_BIN2_LEVELS;
static constexpr uint32_t kBin2Ddr[]=PIANO_GPU_DDR_KBPS;
static constexpr A830DcvsTable kPiano={kBin2,PIANO_GPU_BIN2_COUNT,kBin2Ddr,PIANO_GPU_DDR_KBPS_COUNT};
static constexpr uint64_t Ms=1000000;
static uint32_t gTemperature=450;
static uint32_t tsens(void *,uint32_t) {return gTemperature|(1u<<21);}
static const Sm8750TsensIo kSensors={nullptr,tsens};

struct GovernedDesk {
    A830PowerState power;A830Recovery recovery;A830Dcvs dcvs;
    Desk desk{dcvs};
    explicit GovernedDesk(const A830PowerConfig &pc=A830PowerConfig{},A830DcvsConfig c=A830DcvsConfig{},const A830DcvsOps &ops=gDcvsOps)
    {
        resetAll();
        gOps.seqnosAhead=70000;
        gTemperature=450;
        c.acd=true;c.maxGiven=true;c.maxMhz=1100;
        if(!c.initialLevel)c.initialLevel=1;
        CHECK(power.init(pc,gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
        CHECK(recovery.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,gRecoveryOps,&power)==kIOReturnSuccess);
        power.start(c.initialLevel,c.initialBus);
        CHECK(dcvs.init(c,kPiano,gIo,gPowerEnv,ops,&power,&recovery,&kSensors)==kIOReturnSuccess);
        CHECK(dcvs.start()==kIOReturnSuccess);
    }
    Desk &settled(const Desk::Load &load) {desk.run(&load,1000);desk.count();desk.run(&load,5000);return desk;}
    uint32_t khz() const {return dcvs.khz(dcvs.level());}
    /* 16 ms of a GPU that never idles, without a display. */
    void saturate(unsigned windows=1)
    {
        for(;windows;--windows) {
            gEnv.now+=16*Ms;
            gHw.busyTicks+=uint64_t(A830_XO_HZ)*16/1000;
            dcvs.noteSubmit();++gOps.lastSubmitted;gOps.retired=gOps.lastSubmitted;
            dcvs.serviceTick(gEnv.now);
        }
    }
};

static void testDisplayedFrames()
{
    {   // A light repaint every refresh, begun late in it: still being drawn shortly before each refresh, and in time at a low clock.
        GovernedDesk g;
        const Desk &d=g.settled({.kcycles=700,.startMs=4.5,.ahead=1});
        CHECK(d.fps()>119 && d.mhz()<350);
    }
    {   // 330 MHz of work.
        GovernedDesk g;
        const Desk &d=g.settled({.kcycles=2750,.startMs=4.5});
        CHECK(d.fps()>119 && d.mhz()<530 && d.high()==0);
    }
    {   // Frames of 9.5 ms at 443 MHz: 60 Hz would keep the GPU 57 % busy; it goes up until they make every refresh.
        GovernedDesk g;
        const Desk &d=g.settled({.kcycles=4200,.ahead=1});
        CHECK(d.fps()>119 && d.high()==0);
    }
    {   // Frames no clock makes faster: the clock is not raised for them but for a try a second.
        GovernedDesk g;
        const Desk &d=g.settled({.kcycles=1500,.fixedMs=7.5,.ahead=1});
        CHECK(d.fps()<61 && d.high()<0.2);
    }
    {   // Frames the top clock does not make in time: what 60 Hz needs is enough.
        GovernedDesk g;
        const Desk &d=g.settled({.kcycles=9500,.ahead=1});
        CHECK(d.fps()>59 && d.fps()<61 && d.mhz()<840);
    }
    {   // A video on the 120 Hz panel, drawn late in the refresh: no clock shows more of it.
        for(const double start:{0.5,2.5,4.5,6.5}) {
            GovernedDesk g;
            const Desk &d=g.settled({.kcycles=3700,.startMs=start,.everyRefresh=2,.ahead=2});
            CHECK(d.fps()>59 && d.fps()<61 && d.mhz()<620 && d.high()==0);
        }
    }
    {   // A video with a frame of the interface between two of its own, about three times a second.
        GovernedDesk g;
        const Desk::Load video={.kcycles=4100,.startMs=2.5,.everyRefresh=2},both={.kcycles=4100,.startMs=2.5};
        const auto seconds=[&](unsigned n) {for(n*=3;n;--n)g.desk.run(&video,325),g.desk.run(&both,g.desk.period/1e6);};
        seconds(1);
        g.desk.count();
        seconds(5);
        CHECK(g.desk.fps()>59 && g.desk.mhz()<700 && g.desk.high()<0.15);
    }
    {   // From a video to an animation: every refresh again at once.
        GovernedDesk g;
        const Desk::Load video={.kcycles=3700,.startMs=4.5,.everyRefresh=2},drag={.kcycles=2700};
        g.settled(video);
        g.desk.count();
        g.desk.run(&drag,250);
        CHECK(g.desk.fps()>112);
    }
    {   // Begun too late for the next refresh, they still make the one after it.
        GovernedDesk g;
        const Desk &d=g.settled({.kcycles=4200,.startMs=4.5,.ahead=1});
        CHECK(d.fps()>59 && d.high()==0);
    }
    {   // An animation begun on a quiet desktop, one frame at a time: a frame that misses its refresh does not make it a video.
        GovernedDesk g;
        const Desk &d=g.settled({.kcycles=2700,.startMs=4.5,.ahead=1});
        CHECK(d.fps()>119);
    }
    {   // One heavy frame among light ones: forgotten after some windows, and the light ones never double on it.
        GovernedDesk g;
        const Desk::Load light={.kcycles=700},heavy={.kcycles=6000};
        g.settled(light);
        const uint8_t before=g.dcvs.level();
        g.desk.run(&heavy,8);
        uint8_t most=0;
        for(unsigned i=0;i<15;++i) {g.desk.run(&light,10);if(g.dcvs.level()>most)most=g.dcvs.level();}
        CHECK(most>before && g.dcvs.level()==before);
    }
}

static void testWaitedWork()
{
    // A third of a millisecond at the top clock, waited for by a CPU that then needs one for the next piece; nothing was shown yet, or a caret.
    const Desk::Load caret={.kcycles=300,.everyRefresh=60};
    for(const bool shown:{false,true}) {
        GovernedDesk g;
        if(shown)g.settled(caret);
        g.desk.waited(330,1,500);
        g.desk.count();
        const double rate=g.desk.waited(330,1,3000);
        CHECK(rate>550 && g.desk.mhz()<600);
    }
    // The same share of the time with frames of a display whose deadlines the clock does not follow, 15 a second.
    A830Governor governor;
    uint64_t now=1000000000;
    const auto windows=[&](bool shown) {
        for(unsigned i=0;i<24;++i,now+=16666667) {if(shown && i%4==0)governor.shown(now);governor.window(now,400000,450);}
        return governor.khz();
    };
    CHECK(windows(true)==240000);
    CHECK(windows(false)==400000);
    CHECK(windows(true)==240000);
}

static void testIdleAndResume()
{
    GovernedDesk g;
    const Desk::Load video={.kcycles=5000,.everyRefresh=2};
    g.settled(video);
    const uint32_t running=g.khz();
    CHECK(running>=443000);
    g.desk.run(nullptr,130);
    CHECK(g.dcvs.isIdle() && g.dcvs.level()==1);
    // Only the status rows look at an idle GPU; the first submission does, and starts at max(what the load needed before, ResumeKhz)
    // rather than doubling (which pinned short wakes to 1100 MHz).
    const uint32_t votes=g.dcvs.stats().votes,windows=g.dcvs.stats().windows;
    g.desk.run(nullptr,3000);
    CHECK(g.dcvs.stats().votes==votes && g.dcvs.stats().windows<=windows+3);
    g.desk.run(&video,17);
    CHECK(!g.dcvs.isIdle() && g.khz()>=running && g.khz()>=A830Governor::ResumeKhz &&
          (running<A830Governor::ResumeKhz || g.khz()==running));
    g.desk.run(&video,600);
    CHECK(g.khz()==running);
    // A light one does not inherit it: the resume is from what was asked last, for the one window that measures it.
    const Desk::Load caret={.kcycles=300,.everyRefresh=60};
    g.desk.run(&caret,2000);
    g.desk.count();
    g.desk.run(&caret,2000);
    CHECK(g.desk.mhz()<200);
    // The first frame of an animation is a whole desktop's: 4 million cycles make its refresh.
    g.desk.run(nullptr,200);
    CHECK(g.dcvs.isIdle());
    g.desk.run(&video,5);
    CHECK(g.khz()>=700000);
}

/* The lowest fixed level that shows as many frames of the load as the top one: what no governor can go under without losing any. */
static uint32_t lowestKhz(const Desk::Load &load,uint64_t period=8333333)
{
    double most=0;
    for(uint8_t level=PIANO_GPU_BIN2_COUNT;level;--level) {
        A830DcvsConfig c;
        c.governor=false;c.fixedLevel=level;
        GovernedDesk g(A830PowerConfig{},c);
        g.desk.period=period;
        const double fps=g.settled(load).fps();
        if(level==PIANO_GPU_BIN2_COUNT)most=fps;
        else if(fps<most-0.5)return g.dcvs.khz(uint8_t(level+1));
    }
    return kBin2[0].khz;
}

/* A drag from rest: its first frame makes its refresh, and so do all that follow. Two million cycles are an app's window over the desktop,
 * four the whole desktop (A830Governor::ResumeKhz). */
static void testFirstDrag()
{
    for(const double kcycles:{2000.,2700.,4000.}) {
        GovernedDesk g;
        g.desk.run(nullptr,1500);
        CHECK(g.dcvs.isIdle() && g.dcvs.level()==1);
        g.desk.count();
        const Desk::Load drag={.kcycles=kcycles,.ahead=1};
        g.desk.run(&drag,500);
        CHECK(g.desk.firstShown<g.desk.period && g.desk.late==0 && g.desk.frames>=59);
    }
}

/* A window opens or closes: from a pause a light frame or two, then the window, its shadow and the keyboard's blur, each frame at a time and
 * for as long as they come. They have the resume clock until the history knows them. */
static void testWindowOpens()
{
    struct Onset {double light;unsigned lights,quiet;double kcycles;};   // refreshes
    for(const Onset &o:{Onset{2450,1,0,2450},          // 3.5 ms at 700 MHz each: 11 ms at 222 MHz
                        Onset{700,2,0,3200},           // the first two are light
                        Onset{500,1,1,2450},           // the second comes two refreshes after the first
                        Onset{500,1,1,3700},
                        Onset{500,1,4,3200}}) {        // and after 33 ms: the clock was down between
        GovernedDesk g(A830PowerConfig{},[] {A830DcvsConfig c;c.minMhz=222;return c;}());
        g.desk.run(nullptr,1500);
        CHECK(g.dcvs.isIdle() && g.khz()==222000);
        // One in flight: a frame that misses its refresh is one the panel does not get.
        const Desk::Load first={.kcycles=o.light,.ahead=1},animation={.kcycles=o.kcycles,.ahead=1};
        const double frame=g.desk.period/1e6;
        g.desk.count();
        g.desk.run(&first,o.lights*frame);
        g.desk.run(nullptr,o.quiet*frame);
        uint32_t lowest=~0u;
        const unsigned before=g.desk.frames;
        for(unsigned i=0;i<24;++i) {g.desk.run(&animation,frame);if(i<10 && g.khz()<lowest)lowest=g.khz();}
        CHECK(lowest>=A830Governor::ResumeKhz);
        CHECK(g.desk.late==0 && g.desk.frames-before>=23);
        // The clock is the load's own again, not the resume's, 128 ms after the pause.
        CHECK(g.khz()<A830Governor::ResumeKhz);
        // And with the last frame it goes: idle as soon as ever.
        g.desk.run(nullptr,100);
        CHECK(g.dcvs.isIdle() && g.khz()==222000);
    }
    // What draws once and is done has it for one window, as an idle desktop's caret always had.
    {
        GovernedDesk g;
        g.desk.run(nullptr,1500);
        const Desk::Load caret={.kcycles=300,.everyRefresh=60};
        g.desk.run(&caret,4000);
        g.desk.count();
        g.desk.run(&caret,4000);
        CHECK(g.desk.mhz()<185 && g.desk.voted()<=16);
    }
    // A ceiling holds against it, also one that comes in the middle.
    for(const bool late:{false,true}) {
        GovernedDesk g;
        g.desk.run(nullptr,1500);
        const Desk::Load animation={.kcycles=2450,.ahead=1};
        if(!late)adreno830_dcvs_set_ceiling(342000);
        g.desk.run(&animation,40);
        if(late) {CHECK(g.khz()>=A830Governor::ResumeKhz);adreno830_dcvs_set_ceiling(342000);g.dcvs.serviceTick(gEnv.now);}
        CHECK(g.khz()==342000);
        g.desk.run(&animation,40);
        CHECK(g.khz()==342000);
        adreno830_dcvs_set_ceiling(0);
    }
    // The rule alone: eight windows, less those after one without work, up to the next submission.
    const auto held=[](std::initializer_list<int> worked) {
        A830Governor governor;
        uint64_t now=1000000000;
        governor.pause();
        unsigned n=0;
        for(const int w:worked) {
            if(w && governor.waits())governor.resume();
            if(governor.khz()==A830Governor::ResumeKhz)++n;
            governor.window(now+=16*Ms,160000,100,w!=0);
        }
        CHECK(!governor.waits() || worked.size()<A830Governor::ResumeWindows);
        return n;
    };
    CHECK(held({1,1,1,1,1,1,1,1,1,1,1,1})==8);
    CHECK(held({1,0,0,0,0,0,0,0,0,0})==2 && held({0,0,0,0,0,0,0,0,1,1})==1);
    CHECK(held({0,1,0,1,0,1,0,1,0,1})==8);
    CHECK(held({1,1,0,0,1,1,1,1,1,1})==7);
}

/* A still desktop that redraws something once a second in one go (a reading in the menu bar: an app's drawing, the blur, the composition):
 * the clock the work asked for, 832 MHz and more, goes with the first window that has none and not with the pause 64 ms on. */
static void testOnceASecond()
{
    for(const double kcycles:{2000.,3000.,4000.,6000.}) {
        GovernedDesk g(A830PowerConfig{},[] {A830DcvsConfig c;c.minMhz=342;return c;}());
        g.desk.run(nullptr,1500);
        double up=0,longest=0;
        const Desk::Load shown={.kcycles=kcycles,.startMs=0,.ahead=1};
        for(unsigned i=0;i<20;++i) {
            for(unsigned j=0;j<2;++j)g.desk.submit(kcycles,0);
            g.desk.run(&shown,8);
            double at=8,last=0;
            for(;at<900;at+=0.5) {
                g.desk.run(nullptr,0.5);
                if(!g.desk.gpu.empty())last=at;
                if(g.khz()>342000)up=at;
            }
            if(up-last>longest)longest=up-last;
        }
        CHECK(longest<33);                     // two windows after the last work at most, 64 ms and a window before
        CHECK(g.dcvs.isIdle() && g.khz()==342000);
    }
    // One long job: no submission in the windows it takes, and the clock stays for it.
    {
        GovernedDesk g(A830PowerConfig{},[] {A830DcvsConfig c;c.minMhz=342;return c;}());
        g.desk.run(nullptr,1500);
        g.desk.submit(60000,0);
        g.desk.run(nullptr,24);
        for(unsigned i=0;i<20 && !g.desk.gpu.empty();++i) {CHECK(g.khz()>=A830Governor::ResumeKhz);g.desk.run(nullptr,1);}
    }
    // The rule alone: given up only in the windows after a pause, whole, and back with the next submission.
    A830Governor governor;
    uint64_t now=1000000000;
    governor.pause();
    governor.window(now+=16*Ms,734000,950,true);
    CHECK(governor.khz()==1468000);
    governor.window(now+=16*Ms,1100000,300,false,false);   // still at it
    CHECK(governor.khz()==1468000 && governor.waits());
    governor.window(now+=16*Ms,1100000,0,false,true);
    CHECK(governor.khz()==0 && governor.waits());
    governor.resume();
    CHECK(governor.khz()==1468000);
    for(unsigned i=0;i<A830Governor::ResumeWindows;++i)governor.window(now+=16*Ms,1100000,400,true,true);
    const uint32_t load=governor.khz();
    governor.window(now+=16*Ms,1100000,0,false,true);      // a video's gap: not in the windows after a pause
    CHECK(load>0 && governor.khz()==load && !governor.waits());
}

/* Films and videos on the 120 Hz panel: every frame at its time, and no clock for hurrying it. */
static void testVideo()
{
    for(const unsigned every:{5u,4u,2u}) for(const double start:{0.5,4.5,6.5}) {   // 24, 30 and 60 frames a second
        GovernedDesk g;
        const Desk::Load video={.kcycles=1800,.startMs=start,.everyRefresh=every};
        const Desk &d=g.settled(video);
        CHECK(std::abs(d.fps()-120./every)<0.5 && d.mhz()<400 && d.high()==0);
    }
}

/* The panel goes to another rate under a repaint every refresh. The due times and the period change together. */
static void testRefreshChange()
{
    const Desk::Load repaint={.kcycles=4200,.ahead=1};
    GovernedDesk g;
    g.settled(repaint);
    const double fast=g.desk.mhz();
    const auto to=[&](uint32_t hz) {gOps.panelHz=hz;g.desk.period=1000000000/hz;g.desk.run(&repaint,500);g.desk.count();g.desk.run(&repaint,2000);};
    to(60);
    CHECK(g.desk.fps()>59 && g.desk.late==0 && g.desk.mhz()<fast*0.7);
    to(120);
    CHECK(g.desk.fps()>119 && g.desk.late==0);
}

/* Another client's jobs keep the GPU busy: the top clock and the frames between them, with no more votes than it takes to get there. */
static void testCompute()
{
    GovernedDesk g;
    const Desk::Load both={.kcycles=700,.compute=2000},alone={.kcycles=0,.everyRefresh=0,.compute=6000};
    g.desk.run(&alone,1000);
    CHECK(g.khz()==1100000);
    g.desk.count();
    g.desk.run(&alone,5000);
    CHECK(g.desk.voted()==0 && g.desk.high()==1);
    g.desk.count();
    g.desk.run(&both,5000);
    CHECK(g.desk.fps()>115 && g.desk.voted()<=2);
    adreno830_dcvs_set_ceiling(525000);       // hot: the frames ask for what the ceiling can do
    g.desk.run(&both,100);
    CHECK(g.khz()==525000);
    adreno830_dcvs_set_ceiling(0);
}

/* A hot GPU cannot make a refresh a cool one makes: the clock settles for the next one the ceiling can make. */
static void testUnattainable()
{
    const Desk::Load heavy={.kcycles=5000,.ahead=1};
    GovernedDesk g;
    CHECK(g.settled(heavy).fps()>119 && g.desk.mhz()<970);
    adreno830_dcvs_set_ceiling(525000);
    const Desk &d=g.settled(heavy);
    CHECK(d.fps()>59 && d.fps()<61 && d.mhz()<=443);
    adreno830_dcvs_set_ceiling(0);
    g.desk.run(&heavy,300);
    g.desk.count();
    g.desk.run(&heavy,2000);
    CHECK(g.desk.fps()>119);
}

/* The clock over the lowest one that shows the same frames. A window's work counts at 75 % busy and a frame with 10 %, then the table rounds up. */
static void testAgainstLowest()
{
    for(const double kcycles:{700.,1500.,2750.,3700.,4200.,5000.}) {
        const Desk::Load repaint={.kcycles=kcycles,.ahead=1};
        const uint32_t least=lowestKhz(repaint);
        GovernedDesk g;
        const Desk &d=g.settled(repaint);
        uint8_t step=1;
        while(g.dcvs.khz(step)<least/3*4)++step;
        CHECK(d.fps()>119 && d.late==0 && d.mhz()*1000<=g.dcvs.khz(step));
    }
}

/* A submission between the look that finds the GPU idle and the mark of it. */
static void testIdleRace()
{
    GovernedDesk g;
    g.dcvs.noteSubmit();
    g.desk.run(nullptr,60);
    gHw.readHook=[&](uint8_t window,uint32_t offset,uint32_t *) {
        if(window==A830PowerWinGmu && offset==M(A8XX_GMUCX_POWER_COUNTER_XOCLK_H_0) && gEnv.wakes==0) {
            const uint64_t now=gEnv.now;
            gEnv.now-=65*Ms;g.dcvs.noteSubmit();gEnv.now=now;   // its time is not stored yet
            gHw.readHook=nullptr;
        }
        return false;
    };
    gEnv.now+=20*Ms;
    CHECK(g.dcvs.serviceTick(gEnv.now)<=gEnv.now+Ms && g.dcvs.isIdle());
    gEnv.now+=Ms;
    g.dcvs.serviceTick(gEnv.now);
    CHECK(!g.dcvs.isIdle());
}

/* The whole fused table under a load that never idles, at the bus of each level; every ceiling holds against it. */
static void testTableAndCeilings()
{
    GovernedDesk g;
    g.saturate(20);
    CHECK(g.dcvs.level()==PIANO_GPU_BIN2_COUNT && g.khz()==1100000 && g.dcvs.bus()==kBin2[PIANO_GPU_BIN2_COUNT-1].bus);
    adreno830_dcvs_set_ceiling(342000);   // Low Power
    g.dcvs.serviceTick(gEnv.now);
    CHECK(g.khz()==342000 && g.dcvs.bus()==kBin2[2].bus);
    const Desk::Load drag={.kcycles=4200,.ahead=1};
    g.desk.run(&drag,1000);
    CHECK(g.khz()==342000 && g.dcvs.stats().frames>0);
    g.dcvs.requestBoost(1100000,300);
    g.dcvs.serviceTick(gEnv.now);
    CHECK(g.khz()==342000);
    g.desk.run(nullptr,200);
    g.desk.run(&drag,20);                 // and the resume
    CHECK(g.khz()==342000);
    adreno830_dcvs_set_ceiling(0);
    g.desk.run(&drag,1000);
    CHECK(g.khz()>342000 && g.khz()<=734000);
}

/* A vote the GMU refuses keeps the level and goes again with the next window's decision; a vote with no answer is a GMU failure for the
 * recovery. Of the design profile: the annibale one ends its changes for a while (test_a830dcvs, testAnnibale). */
static void testVoteFailures()
{
    adreno830_profile_value=A830ProfileDesign;
    GovernedDesk g;
    g.saturate();
    const uint8_t before=g.dcvs.level();
    gOps.fail["perfVote"]=kIOReturnIOError;
    g.saturate();
    CHECK(g.dcvs.stats().voteFailures==1 && g.dcvs.level()==before && !g.recovery.pending());
    const unsigned votes=gOps.count("perfVote");
    g.dcvs.serviceTick(gEnv.now);   /* the same decision: not sent again */
    CHECK(gOps.count("perfVote")==votes);
    g.saturate(20);
    CHECK(g.dcvs.level()==14 && g.dcvs.stats().voteFailures==1);
    g.dcvs.setAcd(false);g.saturate();
    gOps.fail["perfVote"]=A830ReturnNotResponding;
    g.dcvs.setAcd(true);g.saturate();
    CHECK(g.dcvs.stats().voteTimeouts==1 && g.recovery.pending());
    adreno830_profile_value=A830ProfileAnnibale;
}

static void testTouch()
{
    A830PowerConfig pc;
    pc.slumber=A830SlumberFull;pc.idleMs=500;pc.touchPrewake=true;
    GovernedDesk g(pc);
    g.dcvs.serviceTick(gEnv.now);
    CHECK(g.dcvs.level()==1 && g.power.phase()==A830PowerActive);
    // Up at once, and down 300 ms after the last touch.
    pagani_input_touch_events=pagani_input_touch_events+1;
    const uint64_t begin=gEnv.now;
    g.dcvs.serviceTick(gEnv.now);
    CHECK(g.khz()==525000);
    gEnv.now=begin+299*Ms;
    CHECK(g.dcvs.serviceTick(gEnv.now)==begin+300*Ms && g.khz()==525000);
    gEnv.now=begin+300*Ms;
    g.dcvs.serviceTick(gEnv.now);
    CHECK(g.dcvs.level()==1);
    // Asleep: a touch wakes the GPU at that level before any submission, under every ceiling.
    for(unsigned i=0;i<2;++i) {gEnv.now+=600*Ms;g.dcvs.serviceTick(gEnv.now);}
    CHECK(g.power.phase()==A830PowerSlumber);
    pagani_input_touch_events=pagani_input_touch_events+1;
    gEnv.now+=Ms;
    g.dcvs.serviceTick(gEnv.now);
    CHECK(g.power.phase()==A830PowerActive && g.khz()==525000);
    adreno830_dcvs_set_ceiling(443000);
    gEnv.now+=Ms;
    g.dcvs.serviceTick(gEnv.now);
    CHECK(g.khz()==443000);
    adreno830_dcvs_set_ceiling(0);
}

/* Reports of the display. A report wakes nobody; the window that finds its fence done takes it. */
struct Reports : GovernedDesk {
    uint32_t fence=0;
    uint64_t job(uint64_t since,uint64_t done) {fence=++gOps.lastSubmitted;gOps.retired=fence;gOps.runs[fence]={since,done};return since;}
    void due(uint64_t at,uint64_t period=0) {adreno830_dcvs_fence_deadline(fence,at,period);}
    uint32_t frames() const {return dcvs.stats().frames;}
    uint8_t after(uint64_t ns=16*Ms) {gEnv.now+=ns;dcvs.noteSubmit();dcvs.serviceTick(gEnv.now);return dcvs.policyLevel();}
    void forget() {for(unsigned i=0;i<8;++i)after();CHECK(dcvs.policyLevel()==1);}
};
static void testReports()
{
    Reports r;
    r.after();r.forget();
    const uint32_t khz=r.khz();
    CHECK(khz==160000);
    // 0.8 million cycles in 5 ms, wanted 2.5 ms after they began: twice the clock and 10 %. Nothing is woken for it.
    uint64_t t=r.job(gEnv.now,gEnv.now+5*Ms);
    const unsigned wakes=gEnv.wakes;
    r.due(t+5*Ms/2);
    CHECK(gEnv.wakes==wakes && r.frames()==0);
    CHECK(r.after()==r.dcvs.levelAtLeast(khz*2*11/10) && r.frames()==1 && r.dcvs.stats().lateFrames==1);
    r.forget();
    // No new work of the GPU's: a cursor's swap, the same frame again.
    r.due(gEnv.now+Ms);r.due(gEnv.now+9*Ms);
    CHECK(r.after()==1 && r.frames()==1);
    // Reported before it is done: it waits for its fence, over windows, and is taken once.
    t=gEnv.now;
    r.fence=++gOps.lastSubmitted;
    r.due(t+8*Ms);
    r.after();r.after();
    CHECK(r.frames()==1);
    gOps.retired=r.fence;gOps.runs[r.fence]={t,t+20*Ms};
    r.after();r.after();
    CHECK(r.frames()==2);
    r.forget();
    // A fence the ring never gave, one whose record is gone (a recovery, an old one), a panel at no known rate.
    adreno830_dcvs_fence_deadline(gOps.lastSubmitted+5,gEnv.now+Ms);
    r.after();
    gOps.lastSubmitted+=5;gOps.retired=gOps.lastSubmitted;gOps.runs[gOps.lastSubmitted]={gEnv.now,gEnv.now+5*Ms};
    r.after();
    CHECK(r.frames()==2);
    r.job(gEnv.now,gEnv.now+5*Ms);gOps.runs.clear();
    r.due(gEnv.now+5*Ms/2);
    CHECK(r.after()==1 && r.frames()==2);
    gOps.panelHz=0;
    t=r.job(gEnv.now,gEnv.now+5*Ms);
    r.due(t+5*Ms/2);
    CHECK(r.after()==1 && r.frames()==2);
    t=r.job(gEnv.now,gEnv.now+5*Ms);          // another display says its own
    r.due(t+5*Ms/2,16*Ms);
    CHECK(r.after()>1 && r.frames()==3);
    gOps.panelHz=120;
    r.forget();
    // A deadline long past when the work began: the first refresh from there on that a clock can make, not the top clock.
    t=r.job(gEnv.now,gEnv.now+5*Ms);
    r.due(t-40*Ms);
    const uint8_t stale=r.after();
    CHECK(stale<=r.dcvs.levelAtLeast(khz*5*11/10) && r.khz()<734000 && r.frames()==4);
    r.forget();
    // Two finished in one window, reported out of order: the second began where the first ended.
    const uint64_t begin=gEnv.now;
    const uint32_t first=++gOps.lastSubmitted,second=++gOps.lastSubmitted;
    gOps.retired=second;gOps.runs[first]={begin,begin+4*Ms};gOps.runs[second]={begin,begin+8*Ms};
    adreno830_dcvs_fence_deadline(second,begin+12*Ms);
    adreno830_dcvs_fence_deadline(first,begin+4*Ms);
    CHECK(r.after()==r.dcvs.levelAtLeast(khz*11/10) && r.frames()==6);
    r.forget();
    // More reports than fit wait behind long work: the ones that fit are taken, and the next report has a place again.
    const uint32_t held=gOps.lastSubmitted;
    for(unsigned i=0;i<12;++i) {++gOps.lastSubmitted;gOps.runs[gOps.lastSubmitted]={gEnv.now+i*Ms,gEnv.now+i*Ms+Ms/2};
                                adreno830_dcvs_fence_deadline(gOps.lastSubmitted,gEnv.now+20*Ms);}
    CHECK(gOps.retired==held);
    gOps.retired=gOps.lastSubmitted;
    r.after();
    CHECK(r.frames()==14);
    t=r.job(gEnv.now,gEnv.now+Ms);
    r.due(t+8*Ms);
    r.after();
    CHECK(r.frames()==15);
    // The fence numbers go round.
    gOps.lastSubmitted=gOps.retired=0xffffffffu;gOps.runs[0xffffffffu]={gEnv.now,gEnv.now+Ms};gOps.runs[2]={gEnv.now+Ms,gEnv.now+2*Ms};
    adreno830_dcvs_fence_deadline(0xffffffffu,gEnv.now+8*Ms);
    gOps.lastSubmitted=gOps.retired=2;
    adreno830_dcvs_fence_deadline(2,gEnv.now+8*Ms);
    r.after();
    CHECK(r.frames()==17);
}

/* A frame the GPU worked on at two clocks measures neither. */
static void testTwoClocks()
{
    Reports r;
    r.saturate(20);
    adreno830_dcvs_set_ceiling(734000);
    const uint64_t begin=gEnv.now;
    gEnv.now+=2*Ms;
    r.dcvs.serviceTick(gEnv.now);
    CHECK(r.khz()==734000);
    adreno830_dcvs_set_ceiling(0);
    r.job(begin,begin+6*Ms);                  // 6 ms of which 2 at the old clock, wanted in 7
    r.due(begin+7*Ms);
    for(unsigned i=0;i<9;++i)r.after(17*Ms);
    CHECK(r.dcvs.policyLevel()==1 && r.frames()==1);
    uint64_t out[7];
    CHECK(adreno830_dcvs_frames(out)==0 && out[0]==1 && out[1]==0);
    CHECK(out[2]==r.dcvs.stats().windows && out[3]==r.dcvs.stats().votes && out[4]==0);
    uint64_t ms[Adreno830LevelMax];
    uint32_t mhz[Adreno830LevelMax];
    const int levels=adreno830_dcvs_levels(ms,mhz);
    CHECK(levels>1 && levels<=int(Adreno830LevelMax) && mhz[0]==160 && mhz[levels-1]==1100);
    uint64_t sum=0;
    for(int i=0;i<levels;++i) {
        CHECK(ms[i]==r.dcvs.stats().residencyTotalNs[i+1]/1000000 && (!i || mhz[i]>mhz[i-1]));
        sum+=ms[i];
    }
    CHECK(sum>=9*17);
}

/* W-409: >8 consecutive late frames at low/climbing clocks while top_khz can still make due (soonest <= due) must never trigger
 * deaf_ mode or wipe asks_[].frame; and the daily 342 MHz active demand floor + 160 MHz active-idle minimum keeps a 20 s pointer/window
 * drag at >= 342 MHz without touch boosts while dropping to 160 MHz after 64 ms idle. */
static void testNoPrematureDeafAndDailyFloor342()
{
    {
        A830Governor gov;
        uint64_t now=1000000000ull;
        constexpr uint64_t period=8333333ull;
        // 12 consecutive late frames at 222..525 MHz where top_khz (1100 MHz) can easily make due (soonest <= due):
        // must NEVER go deaf_ or halve the ask to due + period.
        const uint32_t lowClocks[12]={222000,222000,222000,342000,342000,342000,389000,389000,443000,443000,525000,525000};
        for(unsigned i=0;i<12;++i) {
            const uint64_t since=now+i*period;
            const uint64_t due=since+2500000ull;    // 2.5 ms budget left in the refresh
            const uint64_t done=since+3000000ull;   // took 3.0 ms at lowClocks[i] (0.67..1.58 Mcycles: < 1.5 ms at 1100 MHz)
            gov.frame(lowClocks[i],1100000,since,done,due,period);
            if(i%2==1)gov.window(done,lowClocks[i],360,true);
        }
        // Without deaf_, the last 525 MHz frame (1.575 Mcycles in 2.5 ms * 1.1 = 693 MHz) asks ~693 MHz, NOT ~225 MHz!
        CHECK(gov.khz()>=660000);
    }
    {
        A830DcvsConfig c;
        c.minMhz=342;c.initialLevel=3;c.initialBus=3;c.maxLevel=14;
        c.qualification607=true;c.qualificationR3b=true;c.activeIdleMin=true;
        A830DcvsOps ops=gDcvsOps;
        ops.qualificationThermal=[](void *) -> uint64_t {return (1ull<<40)|14;};
        GovernedDesk g(A830PowerConfig{},c,ops);
        g.power.setQualificationCeiling(14,11);
        g.power.setQualificationLease(UINT64_MAX/2);
        // 1. Idle >= 64 ms drops to 160 MHz (level 1).
        g.desk.run(nullptr,200);
        CHECK(g.dcvs.isIdle() && g.dcvs.level()==1 && g.khz()==160000 && g.dcvs.floorLevel()==3);
        // 2. 20 s light pointer/window drag (no touch boost!) never drops below 342 MHz (level 3) and drops 0 frames after onset.
        const Desk::Load drag={.kcycles=1800,.startMs=1.0,.ahead=1};
        g.desk.run(&drag,200);
        g.desk.count();
        for(unsigned s=0;s<20;++s) {
            g.desk.run(&drag,1000);
            CHECK(g.dcvs.level()>=3 && g.khz()>=342000);
        }
        CHECK(g.desk.fps()>119 && g.desk.late==0);
        // 3. Returning to idle drops back to 160 MHz (level 1) within 100 ms.
        g.desk.run(nullptr,100);
        CHECK(g.dcvs.isIdle() && g.dcvs.level()==1 && g.khz()==160000);
    }
}

int main()
{
    adreno830_profile_value=A830ProfileAnnibale;
    testDisplayedFrames();
    testWaitedWork();
    testFirstDrag();
    testWindowOpens();
    testOnceASecond();
    testVideo();
    testRefreshChange();
    testCompute();
    testUnattainable();
    testAgainstLowest();
    testIdleAndResume();
    testIdleRace();
    testTableAndCeilings();
    testVoteFailures();
    testTouch();
    testReports();
    testTwoClocks();
    testNoPrematureDeafAndDailyFloor342();
    std::printf("PASS: the GPU's clock for a desk on Piano's bin 2, from the display's reports and the fence accountant's record: 12 loads at "
                "the frames they can show and the clock they need, six against the lowest clock that shows them, a drag's first frame, a window's opening, what is drawn once a second, "
                "24, 30 and 60 frames a second, 120 to 60 Hz and back, compute alone and beside the desk, frames only a cool GPU makes, idle, "
                "resume and their race, the table to 1100 MHz, Low Power, refused and unanswered votes, touch, reports that say nothing, "
                "come late, early, twice or out of order (%u checks)\n",gChecks);
}
#endif
