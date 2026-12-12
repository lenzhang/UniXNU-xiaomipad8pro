/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_WIFI_LINK_QUALITY_H
#define PIANO_WIFI_LINK_QUALITY_H

#include <stdint.h>

namespace pianowifi {

constexpr bool validLinkRssi(int dbm) { return dbm >= -127 && dbm < 0; }

constexpr int linkQuality(bool active, int dbm)
{
  if (!active) return -2;  // IFNET_LQM_THRESH_OFF
  if (!validLinkRssi(dbm)) return -1;  // IFNET_LQM_THRESH_UNKNOWN
  if (dbm >= -60) return 100;  // IFNET_LQM_THRESH_GOOD
  // XNU's 10 tier can schedule TCP aborts. Keep weak links minimally viable.
  return dbm >= -75 ? 50 : 20;
}

// The interface counters under Skywalk (ported from the upstream fork's 813422a, BSD-2-Clause-Patent). On macOS 27 XNU attaches
// a compatibility Skywalk netif nexus to an IOEthernetInterface (IFCAP_SKYWALK in its capabilities) and its input thread skips
// dlil_input_stats_sync(), since a native Skywalk driver counts in the nexus ring: the packets and bytes the family's
// inputPacket hands up (and the packets out) are then counted nowhere, and netstat -ib, Activity Monitor and NET_RT_IFLIST2 read
// 0 for ever. With that capability the driver counts them itself (ifnet_stat_increment_in / _out); without it the input
// thread's sync counts them, and the driver must not (twice). The bytes out are counted by the dequeue already.
constexpr uint32_t kIfcapSkywalk = 0x400;   // net/if.h IFCAP_SKYWALK (checked against it where the kext includes it)
constexpr bool skywalkOwesStats(uint32_t capabilities) { return (capabilities & kIfcapSkywalk) != 0; }

// `packets` (and `bytes`) the driver handed to the stack: counted through `increment(packets, bytes)` when the interface's
// capabilities say Skywalk; nothing for none. Returns whether it counted.
template <class Increment>
inline bool skywalkAccount(uint32_t capabilities, uint32_t packets, uint64_t bytes, Increment increment)
{
  if (!packets || !skywalkOwesStats(capabilities)) return false;
  increment(packets, bytes);
  return true;
}

struct RxBatchStats {
  static constexpr unsigned limit = 64;
  unsigned pending = 0, queued = 0;
  unsigned largest = 0;
  uint64_t queuedBytes = 0;   // of the frames queued in this batch (the Skywalk byte count, skywalkAccount)
  uint64_t batches = 0, drops = 0, sizes[7] = {};

  bool add(bool accepted, uint32_t bytes = 0)
  {
    queued += accepted;
    if (accepted) queuedBytes += bytes;
    return ++pending == limit;
  }

  // The bytes of `submitted` frames of this batch (call before finish): all the queued bytes when the family submitted every
  // queued frame, else their share (the family does not say which frames it kept).
  uint64_t submittedBytes(unsigned submitted) const
  {
    if (!queued || !submitted) return 0;
    if (submitted >= queued) return queuedBytes;
    return queuedBytes * submitted / queued;
  }

  // Keep the upstream histogram buckets (1, 2–3, 4–7, …, 64).
  unsigned finish(unsigned submitted)
  {
    if (!pending) return 0;
    const unsigned lost = pending - (submitted < queued ? submitted : queued);
    drops += lost;
    if (pending > largest) largest = pending;
    ++batches;
    ++sizes[31u - unsigned(__builtin_clz(pending))];
    pending = queued = 0;
    queuedBytes = 0;
    return lost;
  }
};

}  // namespace pianowifi

#endif
