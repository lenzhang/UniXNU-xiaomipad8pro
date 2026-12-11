// SPDX-License-Identifier: BSD-2-Clause-Patent
// DMA layout. Up to kSlots commands run concurrently, each in its own command slot: a request list entry, a command descriptor and a
// data area (RootCommands.h keeps the geometry of each slot in a table).
// Region A (one contiguous, cached allocation) holds slots 0..kRegionSlots-1: slot 0 keeps the original layout (its descriptor at
// kUcdOffset, data at kDataOffset), the others follow. Offset 0 of region A holds the request list (UTRLBA) unless the list has a page
// of its own. The stream is not cache coherent and request list entries are 32 bytes, so two entries share a 64-byte line: with the
// list in region A, slot s uses entry 2s (the CPU's clean of one entry must not write a stale copy over the controller's completion of
// another). A list page mapped write-combined (not cached, as Linux's coherent DMA memory on this stream) lets slot s use entry s, so
// all 32 entries serve; region B then holds slots kRegionSlots..kSlots-1 with descriptors first and data after.
enum : uint32_t {
  kUcdOffset = 4096,
  kRspOffset = 512,
  kPrdtOffset = 1024,
  kMaxPrds = 1024,
  kPrdBytes = 16,
  kPrdMax = 256U << 10,
  kXferMax = 4U << 20,
  kUcdStride = kPrdtOffset + kMaxPrds * kPrdBytes,
  kDataOffset = (kUcdOffset + kUcdStride + 4095) & ~4095U,
  kDataMax = 131072,
  kSlots = 32,
  kRegionSlots = 16,
  kExtraUcdOffset = kDataOffset + kDataMax,
  kExtraDataOffset = (kExtraUcdOffset + (kRegionSlots - 1) * kUcdStride + 4095) & ~4095U,
  kDmaBytes = kExtraDataOffset + (kRegionSlots - 1) * kDataMax,
  kDmaBytesOneSlot = kDataOffset + kDataMax,
  kDmaBytesEightSlots = kExtraDataOffset + 7 * kDataMax,
  kRegionBDataOffset = kRegionSlots * kUcdStride,
  kRegionBBytes = kRegionBDataOffset + kRegionSlots * kDataMax,
};
// Region A offsets of slot s < kRegionSlots.
static constexpr uint32_t ufsSlotUcdOffset (unsigned slot) { return slot ? kExtraUcdOffset + (slot - 1) * kUcdStride : kUcdOffset; }
static constexpr uint32_t ufsSlotDataOffset (unsigned slot) { return slot ? kExtraDataOffset + (slot - 1) * kDataMax : kDataOffset; }
// The request list entry of slot s with the list in region A.
static constexpr uint32_t ufsSlotEntry (unsigned slot) { return 2 * slot; }
static constexpr uint32_t ufsSlotUtrdOffset (unsigned slot) { return 32 * ufsSlotEntry (slot); }
static constexpr bool ufsRangeFitsRead10 (uint64_t first, uint64_t blocks)
{
  return blocks && first <= UINT32_MAX && blocks - 1 <= UINT32_MAX - first;
}
// Legacy UTRD dword 7 uses 16-bit PRDTO in dwords and 16-bit PRDTL in entries.
static_assert (kPrdtOffset % 4 == 0 && kPrdtOffset / 4 <= UINT16_MAX && kMaxPrds <= UINT16_MAX);
static_assert (kMaxPrds >= kXferMax / 4096 && kUcdStride % 128 == 0 && kUcdOffset % 128 == 0);
static_assert (kRspOffset + 512 <= kPrdtOffset && kUcdOffset + kUcdStride <= kDataOffset);
static_assert (ufsSlotUcdOffset (kRegionSlots - 1) + kUcdStride <= kExtraDataOffset);
static_assert (ufsSlotUtrdOffset (kRegionSlots - 1) + 32 <= kUcdOffset);
static_assert (ufsSlotDataOffset (0) + kDataMax == kDmaBytesOneSlot);
static_assert (ufsSlotDataOffset (7) + kDataMax == kDmaBytesEightSlots);
static_assert (ufsSlotDataOffset (kRegionSlots - 1) + kDataMax == kDmaBytes);
