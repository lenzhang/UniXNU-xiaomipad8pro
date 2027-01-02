/* SPDX-License-Identifier: MIT */
/* The four rings between which the CP goes (A830Rings), over the software CP of A830FakeCp.h, without a scheduler: the machine checks who
 * writes what and when. After the sister project's drivers/soc/gpu/tests/gpu-device.cpp, switching().
 * host-test: A830Rings.cpp NativeAdrenoRing.cpp tests/A830HostSched.cpp */
#include "XnuMemoryFixture.h"
#include "A830FakeCp.h"
#include <algorithm>
#include <initializer_list>

namespace {
enum : unsigned {High=A830Rings::Desktop,Low=1};
using Tags=std::vector<uint32_t>;
uint64_t now() {return a830Now();}

IOReturn put(FakeCp &cp,unsigned ring,std::initializer_list<uint32_t> tags,uint32_t *seq=nullptr)
{
    uint32_t words[64],number=0;
    size_t n=0;
    for(const uint32_t tag:tags) {
        if(!n)n=cp.rings[ring].between(words,NativeAdrenoRingStart);
        else if(!(tag&FakeCp::Continued))n+=cp.rings[ring].between(words+n,NativeAdrenoRingStop|NativeAdrenoRingSync|NativeAdrenoRingStart);
        CHECK(AdrenoPM4Type7(A8XX_PM4_CP_INDIRECT_BUFFER,3,words+n)==AdrenoPM4Success);
        words[n+1]=uint32_t(cp.iova(tag));words[n+2]=uint32_t(cp.iova(tag)>>32);words[n+3]=16;n+=4;
    }
    n+=cp.rings[ring].between(words+n,NativeAdrenoRingStop);
    cp.rings[ring].useContext(100+ring);
    const IOReturn status=cp.rings[ring].submitFramed(words,n,&number);
    if(seq)*seq=number;
    return status;
}
IOReturn put(FakeCp &cp,unsigned ring,uint32_t tag,uint32_t *seq=nullptr) {return put(cp,ring,{tag},seq);}
bool done(FakeCp &cp,Tags tags)
{
    const bool same=cp.ran==tags && !cp.onRing() && cp.rings.retired()==cp.rings.submitted();
    cp.ran.clear();
    return same;
}

void switching()
{
    FakeCp cp;
    A830Rings &rings=cp.rings;
    CHECK(!put(cp,High,1) && !put(cp,Low,2) && rings.current()==High);
    cp.run();
    CHECK(done(cp,{1,2}) && rings.current()==Low && cp.changes==1);

    /* High's jobs go in the middle of Low's. What comes during the switch waits for its end, and the GPU counts as busy until then. */
    cp.pause_at=3;
    CHECK(!put(cp,Low,3) && !put(cp,Low,4));
    cp.run();
    cp.slow_switch=true;
    CHECK(!put(cp,High,5) && !put(cp,High,6) && !put(cp,Low,7) && !cp.step());
    rings.look();
    CHECK(cp.ran.empty() && rings.current()==Low && rings.submitted()-rings.retired()==6 && cp.keepalive()==1);
    cp.slow_switch=false;
    cp.run();
    CHECK(done(cp,{5,6,3,4,7}) && cp.changes==3 && !cp.keepalive());

    /* A job ends while the CP is on its way out: nothing of it is lost. */
    CHECK(!put(cp,Low,8) && cp.step() && !put(cp,High,9));
    cp.run();
    CHECK(done(cp,{8,9}));

    /* High's jobs are never left in the middle, nor for Low before it has waited long enough. Its turn ends by itself, in the middle, too. */
    cp.pause_at=10;
    CHECK(!put(cp,High,10));
    cp.run();
    CHECK(!put(cp,Low,20) && !put(cp,Low,21));
    const unsigned changes=cp.changes;
    const uint64_t began=now(),end=began+UINT64_C(10000000000);
    while(cp.onRing(Low) && now()<end) {
        if(cp.onRing(High)<2)CHECK(!put(cp,High,11));
        if(cp.changes<changes+2)cp.pause_at=20;       /* it takes longer than its turn */
        if(!cp.stepped())cp.pass(100000);
    }
    const auto at20=std::find(cp.ran.begin(),cp.ran.end(),20u);
    CHECK(now()-began>=2*A830Rings::PatienceNs+A830Rings::TurnNs && cp.ran[0]==10 && at20[1]==21 && cp.changes>=changes+3);
    cp.run();
    CHECK(rings.current()==High && cp.ran.back()==11);
    cp.ran.clear();

    /* After Low finishes a turn early, an uncontested return to Low must not inherit the old TurnNs window. */
    CHECK(!put(cp,Low,22) && !put(cp,High,23));
    cp.run();
    CHECK(done(cp,{23,22}) && !rings.failed());

    /* The applications' rings take turns, however long their jobs are. */
    const unsigned alone=cp.changes;
    cp.lasts[24]=cp.lasts[25]=30000000;
    CHECK(!put(cp,1,24) && !put(cp,2,25));
    cp.work();
    CHECK(cp.changes-alone>=4 && cp.ran.size()==2);
    cp.ran.clear();

    /* Writes the GMU's fence dropped are given again. */
    CHECK(!put(cp,Low,29));
    cp.run();
    CHECK(done(cp,{29}) && rings.current()==Low);
    cp.drops=3;
    CHECK(!put(cp,High,30));
    cp.drops=3;
    cp.run();
    CHECK(done(cp,{30}) && !rings.failed());

    /* The GMU took GX while the CP was idle on one ring, and the next job is on another: the write that wakes GX is the low half of an
     * address, and it is lost although the high half arrives. */
    for(unsigned i=0;i<4;++i) {
        cp.collapse();
        CHECK(!put(cp,i&1?High:Low,31+i));
        cp.run();
        CHECK(done(cp,{31+i}) && !rings.failed());
    }

    /* A switch that never ends, then a write that never arrives: only a recovery helps, and it starts with High. */
    cp.slow_switch=true;
    CHECK(!put(cp,Low,40) && !cp.step() && !rings.overdue(now()) && rings.overdue(now()+A830Rings::SwitchNs) && !rings.failed());
    cp.slow_switch=false;
    cp.recover();
    CHECK(rings.current()==High && !rings.overdue(UINT64_MAX) && !put(cp,High,41));
    cp.drops=~0u;
    CHECK(put(cp,High,42) && rings.failed());
    cp.drops=0;
    cp.recover();
    cp.ran.clear();
    CHECK(!put(cp,Low,43) && !put(cp,High,44));
    cp.run();
    CHECK(done(cp,{44,43}) && !rings.failed());
}

/* A short job is over before the long dispatch another program began earlier, which then goes on where it was left. */
void inside()
{
    FakeCp cp;
    cp.lasts[1]=60000000;
    uint32_t dispatch=0,small=0;
    CHECK(!put(cp,1,1,&dispatch) && !cp.step());
    CHECK(!put(cp,2,2,&small));
    while(int32_t(cp.rings[2].completed()-small)<0) {if(!cp.stepped())cp.pass(100000);}
    CHECK(int32_t(cp.rings[1].completed()-dispatch)<0 && cp.ran==Tags{2});
    cp.work();
    CHECK(done(cp,{2,1}) && cp.changes>=2);
    /* A job of several command buffers can be left in each of them. */
    enum : uint32_t {More=FakeCp::Continued|20};
    cp.pause_at=20;
    CHECK(!put(cp,1,{20,More,21,22}));
    cp.run();
    CHECK(!put(cp,High,4));
    cp.pause_at=21;
    while(cp.stepped()) {}
    CHECK(!put(cp,High,5));
    cp.run();
    CHECK(done(cp,{4,20,More,5,21,22}));
}

/* Every ring's words and its numbers wrap on their own, wherever the CP is and whichever ring it left in the middle. */
void wraps()
{
    FakeCp cp;
    uint32_t tag=100,expect[GpuRings][2]={};
    const uint32_t start=UINT32_MAX-40;
    for(unsigned ring=0;ring<GpuRings;++ring) {
        cp.rings[ring].seedFence(start+ring*7);
        expect[ring][0]=start+ring*7;
    }
    unsigned words[GpuRings]={},left=0;
    for(unsigned round=0;round<600;++round) {
        /* all orders of the four rings, one after another, two jobs deep */
        unsigned order[4]={0,1,2,3};
        for(unsigned k=round%24;k;--k)std::next_permutation(order,order+4);
        const unsigned stop=1+round%3;
        for(const unsigned ring:order) {
            const uint32_t before=cp.rings[ring].writeIndex();
            uint32_t seq=0;
            if(ring==stop)cp.pause_at=tag;             /* left in the middle by what comes after it */
            CHECK(!put(cp,ring,tag++,&seq));
            expect[ring][0]=expect[ring][0]==UINT32_MAX?1:expect[ring][0]+1;
            CHECK(seq==expect[ring][0]);
            words[ring]+=cp.rings[ring].writeIndex()<before;
            const unsigned changes=cp.changes;
            cp.stepped();
            left+=cp.changes!=changes;
        }
        cp.run();
        CHECK(!cp.onRing() && !cp.rings.failed());
        for(unsigned ring=0;ring<GpuRings;++ring)CHECK(cp.rings[ring].completed()==expect[ring][0]);
    }
    CHECK(cp.ran.size()==2400 && left>600);
    std::sort(cp.ran.begin(),cp.ran.end());
    for(uint32_t i=0;i<2400;++i)CHECK(cp.ran[i]==100+i);
    for(unsigned ring=0;ring<GpuRings;++ring)CHECK(words[ring]>=3);
}

/* New work moves the CP at once when its ring had none, whichever ring it was on; two idle rings take it in the order of the time they had. */
void arrivals()
{
    FakeCp cp;
    A830Rings &rings=cp.rings;
    for(unsigned from=0;from<GpuRings;++from)for(unsigned to=0;to<GpuRings;++to) {
        CHECK(!put(cp,from,1));
        cp.run();
        CHECK(rings.current()==from);
        CHECK(!put(cp,to,2) && !cp.lose_irqs);
        cp.run();
        CHECK(rings.current()==to && done(cp,{1,2}));
    }
    /* The program that had less goes first; one that comes back does not make up for the time it did not want. */
    cp.lasts[10]=cp.lasts[11]=50000000;
    CHECK(!put(cp,1,10) && !put(cp,1,11));
    cp.work();
    cp.ran.clear();
    CHECK(rings.used(1)>=100000000);
    CHECK(!put(cp,1,12));                              /* it goes on: from here on nobody is further behind than AheadNs */
    cp.run();
    cp.ran.clear();
    rings.enter(2,0);
    CHECK(rings.used(2) && rings.used(2)+2*A830Rings::AheadNs>=rings.used(1));
    rings.enter(3,rings.used(1)+2*A830Rings::AheadNs);
    const unsigned changes=cp.changes;
    CHECK(!put(cp,High,20) && !put(cp,3,30) && !put(cp,2,31));
    cp.run();
    CHECK(cp.changes==changes+3);                      /* chosen right at once, not put right by a switch more */
    CHECK(done(cp,{20,31,30}));
}

/* No interrupt says that the switch ended, nor that the job did: whoever looks next finds both. */
void lostInterrupts()
{
    FakeCp cp;
    A830Rings &rings=cp.rings;
    CHECK(!put(cp,Low,1));
    cp.lose_irqs=true;
    while(cp.step()) {}
    CHECK(cp.changes==1 && cp.loaded()==Low && rings.current()==High && cp.ran.size()==1 && rings.submitted()!=rings.retired());
    /* meanwhile there is more, for both rings: it must not go to the write pointer of the ring the driver thinks the CP is on */
    CHECK(!put(cp,Low,2) && rings.current()==Low);
    CHECK(!put(cp,High,3));
    while(cp.step()) {}
    const unsigned changes=cp.changes;
    CHECK(cp.lost_irqs>=2);
    rings.look();                                      /* the watchdog's, or a waiter's */
    while(cp.step())rings.look();
    rings.look();
    CHECK(!cp.onRing() && rings.submitted()==rings.retired() && cp.changes>=changes && !rings.failed() && !rings.overdue(UINT64_MAX>>1));
    std::sort(cp.ran.begin(),cp.ran.end());
    CHECK(cp.ran==Tags({1,2,3}));
}

/* The GPU loses its power with the CP on one ring and wakes on the desktop's. Nobody touches it in between, and each ring goes on with its own
 * numbers. A ring that a recovery interrupted in the middle starts over. */
void sleeps()
{
    FakeCp cp;
    A830Rings &rings=cp.rings;
    uint32_t last[GpuRings]={};
    for(unsigned ring=0;ring<GpuRings;++ring)CHECK(!put(cp,ring,10+ring,&last[ring]));
    cp.run();
    const unsigned on=rings.current();
    CHECK(on!=High && rings.retired()==rings.submitted());
    rings.stop();
    cp.asleep=true;
    rings.look();
    CHECK(!rings.failed());
    cp.restart();
    CHECK(rings.current()==High);
    for(unsigned ring=0;ring<GpuRings;++ring)CHECK(rings[ring].completed()==last[ring] && rings[ring].lastSubmitted()==last[ring]);
    cp.ran.clear();
    for(unsigned ring=GpuRings;ring--;) {
        uint32_t seq=0;
        CHECK(!put(cp,ring,20+ring,&seq) && seq==last[ring]+1);
    }
    cp.run();
    CHECK(cp.ran.size()==GpuRings && !cp.onRing());

    /* a program's ring left in the middle, the desktop's in a job that never ends */
    cp.ran.clear();
    cp.pause_at=30;
    CHECK(!put(cp,2,30));
    cp.run();
    CHECK(rings.current()==2);
    cp.hang_at=31;
    CHECK(!put(cp,High,31));
    cp.run();
    CHECK(rings.current()==High && cp.onRing()==2 && cp.ran.empty());
    cp.hang_at=0;
    cp.recover();
    CHECK(rings.current()==High && !cp.onRing());
    CHECK(!put(cp,2,30));
    cp.run();
    CHECK(done(cp,{30}));
}
/* The caches are the four rings' together: a ring's next submission drops them once another ring ran something in between, or still does. */
void mixes()
{
    FakeCp cp;
    A830Rings &rings=cp.rings;
    CHECK(!rings.mixed(High) && !put(cp,High,1) && !rings.mixed(High) && !put(cp,High,2));
    cp.run();
    CHECK(!rings.mixed(High) && !put(cp,High,3));       /* its own work changes nothing */
    CHECK(rings.mixed(Low) && !put(cp,Low,4) && rings.mixed(High) && rings.mixed(High));
    cp.run();
    CHECK(rings.mixed(High) && !rings.mixed(High) && rings.mixed(Low) && !rings.mixed(Low));
    CHECK(done(cp,{1,2,3,4}));
}
}

int main()
{
    switching();inside();wraps();arrivals();lostInterrupts();sleeps();mixes();
    a830HostShutdown();
    std::puts("PASS a830 rings: 7 cases");
    return 0;
}
