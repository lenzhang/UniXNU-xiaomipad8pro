// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from drivers/common/touch/TouchWake.h. The worker owns all SPI.
// GPIO162 on Piano pulses high. Only latched status announces a frame.
#pragma once
#include "TouchPace.h"

namespace pianotouch {

// Linux nt36536.c burst budget and yield, PianoIrq wake-log window and
// Sm8750Irq waitFor interval when the summary interrupt is unavailable.
constexpr unsigned kMaxDrainFrames = 8;
constexpr uint32_t kDrainYieldMs = 2, kFallbackPollMs = 20, kActiveIdleWaitMs = 60000;
constexpr uint32_t kAsleepWaitMs = kActiveIdleWaitMs;

enum class WakePhase : uint8_t { Active, Asleep, Reload };

struct TouchWakeMachine {
  WakePhase phase = WakePhase::Active;
  FrameRecovery recovery;
  uint32_t wakes = 0, reloads = 0, reloadFailures = 0, drainedFrames = 0;

  // A failed upload owns its retry deadline. Unrelated control notifications
  // must neither restart the delay nor run SPI before that deadline.
  template<class Ops>
  uint32_t step(Ops &ops, bool sleep)
  {
    if (sleep) {
      if (phase != WakePhase::Asleep) {
        phase = WakePhase::Asleep;
        ops.onSleep();
      }
      return kAsleepWaitMs;
    }
    if (phase == WakePhase::Asleep) {
      ++wakes;
      ops.maskAndClearIrq();
      recovery = {};
      recovery.pending = true;
      phase = WakePhase::Reload;
    }
    if (phase == WakePhase::Reload) {
      const uint64_t now = ops.timeMs();
      if (!recovery.due(now, true)) return uint32_t(recovery.retryAt - now);
      const bool ok = ops.reloadFirmware();
      recovery.finished(ops.timeMs(), ok);
      if (!ok) {
        ++reloadFailures;
        return kWatchdogRetryMs;
      }
      ++reloads;
      phase = WakePhase::Active;
    }

    for (unsigned i = 0; i < kMaxDrainFrames && !ops.quiescing() && ops.irqLatched(); ++i) {
      ops.maskAndClearIrq();
      ++drainedFrames;
      const uint32_t pause = ops.readAnnounced();
      if (recovery.pending) {
        phase = WakePhase::Reload;
        return kDrainYieldMs;
      }
      if (pause) return pause;
    }
    if (ops.quiescing()) return 0;
    if (ops.irqLatched()) return kDrainYieldMs;
    // The shared summary can trip while the controller is uploading.
    if (!ops.irqLive()) return kFallbackPollMs;
    ops.armIrq();
    // Raw status can rise in the drain/arm window, before interrupt delivery.
    return ops.irqLatched() ? 0 : kActiveIdleWaitMs;
  }
};

// The next piece of work can shorten, but never extend, a wait.
inline void wakeBy(uint32_t &wait, uint64_t now, uint64_t deadline)
{
  if (now >= deadline) wait = 0;
  else if (deadline - now < wait) wait = uint32_t(deadline - now);
}

}  // namespace pianotouch
