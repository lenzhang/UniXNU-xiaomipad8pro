// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "DirectDisk.h"

// The Data disk's staging memory: one pool of five 1 MiB chunks for every request, however many are admitted (data-store-depth,
// data-store-split-streams, data-store-pipeline). Adapted from yzddmr6/onepluspad-2pro-macos d8d0ec452d (see UPSTREAM): its pool of
// kDirectMaxBatch + 1 stages of 1 MiB, and its rule that an extra stage is refused while another request waits for one or when it
// would take the last free megabyte. There a request holds a whole stage; here a chunk is lent in runs of 128 KiB (one command of a
// small request), because a 4 KiB write past its completion (PipelineDirect.h) keeps its stage until it is collected.
//
// A request takes memory when it stages data and gives it back when the command is done; a read into the caller's own pages and a
// request that waits for its turn or its range hold none. A request that holds memory never waits for more, so every waiter's memory
// comes back. Every call is made with the disk's gate.
struct DirectStagePool {
  static constexpr unsigned kChunks = 5, kUnits = 8;
  static constexpr uint32_t kUnitPages = kDirectStagePages, kChunkPages = kDirectLargeStagePages;
  static_assert(kUnits * kUnitPages == kChunkPages, "a chunk is eight units");

  struct Lease {
    uint8_t *data = nullptr;
    uint32_t pages = 0;
    uint8_t chunk = 0, mask = 0;
    explicit operator bool() const { return data != nullptr; }
  };

  uint8_t *chunk[kChunks] = {};
  uint8_t busy[kChunks] = {};   // units lent
  uint8_t lost[kChunks] = {};   // units a command may still own: lent for good
  unsigned chunks = 0, waiting = 0, used = 0, peak = 0;
  uint64_t waits = 0;

  void add(uint8_t *memory) { chunk[chunks++] = memory; }
  unsigned units() const { return chunks * kUnits; }
  // Whether a waiter can still be served by memory coming back.
  bool usable() const {
    for (unsigned c = 0; c < chunks; ++c)
      if (lost[c] != 0xff) return true;
    return false;
  }

  // Memory for up to `pages`. A request's first stage may be smaller than asked for, down to one unit. A spare one (a further lane,
  // a write that completes early) is all of it or none.
  Lease take(uint32_t pages, bool spare) {
    unsigned n = 1;
    while (n < kUnits && n * kUnitPages < pages) n *= 2;
    if (spare && (waiting || n * kUnitPages < pages || units() - used < n + kUnits)) return {};
    for (; n; n /= 2) {
      int best = -1;
      unsigned bestMask = 0, bestBusy = 0;
      for (unsigned c = 0; c < chunks; ++c) {
        const unsigned taken = static_cast<unsigned>(__builtin_popcount(busy[c]));
        if (best >= 0 && taken <= bestBusy) continue;   // the fullest chunk that has room, so whole chunks stay whole
        for (unsigned at = 0; at < kUnits; at += n) {
          const unsigned mask = ((1U << n) - 1) << at;
          if (busy[c] & mask) continue;
          best = static_cast<int>(c);
          bestMask = mask;
          bestBusy = taken;
          break;
        }
      }
      if (best >= 0) {
        busy[best] |= static_cast<uint8_t>(bestMask);
        used += n;
        if (used > peak) peak = used;
        Lease lease;
        lease.data = chunk[best] + static_cast<uint64_t>(__builtin_ctz(bestMask)) * kUnitPages * persist::kBlock;
        lease.pages = n * kUnitPages < pages ? n * kUnitPages : pages;
        lease.chunk = static_cast<uint8_t>(best);
        lease.mask = static_cast<uint8_t>(bestMask);
        return lease;
      }
      if (spare) break;
    }
    return {};
  }

  // The request's first stage: waits for memory (Env::reap collects a pending write, Env::wait releases the gate). Empty only when
  // every unit is lost.
  template<class Env> Lease takeWaiting(Env &env, uint32_t pages) {
    Lease lease = take(pages, false);
    if (lease) return lease;
    ++waits;
    ++waiting;
    while (usable() && !(lease = take(pages, false)))
      if (!env.reap()) env.wait();
    --waiting;
    return lease;
  }

  // `live`: a command may still own the memory. It stays lent, like the transport's poisoned slots.
  template<class Env> void give(Env &env, Lease &lease, bool live) {
    if (!lease) return;
    if (live) lost[lease.chunk] |= lease.mask;
    else {
      busy[lease.chunk] &= static_cast<uint8_t>(~lease.mask);
      used -= static_cast<unsigned>(__builtin_popcount(lease.mask));
    }
    lease = Lease();
    if (waiting) env.wake();
  }

  // At the disk's end: every chunk no command may still own.
  template<class Free> void release(Free free) {
    for (unsigned c = 0; c < chunks; ++c)
      if (!lost[c]) free(chunk[c]);
    chunks = 0;
  }
};
