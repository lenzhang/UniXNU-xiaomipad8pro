// SPDX-License-Identifier: GPL-2.0-or-later
#include "GopTimedPresent.h"

#include <cassert>
#include <cstdio>
#include <initializer_list>

using namespace goptimed;

// Synthetic timebase, with enough resolution for the fractional phase windows.
static constexpr uint64_t P = 80000, H = 120 * P, edge = 10 * H;

static void testRequestedTime()
{
    Clock clock{edge + P / 4, edge + P / 4, edge, P, H, edge + P / 4};
    const uint64_t next = edge + P;
    assert(decide(0, clock) == Decision::Due);
    assert(decide(clock.nowAbsolute + H + 1, clock) == Decision::Due);
    assert(decide(next + P / 2, clock) == Decision::Due);
    assert(decide(next + P / 2 + 1, clock) == Decision::Early);
    assert(decide(next + 3 * P / 4, clock) == Decision::Early);
    assert(decide(next + 3 * P / 4 + 1, clock) == Decision::LatchEscape);
    assert(decide(next + 7 * P / 8, clock) == Decision::LatchEscape);
    assert(decide(next + P - P / 16 - 1, clock) == Decision::LatchEscape);
    assert(decide(next + P - P / 16, clock) == Decision::Early);
    assert(deferred(decide(next + P, clock)));

    // At the next hardware tick the held swap can be promoted.
    clock.nowContinuous = clock.nowAbsolute = clock.lastFrameEnd = next;
    assert(!deferred(decide(next + P, clock)));

    // The IOMFB request stamp is continuous, including time spent asleep.
    clock.nowContinuous += 123 * H;
    assert(decide(next + P + 7 * P / 8 + 123 * H, clock) == Decision::LatchEscape);
    assert(deferred(decide(next + 2 * P + 123 * H, clock)));
    assert(decide(next + P + 7 * P / 8, clock) == Decision::Due);
}

static void testPhaseDecision()
{
    Clock clock{edge + P / 4, edge + P / 4, 0, P, H, edge + P / 4};
    assert(decide(clock.accepted + P + P / 16, clock) == Decision::OrdinaryUnphased);
    assert(decide(clock.accepted + P + P / 16 + 1, clock) == Decision::NeedsPhase);
    clock.lastFrameEnd = edge;
    clock.nowAbsolute = clock.nowContinuous = edge + 2 * P + P / 4;
    assert(decide(edge + 3 * P + 7 * P / 8, clock) == Decision::LatchEscape);
    clock.nowAbsolute = clock.nowContinuous = edge + 3 * P + P / 4;
    assert(decide(edge + 4 * P + 7 * P / 8, clock) == Decision::Early);
    clock.nowAbsolute = clock.nowContinuous = edge + 16 * P;
    assert(decide(clock.nowAbsolute + 2 * P, clock) == Decision::NeedsPhase);
    clock.nowAbsolute = clock.nowContinuous = edge + 2 * P - P / 512;
    assert(decide(clock.nowAbsolute + 2 * P, clock) == Decision::NeedsPhase);
    clock.nowAbsolute = clock.nowContinuous = edge + 2 * P + 2 * (P / 512);
    assert(decide(clock.nowAbsolute + 2 * P, clock) == Decision::NeedsPhase);
}

static void testVblankPhase()
{
    VblankPhase phase;
    phase.observe(edge, P);
    assert(!phase.anchor);
    phase.observe(edge + P, P);
    assert(phase.anchor == edge + P);
    assert(phase.usable(edge + 7 * P / 2, P));
    assert(!phase.usable(edge + 7 * P / 2 + 1, P));
    phase.observe(edge + P, P);   // repeated work-loop delivery
    assert(phase.anchor == edge + P);
    phase.observe(edge + 3 * P, P);   // missed IRQ or changed to 60 Hz
    assert(!phase.anchor);
    phase.observe(edge + 5 * P, P);
    assert(!phase.anchor);
    phase.observe(edge + 6 * P, P);
    assert(phase.anchor == edge + 6 * P);
    phase.reset();
    phase.observe(edge + 7 * P, P);
    assert(!phase.anchor);
    phase.observe(edge + 6 * P, P);
    assert(!phase.anchor);
}

