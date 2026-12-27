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

// The constant pixel clock gives the same AVR_VTOTAL in every mode, including the
// two different HFP timings. Never change the line or the selected mode to idle.
constexpr bool compatible(unsigned hz)
{
  const Mode *m = modes::modeByHz(hz);
  if (!m || hz <= kStillHz) return false;
  const unsigned lines = modeVtotal(*m) * hz;
  return lines % kStillHz == 0 && modes::kPixelClockHz % lines == 0;
}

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
// state and TOP INTR_EN with the handler and the two independent GOP clients.
template <class Engine>
struct Still {
  constexpr explicit Still(Engine &engine) : e(engine) {}
  Engine &e;
  VblankGate vblank;
  unsigned mode = 0;      // verified rate, under the flip transaction lock
  bool prepared = false;  // common period across all Piano modes, replay after panel reset
  bool stretches = false, stretched = false, leaving = false, steady = false;

  bool allowed = true;    // piano-dpu-still=0 keeps every frame at the selected rate
  // Frame starts seen while a long frame had to end, for machdep.piano_dpu_idle_state (written under the IRQ gate).
  struct Exits {
    uint32_t starts = 0, late = 0, boundary = 0, maxReads = 0, line[2] = {};   // line: the last first reading that was not in the new frame
  } exits;

  bool longFrame() const { return __atomic_load_n(&stretched, __ATOMIC_ACQUIRE); }

  void storeVsync(bool on)
  {
    constexpr uint32_t bit = kPianoDpuVsyncIntf1;
    if (on && !(e.intrEn & bit)) e.hw.wr(kMdp + slices::kTopIntrClear, bit);
    e.writeEn(on ? e.intrEn | bit : (e.intrEn & ~bit) | e.hw.clientVsync());
  }

  void stretch(bool on)
  {
    for (unsigned i = 1; i <= 2; ++i) e.hw.wr(slices::intfReg(i, kIntfAvrControl), on);
    e.hw.barrier();
    leaving = false;
    __atomic_store_n(&stretched, on, __ATOMIC_RELEASE);
  }
  void still(bool on)
  {
    if (on && stretches && !steady && e.hw.irqLive()) {
      if (!longFrame()) stretch(true);
      else leaving = false;
    } else leaving = longFrame();
  }

  void activity()
  {
    if (!stretches || !e.hw.irqLive()) return;
    if (vblank.activity(kQuietFrames)) storeVsync(true);
    still(false);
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

  // AVR_CONTROL=0 starts a frame immediately in the extended porch. The
  // touch scan there must finish. Even a delayed interrupt must arrive in
  // the new frame before its porch, on both halves.
  // At the frame boundary itself a counter still reads the total of the
  // frame that ended (Flipper::bondedDirect), and the interrupt can be read
  // within that line. Read on for a few lines, or the long frames never end.
  static constexpr unsigned kBoundaryReads = 64;
  bool beforePorch()
  {
    for (unsigned n = 1; n <= kBoundaryReads; ++n) {
      const uint32_t a = e.intf(1, kIntfLineCount), b = e.intf(2, kIntfLineCount);
      if (n == 1) ++exits.starts;
      if (a < slices::kVActiveEnd && b < slices::kVActiveEnd) {
        if (n > exits.maxReads) exits.maxReads = n;
        return true;
      }
      if (n == 1) {
        ++exits.boundary;
        exits.line[0] = a;
        exits.line[1] = b;
      }
    }
    ++exits.late;
    return false;
  }
  void frameStarted()
  {
    if (leaving) {
      if (!beforePorch()) return;
      stretch(false);
    }
    if (!vblank.onVsyncIrq()) return;
    still(true);
    storeVsync(false);
  }

  // Called under the transaction lock before counting lines or stopping
  // scanout. Disable the countdown until resume(), including nested slice
  // edge waits. Never sleep with the interrupt gate held.
  bool hold()
  {
    e.hw.withIntrLock([&] {
      stretches = false;
      if (longFrame()) {
        if (vblank.activity(kQuietFrames)) storeVsync(true);
        still(false);
      } else if (vblank.disable()) storeVsync(false);
    });
    // If the miss guard retired SPI 83, use a *new* hardware frame in
    // this same bounded wait. A pending IRQ bit alone can be a frame old.
    const uint32_t frame = longFrame() ? e.frames() : 0;
    const uint64_t limit = e.latchLimitUs();
    for (uint64_t us = 0; longFrame() && us < limit; us += 1000) {
      e.hw.sleepMs(1);
      if (!e.hw.irqLive()) e.hw.withIntrLock([&] {
        if (leaving && e.frames() != frame && beforePorch()) stretch(false);
      });
    }
    if (longFrame()) return false;
    e.hw.withIntrLock([&] { if (vblank.disable()) storeVsync(false); });
    return true;
  }
};

}  // namespace pianodpu::idle
