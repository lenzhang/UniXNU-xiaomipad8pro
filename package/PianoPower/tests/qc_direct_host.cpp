// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Host-only, symbolic observations. No MCA encoding or transport. Piano DT
// quick_charge properties 26-34 and linux-sm8750-piano d9d5ae101a16
// xiaomi_mca.c (X) describe a reference, not an Android recording.
#include "ChargePumpSession.h"
#include "ChargePumpImpl.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace {
unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL line %d %s\n", __LINE__, #x); } } while (0)

enum class Action {
    Buck, Wait, Up, Down, Divider, Stop, Five, Nine, Reset, RestoreBuck, RestartAicl, AdcOff, ReleaseFv
};
using enum Action;

struct Profile {
    int pulseMv, maxMv, inputMa, batteryMa, bandMa;
};

// X944-947, 4235-4258, 4355-4359. No APDO is implied by either class.
constexpr Profile classB{200, 9500, 2500, 5000, 1400};
constexpr Profile qc35{20, 10000, 2100, 4200, 200};
constexpr const Profile *profile(int type)
{
    if (type == PIANO_CHG_T_HVDCP3_B) return &classB;
    if (type == PIANO_CHG_T_HVDCP3P5) return &qc35;
    return nullptr;
}

// X3156-3175. One observed sample per decision. An ACK never advances VBUS.
Action pulse(const Profile &p, int bus, int direction)
{
    if (bus < 4500 || bus > p.maxMv + p.pulseMv) return Stop;
    if (direction > 0 && bus + p.pulseMv <= p.maxMv) return Up;
    if (direction < 0 && bus - p.pulseMv >= int(PIANO_CPS_REQ_MIN_MV)) return Down;
    return Wait;
}

// Begins after confirmed QC 9 V, pump off, FV confirmed and buck paused.
// The initial request (X4318) precedes the alignment polls (X4560-4582).
struct Alignment {
    const Profile &p;
    int anchor = 0, stalls = 0, polls = 0;
    bool first = true;
    Action pending = Wait;

    Action sample(int bus, int highCell)
    {
        if (pending != Wait) return pending == Stop ? Stop : Wait;
        const int delta = 2 * highCell + 300 - bus;
        if (!first) {
            if (std::abs(delta) < p.pulseMv) return pending = Divider;
            if (std::abs(bus - anchor) >= p.pulseMv) {
                anchor = bus;
                stalls = 0;
            }
            if (++stalls > 10 || ++polls > (9000 - 2 * PIANO_CPS_VBAT_MIN_MV) / p.pulseMv + 10)
                return pending = Stop;
        }
        first = false;
        return pending = pulse(p, bus, delta);
    }

    void cancel() { pending = Stop; }
    void reply(bool accepted)
    {
        if (pending == Up || pending == Down) pending = accepted ? Wait : Stop;
    }
};

// One final-row regulation sample after switching. The source and battery
// votes here are inputs to compare against a future trace. Missing votes
// cannot be recovered from the cable label or from an acknowledged pulse.
struct Sample {
    int busMv, cellMv, cvMv;
    int pumpMa, totalMa, buckMa, buckFcc, pendingIcl;
    int sourceMa, dieMa, batteryMa;
};

int stageTarget(const Profile &p, const Sample &s)
{
    // X4256-4258, 4685-4711. Reserve pending buck increases before readback.
    const int source = std::min(p.inputMa, s.sourceMa);
    const int battery = std::min(p.batteryMa, s.batteryMa);
    return std::min({int(PIANO_CPS_STAGE_IBUS_MA), p.inputMa - 700, s.dieMa,
                     source - 200 - std::max(s.buckMa, s.pendingIcl), (battery - s.buckFcc) / 2});
}

