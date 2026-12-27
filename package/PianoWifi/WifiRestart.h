// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// PianoWifi: how long a pass of the ladder waits for a chip that is silent, and what brings the next pass after one that failed.
// New code for this repository, held by tests/latewifi_host.cpp together with the driver's own restartWait.
//
// The reference is this tablet's Linux driver (ath12k, read for its behaviour only). It gives a request over QMI 10 s
// (ATH12K_QMI_WLANFW_TIMEOUT_MS) and the MHI host 90 s to bring the firmware up (MHI_TIMEOUT_DEFAULT_MS), and it waits for the
// firmware's service and for each of its indications without any deadline. Linux never starts such a firmware again. Here a
// silence ends the pass after kPatienceMs, and every pass in a row that fails doubles that up to eight times, so that a late
// service is met and a firmware that hangs without an error is still replaced.
#pragma once
#include <stdint.h>
#include "WifiUserControl.h"

namespace pianowifi {

struct WifiRestart {
  static constexpr uint32_t kPatienceMs = 90000;
  static constexpr uint32_t kBackoffLongestMs = 120000;
  uint32_t run = 0;          // passes in a row that did not open the port
  uint32_t joinServed = 0;   // the join request that last cut a back-off short

  uint32_t patienceMs() const { return kPatienceMs << (run < 3 ? run : 3u); }
  uint32_t backoffMs() const
  {
    constexpr uint32_t steps[] = {1000, 5000, 15000, 30000, 60000, kBackoffLongestMs};
    return steps[run < 6 ? run : 5];
  }
  void failed() { if (run != UINT32_MAX) ++run; }
  void fresh() { run = 0; }   // the port opened, the system woke, or the user turned the radio on
  // A new SET20 does not sit out a back-off. The same one never does so twice: airportd's request outlives several short
  // passes, and each of them would power the chip up again at once.
  bool joinCuts(uint32_t generation)
  {
    if (!generation || generation == joinServed) return false;
    joinServed = generation;
    return true;
  }
};

// The time between two passes. A failed pass runs again after its back-off. One that found no firmware runs again when the
// partition is there, however late NativeUfs publishes it: the chip stays off meanwhile and nothing is counted as a failure.
struct WifiRestartWait {
  enum Kind : uint32_t { Idle, Retry, Firmware };
  static constexpr uint32_t kLookFirstMs = 100, kLookLongestMs = 10000;
  Kind kind = Idle;
  uint32_t look = kLookFirstMs;
  uint64_t due = 0;

  void begin(Kind what, uint64_t now, uint32_t backoffMs)
  {
    kind = what;
    look = kLookFirstMs;
    due = now + (what == Retry ? backoffMs : 0u);
  }
  // `firmware()` looks for the partition. It is only called when a look is due.
  template <class Look>
  bool over(uint64_t now, Look firmware)
  {
    if (kind == Idle || now < due) return false;
    if (kind == Retry || firmware()) return true;
    due = now + look;
    look = look * 2 < kLookLongestMs ? look * 2 : kLookLongestMs;
    return false;
  }
  // 0: only a kick ends the sleep.
  uint32_t sleepMs(uint64_t now) const { return kind == Idle ? 0u : due > now ? uint32_t(due - now) : 1u; }
};

// The deadline of what the firmware exchange waits for now: the answer to a request, the calibration, or the firmware itself.
template <class Client>
inline uint32_t wlfwPatienceMs(const Client &c, bool calibrating, uint32_t answerMs, uint32_t calibrationMs, uint32_t silenceMs)
{
  return calibrating ? calibrationMs : c.waiting ? answerMs : silenceMs;
}

// The supplicant came after the join request it was needed for had run out, unserved: the request may open again. A request the
// user or airportd cancelled, one another SET20 replaced, or one that had its attempt never does.
inline bool lateClientRejoins(const WifiJoinRequest &request, const WifiUserControl &user, uint32_t missed, uint64_t now)
{
  return missed && request.nativeOwner && request.generation == missed && !request.consumed && request.result(now) == 9 &&
         user.allowed(user.read());
}

}  // namespace pianowifi
