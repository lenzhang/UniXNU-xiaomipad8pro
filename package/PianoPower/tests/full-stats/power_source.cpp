// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for PianoPower::publishBattery and PianoBattery.cpp, including stale reset.
#include <cstdio>
#include <cstring>
#include "PianoBattery.cpp"
#include "ChargeLink.h"
#include "ChargeLog.h"
#include "ChargePumpSession.h"
#include "ChargerFix.h"

namespace pianolog { bool piano_log_verbose() { return false; } }
static uint64_t tick;
static uint64_t nowMs() { return tick; }
static uint64_t sessionTimeMs() { return tick; }
static uint32_t gPackCalendarSec = 0;
static pianopower::GaugeOwner gGaugeOwner;
static pianopower::ChargingShown gChargingShown;
static pianopower::GaugeShown gGaugeShown = pianopower::GaugeShown::complete;
static void note(const char *, ...) {}
static void *gChargeLogLock;
static char gPsText[512];
static void IOLockLock(void *) {}
static void IOLockUnlock(void *) {}
static struct { bool psInject = false, psGuard = true, psFields = true, psHealth = true, psAcSync = true,
                     psAcDebounce = false, ownBus = true;
                unsigned psFloor = 0; } gArgs;
static struct Pump { PianoCpState st{}; PianoCpPlan plan{}; PianoCpSys sys{}; piano_cp_in drv{}; } *gCpSess;
struct PianoPower : IOService {
    PackReading fBattery;
    GaugeReading fPack[2];
    ChargeLink fLink;
    PianoMca fMca{};
    PianoChargeContract fContract{};
    bool fPolicyOn = true, fCxHave = false, fUsbInDisagree = false;
    uint32_t fPsPublishCycles = 0, fConfigRevision = 0;
    uint64_t fAcRecheckDue = 0, fPackContinuousMs = 0;
    PianoAcDebounce fAcDebounce{};
    CxSnapshot fCxLast{};
    ChargeLog fLog;
    void critStep(const BatteryValues *) {}
    void publishBattery(uint64_t, const PortState *);
    void debounceExternal(BatteryValues &, const PackReading &, int, uint64_t);
    void plugAtSleepEntry(const char *) {}   // tests/sleep/plug_at_entry_host.py
};
#include "publication.inc"
static int failures, checks;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)
static OSNumber *number(OSDictionary *d, const char *k) {
    return d ? dynamic_cast<OSNumber *>(d->getObject(k)) : nullptr;
}
static bool value(OSDictionary *d, const char *k, int64_t n, unsigned bits = 32) {
    auto *x = number(d, k);
    return x && x->bits() == bits && x->value() == uint64_t(n);
}
static OSDictionary *dict(const char *key) { return dynamic_cast<OSDictionary *>(gBattery->psProperty(key)); }
static OSArray *raw() { return dynamic_cast<OSArray *>(gBattery->psProperty("AppleRawAdapterDetails")); }
static bool flag(const char *key, bool x) { return gBattery->psProperty(key) == (x ? kOSBooleanTrue : kOSBooleanFalse); }
static void checkReason(uint64_t expected) { CHECK(value(dict("ChargerData"), "NotChargingReason", expected, 64)); }

#include "telemetry.cpp"
