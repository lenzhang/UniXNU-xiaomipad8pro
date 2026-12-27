/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoDispatch.h"
#include "NativeAdrenoFenceSeq.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using Dispatch=NativeAdrenoDispatch<76>;

struct Fixture {
    Dispatch dispatch;
    int tasks[4]{};
    Dispatch::Connection a{&tasks[0]},b{&tasks[1]},c{&tasks[2]},display{&tasks[3]};
    uint32_t issued=0;
    uint64_t now=1000;
    Dispatch::Request *woken=nullptr;

    Fixture() {dispatch.setOwner(display.task);dispatch.setPeriod(1000000/120);}
    void append(Dispatch::Request &request)
    {
        woken=nullptr;
        dispatch.append(request,now,[&](auto *next) {woken=next;});
    }
    Dispatch::Turn turn(Dispatch::Request &request,bool reserve=true)
    {
        return dispatch.select(request,reserve);
    }
    uint32_t publish(Dispatch::Request &request,uint32_t publishDelay=8)
    {
        assert(turn(request)==Dispatch::Publish);
        issued=NativeAdrenoNextFence(issued);
        now+=publishDelay;
        dispatch.finish(issued,false,now);
        return issued;
    }
    uint32_t submit(Dispatch::Connection &connection)
    {
        Dispatch::Request request{&connection};
        append(request);
        return publish(request);
    }
    void complete(uint32_t fence,uint32_t us=200,uint32_t queue=UINT32_MAX,uint32_t framing=100)
    {
        assert(dispatch.retire(fence,[&](uint32_t,bool) {return Dispatch::Timing{us,queue,framing};}));
    }
    void train(Dispatch::Connection &connection,uint32_t service=200) {complete(submit(connection),service);}
    NativeAdrenoDispatchStats stats()
    {
        NativeAdrenoDispatchStats result;
        dispatch.snapshot(result);
        return result;
    }
};

static void coldStart()
{
    Fixture f;
    const uint32_t cold=f.dispatch.estimateUs(f.a);
    assert(cold==f.dispatch.budgetUs());
    const uint32_t first=f.submit(f.a);
    Dispatch::Request second{&f.b};
    f.append(second);
    assert(f.dispatch.outstandingUs()==cold && f.turn(second)==Dispatch::WaitBudget);
    for(unsigned i=0;i<10;++i)assert(f.turn(second,false)==Dispatch::WaitBudget);
    assert(f.stats().throttled==0);
    f.dispatch.recordBudgetPark(second,100,120);
    f.dispatch.recordBudgetPark(second,130,160);
    assert(f.stats().throttled==1 && f.stats().throttle_wait.count==0);
    f.complete(first);
    assert(f.dispatch.estimateUs(f.a)==300);
    f.publish(second);
    const auto stats=f.stats();
    assert(stats.throttled==1 && stats.throttle_wait.count==1 && stats.throttle_wait.total==50);
    assert(stats.estimated_us==cold && stats.actual_us==300 && stats.over.count==1);
}

static void pipelineAndOvertake()
{
    Fixture f;
    f.train(f.display,650);
    f.train(f.a);
    for(unsigned i=0;i<5;++i)f.submit(f.a);
    assert(f.dispatch.depth()==5 && f.dispatch.outstandingUs()==1500);
    Dispatch::Request preparing{&f.a},display{&f.display};
    f.append(preparing);
    assert(f.turn(preparing,false)==Dispatch::Publish && f.dispatch.next()==&preparing);
    f.append(display);
    assert(f.turn(preparing)==Dispatch::Wait);
    const uint32_t ahead=uint32_t(f.dispatch.outstandingUs());
    const uint32_t flip=f.publish(display);
    assert(ahead<=f.dispatch.budgetUs());
    f.publish(preparing);
    f.complete(flip,200,ahead);
    const auto stats=f.stats();
    assert(stats.throttled==0 && stats.overtakes==1 && stats.depths[4]==1 && stats.depths[5]==1);
    assert(stats.display_publish.count==1 && stats.display_publish.max==8);
    assert(stats.display_start.count==1 && stats.display_start.max==ahead+8);
    assert(stats.display_start.percentile(50)==ahead+8 && stats.display_start.percentile(95)==ahead+8);
}

