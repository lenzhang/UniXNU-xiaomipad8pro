// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: drivers/soc/power/tests/power-source/power_source.cpp
// Test the publisher through PianoPower's real worker methods, with no hardware access.
#include <cstdio>
#include <cstring>
#include "PianoBattery.cpp"
#include "CriticalBattery.h"
#include "ChargeLink.h"
#include "ChargePumpSession.h"
#include "ChargerFix.h"
#include "../../../../../tooling/k27/piano-pm/piano_sleep_sched_policy.h"

static uint64_t asleepMs;
static uint64_t nowMs() { return tick; }
static uint64_t sessionTimeMs() { return tick + asleepMs; }
static uint32_t gPackCalendarSec = 0;
static pianopower::GaugeOwner gGaugeOwner;
static pianopower::ChargingShown gChargingShown;
static pianopower::GaugeShown gGaugeShown = pianopower::GaugeShown::complete;
static void note(const char *, ...) {}
namespace pianolog { bool piano_log_verbose() { return false; } }
static bool gChargeLogLock;
static void IOLockLock(bool) { assert(false); }
static void IOLockUnlock(bool) { assert(false); }
static char gPsText[512];
static struct {
    unsigned psInject = 0, psFloor = 0, critPeriod = 1800, critGrace = 60;
    bool ownBus = true, psGuard = true, psAcDebounce = true, psAcSync = true;
    bool psHealth = true, psFields = true, critTest = false;
} gArgs;
static struct Pump { PianoCpState st{}; PianoCpPlan plan{}; PianoCpSys sys{}; piano_cp_in drv{}; } *gCpSess;

struct PianoPower : IOService {
    PackReading fBattery{};
    GaugeReading fPack[2]{};
    PianoMca fMca{};
    PianoChargeContract fContract{};
    ChargeLink fLink{};
    PianoAcDebounce fAcDebounce{};
    CxSnapshot fCxLast{};
    bool fPolicyOn = true, fCxHave = false, fUsbInDisagree = false;
    unsigned fPsPublishCycles = 0, fConfigRevision = 0;
    uint64_t fAcRecheckDue = 0, fPackContinuousMs = 0;
    struct {
        struct { bool seen; } ps;
        template<class Line> void battery(const BatteryValues &, uint64_t, bool, Line) {}
    } fLog;
    void publishBattery(uint64_t, const PortState *);
    void debounceExternal(BatteryValues &, const PackReading &, int, uint64_t);
    void plugAtSleepEntry(const char *) {}   // tests/sleep/plug_at_entry_host.py
    void critStep(const BatteryValues *);
    void critHold(bool);
};
#include "caller.inc"

#include "RootFixture.h"
static int lowerMv = 3700;
static PianoPower owner;
static void publish(uint64_t ms, int percent, int ma, bool online, int mv = 3700) {
    tick = ms;
    owner.fPackContinuousMs = ms + asleepMs;
    for (auto &g : owner.fPack) {
        g.ok = percent >= 0;
        g.voltageMv = mv;
        g.currentMa = g.averageMa = ma / 2;
        g.fullMah = g.designMah = 4600;
        g.remainingMah = 46 * percent;
        g.timeToEmpty = 40;
        g.timeToFull = 90;
    }
    owner.fPack[1].voltageMv = lowerMv;
    owner.fBattery = combinePacks(owner.fPack, 2);
    owner.fMca.valid = (1ull << McaUsbType) | (1ull << McaChargeEnable);
    owner.fMca.value[McaUsbType] = online;
    owner.fMca.value[McaChargeEnable] = !owner.fLink.st.hold;
    PortState p{};
    p.ok = true;
    p.sourceSeen = online;
    owner.publishBattery(ms / 1000, &p);
}

