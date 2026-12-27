/* SPDX-License-Identifier: MIT */
/* host-test: NativeAdrenoMemory.cpp NativeAdrenoSmmuMemory.cpp NativeAdrenoVm.cpp NativeAdrenoRing.cpp NativeAdrenoSubmit.cpp */
/* What each queue of the shared ring is owed when the ring is reset, with the real ring, VM and submit object (test_ringworld.h):
 * finished work never runs again, waiting work runs once, and only the job the CP stood in can run a second time, which the plan
 * says and which happens once. One client's failed ring commit costs nobody else a job. test_replay.cpp has the whole recovery
 * around it, test_a830fence.cpp the waiters' race with a completion, test_ringmodel.cpp the switches of a ring there is not yet. */
#include "test_ringworld.h"
#include <cstdio>
#include <memory>

static std::unique_ptr<RingWorld> world(bool timed=true) {return std::make_unique<RingWorld>(timed);}
enum : uint32_t {A=3,B=7,C=9};

/* A's first queue hangs. Its second queue and B lose nothing, and what A put behind the hung job on that queue never runs. */
static void siblingQueues()
{
    auto w=world();
    const uint32_t before=w->job(B),hung=w->job(A,0),sibling=w->job(A,1),behind=w->job(A,0),other=w->job(B);
    w->finish(before);
    CHECK(w->begin()==hung);
    const auto plan=w->recover(true);
    CHECK(plan.culprit_fence==hung && plan.culprit_context==RingWorld::contextOf(A) && plan.replay_jobs==2 && !plan.rerun);
    CHECK(w->done()==hung && w->wait(sibling)==kIOReturnTimeout && w->wait(other)==kIOReturnTimeout);
    CHECK(w->wait(hung)==NativeAdrenoAbiFenceDiscarded && w->wait(behind)==NativeAdrenoAbiFenceDiscarded);
    w->finish(w->ring.lastSubmitted());
    CHECK(!w->wait(before) && !w->wait(sibling) && !w->wait(other) && w->runs(before)==1 && w->runs(sibling)==1 && w->runs(other)==1);
    CHECK(!w->submit.retireCompleted() && !w->submit.outstanding());
    const uint32_t next=w->job(A,0);   /* the queue itself goes on */
    w->finish(next);
    CHECK(!w->wait(next));
}
/* A leaves with a job in flight behind B's: no reset until the CP stands in the dead job, and then B's next job runs once. */
static void exitInFlight()
{
    auto w=world();
    const uint32_t running=w->job(B),dead=w->job(A),later=w->job(B);
    CHECK(w->begin()==running && w->submit.cancelContext(RingWorld::contextOf(A)) && !w->submit.hasCancelledJobs());
    w->end();
    CHECK(w->begin()==dead && w->submit.hasCancelledJobs());
    const auto plan=w->recover(false);
    CHECK(!plan.culprit_fence && plan.replay_jobs==1 && plan.first_replay==later && !plan.rerun);
    w->finish(later);
    CHECK(!w->wait(running) && w->wait(dead)==NativeAdrenoAbiFenceDiscarded && !w->wait(later));
    CHECK(w->runs(running)==1 && w->runs(later)==1 && !w->submit.hasCancelledJobs());
}
/* The job in front ends after the gate closed and before the GPU stops. It is done, not replayed. Whether the next one had begun is
 * read from the CP's stamps; without them it may have. */
