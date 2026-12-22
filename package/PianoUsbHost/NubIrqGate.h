// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang. The nub's interrupt gate: enabled / in-flight / quiescing, free of kernel types so a host test runs it.
//
// Two different drains, deliberately:
//   - unregisterDrain(): what IOKit's unregisterInterrupt needs. Apple's family registers, unregisters and registers interrupt source 0
//     again during AppleUSBXHCI::start() and recovery. Mask the line and keep
//     the source disabled until a new handler is published.
//   - teardownDrain(): appleDown()'s one-way latch, cleared by reopen().
#pragma once
#include <stdint.h>

namespace pianousbhost {

enum class AppleDownResult : uint8_t { stopped, drainUnconfirmed, terminationUnconfirmed };

// Terminate waits for the subtree to finalize. The interrupt can still
// deliver command completions during that wait in v2. If termination is still
// pending, keep servicing it with the controller and DMA pinned.
template <class Drain, class Terminate>
AppleDownResult appleDownOrder(bool v2, Drain drain, Terminate terminate)
{
  if (!v2 && !drain()) return AppleDownResult::drainUnconfirmed;
  if (!terminate(v2 ? 2000u : 5000u)) return AppleDownResult::terminationUnconfirmed;
  if (v2 && !drain()) return AppleDownResult::drainUnconfirmed;
  return AppleDownResult::stopped;
}

struct NubIrqGate {
  uint32_t inFlight = 0;
  bool enabled() const { return (__atomic_load_n(&state_, __ATOMIC_SEQ_CST) & kMode) == kEnabled; }
  bool quiescing() const { return (__atomic_load_n(&state_, __ATOMIC_SEQ_CST) & kTeardown) != 0; }

  // The caller's handler call is bracketed by enter()/leave(); it runs only when enter() returns true.
  bool enter()
  {
    __atomic_add_fetch(&inFlight, 1u, __ATOMIC_SEQ_CST);
    return enabled();
  }
  void leave() { __atomic_sub_fetch(&inFlight, 1u, __ATOMIC_SEQ_CST); }

  // Record Apple's enable even during sleep. Retry changes to the mode bits
  // within this registration, and refuse an enable that spans retirement.
  template <class Unmask> bool enable(Unmask unmask)
  {
    uint32_t state = __atomic_load_n(&state_, __ATOMIC_SEQ_CST);
    const uint32_t generation = state & ~kMode;
    while (!(state & (kUnregistered | kTeardown)) && (state & ~kMode) == generation) {
      if (__atomic_compare_exchange_n(&state_, &state, state | kEnabled, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        if (enabled()) unmask();
        return true;
      }
    }
    return false;
  }
  template <class Mask> void disable(Mask mask)
  {
    __atomic_fetch_and(&state_, ~kEnabled, __ATOMIC_SEQ_CST);
    mask();
  }

  // Keep Apple's logical enable across system sleep while preventing entry
  // by both the primary callback and the watchdog.
  template <class Mask> void suspend(Mask mask)
  {
    __atomic_fetch_or(&state_, kSuspended, __ATOMIC_SEQ_CST);
    mask();
  }
  template <class Sync> void resume(Sync sync)
  {
    __atomic_fetch_and(&state_, ~kSuspended, __ATOMIC_SEQ_CST);
    sync();
  }
  bool drained() const { return __atomic_load_n(&inFlight, __ATOMIC_SEQ_CST) == 0; }

  // Block work-loop re-enable while waiting for in-flight calls and
  // until the next registration. A timeout also leaves the source blocked.
  template <class Mask, class Now, class Sleep> bool unregisterDrain(Mask mask, Now nowMs, Sleep sleepMs, uint64_t timeoutMs = 1000)
  {
    __atomic_fetch_or(&state_, kUnregistered, __ATOMIC_SEQ_CST);
    return drain(mask, nowMs, sleepMs, timeoutMs);
  }
  void registered() { advanceGeneration(kUnregistered | kEnabled); }
  // appleDown(): latch, then drain.
  template <class Mask> bool teardownDrained(Mask mask)
  {
    __atomic_fetch_or(&state_, kTeardown, __ATOMIC_SEQ_CST);
    disable(mask);
    return drained();
  }
  template <class Mask, class Now, class Sleep> bool teardownDrain(Mask mask, Now nowMs, Sleep sleepMs, uint64_t timeoutMs = 1000)
  {
    __atomic_fetch_or(&state_, kTeardown, __ATOMIC_SEQ_CST);
    return drain(mask, nowMs, sleepMs, timeoutMs);
  }
  void reopen() { advanceGeneration(kTeardown); }

 private:
  static constexpr uint32_t kEnabled = 1, kUnregistered = 2, kTeardown = 4, kSuspended = 8, kMode = 15, kNextRegistration = 16;
  uint32_t state_ = 0;

  void advanceGeneration(uint32_t clear)
  {
    uint32_t state = __atomic_load_n(&state_, __ATOMIC_SEQ_CST);
    while (!__atomic_compare_exchange_n(&state_, &state, (state + kNextRegistration) & ~clear,
                                         false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {}
  }

  template <class Mask, class Now, class Sleep> bool drain(Mask mask, Now nowMs, Sleep sleepMs, uint64_t timeoutMs)
  {
    disable(mask);
    const uint64_t end = nowMs() + timeoutMs;
    while (!drained() && nowMs() < end) sleepMs();
    return drained();
  }
};

}  // namespace pianousbhost
