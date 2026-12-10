// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "../PianoRam.h"

namespace piano_ram_fixture {

// Each representative address starts a managed 2 MiB run on this model.
inline constexpr uint64_t managed[] = {0x9ee00000ull, 0x880000000ull, 0xdff000000ull};
inline constexpr uint64_t firmware[] = {0x9b300000ull, 0x9bb00000ull, 0x9c300000ull, 0x9cb00000ull, 0x9d200000ull, 0xfc800000ull};
inline constexpr uint64_t blockBytes = 2u << 20;

inline bool managedPage(uint64_t page)
{
  for (uint64_t pa : managed) {
    const uint64_t first = pianoram::pageOf(pa);
    if (page >= first && page - first < blockBytes / pianoram::kPage) return true;
  }
  return false;
}

} // namespace piano_ram_fixture
