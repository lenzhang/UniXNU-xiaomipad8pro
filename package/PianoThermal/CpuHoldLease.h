// SPDX-License-Identifier: GPL-2.0-or-later
// A timed floor under both clusters' clocks, for a program whose CPU work comes in turns with the NPU's or the GPU's
// (machdep.piano_cpufreq_hold_ms, any process; the level: machdep.piano_cpufreq_hold_mhz, root). The rules are DramHoldLease.h's:
// a later write replaces the window, 0 gives it back, anything else is refused and leaves a running lease alone.
// It ends by itself: nobody has to notice that the writer is gone. A floor for the demand only, every ceiling stays above it.
//
// Times are in the caller's clock (mach ticks in the driver). The writers hold the caller's lock; live() and khz() need none: the
// scheduler's callbacks ask them. Portable; host-tested by tests/scene_host.cpp.
#pragma once
#include <stdint.h>
#include "DramHoldLease.h"

namespace pianothermal {

class CpuHoldLease {
 public:
  static constexpr int32_t kMaxHoldMs = int32_t(DramHoldLease::kMaxHoldMs);
  static constexpr uint32_t kDefaultMhz = 3072, kMaxMhz = 5000;

  static constexpr bool valid(int32_t ms) { return ms >= 0 && ms <= kMaxHoldMs; }

  // span: ms in the caller's clock. EBUSY while the tablet goes to sleep.
  int set(int32_t ms, uint64_t now, uint64_t span)
  {
    if (!valid(ms)) return EINVAL;
    if (ms && barred_) return EBUSY;
    const bool was = live(now);
    settle(now);
    if (ms && !was) __atomic_fetch_add(&taken_, 1u, __ATOMIC_RELAXED);
    since_ = now;
    __atomic_store_n(&until_, ms ? now + span : 0, __ATOMIC_RELEASE);
    return 0;
  }
  // The tablet's sleep: no lease lasts into it, none starts in it.
  void bar(bool on, uint64_t now)
  {
    barred_ = on;
    if (on) set(0, now, 0);
  }

  bool live(uint64_t now) const { return now < until(); }
  uint64_t until() const { return __atomic_load_n(&until_, __ATOMIC_ACQUIRE); }
  // The clock held now, 0 none.
  uint32_t khz(uint64_t now) const { return live(now) ? __atomic_load_n(&khz_, __ATOMIC_RELAXED) : 0; }
  void setKhz(uint32_t khz) { __atomic_store_n(&khz_, khz, __ATOMIC_RELAXED); }

  // How often it was taken (a renewal in time is the same lease) and for how long in all.
  uint32_t taken() const { return __atomic_load_n(&taken_, __ATOMIC_RELAXED); }
  uint64_t held(uint64_t now) const { return held_ + lasted(now); }

 private:
  uint64_t lasted(uint64_t now) const
  {
    const uint64_t to = now < until_ ? now : until_;
    return to > since_ ? to - since_ : 0;
  }
  void settle(uint64_t now) { held_ += lasted(now); }

  uint64_t until_ = 0, since_ = 0, held_ = 0;
  uint32_t khz_ = kDefaultMhz * 1000 + 999;   // Governor.h's capKhz: the whole MHz
  uint32_t taken_ = 0;
  bool barred_ = false;
};

}  // namespace pianothermal
