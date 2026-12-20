// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpuModes.h"
#include "../PianoA830/adreno830/platform/sm8750/Sm8750Rpmh.h"

namespace pianodpu::modes {

// SM8750 DPU perf for the bonded panel and one linear 32-bpp surface at unity scale.
// The 35-line prefill fits into VBP + VSYNC, so the base fetch sets the vote.
constexpr uint32_t scanoutAvgKBps(const Mode &mode)
{
  return uint32_t(uint64_t(kPanelWidth) * 4 * modeVtotal(mode) * mode.hz * 120 / 100 / 1000);
}

// Firmware framebuffer OPP: average over the frame, peak over a line time
// with the SM8750 DPU fetch margin. VFP-only modes retain the same peak.
constexpr Sm8750RpmhBandwidth scanoutDdrVote(unsigned hz)
{
  if (!hz) return {};
  const Mode family = familyMode(hz);
  const Mode *mode = family.hz ? &family : &kModes[1];
  for (const Mode &candidate : kModes)
    if (candidate.hz == hz) mode = &candidate;
  return {
    uint32_t(uint64_t(kPanelWidth) * kPanelHeight * 4 * mode->hz / 1000),
    scanoutAvgKBps(*mode),
  };
}

// The fullscreen NV12 video's fetch (piano-dpu-yuv, docs/drivers/dpu.md "YUV base plane, increment 2"): width * height * 1.5 bytes a
// frame at the panel's rate, with the same 20 % margin as the base path for the QSEED prefill. Added to the base vote while the video
// plan is staged; 0 when no video is.
constexpr uint32_t videoFetchKBps(uint32_t width, uint32_t height, uint32_t hz)
{
  return uint32_t(uint64_t(width) * height * 3 / 2 * hz * 120 / 100 / 1000);
}

// The acknowledged video vote the MM0 keeps across a mode switch: the fetch is bytes per frame (kB/s at the hz it was voted at), so a
// switch to another rate re-votes base(new mode) + the same bytes per frame at the new rate; 0 kB/s (no video) is the base word alone.
struct VideoVote {
  uint32_t kbps = 0, hz = 0;
  constexpr void set(uint32_t votedHz, uint32_t votedKBps)
  {
    kbps = votedKBps;
    hz = votedKBps ? votedHz : 0;
  }
  constexpr uint32_t kbpsAt(uint32_t newHz) const
  {
    return kbps && hz ? uint32_t((uint64_t(kbps) * newHz + hz / 2) / hz) : 0;
  }
};

// Keep the reference splash peak when taking over the same DRV-2 resource.
constexpr uint32_t kKmsPeakKBps = 800000;
constexpr uint32_t kMm0PeakKBps = kSplashPeakKBps > kKmsPeakKBps ? kSplashPeakKBps : kKmsPeakKBps;

constexpr uint64_t bcmDivide(uint64_t value, uint32_t divisor)
{
  return value && value < divisor ? 1 : value / divisor;
}

// qns_mem_noc_hf is two 32-byte channels. The Qualcomm BCM voter divides AB
// across channels and IB by the bus width alone, then scales by command-db unit.
constexpr uint32_t mm0Field(uint32_t kbps, uint32_t unit, uint16_t auxWidth, unsigned channels)
{
  const uint64_t scaled = bcmDivide(uint64_t(kbps) * auxWidth, 32 * channels) * 1000;
  const uint64_t vote = bcmDivide(scaled, unit);
  return vote > Sm8750RpmhBcmVoteMask ? Sm8750RpmhBcmVoteMask : uint32_t(vote);
}

struct Mm0Vote {
  uint32_t average = 0, peak = 0;
};

constexpr Mm0Vote mergeDpMm0(Mm0Vote panel, Mm0Vote external, uint32_t panelFloor)
{
  const uint32_t panelAverage = panel.average > panelFloor ? panel.average : panelFloor;
  const uint32_t peak = panel.peak > external.peak ? panel.peak : external.peak;
  if (!external.average || !peak || peak >= Sm8750RpmhBcmVoteMask ||
      uint64_t(panelAverage) + external.average > Sm8750RpmhBcmVoteMask) return {};
  return {panelAverage + external.average, peak};
}

// videoKBps: the video fetch on top of the base scanout, in the average and the peak (the video replaces the BGRA fetch while it is
// staged, but the vote keeps the base and adds: the safe side for an unverified QSEED prefill). 0: the base vote, word for word.
constexpr Mm0Vote mm0Vote(const Mode &mode, uint32_t unit, uint16_t auxWidth, uint32_t videoKBps = 0)
{
  if (!unit || !auxWidth) return {};
  return {mm0Field(scanoutAvgKBps(mode) + videoKBps, unit, auxWidth, 2), mm0Field(kMm0PeakKBps + videoKBps, unit, auxWidth, 1)};
}

}  // namespace pianodpu::modes
