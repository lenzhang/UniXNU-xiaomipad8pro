// SPDX-License-Identifier: GPL-2.0-only
// What one stream on a link is run with. Private to PianoDp.
// Adapted portions: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 drivers/soc/dp/DpSource.h (GPL-2.0-only)
// Copyright (c) 2012-2020, The Linux Foundation. All rights reserved.
// Copyright (c) 2026 hvp4cjj6yj
#pragma once
#include "DpStream.h"
#include "DpQmpPhy.h"
#include "DpStreamMath.h"

namespace pianodp {

struct StreamPlan {
  DpLink link{};
  DpExternalTiming mode{};
  sm8750dp::DpFraction clock{};   // the pixel clock the interface runs at (two pixels a clock), of the PHY's vco_div
  sm8750dp::DpMvidNvid mn{};      // MSA M/N of the full pixel clock
  sm8750dp::DpTransferUnit tu{};
  pianodpu::external::DscConfig dsc{};   // slices 0: uncompressed

  explicit operator bool() const { return clock.m; }
  bool matches(DpLink l, const DpExternalTiming &t) const
  {
    return *this && mode == t && link.rateKhz == l.rateKhz && link.lanes == l.lanes;
  }
};

// Called only on the DP worker, before taking the DPU request lock: the transfer unit is a search.
inline StreamPlan planStream(DpLink link, const DpExternalTiming &mode, const pianodpu::external::DscConfig &dsc = {})
{
  DpQmpPhySettings phy;
  const uint32_t khz = mode.pixelHz / 1000;
  if (!validDpLink(link) || !lookupDpQmpPhy(link.rateKhz, {}, phy) || !khz) return {};
  const uint32_t vcoKhz = phy.rate->vco_div_clk_hz / 1000;
  // The PHY's link clock (and its vco_div) runs 0.223 % slow on average: program the pixel RCG and size the TU for the
  // raised pixel clock, and MSA M/N (from the same fraction) follows it, so the sink sees the advertised 120.000 Hz.
  // INTF0 counts pairs of pixels: the pixel RCG runs at half, MSA and the transfer unit keep the full rate.
  const uint32_t wanted = sm8750dp::dpSpreadKhz(khz);
  if (wanted / 2 > vcoKhz) return {};
  const auto clock = sm8750dp::dpPixelFraction(wanted / 2, vcoKhz);
  const auto pixel = sm8750dp::dpPixelFraction(wanted, vcoKhz);
  const auto &h = mode.horizontal;
  return {link, mode, clock, sm8750dp::dpMvidNvid(pixel, link.rateKhz),
          sm8750dp::dpTransferUnit(wanted, h.active, h.total - h.active, link.rateKhz, link.lanes, dsc.slices), dsc};
}

}  // namespace pianodp