static void longJobs()
{
    Fixture f;
    f.train(f.display,650);
    for(unsigned i=0;i<24;++i)f.train(f.a,i%2?100:4900);
    assert(f.dispatch.estimateUs(f.a)==5000);
    // A smaller run of uploads and then a wall-clock idle gap must retain the high sample.
    for(unsigned i=0;i<20;++i)f.train(f.a,100);
    f.now+=10000000;
    const uint32_t longFence=f.submit(f.a);
    Dispatch::Request waiting{&f.a},display{&f.display};
    f.append(waiting);
    assert(f.turn(waiting)==Dispatch::WaitBudget);
    f.append(display);
    assert(f.dispatch.outstandingUs()==5000 && f.dispatch.outstandingUs()<=f.dispatch.budgetUs());
    const auto flip=f.publish(display);
    assert(f.turn(waiting)==Dispatch::WaitBudget);
    f.complete(longFence,4900);
    f.complete(flip,650,5000);
    assert(f.stats().display_start.max==5008);
    f.publish(waiting);
    f.complete(f.issued,100);
    for(unsigned i=1;i<a830cptiming::Slots;++i) {
        assert(f.dispatch.estimateUs(f.a)==5000);
        f.train(f.a,100);
    }
    assert(f.dispatch.estimateUs(f.a)==200);
}

static void overrun()
{
    Fixture f;
    f.train(f.display);
    f.train(f.a,100);
    const uint32_t first=f.submit(f.a);
    const uint32_t second=f.submit(f.a);
    f.submit(f.a);
    f.complete(first,3900); // Unseen longer job. Its sample raises the next two charges immediately.
    assert(f.dispatch.estimateUs(f.a)==4000 && f.dispatch.outstandingUs()==8000);
    Dispatch::Request waiting{&f.a};
    f.append(waiting);
    assert(f.turn(waiting)==Dispatch::WaitBudget);
    f.complete(second,100);
    assert(f.dispatch.outstandingUs()==4000 && f.dispatch.estimateUs(f.a)==4000);
    assert(f.stats().under.count==1 && f.stats().under.max==3800);
    assert(f.turn(waiting)==Dispatch::WaitBudget);
    f.complete(f.issued,100);
    f.publish(waiting);
}

static void manyConnections()
{
    Fixture f;
    f.train(f.display,844);
    Dispatch::Connection clients[25];
    for(auto &connection:clients)f.train(connection,400);
    assert(f.dispatch.budgetUs()==6000);
    for(unsigned i=0;i<12;++i) {
        f.submit(clients[i]);
        assert(f.dispatch.outstandingUs()==500*(i+1) && f.dispatch.outstandingUs()<=6000);
    }
    Dispatch::Request waits[13]{};
    for(unsigned i=0;i<13;++i) {
        waits[i].connection=&clients[12+i];
        f.append(waits[i]);
        assert(f.turn(waits[i],false)!=Dispatch::Publish);
    }
    Dispatch::Request display{&f.display};
    f.append(display);
    const auto flip=f.publish(display);
    assert(f.dispatch.outstandingUs()==6000);
    const auto before=f.stats().actual_us;
    assert(f.dispatch.retire(flip,[&](uint32_t seq,bool display_wait) {
        assert(display_wait==(seq==flip));
        return seq==flip?Dispatch::Timing{844,6000}:Dispatch::Timing{400};
    }));
    const auto after=f.stats();
    assert(after.actual_us-before==6000+944 && after.display_start.max==6008 && !after.ordinary_us);
    for(auto &request:waits)assert(f.dispatch.remove(request));
}

