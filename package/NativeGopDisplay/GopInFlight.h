// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. See full-cursor-1227/.
// Origin: yzddmr6/onepluspad-2pro-macos drivers/soc/display/NativeGopDisplay/GopCompose.h
#pragma once
#include <stdint.h>

namespace gopcompose {

// Requests detached from the family queue in programming order. The worker
// can finish several batches before the work loop runs, especially during
// capture. Keep the outcome and stamps of the covering job on each entry.
// The gate owns request pointers. fCopyLock serializes results and readers.
template <typename Swap, typename Trace = uint32_t, unsigned N = 16>
struct InFlight {
  struct Result {
    bool shown;
    uint64_t time, absolute, trace;
  };
  struct Entry {
    Swap *swap;
    uint32_t id;
    uint64_t serial, start;
    bool cursor;
    Trace info;
    Result result;
    bool ready, independent;
  };
  Entry entry[N]{};
  unsigned first = 0, count = 0, readers = 0;

  bool empty() const { return !count; }
  bool full() const { return count == N; }
  bool contains(uint32_t id) const
  {
    for (unsigned i = 0; i < count; ++i)
      if (entry[(first + i) % N].id == id) return true;
    return false;
  }
  const Entry &front() const { return entry[first]; }
  const Entry &last() const { return entry[(first + count - 1) % N]; }
  uint64_t lastSerial() const { return count ? last().serial : 0; }
  bool mustWait(uint64_t serial, uint64_t done) const { return count || readers || serial > done; }

  void push(Swap *swap, uint32_t id, uint64_t serial, uint64_t start, bool cursor,
            const Trace &info, uint64_t done, bool independent = false)
  {
    if (serial < lastSerial()) serial = lastSerial();
    // No new drawing (e.g. a stale priority move) still follows older work.
    const bool ready = serial <= done;
    const Result result = ready && count ? last().result : Result{true, 0, 0, ~uint64_t(0)};
    entry[(first + count++) % N] = {swap, id, serial, start, cursor, info, result, ready, cursor && independent};
  }

  // A merged job has its newest serial. A miss is an explicit drop, never
  // forwarded to the family's successful presentation callback.
  void finish(uint64_t serial, Result result)
  {
    for (unsigned i = 0; i < count; ++i) {
      Entry &e = entry[(first + i) % N];
      if (e.serial > serial) break;
      if (!e.ready) {
        e.result = result;
        e.ready = true;
      }
    }
  }

  // The family applies only a swap's own layer mask. An independent
  // cursor may pass pending base-only swaps after its own verified latch.
  bool finishCursor(uint64_t serial, Result result)
  {
    bool any = false;
    for (unsigned i = 0; i < count; ++i) {
      Entry &e = entry[(first + i) % N];
      if (e.serial > serial) break;
      if (!e.ready && e.independent) {
        e.result = result;
        e.ready = any = true;
      }
    }
    return any;
  }

  bool popDone(Entry &out)
  {
    if (!count || readers) return false;
    unsigned at = 0;
    while (at < count && !entry[(first + at) % N].ready) ++at;
    if (at == count || (at && !entry[(first + at) % N].independent)) return false;
    out = entry[(first + at) % N];
    for (; at; --at) entry[(first + at) % N] = entry[(first + at - 1) % N];
    first = (first + 1) % N;
    --count;
    return true;
  }
};

} // namespace gopcompose
