// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>

namespace gopfence {

enum PollMode : uint32_t { Unavailable, Legacy, Deadline };
enum class Source : uint8_t { none, global, surface, count };
enum class Route : uint8_t { global, ordinary, tryLease };

// The lease path must cover its original producer. Only the ordinary path
// may substitute the base writer, and only when it has no other new pixels.
constexpr bool surfaceEligible(bool flip, bool fences, bool fenced, bool external,
                               bool detached, bool video, bool videoEdge, bool base, bool newGlyph)
{
    return flip && fences && fenced && !external && !detached && !video && !videoEdge && base && !newGlyph;
}

constexpr Route route(bool eligible, bool direct, bool transition)
{
    if (!eligible || transition) return Route::global;
    return direct ? Route::tryLease : Route::ordinary;
}

struct Acquire {
    bool retired = true;
    bool covered = false;
};
struct WorkerAcquire {
    Acquire fence;
    bool deferred = false;
    bool recoverNative = false;
    bool yieldCursor = false;
};
constexpr uint32_t kPollNs = 1000000;
constexpr uint64_t kWatchSafetyNs = 16000000;

constexpr bool deadlineControlAvailable(uint32_t modeHz, uint32_t publishedHz, bool flip, bool fences)
{
    return modeHz == 120 && publishedHz == 120 && flip && fences;
}

struct Result {
    bool answered;
    bool retired;
    bool timedOut;
};

// Keep the original ring sequence in both arms. A missing provider before the
// first read differs from a provider that stops answering with a fence pending.
template <class Observe, class Elapsed, class Sleep>
Result wait(uint64_t budgetNs, bool deadline, Observe observe, Elapsed elapsed, Sleep sleep)
{
    bool answered = false;
    bool retired = false;
    while (observe(&retired)) {
        answered = true;
        if (retired)
            return {true, true, false};
        const uint64_t waited = elapsed();
        if (waited >= budgetNs)
            return {true, false, true};
        const uint64_t remaining = budgetNs - waited;
        sleep(deadline && remaining < kPollNs ? static_cast<uint32_t>(remaining) : kPollNs);
    }
    return {answered, false, false};
}

template <class Read, class Elapsed, class Sleep>
Result wait(uint32_t fence, uint64_t budgetNs, bool deadline, Read read, Elapsed elapsed, Sleep sleep)
{
    return wait(budgetNs, deadline, [&](bool *retired) {
        uint32_t done = 0;
        const bool answered = read(&done);
        *retired = static_cast<int32_t>(done - fence) >= 0;
        return answered;
    }, elapsed, sleep);
}

} // namespace gopfence
