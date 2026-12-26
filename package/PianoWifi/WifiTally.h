// SPDX-License-Identifier: BSD-2-Clause-Patent
// What the chip sent, for the question "what woke the thread" (docs/drivers/wifi.md section 13.8): the copy engine's messages by
// pipe and the firmware's events by identifier since the last association, and the scans since the boot. One fixed table, written
// by the ladder's thread alone, without a lock; machdep.piano_wifi_events reads a copy. Host tests: tests/wmi_host.cpp. New code
// for this repository.
#pragma once
#include <stdint.h>
#include "WifiHw.h"

namespace pianowifi {

struct EventCount {
  uint32_t id = 0, count = 0;
};

// One more event of `id` in a table of `size` kinds, `kinds` of them used; a kind the table has no room for goes to `more`.
inline void countKind(EventCount *table, uint32_t size, uint32_t &kinds, uint32_t &more, uint32_t id)
{
  for (uint32_t i = 0; i < kinds; ++i)
    if (table[i].id == id) {
      __atomic_store_n(&table[i].count, table[i].count + 1, __ATOMIC_RELAXED);
      return;
    }
  if (kinds == size) {
    __atomic_store_n(&more, more + 1, __ATOMIC_RELAXED);
    return;
  }
  __atomic_store_n(&table[kinds].id, id, __ATOMIC_RELAXED);
  __atomic_store_n(&table[kinds].count, 1, __ATOMIC_RELAXED);
  __atomic_store_n(&kinds, kinds + 1, __ATOMIC_RELEASE);   // a reader that sees the kind sees its row
}

struct MessageTally {
  static constexpr uint32_t kKinds = 32;
  uint32_t change = 0;                      // odd while the table is being cleared
  uint32_t associations = 0, scans = 0;     // since the boot; a scan counts when the firmware reports its start
  uint64_t sinceMs = 0;                     // the last association, 0 before the first
  uint32_t pipe[kCeHostPipeCount] = {};     // messages the copy engine finished, by pipe: in on 1 and 2, out on 0, 3 and 4
  EventCount event[kKinds];
  uint32_t kinds = 0, more = 0;

  void message(uint32_t p)
  {
    if (p < kCeHostPipeCount) __atomic_store_n(&pipe[p], pipe[p] + 1, __ATOMIC_RELAXED);
  }
  void firmwareEvent(uint32_t id) { countKind(event, kKinds, kinds, more, id); }
  void scanStarted() { __atomic_store_n(&scans, scans + 1, __ATOMIC_RELAXED); }
  void associated(uint64_t nowMs)
  {
    __atomic_store_n(&change, change + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    __atomic_store_n(&kinds, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&more, 0, __ATOMIC_RELAXED);
    for (uint32_t &p : pipe) __atomic_store_n(&p, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&associations, associations + 1, __ATOMIC_RELAXED);
    __atomic_store_n(&sinceMs, nowMs, __ATOMIC_RELAXED);
    __atomic_store_n(&change, change + 1, __ATOMIC_RELEASE);
  }
  // From another thread. False when an association cleared the table every time it was tried: ask again.
  bool read(MessageTally &out) const
  {
    for (unsigned tries = 0; tries < 4; ++tries) {
      const uint32_t before = __atomic_load_n(&change, __ATOMIC_ACQUIRE);
      if (before & 1) continue;
      out.kinds = __atomic_load_n(&kinds, __ATOMIC_ACQUIRE);
      for (uint32_t i = 0; i < out.kinds; ++i)
        out.event[i] = {__atomic_load_n(&event[i].id, __ATOMIC_RELAXED), __atomic_load_n(&event[i].count, __ATOMIC_RELAXED)};
      for (uint32_t i = 0; i < kCeHostPipeCount; ++i) out.pipe[i] = __atomic_load_n(&pipe[i], __ATOMIC_RELAXED);
      out.more = __atomic_load_n(&more, __ATOMIC_RELAXED);
      out.scans = __atomic_load_n(&scans, __ATOMIC_RELAXED);
      out.associations = __atomic_load_n(&associations, __ATOMIC_RELAXED);
      out.sinceMs = __atomic_load_n(&sinceMs, __ATOMIC_RELAXED);
      __atomic_thread_fence(__ATOMIC_ACQUIRE);
      if (__atomic_load_n(&change, __ATOMIC_RELAXED) == before) return true;
    }
    return false;
  }
};

// The table as one line, "association=2 for 600000 ms scans=5; pipes: ce0=0 ...; events: 0x1d011=330 ... more=0".
inline void tallyLine(const MessageTally &t, uint64_t nowMs, char *line, uint32_t bytes)
{
  uint32_t at = 0;
  auto put = [&](const char *format, auto... values) {
    if (at >= bytes) return;
    const int n = __builtin_snprintf(line + at, bytes - at, format, values...);
    at = n < 0 ? bytes : at + uint32_t(n);
  };
  put("association=%u for %llu ms scans=%u; pipes:", t.associations,
      (unsigned long long)(t.sinceMs && nowMs > t.sinceMs ? nowMs - t.sinceMs : 0), t.scans);
  for (uint32_t i = 0; i < kCeHostPipeCount; ++i) put(" ce%u=%u", uint32_t(kCeHostPipes[i].pipe), t.pipe[i]);
  put("%s", "; events:");
  for (uint32_t i = 0; i < t.kinds; ++i) put(" %#x=%u", t.event[i].id, t.event[i].count);
  put(" more=%u", t.more);
}

}  // namespace pianowifi
