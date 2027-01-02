// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4
// drivers/soc/display/Sm8750Dpu/{DpuTiming.h,DpuFlip.h,DpuFlip.cpp,Sm8750DpuFlipClient.h}.
// Piano's bonded video path. See UPSTREAM.full-still-1227 and LICENSE.full-still-1227.
#pragma once
#include "DpuModes.h"
#include "DpuStillRegs.h"
#include "DpuSlices.h"
#include "PianoDpuFlipClient.h"

namespace pianodpu::idle {

constexpr uint32_t kLatchUs = 84000;    // msm dpu_encoder_phys.h KICKOFF_TIMEOUT_MS
constexpr uint32_t kQuietFrames = 12;   // 100 ms at 120 Hz. Even at 144 Hz, a 24 fps film is not still.
constexpr unsigned kInputSeconds = 2;   // after input the selected rate stays this long: a key, a scroll or a pointer that pauses finds it
// AVR_CONTROL changes only while both links read picture lines, this many before the front porch (1 ms at 120 Hz, as modes::kPositionHi).
constexpr unsigned kPictureEnd = slices::kVActiveEnd - 300;
// The look for such a line. Shorter than the picture at every rate (1942 lines are 5.8 ms at 144 Hz), so no frame passes unseen.
constexpr uint32_t kLookMs = 3, kLooks = 24;   // 72 ms: four long frames

// The constant pixel clock gives the same AVR_VTOTAL in every mode, including the
// two different HFP timings. Never change the line or the selected mode to idle.
constexpr bool compatible(unsigned hz)
{
  const Mode *m = modes::modeByHz(hz);
  if (!m || hz <= kStillHz) return false;
  const unsigned lines = modeVtotal(*m) * hz;
  return lines % kStillHz == 0 && modes::kPixelClockHz % lines == 0;
}
static_assert(kStillClocks == modeVtotal(*modes::modeByHz(60)) * (modes::kPixelClockHz / modes::kFamilyLinesPerSecond),
              "from 120 Hz the long frame is the stock 60 Hz timing");

// Continuous AVR. The slice owner excludes every other CTL flush. The hosts
// must wait for the late frame and both engines must take the period before
// AVR_CONTROL can be set. A failed setup leaves the selected mode running.
template <class Io>
bool prepareStill(Io &io, unsigned ctl, unsigned hz)
{
  using namespace slices;
  if (!compatible(hz) || waitFlush(io, ctl, ~0u, kLatchUs) < 0) return false;
  for (unsigned l = 0; l < 2; ++l) {
    const auto pa = dsiReg(l, kDsiVidCfg0);
    const uint32_t cfg = io.rd(pa);
    if (cfg == UINT32_MAX || !io.wr(pa, cfg | kDsiVidAvr)) return false;
  }
  for (unsigned i = 1; i <= 2; ++i)
    if (!io.wr(intfReg(i, kIntfAvrMode), 0) || !io.wr(intfReg(i, kIntfAvrVtotal), kStillClocks)) return false;
  return io.wr(ctlReg(ctl, kCtlIntfFlush), kIntfFlushDsi) && io.wr(ctlReg(ctl, kCtlFlush), kFlushIntf) &&
         waitFlush(io, ctl, kFlushIntf, kLatchUs) >= 0;
}

// Whether anything is going on: the vsync interrupt stays on across active swaps and goes off after `idleLeft` consecutive ones with no
// flip in flight or new activity. Off, the panel's picture is still (Flipper::still).
struct VblankGate {
  bool flipBusy = false;
  uint32_t idleLeft = 0;
  bool enabled = false;

  bool wanted() const { return flipBusy || idleLeft > 0; }
  bool beginFlip(uint32_t keepFrames)
  {
    flipBusy = true;
    if (keepFrames > idleLeft) idleLeft = keepFrames;
    const bool turnOn = !enabled;
    enabled = true;
    return turnOn;
  }
  bool endFlip()
  {
    flipBusy = false;
    if (idleLeft > 0) return false;
    const bool turnOff = enabled;
    enabled = false;
    return turnOff;
  }
  bool activity(uint32_t frames)
  {
    if (frames > idleLeft) idleLeft = frames;
    const bool turnOn = !enabled && wanted();
    if (turnOn) enabled = true;
    return turnOn;
  }
  bool onVsyncIrq()
  {
    if (flipBusy) return false;
    if (idleLeft > 0 && --idleLeft > 0) return false;
    const bool turnOff = enabled;
    enabled = false;
    return turnOff;
  }
  bool disable()
  {
    flipBusy = false;
    idleLeft = 0;
    const bool turnOff = enabled;
    enabled = false;
    return turnOff;
  }
};

// The flip lock excludes other transactions. The IRQ gate serializes this
// state and TOP INTR_EN with the handler, the look and the two independent GOP clients.
//
// The panel and its touch controller are one chip and the touch firmware scans in the front porch. The reference measured one
// touch watchdog reset in 15 porches cut short (efaf434b), so a porch that has begun is never changed. AVR_CONTROL decides only
// how the porch of the frame under way ends. Written while both links still read picture lines it is certain for both links, and
// it does not matter where in the frame the vsync interrupt comes: on this tablet that is the programmable fetch start, 67 lines
// before the frame wraps (docs/drivers/dpu.md), where a write is too late for the porch and too early for the next frame.
// Activity in the first 7 ms of a long frame therefore makes it an ordinary one; later activity waits for its end.
template <class Engine>
struct Still {
  constexpr explicit Still(Engine &engine) : e(engine) {}
  Engine &e;
  VblankGate vblank;
  unsigned mode = 0;      // verified rate, under the flip transaction lock
  bool prepared = false;  // common period across all Piano modes, replay after panel reset
  bool stretches = false, stretched = false, target = false, steady = false;
  unsigned looks = 0;     // looks left for a picture line; 0: none is due

