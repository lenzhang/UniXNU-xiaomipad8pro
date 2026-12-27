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
#include "../../../../tooling/k27/piano-pm/piano_sleep_sched_policy.h"

static uint64_t nowMs() { return tick; }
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
static struct { struct { int state; } st; } *gCpSess;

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
    uint64_t fAcRecheckDue = 0;
    struct {
        struct { bool seen; } ps;
        template<class Line> void battery(const BatteryValues &, uint64_t, bool, Line) {}
    } fLog;
    void publishBattery(uint64_t, const PortState *);
    void debounceExternal(BatteryValues &, const PackReading &, int, uint64_t);
    void critStep(const BatteryValues *);
    void critHold(bool);
};
#include "caller.inc"

static piano_sched schedule{};
IOReturn IOService::callPlatformFunction(const char *name, bool, void *a, void *b, void *, void *) {
    if (!strcmp(name, "piano-sleep-sched"))
        return piano_sched_set(&schedule, rootDomain.schedule, uintptr_t(a), uintptr_t(b), 1800000000) <= 1
                ? kIOReturnSuccess : kIOReturnUnsupported;
    assert(!strcmp(name, "piano-critical-shutdown"));
    rootDomain.willShutdown = a;
    return kIOReturnSuccess;
}
IOReturn IOPMrootDomain::receivePowerNotification(unsigned bits) {
    if (bits & kIOPMSetACAdaptorConnected) ac = bits & kIOPMSetValue;
    if (bits & kIOPMPowerEmergency) ++requests;
    return kIOReturnSuccess;
}

static PianoPower owner;
static void publish(uint64_t ms, int percent, int ma, bool online, int mv = 3700) {
    tick = ms;
    for (auto &g : owner.fPack) {
        g.ok = percent >= 0;
        g.voltageMv = mv;
        g.currentMa = g.averageMa = ma / 2;
        g.fullMah = g.designMah = 4600;
        g.remainingMah = 46 * percent;
        g.timeToEmpty = 40;
        g.timeToFull = 90;
    }
    owner.fBattery = combinePacks(owner.fPack, 2);
    owner.fMca.valid = (1ull << McaUsbType) | (1ull << McaChargeEnable);
    owner.fMca.value[McaUsbType] = online;
    owner.fMca.value[McaChargeEnable] = !owner.fLink.st.hold;
    PortState p{};
    p.ok = true;
    p.sourceSeen = online;
    owner.publishBattery(ms / 1000, &p);
}

static int failures;
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL %d %s\n", __LINE__, #expr); ++failures; } } while (0)
static bool flagIs(const char *key, bool value) {
    auto *flag = dynamic_cast<OSBoolean *>(gBattery->psProperty(key));
    return flag && flag->getValue() == value;
}

int main() {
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
    publish(22300, 82, -1500, true);
    CHECK(!gBattery->isCharging() && gBattery->statusUpdates == chgBase + 3);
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
    publish(101000, 82, 500, true);
    const unsigned staleBase = gBattery->statusUpdates;
    publish(101100, -1, 0, true);
    CHECK(flagIs("TelemetryValid", false) && gBattery->statusUpdates == staleBase + 1);
    publish(101200, 82, 500, true);
    CHECK(flagIs("TelemetryValid", true) && gBattery->statusUpdates == staleBase + 2);
    printf("publisher: %d failures\n", failures);
    return failures != 0;
}