static void ordinaryTurns(unsigned clients)
{
    Fixture f;
    f.train(f.display);
    f.train(f.a);
    f.train(f.b);
    if(clients==3)f.train(f.c);
    f.submit(f.a); // A gets a head start. B and C still get a first turn.
    Dispatch::Request a1{&f.a},a2{&f.a},b{&f.b},c{&f.c};
    f.append(a1);
    f.append(a2);
    f.append(b);
    if(clients==3)f.append(c);
    for(unsigned i=0;i<20;++i) {
        f.publish(b);
        f.append(b);
        if(clients==3) {
            f.publish(c);
            f.append(c);
        }
        auto &first=i%2?a2:a1;
        auto &second=i%2?a1:a2;
        assert(f.turn(second)==Dispatch::Wait);
        f.publish(first);
        f.complete(f.issued);
        f.append(first);
    }
    assert(f.dispatch.remove(a1) && f.dispatch.remove(a2) && f.dispatch.remove(b));
    if(clients==3)assert(f.dispatch.remove(c));
}

static void firstTurnWhenFull()
{
    Fixture f;
    f.train(f.display);
    f.train(f.b,f.dispatch.budgetUs()-100);
    f.train(f.a);
    // B has the older turn and needs the entire budget.
    const auto work=f.submit(f.a);
    Dispatch::Request a{&f.a},b{&f.b};
    f.append(a);
    f.append(b);
    assert(f.turn(a)==Dispatch::Wait);
    assert(f.turn(b)==Dispatch::WaitBudget);
    f.complete(work);
    f.publish(b);
    assert(f.turn(a)==Dispatch::WaitBudget);
}

static void displayBurst()
{
    Fixture f;
    f.train(f.display);
    f.train(f.a,900);
    uint32_t oldest=0;
    for(unsigned i=0;i<6;++i) {
        const auto issued=f.submit(f.a);
        if(!i)oldest=issued;
    }
    Dispatch::Request a{&f.a},d{&f.display},later{&f.display};
    f.append(a);
    f.append(d);
    f.append(later);
    assert(f.turn(d)==Dispatch::Publish && !f.dispatch.next());
    assert(f.turn(later)==Dispatch::Wait);
    f.dispatch.finish(0,true,f.now);
    for(unsigned i=0;i<Dispatch::DisplayBurst;++i) {
        f.publish(i%2?later:d);
        f.append(i%2?later:d);
    }
    f.publish(d); // Already promised an ordinary turn, but its time has not freed.
    f.complete(oldest,900);
    assert(f.turn(later)==Dispatch::Wait && f.dispatch.next()==&a);
    f.publish(a);
    f.publish(later);
    assert(f.stats().fair==1 && f.stats().throttled==0);
}

static void appendWakesNewWinner()
{
    Fixture f;
    f.train(f.display);
    f.train(f.b,9000);
    f.train(f.a);
    f.submit(f.a);
    f.b.clock_us=f.a.clock_us; // Equal use, and B has the older turn.
    Dispatch::Request ordinary{&f.a},display{&f.display},oversized{&f.b};
    f.append(ordinary);
    f.append(display);
    for(unsigned i=0;i<Dispatch::DisplayBurst;++i) {
        f.publish(display);
        f.append(display);
    }
    assert(f.woken==&ordinary && f.turn(display)==Dispatch::Wait);
    const auto generation=f.dispatch.generation();
    f.append(oversized);
    assert(f.dispatch.generation()==generation+1 && f.woken==&display);
    f.publish(display);
    assert(f.dispatch.remove(ordinary) && f.dispatch.remove(oversized));
}

