// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "../../PianoThermal/KnobTable.h"
#include "../adreno830/A830Idle.h"
#include "PianoGpuCeiling.h"

namespace pianogpu {

enum Knob { idleVotes, knobCount };

// acStrong, acWeak, batteryHigh, batteryAuto, lowPower, batteryLow.
constexpr pianothermal::knobs::Spec kGpuKnobs[knobCount] = {
  {"idle_votes", 0, A830IdleVotesAll, {{3, 3, 3, 3, 3, 3}}},
};

}  // namespace pianogpu