  bool allowed = true;    // machdep.piano_dpu_still=0 keeps every frame at the selected rate
  // For machdep.piano_dpu_idle_state (written under the IRQ gate). How long activity waited for the selected rate.
  struct Stats {
    uint32_t enters = 0, exits = 0, atOnce = 0, lost = 0, lastUs = 0, maxUs = 0;   // lost: no picture line in kLooks looks
  } stats;
  uint64_t askedUs = 0;

  bool longFrame() const { return __atomic_load_n(&stretched, __ATOMIC_ACQUIRE); }

  void storeVsync(bool on)
  {
    constexpr uint32_t bit = kPianoDpuVsyncIntf1;
    if (on && !(e.intrEn & bit)) e.hw.wr(kMdp + slices::kTopIntrClear, bit);
    e.writeEn(on ? e.intrEn | bit : (e.intrEn & ~bit) | e.hw.clientVsync());
  }

  // True: the frames are, or from the porch ahead will be, what was asked for.
  bool settle()
  {
    if (longFrame() == target) return true;
    if (e.intf(1, kIntfLineCount) >= kPictureEnd || e.intf(2, kIntfLineCount) >= kPictureEnd) return false;
    for (unsigned i = 1; i <= 2; ++i) e.hw.wr(slices::intfReg(i, kIntfAvrControl), target);
    e.hw.barrier();
    __atomic_store_n(&stretched, target, __ATOMIC_RELEASE);
    if (target) {
      ++stats.enters;
      return true;
    }
    const uint64_t us = e.hw.nowUs() - askedUs;
    ++stats.exits;
    stats.lastUs = uint32_t(us);
    if (stats.lastUs > stats.maxUs) stats.maxUs = stats.lastUs;
    return true;
  }
  void ask(bool on)
  {
    if (on && !(stretches && !steady && e.hw.irqLive())) return;
    if (target != on) {
      target = on;
      looks = 0;
      if (!on) askedUs = e.hw.nowUs();
      const bool was = longFrame();
      if (settle()) {
        if (was && !on) ++stats.atOnce;
        return;
      }
    }
    if (longFrame() == target || looks) return;
    looks = kLooks;
    e.hw.lookIn(kLookMs);
  }
  // The look's thread call, under the IRQ gate.
  void look()
  {
    if (!looks) return;
    if (settle()) looks = 0;
    else if (--looks) e.hw.lookIn(kLookMs);
    else ++stats.lost;
  }

  void activity(uint32_t frames = kQuietFrames)
  {
    if (!stretches) return;
    if (e.hw.irqLive() && vblank.activity(frames)) storeVsync(true);
    ask(false);
  }
  void input() { activity(mode * kInputSeconds); }
  void pointerMoved()
  {
    e.hw.withIntrLock([&] { input(); });
  }
  template <class Prepare>
  void resume(unsigned hz, Prepare prepare)
  {
    mode = hz;
    const bool live = allowed && compatible(hz) && e.hw.irqLive() && !e.quarantined();
    if (live && !prepared) prepared = prepare(unsigned(e.path.ctl), hz);
    e.hw.withIntrLock([&] {
      stretches = live && prepared && e.hw.irqLive();
      activity();
    });
  }
  void pen(bool on)
  {
    e.hw.withIntrLock([&] {
      steady = on;
      activity();
    });
  }

  void beginFlip()
  {
    e.hw.withIntrLock([&] {
      e.hw.vsyncArm();
      if (vblank.beginFlip(stretches ? kQuietFrames : 0)) storeVsync(true);
    });
  }
  void endFlip()
  {
    if (!e.hw.irqLive() && longFrame()) {
      hold();
      return;
    }
    e.hw.withIntrLock([&] {
      if (!e.hw.irqLive()) {
        stretches = false;
        vblank.idleLeft = 0;
      }
      if (vblank.endFlip()) {
        storeVsync(false);
        // A polled latch can leave raw TOP status set. Retire it after
        // masking the last owner, never under a still-armed GOP client.
        if (!(e.intrEn & kPianoDpuVsyncIntf1)) {
          e.hw.wr(kMdp + slices::kTopIntrClear, kPianoDpuVsyncIntf1);
          e.hw.barrier();
        }
      }
    });
  }
  void afterFlush()
  {
    e.hw.withIntrLock([&] { activity(); });
  }

  void frameStarted()
  {
    if (!vblank.onVsyncIrq()) return;
    ask(true);
    storeVsync(false);
  }

  // Called under the transaction lock before counting lines or stopping
  // scanout. Disable the countdown until resume(), including nested slice
  // edge waits. Never sleep with the interrupt gate held. It looks itself:
  // neither the interrupt nor the thread call has to run.
  bool hold()
  {
    e.hw.withIntrLock([&] {
      stretches = false;
      ask(false);
    });
    const uint64_t limit = e.latchLimitUs(), from = e.hw.nowUs();
    while (longFrame() && e.hw.nowUs() - from < limit) {
      e.hw.sleepMs(1);
      e.hw.withIntrLock([&] { settle(); });
    }
    if (longFrame()) return false;
    e.hw.withIntrLock([&] {
      looks = 0;
      if (vblank.disable()) storeVsync(false);
    });
    return true;
  }
};

}  // namespace pianodpu::idle
