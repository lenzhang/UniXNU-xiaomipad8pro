// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
// X6 (2026-12-02, docs/drivers/sleep-wake-audit.md, docs/power.md §4): PianoDp's power-tree sleep model. The power thread's
// setPowerState(kOff) refuses live admissions at once, wakes the worker and waits bounded for any in-flight work or route to close. An
// unconfirmed quiesce must not freeze a live DP route, so the suspend is cancelled instead (pianopower::cancelSystemSleep,
// piano-sleep-cancel=1). No MMIO runs in the power callback: the DP AUX/PHY blocks may already be clock-gated by another
// driver's kOff. The C0 run-time rule (dpSleepBlocked in PianoDp.cpp, sleepGateRefuses below) refuses a live admission on a boot where
// a suspend can happen unless the service is in the power tree with this lane and a suspend can be cancelled (2026-12-07: the rule
// used to refuse on every piano-sleep=1 boot, which kept DP inert on the daily line although the feature ships on).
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
  void suspend() { __atomic_fetch_or(&state, kAsleep, __ATOMIC_ACQ_REL); }
  void resume() { __atomic_fetch_and(&state, ~kAsleep, __ATOMIC_ACQ_REL); }
  bool blockLive() const { return __atomic_load_n(&state, __ATOMIC_ACQUIRE) & kAsleep; }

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

 private:
  static constexpr unsigned kAsleep = 1u, kBusy = 2u;
  unsigned state = 0;
};

}  // namespace pianodp
