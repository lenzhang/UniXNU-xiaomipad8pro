// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoTouch's power states (docs/power.md §4, package/include/PianoPowerContract.h; docs/drivers/touch.md §16): the system's
// (setPowerState off for suspend-to-idle, restart and shutdown; on after them) and the display's (NativeGopDisplay's
// piano-display-power, which it publishes with piano-backlight=2; absent: on). Portable: tests/touch_host.cpp.
//   on          frames read and decoded, the touches reported (the frame pace of TouchPace.h)
//   display off and suspended: cancel input, release the latency hold,
//   mask delivery and stop SPI. The panel owns power. On the next lit pass
//   TouchWake reloads SRAM even if passive firmware registers survived.
#ifndef PIANO_TOUCH_POWER_H
#define PIANO_TOUCH_POWER_H
#include <stdint.h>

namespace pianotouch {

// Cancel on quiesce or loss. Only an intact decoded frame with clear glass can open the next input epoch.
// If decoded frames stay non-empty for kResampleFrames (~1 s at 120 Hz, e.g. a cover or palm lifted after
// reference sampling), request one fresh reference sample so a shifted baseline cannot wedge rearm.
struct TouchRearm {
  static constexpr unsigned kResampleFrames = 120;
  bool waiting = false;
  unsigned blockedFrames = 0;
  void quiesce() { waiting = true; blockedFrames = 0; }
  bool report(unsigned points, bool *resample = nullptr)
  {
    if (resample) *resample = false;
    if (!waiting) return true;
    if (!points) {
      waiting = false;
      blockedFrames = 0;
      return false;
    }
    if (++blockedFrames >= kResampleFrames) {
      blockedFrames = 0;
      if (resample) *resample = true;
    }
    return false;
  }
};

// The panel worker requests a park before sending panel sleep commands. The frame thread acknowledges only once SPI is idle.
class PanelPark {
 public:
  enum State : uint32_t { released, requested, held };
  State state() const { return State(__atomic_load_n(&state_, __ATOMIC_ACQUIRE)); }
  void request() { transition(released, requested); }
  bool acknowledge() { return transition(requested, held); }
  bool cancelRequest() { return transition(requested, released); }
  void release() { __atomic_store_n(&state_, released, __ATOMIC_RELEASE); }

 private:
  bool transition(uint32_t from, State to)
  {
    return __atomic_compare_exchange_n(&state_, &from, to, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  }
  uint32_t state_ = released;
};

enum class PowerMode : uint8_t { on, displayOff, suspended };
enum class PowerStep : uint8_t { none, suspend, resume, mute, unmute };
// The steps that end every contact and cancel every live touch (TouchWorker.inc quiesces on entry to sleep): the system's sleep
// and the display off (a closed cover turns the display off; a panel park is a mute).
inline bool powerEndsTouches(PowerStep s) { return s == PowerStep::suspend || s == PowerStep::mute; }

struct TouchPower {
  bool followDisplay = true;   // piano-touch-display (0: the display's state is ignored)
  PowerMode mode = PowerMode::on;
  uint32_t suspends = 0, resumes = 0, mutes = 0, unmutes = 0;
  bool reporting() const { return mode == PowerMode::on; }
  bool reading() const { return reporting(); }
  bool muted() const { return mode == PowerMode::displayOff; }
  // display: 1 on, 0 off, -1 unknown (not published: counts as on). The step to act on now, at most one per call.
  PowerStep step(bool systemOff, int display, bool panelOff = false)
  {
    const bool dark = panelOff || (followDisplay && display == 0);
    switch (mode) {
    case PowerMode::on:
      if (systemOff) { mode = PowerMode::suspended; ++suspends; return PowerStep::suspend; }
      if (dark) { mode = PowerMode::displayOff; ++mutes; return PowerStep::mute; }
      return PowerStep::none;
    case PowerMode::displayOff:
      if (systemOff) { mode = PowerMode::suspended; ++suspends; return PowerStep::suspend; }
      if (!dark) { mode = PowerMode::on; ++unmutes; return PowerStep::unmute; }
      return PowerStep::none;
    case PowerMode::suspended:
      if (systemOff) return PowerStep::none;
      mode = dark ? PowerMode::displayOff : PowerMode::on;
      ++resumes;
      return PowerStep::resume;
    }
    return PowerStep::none;
  }
};

}  // namespace pianotouch
#endif
