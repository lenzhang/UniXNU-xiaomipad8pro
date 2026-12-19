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
  uint32_t windowMs = 100;        // the averaging window of the load
  uint32_t releaseMs = 500;       // continuously below the threshold this long releases an engaged floor
  uint32_t engagePermille = 850;  // engage at or above this window mean of the load (85 %)
};

enum class GpuFloorReason : uint8_t { idle = 0, gpu = 1 };
inline const char *gpuFloorReasonName(GpuFloorReason r) { return r == GpuFloorReason::gpu ? "gpu" : "idle"; }

// One policy object, fed from the CPU thread only (PianoThermal's cpuTick); the sysctl reads the published atomics.
// feed(): the last closed DCVS window as adreno830_dcvs_window reports it. A window's load time is busy x clock / top clock.
// update(): once per tick - the load mean over the last windowMs engages (immediately
// at the threshold) or, after releaseMs continuously below it, releases; the floor follows GPU activity only (no AC hold: S48
// measured it at +1559 mW idle); blocked (Low Power, battery-low) never engages and drops an engaged floor at once.
class GpuActiveFloor {
 public:
  void configure(const GpuFloorConfig &c) { config_ = c; }
  // A report of adreno830_dcvs_window (A830Dcvs::lastWindow): [0] busy permille, [1] close timestamp (ns), [2] busy time (ns),
  // [3] the GPU clock the window ran at (kHz), [4] the table's top clock (kHz). A report without a timestamp, or one at or before
  // the last one fed (the poll can outlast the window), is ignored; true when it was fed.
  bool feed(const uint64_t window[5])
  {
    if (!window[1] || window[1] <= fedNs_) return false;
    fedNs_ = window[1];
    sample(window[1] / 1000000ull, window[2], uint32_t(window[3]), uint32_t(window[4]));
    return true;
  }
  // One closed DCVS window: its close timestamp (ms), its busy time, the GPU clock it ran at and the table's top clock (kHz); a
  // timestamp at or before the last fed one is ignored.
  void sample(uint64_t nowMs, uint64_t busyNs, uint32_t khz, uint32_t topKhz)
  {
    if (count_ && nowMs <= at_[ (head_ + kRing - 1) % kRing ]) return;
    at_[head_] = nowMs;
    busy_[head_] = busyNs;
    load_[head_] = topKhz ? busyNs * khz / topKhz : 0;
    head_ = (head_ + 1) % kRing;
    if (count_ < kRing) ++count_;
  }
  // acStrong is accepted but deliberately unused: the S48 ac-strong idle hold cost +1559 mW at idle (pad2 S48, 5351 mW
  // against the 3792 mW floors-off baseline); the floor follows GPU activity only.
  void update(uint64_t nowMs, bool /*acStrong*/, bool blocked)
  {
    if (blocked) {
      gpuOn_ = false;
      belowSince_ = 0;
      return;
    }
    if (mean(load_, nowMs) >= config_.engagePermille) {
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
  // the load mean (busy scaled by the clock) and the raw busy mean of the windows that closed within the last windowMs, per mille
  uint32_t avgPermille(uint64_t nowMs) const { return mean(load_, nowMs); }
  uint32_t busyPermille(uint64_t nowMs) const { return mean(busy_, nowMs); }
  uint64_t belowMs(uint64_t nowMs) const { return belowSince_ && nowMs >= belowSince_ ? nowMs - belowSince_ : 0; }
  void reset()
  {
    head_ = count_ = 0;
    gpuOn_ = false;
    belowSince_ = engages_ = releases_ = 0;
    fedNs_ = 0;
  }

 private:
  static constexpr unsigned kRing = 32;
  // the ring's values of the windows that closed within the last windowMs over that window (ns / (ms x 1000) = per mille;
  // 0 without a fresh window), at most 1000
  uint32_t mean(const uint64_t (&ring)[kRing], uint64_t nowMs) const
  {
    const uint64_t cutoff = nowMs > config_.windowMs ? nowMs - config_.windowMs : 0;
    uint64_t sum = 0;
    for (unsigned i = 0; i < count_; ++i) {
      const unsigned idx = (head_ + kRing - 1 - i) % kRing;
      if (at_[idx] <= cutoff) break;
      sum += ring[idx];
    }
    const uint64_t avg = sum / (uint64_t(config_.windowMs) * 1000u);
    return avg > 1000u ? 1000u : uint32_t(avg);
  }
  uint64_t at_[kRing] = {}, busy_[kRing] = {}, load_[kRing] = {};
  unsigned head_ = 0, count_ = 0;
  GpuFloorConfig config_{};
  bool gpuOn_ = false;
  uint64_t belowSince_ = 0;
  uint64_t fedNs_ = 0;   // the close timestamp of the last window fed
  uint32_t engages_ = 0, releases_ = 0;
};

}  // namespace pianothermal::perf

#endif
