// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: yzddmr6/onepluspad-2pro-macos drivers/soc/power/PowerValues.h
// and PowerSourceMap.h. See NOTICE-full-critical-1227.md.
#pragma once
#include "BatteryMap.h"

namespace pianopower {
// powerd's first and last warnings. The sister pack cut out under load before
// 1% was reliably visible. These are notification levels, not the Piano
// shutdown trips in CriticalBattery.h.
constexpr unsigned kWarnPercent = 10, kCriticalPercent = 2;
// Allow charger negotiation and pump source resets to finish.
constexpr uint64_t kDrainSettleMs = 30000;
struct Reserve {
    bool draining = false;    // a source is online, nothing charges and the battery discharges
    uint64_t drainSince = 0;
    bool drawn = false;       // reported as running on the battery although a source is online
};
struct ReserveView {
    bool external;    // ExternalConnected: the source powers the system
    bool warn;        // AtWarnLevel
    bool critical;    // AtCriticalLevel: time for the emergency sleep
    unsigned remaining;   // TimeRemaining: to full while charging, to empty on the battery
};
// Like a Mac whose adapter cannot keep up, ExternalConnected stays true while the source is only weak. Once the
// battery is down to powerd's first warning and the source still does not carry the load, the system runs on the
// battery: ExternalConnected turns false (AppleRawExternalConnected stays true, as for a Mac whose inflow is off), so
// powerd warns and applies its battery settings, until the source charges or goes. The critical level holds on any
// source that does not carry the load, a weak one included.
inline ReserveView reserve(Reserve &r, const BatteryValues &p, uint64_t now) {
    // The two parallel gauges already give signed mA, positive into the pack.
    // Use their combined charge even when the UI floor hides a low percentage.
    const unsigned percent = p.clamped && p.fullMah
        ? unsigned((uint64_t(p.rawMah) * 100 + p.fullMah / 2) / p.fullMah) : p.percent;
    const bool online = p.external;
    const bool draining = online && !p.charging && p.instantMa < 0;
    if (draining && !r.draining) r.drainSince = now;
    r.draining = draining;
    const bool settled = draining && now - r.drainSince >= kDrainSettleMs;
    if (!online || p.charging) r.drawn = false;
    else if (settled && percent <= kWarnPercent) r.drawn = true;
    ReserveView v;
    v.external = online && !r.drawn;
    v.warn = !v.external && percent <= kWarnPercent;
    v.critical = percent <= kCriticalPercent && (!online || settled);
    v.remaining = p.charging ? p.timeToFull : v.external ? kTimeUnknown : p.timeToEmpty;
    return v;
}
// The worker consumes the same decision immediately after pianoBatteryUpdate.
const ReserveView &batteryReserve();
} // namespace pianopower
