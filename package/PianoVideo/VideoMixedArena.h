// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#pragma once
#include "VideoArena.h"

// The wide (4K) reservation of the boot arena: its layout, the held test, and the CPU-alias self-test of an arena mapped copyback
// over write-combined pages. The RAM16G mixed arena (region0 slabs + XNU pages behind one descriptor) is gone with the driver
// pools (IMPL-WP3): one reservation, XNU pages, one backing. WP4 deletes the reservation itself (per-session arena).
namespace pianovideo::session {

inline uint32_t mixedArenaLayout(Layout &layout)
{
  if (!layout.initHevc(kWideHevcWidth, kWideHevcCodedHeight, 8)) return 0;
  const uint32_t main = layout.arenaBytes();
  // The widest AVC layout (AVC-4K.md) shares the reservation, one session at a time: it must fit under the Main10 one.
  if (!layout.init(kWideAvcWidth, kWideAvcCodedHeight)) return 0;
  const uint32_t avc = layout.arenaBytes();
  if (!layout.initHevc(kWideHevcWidth, kWideHevcCodedHeight, 10)) return 0;
  const uint32_t main10 = layout.arenaBytes();
  if (!main || !main10 || !avc || main10 < main || main10 < avc) return 0;
  return main10 < kAvcArenaBytes ? kAvcArenaBytes : main10;
}

// The 4K layout reservation (AVC-4K.md): the Main10 3840x2176 layout rounded to 2 MiB, which also holds the widest AVC layout.
// geometry_host checks it equals mixedArenaLayout(). Held means a level-6 boot reservation of at least this size (piano-video-4k=1:
// all of it from the VM). The 256 MiB legacy arena is not.
constexpr bool wideReservationHeld(uint32_t arenaBytes)
{
  return arenaBytes >= kWideReservationBytes;
}

// Resolve the CPU alias independently before any writes. Sample both ends of
// each 4 KiB page, with all writes preceding reads so aliased pages fail.
// Return the first failing check for the boot report, or nullptr on success.
// The pattern is distinct per address (a mix of the page's own address), so an alias between two pages reads back wrong.
constexpr uint64_t kAliasPattern = 0x5049414e4f565445ull;   // "PIANOVTE"
constexpr uint64_t patternAt(uint64_t pa) { return (pa * 0x9e3779b97f4a7c15ull) ^ kAliasPattern; }

template <class Physical, class Sync>
const char *mixedAliasFailure(volatile uint64_t *alias, const uint64_t *pages, unsigned count, Physical physical, Sync sync,
                              int &failedPage, uint64_t &failedResolved)
{
  failedPage = -1;
  failedResolved = 0;
  for (unsigned i = 0; i < count; ++i) {
    const uint64_t resolved = physical(alias + i * 512);
    if (resolved != pages[i]) {
      failedResolved = resolved;
      failedPage = int(i);
      return "alias-translation";
    }
  }
  for (unsigned i = 0; i < count; ++i) {
    alias[i * 512] = patternAt(pages[i]);
    alias[i * 512 + 511] = patternAt(pages[i] + 4088);
  }
  sync();
  for (unsigned i = 0; i < count; ++i) {
    if (alias[i * 512] != patternAt(pages[i]) ||
        alias[i * 512 + 511] != patternAt(pages[i] + 4088)) {
      failedPage = int(i);
      failedResolved = pages[i]; // verified in the translation pass
      break;
    }
  }
  if (failedPage >= 0) {
    for (unsigned i = 0; i < count; ++i) {
      alias[i * 512] = 0;
      alias[i * 512 + 511] = 0;
    }
    sync();
    return "alias-pattern";
  }
  return nullptr;
}

} // namespace pianovideo::session
