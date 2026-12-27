/* SPDX-License-Identifier: MIT */
/* The clusters' DRAM vote (Sm8750BandwidthVotes.h) against a clock that the test moves and a transport that can refuse.
 * Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, drivers/soc/gpu/tests/bandwidth-votes.cpp. */
#include "../../PianoA830/adreno830/platform/sm8750/Sm8750BandwidthVotes.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

static std::atomic<int> failures;
#define CHECK(x) do {if(!(x)) {std::printf("%s:%d: %s\n",__func__,__LINE__,#x);++failures;}} while(0)

struct Port;
using Votes=Sm8750ClusterVotes<Port,2>;
struct Port {
    std::atomic<uint64_t> clock{1000};                 /* ms */
    std::atomic<uint32_t> needs[2]{};
    std::atomic<bool> soon{false};
    std::atomic<uint64_t> later{UINT64_MAX};
    std::atomic<unsigned> woken{0};
    std::vector<uint32_t> sent;                        /* under sending */
    std::atomic<int> refusal{0};
    std::mutex state,sending;
    uint64_t now() const {return clock;}
    uint64_t ticks(uint32_t ms) const {return ms;}
    void lock() {state.lock();}
    void unlock() {state.unlock();}
    void sendLock() {sending.lock();}
    void sendUnlock() {sending.unlock();}
    uint32_t peak(unsigned user) const {return needs[user];}
    int send(uint32_t peak) {if(!refusal)sent.push_back(peak);return refusal;}
    void enter() {soon=true;}
    void enterAt(uint64_t at) {later=at;}
    void cancel() {later=UINT64_MAX;}
};
enum : uint32_t {Lowest=Sm8750BandwidthLowestPeak,Window=Votes::WindowMs,Hold=Votes::HoldMs};

struct Rig {
    Port port;
    Votes votes{port};
    void run()
    {
        uint64_t at=port.later;
        const bool due=at<=port.clock && port.later.compare_exchange_strong(at,UINT64_MAX);
        if(port.soon.exchange(false) || due) {++port.woken;votes.settle();}
    }
    void pass(unsigned ms) {for(;ms;--ms) {++port.clock;run();}}
    void need(unsigned user,uint32_t peak) {port.needs[user]=peak;votes.need();}
    uint32_t sent() {return votes.report().sent;}
    /* Both clusters at their lowest. */
    Rig()
    {
        port.needs[0]=port.needs[1]=Lowest;
        votes.need();run();
        CHECK(port.sent.empty());                      /* not started: the boot's vote stands */
        CHECK(votes.withdraw(Votes::NotStarted,false) && !votes.settle() && sent()==Lowest);
        port.sent.clear();port.woken=0;
    }
};

