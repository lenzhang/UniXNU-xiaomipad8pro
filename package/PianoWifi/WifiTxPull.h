// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifiEthernet reserves queue slots before pulling from the network
// family's classq. A full queue stops the pull until a completion signals it.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace pianowifi {

// The family's driver queue length given to configureOutputPullModel. The classq retains packets a pull cannot reserve.
// The queue and the batch follow the frame queue's depth (WifiNet.h): 1024 slots, 64 taken per turn of the output thread.
constexpr uint32_t kTxPullQueueSlots = 1024;
constexpr uint32_t kTxPullBatch = 64;

constexpr int kTxPullRingFull = 55; // ENOBUFS

struct TxPullModel {
  bool configured = false;
  uint64_t outputStartCalls = 0;    // the family's calls into outputStart
  uint64_t dequeued = 0;            // frames taken from the family's classq
  uint64_t fullStops = 0;           // outputStart stopped for lack of an available reservation
  uint64_t signals = 0;             // signalOutputThread calls made (at most one per transmit turn that freed a slot)
  uint64_t turns = 0;               // the completions' notifications that reached the model (with or without a signal)

  bool active() const { return configured; }
  bool wantFrame(bool ringFull) const { return active() && !ringFull; }

  // A transmit turn freed at least one ring slot (one call per such turn, never per frame). True when the driver must
  // call the interface's signalOutputThread. Once per turn is the rate limit the pull
  // needs — a stop (kIOReturnNoResources) and its restart can never miss each other, and an idle family only runs an
  // outputStart that finds its classq empty.
  bool completionTurn()
  {
    ++turns;
    if (!active()) return false;
    ++signals;
    return true;
  }

  // The one line of machdep.piano_wifi_tx_pull_state. NUL-terminated, truncated to the capacity, returns its length
  // (EndHistory::format's rules; no addresses, no identity — counts only). No stdio here: the kext's headers build their
  // lines by hand (WifiDeafJoin.h), the same for the host test.
  size_t format(char *out, size_t capacity) const
  {
    if (!out || !capacity) return 0;
    size_t at = 0;
    auto put = [&](const char *s) {
      while (*s && at + 1 < capacity) out[at++] = *s++;
      out[at] = 0;
    };
    auto num = [&](uint64_t v) {
      char b[24];
      unsigned n = 0;
      do {
        b[n++] = char('0' + v % 10);
        v /= 10;
      } while (v && n < sizeof b);
      while (n && at + 1 < capacity) out[at++] = b[--n];
      out[at] = 0;
    };
    put("PianoWifiTxPullV1 mode=1 pull=");
    num(configured ? 1u : 0u);
    put(" outstart=");
    num(outputStartCalls);
    put(" dequeued=");
    num(dequeued);
    put(" fullstops=");
    num(fullStops);
    put(" signals=");
    num(signals);
    put(" turns=");
    num(turns);
    put(" reserve=");
    num(configured ? 1u : 0u);
    return at;
  }
};

}  // namespace pianowifi
