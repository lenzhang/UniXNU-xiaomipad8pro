// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "../../PianoThermal/KnobTable.h"
#include "../adreno830/A830Idle.h"
#include "PianoGpuCeiling.h"

namespace pianogpu {

enum Knob { inputFloor, acFloor, idleVotes, knobCount };

// acStrong, acWeak, batteryHigh, batteryAuto, lowPower, batteryLow.
constexpr pianothermal::knobs::Spec kGpuKnobs[knobCount] = {
  {"input_floor", 160, 1100, {{607, 607, 607, 607, 607, 607}}, true},
  {"ac_floor", kAcFloorMinMhz, kAcFloorMaxMhz,
   {{kAcFloorDefaultMhz, kAcFloorDefaultMhz, kAcFloorDefaultMhz, kAcFloorDefaultMhz, kAcFloorDefaultMhz, kAcFloorDefaultMhz}}, true},
  {"idle_votes", 0, A830IdleVotesAll, {{3, 3, 3, 3, 3, 3}}},
};

}  // namespace pianogpu
