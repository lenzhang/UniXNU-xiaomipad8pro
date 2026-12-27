// SPDX-License-Identifier: GPL-2.0-or-later
// What the DisplayPort service asks of the DPU: a sink, one of its timings and the trained link.
#pragma once
#include "../PianoDp/DpExternalModes.h"
#include "../include/PianoDpDisplay.h"
#include "../include/PianoDpuOutput.h"

namespace pianodpu::dp {

struct Connection {
  pianodpd::Sink sink;
  pianodp::DpExternalTiming mode;
  pianodp::DpLink link;
  uint32_t timingId = pianodp::kFirstExternalTimingId; // published ID of the chosen mode
  pianodpd::HeadModes headModes{};                     // supported list + true native size to publish
  pianodpu::external::DscConfig dsc{};                 // the chosen mode's compression; slices 0: uncompressed
};

// The MDP core clock's two rates (DpuMdpClock.h) and the lower one that carries a timing.
constexpr uint32_t kMdpLowHz = 532000000, kMdpHighHz = 575000000;
constexpr uint32_t minimumMdpHz(const external::Timing &t)
{
  const unsigned count = external::mixers(t, t.dsc.slices != 0);
  return count && external::mixerKhz(t, count) <= kMdpLowHz / 1000 ? kMdpLowHz : kMdpHighHz;
}

// Both heads share one MDP core. Remember the panel's latest acknowledged
// target so detach can remove the DP floor even after a panel mode change.
struct MdpLease {
  uint64_t panelHz = 0;
  uint32_t minimumHz = 0;

  uint64_t target(uint64_t hz) const { return hz < minimumHz ? minimumHz : hz; }
};

}  // namespace pianodpu::dp
