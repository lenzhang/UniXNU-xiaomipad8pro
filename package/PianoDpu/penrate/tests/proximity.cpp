// SPDX-License-Identifier: BSD-2-Clause-Patent
// Feed the Piano range usage from the paired touch model to the desktop
// HID stand-in. The solved point is synthetic, just as in stylus_hid_host.
#include "tests/PenFixture.h"
#include <cassert>

extern "C" void penReports(void (*value)(bool))
{
  using namespace penfixture;
  PenFusion fusion({1, {}, {}}, 100);
  const auto frame = stylusFrame(1);
  const auto tip = m80pSolution(1, true, 33599, 40099, nullptr);
  const auto enter = fusion.panelFrame(1, {1, 1}, frame.data(), frame.size(), &tip);
  const auto leave = fusion.disconnect();
  assert(enter.count == 2 && enter.changes[0].phase == Phase::arrive && enter.changes[1].phase == Phase::hover);
  assert(leave.count == 1 && leave.changes[0].phase == Phase::depart);
  for (const auto &batch : {enter, leave}) {
    for (unsigned i = 0; i < batch.count; ++i) {
      PenSample sample{};
      assert(decodePenReport(batch.changes[i].report, kPenReportBytes, sample));
      value((sample.axes.flags & kInRange) != 0);
    }
  }
}
