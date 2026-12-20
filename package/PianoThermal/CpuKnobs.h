// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "Governor.h"
#include "Envelope.h"
#include "KnobTable.h"

namespace pianothermal::knobs {

enum CpuKnob { hot, launchClamp, perfTickMs, schedutil, fullopp, perfMax, cpuKnobCount };
constexpr uint32_t kPerfTickMinMs = 4, kPerfTickMaxMs = 1000;

// acStrong, acWeak, batteryHigh, batteryAuto, lowPower, batteryLow. Owner 2026-12-15: a knob with no measured cost is on in
// every state; one with an idle or battery cost only on AC and battery High Power (hot: light use +0.76 W over the default band;
// launch_clamp=0: +0.33 W), per the 12-15 daily windows (docs/drivers/thermal.md, knob table).
constexpr Spec kCpuKnobs[cpuKnobCount] = {
  {"hot",          perf::kMinJunctionC, perf::kMaxJunctionC, {{95, 95, 95, 95, 95, 95}}},   // stock 95 C die trip in every state
  {"launch_clamp", 0, 1,                                      {{0, 0, 0, 1, 1, 1}}},
  {"perf_tick_ms", kPerfTickMinMs, kPerfTickMaxMs,              {{5, 5, 5, 5, 5, 5}}},
  {"schedutil",    0, 1,                                      {{1, 1, 1, 1, 1, 1}}},
  {"fullopp",      0, 1,                                      {{1, 1, 1, 1, 1, 1}}},
  {"perf_max",     0, PerfMaxLease::kMaxSeconds,               {{0, 0, 0, 0, 0, 0}}},
};

}  // namespace pianothermal::knobs
