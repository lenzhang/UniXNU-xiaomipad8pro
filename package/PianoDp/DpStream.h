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

constexpr PixelClock pixelClock(DpLink link, uint32_t hz)
{
  if (!validDpLink(link) || link.rateKhz > kPianoDpMaxRateKhz || !hz) return {};
  const uint32_t parent = link.rateKhz * (link.rateKhz == kDpHbr2Khz ? 2500u : 5000u);
  if (hz > parent) return {};
  uint32_t a = hz, b = parent;
  while (b) {
    const uint32_t rem = a % b;
    a = b;
    b = rem;
  }
  uint32_t m = hz / a, n = parent / a;
  if (n > 0xffff) {
    // Choose the closest 16-bit fraction by walking continued-fraction
    // convergents. On the limit, also consider the last partial quotient.
    uint32_t prevM = 0, prevN = 1, nextM = 1, nextN = 0;
    while (n) {
      const uint32_t q = m / n;
      const uint32_t cap = nextN ? (0xffff - prevN) / nextN : q;
      if (q > cap) {
        prevM += cap * nextM;
        prevN += cap * nextN;
        const auto error = [hz, parent](uint32_t num, uint32_t den) {
          const int64_t difference = int64_t(hz) * den - int64_t(parent) * num;
          return uint64_t(difference < 0 ? -difference : difference);
        };
        if (error(prevM, prevN) * nextN < error(nextM, nextN) * prevN) {
          nextM = prevM;
          nextN = prevN;
        }
        break;
      }
      const uint32_t followingM = prevM + q * nextM, followingN = prevN + q * nextN;
      prevM = nextM;
      prevN = nextN;
      nextM = followingM;
      nextN = followingN;
      const uint32_t rest = m % n;
      m = n;
      n = rest;
    }
    m = nextM;
    n = nextN;
  }
  if (!m || !n) return {};
  if (m == n) return {0, 0, 0, 0x0201};
  return {m, ~(n - m) & 0xffff, ~n & 0xffff, 0x2201};
}

} // namespace pianodp