static int failures, checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { fprintf(stderr, "FAIL %d %s\n", __LINE__, #expr); ++failures; } } while (0)
static bool flagIs(const char *key, bool value) {
    auto *flag = dynamic_cast<OSBoolean *>(gBattery->psProperty(key));
    return flag && flag->getValue() == value;
}

static bool numberIs(const char *dict, const char *key, uint64_t value, unsigned bits) {
    auto *data = dynamic_cast<OSDictionary *>(gBattery->psProperty(dict));
    auto *n = data ? dynamic_cast<OSNumber *>(data->getObject(key)) : nullptr;
    return n && n->bits() == bits && n->value() == value;
}

static void publicationCases() {
    gCritMode = 2;
    publish(10000, 82, -1500, false);
    const unsigned before = gBattery->statusUpdates;
    publish(10250, 82, -1500, false, 3690);
    CHECK(gBattery->statusUpdates == before);
    publish(10500, 81, -1500, false);
    CHECK(gBattery->statusUpdates == before + 1);
    publish(11499, 81, -1500, false);
    CHECK(gBattery->statusUpdates == before + 1);
    publish(11500, 81, -1500, false);
    CHECK(gBattery->statusUpdates == before + 2);
    publish(11600, 81, 1500, true);
    CHECK(gBattery->statusUpdates == before + 3);
    // Issue #618. Two one-second bursts of input noise on a weak port.
    publish(20000, 82, 1500, true);
    const unsigned burstBase = gBattery->statusUpdates;
    for (unsigned second = 0; second < 2; ++second) {
        const uint64_t start = 20000 + 1000 * second;
        for (unsigned dt = 25; dt < 1000; dt += 25)
            publish(start + dt, 82, dt % 50 ? 396 : 1500, true, dt % 50 ? 3990 : 4000);
        publish(start + 999, 82, 396, true);
        CHECK(gBattery->statusUpdates == burstBase + second);
        publish(start + 1000, 82, 1500, true);
        CHECK(gBattery->statusUpdates == burstBase + second + 1);
    }
    const unsigned chgBase = gBattery->statusUpdates;
    owner.fLink.st.hold = 1;
    publish(22100, 82, 1500, true);
    CHECK(!gBattery->isCharging() && gBattery->statusUpdates == chgBase + 1);
    owner.fLink.st.hold = 0;
    publish(22200, 82, 1500, true);
    CHECK(gBattery->isCharging() && gBattery->statusUpdates == chgBase + 2);
    // Only the current dips: "charging" stands for a minute (33.8), but not at a low battery.
    publish(22300, 82, -1500, true);
    CHECK(gBattery->isCharging());
    publish(22350, 20, -1500, true);
    CHECK(!gBattery->isCharging());
    // An explicit UCSI disconnect bypasses the debounce.
    owner.fContract.status_valid = 1;
    owner.fContract.updated_ms = 24100;
    publish(24000, 82, -1500, true);
    const unsigned extBase = gBattery->statusUpdates;
    publish(24100, 82, -1500, false);
    CHECK(!gBattery->external && gBattery->statusUpdates == extBase + 1);
    publish(24200, 82, -1500, true);
    CHECK(gBattery->external && gBattery->statusUpdates == extBase + 2);
    publish(29000, 10, -1500, false);
    publish(30000, 10, -1500, true);
    publish(59999, 10, -1500, true);
    const unsigned warnBase = gBattery->statusUpdates;
    CHECK(gBattery->external && !gBattery->warn);
    publish(60000, 10, -1500, true);
    CHECK(gBattery->statusUpdates == warnBase + 1);
    CHECK(!gBattery->external && gBattery->warn && gBattery->remaining == 40);
    CHECK(!rootDomain.ac && flagIs("AppleRawExternalConnected", true));
    CHECK(numberIs("BatteryData", "StateOfCharge", 10, 32));
    CHECK(numberIs("PowerTelemetryData", "BatteryPower", uint64_t(-5550), 64)); // still measured on a weak source
    CHECK(numberIs("BatteryData", "AvgTimeToEmpty", 40, 32));
    CHECK(numberIs("BatteryData", "InstantAmperage", uint64_t(-1500), 64));
    owner.fContract.updated_ms = 61000;
    publish(61000, 3, -1500, false);
    const unsigned critBase = gBattery->statusUpdates;
    publish(61100, 2, -1500, false);
    CHECK(gBattery->critical && gBattery->statusUpdates == critBase + 1);
    publish(70000, 2, -1500, true);
    publish(99999, 2, -1500, true);
    const unsigned weakCritBase = gBattery->statusUpdates;
    CHECK(gBattery->external && !gBattery->critical);
    publish(100000, 2, -1500, true);
    CHECK(gBattery->critical && gBattery->statusUpdates == weakCritBase + 1);
    publish(100100, 2, 0, true);
    CHECK(!gBattery->external && !gBattery->critical && gBattery->statusUpdates == weakCritBase + 2);
    owner.fLink.st.hold = 1;
    publish(101000, 82, 500, true);
    CHECK(numberIs("ChargerData", "NotChargingReason", kNotChargingSocHold, 64));
    const unsigned staleBase = gBattery->statusUpdates;
    publish(101100, -1, 0, true);
    CHECK(flagIs("TelemetryValid", false) && gBattery->statusUpdates == staleBase + 1);
    CHECK(numberIs("ChargerData", "NotChargingReason", kNotChargingSocHold, 64));   // the charger's half goes on without the gauges
    owner.fLink.st.hold = 0;
    publish(101200, 82, 500, true);
    CHECK(flagIs("TelemetryValid", true) && gBattery->statusUpdates == staleBase + 2);
    CHECK(numberIs("ChargerData", "NotChargingReason", 0, 64));
}

static void reset() {
    // End the preceding supply episode before restarting the fixture clock.
    if (gBattery) publish(tick + 1, 50, 600, true);
    if (gBattery) gBattery->free();
    OSSafeReleaseNULL(gBattery);
    gRootAc = {};
    gReserve = {};
    gLevel = {true, false, false, kTimeUnknown};
    gGaugeOwner = {}; gChargingShown = {};
    gGaugeShown = pianopower::GaugeShown::complete;
    gPackCalendarSec = 0;
    gCrit = {};
    gCritMode = 2;
    gCritHoldOn = false;
    gCritHoldId = 0;
    gCritPeriodSent = ~0u;
    gCritSchedTold = false;
    gCritSchedAnswer = kIOReturnSuccess;
    gArgs = {};
    asleepMs = 0;
    lowerMv = 3700;
    gPianoReserve = kPianoReserveReady;
    gPianoCritActive = 0;
    pending = nullptr;
    rootDomain = {};
    rootAvailable = true;
    schedule = {};
    window = {};
    polls = halts = shutdowns = waitMs = 0;
    reject = orderingError = false;
    owner.fAcDebounce = {};
    owner.fContract = {};
}

static void emergencyCases() {
    reset();
    publish(1000, 11, -900, false);
    publish(1100, 10, -900, false);
    CHECK(gBattery->warn && !gBattery->critical && !rootDomain.requests);
    publish(2000, 3, -900, false);
    CHECK(gCrit.holding() && schedule.at[5] == 1800);
    publish(12000, 2, -900, false);
    publish(12001, 2, -900, false);
    CHECK(!orderingError && polls == 2 && rootDomain.requests == 1 && gCrit.readings() == 2);
    beginEntry();
    CHECK(!piano_cancel_consume(&window, true));
    wake();
    // Awake clock excludes suspend. The gauge sample and watch include it.
    asleepMs = 60000;
    publish(12002, 2, -900, false);
    CHECK(rootDomain.requests == 1 && shutdowns == 1 && !orderingError && pending);
    publish(12003, -1, 0, false);
    publish(12004, 1, 800, true);
    if (pending) pending(pendingArg, 0);
    CHECK(!gPianoCritActive && !gCrit.holding() && !halts && !schedule.at[5] && gCrit.cancels() == 1);

    // A charger arrives either in the event queue or after the kOff window opens.
    for (bool early : {true, false}) {
        reset();
        publish(1000, 2, -900, false);
        if (!early) beginEntry();
        publish(1100, 2, 600, true);
        if (early) beginEntry();
        CHECK(rootDomain.requests == 1 && piano_cancel_consume(&window, true) && !schedule.at[5]);
        wake();
        beginEntry(false);
        CHECK(!piano_cancel_consume(&window, true));
        wake();
        publish(1500, 2, -900, false); // first unplug observation is debounced
        CHECK(rootDomain.requests == 1);
        publish(2000, 2, -900, false);
        CHECK(rootDomain.requests == 2 && !orderingError && gBattery->critical);
    }

    reset();
    publish(1000, 2, -900, false);
    beginEntry();
    CHECK(!piano_cancel_consume(&window, true));
    wake();
    publish(1200, 2, -900, false);
    publish(1300, 3, -900, false);
    publish(1400, 2, -900, false);
    publish(1500, -1, 0, false);
    publish(1600, 2, -900, false);
    CHECK(rootDomain.requests == 1 && polls == 4 && !orderingError && !shutdowns);
    publish(1700, 2, -900, true);
    publish(31700, 2, -900, true);
    CHECK(rootDomain.requests == 1 && gBattery->critical); // Rp alone did not recover
    publish(31800, 2, 600, true);
    publish(31900, 2, -900, true);
    publish(61900, 2, -900, true);
    CHECK(rootDomain.requests == 2 && !orderingError);

    reset();
    publish(1000, 2, -900, true);
    publish(30999, 2, -900, true);
    publish(31000, 0, -900, true); // implausible zero capacity
    publish(31001, 2, -900, true);
    publish(61000, 2, -900, true);
    CHECK(!rootDomain.requests && !gBattery->critical);
    publish(61001, 2, -900, true);
    CHECK(rootDomain.requests == 1 && !orderingError && !gCritLastExternal);

    // A plug can arrive after the final worker sample but before 0062
    // records its baseline. It is then invisible to edge-only detection.
    reset();
    publish(1000, 2, -900, false);
    beginEntry();
    baseline(true);
    CHECK(rootDomain.requests == 1 && piano_cancel_pending(&window));
    wake();
    reset();
    publish(1000, 2, -900, true);
    publish(31000, 2, -900, true);
    beginEntry();
    baseline(true);
    CHECK(rootDomain.requests == 1 && !piano_cancel_pending(&window));
    wake();

    // Original charge and weaker-pack trips both win at confirmation.
    for (bool voltage : {true, false}) {
        reset();
        const int pct = voltage ? 30 : 3;
        lowerMv = voltage ? 3350 : 3700;
        publish(1000, pct, -900, false);
        publish(31000, pct, -900, false);
        publish(61000, 2, -900, false);
        CHECK(shutdowns == 1 && !rootDomain.requests && pending && gCritLastMv == unsigned(lowerMv));
        if (pending) pending(pendingArg, 0);
        CHECK(halts == 1 && waitMs == 60000);
    }
    reset();
    publish(1000, 2, -900, false);
    beginEntry();
    publish(31000, 2, -900, false);
    publish(61000, 2, -900, false);
    CHECK(shutdowns == 1 && !orderingError && piano_cancel_pending(&window));

    for (bool supported : {false, true}) {
        reset();
        rootDomain.schedule = supported;
        reject = true;
        publish(1000, 2, -900, false);
        publish(31000, 2, -900, false);
        publish(61000, 2, -900, false);
        CHECK(rootDomain.requests == unsigned(supported) && shutdowns == 1 && !orderingError);
    }

    reset();
    rootAvailable = false;
    gArgs.psFloor = 20;
    publish(1000, 2, -900, false);
    CHECK(!rootDomain.requests && gBattery->critical);
    rootAvailable = true;
    publish(1100, 2, -900, false);
    CHECK(rootDomain.requests == 1 && !rootDomain.ac && schedule.at[5] == 60 && !orderingError);
    reset();
}

int main() {
    gCritMode = 2;
    publicationCases();
    emergencyCases();
    printf("publisher and emergency: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
