// SPDX-License-Identifier: GPL-2.0-or-later
// The GPU-active CPU floor (2026-12-16, the pad2 knob session of 20261216-s47/cpufloor: pinning both clusters near the top
// with the sweep test knobs gained +2.9 % on GB6's GPU score because the CPU feeds the GPU; idle cost +1.09-1.67 W, so the
// levels ship only while the GPU is active - never on AC alone: pad2 S48 measured the idle ac-strong hold at +1559 mW
// drain over the floors-off baseline). Stock Android's shape (package/PianoThermal/Perf.h's perf HAL notes): while the GPU
// is busy the launch/gesture hints pin the CPU minimums for the activity window and release them when it ends, under every
// ceiling; the busy percentage itself is kgsl's (the GMU XO power counter, which A830Dcvs::window() reads exactly the same
// way). Mirrored here: the busy of the last ~100 ms at or above a threshold engages a floor, ~500 ms below it releases it
// (hysteresis, no flapping), Low Power never engages it, and the result is only a Governor floor request - the thermal
// limit, the skin steps and the hard caps always win.
// Portable (no IOKit): host-tested by tests/gpu_floor_host.cpp.
#ifndef PIANO_THERMAL_GPU_ACTIVE_FLOOR_H
#define PIANO_THERMAL_GPU_ACTIVE_FLOOR_H
#include <stdint.h>

namespace pianothermal::perf {

struct GpuFloorConfig {
  uint32_t windowMs = 100;        // the averaging window of the busy percentage
  uint32_t releaseMs = 500;       // continuously below the threshold this long releases an engaged floor
  uint32_t engagePermille = 400;  // engage at or above this window mean (40 %)
};

enum class GpuFloorReason : uint8_t { idle = 0, gpu = 1 };
inline const char *gpuFloorReasonName(GpuFloorReason r) { return r == GpuFloorReason::gpu ? "gpu" : "idle"; }

// One policy object, fed from the CPU thread only (PianoThermal's cpuTick); the sysctl reads the published atomics.
// sample(): one closed DCVS window (A830Dcvs::window), its close timestamp and its busy time; a timestamp at or before the
// last fed one is ignored (the poll can outlast the window). update(): once per tick - the window mean over the last
// windowMs engages (immediately at the threshold) or, after releaseMs continuously below it, releases; the floor follows GPU
// activity only (no AC hold: S48 measured it at +1559 mW idle drain); blocked (Low Power, battery-low) never engages and
// drops an engaged floor at once.
class GpuActiveFloor {
 public:
  void configure(const GpuFloorConfig &c) { config_ = c; }
  void sample(uint64_t nowMs, uint64_t busyNs)
  {
    if (count_ && nowMs <= at_[ (head_ + kRing - 1) % kRing ]) return;
    at_[head_] = nowMs;
    busy_[head_] = busyNs;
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
    if (mean(nowMs) >= config_.engagePermille) {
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
  uint32_t avgPermille(uint64_t nowMs) const { return mean(nowMs); }
  uint64_t belowMs(uint64_t nowMs) const { return belowSince_ && nowMs >= belowSince_ ? nowMs - belowSince_ : 0; }
  void reset()
  {
    head_ = count_ = 0;
    gpuOn_ = false;
    belowSince_ = engages_ = releases_ = 0;
  }

 private:
  // the busy time of the windows that closed within the last windowMs, per mille of it (0 without a fresh window)
  uint32_t mean(uint64_t nowMs) const
  {
    const uint64_t cutoff = nowMs > config_.windowMs ? nowMs - config_.windowMs : 0;
    uint64_t busy = 0;
    for (unsigned i = 0; i < count_; ++i) {
      const unsigned idx = (head_ + kRing - 1 - i) % kRing;
      if (at_[idx] <= cutoff) break;
      busy += busy_[idx];
    }
    const uint64_t avg = busy / (uint64_t(config_.windowMs) * 1000u);   // ns / (ms x 1000) = per mille
    return avg > 1000u ? 1000u : uint32_t(avg);
  }
  static constexpr unsigned kRing = 32;
  uint64_t at_[kRing] = {}, busy_[kRing] = {};
  unsigned head_ = 0, count_ = 0;
  GpuFloorConfig config_{};
  bool gpuOn_ = false;
  uint64_t belowSince_ = 0;
  uint32_t engages_ = 0, releases_ = 0;
};

}  // namespace pianothermal::perf

#endif