// SPDX-License-Identifier: GPL-2.0-or-later
// Unprivileged timed DRAM + LLCC peak hold lease (machdep.piano_dram_hold_ms).
// Host-testable without XNU headers; lock-free atomics allow concurrent readers and writers.
#pragma once

#include <stdint.h>
#ifdef KERNEL
#include <sys/errno.h>
#else
#include <errno.h>
#endif

namespace pianothermal {

class DramHoldLease {
public:
  static constexpr uint32_t kMaxHoldMs = 10000;

  struct Counts {
    uint32_t holds = 0;
    uint32_t releases = 0;
    uint32_t expiries = 0;
    uint32_t refused = 0;
  };

  int set(int32_t ms, uint64_t nowMs)
  {
    if (ms < 0 || uint32_t(ms) > kMaxHoldMs) {
      __atomic_fetch_add(&refused_, 1u, __ATOMIC_RELAXED);
      return EINVAL;
    }
    observeExpiry(nowMs);
    if (ms == 0) {
      __atomic_store_n(&deadlineMs_, 0ull, __ATOMIC_RELEASE);
      __atomic_fetch_add(&releases_, 1u, __ATOMIC_RELAXED);
      return 0;
    }
    const uint64_t span = uint64_t(uint32_t(ms));
    const uint64_t deadline = nowMs > UINT64_MAX - span ? UINT64_MAX : nowMs + span;
    __atomic_store_n(&deadlineMs_, deadline, __ATOMIC_RELEASE);
    __atomic_fetch_add(&holds_, 1u, __ATOMIC_RELAXED);
    return 0;
  }

  void clear(uint64_t nowMs = 0)
  {
    if (nowMs) observeExpiry(nowMs);
    __atomic_store_n(&deadlineMs_, 0ull, __ATOMIC_RELEASE);
  }

  uint32_t remainingMs(uint64_t nowMs) const
  {
    observeExpiry(nowMs);
    const uint64_t deadline = __atomic_load_n(&deadlineMs_, __ATOMIC_ACQUIRE);
    if (!deadline || nowMs >= deadline) return 0;
    const uint64_t left = deadline - nowMs;
    return left > kMaxHoldMs ? kMaxHoldMs : uint32_t(left);
  }

  bool active(uint64_t nowMs) const { return remainingMs(nowMs) > 0; }

  uint32_t holds() const { return __atomic_load_n(&holds_, __ATOMIC_RELAXED); }
  uint32_t releases() const { return __atomic_load_n(&releases_, __ATOMIC_RELAXED); }
  uint32_t expiries() const { return __atomic_load_n(&expiries_, __ATOMIC_RELAXED); }
  uint32_t refused() const { return __atomic_load_n(&refused_, __ATOMIC_RELAXED); }
  Counts counts() const { return {holds(), releases(), expiries(), refused()}; }

private:
  void observeExpiry(uint64_t nowMs) const
  {
    uint64_t deadline = __atomic_load_n(&deadlineMs_, __ATOMIC_ACQUIRE);
    while (deadline != 0 && nowMs >= deadline) {
      if (__atomic_compare_exchange_n(&deadlineMs_, &deadline, 0ull, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&expiries_, 1u, __ATOMIC_RELAXED);
        return;
      }
    }
  }

  mutable uint64_t deadlineMs_ = 0;
  uint32_t holds_ = 0;
  uint32_t releases_ = 0;
  mutable uint32_t expiries_ = 0;
  uint32_t refused_ = 0;
};

}  // namespace pianothermal
