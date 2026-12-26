/* SPDX-License-Identifier: MIT */
/* host-test:
 * UniXNU-piano (2026-12-27, IMPL-port-sister-rings-1227): a MODEL of several rings behind one CP. The product has one ring; nothing
 * here is the driver but the fence arithmetic (NativeAdrenoFenceSeq.h). It fixes the rules a second ring would have to keep, and each
 * rule is broken once on purpose (Mutant) to show that the checks see it. A pass says nothing about the tablet.
 *
 * The rules: a fence is one number for all rings, and a ring's word names only that ring's jobs (sparse), so a job is complete when
 * its own ring passed it and never because a later number passed elsewhere. An idle ring's word is written anew before its next job. A job is placed when every earlier job it conflicts with
 * (its queue, a buffer one of them writes, an incomplete manifest: everything) is done or on the same ring in front of it. One process
 * is on one ring at a time (its scratch memory). A switch ends when the CP's register says so, whether or not its interrupt came. Time
 * served is the time the CP ran a job, without the switches. The CP leaves a job only at a boundary the job declares. */
#include "NativeAdrenoFenceSeq.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <string>
#include <vector>

namespace {
enum Mutant {None,ByDistance,SiblingLost,EarlyFree,IrqOnly,NoDependency,NoReseed,ClosedTwice,ReadUnpowered,PreemptAnywhere,
             ChargeSwitch,SleepByOneRing,ForgetWaiting,ReplayAnyOrder,Mutants};
const char *const names[Mutants]={"none","completion by distance","a hang takes the sibling queues","memory freed before drainage",
    "a switch ends by its interrupt alone","dependencies ignored","an idle ring's word left from an earlier cycle",
    "a fence closed twice","registers read without power","switch inside an indivisible job","switch time charged as service",
    "sleep decided by the CP's ring alone","a turn that was cut short ends the others' waiting",
    "a replay out of fence order"};
enum State {Waiting,Placed,Done,Discarded};
enum Irq {Normal,Late,Missed};
/* One unit is 0.1 ms. */
constexpr unsigned Patience=1000,Turn=20,Ahead=40,SwitchCost=6,SwitchLimit=50000,Depth=2,Poll=100;

struct Job {
    uint64_t seq=0;
    unsigned queue=0,owner=0,length=1,boundary=0,ran=0,starts=0,closes=0;
    bool desktop=false,manifest=true,passed=false;
    std::vector<unsigned> reads,writes;
    int ring=-1;
    State state=Waiting;
};
struct Buffer {unsigned owner=0;bool live=true;uint64_t value=0;};
struct Ring {std::deque<size_t> jobs;uint32_t word=0;uint64_t completed=0,last=0;};

struct World {
    const Mutant mutant;
    std::vector<Ring> rings;
    std::vector<Job> jobs;
    std::vector<Buffer> buffers;
    std::vector<uint64_t> served;
    std::vector<bool> closed;
    std::string broken;
    uint64_t issued,now=0,busy=0,switchTime=0,arrivedAt=0,askedAt=0,waitingSince=0,turnUntil=0;
    unsigned current=0,next=0,switches=0,reads=0;
    bool switching=false,inside=false,arrived=false,powered=true,lost=false,hung=false;
    Irq irq=Normal;

