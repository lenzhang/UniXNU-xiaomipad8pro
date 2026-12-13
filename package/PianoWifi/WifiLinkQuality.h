/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_WIFI_LINK_QUALITY_H
#define PIANO_WIFI_LINK_QUALITY_H

#include <stdint.h>

namespace pianowifi {

constexpr bool validLinkRssi(int dbm) { return dbm >= -127 && dbm < 0; }

// The link quality metric a driver hands the network stack (ifnet_set_link_quality), in the stack's own tiers
// (bsd/net/if_private.h). The stack rounds any other number down to the next tier, so only these go out. They are that
// header's values: PianoWifiEthernet.cpp asserts the two agree where it includes the header (the host tests build without it).
constexpr int kLqmOff = -2;                // no association: the metric is off
constexpr int kLqmUnknown = -1;            // associated, the signal not known yet
constexpr int kLqmAbort = 10;              // never ours: at it the stack drops the interface's routes and TCP its connections
constexpr int kLqmMinimallyViable = 20;
constexpr int kLqmPoor = 50;
constexpr int kLqmGood = 100;

// The received signal, in dBm, where the tiers change. The stack has no tier between good and poor: a moderate signal is
// published as poor and a poor one as minimally viable.
constexpr int kLqmGoodDbm = -67;
constexpr int kLqmPoorDbm = -80;

constexpr int linkQuality(bool active, int dbm)
{
  if (!active) return kLqmOff;
  if (!validLinkRssi(dbm)) return kLqmUnknown;
  if (dbm >= kLqmGoodDbm) return kLqmGood;
  return dbm > kLqmPoorDbm ? kLqmPoor : kLqmMinimallyViable;
}

// How often, in ms, the link quality is followed: the firmware's beacon signal is asked for at this period while the port is
// open, and a metric the stack carries already goes out again at it.
constexpr uint64_t kLinkQualityPeriodMs = 10000;

// When the metric goes to the stack: at once when the signal moves to another tier, otherwise again every period (the stack
// ignores a value it carries, so that is only a check that it still does). One the stack refuses (the interface is not fully
// attached) is asked for again no sooner than a second later: never once per poll.
struct LqmPublishGate {
  static constexpr uint64_t kRetryMs = 1000;

  bool held = false;        // the stack carries `metric`
  int metric = kLqmOff;
  uint64_t at = 0;          // when it last went out (`tried` says whether it ever did)
  bool tried = false;

  bool due(uint64_t now, int next) const
  {
    if (!held) return !tried || now - at >= kRetryMs;
    return next != metric || now - at >= kLinkQualityPeriodMs;
  }
  void taken(uint64_t now, int next)
  {
    held = true;
    tried = true;
    metric = next;
    at = now;
  }
  void refused(uint64_t now)
  {
    held = false;
    tried = true;
    at = now;
  }
};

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
