// SPDX-License-Identifier: BSD-2-Clause-Patent
// What the battery reports to macOS's low-battery policy (BatteryReserve.h reserve()), sample by sample.
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: yzddmr6/onepluspad-2pro-macos drivers/soc/power/tests/reserve.cpp
#include "BatteryReserve.h"
#include <assert.h>
#include <stdio.h>
using namespace pianopower;

struct Run {
    Reserve r;
    uint64_t now = 1000;
    ReserveView v{};
    // One sample every 5 s, as the battery manager cycles while the system is awake.
    ReserveView at(int percent, int ma, bool online, bool charging, uint64_t forMs = 0) {
        BatteryValues p = {};
        p.percent = percent; p.instantMa = ma; p.external = online; p.charging = charging;
        p.timeToEmpty = 40; p.timeToFull = 90;
        const uint64_t end = now + forMs;
        do { v = reserve(r, p, now); now += 5000; } while (now <= end);
        return v;
    }
};

static void onBattery() {
    Run t;
    auto v = t.at(11, -900, false, false);
    assert(!v.external && !v.warn && !v.critical && v.remaining == 40);
    v = t.at(10, -900, false, false);
    assert(!v.external && v.warn && !v.critical);
    v = t.at(3, -900, false, false);
    assert(v.warn && !v.critical);
    v = t.at(2, -900, false, false);   // no settling time on the battery alone
    assert(v.warn && v.critical);
    v = t.at(0, -900, false, false);
    assert(v.critical);
    puts("on battery: warned at 10 %, critical at 2 % at once");
}

static void weakSource() {
    Run t;
    // A computer port under a heavy load: online, the battery discharges, nothing charges it.
    auto v = t.at(50, -1500, true, false, 600000);
    assert(v.external && !v.warn && !v.critical && v.remaining == 65535);   // a Mac on a weak adapter: still "AC"
    v = t.at(10, -1500, true, false);
    assert(!v.external && v.warn);          // it has drained for minutes: on the battery at the first warning
    t = Run();
    v = t.at(10, -1500, true, false, 25000);
    assert(v.external && !v.warn);          // under 30 s of drain, still the source's
    v = t.at(10, -1500, true, false, 5000);
    assert(!v.external && v.warn && !v.critical && v.remaining == 40);   // on the battery: powerd warns
    v = t.at(9, -50, true, false);          // a lighter load that the source still does not carry
    assert(!v.external && v.warn);
    v = t.at(9, 0, true, false);            // the source carries it, nothing charges: stays on the battery until it charges
    assert(!v.external && v.warn && !v.critical);
    v = t.at(3, -1500, true, false, 30000);
    assert(!v.external && v.warn && !v.critical);
    v = t.at(2, -1500, true, false);
    assert(!v.external && v.critical);      // critical on a weak source too
    v = t.at(3, 400, true, true);           // a load light enough to charge: the source powers the system again
    assert(v.external && !v.warn && !v.critical && v.remaining == 90);
    v = t.at(3, -400, true, false, 25000);
    assert(v.external);
    puts("weak source: AC above 10 %, on the battery after 30 s of drain at 10 %, critical at 2 %");
}

static void plugAtCritical() {
    Run t;
    auto v = t.at(1, -900, false, false);
    assert(v.critical);
    // A charger negotiating: online, discharging for a few samples, then charging.
    v = t.at(1, -900, true, false, 15000);
    assert(v.external && !v.critical);
    v = t.at(1, 1200, true, true, 60000);
    assert(v.external && !v.critical && !v.warn);
    // A source too weak for the load: critical again once the drain has settled.
    t = Run();
    v = t.at(1, -900, true, false, 25000);
    assert(!v.critical);
    v = t.at(1, -900, true, false, 5000);
    assert(v.critical && !v.external);
    v = t.at(1, -900, false, false);       // unplugged
    assert(v.critical && !v.external);
    puts("plugged at 1 %: a charger clears critical, a weak source keeps it after 30 s");
}

int main() {
    onBattery();
    weakSource();
    plugAtCritical();
    return 0;
}