    World(unsigned count,uint64_t start=0,Mutant m=None):mutant(m),rings(count),buffers(64),served(16),closed(16),issued(start)
    {
        for(auto &r:rings) {r.word=uint32_t(start);r.completed=r.last=start;}
        for(unsigned i=0;i<buffers.size();++i)buffers[i].owner=i/4;
    }
    void check(bool ok,const char *what) {if(!ok && broken.empty())broken=what;}
    bool final(const Job &j) const {return j.state==Done || j.state==Discarded;}
    size_t submit(Job j)
    {
        jobs.push_back(j);
        place();
        return jobs.size()-1;
    }
    bool conflicts(const Job &a,const Job &b) const
    {
        const auto meet=[](const std::vector<unsigned> &x,const std::vector<unsigned> &y) {
            return std::any_of(x.begin(),x.end(),[&](unsigned v) {return std::count(y.begin(),y.end(),v)!=0;});
        };
        return a.queue==b.queue || !a.manifest || !b.manifest || meet(a.writes,b.writes) || meet(a.writes,b.reads) || meet(a.reads,b.writes);
    }
    bool ready(size_t at,int ring) const
    {
        const Job &j=jobs[at];
        for(size_t i=0;i<at;++i) {
            const Job &e=jobs[i];
            if(final(e))continue;
            if(e.owner==j.owner && e.ring>=0 && e.ring!=ring)return false;
            if(mutant!=NoDependency && conflicts(e,j) && e.ring!=ring)return false;
        }
        return true;
    }
    void place()
    {
        if(lost)return;
        for(bool again=true;again;) {
            again=false;
            size_t best=jobs.size(),kept=best;int on=-1;
            for(size_t i=0;i<jobs.size();++i)if(jobs[i].state==Waiting && jobs[i].seq && (kept==jobs.size() || jobs[i].seq<jobs[kept].seq))kept=i;
            for(size_t i=0;i<jobs.size();++i) {
                const Job &j=jobs[i];
                /* A ring's fences only grow, so a replay takes the jobs that have one in that order, and the new ones after them. */
                if(j.state!=Waiting || (kept!=jobs.size() && i!=kept && mutant!=ReplayAnyOrder))continue;
                int ring=j.desktop || rings.size()==1?0:-1;
                for(size_t r=1;ring<0 && r<rings.size();++r)
                    for(const size_t k:rings[r].jobs)if(jobs[k].owner==j.owner)ring=int(r);
                for(size_t r=1;ring<0 && r<rings.size();++r)if(rings[r].jobs.empty())ring=int(r);
                if(ring<0 || rings[ring].jobs.size()>=Depth || !ready(i,ring))continue;
                const auto before=[&](const Job &a,const Job &b) {
                    if(a.desktop!=b.desktop)return a.desktop;
                    return served[a.owner]<served[b.owner];
                };
                if(best==jobs.size() || before(j,jobs[best])) {best=i;on=ring;}
            }
            if(best!=jobs.size()) {
                Job &j=jobs[best];
                j.state=Placed;j.ring=on;
                if(!j.seq) {
                    if(!uint32_t(++issued))++issued;   /* zero is no fence */
                    j.seq=issued;
                }
                /* An idle ring's word can be cycles behind the other rings' fences, and even equal to the next one. */
                if(rings[on].jobs.empty() && mutant!=NoReseed) {rings[on].word=uint32_t(j.seq-1);rings[on].completed=j.seq-1;}
                rings[on].jobs.push_back(best);rings[on].last=j.seq;
                again=true;
            }
        }
    }
    void close(Job &j,State state)
    {
        check(!final(j),"a fence closed twice");
        if(!final(j) || mutant==ClosedTwice)++j.closes;
        j.state=state;
    }
    /* What a ring's word says about its own jobs: counted from what the ring completed last. */
    uint64_t passedOn(Ring &r) const
    {
        uint64_t seq=0;
        return NativeAdrenoCompletedSequence(r.last,r.word,seq) && seq>r.completed?seq:r.completed;
    }
    void retire()
    {
        uint64_t newest=0;
        for(auto &r:rings) {r.completed=passedOn(r);newest=std::max(newest,r.completed);}
        for(auto &r:rings)while(!r.jobs.empty()) {
            Job &j=jobs[r.jobs.front()];
            if((mutant==ByDistance?newest:r.completed)<j.seq)break;
            check(j.passed,"a wait closed before its job was done");
            r.jobs.pop_front();
            close(j,Done);
            if(mutant==ClosedTwice)++j.closes;
        }
        for(unsigned b=0;b<buffers.size();++b)if(closed[buffers[b].owner] && buffers[b].live && !held(b))buffers[b].live=false;
        place();
    }
    bool held(unsigned b) const
    {
        if(mutant==EarlyFree)return false;
        for(const Job &j:jobs)if(!final(j) && (std::count(j.reads.begin(),j.reads.end(),b) || std::count(j.writes.begin(),j.writes.end(),b)))
            return true;
        return false;
    }
    void exit(unsigned owner) {closed[owner]=true;retire();}
    bool canLeave() const
    {
        const auto &q=rings[current].jobs;
        for(const size_t k:q)if(!jobs[k].passed) {
            const Job &j=jobs[k];
            if(!j.ran || mutant==PreemptAnywhere)return true;
            return j.boundary && j.ran%j.boundary==0;
        }
        return true;
    }
    bool work(unsigned r) const {for(const size_t k:rings[r].jobs)if(!jobs[k].passed)return true;return false;}
    uint64_t servedOn(unsigned r) const {for(const size_t k:rings[r].jobs)if(!jobs[k].passed)return served[jobs[k].owner];return 0;}
    /* The software's side: from every submission and interrupt, and from whoever waits. */
    void look()
    {
        if(switching && arrived) {
            current=next;switching=arrived=inside=false;++switches;
            const bool waited=current && waitingSince && now>=waitingSince+Patience;
            turnUntil=waited?now+Turn:0;
            if(waited || mutant==ForgetWaiting)waitingSince=0;
        }
        retire();
        if(switching || lost)return;
        unsigned other=current;
        for(unsigned r=1;r<rings.size();++r)if(r!=current && work(r) && (other==current || servedOn(r)<servedOn(other)))other=r;
        unsigned to=current;
        if(!current) {
            /* The wait goes on through a switch that a new frame takes back before the other ring did anything. */
            if(other==current)waitingSince=0;
            else {
                if(!waitingSince)waitingSince=now;
                if(!work(0) || now>=waitingSince+Patience)to=other;
                if(!work(0) && mutant==ForgetWaiting)waitingSince=0;
            }
        } else if(!work(current))to=work(0)?0:other;
        else if(work(0)) {if(now>=turnUntil)to=0;}
        else if(other!=current && servedOn(current)>=servedOn(other)+Ahead)to=other;
        if(to!=current) {switching=true;next=to;askedAt=now;}
    }
    void step()
    {
        ++now;
        if(!powered || lost)return;
        if(switching && !arrived && !inside && canLeave()) {inside=true;arrivedAt=now+SwitchCost;}
        if(inside && !arrived) {
            ++switchTime;
            if(mutant==ChargeSwitch)for(const size_t k:rings[next].jobs) {served[jobs[k].owner]+=1;break;}
            if(now>=arrivedAt) {
                arrived=true;
                if(irq==Normal)look();
            }
        } else if(arrived) {
            /* The CP waits in the new ring until the driver knows it is there (nobody may write its write pointer before). */
            if((irq==Late && now>=arrivedAt+3) || (irq==Missed && mutant!=IrqOnly && !(now%Poll)))look();
        } else {
            for(const size_t k:rings[current].jobs) {
                Job &j=jobs[k];
                if(j.passed)continue;
                if(!j.ran)start(j);
                else for(const auto *list:{&j.reads,&j.writes})for(const unsigned b:*list)check(buffers[b].live,"the CP uses freed memory");
                if(hung)break;
                ++j.ran;++served[j.owner];++busy;
                if(j.ran==j.length) {
                    for(const unsigned b:j.writes)buffers[b].value=j.seq;
                    j.passed=true;rings[current].word=uint32_t(j.seq);
                    look();
                }
                break;
            }
        }
        if(!(now%10) && !(switching && arrived))look();
        check(!switching || now-askedAt<=SwitchLimit,"a switch never ended");
    }
    void start(Job &j)
    {
        ++j.starts;
        for(const auto *list:{&j.reads,&j.writes})for(const unsigned b:*list)check(buffers[b].live,"the CP uses freed memory");
        for(const unsigned b:j.reads) {
            uint64_t want=0;
            for(const Job &e:jobs)if(&e<&j && e.state!=Discarded && std::count(e.writes.begin(),e.writes.end(),b))want=e.seq;
            check(buffers[b].value==want,"a stale read");
        }
    }
    bool idle() const {for(const auto &j:jobs)if(!final(j))return false;return !switching;}
    bool sleep()
    {
        if(mutant==SleepByOneRing?work(current):!idle())return false;
        check(idle(),"asleep with work on another ring or in a switch");
        powered=false;return true;
    }
    void wake() {powered=true;}
    void snapshot() {if(powered || mutant==ReadUnpowered) {check(powered,"a register read without power");++reads;}}
    /* The GPU is stopped: what passed is complete; for a client's fault the job the CP stood in and the rest of its queue go. */
    void recover(bool blame,bool refuse=false)
    {
        snapshot();
        powered=true;
        retire();
        const Job *guilty=nullptr;
        if(blame)for(const size_t k:rings[current].jobs)if(!jobs[k].passed) {guilty=&jobs[k];break;}
        const unsigned queue=guilty?guilty->queue:0,owner=guilty?guilty->owner:0;
        for(auto &j:jobs) {
            if(final(j))continue;
            const bool chained=guilty && &j>=guilty && (j.queue==queue || (mutant==SiblingLost && j.owner==owner));
            if(refuse || chained || closed[j.owner]) {
                check(refuse || closed[j.owner] || j.queue==queue,"a sibling queue lost its job");
                close(j,Discarded);
                if(mutant==ClosedTwice)++j.closes;
            } else {j.state=Waiting;j.ring=-1;j.ran=0;}
        }
        for(auto &r:rings)r.jobs.clear();
        current=next=0;switching=inside=arrived=hung=false;waitingSince=turnUntil=0;
        lost=refuse;
        retire();look();
    }
    void run(uint64_t most=2000000) {for(const uint64_t end=now+most;!lost && now<end && broken.empty() && !idle();)step();}
    void finish()
    {
        run();
        check(lost || idle(),"work left over");
        std::vector<uint64_t> last(64);
        for(const Job &j:jobs) {
            check(j.closes==1,"a fence not closed exactly once");
            if(j.state==Done && !lost) {check(j.seq>last[j.queue],"a queue's waits out of order");last[j.queue]=j.seq;}
        }
    }
};
Job job(unsigned owner,unsigned queue,unsigned length,unsigned boundary=0,std::vector<unsigned> reads={},std::vector<unsigned> writes={})
{
    Job j;
    j.owner=owner;j.queue=queue;j.length=length;j.boundary=boundary;j.reads=std::move(reads);j.writes=std::move(writes);j.desktop=!owner;
    return j;
}
unsigned worlds;
std::string run(Mutant m)
{
    const auto done=[&](World &w) {w.finish();++worlds;return w.broken;};
    /* Every order in which two rings can finish four jobs each: 70, on both sides of the wrap, the words written by hand. */
    for(const uint64_t start:{uint64_t(0),uint64_t(UINT32_MAX)-3,(uint64_t(7)<<32)-3})for(unsigned order=0;order<256;++order) {
        if(__builtin_popcount(order)!=4)continue;
        World w(2,start,m);
        for(unsigned i=0;i<8;++i) {
            Job j=job(i&1,i&1,1);j.state=Placed;j.ring=int(i&1);
            if(!uint32_t(++w.issued))++w.issued;
            j.seq=w.issued;w.jobs.push_back(j);w.rings[i&1].jobs.push_back(i);w.rings[i&1].last=j.seq;
        }
        for(unsigned bit=0;bit<8 && w.broken.empty();++bit) {
            const unsigned r=order>>bit&1;
            for(const size_t k:w.rings[r].jobs)if(!w.jobs[k].passed) {w.jobs[k].passed=true;w.rings[r].word=uint32_t(w.jobs[k].seq);break;}
            w.retire();
            for(const Job &j:w.jobs)w.check((j.state==Done)==j.passed,"a wait does not follow its own ring");
        }
        if(const auto b=done(w);!b.empty())return b;
    }
    /* A ring that was idle while the others issued more than half a cycle of fences. */
    for(const uint64_t gap:{uint64_t(1)<<31,(uint64_t(1)<<32)-2,(uint64_t(1)<<32)-1,(uint64_t(1)<<32)+5}) {
        World w(2,9,m);
        w.submit(job(1,1,5));w.run();
        w.issued+=gap;w.submit(job(0,0,5));w.run();
        w.submit(job(1,1,5));
        if(const auto b=done(w);!b.empty())return b;
    }
    for(const Irq irq:{Normal,Late,Missed})for(const unsigned rings:{1u,2u,4u})for(const unsigned boundary:{0u,5u}) {
        /* Saturation: a desktop, five programs of two queues, producers and consumers that share a buffer across queues and
         * processes, and one job whose manifest is incomplete. */
        World w(rings,uint64_t(UINT32_MAX)-20,m);
        w.irq=irq;
        for(unsigned round=0;round<6;++round) {
            for(unsigned o=0;o<6;++o) {
                Job j=job(o,2*o+(round&1),7+13*o,boundary,{4*((o+1)%6)},{4*o});
                if(round==3 && o==2)j.manifest=false;
                w.submit(j);
            }
            for(unsigned i=0;i<20;++i)w.step();
        }
        if(const auto b=done(w);!b.empty())return b;
    }
    {
        /* One indivisible job of four seconds: no hang, never left in the middle; the desktop waits for it. */
        World w(2,0,m);
        const size_t kernel=w.submit(job(1,1,40000));
        for(unsigned i=0;i<100;++i)w.step();
        const size_t frame=w.submit(job(0,0,10));
        const unsigned switches=w.switches;
        while(w.broken.empty() && !w.jobs[kernel].passed) {
            w.step();
            w.check(w.jobs[kernel].passed || w.switches==switches,"the CP left an indivisible job");
        }
        w.check(!w.jobs[frame].ran,"the desktop ran inside it");
        if(const auto b=done(w);!b.empty())return b;
    }
    {
        /* Two programs, one with jobs ten times as long: the same service, the switches not counted. */
        World w(4,0,m);
        for(unsigned i=0;i<30;++i)w.submit(job(1,1,300,5));
        for(unsigned i=0;i<300;++i)w.submit(job(2,2,30,5));
        for(unsigned i=0;i<15000 && w.broken.empty();++i)w.step();
        const uint64_t a=w.served[1],b=w.served[2];
        w.check((a>b?a-b:b-a)<=2*Ahead,"unequal service");
        w.check(a+b==w.busy && w.switches>10,"service is not the time the CP ran jobs");
        ++worlds;
        if(!w.broken.empty())return w.broken;
    }
    {
        /* A desktop that is never idle: the others get their turn after Patience. */
        World w(2,0,m);
        const size_t app=w.submit(job(1,1,40,5));
        for(unsigned i=0;i<4000 && w.broken.empty();++i) {if(!w.work(0))w.submit(job(0,0,50,0));w.step();}
        w.check(w.jobs[app].state==Done,"a program starved behind the desktop");
        if(const auto b=done(w);!b.empty())return b;
    }
    for(const unsigned rings:{1u,2u,4u})for(const bool closing:{false,true})for(const bool refuse:{false,true}) {
        /* A hang with a sibling queue, another program and the desktop at work; the guilty program may leave at the same moment. */
        World w(rings,uint64_t(UINT32_MAX)-1,m);
        const size_t guilty=w.submit(job(1,2,50,5,{},{4})),chained=w.submit(job(1,2,5)),sibling=w.submit(job(1,3,5,0,{},{5}));
        const size_t other=w.submit(job(2,4,5,0,{},{8}));
        for(unsigned i=0;i<2000 && w.jobs[guilty].ran<8;++i)w.step();
        w.hung=true;
        const size_t frame=w.submit(job(0,0,5));
        if(closing)w.exit(1);
        for(unsigned i=0;i<300 && w.broken.empty();++i)w.step();
        while(w.switching && w.inside)w.step();
        /* A CP that is in another program's job by now has nobody to blame for it. */
        const bool there=!w.jobs[guilty].passed && w.current==unsigned(w.jobs[guilty].ring);
        w.recover(there,refuse);
        w.run();
        if(there && !refuse) {
            w.check(w.jobs[guilty].state==Discarded && w.jobs[chained].state==Discarded,"the guilty queue went on");
            w.check(w.jobs[sibling].state==(closing?Discarded:Done),"a sibling queue lost its job");
        }
        w.check(w.jobs[other].state==(refuse && w.jobs[other].state!=Done?Discarded:Done),"another program lost its job");
        w.check(refuse || w.jobs[frame].state==Done,"the desktop lost its frame");
        if(const auto b=done(w);!b.empty())return b;
    }
    for(const unsigned rings:{1u,2u,4u}) {
        /* Nobody's fault: every job runs again, in fence order on each ring, though the desktop would go first. */
        World w(rings,uint64_t(UINT32_MAX)-1,m);
        const size_t app=w.submit(job(1,1,50,5)),frame=w.submit(job(0,0,50));
        for(unsigned i=0;i<20;++i)w.step();
        w.recover(false);
        w.run();
        w.check(w.jobs[app].state==Done && w.jobs[frame].state==Done,"a replay lost a job");
        if(const auto b=done(w);!b.empty())return b;
    }
    {
        /* A program leaves with work on the GPU: its memory lives until that work is done. */
        World w(2,0,m);
        const size_t last=w.submit(job(1,1,60,5,{},{4}));
        for(unsigned i=0;i<20;++i)w.step();
        w.exit(1);
        w.check(w.buffers[4].live || w.jobs[last].state==Done,"the CP uses freed memory");
        w.run();w.exit(1);
        w.check(!w.buffers[4].live,"memory never freed");
        if(const auto b=done(w);!b.empty())return b;
    }
    {
        /* Sleep waits for the switch, too; a fault while the GPU is off reads no register. */
        World w(2,0,m);
        w.irq=Late;
        w.submit(job(1,1,5));
        for(unsigned i=0;i<500 && w.broken.empty();++i) {w.step();if(w.sleep())break;}
        w.check(!w.powered,"never asleep");
        w.recover(false);
        w.check(!w.reads,"a register read without power");
        w.wake();w.submit(job(1,1,5));
        if(const auto b=done(w);!b.empty())return b;
    }
    return {};
}
}
int main()
{
    if(const auto broken=run(None);!broken.empty()) {std::fprintf(stderr,"the model breaks its own rule: %s\n",broken.c_str());return 1;}
    const unsigned clean=worlds;
    for(unsigned m=1;m<Mutants;++m) {
        const auto broken=run(Mutant(m));
        if(broken.empty()) {std::fprintf(stderr,"not seen: %s\n",names[m]);return 1;}
        std::printf("seen: %s (%s)\n",names[m],broken.c_str());
    }
    std::printf("PASS: ring model (not the driver): %u worlds of 1, 2 and 4 rings, every two-ring completion order across the wrap, late and "
                "missed switch interrupts, long indivisible jobs, equal service, hang, exit, sleep and refused replay; %u broken rules seen\n",
                clean,unsigned(Mutants)-1);
    return 0;
}
