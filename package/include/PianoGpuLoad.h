// SPDX-License-Identifier: MIT
#ifndef PIANO_GPU_LOAD_H
#define PIANO_GPU_LOAD_H

#include <stdint.h>

extern "C" uint64_t adreno830_dcvs_load();

struct PianoGpuLoad {
  static constexpr uint64_t kWindowMs = 100;
  static constexpr uint64_t kNsPerMs = 1000000;
  uint32_t busyPermille, loadPermille;

  // Two 10-bit values and the close time in milliseconds fit in one atomically published word.
  uint64_t pack(uint64_t closeNs) const
  {
    return (closeNs / kNsPerMs << 20) | (uint64_t(busyPermille) << 10) | loadPermille;
  }
  static PianoGpuLoad recent(uint64_t packed, uint64_t nowMs)
  {
    const uint64_t closeMs = packed >> 20;
    if (nowMs >= closeMs && nowMs - closeMs >= kWindowMs) return {};
    return {uint32_t(packed >> 10) & 1023u, uint32_t(packed) & 1023u};
  }
};

// The GPU service thread owns the history. Aggregate at each close so a slower CPU poll cannot miss intervening windows.
class PianoGpuLoadHistory {
 public:
  PianoGpuLoad close(uint64_t endNs, uint64_t spanNs, uint64_t busyNs, uint32_t khz, uint32_t topKhz)
  {
    windows_[head_] = {endNs, spanNs, busyNs, busyNs * khz / topKhz};
    head_ = (head_ + 1) % kRing;
    if (count_ < kRing) ++count_;

    const uint64_t cutoff = endNs > kWindowNs ? endNs - kWindowNs : 0;
    uint64_t busy = 0, load = 0;
    for (unsigned i = 0; i < count_; ++i) {
      const Window &w = windows_[(head_ + kRing - 1 - i) % kRing];
      if (w.endNs <= cutoff) break;
      const uint64_t inside = w.endNs - cutoff;
      if (inside < w.spanNs) {
        // Within a partial window only the average duty is known. Prorate the oldest window at the cutoff.
        busy += w.busyNs * inside / w.spanNs;
        load += w.loadNs * inside / w.spanNs;
        break;
      }
      busy += w.busyNs;
      load += w.loadNs;
    }
    return {uint32_t(busy / (kWindowNs / 1000)), uint32_t(load / (kWindowNs / 1000))};
  }

  void reset() { head_ = count_ = 0; }

 private:
  static constexpr unsigned kRing = 32;
  static constexpr uint64_t kWindowNs = PianoGpuLoad::kWindowMs * PianoGpuLoad::kNsPerMs;
  struct Window { uint64_t endNs, spanNs, busyNs, loadNs; };
  Window windows_[kRing] = {};
  unsigned head_ = 0, count_ = 0;
};

#endif
