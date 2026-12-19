// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <sys/errno.h>

// One outstanding request per session. The same lock protects routing,
// completion and the transition into sleep, including replies during send.
struct PfReply {
    uint64_t context;
    int32_t value;
    bool done;

    bool complete(uint64_t ctx, int32_t result) {
        if (!ctx || ctx != context || done) return false;
        value = result;
        done = true;
        return true;
    }

    // sleep() drops and reacquires the lock and reports deadline expiry.
    // A reply published before reacquisition wins even on timeout.
    template<class Ready, class Cancel, class Sleep>
    int wait(Ready ready, Cancel cancel, Sleep sleep) const {
        bool expired = false;
        while (!done) {
            if (!context || !ready()) return EPIPE;
            if (cancel()) return ECANCELED;
            if (expired) return ETIMEDOUT;
            expired = sleep();
        }
        return 0;
    }
};

// The wait form's slice (an unlimited wait, re-read every kAbortSliceMs): how one sleep ended, and whether that
// ends the wait. It sleeps interruptibly: a thread_abort (the owner's process exits, or its thread is terminated)
// interrupts it, a signal's safe abort does not. A timed-out or interrupted slice ends the wait when the client's
// abort word is set, the driver stops, or the owner is gone. Step 78 review P1: the slice slept THREAD_UNINT and only
// the abort word (armed by clientClose, which XNU delivers after the dying task's threads are gone) ended it, so a
// process with a dspqueue could not exit until the DSP happened to answer.
enum PfSliceWake {PF_SLICE_WOKEN, PF_SLICE_TIMED_OUT, PF_SLICE_INTERRUPTED};
static inline bool pf_wait_slice_ends(PfSliceWake wake, bool aborted, bool stopping, bool ownerGone) {
    if (wake == PF_SLICE_WOKEN) return false;          // a reply or the channel's end: the wait loop reads which
    return aborted || stopping || ownerGone;
}

// The wait form with a finite limit (Step 79 review P1): it sleeps in the same interruptible slices as the unlimited
// one, so the owner's death, the abort word or the driver's stop end it at once and not when the limit expires. Each
// slice ends at the earlier of the slice and the absolute deadline; the wait expires when the slice rule ends it or
// the deadline has passed (a reply in the same slice still wins: the wait loop reads done first).
static inline uint64_t pf_wait_slice_deadline(uint64_t slice, bool finite, uint64_t deadline) {
    return finite && deadline < slice ? deadline : slice;
}
static inline bool pf_wait_slice_expired(bool ends, bool finite, uint64_t now, uint64_t deadline) {
    return ends || (finite && now >= deadline);
}

struct PfInvokeTimes {
    uint64_t samples, last, minimum, maximum;

    void record(uint64_t ns) {
        last = ns / 1000;
        if (!samples || last < minimum) minimum = last;
        if (last > maximum) maximum = last;
        ++samples;
    }
};
