// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "../include/PianoDisplayLease.h"

namespace gopdirect {

using pianodisplay::LeaseFailure;
constexpr const char *kLeaseFailureNames[] = {
    "none", "no-service",
    "request-null", "request-version", "request-size", "request-surface", "request-memory", "request-seed",
    "request-producer", "request-occupied",
    "pre-fence-unpublished", "pre-fence-reset", "pre-fence-recovering", "pre-fence-lost", "pre-fence-poisoned",
    "pre-fence-read", "pre-fence-reset-changed", "pre-fence-producer-changed",
    "pre-ring-busy", "pre-producer", "pre-coverage", "allocation", "initialization",
    "descriptor-type", "length-zero", "length-align", "length-limit", "initial-surface", "initial-memory", "initial-seed",
    "prepare", "prepared-surface", "prepared-memory", "prepared-seed",
    "locked-fence-unpublished", "locked-fence-reset", "locked-fence-recovering", "locked-fence-lost", "locked-fence-poisoned",
    "locked-fence-read", "locked-fence-reset-changed", "locked-fence-producer-changed",
    "locked-ring-busy", "locked-producer", "locked-coverage",
    "vm-detached", "vm-memory", "vm-length", "vm-poisoned", "vm-index", "vm-slots",
    "first-missing", "first-align", "first-short", "first-unmapped", "first-alias",
    "mapping-handle", "mapping-buffer", "mapping-writable",
    "import-live", "import-descriptor", "import-prepared", "import-quarantined", "import-length",
    "import-page", "import-segment-short", "import-segment-align", "import-spans",
    "page-unmapped", "page-alias", "buffer-held",
    "final-request", "final-no-buffer", "final-retiring", "final-surface", "final-memory", "final-seed",
    "final-fence-unpublished", "final-fence-reset", "final-fence-recovering", "final-fence-lost", "final-fence-poisoned",
    "final-fence-read", "final-fence-reset-changed", "final-fence-producer-changed", "final-producer", "final-coverage",
    "platform", "empty-token", "cursor-current",
};
static_assert(sizeof kLeaseFailureNames / sizeof kLeaseFailureNames[0] == unsigned(LeaseFailure::count));

constexpr const char *kLeaseBufferNames[] = {"format", "layout", "width", "height", "stride", "usage"};

struct LeaseBufferFacts {
    uint64_t values[sizeof kLeaseBufferNames / sizeof kLeaseBufferNames[0]] = {};
};

class LeaseStats {
    uint64_t counters_[unsigned(LeaseFailure::count)] = {};
    LeaseBufferFacts last_;
    uint64_t epoch_ = 0;

public:
    // The copy worker is the only writer. Keep a complete buffer sample for
    // sysctl readers without adding a lock to presentation.
    void record(LeaseFailure failure, const LeaseBufferFacts &facts)
    {
        __atomic_add_fetch(&counters_[unsigned(failure)], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&epoch_, 1, __ATOMIC_SEQ_CST);
        for (unsigned i = 0; i < sizeof kLeaseBufferNames / sizeof kLeaseBufferNames[0]; ++i)
            __atomic_store_n(&last_.values[i], facts.values[i], __ATOMIC_SEQ_CST);
        __atomic_add_fetch(&epoch_, 1, __ATOMIC_SEQ_CST);
    }

    LeaseBufferFacts last() const
    {
        for (unsigned retry = 0; retry < 4; ++retry) {
            const auto before = __atomic_load_n(&epoch_, __ATOMIC_SEQ_CST);
            if (before & 1)
                continue;
            LeaseBufferFacts facts;
            for (unsigned i = 0; i < sizeof kLeaseBufferNames / sizeof kLeaseBufferNames[0]; ++i)
                facts.values[i] = __atomic_load_n(&last_.values[i], __ATOMIC_SEQ_CST);
            if (before == __atomic_load_n(&epoch_, __ATOMIC_SEQ_CST))
                return facts;
        }
        return {}; // the writer is active; keep the row parseable
    }

    const uint64_t &counter(unsigned index) const { return counters_[index]; }
};

// The refusals that end by themselves: work in front of the producer's fence or that may still write the buffer.
constexpr bool leaseWaitable(LeaseFailure failure)
{
    return failure == LeaseFailure::preRingBusy || failure == LeaseFailure::preCoverage ||
        failure == LeaseFailure::lockedRingBusy || failure == LeaseFailure::lockedCoverage;
}

// Of those, the one whose blocker is a single job that may write the buffer. The others name a fence and mean all work up to it.
constexpr bool leaseBlockedByJob(LeaseFailure failure) { return failure == LeaseFailure::lockedRingBusy; }

// All waits of one frame. The captures of 2026-12-30 had the ring idle again within 19.5 ms at most (median 6.8), while a copied
// frame came 100 ms late or more.
constexpr uint32_t kLeaseWaitMs = 20;

// The copy worker is the only writer.
struct LeaseWaits {
    uint64_t limitNs = 0;
    bool oneJob = false;   // a refusal that names a job waits for that job, not for every older one on the other rings
    uint64_t waits = 0, granted = 0, givenUp = 0, us = 0, maxUs = 0;   // granted and givenUp count frames, waits their waits
    uint64_t jobs = 0, overtook = 0, expired = 0;   // waits ended by the job they were for, while older work went on; by the limit

    void note(uint64_t ns)
    {
        end(waits);
        __atomic_add_fetch(&us, ns / 1000, __ATOMIC_RELAXED);
        if (ns / 1000 > maxUs)
            __atomic_store_n(&maxUs, ns / 1000, __ATOMIC_RELAXED);
    }
    static void end(uint64_t &counter) { __atomic_add_fetch(&counter, 1, __ATOMIC_RELAXED); }
};

} // namespace gopdirect
