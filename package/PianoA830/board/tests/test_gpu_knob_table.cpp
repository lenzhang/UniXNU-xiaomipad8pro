// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -O2 -Wall -Wextra -Werror test_gpu_knob_table.cpp -o /tmp/test_gpu_knob_table && /tmp/test_gpu_knob_table
#include "../PianoGpuKnobs.h"
#include <assert.h>

using namespace pianogpu;
namespace knobs = pianothermal::knobs;

int main()
{
  knobs::Table table(kGpuKnobs);
  for (unsigned i = 0; i < knobs::kStates; ++i) {
    table.select(knobs::PowerState(i));
    assert(table.effective(inputFloor) == 607);
    assert(table.effective(acFloor) == kAcFloorDefaultMhz);
    assert(table.effective(idleVotes) == 3);
    for (unsigned heat = 0; heat <= 3; ++heat) {
      for (unsigned rung = 0; rung <= packBandsCount; ++rung) {
        const unsigned pack = packReport(heat, rung);
        const unsigned extended = powerReport(pack, i);
        assert(knobStateCode(pack) == 0 && packFromPowerReport(pack) == pack);
        assert(knobStateCode(extended) == i + 1 && packFromPowerReport(extended) == pack);
      }
    }
  }

  assert(table.replace("input_floor=0,-5,1,607,1100,65535 ac_floor=1 idle_votes=100"));
  table.select(knobs::PowerState::acStrong);
  assert(table.effective(inputFloor) == 0 && table.effective(acFloor) == kAcFloorMinMhz);
  table.select(knobs::PowerState::acWeak);
  assert(table.effective(inputFloor) == 0 && table.effective(idleVotes) == A830IdleVotesAll);
  table.select(knobs::PowerState::batteryHigh);
  assert(table.effective(inputFloor) == 160);
  table.setOverride(inputFloor, 342);
  table.select(knobs::PowerState::batteryLow);
  assert(table.overrideCount() == 1 && table.effective(inputFloor) == 342);
  table.clearOverrides();
  assert(table.effective(inputFloor) == 1100);
}
