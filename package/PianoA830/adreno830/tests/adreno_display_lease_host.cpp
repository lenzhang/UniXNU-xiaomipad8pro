/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoDisplayLease.h"
#include "../../../PianoDpu/PianoDpuFlipClient.h"
#include <cassert>
#include <cstdio>
#include <string>

/* The steps of a lease that does not hold Ring for the check of its pages, in the order they were taken. */
struct Steps {
    using F=pianodisplay::LeaseFailure;
    bool known;
    F answers[2],built;
    std::string order;
    unsigned asked=0;
    bool up=false;
    bool names() {order+='n';return known;}
    F clear() {order+=up?'C':'c';return up?answers[1]:answers[asked++];}
    F begin() {order+='b';up=built==F::none;return built;}
    void end() {order+='e';up=false;}
};
static void shortLease()
{
    using F=pianodisplay::LeaseFailure;
    const struct {bool known;F first,built,second,result;const char *order;bool up;} cases[]={
        {true,F::none,F::none,F::none,F::none,"ncbC",true},
        {true,F::lockedRingBusy,F::none,F::none,F::lockedRingBusy,"nc",false},          /* nothing is built that would not stand */
        {true,F::lockedCoverage,F::none,F::none,F::lockedCoverage,"nc",false},
        {true,F::none,F::pageAlias,F::none,F::pageAlias,"ncb",false},
        {true,F::none,F::none,F::lockedRingBusy,F::lockedRingBusy,"ncbCe",false},       /* work that came between the two questions */
        {true,F::none,F::none,F::lockedFenceReset,F::lockedFenceReset,"ncbCe",false},
        {false,F::lockedRingBusy,F::none,F::none,F::none,"nbC",true},                   /* no hint: the lease itself is asked */
        {false,F::none,F::firstUnmapped,F::none,F::firstUnmapped,"nb",false},
        {false,F::none,F::none,F::lockedRingBusy,F::lockedRingBusy,"nbCe",false},
    };
    for(const auto &c:cases) {
        Steps steps{c.known,{c.first,c.second},c.built,{}};
        assert(adrenodisplay::takeLease(steps)==c.result);
        assert(steps.order==c.order && steps.up==c.up);
    }
}

int main()
{
    shortLease();
    using F=pianodisplay::LeaseFailure;
    constexpr uint64_t owner=(1ull<<63)|(1ull<<32);
    const pianodisplay::Fence target{2,owner,0,5,4}, drained{2,owner,0,5,5};
    int surface, memory;
    PianoDpuDirectRequest r{};
    r.flip.size=sizeof(r);
    r.flip.version=kPianoDpuDirectVersion;
    r.flip.surface=&surface;
    r.flip.memory=&memory;
    r.seed=7;
    r.producer=target;
    assert(pianoDpuValidLeaseRequest(r));
    auto bad=r;
    bad.flip.version=1;
    assert(pianoDpuLeaseRequestFailure(bad)==F::requestVersion);
    bad=r;bad.flip.size=sizeof(r.flip);
    assert(pianoDpuLeaseRequestFailure(bad)==F::requestSize);
    bad=r;bad.flip.surface=nullptr;
    assert(pianoDpuLeaseRequestFailure(bad)==F::requestSurface);
    bad=r;bad.flip.memory=nullptr;
    assert(pianoDpuLeaseRequestFailure(bad)==F::requestMemory);
    bad=r;bad.seed=0;
    assert(pianoDpuLeaseRequestFailure(bad)==F::requestSeed);
    bad.producer={};
    assert(pianoDpuLeaseRequestFailure(bad)==F::requestSeed); // first failure
    bad=r;bad.producer={};
    assert(pianoDpuLeaseRequestFailure(bad)==F::requestProducer);
    bad=r;bad.lease=&memory;
    assert(pianoDpuLeaseRequestFailure(bad)==F::requestOccupied);

    using adrenodisplay::canAcquire;
    assert(canAcquire(drained,target));
    assert(!canAcquire(target,target));
    const pianodisplay::Fence writer{2,owner,0,6,5};
    assert(writer.covers(target) && !canAcquire(writer,target));
    assert(canAcquire({2,owner,0,6,6},target));
    assert(!canAcquire({3,owner,0,6,6},target));
    assert(!canAcquire({4,owner,5,6,6},target));
    assert(!canAcquire({2,owner+(1ull<<32),5,6,6},target));
    assert(adrenodisplay::acquireFenceFailure(writer,target,F::preRingBusy,F::preProducer,F::preCoverage)==F::preRingBusy);
    assert(adrenodisplay::acquireFenceFailure({4,owner,0,6,6},target,
        F::preRingBusy,F::preProducer,F::preCoverage)==F::preProducer);
    assert(adrenodisplay::acquireFenceFailure({2,owner,0,4,4},target,
        F::lockedRingBusy,F::lockedProducer,F::lockedCoverage)==F::lockedCoverage);
    assert(adrenodisplay::acquireFenceFailure({2,owner,0,6,5},target,
        F::lockedRingBusy,F::lockedProducer,F::lockedCoverage)==F::lockedRingBusy);
    assert(adrenodisplay::coverageFailure(writer,target,F::finalProducer,F::finalCoverage)==F::none);
    assert(adrenodisplay::coverageFailure({2,owner,0,6,4},target,F::finalProducer,F::finalCoverage)==F::finalCoverage);

    adrenodisplay::BackingLease mark;
    assert(!mark.held() && !mark.effective());
    assert(mark.begin() && mark.held() && mark.effective() && !mark.begin());
    mark.requestRetire();
    assert(mark.held() && !mark.effective() && !mark.begin());
    mark.end();
    assert(!mark.held() && !mark.effective());
    assert(mark.begin() && mark.effective());
    mark.end();
    std::puts("PASS: display lease request validation, drained-ring proof, producer epochs and release");
}
