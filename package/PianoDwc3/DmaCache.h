// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>

namespace pianousb {

// All independently owned DMA regions start and end on these boundaries.
// This covers 64-byte cache lines and leaves room for 128-byte lines.
constexpr uint32_t kDmaIsolation = 128;
constexpr bool useCachedDma(unsigned smmu, bool requested, uint32_t line)
{
  return smmu == 2 && requested && line && line <= kDmaIsolation && !(line & (line - 1));
}

enum class CacheOp { clean, cleanInvalidate };

// Operate on the lines intersecting the range, then complete the operation
// before starting device DMA or reading its results. WC still needs ordering.
template <class Ops>
void syncDma(Ops &ops, CacheOp op, uintptr_t at, uint32_t len, uint32_t line, bool cached)
{
  if (!len) return;
  if (!cached) { ops.uncachedBarrier(); return; }
  const uintptr_t last = (at + len - 1) & ~uintptr_t(line - 1);
  for (uintptr_t p = at & ~uintptr_t(line - 1); ; p += line) {
    ops.cacheLine(op, p);
    if (p == last) break;
  }
  ops.cacheBarrier();
}

}  // namespace pianousb
