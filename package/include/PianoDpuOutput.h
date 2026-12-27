// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 drivers/common/include/Sm8750DpuOutput.h
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The timing PianoDpu's external output is started with, and the mixers it takes. Header only: PianoDp's mode list asks the same.
#pragma once
#include <stdint.h>
#include "PianoDpTiming.h"

namespace pianodpu::external {

struct Timing {
  uint32_t width, hfp, hsync, hbp;
  uint32_t height, vfp, vsync, vbp;
  uint32_t pixelKhz;
  bool hsyncLow, vsyncLow;   // the pulse is low
  constexpr bool operator==(const Timing &) const = default;
  constexpr uint32_t htotal() const { return width + hfp + hsync + hbp; }
  constexpr uint32_t vtotal() const { return height + vfp + vsync + vbp; }
};

constexpr Timing timing(const pianodp::DpExternalTiming &t)
{
  const auto &h = t.horizontal, &v = t.vertical;
  return {h.active, h.frontPorch, h.syncWidth, h.backPorch, v.active, v.frontPorch, v.syncWidth, v.backPorch,
          t.pixelHz / 1000, !h.positiveSync, !v.positiveSync};
}

// A mixer's part of the lines at dpu_plane.c _dpu_plane_calc_clk's rate with clk_inefficiency_factor 105.
constexpr uint64_t mixerKhz(const Timing &t, unsigned mixers)
{
  return mixers && t.htotal() ? uint64_t(t.pixelKhz) * t.width / t.htotal() * 105 / 100 / mixers : 0;
}

// The mixers a timing takes, 0 when two are too few. Linux: DEFAULT_DPU_OUTPUT_LINE_WIDTH a mixer, and its part of the lines under
// the MDP clock's 575 MHz.
constexpr uint32_t kMixerWidth = 2560, kMdpKhz = 575000;
constexpr unsigned mixers(const Timing &t)
{
  if (!t.width || !t.height || !t.pixelKhz) return 0;
  for (unsigned n = 1; n <= 2; ++n)
    if (t.width <= n * kMixerWidth && mixerKhz(t, n) <= kMdpKhz && t.width % n == 0) return n;
  return 0;
}

}  // namespace pianodpu::external
