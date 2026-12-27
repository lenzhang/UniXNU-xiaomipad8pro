/* SPDX-License-Identifier: MIT */
/* What one queue's fault does to the others (NativeAdrenoSubmit over A830Rings): sibling queues of one connection and of several, with
 * the client's exit, a timeout, a switch that does not end, a late completion and a lost doorbell in between. Every fence gets one answer
 * and keeps it, nothing a job uses is let go while the GPU can reach it, and nobody else's result changes. After the sister project's
 * drivers/soc/gpu/tests/gpu-device.cpp.
 * host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp A830Rings.cpp NativeAdrenoSubmit.cpp Adreno830Status.cpp tests/A830HostSched.cpp */
#include "SubmitRig.h"
#include <algorithm>
#include <random>

namespace {
/* One connection, two queues; another connection; the desktop. The first queue hangs the GPU. */
void siblings()
{
    SubmitRig rig;
    rig.hangAt(1);
    const uint32_t bad=rig.job(1,0,1),behind=rig.job(1,0,2),sibling=rig.job(1,1,3),sibling2=rig.job(1,1,4),other=rig.job(2,0,5);
    rig.cp.run();
    /* A shader without an end lets the CP go nowhere, so everybody waits for the recovery, and keeps what it uses. */
    CHECK(rig.open(bad) && rig.open(sibling) && rig.open(other) && rig.object.deviceReferences()==rig.idle+5);
    CHECK(rig.submit->standing()==bad);
    const auto done=rig.recover(true);
    CHECK(done.culprit_fence==bad && done.culprit_context==101 && done.culprit_range==1 && done.culprit_queue==0);
    CHECK(done.skipped==2 && done.siblings==0 && done.others==1);   /* the sibling's jobs were still in line */
    CHECK(rig.gone(bad) && rig.gone(behind) && rig.open(sibling));
    const uint32_t next=rig.job(1,0,6);                /* the queue itself goes on, too */
    rig.cp.run();
    CHECK(rig.ok(other) && rig.ok(sibling) && rig.ok(sibling2) && rig.ok(next) && rig.gone(bad) && rig.gone(behind));
    CHECK(!rig.ran(1) && !rig.ran(2) && rig.ran(3)==1 && rig.ran(4)==1 && rig.ran(5)==1 && rig.settled());
}

/* On one ring: the sibling's job is there already, behind the one that hangs. */
void sameRing()
{
    SubmitRig rig;
    rig.hangAt(1);
    const uint32_t bad=rig.job(1,0,1),sibling=rig.job(1,3,2),desktop=rig.job(0,0,3);
    rig.cp.run();
    CHECK(rig.ok(desktop));
    const auto done=rig.recover(true);
    CHECK(done.culprit_fence==bad && done.siblings==1 && done.skipped==1);
    rig.cp.run();
    CHECK(rig.gone(bad) && rig.ok(sibling) && rig.ran(2)==1 && rig.settled());
}

/* The GPU does not come back from a switch: the job it is in is to blame, those that asked for the switch are not. */
void openSwitch()
{
    SubmitRig rig;
    const uint32_t early=rig.job(1,0,1);
    rig.cp.run();
    rig.hangAt(2);
    const uint32_t bad=rig.job(1,0,2);
    rig.cp.run();
    rig.cp.slow_switch=true;
    const uint32_t desktop=rig.job(0,0,3),app=rig.job(2,1,4);
    rig.cp.run();
    CHECK(!rig.cp.rings.overdue(a830Now()) && rig.cp.rings.overdue(a830Now()+A830Rings::SwitchNs) && rig.open(desktop));
    const auto done=rig.recover(true);
    CHECK(done.culprit_fence==bad && done.others==2);
    rig.cp.run();
    CHECK(rig.ok(early) && rig.gone(bad) && rig.ok(desktop) && rig.ok(app));
    CHECK(rig.ran(1)==1 && rig.ran(3)==1 && rig.ran(4)==1 && rig.settled());
}

/* The job ends after the hang was reported and before the GPU stopped: it is over once, as itself, and nobody is given up. */
void late()
{
    SubmitRig rig;
    rig.cp.pause_at=SubmitRig::Tag+1;
    const uint32_t slow=rig.job(1,0,1);
    CHECK(!rig.cp.step() && rig.open(slow));
    CHECK(!rig.submit->halt() && rig.cp.step() && rig.ok(slow));
    NativeAdrenoSubmitRewind out;
    CHECK(!rig.submit->rewind(true,&out) && !out.culprit_fence && !out.skipped);
    rig.cp.recover();
    rig.submit->resume();
    CHECK(rig.ok(slow) && rig.ran(1)==1 && rig.settled());
    /* The same without anybody asking in between: the rewind finds it. */
    rig.cp.pause_at=SubmitRig::Tag+2;
    const uint32_t again=rig.job(1,0,2);
    CHECK(!rig.cp.step() && !rig.submit->halt() && rig.cp.step());
    CHECK(!rig.submit->rewind(true,&out) && !out.culprit_fence && out.retired==1);
    rig.cp.recover();
    rig.submit->resume();
    CHECK(rig.ok(again) && rig.ran(2)==1 && rig.settled());
}

/* The write pointer never reaches the GPU. Nobody's job is at fault: all run, and the one the GPU stands in at both of two such
 * recoveries is given up, for it can be what stops it. */
void lostDoorbell()
{
    SubmitRig rig;
    rig.cp.drops=~0u;
    const uint32_t a=rig.job(1,0,1);
    const uint32_t b=rig.job(2,0,2);
    CHECK(rig.cp.rings.failed() && rig.open(a) && rig.open(b));
    auto done=rig.recover(false);
    CHECK(!done.culprit_fence && !done.skipped);
    rig.cp.run();
    CHECK(rig.ok(a) && rig.ok(b) && rig.ran(1)==1 && rig.ran(2)==1 && rig.settled());
    rig.hangAt(3);
    const uint32_t c=rig.job(1,0,3),d=rig.job(1,1,4);
    rig.cp.run();
    done=rig.recover(false);
    CHECK(!done.culprit_fence && done.rerun==c && done.siblings+done.others==2 && rig.open(c));
    rig.hangAt(3);
    rig.cp.run();
    done=rig.recover(false);
    CHECK(done.culprit_fence==c && rig.gone(c));
    rig.cp.run();
    CHECK(rig.ok(d) && rig.settled());
}

/* A client goes while its job runs. The job ends like any other as long as others have work; only when it is all that is left, and does
 * not end, a recovery ends it, and what comes in the meantime waits for that. */
void leaves()
{
    SubmitRig rig;
    rig.cp.pause_at=SubmitRig::Tag+1;
    const uint32_t runs=rig.job(1,0,1),second=rig.job(1,1,2),never=rig.job(1,0,3);
    CHECK(!rig.cp.step());
    CHECK(rig.submit->cancelContext(101));             /* two are on a ring */
    /* The third is over with the two before it: a client reads its fences as one sequence. */
    CHECK(rig.open(runs) && rig.open(second) && rig.open(never) && rig.object.deviceReferences()==rig.idle+3);
    CHECK(!rig.submit->hasCancelledJobs());
    rig.cp.run();
    CHECK(rig.ran(1)==1 && rig.ran(2)==1 && rig.gone(never) && !rig.ran(3) && rig.settled());

    rig.cp.lasts[SubmitRig::Tag+4]=UINT64_C(60000000000);
    rig.job(1,0,4);
    CHECK(!rig.cp.step() && rig.submit->cancelContext(101));
    const uint32_t other=rig.job(2,0,5);
    CHECK(rig.submit->tick() && rig.submit->tick());   /* somebody else has work: no reset */
    for(unsigned i=0;i<100 && rig.open(other);++i)if(!rig.cp.stepped())rig.cp.pass(1000000);
    CHECK(rig.ok(other) && rig.submit->hasCancelledJobs()==false);
    for(unsigned i=0;i<4;++i)if(!rig.cp.stepped())rig.cp.pass(1000000);   /* the CP goes back to it */
    CHECK((!rig.submit->tick() || !rig.submit->tick()) && rig.submit->hasCancelledJobs());   /* now it is alone, and does not end */
    const uint32_t waits=rig.job(2,0,6);
    rig.cp.run();
    CHECK(rig.open(waits) && !rig.ran(6));
    const auto done=rig.recover(false);
    CHECK(!done.culprit_fence && !done.rerun);
    rig.cp.run();
    CHECK(rig.ok(waits) && rig.ran(6)==1 && !rig.ran(4) && rig.settled() && !rig.submit->hasCancelledJobs());
}

/* A live program's shader is alone on the GPU, and nobody else asks for a turn. Every second it has to make room for a moment: one that
 * only takes long does, one without an end does not, and that is the time out. */
void endless()
{
    SubmitRig rig;
    rig.cp.lasts[SubmitRig::Tag+1]=UINT64_C(50000000);
    const uint32_t slow=rig.job(1,0,1);
    CHECK(!rig.cp.step() && rig.submit->tick() && rig.submit->tick());
    const unsigned changes=rig.cp.changes;
    rig.cp.work();
    CHECK(rig.ok(slow) && rig.cp.changes==changes+2 && !rig.cp.rings.overdue(UINT64_MAX) && rig.settled());

    rig.hangAt(2);
    const uint32_t bad=rig.job(1,0,2),behind=rig.job(1,0,3),sibling=rig.job(1,1,4);
    rig.cp.run();
    CHECK(rig.submit->tick() && !rig.cp.rings.overdue(UINT64_MAX) && rig.submit->tick());
    rig.cp.run();
    CHECK(rig.open(bad) && rig.cp.rings.overdue(a830Now()+A830Rings::SwitchNs) && rig.submit->standing()==bad);
    CHECK(rig.recover(true).culprit_fence==bad);
    rig.cp.run();
    CHECK(rig.gone(bad) && rig.gone(behind) && rig.ok(sibling) && rig.settled());
}

/* Whoever waits for a job that is given up begins only when all that job waited for is over. */
void dependents()
{
    SubmitRig rig;
    rig.cp.lasts[SubmitRig::Tag+1]=50000000;
    const uint32_t writer=rig.job(1,0,1);
    CHECK(!rig.cp.step());
    const uint32_t middle=rig.job(2,0,2,nullptr,{writer}),reader=rig.job(3,0,3,nullptr,{middle});
    CHECK(rig.submit->cancelContext(102));             /* it stays until the writer is over */
    CHECK(rig.open(middle));
    rig.cp.work();
    CHECK(rig.ok(writer) && rig.gone(middle) && !rig.ran(2) && rig.ok(reader) && rig.settled());
    /* The reader lives. */
    rig.cp.lasts[SubmitRig::Tag+4]=50000000;
    const uint32_t w=rig.job(1,0,4);
    CHECK(!rig.cp.step());
    const uint32_t m=rig.job(2,0,5,nullptr,{w}),r=rig.job(3,0,6,nullptr,{m});
    CHECK(rig.submit->cancelContext(102));
    for(unsigned i=0;i<20 && rig.open(w);++i) {rig.cp.stepped();CHECK(!rig.open(w) || !rig.ran(6));}
    rig.cp.work();
    CHECK(rig.ok(w) && rig.gone(m) && rig.ok(r) && rig.ran(6)==1 && rig.settled());
}

/* Many runs of everything at once against what each client may expect. */
void any(unsigned runs)
{
    std::mt19937 random(1227);
    unsigned hangs=0,exits=0,drops=0;
    for(unsigned run=0;run<runs;++run) {
        SubmitRig rig;
        struct Job {uint32_t context,queue,n,fence;IOReturn answer;std::vector<size_t> after;};
        std::vector<Job> jobs;
        std::map<std::pair<uint32_t,uint32_t>,bool> blamed;   /* queues that had a job given up */
        bool closed[4]={};
        uint32_t n=0;
        const auto look=[&] {
            for(Job &job:jobs) {
                const IOReturn now=rig.result(job.fence);
                CHECK(job.answer==kIOReturnTimeout || now==job.answer);   /* one answer, and it stays */
                if(now==job.answer)continue;
                job.answer=now;
                if(now==kIOReturnSuccess)CHECK(rig.ran(job.n)>=1);
                else CHECK(now==NativeAdrenoAbiFenceDiscarded && (closed[job.context] || blamed[{job.context,job.queue}]));
                for(const size_t before:job.after)CHECK(rig.result(jobs[before].fence)!=kIOReturnTimeout);
                for(const Job &earlier:jobs)
                    if(earlier.context==job.context && earlier.queue==job.queue && earlier.fence<job.fence)
                        CHECK(rig.result(earlier.fence)!=kIOReturnTimeout);
            }
            /* Nothing is let go early: every job without an answer still holds its object. */
            const size_t left=size_t(std::count_if(jobs.begin(),jobs.end(),[](const Job &job) {return job.answer==kIOReturnTimeout;}));
            CHECK(rig.object.deviceReferences()>=rig.idle+left);
        };
        const auto recover=[&](bool blame) {
            const auto done=rig.recover(blame);
            for(const Job &job:jobs)if(done.culprit_fence==job.fence)blamed[{job.context,job.queue}]=true;
            hangs+=done.culprit_fence!=0;
        };
        for(unsigned step=0;step<120 && n+1<SubmitRig::Jobs;++step) {
            const unsigned what=random()%20;
            if(what<9) {
                const uint32_t context=random()%4,queue=random()%3;
                if(closed[context])continue;
                Job job{context,queue,++n,0,kIOReturnTimeout,{}};
                std::vector<uint32_t> after;
                if(!jobs.empty() && random()%3==0) {
                    const size_t before=jobs.size()-1-random()%std::min<size_t>(jobs.size(),6);
                    job.after.push_back(before);after.push_back(jobs[before].fence);
                }
                if(random()%8==0)rig.cp.lasts[SubmitRig::Tag+job.n]=random()%5000000;
                const IOReturn status=rig.trySubmit(context,queue,job.n,&job.fence,nullptr,after);
                if(status) {CHECK(status==kIOReturnBusy || status==NativeAdrenoSubmitRetry);continue;}
                jobs.push_back(job);
            } else if(what<16) {
                for(unsigned i=random()%4;i;--i)if(!rig.cp.stepped())rig.cp.pass(100000);
            } else if(what==16 && !jobs.empty()) {     /* a hang, found after a while */
                rig.hangAt(jobs.back().n);
                for(unsigned i=0;i<8;++i)if(!rig.cp.stepped())rig.cp.pass(1000000);
                recover(true);
            } else if(what==17) {                      /* a switch that does not end */
                rig.cp.slow_switch=true;
                for(unsigned i=0;i<4;++i)if(!rig.cp.stepped())rig.cp.pass(1000000);
                if(random()%2)recover(true);
                rig.cp.slow_switch=false;
            } else if(what==18) {
                rig.cp.drops=1+random()%400;++drops;
                rig.cp.run();
                if(rig.cp.rings.failed())recover(false);
                rig.cp.drops=0;
            } else if(random()%3==0) {
                const uint32_t context=1+random()%3;
                if(closed[context])continue;
                closed[context]=true;++exits;
                (void)rig.submit->cancelContext(100+context);
            }
            look();
        }
        rig.cp.work();
        look();
        for(const Job &job:jobs)CHECK(job.answer!=kIOReturnTimeout);
        /* Whoever never hung and stayed got all its results. */
        for(const Job &job:jobs)if(!closed[job.context] && !blamed[{job.context,job.queue}])CHECK(job.answer==kIOReturnSuccess);
        CHECK(rig.settled());
    }
    std::printf("%u runs: %u hangs, %u exits, %u lost doorbells\n",runs,hangs,exits,drops);
}
}

int main(int argc,char **argv)
{
    const std::pair<const char *,void (*)()> parts[]={{"siblings",siblings},{"sameRing",sameRing},{"openSwitch",openSwitch},{"late",late},
        {"lostDoorbell",lostDoorbell},{"leaves",leaves},{"endless",endless},{"dependents",dependents},{"any",[] {any(40);}}};
    for(const auto &[name,part]:parts)if(argc<2 || !std::strcmp(argv[1],name))part();
    if(argc>2 && !std::strcmp(argv[1],"many"))any(unsigned(std::atoi(argv[2])));
    std::printf("PASS: a queue's fault stays its own: siblings on one connection and several, exit, timeout, open switch, late completion, "
                "lost doorbell; one answer per fence, no reference let go early\n");
    return 0;
}