static void testPeriodEstimator()
{
    constexpr uint64_t actual = P + 80;
    VblankPhase phase;
    assert(!phase.observe(edge, P, true));
    for (unsigned i = 1; i < 64; ++i) {
        const uint64_t stamp = i % 2 ? edge + i * actual + 1000 : edge + i * actual - 1000;
        assert(!phase.observe(stamp, P, true));
        assert(!phase.observe(stamp, P, true));   // coalesced callback reusing the same sample
        assert(phase.measuredPeriod == 0);
    }
    uint64_t stamp = edge + 64 * actual;
    assert(phase.observe(stamp, P, true));
    assert(phase.measuredPeriod == actual);

    for (unsigned i = 1; i <= 64; ++i) {
        stamp += actual + 8;
        assert(phase.observe(stamp, P, true) == (i == 64));
    }
    assert(phase.measuredPeriod == actual + 2);
    stamp += 2 * P;   // a lost sample or a 60 Hz interval invalidates this calibration
    assert(!phase.observe(stamp, P, true));
    assert(!phase.anchor && !phase.measuredPeriod);
    for (unsigned i = 1; i <= 64; ++i) {
        stamp += actual;
        assert(phase.observe(stamp, P, true) == (i == 64));
    }
    phase.reset();
    assert(!phase.anchor && !phase.measuredPeriod);
    for (unsigned i = 0; i <= 64; ++i)
        assert(!phase.observe(edge + i * actual, P));
    assert(phase.anchor && !phase.measuredPeriod);
}

static void testRearmWithPendingIrq()
{
    VblankPhase phase;
    phase.measuredPeriod = P;
    phase.park();
    assert(!phase.observe(edge, P, true));
    assert(!phase.observe(edge + P / 2, P, true));   // first real edge after a pending IRQ
    assert(!phase.anchor && phase.measuredPeriod == P);
    assert(!phase.observe(edge + 3 * P / 2, P, true));
    assert(phase.anchor == edge + 3 * P / 2 && phase.measuredPeriod == P);
    phase.park();
    phase.observe(edge + 4 * P, P, true);
    phase.observe(edge + 6 * P, P, true);   // the real rate changed
    assert(!phase.anchor && !phase.measuredPeriod);
}

static void testCalibratedPrediction()
{
    const uint64_t now = edge + 20 * P + P / 4;
    Clock clock{now, now, edge, P, H, now, true};
    const uint64_t target = edge + 21 * P + P / 4;
    assert(decide(target, clock) == Decision::Due);
    clock.periodCalibrated = false;
    assert(decide(target, clock) == Decision::OrdinaryUnphased);
    clock.periodCalibrated = true;
    clock.nowAbsolute = clock.nowContinuous = edge + 120 * P;
    assert(decide(clock.nowAbsolute + 2 * P, clock) == Decision::NeedsPhase);

    // A nominal phase near an extrapolated edge is ambiguous. The same
    // sample has enough margin when the clock is calibrated.
    clock.nowAbsolute = clock.nowContinuous = edge + 2 * P + P / 1024;
    clock.accepted = 0;
    const uint64_t nearEdge = edge + 3 * P;
    assert(decide(nearEdge, clock) == Decision::Due);
    clock.periodCalibrated = false;
    assert(decide(nearEdge, clock) == Decision::NeedsPhase);
}

static void testQuantizedTargets()
{
    // A 120 Hz panel's ProMotion intervals are whole multiples of half a period:
    // 120, 80, 60, 48, 40, 30, 24 Hz are half = 2,3,4,5,6,8,10. A target on that grid is
    // rounded to the nearest edge (ties to the earlier edge), never held for an extra refresh.
    for (uint64_t half : {2u, 3u, 4u, 5u, 6u, 8u, 10u}) {
        const uint64_t target = edge + half * P / 2;
        Clock atEdge{edge, edge, edge, P, H, edge, true};
        const Decision first = decide(target, atEdge);
        assert(first == (half <= 3 ? Decision::Due : Decision::Early));
        Clock nextEdge{edge + P, edge + P, edge + P, P, H, edge + P, true};
        const Decision second = decide(target, nextEdge);
        assert(second == (half <= 5 ? Decision::Due : Decision::Early));
        assert(!deferred(second) || half > 5);
    }
}

static void testTraceFields()
{
    constexpr uint64_t requested = 0x123456789abcdef0ull;
    constexpr Decision decisions[] = {Decision::Due, Decision::Early, Decision::NeedsPhase, Decision::OrdinaryUnphased,
                                      Decision::LatchEscape};
    for (const auto decision : decisions) {
        const auto plain = traceFields(requested, decision, false);
        assert(plain.requested == 0x9abcdef0u && plain.decision == uint32_t(decision));
        const auto phased = traceFields(requested, decision, true);
        assert(phased.requested == plain.requested && phased.decision == (plain.decision | kTracePhased));
        assert(deferred(decision) == (decision == Decision::Early || decision == Decision::NeedsPhase));
    }
}

int main()
{
    testRequestedTime();
    testPhaseDecision();
    testVblankPhase();
    testPeriodEstimator();
    testRearmWithPendingIrq();
    testCalibratedPrediction();
    testQuantizedTargets();
    testTraceFields();
    std::puts("NativeGopDisplay timed-present: 8 cases passed");
}
