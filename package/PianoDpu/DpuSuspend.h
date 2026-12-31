// SPDX-License-Identifier: BSD-2-Clause-Patent
// System sleep portion of Sm8750Dpu/DpuSlices.cpp. Piano's copy worker has
// already blanked both lamps, parked touch and paused flips. It owns the
// eventual unblank. A platform wake alone never releases that ownership.
#pragma once
#include "DpuCold.h"
#include "SleepScanout.h"

namespace pianodpu::cold {

struct Suspend {
  Snapshot image;
  sleep_scanout::State scan;
  // A second suspend can follow PostResume without an intervening display-on.
  // Distinguish a running but dark panel from the copy worker's DCS sleep.
  enum Phase { retained, down, dark, fault } phase = retained;
  const char *step = "idle", *why = "";
  bool sleepVote = false;
  unsigned stores = 0;
  uint64_t us = 0;

  template <class Io>
  bool enter(Io &io, const sleep_scanout::DisplayPolicy &policy, unsigned hz)
  {
    if (phase == down || phase == fault ||
        sleep_scanout::evaluatePolicy(policy) != sleep_scanout::PolicyAction::StopEngines) return false;

    step = "stop";
    why = "";
    sleepVote = false;
    stores = 0;
    us = 0;
    if (!displayCoreReady([&](uint64_t a) { return io.rd(a); }, true)) {
      why = "display clocks closed";
      return false;
    }
    const auto stopped = sleep_scanout::stop(
        [&](uint32_t o) { return io.rd(sleep_scanout::kIntfPage + o); },
        [&](uint32_t o, uint32_t v) { io.wr(sleep_scanout::kIntfPage + o, v); },
        [&](uint32_t us) { io.delayUs(us); }, true, nullptr, scan, modes::frameBudgetUs(hz));
    if (!stopped.ok) {
      why = stopped.why;
      return false;
    }

    step = "capture";
    // A failed capture leaves all supplies up and only the timing engines
    // stopped. Resume owns precisely the mask we stopped.
    if (!capture(io, kMdssDepth, image, &why)) return true;
    // capture() latched the complete panel variant before removing power.
    image.rateHz = hz;
    image.sleeping = phase == retained;
    io.wr(kMdp + kTopIntrEn, 0);
    io.wr(kMdp + kTopIntr2En, 0);
    const Report off = powerOff(io, image);
    step = off.step;
    stores = off.stores;
    us = off.us;
    if (!off.ok) {
      why = off.failed;
      const Report undo = powerOn(io, image, off.reached);
      io.reportHosts(undo);
      phase = undo.ok ? dark : fault;
      if (!undo.ok) {
        step = undo.step;
        why = undo.failed;
      }
      return true;
    }
    phase = down;
    // Failure to register a paired vote keeps MMCX up. GDSC still lost
    // its contents, so the exact same restore is needed in either case.
    sleepVote = io.mmcxSleep();
    return true;
  }

  bool fail(const char *reason)
  {
    why = reason;
    phase = fault;
    return false;
  }

  template <class Io>
  bool resume(Io &io, unsigned hz)
  {
    if (phase == fault) return false;
    if (!scan.stopped) return true;
    why = "";
    if (phase == down) {
      step = "MMCX ACTIVE";
      if (!io.mmcxActive()) return fail("vote did not complete");
      if (!displayBusReady([&](uint64_t a) { return io.rd(a); }, true)) return fail("GCC AHB closed");
      const Report on = powerOn(io, image, kMdssDepth);
      io.reportHosts(on);
      step = on.step;
      stores = on.stores;
      us = on.us;
      if (!on.ok) return fail(on.failed);
      phase = dark;
    }
    step = "scanout";
    if (!displayCoreReady([&](uint64_t a) { return io.rd(a); }, true)) return fail("display clocks closed");
    if (!io.bandwidth(hz)) return fail("DDR vote did not complete");
    // At 30 Hz the donor's 12 ms sample can fall inside one frame.
    const auto started = sleep_scanout::start(
        [&](uint32_t o) { return io.rd(sleep_scanout::kIntfPage + o); },
        [&](uint32_t o, uint32_t v) { io.wr(sleep_scanout::kIntfPage + o, v); },
        [&](uint32_t us) { io.delayUs(us); }, scan, modes::frameBudgetUs(hz));
    if (!started.ok || started.wroteMask != 3u) {
      // One half may have started fetching. Only withdraw DDR after both
      // halves are known idle. A failed stop keeps its bandwidth.
      sleep_scanout::stop(
          [&](uint32_t o) { return io.rd(sleep_scanout::kIntfPage + o); },
          [&](uint32_t o, uint32_t v) { io.wr(sleep_scanout::kIntfPage + o, v); },
          [&](uint32_t us) { io.delayUs(us); }, true, nullptr, scan, modes::frameBudgetUs(hz));
      return fail(started.ok ? "bonded timing incomplete" : started.why);
    }
    if (image.valid) interruptsOn(io, image);
    return true;
  }
};
static_assert(sleep_scanout::kIntfPage == kMdp + kIntfBase + kIntfStride);
}  // namespace pianodpu::cold