static void refreshAndDisplayReserve()
{
    Fixture f;
    f.train(f.display,3800);
    f.train(f.a,700);
    f.dispatch.setPeriod(1000000/60);
    f.submit(f.a);
    f.submit(f.a);
    Dispatch::Request reserved{&f.a};
    f.append(reserved);
    assert(f.turn(reserved)==Dispatch::Publish);
    const uint32_t budget=f.dispatch.budgetUs();
    assert(budget==Dispatch::FastestPeriodUs-3900);
    f.dispatch.setPeriod(1000000/144); // Change while both queued work and a reservation are live.
    assert(f.stats().refresh_us==1000000/144 && f.dispatch.budgetUs()==budget);
    f.issued=NativeAdrenoNextFence(f.issued);
    f.dispatch.finish(f.issued,false,f.now);
    assert(f.dispatch.outstandingUs()==2400);
    Dispatch::Request waiting{&f.a};
    f.append(waiting);
    assert(f.turn(waiting)==Dispatch::WaitBudget);
    f.complete(f.submit(f.display),7000);
    assert(f.dispatch.budgetUs()==0 && f.dispatch.depth()==0);
    const auto lone=f.publish(waiting);
    Dispatch::Request cold{&f.b};
    f.append(cold);
    assert(f.dispatch.depth()==1 && f.turn(cold)==Dispatch::WaitBudget);
    f.complete(lone,700);
    f.publish(cold);
}

static void oversizedAndFraming()
{
    Fixture f;
    f.train(f.display,3100);
    f.train(f.b,200);
    f.train(f.a,4900); // A new long sample exceeds all available slack.
    Dispatch::Request tooLarge{&f.a},fits{&f.b},display{&f.display};
    f.append(tooLarge);
    const uint32_t charge=f.dispatch.estimateUs(f.a);
    assert(charge>f.dispatch.budgetUs());
    assert(!f.dispatch.depth() && f.turn(tooLarge,false)==Dispatch::Publish);
    f.append(display);
    const auto firstFlip=f.publish(display);
    const auto oversized=f.publish(tooLarge); // Immediately after a queued display publication.
    f.append(fits);
    assert(f.dispatch.depth()==1 && f.dispatch.outstandingUs()==charge && f.turn(fits)==Dispatch::WaitBudget);
    f.append(display);
    const auto delayedFlip=f.publish(display);
    assert(f.dispatch.depth()==1 && f.turn(fits)==Dispatch::WaitBudget);
    f.complete(firstFlip,3100);
    assert(f.turn(fits)==Dispatch::WaitBudget);
    f.complete(oversized,4900);
    assert(!f.dispatch.depth() && f.dispatch.next()==&fits);
    f.complete(delayedFlip,3100,charge);
    // The display queued behind exactly one oversized job.
    assert(f.stats().display_start.max==charge+8);
    const auto first=f.publish(fits);
    const auto second=f.submit(f.b);
    f.complete(first,200,UINT32_MAX,500);
    assert(f.dispatch.budgetUs()==Dispatch::FastestPeriodUs-3100-500);
    assert(f.dispatch.outstandingUs()==700 && f.dispatch.estimateUs(f.b)==700);
    assert(f.dispatch.estimateUs(f.a)==5400);
    f.complete(second,200,5000,UINT32_MAX); // Backlog time is display telemetry only.
    assert(f.dispatch.estimateUs(f.b)==700);
}

