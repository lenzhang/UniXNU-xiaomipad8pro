// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi level 5, the 32-bit question (docs/drivers/wifi.md section 10.11): a translating context bank for the endpoint's
// stream (0x1401) whose window is a 32-bit address space mapping level 4's DMA window in 4 KiB pages, so that every address the
// chip is given fits 32 bits. Levels 3 and 4 give the stream a *bypass* bank, where a bus address is a physical address — and
// the arena can come from any managed DRAM bank. The chip's own driver gives it 36-bit addresses for the firmware's
// regions and 32-bit ones for the data rings, which is why this exists before
// level 6 needs it, and why level 5 can measure it early (piano-wifi-iova=1).
//
// Reused by copying, with attribution (UPSTREAM has the sha256 of each; neither package is modified):
//   package/PianoDpu/DpuSmmu.h — the context bank register offsets and their fields, the VMSAv8-64 descriptor helpers (block,
//     table, leaf attributes for stage 1 and stage 2), the "non-cacheable walks, attribute 0 Normal non-cacheable" choice (our
//     window is reached write-combined, as level 4's is, so nothing keeps caches and the device coherent), the TLBIALL/TLBSYNC/
//     TLBSTATUS sequence with non-zero written values (Qualcomm's trapped SMMU MMIO) and bounded waits.
//   package/PianoUsbHost/SmmuIdentity.h — the plan/apply split for a stream that has no translating bank of its own: a free
//     stream-match group (or the stream's own exact entry, redirected in place), a free context bank found from one below the top,
//     the whole bank programmed before the one store that switches the stream to it.
// Ours: the 32-bit input space (T0SZ 32, the walk starts at level 1, 4 entries of 1 GiB), the table (L1 + L2 + one L3 page per
// 2 MiB), the window's 4 KiB leaves over a scattered, wired lease (memory policy W1; PianoCamera/CameraSmmuWindow.h is the same
// form), and the read-write leaf attributes the firmware's regions need.
//
// Portable: Read(offset from the SMMU base), Write(offset, value), Expired() bounds every wait; the owner cleans the table out of
// the caches before the SMMU may walk it. Host tests: tests/qmi_host.cpp (the plan's choices, the table's descriptors, the walk of
// every window address, the apply order and its read-backs).
#pragma once
#include <stdint.h>
#include "../include/PianoSmmuLeaf.h"
#include "../include/PianoRam.h"   // the PA domain: the probed top as a PaGate (IMPL-WP3)
#include "WifiHw.h"

namespace pianowifi {

struct DmaPhysicalRun {
  uint64_t base = 0;
  uint64_t bytes = 0;

