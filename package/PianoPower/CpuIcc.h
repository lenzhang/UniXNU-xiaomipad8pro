// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "../PianoA830/adreno830/platform/sm8750/Sm8750Rpmh.h"

namespace cpuicc {

// The hard conditions under which the CPU bus vote is withdrawn. An ordinary
// thermal step (a governor limit below the top level) is deliberately not an
// input: thermal acts through the CPU frequency caps, and the vote follows the
// clusters' clocks (Sm8750ClusterMemoryKbps), as Android's memlat does.
inline bool voteAllowed(bool critical, bool unresolved, bool batteryHot, bool thermalValid0, bool thermalValid1,
                        bool cut0, bool cut1, bool domainOk0, bool domainOk1)
{
  return !critical && !unresolved && !batteryHot && thermalValid0 && thermalValid1 && !cut0 && !cut1 && domainOk0 &&
         domainOk1;
}

// Linux sm8750.c: chm_apps belongs to SH1, qns_llcc to SH0, and ebi to
// MC0 + ACV. Node bus widths are 16 and 4 for LLCC and EBI respectively.
// The clusters vote a peak only. Linux's SH1 and ACV are BIT(0) enables
// for any nonzero demand. Keepalive comes from the underlying voter.
struct Resource {
  const char *name;
  uint8_t busWidth;
  uint32_t addr = 0, unit = 0;
  uint16_t width = 0;
  uint8_t vcd = 0;

  // This client's Y before shared voter composition. A withdrawn client
  // contributes zero even if another client keeps the resource alive.
  uint32_t peakField(uint32_t peak) const
  {
    if (!peak) return 0;
    return busWidth ? Sm8750BcmPeakField(peak, width, busWidth, unit) : 1u;
  }
};

struct Path {
  static constexpr unsigned kCount = 4;
  Resource resources[kCount] = {};

  int discover(const Sm8750CmdDb &db)
  {
    constexpr Resource nodes[kCount] = {{"SH1", 0}, {"SH0", 16}, {"MC0", 4}, {"ACV", 0}};
    Path found;
    for (unsigned i = 0; i < kCount; ++i) {
      Resource entry = nodes[i];
      const int rc = Sm8750CmdDbBcm(&db, entry.name, &entry.addr, &entry.unit, &entry.width, &entry.vcd);
      if (rc) return rc;
      if (entry.busWidth && (!entry.unit || !entry.width)) return Sm8750RpmhCorrupt;
      for (unsigned j = 0; j < i; ++j)
        if (found.resources[j].addr == entry.addr) return Sm8750RpmhCorrupt;
      unsigned at = i;
      while (at && found.resources[at - 1].vcd > entry.vcd) {
        found.resources[at] = found.resources[at - 1];
        --at;
      }
      found.resources[at] = entry;
    }
    *this = found;
    return 0;
  }

  Sm8750RpmhRequest request(uint32_t peak, uint32_t &maskVotes) const
  {
    Sm8750RpmhRequest out{};
    maskVotes = 0;
    if (!peak) return out;
    out.count = kCount;
    for (unsigned i = 0; i < out.count; ++i) {
      const Resource &bcm = resources[i];
      const bool commit = i + 1 == out.count || bcm.vcd != resources[i + 1].vcd;
      const uint32_t field = bcm.peakField(peak);
      out.cmd[i] = {bcm.addr, Sm8750BcmCommand(commit, 1, 0, field)};
      if (!bcm.busWidth) maskVotes |= 1u << i;
      if (commit) out.wait_mask |= 1u << i;
    }
    return out;
  }
};

}  // namespace cpuicc