static void oversizedFairness()
{
    Fixture f;
    f.train(f.display,3100);
    f.train(f.b);
    f.train(f.a,9000);
    Dispatch::Request small[]={{&f.b},{&f.b},{&f.b},{&f.b}},oversized{&f.a},display{&f.display},newcomer{&f.c};
    for(auto &request:small)f.append(request);
    f.append(oversized);
    f.append(display);
    uint32_t previousFlip=0;
    for(unsigned i=0;i<Dispatch::DisplayBurst;++i) {
        previousFlip=f.publish(display);
        f.append(display);
    }
    const auto loneSmall=f.publish(small[0]); // The older small connection gets its turn once.
    f.append(small[0]);
    f.a.clock_us=f.b.clock_us; // Equal use, and the oversized one has the older turn.
    f.append(newcomer);
    f.complete(previousFlip,3100);
    // Simulate the longest drain in publication count. Display can keep
    // filling the ledger, but these flips are all behind the lone small job.
    constexpr unsigned maxFlips=2*76;
    for(unsigned i=0;i<maxFlips;++i) {
        assert(f.turn(small[1])==Dispatch::Wait);
        f.publish(display);
        f.append(display);
    }
    assert(f.turn(display)==Dispatch::WaitLedger);
    f.complete(loneSmall);
    assert(f.dispatch.next()==&oversized && f.turn(display)==Dispatch::Wait);
    const auto big=f.publish(oversized);
    assert(f.dispatch.depth()==1 && f.dispatch.outstandingUs()==9100);
    assert(f.turn(small[1])==Dispatch::Wait && f.turn(newcomer)==Dispatch::Wait);
    f.complete(big,9000);
    assert(f.stats().fair==2 && f.stats().display==1+Dispatch::DisplayBurst+maxFlips);
    assert(f.dispatch.remove(display) && f.dispatch.remove(newcomer));
    for(auto &request:small)assert(f.dispatch.remove(request));
}

static void rollover()
{
    Fixture f;
    f.train(f.display);
    f.train(f.a);
    f.issued=UINT32_MAX-2;
    const uint32_t first=f.submit(f.a);
    assert(f.submit(f.a)==UINT32_MAX && f.submit(f.a)==1);
    uint32_t seen[3]{};
    unsigned i=0;
    assert(f.dispatch.retire(1,[&](uint32_t seq,bool) {
        seen[i++]=seq;
        return Dispatch::Timing{200};
    }));
    assert(i==3 && seen[0]==first && seen[1]==UINT32_MAX && seen[2]==1 && !f.dispatch.depth());
}

static void connectionDeath()
{
    Fixture f;
    f.train(f.display);
    f.train(f.a);
    const uint32_t first=f.submit(f.a);
    const uint32_t second=f.submit(f.a);
    Dispatch::Request parked{&f.a};
    f.append(parked);
    unsigned wakes=0;
    f.dispatch.wakeConnection(f.a,[&](auto *p) {assert(p==&parked);++wakes;});
    assert(wakes==1 && f.dispatch.remove(parked));
    f.dispatch.detach(f.a);
    f.a=Dispatch::Connection{&f.tasks[0]}; // Storage reused by another connection, after free.
    assert(f.dispatch.depth()==2 && f.dispatch.outstandingUs()==600);
    f.complete(first,9000);
    assert(f.a.service.max==0 && f.dispatch.depth()==1 && f.dispatch.outstandingUs()==300);
    f.complete(second);
    f.submit(f.a);
}

static void recovery()
{
    Fixture f;
    f.train(f.display);
    f.train(f.a);
    f.train(f.b);
    const uint32_t culprit=f.submit(f.a);
    const uint32_t survivor=f.submit(f.b);
    const uint32_t cancelled=f.submit(f.a);
    const uint32_t tail=f.submit(f.b);
    Dispatch::Request preReset{&f.b},queued{&f.a};
    f.append(preReset);
    assert(f.turn(preReset)==Dispatch::Publish);
    f.dispatch.pause();
    f.append(queued);
    assert(f.turn(queued)==Dispatch::Wait && !f.dispatch.next());
    assert(!f.dispatch.retire(culprit,[](uint32_t,bool) {assert(false);return Dispatch::Timing{};}));
    f.dispatch.resume(culprit); // The reset skips only the culprit. Original seqnos remain in order.
    // The publisher's receipt can arrive after reopening. Its reservation spans the reset.
    f.issued=NativeAdrenoNextFence(f.issued);
    f.dispatch.finish(f.issued,false,f.now);
    assert(f.dispatch.depth()==4 && f.dispatch.outstandingUs()==1200);
    unsigned samples=0;
    for(auto fence : {survivor,cancelled,tail,f.issued}) {
        assert(f.dispatch.retire(fence,[&](uint32_t,bool) {++samples;return Dispatch::Timing{1};}));
    }
    assert(samples==0 && f.stats().untimed==5 && f.dispatch.estimateUs(f.a)==300 && f.dispatch.estimateUs(f.b)==300);
    assert(f.dispatch.depth()==0 && f.dispatch.outstandingUs()==0);
    f.publish(queued);
    f.dispatch.pause();
    f.dispatch.resume(f.issued); // A discard-all restart passes every old fence.
    assert(f.dispatch.depth()==0 && !f.dispatch.next());
}

