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

  assert(!table.replace("input_floor=607"));   // a row of an older build
  assert(table.replace("idle_votes=0,-5,1,2,3,100"));
  table.select(knobs::PowerState::acWeak);
  assert(table.effective(idleVotes) == 0);
  table.select(knobs::PowerState::batteryHigh);
  assert(table.effective(idleVotes) == 1);
  table.setOverride(idleVotes, 2);
  table.select(knobs::PowerState::batteryLow);
  assert(table.overrideCount() == 1 && table.effective(idleVotes) == 2);
  table.clearOverrides();
  assert(table.effective(idleVotes) == A830IdleVotesAll);
}
