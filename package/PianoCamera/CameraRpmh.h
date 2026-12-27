// SPDX-License-Identifier: GPL-2.0-or-later
// One RPMh request of the camera's (a rail's registers, or the shared multimedia votes' ARC and BCM words) through the kernel's
// transport (PianoRpmhVote.h, k27 0205), which has the owner word, the TCS and the completion.
#pragma once
#include <stdint.h>
#include "CmdDb.h"
#include "CameraPower.h"
#include "PianoRpmhVote.h"

namespace pianocamera {

// One command at its full RPMh address (an ARC's or a BCM's: level 3's shared multimedia votes, PianoMmVotes.h).
struct RpmhCmd {
  uint32_t addr, data;
};

// 0, -22 (bad arguments) or pianoRpmhVote's.
inline int rpmhSend(const RpmhCmd *cmds, unsigned count)
{
  if (!cmds || !count || count > 3) return -22;
  piano_rpmh_cmd batch[3];
  for (unsigned c = 0; c < count; ++c) {
    if (!cmds[c].addr) return -22;
    batch[c] = {cmds[c].addr, cmds[c].data, 1u};
  }
  return pianoRpmhVote(batch, count);
}
// `base` is the resource's RPMh address (cmd-db); each command's register is an offset from it.
inline int vrmSend(uint32_t base, const VrmCmd *cmds, unsigned count)
{
  if (!base || !cmds || !count || count > 3) return -22;
  RpmhCmd full[3];
  for (unsigned c = 0; c < count; ++c) full[c] = {base + cmds[c].reg, cmds[c].value};
  return rpmhSend(full, count);
}

}  // namespace pianocamera
