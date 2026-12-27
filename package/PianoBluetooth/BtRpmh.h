// SPDX-License-Identifier: BSD-2-Clause-Patent
// One VRM request for the shared rails helper's `vrm` (package/include/PianoWcnRails.h) when PianoBluetooth or PianoDwc3 brings its
// rails up itself, through the kernel's RPMh transport (PianoRpmhVote.h, k27 0205): the idle ACTIVE TCS, the owner word, the
// completion and the refusal of an address that is still in flight (a late disable) are the kernel's.
#pragma once
#include <stdint.h>
#include "CmdDb.h"
#include "PianoRpmhVote.h"
#include "PianoWcnRails.h"

namespace pianobt {

// `base` is the resource's RPMh address (cmd-db); each command's register is an offset from it. 0, -22 (bad arguments) or
// pianoRpmhVote's.
inline int vrmSend(uint32_t base, const PianoWcnVrmCmd *cmds, unsigned count)
{
  if (!base || !cmds || !count || count > 3) return -22;
  piano_rpmh_cmd batch[3];
  for (unsigned c = 0; c < count; ++c) batch[c] = {base + cmds[c].reg, cmds[c].value, 1u};
  return pianoRpmhVote(batch, count);
}

}  // namespace pianobt
