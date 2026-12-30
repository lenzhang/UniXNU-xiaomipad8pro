// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Direct output (piano-video-direct): the decoder's linear RAW picture is written by the VPU straight into the client's
// destination IOSurface instead of an arena RAW buffer that the CPU then copies (20-35 ms for one 3840x2160 P010 picture).
//
// How: a RAW slot keeps its IOVA, index and size, so the firmware sees the same buffer as before. Only the slot's level-3
// leaves change: they name the surface's own 4 KiB frames from plane 0 on. A surface-only slot has invalid leaves outside
// those frames. That needs the surface to have exactly the VPU's linear layout:
//   plane 0 on a 4 KiB boundary, both planes at the VPU's byte stride, plane 1 at stride x scanlines after plane 0.
// CoreVideo builds that layout from ordinary pixel buffer attributes (BytesPerRowAlignment = the VPU's stride alignment,
// PlaneAlignment = 4096, ExtendedPixelsBottom/Right = the coded size's rest, IOSurfaceAllocSize when the picture ends inside a
// page): VideoDirectAttributes.h. Anything else is copied as before.
//
// Portable: tests/direct_host.cpp. The kernel side (wiring, cache maintenance, TLB) is PianoVideo.cpp's.
#pragma once
#include <stdint.h>
#include "VideoArena.h"
#include "VideoDirectAttributes.h"
#include "VideoDirectMode.h"

