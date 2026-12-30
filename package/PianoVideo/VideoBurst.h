// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Per-session pace and CPU floor inspired by OPPO Pad Mini PR #354. See NOTICE.
#pragma once
#include "VideoSurvey.h"
#include "VideoStreamState.h"

namespace pianovideo {

// Count successful hardware submissions only. A short run at 4K60/120
// or a faster-than-display run at smaller sizes needs help feeding Iris.
// An open session, retries and parallel slow players generate no demand.
struct VideoBurst {
  static constexpr uint64_t kExpiryUs = 40000;
  static constexpr uint32_t kDdrKbps = 2 * kVideoMemKbps[0]; // 4K120
  struct Pace {
    uint64_t last = 0, until = 0;
    unsigned streak = 0, pending = 0;
    void submit(uint64_t now, uint32_t mbpf)
    {
      const unsigned gap = mbpf >= 30000 ? 25000 : 7000;
      if (now < last || now - last > gap) streak = 0;
      last = now;
      if (streak < 4) ++streak;
      ++pending;
      until = streak == 4 ? now + kExpiryUs : 0;
    }
    void complete()
    {
      if (pending) --pending;
      if (!pending) until = 0; // keep cadence only, no vote between isolated jobs
    }
  } slot[stream::kMaxNativeSessions];
  void clear() { for (auto &p : slot) p = {}; }
  uint64_t deadline(uint64_t now)
  {
    uint64_t next = 0;
    for (auto &p : slot) {
      if (p.until <= now) p.until = 0;
      if (p.until && (!next || p.until < next)) next = p.until;
    }
    return next;
  }
  static bool allowed(ThermalDie die, bool skinLimited, bool skinValid)
  {
    return die != ThermalDie::none && skinValid && thermalOppCap(die, skinLimited) == kThermalNoCap;
  }
  static uint32_t bandwidth(uint32_t base, bool active)
  {
    return active && base < kDdrKbps ? kDdrKbps : base;
  }
};

} // namespace pianovideo