  bool covers(uint64_t length, uint64_t limit) const
  {
    return length && base && bytes == length && base < limit && length <= limit - base;
  }
};

// XNU can divide a single contiguous allocation into multiple UPLs. Check
// physical adjacency across each boundary, stopping at the requested length.
template <class Segment>
inline DmaPhysicalRun dmaPhysicalRun(uint64_t length, Segment segment)
{
  DmaPhysicalRun run;
  while (run.bytes < length) {
    uint64_t available = 0;
    const uint64_t pa = segment(run.bytes, available);
    if (!pa || !available || (run.bytes && (run.bytes > UINT64_MAX - run.base || pa != run.base + run.bytes))) break;
    if (!run.bytes) run.base = pa;
    const uint64_t remaining = length - run.bytes;
    run.bytes += available < remaining ? available : remaining;
  }
  return run;
}

namespace iova {

// ---- the apps SMMU's registers (ARM IHI 0062: global space, then a page per context bank) ----
constexpr uint32_t kIdr0 = 0x020, kIdr1 = 0x024, kIdr2 = 0x028;
constexpr uint32_t kIdr0S1ts = 1u << 30, kIdr2Ptfs4k = 1u << 12;
constexpr uint32_t kTlbiAllNsNh = 0x68, kTlbGSync = 0x70, kTlbGStatus = 0x74;
constexpr uint32_t smrOffset(unsigned n) { return 0x800 + 4 * n; }
constexpr uint32_t s2crOffset(unsigned n) { return 0xc00 + 4 * n; }
constexpr uint32_t cbarOffset(unsigned n) { return 0x1000 + 4 * n; }
constexpr uint32_t cba2rOffset(unsigned n) { return 0x1800 + 4 * n; }
constexpr uint32_t kCbSctlr = 0x000, kCbTcr2 = 0x010, kCbTtbr0Lo = 0x020, kCbTtbr0Hi = 0x024, kCbTtbr1Lo = 0x028, kCbTcr = 0x030,
                   kCbContextIdr = 0x034, kCbMair0 = 0x038, kCbMair1 = 0x03c, kCbFsr = 0x058, kCbTlbiAll = 0x618,
                   kCbTlbSync = 0x7f0, kCbTlbStatus = 0x7f4;
// SCTLR: M translation on, TRE, AFE, CFRE (a fault aborts the transaction rather than stalling it), ASIDPNE. piano's SMMU keeps
// ASIDPNE at 0 (wifi-l5ib, 2026-11-12: wrote 0x1027, read 0x27): the ASID namespace is then shared between banks, so the window's
// ASID is its own bank number (as Linux's arm-smmu gives each stage-1 bank), and only the other four bits must read back.
constexpr uint32_t kSctlrM = 1u << 0;
constexpr uint32_t kSctlrAsidpne = 1u << 12;
constexpr uint32_t kSctlrWindow = 1u << 0 | 1u << 1 | 1u << 2 | 1u << 5 | kSctlrAsidpne;
constexpr uint32_t kSctlrRequired = kSctlrWindow & ~kSctlrAsidpne;
constexpr uint32_t kCbarStage1 = 1u << 16 | 0xfu << 12 | 3u << 8;   // stage 1 with stage 2 bypass; MemAttr, BPSHCFG
constexpr uint32_t kFsrFaults = 0xc00001feu;
// TCR (VA64): T0SZ 5:0, IRGN0 9:8, ORGN0 11:10, SH0 13:12, TG0 15:14 (0 = 4 KiB), EPD1 23. Non-cacheable non-shareable walks.
constexpr uint32_t kT0sz = 32;
constexpr uint32_t kTcrWindow = kT0sz | 1u << 23;
constexpr uint32_t tcr2Window(unsigned pasize) { return uint32_t(pasize) | 7u << 15; }   // output size, sign extension from the bus
constexpr uint32_t kMair0Nc = 0x44;   // attribute 0: Normal, inner and outer non-cacheable
inline unsigned idr2Oas(uint32_t idr2) { return (idr2 >> 4) & 0xfu; }
constexpr unsigned kPaBits[6] = {32, 36, 40, 42, 44, 48};

// ---- the descriptors ----
constexpr uint64_t kOutMask = 0x0000fffffffff000ull;
constexpr uint64_t kDescTable = 3, kDescPage = 3;
// Stage 1, attribute index 0, read-write at any privilege level, never executable. Not-global (PianoSmmuLeaf.h): the camera's and
// Wi-Fi's windows start at the same input address. The read-only form (AP[2:1] = 3) maps the TX packet pages the device only reads.
constexpr uint64_t pageDesc(uint64_t pa) { return pianosmmu::stage1Page(pa, pianosmmu::kLeafReadWrite | pianosmmu::kLeafNoExecute); }
constexpr uint64_t readOnlyPageDesc(uint64_t pa) { return pianosmmu::stage1Page(pa, pianosmmu::kLeafReadOnly | pianosmmu::kLeafNoExecute); }
constexpr uint64_t tableDesc(uint64_t pa) { return (pa & kOutMask) | kDescTable; }

// ---- the table (the camera's form, PianoCamera/CameraSmmuWindow.h): one level-1 page (4 entries of 1 GiB for a 32-bit input
// space), one level-2 page (512 entries of 2 MiB), then one level-3 page (512 leaves of 4 KiB) for each 2 MiB of the window. The
// whole table is one contiguous run, so the level-2 and level-3 pages sit at tablePa + page * 4096; the window itself is backed by
// any pages the allocator gives (a scattered, wired lease), each one a leaf. ----
constexpr uint32_t kPageBytes = 4096, kTableEntries = 512, kL1Entries = 4;
constexpr uint32_t kWindowEnd = kTableEntries * kIovaBlockBytes;   // the first gigabyte: one level-2 page covers it
constexpr uint64_t kDescriptorPaLimit = 1ull << 48;
constexpr uint64_t tableBytes(uint32_t bytes)
{
  return uint64_t(2 + (uint64_t(bytes) + kIovaBlockBytes - 1) / kIovaBlockBytes) * kPageBytes;
}

constexpr bool fitsPhysical(uint64_t pa, uint64_t bytes, uint64_t limit) { return pa && pa < limit && bytes <= limit - pa; }

struct Window {
  const uint64_t *tables = nullptr;
  uint64_t tablePa = 0;
  uint32_t base = 0, bytes = 0;
};

// A TCL buffer descriptor consumes one linear byte range. Join segments that
// are adjacent inside a page or switch physical page at an IOVA page boundary.
struct PacketRun {
  uint64_t page[2] = {};
  uint32_t offset = 0, bytes = 0;

