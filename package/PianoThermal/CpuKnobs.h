// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "Governor.h"
#include "Envelope.h"
#include "KnobTable.h"

namespace pianothermal::knobs {

enum CpuKnob { hot, launchClamp, perfTickMs, schedutil, fullopp, perfMax, cpuKnobCount };
constexpr uint32_t kPerfTickDefaultMs = 5, kPerfTickMinMs = 4, kPerfTickMaxMs = 1000;

// acStrong, acWeak, batteryHigh, batteryAuto, lowPower, batteryLow.
constexpr Spec kCpuKnobs[cpuKnobCount] = {
  {"hot",          perf::kMinJunctionC, perf::kMaxJunctionC, {{105, 105, 105, 105, 105, 105}}},
  {"launch_clamp", 0, 1,                                      {{0, 0, 0, 1, 1, 1}}},
  {"perf_tick_ms", kPerfTickMinMs, kPerfTickMaxMs,              {{5, 5, 5, 5, 5, 5}}},
  {"schedutil",    0, 1,                                      {{1, 1, 1, 1, 1, 1}}},
  {"fullopp",      0, 1,                                      {{1, 1, 1, 1, 1, 1}}},
  {"perf_max",     0, PerfMaxLease::kMaxSeconds,               {{0, 0, 0, 0, 0, 0}}},
};

}  // namespace pianothermal::knobs
