/* SPDX-License-Identifier: MIT */
/* Origin: yzddmr6/onepluspad-2pro-macos drivers/soc/gpu/Sm8750Gpu/adreno830/A830Clock.h (df90230892db03ea80a399a65ea51ae228a9e2ca,
 * f4a63e25a1f74c6737e35157927f9704c860f547, 2fadf2172ed4e25fd434c6df49229d4e129ddb00), as of 8ba1bacd308cd8c9f370867ffa0f331450a854c4;
 * tooling/benchmarks/FRAME-TRACE.UPSTREAM. For UniXNU-piano: the stamp packet is A830CpTiming.h's, the packets end on both threads as
 * a ring's framed submissions do (the caller lets the CP leave the ring afterwards), and A830GpuClock keeps what the donor's shared page holds. */
#ifndef A830_CLOCK_H
#define A830_CLOCK_H
#include "A830CpTiming.h"
#include "A830Regs.h"
#include "A830Sched.h"
#include "AdrenoPM4.h"
#include "NativeAdrenoRing.h"

/* The GPU's clock at an instant of the CPU's: the counter that jobs write, asked for as they do (CP_REG_TO_MEM of CP_ALWAYS_ON_COUNTER,
 * Turnip's vkCmdWriteTimestamp2). The CP has one for all its pipes. The GMU's always-on counter is another one. */
struct A830ClockPair {uint64_t gpu,cpu;};              /* in ticks of 19.2 MHz; as now() */
enum : unsigned {A830ClockTries=4};                    /* the one with the quickest answer counts */

/* slot: 8 uncached bytes the CP writes at iova. now(): the CPU's clock, patience in its units. Nobody else uses the ring meanwhile. */
template<class Now>
IOReturn a830PairClocks(NativeAdrenoRing &ring,volatile uint64_t *slot,uint64_t iova,uint64_t patience,Now now,A830ClockPair *out)
{
    uint32_t words[2+a830cptiming::StampWords+2];
    constexpr size_t capacity=sizeof words/sizeof words[0];
    if(AdrenoPM4Type7(A8XX_PM4_CP_THREAD_CONTROL,1,&words[0])!=AdrenoPM4Success ||
       a830cptiming::Stamp(words,capacity,2,iova)!=2+a830cptiming::StampWords)return kIOReturnIOError;
    words[1]=A8XX_CP_THREAD_BR;
    words[capacity-2]=words[0];words[capacity-1]=A8XX_CP_THREAD_BOTH;
    /* One patience bounds the whole pairing, not each of the four tries: a wake cannot wait four times the bound. */
    const uint64_t limit=now()+patience;
    bool paired=false;
    uint64_t quickest=UINT64_MAX;
    for(unsigned i=0;i<A830ClockTries;++i) {
        __atomic_store_n(slot,UINT64_C(0),__ATOMIC_RELEASE);
        uint32_t wptr;
        const uint64_t asked=now();
        const IOReturn status=ring.submitRaw(words,capacity,&wptr);
        if(status!=kIOReturnSuccess)return status;
        uint64_t gpu,took;
        do {gpu=__atomic_load_n(slot,__ATOMIC_ACQUIRE);took=now()-asked;} while(!gpu && took<patience && now()<limit);
        if(!gpu)break;
        if(took<quickest) {quickest=took;*out={gpu&a830cptiming::kCounterMask,asked+took/2};}
        paired=true;
    }
    return paired?kIOReturnSuccess:kIOReturnTimeout;
}

/* What GetTimestamp answers: the counter a job would write now, from the last pair. The CPU's clock runs on through a power collapse
 * and the counter need not, so every start of the CP pairs again (set) before a job can follow. One word: a reader never waits. */
class A830GpuClock {
    uint64_t zero_=0;                                  /* a830Now() when the counter was 0; 0: never paired */
public:
    void set(const A830ClockPair &pair)
    {
        const uint64_t zero=pair.cpu-a830NsToAbs(a830cptiming::TicksToNs(pair.gpu));
        __atomic_store_n(&zero_,zero?zero:1,__ATOMIC_RELEASE);
    }
    bool paired() const {return __atomic_load_n(&zero_,__ATOMIC_ACQUIRE)!=0;}
    IOReturn read(uint64_t *ticks) const
    {
        if(!ticks)return kIOReturnBadArgument;
        const uint64_t zero=__atomic_load_n(&zero_,__ATOMIC_ACQUIRE);
        if(!zero)return kIOReturnNotReady;
        *ticks=(a830AbsToNs(a830Now()-zero)*12/625)&a830cptiming::kCounterMask;
        return kIOReturnSuccess;
    }
};
#endif
