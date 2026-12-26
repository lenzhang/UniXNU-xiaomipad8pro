// SPDX-License-Identifier: GPL-2.0-or-later
// Counterfactual only. Run via critical_host.py. The watch, supply edge and
// ordinary schedule are Piano's. All energy bounds and recovery events are invented.
#include <cassert>
#include <cstdio>
#include <optional>
#include <utility>
#include "../../PianoPower/CriticalBattery.h"
#include "../../../tooling/k27/piano-pm/piano_pm_policy.h"
#include "../../../tooling/k27/piano-pm/piano_sleep_sched_policy.h"

namespace {
using namespace pianopower;

// Budget starts AFTER confirmation. No conversion from percentage or mV to energy.
// mW * seconds = mJ. Include both 0088 waits and a hypothetical bounded sync/halt.
constexpr int awakeMW = 2000, asleepMW = 100;
constexpr int haltMJ = awakeMW * (60 + 120 + 20);
constexpr int entryMJ = awakeMW * 2, resumeMJ = awakeMW * 8;

struct Proof {
    std::optional<int> usableMJ; // lower bound after uncertainty and reserve
    bool independentWake = false; // survives a missed supply edge
    bool boundedReturn = false;   // includes rejected entry and resume to runnable code
    bool boundedHalt = false;     // includes a working fallback after return
};

enum class Event { rejected, noSupply, lostEdge, staleOnWake, weakSupply, powered };
enum class Outcome { ordinary, direct, fallback, recovered, exhausted };

// A zero deadline models loss of the last independent wake source.
Outcome trySleep(int usableMJ, unsigned deadlineS, Event event) {
    int left = usableMJ - entryMJ;
    if (event == Event::rejected)
        return left >= haltMJ ? Outcome::fallback : Outcome::exhausted;

    // Supply arrives one second in, except in the no-supply case. A failed
    // observer misses the edge. Only the assumed independent alarm remains.
    piano_pm_wake wake{};
    piano_pm_wake_arm(&wake, 23, true, true, 0, true, 1, true, 0, true, 0);
    const bool usb = piano_pm_wake_check(&wake, true, 0, 1, 0, event != Event::lostEdge,
                                         event != Event::noSupply, 1, 1) == PIANO_PM_WAKE_USB;
    assert(usb == (event != Event::lostEdge && event != Event::noSupply));
    if (!usb && !deadlineS) return Outcome::exhausted;
    left -= (usb ? 1 : int(deadlineS)) * asleepMW + resumeMJ;
    if (left < 0) return Outcome::exhausted;
    if (usb && event == Event::powered) return Outcome::recovered; // fresh, carrying the load
    return left >= haltMJ ? Outcome::fallback : Outcome::exhausted;
}

// Exactly one possible sleep per confirmed episode. Even recovery needs enough
// reserve for the no-supply branch. A scheduled poll alone proves no deadline.
Outcome decide(CritAction action, Proof proof, unsigned deadlineS, Event event) {
    if (action != CritAction::shutdown) return Outcome::ordinary;
    const int costMJ = entryMJ + int(deadlineS) * asleepMW + resumeMJ + haltMJ;
    if (!proof.usableMJ || !proof.independentWake || !proof.boundedReturn || !proof.boundedHalt ||
        !deadlineS || *proof.usableMJ < costMJ)
        return Outcome::direct;
    return trySleep(*proof.usableMJ, deadlineS, event);
}

unsigned ordinaryDeadline() {
    piano_sched schedule{};
    constexpr uint64_t now = 1800000000;
    const auto period = critCheckPeriod(true, false, 1800);
    assert(piano_sched_set(&schedule, true, PIANO_SCHED_BATTERY, period, now) == PIANO_SCHED_ARMED);
    uint32_t kind;
    const unsigned seconds = piano_sched_pick(&schedule, now, &kind);
    assert(kind == PIANO_SCHED_BATTERY && seconds == 1800);
    // Supply restored before next suspend clears only the battery slot.
    assert(piano_sched_set(&schedule, true, PIANO_SCHED_MAINTENANCE, now + 40, now) == PIANO_SCHED_ARMED);
    assert(piano_sched_set(&schedule, true, PIANO_SCHED_BATTERY,
                           critCheckPeriod(true, true, 1800), now) == PIANO_SCHED_CLEARED);
    assert(piano_sched_pick(&schedule, now, &kind) == 40 && kind == PIANO_SCHED_MAINTENANCE);
    return seconds;
}
} // namespace

int main() {
    const unsigned deadline = ordinaryDeadline();
    const Proof hypothetical{600000, true, true, true};
    unsigned cases = 0;
    auto check = [&](CritAction action, Proof proof, Event event, Outcome expected) {
        assert(decide(action, proof, deadline, event) == expected);
        ++cases;
    };

    // Negative controls: unconditional sleep can strand an otherwise affordable
    // halt even when the alarm fires, or outlast any finite budget if it fails.
    const int marginalMJ = 500000;
    assert(marginalMJ >= haltMJ);
    assert(trySleep(marginalMJ, deadline, Event::noSupply) == Outcome::exhausted);
    assert(trySleep(600000, 0, Event::lostEdge) == Outcome::exhausted);

    // Use the production watch at each exact trip, including an interruption
    // by a stale reading. Never start a new confirmation on failed resume.
    for (const auto [pct, mv] : {std::pair{3u, 3700u}, std::pair{30u, 3350u}}) {
        CritWatch watch;
        auto read = [&](uint64_t ms, bool known = true, bool external = false) {
            const char *why;
            return watch.step({}, true, {known, external, pct, mv, ms}, &why);
        };
        assert(read(0) == CritAction::hold && read(30000) == CritAction::none);
        const auto stale = read(60000, false);
        assert(stale == CritAction::release && !watch.holding());
        check(stale, hypothetical, Event::powered, Outcome::ordinary);
        assert(read(70000) == CritAction::hold && read(100000) == CritAction::none);
        const auto early = read(129999);
        assert(early == CritAction::none);
        check(early, hypothetical, Event::powered, Outcome::ordinary);
        const auto trip = read(130000);
        assert(trip == CritAction::shutdown && watch.holding());

        check(trip, {}, Event::powered, Outcome::direct); // present evidence
        check(trip, {std::nullopt, true, true, true}, Event::powered, Outcome::direct);
        check(trip, {600000, false, true, true}, Event::lostEdge, Outcome::direct);
        check(trip, {600000, true, false, true}, Event::rejected, Outcome::direct);
        check(trip, {600000, true, true, false}, Event::noSupply, Outcome::direct);
        check(trip, {599999, true, true, true}, Event::powered, Outcome::direct);

        check(trip, {marginalMJ, true, true, true}, Event::noSupply, Outcome::direct);

        for (auto event : {Event::rejected, Event::noSupply, Event::lostEdge,
                           Event::staleOnWake, Event::weakSupply})
            check(trip, hypothetical, event, Outcome::fallback);
        check(trip, hypothetical, Event::powered, Outcome::recovered);
        assert(read(140000, true, true) == CritAction::cancel && !watch.holding());
    }
    std::printf("critical energy: %u decisions passed across both Piano trips (synthetic mJ)\n", cases);
}
