// SPDX-License-Identifier: GPL-2.0-or-later
// Standalone old/new regression. No dependency on the new flight queue.
#include "GopCompose.h"
#include "SwapChainTimeline.h"
#include <cstdio>
#include <initializer_list>

int main()
{
  using namespace gopcompose;
  using namespace gopswap;
  unsigned failures = 0;
  const auto check = [&](bool ok, const char *name) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    failures += !ok;
  };
  int desktop, image;
  Pipeline pipe;
  pipe.layers.surface[0] = &desktop;
  pipe.layers.surface[1] = &image;
  SwapLayers move{};
  move.mask = 2;
  move.surface[1] = &image;
  move.x1 = 1603;
  LayerChange change;
  Slot slot;
  auto work = pipe.swapJob(move, false, 0, true, &change);
  work.cursorPositionOnly = true;
  const auto admission = admitSwap(slot, {}, work, change, kDeferAlways);
  check(work.serial && admission.waitSerial == work.serial, "same-glyph move waits for its latch");

  SwapChainTimeline timeline;
  for (uint32_t id : {0xfffffffeu, 0xffffffffu, 1u}) timeline.noteSubmit(id);
  timeline.noteComplete(1);
  timeline.noteVblank(2, 5000);
  for (uint32_t flags : {0u, 1u, 2u, 8u, 9u, 0x40u}) {
    const auto result = timeline.evaluate(0xfffffffeu, kSwapWaitNonBlocking | flags, 0, 0, true);
    check(result.verdict == WaitVerdict::NonBlockingBusy, "later base across wrap cannot release an earlier live surface");
  }
  check(timeline.computeWaitBudgetNs(0) == 0, "zero means no deadline");
  check(timeline.computeWaitBudgetNs(999) == 999000000ull, "preserve caller deadline");
  return failures != 0;
}