Action regulate(const Profile &p, const Sample &s)
{
    // X4361-4386, 4618-4644, 4730-4757. Both the current band and
    // the final CV headroom must fit a whole pulse.
    const int target = stageTarget(p, s);
    const int battery = std::min(p.batteryMa, s.batteryMa);
    const int margin = s.cvMv - s.cellMv;
    if (2 * s.cellMv > p.maxMv || s.busMv > 2 * s.cellMv + 1200 ||
        s.busMv >= int(PIANO_CPS_REQ_MAX_MV) || s.pumpMa >= 7000 ||
        s.pumpMa > p.inputMa - 700 + std::max(500, p.bandMa) ||
        s.totalMa > int(PIANO_CPS_IBAT_MAX_MA)) return Stop;
    int request = s.busMv;
    if (s.pumpMa > target || s.totalMa > battery) request -= 20;
    else if (s.pumpMa + p.bandMa <= target && s.totalMa + 2 * p.bandMa <= battery) request += 20;
    request = std::clamp(request, 2 * s.cellMv, 2 * s.cellMv + 2000);
    if (margin <= 3) request = s.busMv - p.pulseMv;
    const int delta = request - s.busMv;
    if (delta > 0 && 2 * (margin - 9) < std::max(p.pulseMv, delta)) return Wait;
    return pulse(p, s.busMv, delta);
}

// X1280-1291, 2083-2117, 2492-2525. Model one legacy 5 V probe per
// attachment. The observed scan result is distinct from the host vote.
struct Probe {
    int floorMa;
    bool collapsed = false;

    int vote(int offeredMa, bool enabled, bool scanOk) const
    {
        return enabled && scanOk && !collapsed ? offeredMa : std::min(offeredMa, floorMa);
    }

    void observe(int elapsedMs, int busMv, bool online, bool sameSink)
    {
        if (sameSink && elapsedMs <= 10000 && (!online || busMv < 4000)) collapsed = true;
    }
};

void probe5v()
{
    for (int floor : {1500, 1000}) { // DCP, then FLOAT/unknown
        Probe a{floor};
        CHECK(a.vote(3000, false, true) == floor);
        CHECK(a.vote(3000, true, false) == floor);
        CHECK(a.vote(3000, true, true) == 3000);
        a.observe(1000, 4000, true, true);
        CHECK(!a.collapsed);
        a.observe(2000, 3999, true, true);
        a.observe(3000, 5000, true, true);
        CHECK(a.vote(3000, true, true) == floor && a.vote(900, true, true) == 900);
        Probe fresh{floor};
        fresh.observe(1000, 0, false, false);
        fresh.observe(10001, 3900, true, true);
        CHECK(!fresh.collapsed);
        Probe offline{floor};
        offline.observe(10000, 5000, false, true);
        CHECK(offline.collapsed);
    }
}

// X3303-3314 and 3327-3412, online return. Advance only on the current
// operation's completion. Off proof and measured 5 V before HV reuse are
// Piano handoff requirements. No permission for 1:1 follows from reset.
struct Return {
    Action next = Stop;
    bool allowNine;
    void complete(Action operation, bool confirmed)
    {
        if (!confirmed || operation != next) return;
        switch (operation) {
        case Stop: next = Five; break;
        case Five: next = allowNine ? Nine : Reset; break;
        case Nine: next = Reset; break;
        case Reset: next = RestoreBuck; break; // 500 mA ICL and FCC
        case RestoreBuck: next = RestartAicl; break;
        case RestartAicl: next = AdcOff; break;
        case AdcOff: next = ReleaseFv; break;
        case ReleaseFv: next = Buck; break;
        default: break;
        }
    }
};

void alignment(const Profile &p)
{
    Alignment a{p};
    int bus = 9000;
    // 4114 mV -> 8528 mV before quantization. Stop within one pulse.
    const int count = p.pulseMv == 200 ? 2 : 23;
    for (int i = 0; i < count; ++i) {
        CHECK(a.sample(bus, 4114) == Down);
        CHECK(a.sample(bus, 4114) == Wait);
        a.reply(true);
        bus -= p.pulseMv;
    }
    CHECK(a.sample(bus, 4114) == Divider);
    CHECK(bus == (p.pulseMv == 200 ? 8600 : 8540));
    CHECK(pulse(p, p.maxMv, 1) == Wait && pulse(p, 6000, -1) == Wait);
    CHECK(pulse(p, p.maxMv + p.pulseMv + 1, -1) == Stop);

    Alignment changed{p};
    CHECK(changed.sample(9000, 4100) == Down);
    changed.reply(true);
    CHECK(changed.sample(8500, 4200) == Up); // use both new readings
    changed.reply(false);
    CHECK(changed.sample(8700, 4200) == Stop);

    Alignment cancelled{p};
    CHECK(cancelled.sample(9000, 4000) == Down);
    cancelled.cancel();  // sleep, detach or loss of ownership before delivery
    cancelled.reply(true);
    CHECK(cancelled.sample(8300, 4000) == Stop);

    Alignment stalled{p};
    for (int i = 0; i <= 10; ++i) {
        CHECK(stalled.sample(9000, 4000) == Down);
        stalled.reply(true);
    }
    CHECK(stalled.sample(9000, 4000) == Stop);

    Alignment wandering{p};
    const int limit = 2100 / p.pulseMv + 10;
    for (int i = 0; i <= limit; ++i) {
        CHECK(wandering.sample(i % 2 ? 8800 : 9000, 4000) == Down);
        wandering.reply(true);
    }
    CHECK(wandering.sample(9000, 4000) == Stop);
}

