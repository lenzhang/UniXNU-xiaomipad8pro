// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb
// Copyright (c) 2026 Leo Zhang. Copyright (c) 2026 yzddMr6 and contributors.
// Adapted from CameraStream.h and CameraLease.h. See n61/NOTICE-full-antiband-1227.md.
#pragma once
#include "CameraHw.h"
#include "CameraTables.h"

namespace pianocamera {

inline bool validAntiBandingHz(uint64_t hz) { return hz == 0 || hz == 50 || hz == 60; }

// The fixed timing clocks from Piano's S5KJN1 and OV32D40 drivers. Neither the
// CSID sequence nor the readout offset depends on the user's mains selection.
inline uint32_t sensorPixelRate(bool rear) { return rear ? 560000000u : 400000000u; }

// Exposure lines per optical cycle. Keep Piano's rational grid so that the
// longest shutter rounds once, even when it integrates several cycles.
struct ShutterGrid {
  uint64_t numerator = 0, denominator = 1;

  uint32_t lines(unsigned periods) const
  {
    return uint32_t((periods * numerator + denominator / 2) / denominator);
  }

  uint32_t atMost(uint32_t limit) const
  {
    if (limit < lines(1) || !numerator) return limit;
    const unsigned periods = unsigned(((uint64_t(limit) + 1) * denominator - 1 - denominator / 2) / numerator);
    return lines(periods);
  }

  uint32_t snap(uint32_t x, uint32_t maxLines) const
  {
    const auto band = lines(1);
    if (!band || band > maxLines || uint64_t(x) * 6 < uint64_t(band) * 5) return x;
    return x < band ? band : atMost(x);
  }
};

inline ShutterGrid shutterGrid(const CameraTableMode &mode, bool rear, unsigned hz)
{
  if (!hz || !validAntiBandingHz(hz)) return {};
  // OV coarse exposure is in sensor VTS rows, spanning b/c output lines.
  const uint32_t line = rear ? mode.a : mode.a * (mode.b / mode.c);
  return {sensorPixelRate(rear), uint64_t(2) * hz * line};
}

inline ShutterGrid measuredGrid(uint32_t vts, uint32_t frameUs, unsigned hz)
{
  if (!vts || !frameUs || !hz || !validAntiBandingHz(hz)) return {};
  return {uint64_t(vts) * 500000, uint64_t(frameUs) * hz};
}

struct LiveBanding {
  ShutterGrid grid;
  uint64_t firstUs = 0, firstSeq = 0;
  unsigned stage = 0;

  // As in the donor, refine at six and thirty sensor intervals. The CSID
  // sequence accounts for missing frames and is independent of output pacing.
  template <class O>
  void observe(O &ops, uint64_t us, uint64_t seq, uint32_t vts, unsigned hz)
  {
    if (!hz || stage == 2) return;
    if (!firstSeq) {
      firstUs = us;
      firstSeq = seq;
      return;
    }
    const uint64_t span = seq - firstSeq;
    const unsigned want = span >= 30 ? 2u : span >= 6 ? 1u : 0u;
    if (want <= stage || us <= firstUs) return;
    const uint64_t frameUs = (us - firstUs) / span;
    if (frameUs < 15000 || frameUs > 60000) return; // donor live-mode measurement window
    grid = measuredGrid(vts, uint32_t(frameUs), hz);
    stage = want;
    ops.note("abi2 live anti-banding stage=%u %uHz span=%llu frameUs=%u band=%u",
             stage, hz, (unsigned long long)span, uint32_t(frameUs), grid.lines(1));
  }
};

// Live exposure first, then the nearest analogue gain. The maximum shutter
// is the last complete cycle inside the mode's exposure margin, when one fits.
inline void aeLiveSplit(const ExposureFacts &f, uint32_t maxLines, const ShutterGrid &grid, uint64_t ev, uint32_t &e, uint32_t &g)
{
  const uint32_t cap = grid.atMost(maxLines);
  const uint64_t ideal = ev / f.gMin;
  e = grid.snap(ideal < f.eMin ? f.eMin : ideal > cap ? cap : uint32_t(ideal), maxLines);
  if (e < f.eMin) e = f.eMin;
  const uint64_t gain = ev / e + (ev % e >= (e + 1) / 2);
  g = gain < f.gMin ? f.gMin : gain > f.gMax ? f.gMax : uint32_t(gain);
}

}  // namespace pianocamera