static void replayLedgerCapacity()
{
    NativeAdrenoDispatch<2> dispatch;
    decltype(dispatch)::Connection connection;
    decltype(dispatch)::Request request{&connection};
    auto wake=[](auto *) {};
    auto publish=[&](uint32_t fence) {
        dispatch.append(request,fence,wake);
        assert(dispatch.select(request)==decltype(dispatch)::Publish);
        dispatch.finish(fence,false,fence);
    };
    publish(1);
    publish(2);
    dispatch.pause();
    dispatch.resume(0); // A survivor and a cancelled NOP are still ahead of the completed fence.
    publish(3);
    publish(4); // Both underlying submit slots can now be used in successive recoveries.
    publish(5);
    dispatch.append(request,6,wake);
    assert(dispatch.select(request)==decltype(dispatch)::WaitLedger);
    assert(dispatch.depth()==5 && !dispatch.next());
    unsigned retired=0;
    auto sample=[&](uint32_t fence,bool) {
        assert(fence>=3);
        ++retired;
        return decltype(dispatch)::Timing{};
    };
    assert(dispatch.retire(1,sample) && dispatch.next()==&request);
    assert(dispatch.select(request)==decltype(dispatch)::Publish);
    dispatch.finish(6,false,6);
    assert(dispatch.retire(6,sample) && retired==4);
    assert(!dispatch.depth() && !dispatch.outstandingUs());
}

static void handoff()
{
    Fixture f;
    f.dispatch.setOwner(nullptr);
    f.submit(f.a);
    Dispatch::Request earlier{&f.a},later{&f.display};
    f.append(earlier);
    f.append(later);
    assert(f.turn(later)==Dispatch::Wait);
    f.publish(earlier);
    const uint32_t display=f.publish(later);
    assert(f.dispatch.depth()==3);
    f.dispatch.setOwner(f.display.task);
    assert(f.dispatch.depth()==2);
    Dispatch::Request waiting{&f.a};
    f.append(waiting);
    assert(f.turn(waiting)==Dispatch::WaitBudget);
    f.dispatch.setOwner(f.a.task);
    assert(f.dispatch.depth()==1 && f.dispatch.next()==&waiting);
    assert(f.turn(waiting)==Dispatch::Publish);
    f.dispatch.setOwner(nullptr);
    f.issued=NativeAdrenoNextFence(f.issued);
    f.dispatch.finish(f.issued,false,f.now);
    assert(f.dispatch.depth()==4);
    f.complete(display);
    assert(f.dispatch.depth()==1);
    f.complete(f.issued);
    assert(f.dispatch.depth()==0);
}

int main()
{
    coldStart();
    pipelineAndOvertake();
    longJobs();
    overrun();
    manyConnections();
    ordinaryTurns(2);
    ordinaryTurns(3);
    firstTurnWhenFull();
    displayBurst();
    appendWakesNewWinner();
    refreshAndDisplayReserve();
    oversizedAndFraming();
    oversizedFairness();
    rollover();
    connectionDeath();
    recovery();
    replayLedgerCapacity();
    handoff();
    std::puts("PASS: dispatch 18 cases for time admission, display reserve, windowed charges, fairness, wakeups, rollover, death, recovery and handoff");
}
