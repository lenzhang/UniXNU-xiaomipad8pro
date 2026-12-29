// SPDX-License-Identifier: BSD-2-Clause-Patent
// Feed the desktop HID stand-in from the current PianoTouch event stream.
#include "PenEvents.h"
#include "tests/PenFixture.h"
#include <cassert>

extern "C" void penReports(void (*value)(bool))
{
  using namespace penfixture;
  PenInput input(pensynthetic::kCalibration);
  pensynthetic::Random random{77};
  const auto planes = pensynthetic::pen(1000, 1500, 0, 60, 4000, 2000, 0, random);
  const auto packet = stylusPacket(&planes);
  StylusFrameInfo info;
  assert(parseStylusFrame(packet.data(), packet.size(), info));
  constexpr PenEvent::Kind expected[] = {PenEvent::Enter, PenEvent::Move, PenEvent::Leave};
  unsigned count = 0;
  auto emit = [&](const PenEvent &event) {
    assert(count < 3 && event.kind == expected[count]);
    ++count;
    assert(input.near() == (event.kind != PenEvent::Leave));
    value(input.near());
  };
  input.frame(packet.data(), info, 0, 0, 1000, {}, 0, 500, emit);
  assert(count == 2 && input.near());
  const bool left = input.leave(emit);
  assert(left && count == 3 && !input.near());
}
