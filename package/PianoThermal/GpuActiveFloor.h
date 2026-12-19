// SPDX-License-Identifier: GPL-2.0-or-later
// The GPU-active CPU floor (2026-12-16, the pad2 knob session of 20261216-s47/cpufloor: pinning both clusters near the top
// with the sweep test knobs gained +2.9 % on GB6's GPU score because the CPU feeds the GPU; idle cost +1.09-1.67 W, so the
// levels ship only while the GPU is at work - never on AC alone: pad2 S48 measured the idle ac-strong hold at +1559 mW
// drain over the floors-off baseline). Stock Android's shape (package/PianoThermal/Perf.h's perf HAL notes): while the GPU
// is busy the launch/gesture hints pin the CPU minimums for the activity window and release them when it ends, under every
// ceiling; the busy percentage itself is kgsl's (the GMU XO power counter, which A830Dcvs::window() reads exactly the same
// way). Mirrored here: a load at or above a threshold over the last ~100 ms engages a floor, ~500 ms below it releases it
// (hysteresis, no flapping), Low Power never engages it, and the result is only a Governor floor request - the thermal
// limit, the skin steps and the hard caps always win.
// The load is the busy time scaled by the GPU clock (2026-12-20, ANALYSIS-cpufreq-c0-hold-1219.md): busy x current clock /
// top clock, the time the window's work would take at the top clock. The first rule engaged on the raw busy percentage
// (40 %), which is not GPU load: with the Apps grid open on pad1 the GPU ran 62-73 % busy at 1,100 MHz and c0 sat pinned at
// 3,532 MHz against a demand of 1.3-2.0 GHz. A compositor burst at 62-73 % is about 65 % of the GPU; the polled busy of GB6's
// GPU workloads inside their scenes is 93-100 % at the top clock (REA-gpu-dcvs-subtest-ramp-1216; package/PianoA830/adreno830/
// tests/test_a830dcvs.cpp, testFpRampResume's table; its onset polls, which straddle an idle gap, read 52-85 %, and Photo Filter
// and Feature Matching were polled at their onset only: 71 % and 83 %). So the floor engages at a benchmark-like load only:
// 85 % of the window, and never at a clock below 85 % of the top however busy (a GPU at 832 MHz cannot be more than 76 % loaded).
// Portable (no IOKit): host-tested by tests/gpu_floor_host.cpp.
#ifndef PIANO_THERMAL_GPU_ACTIVE_FLOOR_H
#define PIANO_THERMAL_GPU_ACTIVE_FLOOR_H
#include <stdint.h>

namespace pianothermal::perf {

struct GpuFloorConfig {
  uint32_t releaseMs = 500;       // continuously below the threshold this long releases an engaged floor
  uint32_t engagePermille = 850;  // engage at or above this window mean of the load (85 %)
};

enum class GpuFloorReason : uint8_t { idle = 0, gpu = 1 };
inline const char *gpuFloorReasonName(GpuFloorReason r) { return r == GpuFloorReason::gpu ? "gpu" : "idle"; }

// PianoThermal feeds the GPU's published 100 ms load mean on each CPU tick. Low Power and battery-low drop the floor at once.
class GpuActiveFloor {
 public:
  void configure(const GpuFloorConfig &c) { config_ = c; }
  void update(uint64_t nowMs, uint32_t loadPermille, bool blocked)
  {
    if (blocked) {
      gpuOn_ = false;
      belowSince_ = 0;
      return;
    }
    if (loadPermille >= config_.engagePermille) {
      belowSince_ = 0;
      if (!gpuOn_) {
        gpuOn_ = true;
        ++engages_;
      }
    } else {
      if (!belowSince_) belowSince_ = nowMs;
      else if (gpuOn_ && nowMs - belowSince_ >= config_.releaseMs) {
        gpuOn_ = false;
        belowSince_ = 0;
        ++releases_;
      }
    }
  }
  bool on() const { return gpuOn_; }
  bool gpuEngaged() const { return gpuOn_; }
  GpuFloorReason reason() const { return gpuOn_ ? GpuFloorReason::gpu : GpuFloorReason::idle; }
  uint32_t engages() const { return engages_; }
  uint32_t releases() const { return releases_; }
  uint64_t belowMs(uint64_t nowMs) const { return belowSince_ && nowMs >= belowSince_ ? nowMs - belowSince_ : 0; }
  void reset()
  {
    gpuOn_ = false;
    belowSince_ = engages_ = releases_ = 0;
  }

 private:
  GpuFloorConfig config_{};
  bool gpuOn_ = false;
  uint64_t belowSince_ = 0;
  uint32_t engages_ = 0, releases_ = 0;
};

// The floor's target at run time (machdep.piano_cpufreq_gpu_floor_mhz, smooth-1220 rounds 3-4). Default 0: no floor, the
// clusters follow demand (lead decision 2026-12-20 for Step 81: the pin's one justification was +2.9 % in one GB6 GPU run on pad2,
// under the 3 % rule, against Weather at 106 C on pad1 with c0 pinned at 3,532 MHz for a demand of 650-1,370 MHz). The sysctl
// stays as the A/B instrument: -1 (kGpuFloorLegacy) the levels of 2026-12-16 (3532 / 3513), N MHz the fastest level at or below N
// on both clusters (never above a cluster's legacy level). The heat gate applies to any non-zero target.
constexpr uint32_t kGpuFloorLegacy = 0xffffffffu;
constexpr uint32_t kGpuFloorShippedMhz = 0;
constexpr uint32_t gpuFloorTargetMhz(uint32_t overrideMhz, uint32_t legacyMhz)
{
  return overrideMhz == kGpuFloorLegacy ? legacyMhz : overrideMhz < legacyMhz ? overrideMhz : legacyMhz;
}
// The request a cluster's governor gets this tick (MHz, 0 none): the engaged floor, cool enough, at the target.
constexpr uint32_t gpuFloorRequestMhz(bool engaged, bool cool, uint32_t overrideMhz, uint32_t legacyMhz)
{
  return engaged && cool ? gpuFloorTargetMhz(overrideMhz, legacyMhz) : 0;
}

// The floor's heat gate (2026-12-20, smooth-1220 round 2): the floor exists to feed a GPU benchmark from a cool CPU; on pad1 Step 80
// Weather's animation held the GPU at 85 % busy near 967-1,100 MHz, the floor engaged in 38 of 50 half-second samples and pinned
// cpu0-5 at 3,532 MHz against a demand of ~650 MHz, with the hottest zones at 101-106 C (the junction limit then dithered the prime
// cluster between 3,801 and 4,320 MHz). Every other boost of this driver already closes on the silicon gate (gate-open / gate-end,
// ceiling - 15 / - 5 C), and stock Android has no GPU-busy CPU floor at all. The floor of a cluster now ends when its hottest
// zone reaches gate-end and may engage again only below gate-open; an invalid reading counts as hot. Portable (host-tested).
class GpuFloorHeatGate {
 public:
  bool allow(bool valid, int32_t hottestDeci, int32_t openDeci, int32_t endDeci)
  {
    if (!valid || hottestDeci >= endDeci) {
      if (!hot_) ++closes_;
      hot_ = true;
    } else if (hottestDeci < openDeci) {
      hot_ = false;
    }
    return !hot_;
  }
  bool hot() const { return hot_; }
  uint32_t closes() const { return closes_; }

 private:
  bool hot_ = false;
  uint32_t closes_ = 0;
};

}  // namespace pianothermal::perf

#endif
