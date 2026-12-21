/* SPDX-License-Identifier: MIT */
#include "NativeAdrenoDisplayLease.h"
#include "../../../PianoDpu/PianoDpuFlipClient.h"
#include <cassert>
#include <cstdio>

int main()
{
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
