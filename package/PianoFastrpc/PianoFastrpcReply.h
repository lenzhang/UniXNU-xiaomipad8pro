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

struct PfInvokeTimes {
    uint64_t samples, last, minimum, maximum;

    void record(uint64_t ns) {
        last = ns / 1000;
        if (!samples || last < minimum) minimum = last;
        if (last > maximum) maximum = last;
        ++samples;
    }
};
