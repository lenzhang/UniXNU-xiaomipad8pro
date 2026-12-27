/* SPDX-License-Identifier: MIT */
/* Jobs of several programs, from the submit call to their fences (NativeAdrenoSubmit over A830Rings): who gets a ring, who leaves whom in
 * the middle of a job, and what each is charged. The cases fairness, shares, desktop, awaited, across, endless and asleep are the sister
 * project's (drivers/soc/gpu/tests/gpu-device.cpp).
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp A830Rings.cpp NativeAdrenoSubmit.cpp Adreno830Status.cpp tests/A830HostSched.cpp */
#include "SubmitRig.h"
#include "../../../../tooling/metal/direct-a830/tiler/DirectStreams.h"   /* what Direct submits; its own test keeps it up to date */
#include <algorithm>

namespace {
using Tags=std::vector<uint32_t>;
constexpr uint64_t Ms=1000000;
Tags ran(const SubmitRig &rig) {Tags out;for(const uint32_t tag:rig.cp.ran)out.push_back(tag-SubmitRig::Tag);return out;}
void lasts(SubmitRig &rig,uint32_t n,uint64_t ns) {rig.cp.lasts[SubmitRig::Tag+n]=ns;}
size_t place(const SubmitRig &rig,uint32_t n) {const Tags all=ran(rig);return size_t(std::find(all.begin(),all.end(),n)-all.begin());}

/* Programs with more jobs than one may have in flight: each submits its next as soon as the driver takes it. */
struct Program {uint32_t context;std::vector<uint32_t> jobs;const NativeAdrenoStatus *owner;size_t next=0;};
void feed(SubmitRig &rig,std::vector<Program> &programs)
{
    for(bool more=true;more;) {
        more=false;
        for(Program &p:programs)if(p.next<p.jobs.size()) {
            uint32_t fence=0;
            const IOReturn status=rig.trySubmit(p.context,0,p.jobs[p.next],&fence,p.owner);
            CHECK(!status || status==kIOReturnBusy || status==NativeAdrenoSubmitRetry);
            if(!status) {++p.next;more=true;}
        }
    }
}
void work(SubmitRig &rig,std::vector<Program> &programs)
{
    for(const uint64_t end=a830Now()+20000*Ms;a830Now()<end;) {
        feed(rig,programs);
        if(!rig.cp.onRing())break;
        if(!rig.cp.stepped())rig.cp.pass(100000);
    }
    for(const Program &p:programs)CHECK(p.next==p.jobs.size());
}

/* What the whole port is for: one dispatch of half a second, and a short job of another program that comes after it. */
void shortFirst()
{
    SubmitRig rig;
    lasts(rig,1,500*Ms);lasts(rig,2,Ms);
    const uint32_t heavy=rig.job(1,0,1);
    rig.cp.work(20*Ms);
    CHECK(rig.open(heavy) && rig.cp.loaded()!=A830Rings::Desktop);
    const uint64_t came=a830Now();
    const uint32_t light=rig.job(2,0,2);
    while(rig.open(light) && a830Now()-came<1000*Ms)rig.cp.work(Ms);
    CHECK(rig.ok(light) && rig.open(heavy) && a830Now()-came<20*Ms);
    const uint32_t desktop=rig.job(0,0,3);             /* and so does the desktop's */
    while(rig.open(desktop) && a830Now()-came<1000*Ms)rig.cp.work(Ms);
    CHECK(rig.ok(desktop) && rig.open(heavy) && a830Now()-came<40*Ms);
    rig.cp.work();
    CHECK(rig.ok(heavy) && (ran(rig)==Tags{2,3,1}) && rig.settled());
}

void fairness()
{
    SubmitRig rig;
    lasts(rig,100,60*Ms);
    std::vector<Program> one={{1,{},nullptr}};
    for(uint32_t i=0;i<10;++i)one[0].jobs.push_back(100+i);
    feed(rig,one);
    CHECK(rig.cp.onRing()==2 && !rig.cp.step());       /* the rest of them are in line */
    rig.job(2,0,1);
    work(rig,one);
    CHECK(rig.cp.ran.size()==11 && place(rig,1)==0 && place(rig,100)==1);

    /* More programs than rings, and each always has more: all of them get one, for nobody keeps his. */
    rig.cp.ran.clear();
    NativeAdrenoStatus had[5];
    for(uint32_t i=0;i<40;++i)lasts(rig,200+i,Ms);
    std::vector<Program> five;
    for(uint32_t i=0;i<5;++i) {five.push_back({3+i,{},&had[i]});for(uint32_t n=0;n<8;++n)five[i].jobs.push_back(200+8*i+n);}
    work(rig,five);
    for(uint32_t i=0;i<5;++i)CHECK(place(rig,200+8*i)<32);   /* all of the others' */
    CHECK(rig.cp.ran.size()==40 && rig.settled());
}

/* Two that always have work get the same, and one alone for long owes nobody for it. */
void shares()
{
    SubmitRig rig;
    NativeAdrenoStatus a,b,c;
    lasts(rig,1,200*Ms);lasts(rig,10,100*Ms);lasts(rig,20,100*Ms);
    rig.job(1,0,1,&a);
    rig.cp.work();
    CHECK(a.gpuNs()>=195*Ms && a.gpuNs()<=205*Ms);
    const uint32_t first=rig.job(1,0,10,&a),second=rig.job(2,0,20,&b);
    rig.cp.work(60*Ms);
    CHECK(rig.open(first) && rig.open(second) && rig.cp.changes>=4);
    const uint64_t one=rig.cp.rings.used(1),two=rig.cp.rings.used(2);
    CHECK((one>two?one-two:two-one)<=4*A830Rings::AheadNs);
    rig.cp.work();
    CHECK(rig.ok(first) && rig.ok(second));
    /* Each is charged what it had, not what the other had while its job lay in the middle. */
    CHECK(a.gpuNs()>=290*Ms && a.gpuNs()<=325*Ms && b.gpuNs()>=90*Ms && b.gpuNs()<=125*Ms);

    /* One with nothing but short jobs does not take the ring from a long one for each. */
    lasts(rig,30,60*Ms);
    const uint32_t longer=rig.job(1,0,30,&a);
    const unsigned before=rig.cp.changes;
    uint32_t last=0,n=0;
    rig.cp.settle();
    for(const uint64_t end=a830Now()+2000*Ms;rig.cp.onRing() && a830Now()<end;) {
        if(rig.open(longer) && (!last || rig.ok(last)))last=rig.job(3,0,400+n++%500,&c);
        if(!rig.cp.stepped())rig.cp.pass(100000);
    }
    CHECK(rig.ok(longer) && n>=10 && rig.cp.changes-before<=3*(60*Ms/A830Rings::InterruptNs+8));
}

/* The desktop's go first, whatever the applications have on their rings, but do not keep them out for good. */
void desktop()
{
    SubmitRig rig;
    for(uint32_t i=0;i<4;++i) {lasts(rig,100+i,3*Ms);rig.job(1+i,0,100+i);}
    CHECK(rig.cp.onRing()==3 && !rig.cp.step());
    rig.job(0,0,1);rig.job(0,0,2);
    CHECK(rig.cp.onRing(A830Rings::Desktop)==2 && rig.cp.stepped() && rig.cp.stepped() && (ran(rig)==Tags{1,2}));
    const auto apps=[&] {return rig.cp.onRing(1)+rig.cp.onRing(2)+rig.cp.onRing(3);};
    for(const uint64_t end=a830Now()+20000*Ms;apps() && a830Now()<end;) {
        while(rig.cp.onRing(A830Rings::Desktop)<2)rig.job(0,0,3);
        if(!rig.cp.stepped())rig.cp.pass(100000);
    }
    for(uint32_t i=0;i<4;++i)CHECK(rig.ran(100+i)==1);
}

/* A job the desktop waits for keeps nobody else of the desktop's waiting, and is not kept behind a long one. */
void awaited()
{
    SubmitRig rig;
    lasts(rig,100,40*Ms);
    rig.job(1,0,100);
    CHECK(!rig.cp.step());
    rig.job(2,1,10);rig.job(2,1,11);
    const uint32_t written=rig.job(2,0,13);
    const uint32_t reads=rig.job(0,0,2,nullptr,{written});
    CHECK(!rig.cp.onRing(A830Rings::Desktop));
    rig.job(0,1,3);
    CHECK(rig.open(reads));
    rig.cp.work();
    /* Our desktop's connection has one order for all its jobs, so 3 goes behind the 2 it submitted first. */
    CHECK((ran(rig)==Tags{10,11,13,2,3,100}) && rig.settled());
}

/* A job of several command buffers can be left at each of them that says it begins one. */
void across()
{
    SubmitRig rig;
    enum : uint32_t {More=0x100};
    const auto several=[&](bool marked) {
        NativeAdrenoSubmitBuffer ibs[4];
        for(uint32_t i=0;i<4;++i)ibs[i]={rig.handle,SubmitRig::Va+(20+i)*256,64,marked && i!=1,true};
        uint32_t fence=0;
        CHECK(!rig.submit->submit(ibs,4,1*NativeAdrenoSubmitRangeQueues,&fence,nullptr,101,NativeAdrenoRingSourceExternal));
        return fence;
    };
    rig.cp.pause_at=SubmitRig::Tag+22;
    const uint32_t marked=several(true);
    rig.cp.run();
    CHECK((ran(rig)==Tags{20,21}) && rig.open(marked));
    const uint32_t desktop=rig.job(0,0,4);
    rig.cp.run();
    CHECK(rig.ok(desktop) && rig.ok(marked) && (ran(rig)==Tags{20,21,4,22,23}));
    CHECK(rig.settled());
}

/* Nobody reaches a GPU that sleeps, and when it starts again its rings go on with the desktop's. */
void asleep()
{
    SubmitRig rig;
    const uint32_t one=rig.job(1,0,1);
    rig.cp.run();
    CHECK(rig.ok(one) && rig.cp.rings.current()!=A830Rings::Desktop && rig.cp.rings.retired()==rig.cp.rings.submitted());
    for(unsigned ring=0;ring<A830Rings::Count;++ring)CHECK(!rig.cp.onRing(ring));
    CHECK(!rig.submit->halt());                        /* the shell's order at a sleep: nothing is placed, the rings stop, power goes */
    rig.cp.asleep=true;
    uint32_t two=0,three=0;
    CHECK(rig.trySubmit(1,0,2,&two)==NativeAdrenoSubmitRetry);   /* the caller comes again once the GPU is there */
    rig.cp.rings.look();
    rig.cp.pass(50*Ms);
    CHECK(!rig.cp.onRing() && !rig.cp.rings.failed());
    rig.cp.restart();
    rig.submit->resume();
    two=rig.job(1,0,2);three=rig.job(0,0,3);
    rig.cp.run();
    CHECK(rig.ok(two) && rig.ok(three) && place(rig,3)<place(rig,2) && !rig.cp.rings.failed() && rig.settled());
}

/* The interrupt of a switch, or of a fence, does not come: whoever waits looks, and finds out (A830Fence::signalled). */
void lostInterrupt()
{
    SubmitRig rig;
    lasts(rig,1,30*Ms);
    const uint32_t heavy=rig.job(1,0,1);
    rig.cp.work(5*Ms);
    rig.cp.lose_irqs=true;
    const uint32_t light=rig.job(2,0,2);
    for(unsigned i=0;i<200 && !rig.cp.lost_irqs;++i)if(!rig.cp.step())rig.cp.pass(100000);
    CHECK(rig.cp.lost_irqs);
    rig.cp.lose_irqs=false;
    const auto waits=[&](uint32_t fence) {
        for(unsigned i=0;i<2000 && rig.open(fence);++i) {rig.cp.rings.look();rig.retire();if(!rig.cp.stepped())rig.cp.pass(100000);}
    };
    waits(light);
    CHECK(rig.ok(light) && rig.open(heavy));
    waits(heavy);
    CHECK(!rig.cp.rings.failed());CHECK(rig.ok(heavy));CHECK(rig.settled());
}

/* Direct's own command stream: a long job of dispatches that wait for each other, and another program's job in the middle of the first. It
 * is not kept until all the long job's dispatches are over, as it was when the CP read on past each wait. */
uint64_t beside(const uint32_t (*steps)[2],size_t count,unsigned dispatches)
{
    SubmitRig rig;
    rig.cp.streams[SubmitRig::Tag+1]={steps,count,200*Ms};
    const uint32_t heavy=rig.job(1,0,1);
    rig.cp.work(20*Ms);
    uint64_t longest=0;
    for(uint32_t i=0;i<3;++i) {                        /* it goes on where it was left, however often */
        lasts(rig,10+i,160000);
        const uint64_t came=a830Now();
        const uint32_t light=rig.job(i==1?0:2,0,10+i);
        while(rig.open(light) && a830Now()-came<20000*Ms)rig.cp.work(Ms/10);
        CHECK(rig.ok(light));
        longest=std::max(longest,a830Now()-came);
        rig.cp.work(20*Ms);
    }
    CHECK(rig.open(heavy)==(longest<200*Ms));
    rig.cp.work();
    CHECK(rig.ok(heavy) && rig.cp.worked[SubmitRig::Tag+1]==dispatches && rig.cp.bare.empty() && rig.settled());
    return longest;
}
void directCompute()
{
    constexpr size_t Count=sizeof DirectComputeStream/sizeof *DirectComputeStream;
    const uint64_t now=beside(DirectComputeStream,Count,4);
    static uint32_t reads[Count][2];                   /* the same without the waits for the ME */
    size_t n=0;
    for(const auto &step:DirectComputeStream)if(step[0]!=0x13) {reads[n][0]=step[0];reads[n++][1]=step[1];}
    const uint64_t before=beside(reads,n,4);
    std::printf("beside four dispatches of 200 ms: %llu us; when the CP reads on: %llu us\n",(unsigned long long)now/1000,
                (unsigned long long)before/1000);
    CHECK(now<=4400000 && before>=500*Ms);
}

/* Direct's render pass: its tiles need the registers set once in front of them, and no bin preamble sets them again. So the CP leaves such
 * a job at its end only, and what is dispatched before or behind the pass in the same job as anywhere. */
void directTiled()
{
    constexpr size_t Count=sizeof DirectTiledStream/sizeof *DirectTiledStream;
    const auto run=[](bool marked) {
        SubmitRig rig;
        rig.cp.streams[SubmitRig::Tag+1]={DirectTiledStream,Count,20*Ms};
        if(!marked)rig.whole={1};
        const uint32_t pass=rig.job(1,0,1);
        rig.cp.work(30*Ms);
        const uint32_t desktop=rig.job(0,0,2),app=rig.job(2,0,3);
        rig.cp.work();
        CHECK(rig.ok(pass) && rig.ok(desktop) && rig.ok(app) && rig.cp.worked[SubmitRig::Tag+1]>=2 && rig.settled());
        CHECK(marked || (ran(rig)==Tags{1,2,3}));
        return rig.cp.bare.size();
    };
    CHECK(run(true));                                  /* what a wrong mark does */
    CHECK(!run(false));

    SubmitRig rig;
    constexpr size_t Dispatches=sizeof DirectComputeStream/sizeof *DirectComputeStream;
    rig.cp.streams[SubmitRig::Tag+20]=rig.cp.streams[SubmitRig::Tag+22]={DirectComputeStream,Dispatches,5*Ms};
    rig.cp.streams[SubmitRig::Tag+21]={DirectTiledStream,Count,20*Ms};
    NativeAdrenoSubmitBuffer ibs[3];
    for(uint32_t i=0;i<3;++i)ibs[i]={rig.handle,SubmitRig::Va+(20+i)*256,64,true,i!=1};
    uint32_t fence=0;
    CHECK(!rig.submit->submit(ibs,3,1*NativeAdrenoSubmitRangeQueues,&fence,nullptr,101,NativeAdrenoRingSourceExternal));
    Tags beginning;
    const auto desktop=[&](uint32_t n,unsigned done) {   /* what was over when it came, and what of the job when it was */
        rig.job(0,0,n);
        while(!rig.ran(n))if(!rig.cp.stepped())rig.cp.pass(100000);
        CHECK(rig.open(fence) && rig.ran(20)+rig.ran(21)+rig.ran(22)==done);
    };
    rig.cp.work(8*Ms);
    desktop(1,0);
    while(!rig.ran(20))if(!rig.cp.stepped())rig.cp.pass(100000);
    rig.cp.work(5*Ms);
    desktop(2,2);                                      /* it came in the pass, and waited for its end */
    rig.cp.work(5*Ms);
    desktop(3,2);
    rig.cp.work();
    CHECK(rig.ok(fence) && rig.cp.bare.empty() && rig.cp.worked[SubmitRig::Tag+20]==4 && rig.cp.worked[SubmitRig::Tag+22]==4 && rig.settled());
}

/* A recovery while Direct's job lies in the middle: nothing of it counts, and it runs again from its beginning. */
void directReset()
{
    SubmitRig rig;
    rig.cp.streams[SubmitRig::Tag+1]={DirectComputeStream,sizeof DirectComputeStream/sizeof *DirectComputeStream,10*Ms};
    const uint32_t heavy=rig.job(1,0,1);
    rig.cp.work(25*Ms);
    const unsigned done=rig.cp.worked[SubmitRig::Tag+1];
    rig.hangAt(2);
    const uint32_t bad=rig.job(0,0,2);
    rig.cp.work(20*Ms);
    CHECK(done>=1 && done<4 && rig.cp.loaded()==A830Rings::Desktop && rig.open(heavy) && rig.open(bad));
    CHECK(rig.recover(true).culprit_fence==bad && rig.gone(bad) && rig.open(heavy) && rig.object.deviceReferences()>rig.idle);
    rig.cp.work();
    CHECK(rig.ok(heavy) && rig.cp.worked[SubmitRig::Tag+1]==done+4 && rig.settled());
}

/* A process is one, however many connections it has: it has one ring and one account. */
void processes()
{
    constexpr uint64_t One=3|1<<8,Two=4|2<<8;
    {   /* its long jobs do not take every ring, so another's short one gets in at once */
        SubmitRig rig;
        NativeAdrenoStatus many[3],other;
        for(const NativeAdrenoStatus &status:many)status.setProcess(One);
        other.setProcess(Two);
        uint32_t heavy[3];
        for(uint32_t i=0;i<3;++i) {lasts(rig,1+i,500*Ms);heavy[i]=rig.job(1+i,0,1+i,&many[i]);}
        rig.cp.work(20*Ms);
        lasts(rig,10,160000);
        const uint64_t came=a830Now();
        const uint32_t light=rig.job(4,0,10,&other);
        while(rig.open(light) && a830Now()-came<2000*Ms)rig.cp.work(Ms/10);
        CHECK(rig.ok(light) && a830Now()-came<=4400000);
        rig.cp.work();
        for(const uint32_t fence:heavy)CHECK(rig.ok(fence));
        CHECK((ran(rig)==Tags{10,1,2,3}) && rig.settled());
    }
    /* Both always have work. What the CP did says who had how much: the time in their jobs, and a switch for each time it was taken from
     * the other for them. The two never differ by more than one gets ahead before the other's turn, one switch and the two jobs of the
     * ring that are charged at their end. */
    SubmitRig rig;
    NativeAdrenoStatus of[4];
    for(unsigned i=0;i<3;++i)of[i].setProcess(One);
    of[3].setProcess(Two);
    std::vector<Program> all;
    for(uint32_t i=0;i<4;++i) {
        all.push_back({1+i,{},&of[i]});
        for(uint32_t n=0;n<(i<3?20u:60u);++n) {all[i].jobs.push_back(100+100*i+n);lasts(rig,100+100*i+n,(1+(n+i)%5)*Ms);}
    }
    const uint64_t began=a830Now();
    uint64_t one=0,two=0;
    while(a830Now()-began<150*Ms) {
        feed(rig,all);
        if(!rig.cp.stepped())rig.cp.pass(100000);
        one=of[0].gpuNs()+of[1].gpuNs()+of[2].gpuNs();two=of[3].gpuNs();
        const uint64_t mine=one+rig.cp.handed[1]*A830Rings::InterruptNs,theirs=two+rig.cp.handed[2]*A830Rings::InterruptNs;
        CHECK((mine>theirs?mine-theirs:theirs-mine)<=A830Rings::AheadNs+A830Rings::InterruptNs+2*5*Ms && !rig.cp.handed[3]);
    }
    CHECK(one+two>=110*Ms);
    work(rig,all);
    CHECK(rig.settled());
    /* Its next connection goes on with what it has had. The process goes, and another gets its row, but does not owe that. */
    const auto had=[&](uint32_t context,uint32_t n,const NativeAdrenoStatus &owner) {
        lasts(rig,n,50*Ms);
        rig.job(context,0,n,&owner);
        const uint64_t at=rig.cp.rings.used(rig.cp.loaded());
        rig.cp.work();
        CHECK(rig.cp.rings.used(rig.cp.loaded())>=at+45*Ms && rig.settled());
        return at;
    };
    (void)had(1,600,of[0]);
    const uint64_t used=rig.cp.rings.used(rig.cp.loaded());
    CHECK(had(2,601,of[1])==used);
    NativeAdrenoStatus next;
    next.setProcess(3|3<<8);
    const uint64_t left=rig.cp.rings.used(rig.cp.loaded());
    CHECK(had(7,602,next)+A830Rings::AheadNs<=left);
}

/* One connection of a process closes: its jobs go, the other's on the same ring and behind it stay. */
void closes()
{
    SubmitRig rig;
    NativeAdrenoStatus a,b;
    a.setProcess(3|1<<8);b.setProcess(3|1<<8);
    lasts(rig,1,20*Ms);
    const uint32_t runs=rig.job(1,0,1,&a),stays=rig.job(2,0,2,&b),line=rig.job(1,0,3,&a),last=rig.job(2,0,4,&b);
    CHECK(rig.cp.onRing()==2 && !rig.cp.step());
    CHECK(rig.submit->cancelContext(101));
    rig.cp.work();
    CHECK(rig.ok(stays) && rig.ok(last) && !rig.open(runs) && rig.gone(line) && !rig.ran(3) && rig.ran(4)==1 && rig.settled());
}

/* The caches hold what another ring's job replaced: the first job after one on another ring gets the barrier, the next does not. */
void caches()
{
    SubmitRig rig;
    const auto prologues=[&] {uint64_t n=0;for(unsigned r=0;r<A830Rings::Count;++r)n+=rig.cp.rings[r].prologueSkips();return n;};
    rig.job(1,0,1);rig.cp.run();rig.job(1,0,2);rig.cp.run();
    const uint64_t alone=prologues();
    rig.job(1,0,3);rig.cp.run();
    CHECK(prologues()==alone+1);
    rig.job(0,0,4);rig.cp.run();
    const uint64_t mixed=prologues();
    rig.job(1,0,5);rig.cp.run();
    CHECK(prologues()==mixed);
    rig.job(1,0,6);rig.cp.run();
    CHECK(prologues()==mixed+1 && rig.settled());
}
}

int main()
{
    shortFirst();fairness();shares();desktop();awaited();across();asleep();lostInterrupt();caches();
    directCompute();directTiled();directReset();processes();closes();
    std::printf("PASS: a short job ends before the long dispatch it interrupts; shares, desktop, order, command buffers, sleep, lost interrupt, "
                "cache barrier, GPU time; Direct's dispatches and tiles; a process is one\n");
    return 0;
}