namespace pianovideo
{
namespace session
{
// The first slot is never retargeted: pictures without a destination (do-not-output, a refused layout) decode into it.
constexpr unsigned kDirectArenaSlot = 0;

struct DirectSurface {
  uint64_t size = 0;                      // the surface's allocation, from its first byte
  uint64_t offset[2] = {}, stride[2] = {};
};
struct DirectPlan {
  uint64_t offset = 0;                    // of plane 0 in the surface: a 4 KiB multiple
  uint32_t pages = 0;                     // 4 KiB frames of the surface under the slot, from plane 0
  const char *refused = nullptr;
  CopyReason reason = CopyReason::None;
};
// stride/scanlines/rawBytes are the session's adopted VPU geometry (VideoGeometry.h): UV at stride x scanlines, the picture
// stride x scanlines x 3/2 bytes long, rawBytes its 4 KiB round-up.
inline DirectPlan directPlan(const DirectSurface &s, uint32_t stride, uint32_t scanlines, uint32_t rawBytes)
{
  DirectPlan p;
  const auto refuse = [](CopyReason reason) { return DirectPlan{0, 0, copyReasonName(reason), reason}; };
  const uint64_t uv = uint64_t(stride) * scanlines, picture = uv + uint64_t(stride) * (scanlines / 2);
  if (!stride || !scanlines || (scanlines & 31) || !rawBytes || (rawBytes & 4095) || picture > rawBytes || rawBytes - picture >= 4096) {
    return refuse(CopyReason::Geometry);
  }
  if (s.stride[0] != stride || s.stride[1] != stride) return refuse(CopyReason::Stride);
  if (s.offset[0] & 4095) return refuse(CopyReason::PlaneAlignment);
  if (s.offset[1] < s.offset[0] || s.offset[1] - s.offset[0] != uv) return refuse(CopyReason::UvOffset);
  if (s.size < s.offset[0] || s.size - s.offset[0] < picture) return refuse(CopyReason::Short);
  // Whole frames only: a partial last frame would put the picture's tail on an arena page.
  const uint64_t whole = (s.size - s.offset[0]) / 4096, need = (picture + 4095) / 4096;
  if (whole < need) return refuse(CopyReason::PartialPage);
  p.offset = s.offset[0];
  p.pages = uint32_t(whole < rawBytes / 4096 ? whole : rawBytes / 4096);
  return p;
}

// The caller owns a prepared descriptor and an output array of "pages" entries.
// Ask IOKit once per physical extent. Clip the last extent to this picture
// (the descriptor can cover an entire pool). retargetRaw checks RAM ownership.
template <class Segment>
bool framePages(uint64_t offset, unsigned pages, uint64_t *out, Segment segment)
{
  if (!pages || !out || uint64_t(pages) * 4096 > UINT64_MAX - offset) return false;
  for (unsigned i = 0; i < pages;) {
    uint64_t bytes = 0;
    const uint64_t pa = segment(offset + uint64_t(i) * 4096, bytes);
    if (!pa || (pa & ~vsmmu::kOutMask) || bytes < 4096) return false;
    const unsigned run = bytes / 4096 < pages - i ? unsigned(bytes / 4096) : pages - i;
    if (uint64_t(run - 1) * 4096 > vsmmu::kOutMask - pa) return false;
    for (unsigned j = 0; j < run; ++j) out[i + j] = pa + uint64_t(j) * 4096;
    i += run;
  }
  return true;
}

// Rewrite one RAW slot's leaves: the first `count` name `foreign` frames, the rest the arena's own. count 0 restores the
// slot. The caller guarantees the firmware does not own the buffer, then cleans the changed table lines and synchronizes
// the bank's TLB before queueing it again. When supplied, leaves is set once the table was written, even if the
// resulting walk fails verification. The caller must keep the named pages wired in that case.
inline bool retargetRaw(vsmmu::Tables &t, const Layout &layout, const Buffer &b, const uint64_t *arenaPages,
                        const uint64_t *foreign, unsigned count, unsigned *firstLeaf = nullptr, unsigned *leaves = nullptr)
{
  if (leaves) *leaves = 0;
  // The RAW slot lies inside one run (E6): that run's tables and base are the ones it is retargeted through.
  const unsigned run = layout.runOf(b.off);
  if (t.pixel != (layout.pixelBank && run != 0) || !arenaTables(t, layout.runBase(run), layout.runBytes(run)) ||
      b.base != layout.runBase(run) ||
      b.runOff != (run ? layout.split : 0) || b.type != Raw || (b.off & 4095) || !b.capacity ||
      !b.size || b.size > b.capacity || b.capacity > layout.arenaBytes() || b.off > layout.arenaBytes() - b.capacity ||
      layout.runOf(b.off + b.capacity - 1) != run)
    return false;
  const unsigned first = b.off / 4096, pages = unsigned((uint64_t(b.capacity) + 4095) / 4096);
  const unsigned leafStart = t.leaf(b.iova());
  if (count > pages || (count && !foreign) ||
      (b.surfaceOnly && (b.off < layout.surfaceStart || !layout.surfaceStart ||
                         (count && uint64_t(count) * 4096 < b.size))) ||
      (!b.surfaceOnly && (!arenaPages || uint64_t(first + pages) * 4096 > layout.backedBytes())))
    return false;
  for (unsigned i = 0; i < count; ++i)
    if (!arenaPagePa(foreign[i])) return false;
  if (!b.surfaceOnly)
    for (unsigned i = count; i < pages; ++i)
      if (!arenaPagePa(arenaPages[first + i])) return false;
  const auto physical = [&](unsigned i) { return i < count ? foreign[i] : b.surfaceOnly ? 0 : arenaPages[first + i]; };
  for (unsigned i = 0; i < pages; ++i) {
    auto &leaf = t.cpu[leafStart + i];
    const uint64_t pa = physical(i);
    const uint64_t want = pa ? vsmmu::pageDesc(pa) : 0;
    if (leaf != want) leaf = want;
  }
  if (firstLeaf) *firstLeaf = leafStart;
  if (leaves) *leaves = pages;
  return vsmmu::verifyLeaves(t, b.iova(), pages, physical);
}

// Which slot takes a destination: the one that already names it, else a free one never used, else the least recently used
// free one. Slot 0 is the arena's. `busy` slots (queued to the firmware or lent to the consumer) are never chosen.
// The registry is as wide as the stream's RAW ledger (no arbitrary cap): a direct layout provisions its RAW pool to the
// pixel window's budget (VideoBuffers.h Layout::populate), and psc.n does not bound it.
struct DirectSlots {
  static constexpr unsigned Max = stream::Raws;
  uint64_t identity[Max] = {};            // 0 = arena pages
  uint64_t stamp[Max] = {};
  uint64_t clock = 0;
  int choose(uint64_t wanted, unsigned slots, const bool *busy)
  {
    if (!wanted || slots > Max) return -1;
    int best = -1;
    for (unsigned i = kDirectArenaSlot + 1; i < slots; ++i) {
      if (busy[i]) continue;
      if (identity[i] == wanted) { best = int(i); break; }
      if (best < 0 || (!identity[i] && identity[best]) || (!identity[i] == !identity[best] && stamp[i] < stamp[best])) best = int(i);
    }
    if (best >= 0) stamp[best] = ++clock;
    return best;
  }
};
// The destination slots a direct session's layout gives it: every RAW slot past slot 0, bounded by the pixel-window
// provisioning and the registry. psc.n is the firmware's DPB count, not a limit on destinations.
inline unsigned directSlotCount(const Layout &layout)
{
  return layout.rawCount < DirectSlots::Max ? layout.rawCount : DirectSlots::Max;
}
} // namespace session
} // namespace pianovideo
