/* SPDX-License-Identifier: MIT */
/* The GPU's clock against the CPU's (A830Clock.h) through the real ring: what the CP is asked, the quickest of four answers, a CP that
 * does not answer, and what GetTimestamp says afterwards: at the counter's own rate where mach time runs at 24 MHz, over its 48-bit
 * rollover, and after a wake at which the counter started over.
 * host-test: NativeAdrenoRing.cpp */
#include "XnuMemoryFixture.h"
#include "A830Clock.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)

/* Mach time as an installed Piano kernel counts it (baseline 0042: 24 MHz). */
static uint64_t mach=UINT64_C(5000000000);
uint64_t a830Now(void) {return mach;}
uint64_t a830NsToAbs(uint64_t ns) {return ns*3/125;}
uint64_t a830AbsToNs(uint64_t abs) {return abs*125/3;}

namespace {
constexpr uint64_t kSlotIova=0x3027f8,kSecond=24000000,kWrap=UINT64_C(1)<<48;
uint32_t ringMem[8192],memptrs[1024];
uint64_t slot;
struct Cp {
    double zero=0;                        /* mach time at which the counter was 0 */
    std::vector<uint64_t> delays{1000};   /* mach ticks until the store lands, per request */
    unsigned asked=0;
    uint32_t wptr=0,thread=0;
    bool silent=false;
    uint64_t due=0,value=0;
    uint64_t counter(uint64_t at) const {return uint64_t((double(at)-zero)*0.8)&(kWrap-1);}   /* 19.2 of 24 MHz */
} cp;
/* The CP reads the packets between the two pointers. The store lands half its delay before the CPU can see it. */
int write32(void *,uint32_t reg,uint32_t value)
{
    if(reg!=A8XX_CP_RB_WPTR)return 0;
    for(uint32_t i=cp.wptr;i!=value;) {
        const uint32_t header=ringMem[i],n=header&0x3fff;
        CHECK((header>>28)==7);
        const uint32_t op=(header>>16)&0x7f;
        if(op==A8XX_PM4_CP_THREAD_CONTROL)cp.thread=ringMem[(i+1)&8191];
        else {
            CHECK(op==0x3e && n==3 && ringMem[(i+1)&8191]==(0x8e7u|2u<<18|1u<<30) && ringMem[(i+2)&8191]==uint32_t(kSlotIova) &&
                  !ringMem[(i+3)&8191] && cp.thread==A8XX_CP_THREAD_BR);
            const uint64_t delay=cp.delays[cp.asked++%cp.delays.size()];
            cp.due=cp.silent?UINT64_MAX:mach+delay;cp.value=cp.counter(mach+delay/2);
        }
        i=(i+1+n)&8191;
    }
    cp.wptr=memptrs[0]=value;
    return 0;
}
int read32(void *,uint32_t,uint32_t *value) {*value=0;return 0;}
int barrier(void *) {return 0;}
/* A look at the clock takes 10 ticks; the CPU sees the store when it is due. */
uint64_t look()
{
    mach+=10;
    if(cp.due && mach>=cp.due) {slot=cp.value;cp.due=0;}
    return mach;
}
uint64_t apart(uint64_t a,uint64_t b) {const uint64_t d=(a-b)&(kWrap-1);return d>kWrap/2?kWrap-d:d;}
}

int main()
{
    NativeAdrenoRing ring;
    const NativeAdrenoRingIo io{nullptr,write32,read32,barrier,nullptr,nullptr,nullptr};
    const NativeAdrenoRingCache wc{nullptr,nullptr,nullptr};
    CHECK(ring.attach(&io,&wc,ringMem,sizeof ringMem,0x200000,memptrs,sizeof memptrs,0x300000)==kIOReturnSuccess);
    A830GpuClock clock;
    uint64_t ticks=1;
    CHECK(!clock.paired() && clock.read(&ticks)==kIOReturnNotReady && clock.read(nullptr)==kIOReturnBadArgument);
    /* The counter is behind mach time by a base of its own: an equal base would hide a wrong source. */
    cp.zero=double(mach)-100.0*kSecond;
    cp.delays={9000,400,7000,12000};
    A830ClockPair pair{};
    CHECK(a830PairClocks(ring,&slot,kSlotIova,a830NsToAbs(10000000),look,&pair)==kIOReturnSuccess);
    CHECK(cp.asked==A830ClockTries && cp.thread==A8XX_CP_THREAD_BOTH && ring.lastSubmitted()==0);
    CHECK(apart(pair.gpu,cp.counter(pair.cpu))<=20);   /* the 400-tick answer: within its look */
    clock.set(pair);
    /* A program's timestamp and the time it asks for: 50 s after the pair, less than 2 us apart. 5/4 of it was 10 s. */
    mach+=50*kSecond;
    CHECK(clock.read(&ticks)==kIOReturnSuccess && apart(ticks,cp.counter(mach))<=38);
    /* The counter rolls over between the pair and the question. */
    cp.zero=double(mach)-(double(kWrap)-19200000.0)*1.25;
    CHECK(a830PairClocks(ring,&slot,kSlotIova,a830NsToAbs(10000000),look,&pair)==kIOReturnSuccess && pair.gpu>kWrap-20000000);
    clock.set(pair);
    mach+=2*kSecond;
    CHECK(clock.read(&ticks)==kIOReturnSuccess && ticks<20000000 && apart(ticks,cp.counter(mach))<=38);
    /* A wake: the counter started over. The old pair would say seconds; the new one is right before a job can follow. */
    cp.zero=double(mach)-1000;
    CHECK(clock.read(&ticks)==kIOReturnSuccess && apart(ticks,cp.counter(mach))>19000000);
    CHECK(a830PairClocks(ring,&slot,kSlotIova,a830NsToAbs(10000000),look,&pair)==kIOReturnSuccess);
    clock.set(pair);
    CHECK(clock.read(&ticks)==kIOReturnSuccess && apart(ticks,cp.counter(mach))<=38);
    /* Slow answers: one patience bounds the whole pairing (a wake does not wait four), the quickest answer kept. */
    cp.delays={100000,100000,100000,100000};
    const unsigned askedBefore=cp.asked;
    const uint64_t slowBefore=mach;
    CHECK(a830PairClocks(ring,&slot,kSlotIova,a830NsToAbs(10000000),look,&pair)==kIOReturnSuccess &&
          mach-slowBefore<=a830NsToAbs(10000000)+100 && cp.asked-askedBefore<A830ClockTries);
    /* A CP that does not answer: Timeout after the patience, the pair kept. */
    cp.silent=true;
    const uint64_t before=mach;
    A830ClockPair kept=pair;
    CHECK(a830PairClocks(ring,&slot,kSlotIova,a830NsToAbs(10000000),look,&pair)==kIOReturnTimeout &&
          mach-before>=a830NsToAbs(10000000) && mach-before<a830NsToAbs(11000000) && pair.gpu==kept.gpu && pair.cpu==kept.cpu);
    std::printf("PASS: the GPU's clock: asked as jobs do and left on both threads, the quickest of 4 answers, GetTimestamp within 2 us "
                "50 s later at 24 MHz mach time, over the 48-bit rollover and after a wake, a silent CP times out\n");
    return 0;
}
