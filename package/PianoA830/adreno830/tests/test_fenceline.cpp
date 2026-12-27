/* SPDX-License-Identifier: MIT */
/* host-test: NativeAdrenoFenceLine.h
 * The fences of the ABI over several rings (NativeAdrenoFenceLine.h) against a plain model: what waits for a ring has not passed, a later
 * fence on one ring says nothing about an earlier one on another, the low-water mark stops at the oldest that is unfinished, and a
 * recovery that writes a ring's number anew ends nobody's wait. */
#include "NativeAdrenoFenceLine.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <random>
#include <thread>

static unsigned gChecks;
#define CHECK(x) do {++gChecks;if(!(x)) {std::printf("FAIL %s:%d %s\n",__FILE__,__LINE__,#x);std::exit(1);}} while(0)

struct Rings {
    uint32_t word[4]={};
    explicit Rings(NativeAdrenoFenceLine &line) {for(unsigned i=0;i<4;++i)line.bind(i,&word[i]);}
};

static void outOfOrder()
{
    NativeAdrenoFenceLine line;Rings rings(line);
    CHECK(!line.passed(0) && !line.passed(1) && line.lowWater()==0);
    const uint32_t a=line.issue(),b=line.issue(),c=line.issue();
    CHECK(a==1 && b==2 && c==3 && line.lastSubmitted()==3 && line.issuedFence(3) && !line.issuedFence(4) && !line.issuedFence(0));
    /* c runs and ends on another ring while a runs and b waits. */
    line.placed(a,1,1);line.placed(c,0,1);
    __atomic_store_n(&rings.word[0],1u,__ATOMIC_RELEASE);
    CHECK(line.passed(c) && !line.passed(b) && !line.passed(a) && line.lowWater()==0);
    /* b follows a job of a higher fence on ring 0: the ring's own numbers keep them apart. */
    line.placed(b,0,2);
    CHECK(!line.passed(b));
    unsigned ring=9;uint32_t number=0;
    CHECK(line.on(b,&ring,&number) && ring==0 && number==2 && !line.on(c,&ring,&number));
    __atomic_store_n(&rings.word[1],1u,__ATOMIC_RELEASE);
    CHECK(line.passed(a) && line.lowWater()==a);
    __atomic_store_n(&rings.word[0],2u,__ATOMIC_RELEASE);
    CHECK(line.passed(b) && line.lowWater()==c);
}

static void recovery()
{
    NativeAdrenoFenceLine line;Rings rings(line);
    const uint32_t passed=line.issue(),skipped=line.issue(),kept=line.issue();
    line.placed(passed,2,1);line.placed(skipped,2,2);line.placed(kept,3,1);
    __atomic_store_n(&rings.word[2],1u,__ATOMIC_RELEASE);
    line.settle();
    line.done(skipped);
    line.waiting(kept);
    /* The restart writes the numbers given last, as NativeAdrenoRing::recover does. */
    __atomic_store_n(&rings.word[2],2u,__ATOMIC_RELEASE);__atomic_store_n(&rings.word[3],1u,__ATOMIC_RELEASE);
    CHECK(line.passed(passed) && line.passed(skipped) && !line.passed(kept) && line.lowWater()==skipped);
    line.placed(kept,1,1);
    CHECK(!line.passed(kept));
    __atomic_store_n(&rings.word[1],1u,__ATOMIC_RELEASE);
    CHECK(line.passed(kept) && line.lowWater()==kept);
}

static void wrap()
{
    NativeAdrenoFenceLine line;Rings rings(line);
    line.seed(0xfffffffeull);
    const uint64_t last=line.issue(),first=line.issue();
    CHECK(last==UINT32_MAX && first==0x100000001ull && line.issuedSequence()==first);
    CHECK(line.issuedFence(UINT32_MAX) && line.issuedFence(1) && !line.issuedFence(0) && line.lowWater()==0xfffffffeu);
    CHECK(line.newestPassed()==0xfffffffeu);   /* 0 is no fence that passed */
    line.done(last);
    CHECK(line.newestPassed()==UINT32_MAX);
    CHECK(line.lowWater()==UINT32_MAX && line.passed(UINT32_MAX) && !line.passed(1) && line.passedAt(last) && !line.passedAt(first));
    line.done(first);
    CHECK(line.lowWater()==1 && line.passedSequence()==first);
    /* The number of a ring wraps at 28 bits of the entry. */
    const uint64_t x=line.issue();
    line.placed(x,0,0x10000001u);
    __atomic_store_n(&rings.word[0],0x10000000u,__ATOMIC_RELEASE);
    CHECK(!line.passed(uint32_t(x)));
    __atomic_store_n(&rings.word[0],0x10000001u,__ATOMIC_RELEASE);
    CHECK(line.passed(uint32_t(x)));
}

