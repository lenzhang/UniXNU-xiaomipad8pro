// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// Admission and the deferred PM acknowledgement share a word. Only the worker
// completes an outstanding acknowledgement, after retirement or a confirmed
// platform veto. The power callback never touches hardware.
namespace pianodp {

// Whether a boot with system sleep (piano-sleep=1) refuses live DP admissions: never with sleep disabled at run time (pmset
// disablesleep 1); otherwise not for a service joined to the power tree (setPowerState(kOff) closes a live route before the freeze)
// on a kernel that lets a driver cancel a suspend (piano-sleep-cancel=1) when the route did not close. Without the join or without
// the cancel, a live route could be frozen mid-stream, so the 2026-11-28 refusal stands.
constexpr bool sleepGateRefuses(bool sleepBoot, bool joined, bool cancelBoot, bool disabledAtRunTime)
{
  return sleepBoot && !disabledAtRunTime && !(joined && cancelBoot);
}

struct SleepGate {
  bool suspend()
  {
    unsigned before = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
    for (;;) {
      if (before & kAsleep) return before & kPending;
      const unsigned after = (before + kEpochStep) | kAsleep | ((before & kBusy) ? kPending : 0u);
      if (__atomic_compare_exchange_n(&state, &before, after, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return after & kPending;
    }
  }
  void resume() { __atomic_fetch_and(&state, ~(kAsleep | kPending), __ATOMIC_ACQ_REL); }
  bool blockLive() const { return __atomic_load_n(&state, __ATOMIC_ACQUIRE) & kAsleep; }
  bool awaitingAck() const { return __atomic_load_n(&state, __ATOMIC_ACQUIRE) & kPending; }
  unsigned epoch() const { return __atomic_load_n(&state, __ATOMIC_ACQUIRE) / kEpochStep; }
  bool current(unsigned epoch) const
  {
    const unsigned sample = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
    return !(sample & kAsleep) && sample / kEpochStep == epoch;
  }

  // The worker claims the live path before touching the provider. Admission and kOff share one atomic word,
  // so an idle suspend can acknowledge immediately and a concurrent admission must either stop or be drained.
  bool beginWork()
  {
    unsigned before = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
    while (!(before & kAsleep))
      if (__atomic_compare_exchange_n(&state, &before, before | kBusy, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return true;
    return false;
  }
  void releaseWork() { __atomic_fetch_and(&state, ~kBusy, __ATOMIC_RELEASE); }
  bool mayFreeze() const { return !(__atomic_load_n(&state, __ATOMIC_ACQUIRE) & kBusy); }

  bool takeAck(bool cancelled = false)
  {
    unsigned before = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
    while ((before & kPending) && (cancelled || !(before & kBusy)))
      if (__atomic_compare_exchange_n(&state, &before, before & ~kPending, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return true;
    return false;
  }

 private:
  static constexpr unsigned kAsleep = 1u, kBusy = 2u, kPending = 4u;
  static constexpr unsigned kEpochStep = 8u;
  unsigned state = 0;
};

}  // namespace pianodp
