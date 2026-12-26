// SPDX-License-Identifier: GPL-2.0-only
// Private to PianoDp. The DPU shares raster admission only.
#pragma once
#include "DpStream.h"
#include "DpQmpPhy.h"
#include "DpStreamMath.h"

namespace pianodp {

struct StreamPlan {
  DpLink link{};
  uint32_t fullHz = 0, active = 0, total = 0;
  sm8750dp::DpMvidNvid mn{};
  sm8750dp::DpTransferUnit tu{};

  bool matches(DpLink l, uint32_t hz, uint32_t width, uint32_t period) const
  {
    return fullHz && fullHz == hz && active == width && total == period &&
           link.rateKhz == l.rateKhz && link.lanes == l.lanes;
  }
};

// Called only on the DP worker, before taking the DPU request lock. Full
// raster here, independent of the half-rate WideBus PIXEL0 synthesizer.
inline StreamPlan planStream(DpLink link, uint32_t fullHz, uint32_t active, uint32_t total)
{
  DpQmpPhySettings phy;
  if (!validDpLink(link) || !lookupDpQmpPhy(link.rateKhz, {}, phy) ||
      !fullHz || fullHz % 1000 || fullHz / 1000 > kDpExternalMaxPixelKhz ||
      active > 3840 || total > UINT16_MAX || total <= active) return {};
  const uint32_t khz = fullHz / 1000, parent = phy.rate->vco_div_clk_hz / 1000;
  // The same payload ceiling as dpStreamFits. Even the largest trial
  // average must leave a whole TU per lane (effective's divisor). A single
  // pixel of delay must fit the 10-bit count. Bound the unmoderated delay
  // before packing so it cannot wrap the high half of VALID_BOUNDARY.
  if (!parent || khz > parent || uint64_t(khz) * 24 * kDpTuSize > uint64_t(dpLinkPayloadKbps(link)) * kDpTuMaxValidSymbols ||
      active * 3 < 64 * link.lanes || uint64_t(khz) * 1023 < link.rateKhz ||
      uint64_t(active + 7) * link.rateKhz > uint64_t(65535 - 64) * khz) return {};
  const auto fraction = sm8750dp::dpPixelFraction(khz, parent);
  if (!fraction.m || !fraction.n) return {};
  const auto mn = sm8750dp::dpMvidNvid(fraction, link.rateKhz);
  if (!mn.m || !mn.n || mn.m > 0xffffff || mn.n > 0xffffff) return {};
  const auto tu = sm8750dp::dpTransferUnit(khz, active, total - active, link.rateKhz, link.lanes);
  if (!tu.tu || (tu.validBoundary >> 16) > 1023) return {};
  return {link, fullHz, active, total, mn, tu};
}

} // namespace pianodp