__attribute__((noinline)) static void steps()                                    /* sun-v2.dtsi qcom_memlat; 35d51dd3: the top steps ask for the most */
{
    CHECK(Sm8750ClusterMemoryKbps(0,384000)==547*4000 && Sm8750ClusterMemoryKbps(0,748800)==547*4000);
    CHECK(Sm8750ClusterMemoryKbps(0,748801)==1353*4000 && Sm8750ClusterMemoryKbps(0,3072000)==3686*4000);
    CHECK(Sm8750ClusterMemoryKbps(0,3532800)==4761*4000 && Sm8750ClusterMemoryKbps(1,3513600)==4224*4000);
    CHECK(Sm8750ClusterMemoryKbps(1,4320000)==4761*4000);
    const Sm8750BandwidthRate users[]={{3280896,4257792},{0,5836800},{8755200,2188800}};     /* the panel, storage, Wi-Fi */
    CHECK((Sm8750BandwidthSum(users)==Sm8750BandwidthRate{12036096,5836800}));
    const Sm8750BandwidthRate most[]={{UINT32_MAX,1},{1,0}};
    CHECK((Sm8750BandwidthSum(most)==Sm8750BandwidthRate{UINT32_MAX,1}));
}
__attribute__((noinline)) static void moreOnceItLasts()
{
    auto q=std::make_unique<Rig>();
    q->need(1,3187*4000);
    q->pass(Window-1);
    CHECK(q->port.sent.empty() && !q->votes.settle() && q->port.sent.empty());
    q->pass(1);
    CHECK(q->port.sent.size()==1 && q->sent()==3187*4000);
    /* Dips shorter than the wait, and the same step again, wake and send nothing. */
    q->port.woken=0;
    for(unsigned i=0;i<50;++i) {q->need(1,Lowest);q->pass(8);q->need(1,3187*4000);q->need(1,3187*4000);q->pass(8);}
    CHECK(q->port.sent.size()==1 && !q->port.woken);
    /* Less, by the most that lasted while waiting; then the rest. */
    q->need(1,Lowest);q->pass(Hold/2);
    q->need(0,2092*4000);q->pass(Window);
    q->need(0,3686*4000);q->pass(1);
    q->need(0,Lowest);q->pass(Hold/2);
    CHECK(q->port.sent.size()==2 && q->sent()==2092*4000);
    q->pass(Hold+1);
    CHECK(q->port.sent.size()==3 && q->sent()==Lowest);
    q->port.woken=0;
    q->pass(100*Hold);
    CHECK(!q->port.woken);                              /* an idle system has no timer of this */
}
/* An idle desktop: a cluster is fast for 2 ms at a time. */
__attribute__((noinline)) static void bursts()
{
    auto q=std::make_unique<Rig>();
    for(unsigned i=0;i<100;++i) {q->need(0,3187*4000);q->pass(2);q->need(0,Lowest);q->pass(98);}
    CHECK(q->port.sent.empty() && !q->port.woken);
    q->need(0,3187*4000);q->pass(20);
    CHECK(q->port.sent.size()==1 && q->sent()==3187*4000 && q->port.woken==1);
    for(unsigned i=0;i<Hold/10+1;++i) {q->need(0,Lowest);q->pass(8);q->need(0,3187*4000);q->pass(2);}
    CHECK(q->port.sent.size()==2 && q->sent()==Lowest);
}
/* A drop right after a rise that lasted does not put the rise off. */
__attribute__((noinline)) static void riseThenDrop()
{
    auto q=std::make_unique<Rig>();
    q->need(0,3686*4000);q->port.clock+=Window;q->need(0,Lowest);
    q->run();
    CHECK(q->port.sent.size()==1 && q->sent()==3686*4000);
    q->pass(Hold);
    CHECK(q->port.sent.size()==2 && q->sent()==Lowest);
}
__attribute__((noinline)) static void refused()
{
    auto q=std::make_unique<Rig>();
    q->port.refusal=5;
    q->need(0,2092*4000);q->pass(Window);
    CHECK(q->port.sent.empty() && q->votes.report().failed==1 && q->votes.report().error==5);
    q->port.refusal=0;
    q->need(1,1353*4000);                               /* a word that changes nothing leaves that to come */
    q->pass(Hold);
    CHECK(q->port.sent.size()==1 && q->sent()==2092*4000 && !q->votes.report().error);
}
__attribute__((noinline)) static void sleepAndHeat()
{
    auto q=std::make_unique<Rig>();
    q->need(1,4761*4000);q->pass(Window);
    CHECK(q->votes.withdraw(Votes::Heat,true) && !q->votes.settle() && !q->sent());     /* at once, without the hold */
    CHECK(q->votes.withdraw(Votes::Sleep,true)==false);
    const size_t before=q->port.sent.size();
    q->need(0,1353*4000);q->pass(3*Hold);
    CHECK(!q->votes.withdraw(Votes::Heat,false) && q->port.sent.size()==before);       /* still asleep */
    q->need(1,Lowest);
    CHECK(q->votes.withdraw(Votes::Sleep,false) && !q->votes.settle() && q->sent()==1353*4000);
    q->port.refusal=5;                                  /* a sleep whose withdrawal the transport refused: until it is taken */
    CHECK(q->votes.withdraw(Votes::Sleep,true) && q->votes.settle()==5);
    q->port.refusal=0;q->pass(Hold);
    CHECK(!q->sent());
}
/* However the reports and the sender meet, the vote covers the last need once it lasted, and is that need in the end. */
__attribute__((noinline)) static void together()
{
    auto q=std::make_unique<Rig>();
    std::atomic<bool> over{false};
    std::thread sender([&] {while(!over)q->run();});
    std::thread cluster[2];
    for(unsigned round=0;round<200;++round) {
        for(unsigned d=0;d<2;++d)cluster[d]=std::thread([&,d] {
            for(unsigned i=0;i<200;++i)q->need(d,(547+(i*(d+3)+round)%7*600)*4000);
        });
        for(auto &t:cluster)t.join();
        const uint32_t most=std::max(q->port.needs[0].load(),q->port.needs[1].load());
        q->port.clock+=Window;
        CHECK(!q->votes.settle() && q->sent()>=most);
        q->port.clock+=2*Hold;
        CHECK(!q->votes.settle() && q->sent()>=most);
        q->port.clock+=2*Hold;
        CHECK(!q->votes.settle() && q->sent()==most);
    }
    over=true;sender.join();
}

int main()
{
    steps();moreOnceItLasts();bursts();riseThenDrop();refused();sleepAndHeat();together();
    if(!failures)std::puts("PASS: the clusters' DRAM vote: steps, window, hold, refusal, sleep, heat, 200 threaded rounds");
    return failures!=0;
}
