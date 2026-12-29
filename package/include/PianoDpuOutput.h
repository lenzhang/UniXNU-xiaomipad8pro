// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 drivers/common/include/Sm8750DpuOutput.h
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The timing PianoDpu's external output is started with, the DSC configuration of a compressed picture and the mixers it takes.
// Header only: PianoDp's mode list asks the same.
#pragma once
#include <stdint.h>
#include "PianoDpTiming.h"

namespace pianodpu::external {

// A picture compressed with VESA DSC at 8 bits per component and per pixel, RGB, in the terms of Linux's drm_dsc_config. The
// constants are the rate control of drm_dsc_helper.c at these depths, which the encoders and the sink's picture parameter set are
// both given. slices 0: not compressed.
struct DscConfig {
  static constexpr uint32_t kBpc = 8, kBpp = 8;
  static constexpr uint32_t kInitialXmitDelay = 512, kInitialScaleValue = 32, kInitialOffset = 6144, kFirstLineBpgOffset = 12;
  static constexpr uint32_t kFlatnessMinQp = 3, kFlatnessMaxQp = 12, kRcModelSize = 8192, kRcEdgeFactor = 6,
                            kRcQuantIncrLimit = 11, kRcTgtOffset = 3;
  static constexpr uint8_t kRcBufThresh[14] = {14, 28, 42, 56, 70, 84, 98, 105, 112, 119, 121, 123, 125, 126};
  struct Range {
    uint8_t minQp, maxQp;
    int8_t bpgOffset;
  };
  // rc_parameters_pre_scr and rc_parameters_1_2_444, which differ in the last five.
  static constexpr Range kRcRanges[2][15] = {
    {{0, 4, 2}, {0, 4, 0}, {1, 5, 0}, {1, 6, -2}, {3, 7, -4}, {3, 7, -6}, {3, 7, -8}, {3, 8, -8}, {3, 9, -8}, {3, 10, -10},
     {5, 11, -10}, {5, 12, -12}, {5, 13, -12}, {7, 13, -12}, {13, 15, -12}},
    {{0, 4, 2}, {0, 4, 0}, {1, 5, 0}, {1, 6, -2}, {3, 7, -4}, {3, 7, -6}, {3, 7, -8}, {3, 8, -8}, {3, 9, -8}, {3, 10, -10},
     {5, 10, -10}, {5, 11, -12}, {5, 11, -12}, {9, 12, -12}, {12, 13, -12}},
  };

  uint8_t slices = 0;         // of a line, 2 or 4; 0: not compressed
  uint8_t versionMinor = 0;   // DSC 1.1 or 1.2
  uint8_t lineBufDepth = 0;
  bool blockPred = false;
  uint16_t width = 0, height = 0, sliceWidth = 0, sliceHeight = 0;   // at a byte per pixel a slice's chunk is as long as it is wide
  uint16_t initialDecDelay = 0, scaleIncrementInterval = 0, scaleDecrementInterval = 0, nflBpgOffset = 0, sliceBpgOffset = 0,
           finalOffset = 0;

  constexpr const Range (&rcRanges() const)[15] { return kRcRanges[versionMinor == 2]; }
  constexpr uint32_t lineClocks() const { return (width + 5u) / 6; }   // INTF0's of two pixels, six bytes each
  constexpr bool operator==(const DscConfig &) const = default;
};

struct Timing {
  uint32_t width, hfp, hsync, hbp;
  uint32_t height, vfp, vsync, vbp;
  uint32_t pixelKhz;
  bool hsyncLow, vsyncLow;   // the pulse is low
  DscConfig dsc{};
  constexpr bool operator==(const Timing &) const = default;
  constexpr uint32_t htotal() const { return width + hfp + hsync + hbp; }
  constexpr uint32_t vtotal() const { return height + vfp + vsync + vbp; }
};

constexpr Timing timing(const pianodp::DpExternalTiming &t, const DscConfig &dsc = {})
{
  const auto &h = t.horizontal, &v = t.vertical;
  return {h.active, h.frontPorch, h.syncWidth, h.backPorch, v.active, v.frontPorch, v.syncWidth, v.backPorch,
          t.pixelHz / 1000, !h.positiveSync, !v.positiveSync, dsc};
}

// A mixer's part of the lines at dpu_plane.c _dpu_plane_calc_clk's rate with clk_inefficiency_factor 105.
constexpr uint64_t mixerKhz(const Timing &t, unsigned mixers)
{
  return mixers && t.htotal() ? uint64_t(t.pixelKhz) * t.width / t.htotal() * 105 / 100 / mixers : 0;
}

// The mixers a timing takes, 0 when two are too few. Linux: DEFAULT_DPU_OUTPUT_LINE_WIDTH a mixer, and its part of the lines under
// the MDP clock's 575 MHz. A compressed timing takes both: each has an encoder behind it.
constexpr uint32_t kMixerWidth = 2560, kMdpKhz = 575000;
constexpr unsigned mixers(const Timing &t, bool dsc = false)
{
  if (!t.width || !t.height || !t.pixelKhz) return 0;
  for (unsigned n = dsc ? 2 : 1; n <= 2; ++n)
    if (t.width <= n * kMixerWidth && mixerKhz(t, n) <= kMdpKhz && t.width % n == 0) return n;
  return 0;
}

}  // namespace pianodpu::external