  bool append(uint64_t pa, uint32_t length, uint64_t limit)
  {
    const uint32_t inPage = uint32_t(pa) & (kPageBytes - 1);
    if (!bytes) offset = inPage;
    const uint32_t at = offset + bytes;
    const uint32_t slot = at / kPageBytes;
    const uint64_t base = pa - inPage;
    if (!length || slot >= 2 || inPage != at % kPageBytes || length > kPageBytes - inPage ||
        !fitsPhysical(base, kPageBytes, limit) || (page[slot] && page[slot] != base))
      return false;
    page[slot] = base;
    bytes += length;
    return true;
  }

  bool physicallyContiguous() const { return !page[1] || page[1] == page[0] + kPageBytes; }
};

// What the table translates an address of the window to (0 when it is not mapped): the self-check before the chip is given any
// address of it, walked from the level-1 page to the leaf exactly as the bank walks it.
inline uint64_t translate(const Window &w, uint64_t iova)
{
  if (!w.tables || iova >= kWindowEnd || w.tables[0] != tableDesc(w.tablePa + kPageBytes)) return 0;
  const uint32_t slot = uint32_t(iova / kIovaBlockBytes);
  const uint32_t first = w.base / kIovaBlockBytes;
  if (slot < first || uint64_t(slot - first) * kIovaBlockBytes >= w.bytes) return 0;
  const uint32_t page = 2 + slot - first;
  if (w.tables[kTableEntries + slot] != tableDesc(w.tablePa + uint64_t(page) * kPageBytes)) return 0;
  const uint64_t leaf = w.tables[page * kTableEntries + ((iova >> 12) & (kTableEntries - 1))];
  return (leaf & 3) == kDescPage ? (leaf & kOutMask) | (iova & (kPageBytes - 1)) : 0;
}

// The window's leaves over the arena's pages: pageAt(offset) is the physical page behind each 4 KiB offset of the arena, or zero
// when it is unusable. False when the table, the window or any page does not fit the rule: the window inside the first gigabyte
// of the input space, 2 MiB aligned, a whole number of pages, and the table and every page inside the bank's output size.
template <class PageAt>
inline bool buildWindow(Window &w, uint64_t *tables, uint64_t tablePa, uint32_t bytes, uint32_t base, uint64_t outputLimit,
                        PageAt pageAt, uint32_t extraBytes = 0)
{
  w = {};
  if (outputLimit > kDescriptorPaLimit || !tables || !pianoram::pageAligned(tablePa) || (base & (kIovaBlockBytes - 1)) ||
      base >= kWindowEnd || !bytes || bytes > kWindowEnd - base || extraBytes > kWindowEnd - base - bytes ||
      !pianoram::pageAligned(bytes) || !pianoram::pageAligned(extraBytes) ||
      !fitsPhysical(tablePa, tableBytes(bytes + extraBytes), outputLimit))
    return false;
  const uint32_t total = bytes + extraBytes;
  const uint64_t words = tableBytes(total) / sizeof(*tables);
  for (uint64_t i = 0; i < words; ++i) tables[i] = 0;
  const uint32_t first = base / kIovaBlockBytes;
  uint64_t *const leaves = tables + 2 * kTableEntries;
  for (uint32_t off = 0; off < bytes; off += kPageBytes) {
    const uint64_t pa = pageAt(off);
    if (!pianoram::pageAligned(pa) || !fitsPhysical(pa, kPageBytes, outputLimit)) return false;
    leaves[off / kPageBytes] = pageDesc(pa);
  }
  for (uint32_t i = 0; uint64_t(i) * kIovaBlockBytes < total; ++i)
    tables[kTableEntries + first + i] = tableDesc(tablePa + uint64_t(2 + i) * kPageBytes);
  tables[0] = tableDesc(tablePa + kPageBytes);
  const Window candidate{tables, tablePa, base, total};
  // Walk the table before publishing it. Only the arena is leased, and
  // packet slots start unmapped until the driver installs their pages.
  for (uint32_t off = 0; off < bytes; off += kPageBytes) {
    const uint64_t want = pageAt(off);
    if (!want || translate(candidate, uint64_t(base) + off) != want) return false;
  }
  for (uint32_t off = bytes; off < total; off += kPageBytes)
    if (translate(candidate, uint64_t(base) + off)) return false;
  w = candidate;
  return true;
}

// The chip's address for an offset in the window (0 when it is outside what was mapped).
inline uint64_t busOf(const Window &w, uint64_t offset)
{
  return offset < w.bytes ? uint64_t(w.base) + offset : 0;
}

// ---- the plan: a stream-match group and a context bank for the stream ----
struct Plan {
  unsigned groups = 0, banks = 0, pages = 0, slot = ~0u, bank = ~0u, pasize = 0;
  bool reuse = false;          // the stream's own exact entry is redirected in place (level 3 may have left a bypass one)
  uint32_t smr = 0, s2cr = 0, idr0 = 0, idr2 = 0, cb = 0;
  const char *error = nullptr;
};

// dramTop: the probed DRAM top (gDramBase + gDramSize, PianoRam.h): the output size must reach every page a driver may hand
// the bank, never a window constant.
template <class Read>
inline Plan plan(uint16_t stream, uint64_t windowBytes, uint64_t dramTop, Read rd)
{
  Plan p;
  p.idr0 = rd(kIdr0);
  p.idr2 = rd(kIdr2);
  const uint32_t idr1 = rd(kIdr1);
  if (!(p.idr0 & kIdr0S1ts) || !(p.idr2 & kIdr2Ptfs4k)) {
    p.error = "no stage 1 translation with 4 KiB pages";
    return p;
  }
  p.groups = p.idr0 & 0xffu;
  if (p.groups > 128) p.groups = 128;   // groups above 128 do not behave architecturally on this SMMU
  p.banks = idr1 & 0xffu;
  p.pages = 1u << (((idr1 >> 28) & 7u) + 1);
  if ((idr1 >> 31) || !p.groups || p.banks < 2 || p.banks > 128 || p.pages > 128 ||
      uint64_t(p.pages + p.banks) * 4096 > windowBytes) {
    p.error = "unsupported SMMU geometry";
    return p;
  }
  const unsigned oas = idr2Oas(p.idr2);
  p.pasize = oas > 5 ? 5 : oas;
  if (const char *why = pianoram::gateWhy(pianoram::PaGate{dramTop}, kPaBits[p.pasize])) {
    p.error = why;
    return p;
  }
  uint64_t used[2] = {0, 0};
  unsigned freeSlot = ~0u, matches = 0;
  for (unsigned i = 0; i < p.groups; ++i) {
    const uint32_t smr = rd(smrOffset(i));
    if (!(smr & 0x80000000u)) {
      if (freeSlot == ~0u) freeSlot = i;
      continue;
    }
    const uint32_t s2cr = rd(s2crOffset(i)), mask = (smr >> 16) & 0x7fffu;
    if (((smr ^ stream) & 0x7fffu & ~mask) == 0) {
      ++matches;
      p.slot = i;
      p.smr = smr;
      p.s2cr = s2cr;
      continue;
    }
    if (((s2cr >> 16) & 3u) == 0) used[(s2cr & 127u) / 64] |= 1ull << ((s2cr & 127u) % 64);
  }
  if (matches > 1) {
    p.error = "the stream matches several stream-match groups";
    return p;
  }
  if (matches == 1) {
    if ((p.smr >> 16) & 0x7fffu) {
      p.error = "the stream sits in a masked stream-match group";
      return p;
    }
    p.reuse = true;
  } else if (freeSlot == ~0u) {
    p.error = "no free stream-match group";
    return p;
  } else {
    p.slot = freeSlot;
  }
  // Prefer the endpoint's own disabled bank (the bypass setup or the previous window).
  const unsigned own = p.reuse && ((p.s2cr >> 16) & 3u) == 0 ? (p.s2cr & 255u) : ~0u;
  if (own < p.banks && !((used[own / 64] >> (own % 64)) & 1u)) {
    p.cb = (p.pages + own) * 4096;
    if (!(rd(p.cb + kCbSctlr) & kSctlrM)) {
      p.bank = own;
      return p;
    }
  }
  for (unsigned b = p.banks - 1; b-- > 0;) {
    if ((used[b / 64] >> (b % 64)) & 1u || (rd((p.pages + b) * 4096 + kCbSctlr) & kSctlrM)) continue;
    p.bank = b;
    p.cb = (p.pages + b) * 4096;
    return p;
  }
  p.error = "no free context bank";
  return p;
}

// The bank programmed completely, then the one store that points the stream at it (and, for a new group, the match that makes the
// entry live). On failure the caller must still detach before returning the backing.
template <class Read, class Write, class Expired>
inline const char *apply(const Plan &p, uint16_t stream, uint64_t tablePa, Read rd, Write wr, Expired expired)
{
  if (p.error) return p.error;
  if (!tablePa || (tablePa & 0xfffu)) return "the table is not page aligned";
  if (p.pasize >= sizeof kPaBits / sizeof kPaBits[0] || !pianoram::PaGate::fits(tablePa, kPageBytes, kPaBits[p.pasize]))
    return "the table lies outside the SMMU's output size";
  const uint32_t cb = p.cb;
  wr(cb + kCbSctlr, 0);                      // translation off while the bank is programmed
  wr(cba2rOffset(p.bank), 1);                // 64-bit descriptors
  wr(cbarOffset(p.bank), kCbarStage1);
  wr(cb + kCbTcr2, tcr2Window(p.pasize));
  wr(cb + kCbTcr, kTcrWindow);
  wr(cb + kCbTtbr0Lo, uint32_t(tablePa));
  wr(cb + kCbTtbr0Hi, pianosmmu::ttbrHigh(tablePa, p.bank));
  wr(cb + kCbTtbr1Lo, 0);
  wr(cb + kCbTtbr1Lo + 4, 0);
  wr(cb + kCbContextIdr, 0);
  wr(cb + kCbMair0, kMair0Nc);
  wr(cb + kCbMair1, 0);
  wr(cb + kCbTlbiAll, 0xffffffffu);
  wr(cb + kCbTlbSync, 0xffffffffu);
  while (rd(cb + kCbTlbStatus) & 1u)
    if (expired()) return "context TLB sync timeout";
  const uint32_t fsr = rd(cb + kCbFsr);
  if (fsr & kFsrFaults) wr(cb + kCbFsr, fsr & kFsrFaults);   // stale faults cleared (write one to clear)
  wr(cb + kCbSctlr, kSctlrWindow);
  if ((rd(cb + kCbSctlr) & kSctlrRequired) != kSctlrRequired || rd(cba2rOffset(p.bank)) != 1 ||
      rd(cbarOffset(p.bank)) != kCbarStage1 || rd(cb + kCbTtbr0Lo) != uint32_t(tablePa) ||
      rd(cb + kCbTtbr0Hi) != pianosmmu::ttbrHigh(tablePa, p.bank) || rd(cb + kCbTcr) != kTcrWindow)
    return "context bank readback";
  wr(s2crOffset(p.slot), p.bank);            // translate through the bank
  if ((rd(s2crOffset(p.slot)) & 0x300ffu) != p.bank) return "stream context readback";
  if (!p.reuse) wr(smrOffset(p.slot), 0x80000000u | stream);
  if (rd(smrOffset(p.slot)) != (0x80000000u | stream)) return "stream match readback";
  wr(kTlbiAllNsNh, 0xffffffffu);
  wr(kTlbGSync, 0xffffffffu);
  while (rd(kTlbGStatus) & 1u)
    if (expired()) return "TLB sync timeout";
  return nullptr;
}

// Called after the endpoint is held in reset and before dropping the DMA memory or the NoC vote.
// Keep the endpoint's match and disabled bank claimed across restarts. The next attach can reuse that bank
// without competing with a camera open for a free one.
template <class Read, class Write, class Expired>
inline const char *detach(const Plan &p, uint16_t stream, Read rd, Write wr, Expired expired)
{
  if (p.error) return p.error;
  const uint32_t smr = rd(smrOffset(p.slot));
  if ((smr & 0x80000000u) && smr != (0x80000000u | stream)) return "stream match changed";
  const uint32_t s2cr = s2crOffset(p.slot), cb = p.cb;
  for (unsigned i = 0; i < p.groups; ++i) {
    if (i != p.slot && (rd(smrOffset(i)) & 0x80000000u) && (rd(s2crOffset(i)) & 0x300ffu) == p.bank)
      return "context bank now shared";
  }
  wr(cb + kCbSctlr, 0);
  if (rd(cb + kCbSctlr) & kSctlrM) return "context disable readback";
  wr(cb + kCbTtbr0Lo, 0);
  wr(cb + kCbTtbr0Hi, 0);
  if (rd(cb + kCbTtbr0Lo) || rd(cb + kCbTtbr0Hi)) return "TTBR0 clear readback";
  wr(cb + kCbTlbiAll, 0xffffffffu);
  wr(cb + kCbTlbSync, 0xffffffffu);
  while (rd(cb + kCbTlbStatus) & 1u)
    if (expired()) return "context TLB sync timeout";
  wr(kTlbiAllNsNh, 0xffffffffu);
  wr(kTlbGSync, 0xffffffffu);
  while (rd(kTlbGStatus) & 1u)
    if (expired()) return "global TLB sync timeout";
  wr(s2cr, p.bank);
  if ((rd(s2cr) & 0x300ffu) != p.bank) return "disabled stream context readback";
  if (!(smr & 0x80000000u)) wr(smrOffset(p.slot), 0x80000000u | stream);
  if (rd(smrOffset(p.slot)) != (0x80000000u | stream)) return "stream match readback";
  return nullptr;
}

// The bank's fault registers, for the log after a failure that may have been a translation fault.
struct Fault {
  uint32_t fsr = 0, farLo = 0, farHi = 0, fsynr0 = 0, gfsr = 0;
};
template <class Read>
inline Fault fault(const Plan &p, Read rd)
{
  Fault f;
  if (p.error) return f;
  f.fsr = rd(p.cb + kCbFsr);
  f.farLo = rd(p.cb + 0x060);
  f.farHi = rd(p.cb + 0x064);
  f.fsynr0 = rd(p.cb + 0x068);
  f.gfsr = rd(0x048);
  return f;
}

}  // namespace iova
}  // namespace pianowifi
