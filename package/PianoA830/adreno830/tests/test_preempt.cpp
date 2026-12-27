/* SPDX-License-Identifier: MIT */
/* Jobs of several programs, from the submit call to their fences (NativeAdrenoSubmit over A830Rings): who gets a ring, who leaves whom in
 * the middle of a job, and what each is charged. The cases fairness, shares, desktop, awaited, across, endless and asleep are the sister
 * project's (drivers/soc/gpu/tests/gpu-device.cpp).
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp A830Rings.cpp NativeAdrenoSubmit.cpp Adreno830Status.cpp tests/A830HostSched.cpp */
#include "SubmitRig.h"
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
    for(const uint64_t end=a830Now()+20000*Ms;rig.cp.onRing() && a830Now()<end;) {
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
        for(uint32_t i=0;i<4;++i)ibs[i]={rig.handle,SubmitRig::Va+(20+i)*256,64,marked && i!=1};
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
    std::printf("PASS: a short job ends before the long dispatch it interrupts; shares, desktop, order, command buffers, sleep, lost interrupt, "
                "cache barrier, GPU time\n");
    return 0;
}
