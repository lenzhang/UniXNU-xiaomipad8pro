// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpExternalModes.h"
#include "../include/PianoDpDisplay.h"

namespace pianodp {

constexpr DpExternalTiming kTest1080p60{
  {2200, 1920, 44, 148, 88, true}, {1125, 1080, 5, 36, 4, true}, 148500000, 60u << 16,
};

inline pianodpd::Sink displaySink(const EdidInfo &edid)
{
  return {edid.vendorCode, edid.productCode, edid.widthMm, edid.heightMm, edid.serial,
          edid.week, edid.year, edid.name};
}

struct PixelClock {
  uint32_t m, n, d, cfg;
};

// PIXEL0's MND words for m/n of the PHY's vco_div clock (clk-rcg2.c: D at half of N, within what M and N allow).
constexpr PixelClock pixelClock(uint32_t m, uint32_t n)
{
  if (!m || m > n || n > 0xffff) return {};
  if (m == n) return {0, 0, 0, 0x0201};
  const uint32_t twice = 2 * (n - m), d = n > twice ? (twice > m ? twice : m) : n;
  return {m, ~(n - m) & 0xffff, ~d & 0xffff, 0x2201};
}

} // namespace pianodp
