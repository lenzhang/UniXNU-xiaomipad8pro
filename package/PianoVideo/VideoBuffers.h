// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: https://github.com/lenzhang/UniXNU-xiaomipad8pro commit 3365412ecd7bfe63fd7a7c83e309a25c8bec6119
// Copyright (c) 2026 Leo Zhang.
// Bounded VPU35 AVC/HEVC layouts, from the size facts at the upstream pin in UPSTREAM.
// The default layout preserves the 320x240 qualification; an explicit geometry
// selects the separate NV12 mode with SPS-sized reference storage.
#pragma once
#include <stdint.h>
#include "VideoHw.h"
#include "VideoGeometry.h"
#include "VideoStreamState.h"

namespace pianovideo
{
namespace session
{
// Two arena ranges of whole 2 MiB blocks: HIGH [kArenaBase, kIovaLimit), the tablet-proven window, and LOW [kIovaLowBase, kIovaBase),
// the IOVA rung below it. The UC region and the queues stay at kIovaBase: a session is contiguous inside ONE range, never across
// the hole. roundedArenaBytes judges a layout by the larger range.
constexpr uint32_t kArenaBase = kIovaBase + kUcRegionBytes;
constexpr uint32_t kArenaGranule = 2 * 1024 * 1024;
constexpr uint32_t kArenaIovaBytes = kIovaLimit - kArenaBase;
constexpr uint32_t kLowIovaBytes = kIovaBase - kIovaLowBase;
constexpr uint32_t kIovaWindowBytes = kArenaIovaBytes + kLowIovaBytes;
// The vendor pixel context reserves the first MiB. Start on the next complete L3 span.
constexpr uint32_t kPixelIovaBase = kArenaGranule;
constexpr uint32_t kPixelIovaBytes = kIovaLimit - kPixelIovaBase;
static_assert(!(kLowIovaBytes % kArenaGranule) && kIovaLowBase % kArenaGranule == 0, "the LOW range: whole 2 MiB blocks");
constexpr uint32_t roundedArenaBytes(uint64_t bytes)
{
  return bytes <= kArenaIovaBytes ? uint32_t((bytes + kArenaGranule - 1) & ~(uint64_t(kArenaGranule) - 1)) : 0;
}
// A layout too large for either range is placed as TWO runs (E6): the non-pixel buffers (bitstream, PERSIST, scratch), then the
// DPB/RAW pairs, each run contiguous in ONE range and each at most the larger range. The two runs together fit the window.
constexpr uint32_t roundedSpanBytes(uint64_t bytes)
{
  return bytes <= kIovaWindowBytes ? uint32_t((bytes + kArenaGranule - 1) & ~(uint64_t(kArenaGranule) - 1)) : 0;
}
constexpr bool highRange(uint32_t base, uint32_t bytes)
{
  return base >= kArenaBase && base < kIovaLimit && bytes <= kIovaLimit - base;
}
constexpr bool lowRange(uint32_t base, uint32_t bytes)
{
  return base >= kIovaLowBase && base < kIovaBase && bytes <= kIovaBase - base;
}
constexpr bool arenaRange(uint32_t base, uint32_t bytes)
{
  return bytes && (bytes % kArenaGranule == 0) && (base % kArenaGranule == 0) && (highRange(base, bytes) || lowRange(base, bytes));
}
constexpr bool pixelRange(uint32_t base, uint32_t bytes)
{
  return bytes && !(bytes % kArenaGranule) && !(base % kArenaGranule) &&
         base >= kPixelIovaBase && base < kIovaLimit && bytes <= kIovaLimit - base;
}
constexpr unsigned kMaxN = 64, kSlots = stream::Inputs + 1 + 2 * 5 + 2 * kMaxN;
// Direct output (VideoDirect.h) caches a destination under a surface-only RAW slot: each slot reserves rawBytes of the pixel
// window and no arena RAM. A direct layout asks for DirectSlots::Max slots; populate() sizes the pool from the pixel window
// while keeping room for kDirectConcurrent sessions of the same picture (the core's load admits several; the wallpaper's high
// water is three).
constexpr unsigned kDirectConcurrent = 4;
// One buffer's layout span before it and its guard: the same step add() and splitBanks() take.
inline uint64_t layoutSlotSpan(uint32_t capacity) { return ((uint64_t(capacity) + 16383) & ~16383ull) + 16384; }
// The pixel run's bytes (rounded to 2 MiB blocks as splitBanks/arenaBytes do) for a general layout of d DPB and r RAW slots.
inline uint64_t directPixelRunBytes(unsigned dpbCount, uint32_t dpbBytes, unsigned rawCount, uint32_t rawBytes)
{
  const uint64_t bytes = uint64_t(dpbCount) * layoutSlotSpan(dpbBytes) + uint64_t(rawCount) * layoutSlotSpan(rawBytes);
  return (bytes + kArenaGranule - 1) & ~uint64_t(kArenaGranule - 1);
}
// The kernel views an arena on physical pages takes (VideoArena.h PageArena): one per Bitstream slot (a decoder layout has two,
// an encoder layout's are four) and one per RAW slot a session reads back, so never more than these.
constexpr unsigned kViews = kMaxN + 4;
// The one-shot fixture keeps its original allocation. A streaming slot
// must fit the largest normalized AU including all parameter sets.
constexpr uint32_t kStreamInputBytes = 8u << 20;
constexpr uint32_t kInputBytes = 7077888, kRawBytes = 147456, kDpbBytes = 155648, kUvOffset = 98304;
// A layout wider than 4096 takes Linux's bitstream slot (iris_buffer.c iris_dec_bitstream_buffer_size, above 4K): the instance MBPF
// cap x 256 x 3/2 / 4 = 139264 x 96. Keep the larger VP9 allocation.
constexpr uint32_t kWideLayoutWidth = 4096, kInputBytesWide = 139264u * 256 * 3 / 2 / 4;
static_assert(kInputBytesWide == 13369344 && kInputBytesWide % 4096 == 0 && kInputBytesWide > kInputBytes, "the above-4K bitstream slot");
constexpr uint32_t kInputBytesVp9 = Vp9Geometry::InputBytes, kPersistBytesVp9 = Vp9Geometry::PersistBytes;
constexpr uint32_t kPersistBytesAv1 = Av1Geometry::PersistBytes;   // AV1 needs no VP9 doubling
constexpr uint32_t comvBytes(unsigned n) { return 43008 * n + 512; }
enum BufferType : uint32_t { Bitstream = 1, Raw = 2, Partial = 5, Dpb = 6, Bin = 7, Line = 8, Comv = 10, NonComv = 11, Persist = 12 };
constexpr uint32_t scratchType[5] = {Bin, Comv, NonComv, Line, Partial};
constexpr uint32_t scratchBytes(unsigned i, unsigned n)
{
  return i == 0 ? 5652480 : i == 1 ? comvBytes(n) : i == 2 ? 557056 : i == 3 ? 685824 : i == 4 ? 196608 : 0;
}
struct Buffer {
  uint32_t type = 0, index = 0, off = 0, capacity = 0, size = 0, port = 0;
  bool queued = false, pendingRelease = false, readonly = false, released = false;
  bool surfaceOnly = false;    // invalid leaves until a destination is wired under this RAW slot
  uint32_t base = kArenaBase;   // the IOVA of the start of the buffer's run
  uint32_t runOff = 0;          // the layout offset where that run starts (0, or Layout::split for the pixel run)
  uint32_t iova() const { return base + (off - runOff); }
  // Encoder reconstruction (SCRATCH_2) is registered on the bitstream
  // port, but the codec accesses its DPB through the pixel stream.
  bool pixelData() const { return port == 2 || type == Dpb; }
};
struct Layout {
  Buffer buf[kSlots] = {};
  unsigned used = 0;
  uint32_t bytes = 0;
  uint32_t base = kArenaBase;
  // E6: 0 = one run [0, arenaBytes()) at base. Else the layout offset (a 2 MiB block) where the second run starts: run 0 holds the
  // non-pixel buffers [0, split) at base, run 1 the DPB/RAW pairs [split, arenaBytes()) at base2. Page i of the backing is the
  // same page in both views; only the IOVA of a run's first page differs.
  uint32_t split = 0, base2 = 0;
  uint32_t surfaceStart = 0;
  bool pixelBank = false;
  unsigned decoderInputs = stream::DefaultInputs;
  unsigned minDpb = 0, dpbCount = 0, rawCount = 0;
  unsigned rawSlots = 0;   // direct output: the requested RAW slot pool (Selection::rawSlots); 0 keeps the copy layout's 4
  bool general = false;
  bool hevc = false;
  bool vp9 = false;
  bool av1 = false;
  // AVC above 1920x1088 (AVC-4K.md): fixed at init from the stream's coded size, so a PSC that adopts a smaller coded
  // geometry never changes the aperture or the picture cap of a layout that is already mapped.
  bool avcWide = false;
  AvcGeometry geometry;
  HevcGeometry hevcGeometry;
  Vp9Geometry vp9Geometry;
  Av1Geometry av1Geometry;
  // Back the full capacity layout, including both scratch generations,
  // separate DPB and RAW pools and guards, rounded to one L3 table's coverage.
  uint32_t arenaBytes() const {
    if (pixelBank) return (bytes + kArenaGranule - 1) & ~(kArenaGranule - 1);
    return split ? uint32_t((uint64_t(bytes) + kArenaGranule - 1) & ~(uint64_t(kArenaGranule) - 1)) : roundedArenaBytes(bytes);
  }
  uint32_t backedBytes() const { return surfaceStart ? surfaceStart : arenaBytes(); }
  unsigned runs() const { return split ? 2 : 1; }
  unsigned runOf(uint32_t off) const { return split && off >= split ? 1 : 0; }
  uint32_t runBase(unsigned r) const { return r ? base2 : base; }
  uint32_t runBytes(unsigned r) const { return split ? (r ? arenaBytes() - split : split) : arenaBytes(); }
  // The IOVA of a layout offset: its run's base plus the offset inside the run.
  uint32_t iovaAt(uint32_t off) const { return runOf(off) ? base2 + (off - split) : base + off; }
  bool place(uint32_t start) {
    if (split || !arenaRange(start, arenaBytes())) return false;
    base = start;
    for (unsigned i = 0; i < used; ++i) buf[i].base = start;
    return true;
  }
  // Two runs: the first at b1 (inside one range), the second at b2 (inside one range, not overlapping the first).
  bool placeRuns(uint32_t b1, uint32_t b2) {
    const uint32_t total = arenaBytes();
    if (!split || !total || split >= total) return false;
    const uint32_t n1 = split, n2 = total - split;
    if (!arenaRange(b1, n1)) return false;
    if (pixelBank ? !pixelRange(b2, n2) :
        !arenaRange(b2, n2) || (uint64_t(b1) < uint64_t(b2) + n2 && uint64_t(b2) < uint64_t(b1) + n1)) return false;
    base = b1;
    base2 = b2;
    for (unsigned i = 0; i < used; ++i) {
      const bool second = buf[i].off >= split;
      buf[i].base = second ? b2 : b1;
      buf[i].runOff = second ? split : 0;
    }
    return true;
  }
  unsigned scratchCount() const { return vp9 ? Vp9Geometry::ScratchCount : av1 ? Av1Geometry::ScratchCount : hevc ? HevcGeometry::ScratchCount : general ? AvcGeometry::ScratchCount : 5; }
  unsigned maxN() const { return general ? dpbCount : kMaxN; }
  // The vp9 generations hold BIN and LINE only (no COMV/NON_COMV); the av1 ones hold BIN, COMV,
  // LINE and the AV1-only PARTIAL (no NON_COMV); the AVC/HEVC ones follow scratchType[].
  uint32_t scratchBufType(unsigned i) const {
    return vp9 ? (i == 0 ? Bin : Line) : av1 ? (i == 0 ? Bin : i == 1 ? Comv : i == 2 ? Line : Partial) : scratchType[i];
  }
  uint32_t scratchSize(unsigned i, unsigned n) const { return av1 ? av1Geometry.scratchBytes(i, n) : vp9 ? vp9Geometry.scratchBytes(i, n) : hevc ? hevcGeometry.scratchBytes(i, n) : general ? geometry.scratchBytes(i, n) : scratchBytes(i, n); }
  uint32_t rawBytes() const { return av1 ? av1Geometry.raw : vp9 ? vp9Geometry.raw : hevc ? hevcGeometry.raw : general ? geometry.raw : kRawBytes; }
  uint32_t dpbBytes() const { return av1 ? av1Geometry.dpb : vp9 ? vp9Geometry.dpb : hevc ? hevcGeometry.dpb : general ? geometry.dpb : kDpbBytes; }
  uint32_t uvOffset() const { return av1 ? av1Geometry.uvOffset : vp9 ? vp9Geometry.uvOffset : hevc ? hevcGeometry.uvOffset : general ? geometry.uvOffset : kUvOffset; }
  // The bitstream slot of this layout (E4): Linux's above-4K slot for a picture wider than 4096, else today's.
  bool wide() const { return picWidth() > kWideLayoutWidth || picHeight() > 2176; }
  uint32_t inputBytes() const
  {
    const uint32_t today = vp9 ? kInputBytesVp9 : general ? kStreamInputBytes : kInputBytes;
    return wide() && today < kInputBytesWide ? kInputBytesWide : today;
  }
  uint32_t persistBytes() const { return av1 ? kPersistBytesAv1 : vp9 ? kPersistBytesVp9 : hevc ? HevcGeometry::PersistBytes : 498176; }
  // The reserved coded geometry of the layout, for the output stride/scanline properties.
  uint32_t picWidth() const { return av1 ? av1Geometry.width : vp9 ? vp9Geometry.width : hevc ? hevcGeometry.width : general ? geometry.width : 320; }
  uint32_t picHeight() const { return av1 ? av1Geometry.height : vp9 ? vp9Geometry.height : hevc ? hevcGeometry.height : general ? geometry.height : 240; }
  uint32_t picStride() const { return av1 ? av1Geometry.stride : vp9 ? vp9Geometry.stride : hevc ? hevcGeometry.stride : general ? geometry.stride : 384; }
  uint32_t picScanlines() const { return av1 ? av1Geometry.scanlines : vp9 ? vp9Geometry.scanlines : hevc ? hevcGeometry.scanlines : general ? geometry.scanlines : 256; }
  bool add(uint32_t type, unsigned index, uint32_t capacity, uint32_t port)
  {
    const uint64_t off = (uint64_t(bytes) + 16383) & ~16383ull;
    const uint64_t end = off + ((uint64_t(capacity) + 16383) & ~16383ull) + 16384; // invalid guard, including XNU page boundary
    // Before bank selection, the first run must fit the primary bank. A split pixel run may use the independent aperture.
    if (!capacity || used >= kSlots || end > UINT32_MAX - (kArenaGranule - 1) ||
        end - split > (split ? kPixelIovaBytes : kArenaIovaBytes))
      return false;
    Buffer &b = buf[used++];
    b = Buffer{};
    b.type = type;
    b.index = index;
    b.off = uint32_t(off);
    b.capacity = capacity;
    b.size = capacity;
    b.port = port;
    b.base = base;
    b.runOff = split;
    bytes = uint32_t(end);
    return true;
  }
  bool init()
  {
    general = hevc = vp9 = av1 = avcWide = false;
    geometry = AvcGeometry{};
    hevcGeometry = HevcGeometry{};
    vp9Geometry = Vp9Geometry{};
    av1Geometry = Av1Geometry{};
    return populate();
  }
  bool init(uint32_t codedWidth, uint32_t codedHeight)
  {
    used = bytes = 0;
    general = hevc = vp9 = av1 = avcWide = false;
    hevcGeometry = HevcGeometry{};
    vp9Geometry = Vp9Geometry{};
    av1Geometry = Av1Geometry{};
    if (!geometry.configure(codedWidth, codedHeight)) return false;
    general = true;
    avcWide = AvcGeometry::wide(codedWidth, codedHeight);
    return populate();
  }
  bool initHevc(uint32_t codedWidth, uint32_t codedHeight, uint32_t depth)
  {
    used = bytes = 0;
    general = hevc = vp9 = av1 = avcWide = false;
    geometry = AvcGeometry{};
    vp9Geometry = Vp9Geometry{};
    av1Geometry = Av1Geometry{};
    if (!hevcGeometry.configure(codedWidth, codedHeight, depth)) return false;
    general = hevc = true;
    return populate();
  }
  bool initVp9(uint32_t codedWidth, uint32_t codedHeight, uint32_t depth)
  {
    used = bytes = 0;
    general = hevc = vp9 = av1 = avcWide = false;
    geometry = AvcGeometry{};
    hevcGeometry = HevcGeometry{};
    av1Geometry = Av1Geometry{};
    if (!vp9Geometry.configure(codedWidth, codedHeight, depth)) return false;
    general = vp9 = true;
    return populate();
  }
  bool initAv1(uint32_t codedWidth, uint32_t codedHeight, uint32_t depth)
  {
    used = bytes = 0;
    general = hevc = vp9 = av1 = avcWide = false;
    geometry = AvcGeometry{};
    hevcGeometry = HevcGeometry{};
    vp9Geometry = Vp9Geometry{};
    if (!av1Geometry.configure(codedWidth, codedHeight, depth)) return false;
    general = av1 = true;
    return populate();
  }
  // One run when it fits a range (every 4K layout, and an 8K one that fits). A layout wider than 4096 that does not is placed as
  // two runs (E6): populate falls back to it, and splitRuns() asks for it when a one-run layout found no hole to place in.
  bool populate() {
    if (!general) {
      dpbCount = rawCount = kMaxN;
      return populateRuns(false);
    }
    // Determine target DPB/RAW capacities matching Linux iris_vpu_buffer.c:
    // - AV1: fixed 11 DPB (iris_vpu_dpb_count:2585-2586), 4 linear RAW (output_min_count:2379-2382)
    // - VP9: up to 16 DPB floored at 11 (venus/hfi_plat_bufs_v6.c:1166-1167), 4 linear RAW
    // - AVC/HEVC: when SPS maxDpb is known (minDpb > 0), target minDpb + 4
    //   (clamped [8, 20]) to cover Iris VPU 3.5 4-pipe headroom (observed on
    //   OPD2413: refs=16 -> firmware N=18, maxDpb=5 -> N=7) while avoiding
    //   excess reservation on 4K/8K. Use Piano's own arena limits.
    //   Keep 16 when minDpb is unspecified (0).
    unsigned wantDpb = 16u, floorDpb = 4u, wantRaw = 4u, floorRaw = 4u;
    if (av1) {
      wantDpb = 11u;
      floorDpb = 11u;
      floorRaw = 2u;
    } else if (vp9) {
      wantDpb = 16u;
      floorDpb = 11u;
      floorRaw = 2u;
    } else if (minDpb) {
      const unsigned capped = minDpb > 16u ? 16u : minDpb;
      const unsigned target = capped + 4u;
      floorDpb = capped < 4u ? 4u : capped;
      wantDpb = target < 8u ? 8u : (target > 20u ? 20u : target);
    } else {
      wantDpb = 16u;
      floorDpb = 4u;
    }
    if (rawSlots > 1) {   // direct output: the requested pool, slot 0 the arena's
      wantRaw = rawSlots;
      floorRaw = 2u;
    }

    for (unsigned d = wantDpb; d >= floorDpb; --d) {
      unsigned topRaw = wantRaw;
      if (rawSlots > 1) {
        const uint64_t mbpf = uint64_t((picWidth() + 15) / 16) * ((picHeight() + 15) / 16);
        unsigned concurrent = mbpf ? unsigned((2ull * caps::kMaxMbpf) / mbpf) : 1u;
        if (!concurrent) concurrent = 1u;
        if (concurrent > kDirectConcurrent) concurrent = kDirectConcurrent;
        const uint64_t runLimit = (uint64_t(kPixelIovaBytes) / concurrent / kArenaGranule) * kArenaGranule;
        const uint64_t fixed = uint64_t(decoderInputs) + 1u + 2u * scratchCount() + d;
        const unsigned room = kSlots > fixed ? unsigned(kSlots - fixed) : 0u;
        if (topRaw > stream::Raws) topRaw = stream::Raws;
        if (topRaw > room) topRaw = room;
        while (topRaw > floorRaw &&
               directPixelRunBytes(d, dpbBytes(), topRaw, rawBytes()) > runLimit) --topRaw;
        if (topRaw < floorRaw) topRaw = floorRaw;
      }
      for (unsigned r = topRaw; r >= floorRaw; --r) {
        dpbCount = d;
        rawCount = r;
        if (populateRuns(false) || (wide() && populateRuns(true))) return true;
      }
    }
    used = bytes = 0;
    general = false;
    return false;
  }
  bool splitRuns() { return wide() && populateRuns(true); }
  bool populateRuns(bool two)
  {
    used = bytes = 0;
    base = kArenaBase;
    split = base2 = 0;
    surfaceStart = 0;
    pixelBank = false;
    const uint32_t input = inputBytes();
    if (!decoderInputs || decoderInputs > stream::Inputs) return false;
    for (unsigned i = 0; i < decoderInputs; ++i)
      if (!add(Bitstream, i, input, 1)) return false;
    if (!add(Persist, 0, persistBytes(), 0)) return false;
    for (unsigned set = 0; set < 2; ++set)
      for (unsigned i = 0; i < scratchCount(); ++i) {
        const uint32_t type = scratchBufType(i);
        const uint32_t capacity = av1 && type == Partial ? av1Geometry.partialCapacity : scratchSize(i, maxN());
        if (!add(type, set, capacity, 1))
          return false;
      }
    if (two) {   // the split: the 2 MiB block after the last non-pixel buffer (and its guard); the first DPB starts the second run
      split = uint32_t((uint64_t(bytes) + kArenaGranule - 1) & ~(uint64_t(kArenaGranule) - 1));
      bytes = split;
    }
    for (unsigned i = 0; i < maxN() || i < rawCount; ++i)
      if ((i < maxN() && !add(Dpb, i, dpbBytes(), 2)) || (i < rawCount && !add(Raw, i, rawBytes(), 2)))
        return false;
    return used == decoderInputs + 1 + 2 * scratchCount() + maxN() + rawCount;
  }
  // Group RAW, VPSS and reconstruction by DMA stream, preserving their HFI ports.
  // Keep surface-only RAW slots at the end so the backing descriptor ends before them.
  bool splitBanks(bool directOutput)
  {
    if (!used || used > kSlots) return false;
    const auto rank = [directOutput](const Buffer &b) {
      return !b.pixelData() ? 0u : directOutput && b.type == Raw && b.index != 0 ? 2u : 1u;
    };
    for (unsigned i = 1; i < used; ++i) {
      const Buffer b = buf[i];
      unsigned j = i;
      for (; j && rank(buf[j - 1]) > rank(b); --j) buf[j] = buf[j - 1];
      buf[j] = b;
    }
    bytes = split = base2 = surfaceStart = 0;
    base = kArenaBase;
    pixelBank = true;
    for (unsigned i = 0; i < used; ++i) {
      auto &b = buf[i];
      if (rank(b) && !split) {
        split = roundedArenaBytes(bytes);
        if (!split) return false;
        bytes = split;
      }
      b.surfaceOnly = rank(b) == 2;
      if (b.surfaceOnly && !surfaceStart) surfaceStart = bytes;
      b.off = bytes;
      b.runOff = split;
      b.base = base;
      const uint64_t end = bytes + ((uint64_t(b.capacity) + 16383) & ~16383ull) + 16384;
      if (end - split > (split ? kPixelIovaBytes : kArenaIovaBytes) || end > UINT32_MAX - (kArenaGranule - 1))
        return false;
      bytes = uint32_t(end);
    }
    return split != 0;
  }
  Buffer *find(uint32_t type, uint32_t index)
  {
    for (unsigned i = 0; i < used; ++i)
      if (buf[i].type == type && buf[i].index == index)
        return &buf[i];
    return nullptr;
  }
  const Buffer *find(uint32_t type, uint32_t index) const
  {
    for (unsigned i = 0; i < used; ++i)
      if (buf[i].type == type && buf[i].index == index)
        return &buf[i];
    return nullptr;
  }
  bool mapped(unsigned page) const
  {
    if (page >= arenaBytes() / 4096) return false;
    const uint32_t off = page * 4096;
    for (unsigned i = 0; i < used; ++i)
      if (!buf[i].surfaceOnly && off >= buf[i].off && off - buf[i].off < ((uint64_t(buf[i].capacity) + 4095) & ~4095ull))
        return true;
    return false;
  }
};
// CPU hash reads active pixels only. Both kernel SHA256 and the independent host implementation use this traversal.
template <class Update> void activeRows(const volatile uint8_t *base, Update update)
{
  uint8_t row[320];
  for (unsigned plane = 0; plane < 2; ++plane)
    for (unsigned y = 0; y < (plane ? 120u : 240u); ++y) {
      const uint32_t off = (plane ? kUvOffset : 0) + 384 * y;
      for (unsigned x = 0; x < 320; ++x)
        row[x] = base[off + x];
      update(row, sizeof row);
    }
}
inline void hexDigest(const uint8_t digest[32], char text[65])
{
  const char hex[] = "0123456789abcdef";
  for (unsigned i = 0; i < 32; ++i) {
    text[2 * i] = hex[digest[i] >> 4];
    text[2 * i + 1] = hex[digest[i] & 15];
  }
  text[64] = 0;
}
inline bool sameText(const char *a, const char *b)
{
  for (unsigned i = 0; i < 65; ++i)
    if (a[i] != b[i])
      return false;
  return true;
}
} // namespace session
} // namespace pianovideo
