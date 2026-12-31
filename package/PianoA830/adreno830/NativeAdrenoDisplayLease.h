/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_DISPLAY_LEASE_H
#define NATIVE_ADRENO_DISPLAY_LEASE_H

#include "../../include/PianoDisplayProducer.h"
#include "../../include/PianoDisplayLease.h"

namespace adrenodisplay {

/* The swap watermark alone can precede another writer. Certify a drained
 * ring with its issue lock held, then publish the BO exclusion under it. */
inline pianodisplay::LeaseFailure coverageFailure(const pianodisplay::Fence &now,const pianodisplay::Fence &target,
    pianodisplay::LeaseFailure producer,pianodisplay::LeaseFailure coverage)
{
    if(now.covers(target))return pianodisplay::LeaseFailure::none;
    return now.reset!=target.reset || now.producer!=target.producer ? producer : coverage;
}

inline pianodisplay::LeaseFailure acquireFenceFailure(const pianodisplay::Fence &now,const pianodisplay::Fence &target,
    pianodisplay::LeaseFailure busy,pianodisplay::LeaseFailure producer,pianodisplay::LeaseFailure coverage)
{
    return now.completed!=now.issued ? busy : coverageFailure(now,target,producer,coverage);
}

inline bool canAcquire(const pianodisplay::Fence &now,const pianodisplay::Fence &target)
{
    using F=pianodisplay::LeaseFailure;
    return acquireFenceFailure(now,target,F::preRingBusy,F::preProducer,F::preCoverage)==F::none;
}

/* A lease that holds Ring, the lock every submission takes, for its two questions and not for the check of the buffer's pages
 * between them (thousands, behind the table lock).
 *   names()  the buffer by its first page alone; false: not known, and begin() says why
 *   clear()  under Ring: the frame is covered and no unfinished job may write the buffer
 *   begin()  the whole check and the lease, without Ring
 *   end()    the lease goes again, without Ring
 * The first clear() only saves a lease that would not stand. The second decides, with the lease up: a submission looks for leases and
 * gets its fence in one hold of Ring, so either both were before this one, which finds its job, or it finds the lease. */
template<class Lease> pianodisplay::LeaseFailure takeLease(Lease &&lease)
{
    using F=pianodisplay::LeaseFailure;
    if(lease.names())if(const F reason=lease.clear();reason!=F::none)return reason;
    if(const F reason=lease.begin();reason!=F::none)return reason;
    const F reason=lease.clear();
    if(reason!=F::none)lease.end();
    return reason;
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