void regulation(const Profile &p)
{
    Sample s{8500, 4100, 4473, 1000, 2000, 0, 0, 0, p.inputMa, 3800, p.batteryMa};
    CHECK(stageTarget(p, s) == (&p == &classB ? 1800 : 1400));
    CHECK(regulate(p, s) == (&p == &classB ? Wait : Up));
    s.pumpMa = stageTarget(p, s) - p.bandMa;
    s.totalMa = s.batteryMa - 2 * p.bandMa;
    s.cvMv = s.cellMv + 9 + p.pulseMv / 2;
    CHECK(regulate(p, s) == Up);
    --s.cvMv;
    CHECK(regulate(p, s) == Wait);
    s.cvMv = s.cellMv + 3;
    CHECK(regulate(p, s) == Down);
    s.cvMv = 4473;
    ++s.totalMa;
    CHECK(regulate(p, s) == Wait);
    s.totalMa = s.batteryMa + 1;
    CHECK(regulate(p, s) == Down);
    s.totalMa = 2000;
    s.pumpMa = stageTarget(p, s) + 1;
    CHECK(regulate(p, s) == Down);
    s.pendingIcl = 1000;
    s.buckMa = 500;
    CHECK(stageTarget(p, s) == p.inputMa - 1200);
    s.pendingIcl = 0;
    s.batteryMa = 3000;
    s.buckFcc = 1000;
    CHECK(stageTarget(p, s) == 1000);
    s.sourceMa = 1600;
    CHECK(stageTarget(p, s) == 900);
    s.dieMa = 800;
    CHECK(stageTarget(p, s) == 800);
    s.busMv = 2 * s.cellMv;
    CHECK(regulate(p, s) == Wait);
    s.busMv = 9401;
    CHECK(regulate(p, s) == Stop);
}

void handback(bool allowNine)
{
    Return r{Stop, allowNine};
    r.complete(Down, true);  // delayed pulse completion cannot stand in for off proof
    r.complete(Stop, false);
    CHECK(r.next == Stop);
    r.complete(Stop, true);
    CHECK(r.next == Five);
    r.complete(Five, false);
    CHECK(r.next == Five);
    r.complete(Five, true);
    if (allowNine) {
        CHECK(r.next == Nine);
        r.complete(Nine, true);
    }
    for (Action op : {Reset, RestoreBuck, RestartAicl, AdcOff, ReleaseFv}) {
        r.complete(op, false);
        CHECK(r.next == op);
        r.complete(op, true);
    }
    CHECK(r.next == Buck);
}
} // namespace

int main()
{
    probe5v();
    CHECK(!profile(PIANO_CHG_T_HVDCP) && !profile(PIANO_CHG_T_HVDCP3));
    CHECK(profile(PIANO_CHG_T_HVDCP3_B) == &classB && profile(PIANO_CHG_T_HVDCP3P5) == &qc35);
    for (auto p : {&classB, &qc35}) {
        alignment(*p);
        regulation(*p);
    }
    // SC8541 forward mode clears bypass. No stock 1:1 session established.
    CHECK(!pianopower::cpWriteAllowed(PIANO_CP_REG_CTRL2, PIANO_CP_EN_BYPASS, PIANO_CP_EN_BYPASS, -1));
    CHECK(pianopower::cpWriteAllowed(PIANO_CP_REG_CTRL2, PIANO_CP_EN_BYPASS, 0, -1));
    handback(true);
    handback(false);
    std::printf("QC reference: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}
