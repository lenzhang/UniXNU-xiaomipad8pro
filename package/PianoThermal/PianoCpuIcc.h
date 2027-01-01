// SPDX-License-Identifier: GPL-2.0-or-later
// The CPU clusters' DRAM vote: by their clocks, a rise after 8 ms, a drop after 64 ms (Sm8750BandwidthVotes.h), as PianoThermal's own
// part of the shared RPMh words (../PianoPower/CpuIcc.h).
#pragma once
#include <stdint.h>

namespace pianothermal::cpuBus {

struct Status {
  uint32_t ready, requestedKBps, appliedKBps, changes, failures, parkFailures;
  int32_t error;
  uint32_t ddrSkipMhz, ddrMaxMhz;   // gears of the DRAM nobody here asks for (docs/drivers/ddr-gears.md); 0: none
  struct Bcm {
    uint32_t width, unit, peak;
  } mc0{}, sh0{};
};

// kB/s of each channel that a cluster needs now. Plain loads: it is called under a spin lock, also in the scheduler's callbacks.
using Peak = uint32_t (*)(unsigned cluster);

void start(Peak peak);
void need();              // a cluster's clock changed. Any context that may wake a thread, with no domain's lock held
void allow(bool allowed); // the thermal thread's word: false withdraws the vote
void park();              // the system sleeps: withdrawn when it returns
void resume();
Status status();

}  // namespace pianothermal::cpuBus