static void endsAsResetBegins()
{
    for(const bool timed:{true,false})for(const bool begun:{false,true}) {
        auto w=world(timed);
        const uint32_t first=w->job(A),ending=w->job(A),next=w->job(B),last=w->job(C);
        w->finish(first);
        CHECK(w->begin()==ending);
        const auto plan=w->recover(false,[&] {
            w->end();
            CHECK(!w->submit.retireCompleted() && w->submit.outstanding()==3);   /* the late interrupt: the plan owns retirement now */
            if(begun)CHECK(w->begin()==next);
        });
        CHECK(plan.done==ending && plan.retired==1 && plan.restart==ending && plan.replay_jobs==2 && plan.first_replay==next);
        CHECK(plan.rerun==(begun || !timed?next:0) && w->submit.stats().reruns==(begun || !timed));
        CHECK(!w->submit.retireCompleted() && w->submit.outstanding()==2 && w->wait(next)==kIOReturnTimeout);
        w->finish(last);
        CHECK(!w->wait(ending) && !w->wait(next) && !w->wait(last));
        CHECK(w->runs(first)==1 && w->runs(ending)==1 && w->runs(next)==1+begun && w->runs(last)==1);
    }
}
/* The doorbell write of C's job is lost for good. C has its error; A's and B's jobs are intact and go on. */
static void lostCommit()
{
    for(const bool consumed:{false,true})for(const bool ended:{false,true}) {
        if(ended && !consumed)continue;
        auto w=world();
        const uint32_t running=w->job(A),waiting=w->job(B);
        CHECK(w->begin()==running);
        w->dropWptr=true;w->consumedAnyway=consumed;
        CHECK(!w->job(C,0,kIOReturnIOError));
        CHECK(w->submit.poisoned() && w->ring.lastSubmitted()==waiting);
        CHECK(!w->job(A,0,kIOReturnNotReady));   /* nothing goes in before the recovery */
        const auto plan=w->recover(false,[&] {
            if(!consumed)return;
            w->end();w->begin();w->end();
            w->begin();                          /* the CP saw the doorbell after all: it runs the job nobody has a fence for */
            if(ended)w->end();
        });
        CHECK(plan.mode==NativeAdrenoSubmitPlanReplay && !plan.fallback && !plan.failed && !plan.culprit_fence);
        CHECK(plan.replay_jobs==(consumed?0u:2u) && plan.rerun==(consumed?0u:running) && w->done()==(consumed?waiting:0u));
        CHECK(!w->submit.poisoned() && !w->ring.poisoned() && w->submit.outstanding()==(consumed?0u:2u));
        w->finish(waiting);
        CHECK(!w->wait(running) && !w->wait(waiting) && w->runs(running)==(consumed?1u:2u) && w->runs(waiting)==1);
        const uint32_t next=w->job(C);
        CHECK(next==waiting+1 && w->wait(next)==kIOReturnTimeout);   /* the number the lost job had is a new job's: not done yet */
        w->finish(next);
        CHECK(!w->wait(next) && !w->submit.retireCompleted() && !w->submit.outstanding());
    }
}
/* The driver's own failure, twice with the same job in front: it runs again once, then it is given up, and the others go on. */
static void sameJobTwice()
{
    auto w=world();
    const uint32_t bad=w->job(A),good=w->job(B);
    CHECK(w->begin()==bad);
    auto plan=w->recover(false);
    CHECK(plan.rerun==bad && plan.replay_jobs==2 && !plan.failed);
    CHECK(w->begin()==bad);
    plan=w->recover(false);
    CHECK(!plan.rerun && plan.failed==1 && plan.replay_jobs==1 && plan.first_replay==good && !plan.culprit_fence);
    w->finish(good);
    CHECK(w->wait(bad)==NativeAdrenoAbiFenceDiscarded && !w->wait(good) && w->runs(good)==1);
    /* A job that was only in the way of somebody's cancelled one is not given up. */
    w=world();
    const uint32_t innocent=w->job(B),dead=w->job(A),rest=w->job(C);
    CHECK(w->begin()==innocent && w->recover(false).rerun==innocent && w->begin()==innocent);
    CHECK(w->submit.cancelContext(RingWorld::contextOf(A)));
    plan=w->recover(false);
    CHECK(plan.rerun==innocent && plan.failed==1 && plan.replay_jobs==2);
    w->finish(rest);
    CHECK(!w->wait(innocent) && w->wait(dead)==NativeAdrenoAbiFenceDiscarded && !w->wait(rest));
}

int main()
{
    siblingQueues();
    exitInFlight();
    endsAsResetBegins();
    lostCommit();
    sameJobTwice();
    std::puts("PASS: ring recovery per queue: 5 cases (a hung queue and its siblings, a client gone in flight, a job that ends as the "
              "reset begins, a lost ring commit, the same job in front twice)");
}
