// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. All rights reserved.
// Frame feeding pace and CPU floor inspired by OPPO Pad Mini PR #354. See NOTICE.
#pragma once
#include "VideoSurvey.h"
#include "VideoStreamState.h"

namespace pianovideo {

// The rolling macroblock rate of all sessions together, over successful hardware submissions only. 1080p60 is 490k
// macroblocks/s, 1440p60 864k, 4K24 778k and 4K60 1944k; 1080p30 (245k) and 720p30 (108k) stay on the baseline votes.
//   start  three pictures whose pace since the oldest one in the window is kStartRate: a scrubbing burst needs no full
//          window, and a slow stream submitted in small batches has the previous batch in its window, so it does not qualify
//   keep   the whole window's work at kKeepRate: a late or dropped picture does not end a 1080p60 stream's vote
// Each qualifying submission holds the vote for kHoldUs, longer than the gap between 4K24 pictures or reordered batches.
// Completions do not end it: the core is faster than the display, so between two pictures nothing is pending.
struct VideoBurst {
  static constexpr uint32_t kStartRate = 450000, kKeepRate = 400000;
  static constexpr uint64_t kWindowUs = 200000, kHoldUs = 100000;
  static constexpr unsigned kMinPictures = 3, kPictures = 64;
  static constexpr uint32_t kDdrKbps = 2 * kVideoMemKbps[0]; // 4K120
  struct Picture {
    uint64_t at;
    uint32_t mbs, slot;
  } picture[kPictures] = {};   // oldest first
  unsigned count = 0;
  uint64_t until = 0;

  void clear() { count = 0; until = 0; }
  void submit(uint64_t now, unsigned slot, uint32_t mbpf)
  {
    trim(now, ~0u);
    if (count == kPictures) {   // over 320 pictures/s: the pace is over a shorter span
      for (unsigned i = 1; i < count; ++i) picture[i - 1] = picture[i];
      --count;
    }
    picture[count++] = {now, mbpf, slot};
    const bool fast = (work() - picture[0].mbs) * 1000000 >= kStartRate * (now - picture[0].at);
    if (count >= kMinPictures && (fast || (until > now && sustained()))) until = now + kHoldUs;
  }
  // A session that drains or closes takes its pictures along. The others keep the vote only on their own work.
  void end(uint64_t now, unsigned slot)
  {
    trim(now, slot);
    if (!sustained()) until = 0;
  }
  uint64_t deadline(uint64_t now)
  {
    if (until <= now) until = 0;
    return until;
  }
  static bool allowed(ThermalDie die, bool skinLimited, bool skinValid)
  {
    return die != ThermalDie::none && skinValid && thermalOppCap(die, skinLimited) == kThermalNoCap;
  }
  static uint32_t bandwidth(uint32_t base, bool active)
  {
    return active && base < kDdrKbps ? kDdrKbps : base;
  }

 private:
  uint64_t work() const
  {
    uint64_t sum = 0;
    for (unsigned i = 0; i < count; ++i) sum += picture[i].mbs;
    return sum;
  }
  bool sustained() const { return work() * 1000000 >= kKeepRate * kWindowUs; }
  void trim(uint64_t now, unsigned ended)
  {
    unsigned kept = 0;
    for (unsigned i = 0; i < count; ++i)
      if (now - picture[i].at <= kWindowUs && picture[i].slot != ended) picture[kept++] = picture[i];
    count = kept;
  }
};

} // namespace pianovideo