/* One job stays on its ring while the others go once around the 32 bits, and the next one gets its number. */
static void longJob()
{
    NativeAdrenoFenceLine line;Rings rings(line);
    const uint64_t old=line.issue();
    line.placed(old,1,1);
    CHECK(old==1 && !line.stretched());
    line.skip(0x3fffffffull);
    CHECK(!line.stretched() && line.lowWater()==0);
    line.skip(0x40000000ull);
    CHECK(line.stretched());                           /* 32 bits still tell; the page's quarter range does not */
    line.skip(0x90000000ull);
    /* Further back than half the range: no neighbour of the others' fences, and still the oldest. */
    CHECK(line.stretched() && line.lowWater()==0x90000000u && line.passedSequence()==0 && line.open(1) && !line.passed(1) && !line.passedAt(1));
    line.skip(0x100000000ull);
    const uint64_t young=line.issue();
    CHECK(young==0x100000001ull && uint32_t(young)==uint32_t(old));
    line.placed(young,0,1);
    __atomic_store_n(&rings.word[0],1u,__ATOMIC_RELEASE);
    CHECK(line.passedAt(young) && !line.passedAt(old) && line.passedSequence()==0 && line.lowWater()==1);
    CHECK(line.open(1) && !line.passed(1));            /* who has 32 bits hears no before both are over */
    line.done(young);
    CHECK(!line.passedAt(old) && line.open(1));        /* and what ends one ends one */
    __atomic_store_n(&rings.word[1],1u,__ATOMIC_RELEASE);
    CHECK(line.passedAt(old) && line.passed(1) && !line.open(1) && line.passedSequence()==young && !line.stretched());
}

static void full()
{
    NativeAdrenoFenceLine line;Rings rings(line);
    for(unsigned i=0;i<NativeAdrenoFenceLine::Entries;++i)CHECK(line.issue()==i+1);
    CHECK(!line.issue() && line.lastSubmitted()==NativeAdrenoFenceLine::Entries);
    line.placed(7,0,1);
    __atomic_store_n(&rings.word[0],1u,__ATOMIC_RELEASE);
    CHECK(line.issue()==NativeAdrenoFenceLine::Entries+1);   /* what passed makes room */
    CHECK(line.passed(7) && line.lowWater()==0 && line.newestPassed()==7);
}

/* Random runs against a map from fence to whether it is over. */
static void model()
{
    std::mt19937 random(1227);
    for(unsigned run=0;run<20;++run) {
        NativeAdrenoFenceLine line;Rings rings(line);
        struct State {int ring;uint32_t number;bool over;};
        std::map<uint32_t,State> jobs;
        uint32_t given[4]={};
        for(unsigned step=0;step<400;++step) {
            const unsigned what=random()%10;
            if(what<4) {if(const uint32_t fence=line.issue())jobs[fence]={-1,0,false};}
            else if(what<7) {
                const unsigned ring=random()%4;
                for(auto &[fence,job]:jobs)if(!job.over && job.ring<0 && random()%3==0) {
                    job.ring=int(ring);job.number=++given[ring];
                    line.placed(fence,ring,job.number);
                    break;
                }
            } else if(what<9) {
                const unsigned ring=random()%4;
                if(rings.word[ring]!=given[ring])++rings.word[ring];
                for(auto &[fence,job]:jobs)if(job.ring==int(ring) && job.number==rings.word[ring])job.over=true;
            } else if(random()%8==0) {
                line.settle();
                for(auto &[fence,job]:jobs)if(!job.over && job.ring>=0) {
                    if(random()%2) {line.done(fence);job.over=true;}
                    else {line.waiting(fence);job.ring=-1;}
                }
                for(unsigned i=0;i<4;++i)rings.word[i]=given[i];
            }
            uint32_t low=0,newest=0;bool holds=true;
            for(const auto &[fence,job]:jobs) {
                CHECK(line.passed(fence)==job.over);
                if(job.over)newest=fence;
                holds&=job.over;
                if(holds)low=fence;
            }
            CHECK(line.lowWater()==low && line.newestPassed()==newest);
        }
    }
}

/* Readers without a lock while the CP ends jobs and recoveries move them: a fence is only over once its job said so. */
static void readers()
{
    NativeAdrenoFenceLine line;Rings rings(line);
    static std::atomic<uint8_t> over[1u<<16];
    std::atomic<bool> stop{false};
    std::atomic<unsigned> looks{0};
    std::atomic<uint32_t> published{0};
    std::thread reader[2];
    for(auto &thread:reader)thread=std::thread([&] {
        uint32_t last=0;
        while(!stop.load(std::memory_order_acquire)) {
            const uint32_t newest=published.load(std::memory_order_acquire);
            for(uint32_t fence=newest>8?newest-8:1;fence<=newest;++fence)
                if(line.passed(fence) && !over[fence].load(std::memory_order_acquire))std::abort();
            const uint32_t low=line.lowWater();
            if(low<last)std::abort();
            last=low;
            looks.fetch_add(1,std::memory_order_relaxed);
        }
    });
    uint32_t given=0;
    for(unsigned i=0;i<20000;++i) {
        const uint32_t fence=line.issue();
        published.store(fence,std::memory_order_release);
        line.placed(fence,1,++given);
        if(i%5==0) {   /* a recovery: back to wait, the ring's number written anew, another ring */
            line.settle();line.waiting(fence);
            __atomic_store_n(&rings.word[1],given,__ATOMIC_RELEASE);
            line.placed(fence,2,i/5+1);
            over[fence].store(1,std::memory_order_release);
            __atomic_store_n(&rings.word[2],i/5+1,__ATOMIC_RELEASE);
        } else {
            over[fence].store(1,std::memory_order_release);
            __atomic_store_n(&rings.word[1],given,__ATOMIC_RELEASE);
        }
    }
    while(looks.load()<100)std::this_thread::yield();
    stop.store(true,std::memory_order_release);
    for(auto &thread:reader)thread.join();
    CHECK(line.lowWater()==20000);
}

int main()
{
    outOfOrder();recovery();wrap();longJob();full();model();readers();
    std::printf("PASS: fence line: jobs of four rings pass in any order, a waiting job has not passed, the low-water mark, recoveries, "
                "both wraps, a job the others go once around, lock-free readers (%u checks)\n",gChecks);
    return 0;
}
