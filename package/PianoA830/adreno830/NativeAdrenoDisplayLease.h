/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_DISPLAY_LEASE_H
#define NATIVE_ADRENO_DISPLAY_LEASE_H

#include "../../include/PianoDisplayProducer.h"
#include "../../include/PianoDisplayLease.h"

namespace adrenodisplay {

/* The swap's own fence, and all before it. A later job can write the buffer again: NativeAdrenoSubmit::writerOpen, asked under the issue
 * lock in the hold that publishes the BO's exclusion. */
inline pianodisplay::LeaseFailure coverageFailure(const pianodisplay::Fence &now,const pianodisplay::Fence &target,
    pianodisplay::LeaseFailure producer,pianodisplay::LeaseFailure coverage)
{
    if(now.covers(target))return pianodisplay::LeaseFailure::none;
    return now.reset!=target.reset || now.producer!=target.producer ? producer : coverage;
}

class BackingLease {
    bool held_=false;
    bool retiring_=false;
public:
    // Acquisition/release and writers are serialized by the VM's records lock (W-025).
    bool begin()
    {
        if(held_)return false;
        __atomic_store_n(&retiring_,false,__ATOMIC_RELAXED);
        __atomic_store_n(&held_,true,__ATOMIC_RELEASE);
        return true;
    }
    bool held() const {return __atomic_load_n(&held_,__ATOMIC_ACQUIRE);}
    void requestRetire() {__atomic_store_n(&retiring_,true,__ATOMIC_RELEASE);}
    bool effective() const {return held() && !__atomic_load_n(&retiring_,__ATOMIC_ACQUIRE);}
    void end() {__atomic_store_n(&held_,false,__ATOMIC_RELEASE);}
};

}  // namespace adrenodisplay
#endif
