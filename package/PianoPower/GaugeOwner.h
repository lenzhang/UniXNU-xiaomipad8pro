// SPDX-License-Identifier: BSD-2-Clause-Patent
// Which half of the published battery a gauge sample may speak for. The gauges own the level, voltage, current, capacities,
// temperature, cycles and times; the charger (its firmware, the UCSI contract, the Type-C block) owns external power, the adapter
// and why it does not charge. A sample that misses says nothing about the charger's half, and the gauges' half is unknown, not its
// last value.
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, drivers/soc/power/ErhaiGauge.h (gaugeStore: a
// field that does not read is unknown), Copyright (c) 2026 yzddMr6 and contributors; protocol/BatteryBattmgr.{h,c} (the external
// field mask: PianoMca's `owned`), Copyright (c) 2026, UniXNU contributors; PowerSource.cpp (TelemetryValid, stale()), Copyright (c)
// 2026 Leo Zhang. Adapted: two packs in parallel on two buses, so a sample can also be half there, and the hold below.
#ifndef PIANO_POWER_GAUGE_OWNER_H
#define PIANO_POWER_GAUGE_OWNER_H
#include <stdint.h>
#include "GaugeAlerts.h"
#include "PianoMca.h"

namespace pianopower {

// The charger firmware's battery fields that are the gauges' here. 0x202a (McaTbat) stays the firmware's: it is a temperature of
// its own that ChargePolicy.c weighs beside the packs' and the battery thermistor's, never a stand-in for theirs.
constexpr uint32_t kGaugeOwnedMca = 1u << McaPackVoltage | 1u << McaPackCurrent;

enum class GaugeShown : uint8_t {
  complete,   // both packs read: every gauge value is this sample's
  held,       // this sample missed: the last complete one stands, marked, for kKeepMs
  partial,    // one pack only for longer: its level, voltage and temperature; what takes both packs is unknown
  unknown,    // no pack for longer, or none yet: the last level stands, marked; everything else is unknown
};

inline const char *gaugeShownName(GaugeShown s)
{
  switch (s) {
    case GaugeShown::complete: return "both packs";
    case GaugeShown::held: return "missed, the last sample held";
    case GaugeShown::partial: return "one pack";
    case GaugeShown::unknown: return "unknown";
  }
  return "?";
}

struct GaugeOwner {
  // One failed transfer is followed by a good one (GaugeAlerts.h, captured on the tablet), so the same two sample periods as there.
  static constexpr uint64_t kKeepMs = GaugeAlerts::kKeepMs;
  uint64_t completeMs = 0;   // when the last complete sample was taken (0: none yet), on a clock that counts sleep
  bool have = false;

  // usable: the sample has a value to show; packs: how many gauges are in it; sampledMs: when it was taken. A sample from before a
  // sleep is as old as one that never came.
  GaugeShown step(bool usable, unsigned packs, uint64_t sampledMs, uint64_t nowMs)
  {
    usable = usable && nowMs - sampledMs <= kKeepMs;
    if (usable && packs == 2) {
      have = true;
      completeMs = sampledMs;
      return GaugeShown::complete;
    }
    if (have && nowMs - completeMs <= kKeepMs) return GaugeShown::held;
    return usable ? GaugeShown::partial : GaugeShown::unknown;
  }
};

}  // namespace pianopower
#endif
