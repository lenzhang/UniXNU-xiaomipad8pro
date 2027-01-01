// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoDpu's B1b (DpuSmmu.h, DpuFlip.h) against models:
//   - RAM: the table buffer as the CPU writes it and as DRAM holds it; only cleaned 64-byte lines reach DRAM, and the SMMU walks DRAM;
//   - the SMMU: global pages, the DPU's bank 2 (SCTLR/TTBR0/TCR/TCR2/MAIR/FSR/RESUME, TLBIALL/TLBSYNC/TLBSTATUS), a TLB that only
//     TLBIALL empties, the walk of the bank's registers (SEP other than 7 faults every IOVA with bit 31 set, as on SM8550), faults
//     into FSR/FAR/FSYNR0; and a record of every write (the stream's group, S2CR, CBAR, CBA2R must never be written);
//   - the DPU: pipes with shadow and latched registers, CTL_FLUSH pending until the next frame start, TOP INTR EN/STATUS/CLEAR (the
//     status latches with its enable off), MDSS HW_INTR_STATUS, the INTF1 frame counter, and each frame's fetch of every rect's first
//     and last pixel through the SMMU (a fault is an underrun);
//   - time: a simulated clock with a frame every 8333 us; the vsync interrupt (when live) runs the SPI handler at a frame start.
// The tests: the table layout and its descriptors (stage 1 and 2), the window mapping and its guard, the bank plan for every route
// and bank kind, the in-place enable and its undo (readback refusals, a stuck TLB sync, a fault during the watch), the take-over of
// a bank the boot loader translates, flip startup, the flip service (windows, LRU, TLB invalidation, refusals, the clean
// policy, the alpha bit, multirect), the safety reverts (missed latch, fault, underrun, the watch), the interrupt (service, misses),
// the rate-limited summary.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. dpu_flip_host.cpp -o /tmp/dpu_flip_host && /tmp/dpu_flip_host
#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <new>
#include <set>
#include <string>
#include <vector>
#include "DpuFlip.h"
#include "DpuSliceArgs.h"
#include "RamModel.h"   // the probed PA domain (IMPL-WP3): the model bound to DpuHw.h's hooks in main()
#include "../../NativeGopDisplay/GopDirectScanout.h"
#include "prepare_model.h"
#include "../../PianoA830/adreno830/A830Regs.h"   // how the GPU that writes the tiles is set up

using namespace pianodpu;
using namespace pianodpu::flip;
namespace sm = pianodpu::smmu;
// The old DpuHw.h window base's name, kept for the YUV tests' page arithmetic (the planes' and the cursor glyph's fixture
// addresses): the same value as before, testram's hole-free stretch of the window (WP3 deleted the constant; RamModel.h).
static constexpr uint64_t kXnuDramBase = testram::kWindowStretch;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// --------------------------------------------------------------------------------------------------------------- RAM
struct Ram {
  std::vector<uint64_t> cpu, dram;   // the table buffer
  uint64_t pa = 0x8c1000000ull;
  unsigned cleans = 0;
  void alloc(size_t words)
  {
    cpu.assign(words, 0x5a5a5a5a5a5a5a5aull);   // garbage until written
    dram.assign(words, 0xa5a5a5a5a5a5a5a5ull);
  }
  bool contains(uint64_t a) const { return a >= pa && a < pa + dram.size() * 8; }
  void clean(const void *p, size_t n)
  {
    ++cleans;
    const size_t off = size_t(static_cast<const uint8_t *>(p) - reinterpret_cast<const uint8_t *>(cpu.data()));
    const size_t first = off / 64 * 8, last = (off + n + 63) / 64 * 8;
    for (size_t i = first; i < last && i < cpu.size(); ++i) dram[i] = cpu[i];
  }
  uint64_t load64(uint64_t a) const { return contains(a) ? dram[(a - pa) / 8] : 0; }
  bool coherent() const { return cpu == dram; }
};

// The boot loader's own tables (for a bank with translation on): another memory, walked through Load64.
struct BootTables {
  std::map<uint64_t, uint64_t> mem;
  uint64_t load64(uint64_t a) const
  {
    auto it = mem.find(a);
    return it == mem.end() ? 0 : it->second;
  }
};

// -------------------------------------------------------------------------------------------------------------- the SMMU
struct SmmuModel {
  std::map<uint32_t, uint32_t> regs;
  std::vector<std::pair<uint32_t, uint32_t>> writes;
  std::map<uint64_t, uint64_t> tlb;   // 4 KiB IOVA page -> PA page
  Ram *ram = nullptr;
  BootTables *boot = nullptr;
  unsigned pages = 128, bank = 2;
  unsigned syncBusy = 2, syncLeft = 0;
  unsigned syncsLost = 0;             // this many syncs from now on are never acknowledged, the ones after them are
  bool syncLost = false;
  bool syncStuck = false, ignoreTtbr = false, ignoreSctlrM = false, walkFromLevel0 = false;
  bool ignoreTcr2 = false;
  uint32_t tbiKeep = 0;              // ORed into every TCR2 write: the pads' bank keeps its TBI bits (TCR2 0x60 as found)
  bool ignoreHupcf = false;           // SCTLR.HUPCF reads back 0
  unsigned faultAfter = 0;            // > 0: the n-th translation from now on faults
  uint32_t badWindow = 0;             // every translation in this 32 MiB window faults (0: none)
  unsigned translations = 0;
  uint32_t cb() const { return (pages + bank) * 4096; }
  explicit SmmuModel(uint32_t sctlr = 0xe0)
  {
    regs[0x20] = 0x6000007f;               // S1TS, S2TS, 127 groups
    regs[0x24] = 0x60000053;               // 128 pages, 83 banks
    regs[0x28] = 0x00001055;               // PTFS 4 KiB, OAS 48, IAS 48
    regs[0x800 + 4 * 1] = 0x80000060;      // UFS
    regs[0xc00 + 4 * 1] = 0x00000052;
    regs[0x800 + 4 * 5] = 0x80020800;      // 0x800 mask 2
    regs[0xc00 + 4 * 5] = 0x00000002;      // translate, bank 2
    regs[0x1000 + 4 * 2] = 0x0001f000;     // stage 1, stage 2 bypass
    regs[0x1800 + 4 * 2] = 0x1;            // VA64
    regs[cb()] = sctlr;
    regs[cb() + sm::kTcr] = 0x80000000;    // whatever the boot loader left
    regs[cb() + sm::kTcr2] = 0x00000000;
    regs[cb() + sm::kTtbr0Lo] = 0x12345000;
    regs[cb() + sm::kTtbr0Hi] = 0x00030000;   // ASID 3: another bank's
    regs[cb() + sm::kMair0] = 0x0000ff44;
  }
  uint32_t rd(uint32_t off)
  {
    if (off == cb() + sm::kTlbStatus) {
      if (syncStuck || syncLost) return 1;
      if (syncLeft) {
        --syncLeft;
        return 1;
      }
      return 0;
    }
    auto it = regs.find(off);
    return it == regs.end() ? 0 : it->second;
  }
  void wr(uint32_t off, uint32_t v)
  {
    writes.push_back({off, v});
    if (off == cb() + sm::kFsr) {
      regs[off] &= ~v;
      return;
    }
    if (off == cb() + sm::kTlbiAll) {
      tlb.clear();
      return;
    }
    if (off == cb() + sm::kTlbSync) {
      syncLeft = syncBusy;
      syncLost = syncsLost != 0;
      syncsLost -= syncLost;
      return;
    }
    if (off == cb() + sm::kResume) {
      regs[cb() + sm::kFsr] &= ~sm::kFsrSs;
      return;
    }
    if (ignoreTtbr && (off == cb() + sm::kTtbr0Lo || off == cb() + sm::kTtbr0Hi)) return;
    if (ignoreTcr2 && off == cb() + sm::kTcr2) return;
    if (ignoreSctlrM && off == cb() + sm::kSctlr) v &= ~1u;
    if (off == cb() + sm::kTcr2) v |= tbiKeep;
    if (ignoreHupcf && off == cb() + sm::kSctlr) v &= ~sm::kSctlrHupcf;
    regs[off] = v;
  }
  bool onlyBankWrites() const
  {
    for (auto &w : writes)
      if (w.first < cb() || w.first >= cb() + 4096) return false;
    return true;
  }
  void fault(uint32_t iova, unsigned level, uint32_t bit)
  {
    uint32_t &fsr = regs[cb() + sm::kFsr];
    if (fsr & sm::kFsrFaults) {   // the first fault's syndrome stays; MULTI says there were more
      fsr |= 1u << 31;
      return;
    }
    fsr = bit | 2u << 9;   // the format field: a VA64 bank's translation fault reads 0x402, and 0x400 is no fault
    regs[cb() + sm::kFarLo] = iova;
    regs[cb() + sm::kFarHi] = 0;
    regs[cb() + sm::kFsynr0] = level;
  }
  // A DPU read of one IOVA. False: a fault (recorded).
  bool translate(uint32_t iova, uint64_t *pa)
  {
    ++translations;
    if (!(rd(cb()) & 1u)) {
      *pa = iova;
      return true;
    }
    if ((rd(cb() + sm::kFsr) & sm::kFsrFaults) && !(rd(cb()) & sm::kSctlrHupcf)) return false;   // terminated until it is cleared
    if ((faultAfter && !--faultAfter) || (badWindow && iova - badWindow < sm::kSlotBytes)) {
      fault(iova, 3, 1u << 1);
      return false;
    }
    auto hit = tlb.find(iova >> 12);
    if (hit != tlb.end()) {
      *pa = hit->second << 12 | (iova & 0xfffu);
      return true;
    }
    const uint32_t tcr2 = rd(cb() + sm::kTcr2), cbar = rd(0x1000 + 4 * bank);
    if (((cbar >> 16) & 3u) == 1 && ((tcr2 >> 15) & 7u) != 7 && (iova & 0x80000000u)) {   // SEP below bit 31: out of TTBR0's range
      fault(iova, 0, 1u << 1);
      return false;
    }
    SmmuBank b{};
    b.tcr = rd(cb() + sm::kTcr);
    if (walkFromLevel0) b.tcr = (b.tcr & ~0x3fu) | 16;   // as if the walk started at level 0
    b.ttbr0lo = rd(cb() + sm::kTtbr0Lo);
    b.ttbr0hi = rd(cb() + sm::kTtbr0Hi);
    const Walk w = walk(b, iova, [&](uint64_t a) { return ram && ram->contains(a) ? ram->load64(a) : boot ? boot->load64(a) : 0; });
    if (!w.ok) {
      fault(iova, w.level, 1u << 1);
      return false;
    }
    if (!(w.desc[w.loads - 1] & sm::kAf)) {
      fault(iova, w.level, 1u << 2);
      return false;
    }
    tlb[iova >> 12] = w.pa >> 12;
    *pa = w.pa;
    return true;
  }
};

// --------------------------------------------------------------------------------------------------------------- the DPU
// MDSS top as it has to be to read what that GPU wrote (msm_mdss_6x_setup_ubwc's fields).
constexpr std::pair<uint32_t, uint32_t> kGpuTiles[] = {
  {0x144, A830_UBWC_SWIZZLE | 1u << 3 | A830_UBWC_HBB << 4 | (A830_MIN_ACCESS_LENGTH == 64 ? 1u << 8 : 0) | A830_UBWC_MACROTILE_MODE << 12},
  {0x150, A830_UBWC_MODE_TAG}, {0x154, A830_UBWC_VERSION >= 4},
};
struct DpuModel {
  std::map<uint64_t, uint32_t> regs, active;
  unsigned blackFrames = 0;   // compressed frames scanned with MDSS top set for other tiles: no error, the payload is black
  unsigned refusedStores = 0;
  std::vector<std::pair<uint64_t, uint32_t>> writes;
  uint32_t pendingFlush = 0, status = 0, en = 0, frameCount = 1000, rightFrameCount = 1000, mdssOther = 0;
  bool latchNever = false, rightStalled = false, rawLatch = true, underrunNext = false;
  // A display engine that stops taking flushes for a while: this many frame starts leave the pending flush (and the shadow
  // registers) alone, then latching resumes.
  unsigned stallFrames = 0;
  // A frame start between two words of a program: the pending flush latches right before this many'th register write from now
  // (what Recovery::held is for: the registers then hold a mix of the dropped program and the one written over it). -1: never.
  int latchAtWrite = -1;
  // The bonded pair's line counters as bondedDirect's phase test sees them: lineGap reports the slave
  // counter this many lines further than its pinned value (a slow read pair caught it mid-advance);
  // lineGapOnce inflates only the first read, so bondedDirect's re-read lands back in lockstep.
  uint32_t lineGap = 0;
  bool lineGapOnce = false;
  unsigned lineGapReads = 0;
  uint64_t ignoredWrite = 0;
  uint64_t ignoredWriteOnce = 0;   // the next write to this address is not taken (then 0 again): a word that does not read back
  unsigned flushWrites = 0;
  // A decode error the next latch of this pipe's compressed program raises (UBWC_ERROR_STATUS; BIT(31) written clears it).
  uint64_t ubwcErrorPipe = 0;
  uint32_t ubwcErrorBits = 0;
  bool ubwcClearReadsBack = false;   // the clear request itself reads back (BIT(31) set, no decode error bits)
  SmmuModel *smmu = nullptr;
  std::vector<uint64_t> lastFetch;          // the PAs of the last frame's fetches (first and last pixel of every rect)
  std::vector<uint32_t> fetchIova;
  static constexpr uint64_t kFlush = kMdp + kCtlBase + kCtlFlush;
  uint32_t rd(uint64_t pa)
  {
    if (pa == kFlush) return pendingFlush;
    if (pa == kMdp + kTopIntrStatus) return status;
    if (pa == kMdp + kTopIntrEn) return en;
    if (pa == kMdss + kMdssIntrStatus) return ((status & en) ? kMdssIntrMdp : 0) | mdssOther;
    if (pa == kMdp + kIntfBase + kIntfStride + kIntfFrameCount) return frameCount;
    if (pa == kMdp + kIntfBase + 2 * kIntfStride + kIntfFrameCount) return rightFrameCount;
    if (lineGap && pa == kMdp + kIntfBase + 2 * kIntfStride + kIntfLineCount &&
        (!lineGapOnce || ++lineGapReads <= 1)) {
      auto it = regs.find(pa);
      return (it == regs.end() ? 0u : it->second) + lineGap;   // a slow read, the slave advanced
    }
    auto it = regs.find(pa);
    return it == regs.end() ? 0 : it->second;
  }
  void wr(uint64_t pa, uint32_t v)
  {
    if (pa < kMdp && !ubwc::storable(pa)) {   // MDSS top, as KernelHw
      ++refusedStores;
      return;
    }
    writes.push_back({pa, v});
    if (pa != kFlush && pa != kMdp + kTopIntrClear && pa != kMdp + kTopIntrEn && latchAtWrite >= 0 && latchAtWrite-- == 0) {
      latchAtWrite = -1;
      latchPending(true);   // the frame start came before this word: what the registers hold now is on the panel
    }
    if (pa == ignoredWrite) return;
    if (pa == ignoredWriteOnce) {
      ignoredWriteOnce = 0;
      return;
    }
    if (pa == kFlush) {
      pendingFlush |= v;
      ++flushWrites;
      return;
    }
    if (pa == kMdp + kTopIntrClear) {
      status &= ~v;
      return;
    }
    if (pa == kMdp + kTopIntrEn) {
      en = v;
      return;
    }
    for (unsigned i = 0; i < kPipeCount; ++i)
      if (pa == kMdp + kPipes[i].base + kUbwcError) {
        if (v & (1u << 31)) regs[pa] = ubwcClearReadsBack ? 1u << 31 : 0;
        return;
      }
    regs[pa] = v;
  }
  void latchPipe(unsigned i)
  {
    const uint64_t b = kMdp + kPipes[i].base;
    for (uint32_t off : {kSrc0Addr, kSrc1Addr, kSrc2Addr, kYStride0, kYStride1, kSrcFormat, kSrcFormatRec1, kSrcXy, kSrcXyRec1,
                         kOpMode, kUbwcStatic, kUnpack,
                         kSrcSize, kSrcSizeRec1, kMultirect, kOutSize, kOutXy})
      active[b + off] = rd(b + off);
    if (kPipes[i].vig)
      for (uint32_t off : scaler::kRegisters)
        active[b + off] = rd(b + off);
  }
  uint32_t act(unsigned pipe, uint32_t off) { return active[kMdp + kPipes[pipe].base + off]; }
  void fetch()
  {
    lastFetch.clear();
    fetchIova.clear();
    for (unsigned i = 0; i < kPipeCount; ++i) {
      if (i == overlay::kCursorPipe && !(active[kMdp + kCtlBase + kCtlFetchActive] & overlay::kCursorFetch)) continue;
      if (!act(i, kSrcSize) || !act(i, kSrc0Addr)) continue;
      const bool two = act(i, kMultirect) & 1u;
      for (unsigned r = 0; r < (two ? 2u : 1u); ++r) {
        const uint32_t addr = act(i, r ? kSrc1Addr : kSrc0Addr), xy = act(i, r ? kSrcXyRec1 : kSrcXy),
                       size = act(i, r ? kSrcSizeRec1 : kSrcSize);
        const uint32_t stride = r ? act(i, kYStride0) >> 16 : act(i, kYStride0) & 0xffffu;
        const uint32_t x = xy & 0xffffu, y = xy >> 16, w = size & 0xffffu, h = size >> 16;
        const uint32_t first = addr + y * stride + x * 4, last = addr + (y + h - 1) * stride + (x + w) * 4 - 1;
        const auto fetchAt = [&](uint32_t iova) {
          uint64_t pa = 0;
          fetchIova.push_back(iova);
          if (!smmu || smmu->translate(iova, &pa)) lastFetch.push_back(pa);
          else status |= 1u << 26;   // a fetch error: an underrun
        };
        fetchAt(first);
        fetchAt(last);
        if (!r && (act(i, kSrcFormat) >> 30) == 2 && (act(i, kOpMode) & 1u)) {
          // Sample metadata at both ends of the crop. The bitstream samples above
          // exercise its address range without simulating tile swizzle or decode.
          for (const auto &[offset, value] : kGpuTiles)
            if (rd(kMdss + offset) != value) {
              ++blackFrames;
              break;
            }
          const uint32_t meta = act(i, kSrc2Addr), pitch = act(i, kYStride1) & 0xffffu;
          fetchAt(meta + (y / 4) * pitch + x / 16);
          fetchAt(meta + ((y + h - 1) / 4) * pitch + (x + w - 1) / 16);
        }
      }
    }
  }
  // The frame start's take of the pending flush: the shadow registers of the flushed blocks become active. stallFrames frame
  // starts pass without one (forced: the frame start a test places between two words).
  void latchPending(bool forced = false)
  {
    if (!pendingFlush || (latchNever && !forced)) return;
    if (stallFrames && !forced) {
      --stallFrames;
      return;
    }
    if (pendingFlush & (1u << 17))
      for (uint32_t offset : {kCtlFetchActive, kCtlPipeActive})
        active[kMdp + kCtlBase + offset] = rd(kMdp + kCtlBase + offset);
    for (unsigned i = 0; i < kPipeCount; ++i)
      if ((pendingFlush >> kPipes[i].flushBit) & 1u) {
        latchPipe(i);
        const uint64_t b = kMdp + kPipes[i].base;
        if (ubwcErrorBits && b == ubwcErrorPipe && (active[b + kOpMode] & 1u) && (active[b + kSrcFormat] >> 30) == 2) {
          regs[b + kUbwcError] |= ubwcErrorBits;
          ubwcErrorBits = 0;
        }
      }
    for (unsigned i = 0; i < 2; ++i)
      if (pendingFlush & (1u << kLmFlushBit[i])) {
        const uint64_t lm = kMdp + kLmBase + i * kLmStride;
        for (uint32_t offset : {kLmBgSrcSel, kLmBorder0, kLmBorder1}) active[lm + offset] = rd(lm + offset);
        for (unsigned stage = 0; stage < kLmStages; ++stage) {
          const uint64_t source = lm + lmStage(stage) + kLmFgSrcSel;
          active[source] = rd(source);
        }
      }
    pendingFlush = 0;
  }
  void frame()
  {
    ++frameCount;
    if (!rightStalled) ++rightFrameCount;
    latchPending();
    if (rawLatch || (en & (1u << 27))) status |= 1u << 27;
    if (rawLatch || (en & (1u << 29))) status |= 1u << 29;
    fetch();
    if (underrunNext) {
      status |= 1u << 26;
      underrunNext = false;
    }
  }
  std::set<uint64_t> written() const
  {
    std::set<uint64_t> s;
    for (auto &w : writes) s.insert(w.first);
    return s;
  }
};

// The filter's memory of one pipe, as its last write left it, and the swap that makes the next flush take it.
template <class RigType>
static bool filterHeld(RigType &r, unsigned side)
{
  const uint64_t b = kMdp + kPipes[side].base;
  for (unsigned i = 0; i < scaler::kFilterWords; ++i)
    if (r.dpu.rd(b + 0xb00 + 4 * i) != scaler::kFilter.word[i]) return false;
  return r.dpu.rd(b + 0xa4c) == 1;
}
static size_t filterWrites(const DpuModel &d, size_t from = 0)
{
  size_t n = 0;
  for (size_t i = from; i < d.writes.size(); ++i)
    for (unsigned side = 0; side < 2; ++side) {
      const uint64_t b = kMdp + kPipes[side].base + 0xa00;
      n += (d.writes[i].first >= b + 0x100 && d.writes[i].first < b + 0x100 + 4 * 33) || d.writes[i].first == b + 0x4c;
    }
  return n;
}

// The modelled boot-loader state (dpu_host.cpp's): VIG0 left half, VIG1 right half by SRC_XY, 'BGRA' with alpha, CTL0 video on
// INTF1+INTF2, LM0/LM1, DSC, 120 Hz; the clocks on. variant 1: VIG1 by its address (+6400) instead of SRC_XY; 2: one DMA0 pipe,
// multirect, rect 1 at +6400.
static void bootState(DpuModel &d, int variant = 0)
{
  auto set = [&](uint64_t pa, uint32_t v) { d.regs[pa] = v; };
  set(kGcc + kGccDispAhb, 1);
  set(kDispCc + kCcMdssGdsc, 0x80000000);
  set(kDispCc + kCcAhb, 1);
  set(kDispCc + kCcMdp, 1);
  const uint64_t c = kMdp + kCtlBase;
  set(c + kCtlTop, 0xf0000000);
  set(c + kCtlIntfActive, 0x6);
  set(c + kCtlIntfMaster, 0x2);
  set(c + kCtlLayerActive, 0x3);
  set(c + kCtlDscActive, 0x3);
  for (unsigned l = 0; l < kLmCount; ++l)
    for (unsigned st = 0; st < kLmStages; ++st) set(kMdp + kLmBase + kLmStride * l + lmStage(st) + kLmFgSrcSel, 0xc0c0);
  if (variant == 2) {
    const uint64_t b = kMdp + kPipes[4].base;   // DMA0
    set(b + kSrcSize, 2136u << 16 | 1600);
    set(b + kSrcSizeRec1, 2136u << 16 | 1600);
    set(b + kOutSize, 2136u << 16 | 1600);
    set(b + kSrc0Addr, uint32_t(kSplash));
    set(b + kSrc1Addr, uint32_t(kSplash) + 6400);
    set(b + kYStride0, kSplashStride << 16 | kSplashStride);
    set(b + kSrcFormat, 0x000236ff);
    set(b + kSrcFormatRec1, 0x000236ff);
    set(b + kUnpack, 0x03020001);
    set(b + kUnpackRec1, 0x03020001);
    set(b + kMultirect, 1);
    set(c + kCtlPipeActive, 1u << 0);
    set(c + kCtlFetchActive, 1u << 0);
    set(kMdp + kLmBase + lmStage(0) + kLmFgSrcSel, 0xc000);                 // DMA0 rect 0
    set(kMdp + kLmBase + kLmStride + lmStage(0) + kLmFgSrcSel, 0xc010);     // DMA0 rect 1
  } else {
    for (unsigned v = 0; v < 2; ++v) {
      const uint64_t b = kMdp + kPipes[v].base;
      set(b + kSrcSize, 2136u << 16 | 1600);
      set(b + kOutSize, 2136u << 16 | 1600);
      set(b + kSrcXy, v && variant == 0 ? 1600 : 0);
      set(b + kSrc0Addr, uint32_t(kSplash) + (v && variant == 1 ? 6400 : 0));
      set(b + kYStride0, kSplashStride);
      set(b + kSrcFormat, 0x000237ff);
      set(b + kUnpack, 0x03020001);
    }
    set(c + kCtlPipeActive, 1u << 16 | 1u << 17);
    set(c + kCtlFetchActive, 1u << 16 | 1u << 17);
    set(kMdp + kLmBase + lmStage(0) + kLmFgSrcSel, 0xc040);
    set(kMdp + kLmBase + kLmStride + lmStage(0) + kLmFgSrcSel, 0xc041);
  }
  set(kMdp + kLmBase + kLmOutSize, 2136u << 16 | 1600);
  set(kMdp + kLmBase + kLmStride + kLmOutSize, 2136u << 16 | 1600);
  set(kMdp + kLmBase + kLmStride + kLmOpMode, 0x80000000);
  for (unsigned i = 1; i <= 2; ++i) {
    const uint64_t b = kMdp + kIntfBase + kIntfStride * i;
    const unsigned htotal = 576, vtotal = 2310;
    set(b + kIntfEn, 1);
    set(b + kIntfHsyncCtl, htotal << 16 | 16);
    set(b + kIntfVsyncPeriod, vtotal * htotal);
    set(b + kIntfVsyncWidth, 2 * htotal);
    set(b + kIntfDispVStart, 106 * htotal);
    set(b + kIntfDispVEnd, (vtotal - 68) * htotal - 1);
    set(b + kIntfDispHctl, (htotal - 117 - 1) << 16 | 32);
    set(b + kIntfConfig2, 0x1011);
    set(b + kIntfCountEn, 3);
  }
  for (unsigned i = 0; i < kPipeCount; ++i) d.latchPipe(i);
}

// ----------------------------------------------------------------------------------------------------------- the surfaces
struct FakeLease {
  bool effective = true;
  unsigned references = 0, drops = 0;
};
struct FakeSurface {
  std::vector<uint64_t> pages;   // 4 KiB pages of its memory
  uint64_t length = 0;
  int refs = 0;
  FakeLease lease;
  bool mapFails = false;
  uint32_t cacheMode = kSurfaceWriteCombined;
  // The memory's pages, as the kernel keeps them (k27 0174): the attribute of each, and the generation of all of them.
  std::vector<bool> cacheable;
  uint64_t generation = 0;
  static inline uint64_t lastGeneration = 0;
  uint32_t seed = 1;
  void *memoryAlt = nullptr;   // another descriptor identity for the same surface (a re-allocation)
  PrepareModel md;   // its memory descriptor's prepares (XNU's read-only rule)
  // 16 KiB pages from base, every fourth 16 KiB page skipped (not contiguous)
  FakeSurface(uint64_t base, uint64_t bytes)
  {
    length = bytes;
    uint64_t pa = base;
    for (uint64_t off = 0; off < bytes; off += 4096) {
      pages.push_back(pa);
      pa += 4096;
      if ((off / 4096) % 4 == 3) pa += 16384 * ((off / 16384) % 4 == 3 ? 1 : 0);
    }
    cacheable.assign(pages.size(), false);
    generation = ++lastGeneration;
  }
  // A change of the attributes of [first, first + count) by the VM.
  void setCacheable(size_t first, size_t count, bool value)
  {
    generation = 0;
    for (size_t i = 0; i < count; ++i) cacheable[first + i] = value;
    generation = ++lastGeneration;
  }
};
struct Cookie {
  FakeSurface *s;
  bool prepared;
  FakeLease *lease = nullptr;
};

// ---------------------------------------------------------------------------------------------------------- the Hw model
struct HostHw {
  DpuModel &dpu;
  SmmuModel &smmu;
  Ram &ram;
  uint64_t now = 0, nextFrame = 8333;
  uint32_t frameUs = 8333, extraLatchSleepUs = 0;
  std::vector<uint32_t> latchSleeps;
  std::function<void()> beforeFrame{}, afterFrame{};
  std::function<void(uint32_t)> delivered{};
  std::function<void(uint64_t, uint32_t)> observeWrite{};
  std::function<uint32_t(uint64_t, uint32_t)> observeRead{};
  uint32_t clientBits = 0;
  bool irq = true, deliver = true, irqDead = false;
  unsigned misses = 0, handled = 0, strays = 0;
  uint32_t gen = 0, armed = 0, sticky = 0;
  uint64_t vsyncAbs = 0, vsyncSeq = 0;
  uint64_t lastVsyncAbs() const { return vsyncAbs; }
  uint64_t lastVsyncSeq() const { return vsyncSeq; }
  std::vector<std::string> notes;
  bool allocFails = false;
  FakeSurface testGlyph{testram::kTopPage, 65536};        // the 24 GB top fixture page: managed
  int liveCookies = 0;
  unsigned readOnlyPrepares = 0;
  pianodisplay::Fence producer{2, (1ull << 63) | (1ull << 32), 0, 42, 42};
  uint64_t failCleanBytes = 0;
  std::vector<FakeSurface *> cleanSurfaces;   // whose pages surfaceAttributes finds: the surfaces mapped now
  unsigned walks = 0;
  std::function<void()> duringWalk{};
  uint64_t cleanOffset = 0, cleanBytes = 0;
  std::vector<std::string> cleanEvents;
  bool traceClean = false;
  bool sharedSmmu = false;
  unsigned leafInvalidations = 0, wholeInvalidations = 0;   // by address (or IPA), and one TLBIALL
  unsigned invalidations() const { return leafInvalidations + wholeInvalidations; }
  uint32_t smmuStoreUs = 0;   // what the trap of one SMMU store takes
  bool stage2 = false;        // the shared bank's leaves go by IPA, without an ASID
  HostHw(DpuModel &d, SmmuModel &s, Ram &r) : dpu(d), smmu(s), ram(r) {}

  uint64_t refusedStores = 0, refuseOnce = 0;   // KernelHw::store: the next store to refuseOnce does not go out, and is counted
  unsigned reads = 0;   // the driver's register reads, DPU and SMMU (the models read their own registers too, not counted)
  uint32_t rd(uint64_t pa)
  {
    ++reads;
    const uint32_t v = dpu.rd(pa);
    return observeRead ? observeRead(pa, v) : v;
  }
  void wr(uint64_t pa, uint32_t v)
  {
    if (observeWrite) observeWrite(pa, v);
    if (pa == refuseOnce) {
      refuseOnce = 0;
      ++refusedStores;
      return;
    }
    if (traceClean && v && pa == DpuModel::kFlush) cleanEvents.emplace_back("flush");
    dpu.wr(pa, v);
  }
  void barrier() { if (traceClean) cleanEvents.emplace_back("barrier"); }
  uint32_t smmuRd(uint32_t off)
  {
    ++reads;
    return smmu.rd(off);
  }
  void smmuWr(uint32_t off, uint32_t v)
  {
    smmu.wr(off, v);
    wholeInvalidations += off == smmu.cb() + sm::kTlbiAll;
    now += smmuStoreUs;
  }
  void smmuWr64(uint32_t off, uint64_t value)
  {
    const uint64_t page = value & ((1ull << 44) - 1);
    CHECK(sharedSmmu && off == smmu.cb() + (stage2 ? sm::kTlbiipas2l : sm::kTlbival) && (value >> 48) == (stage2 ? 0 : smmu.bank));
    CHECK(page >= (sm::kWindowBase >> 12) && page < (sm::windowIova(sm::kSlots + sm::kCursorSlots) >> 12));
    smmu.tlb.erase(page);
    ++leafInvalidations;
    now += smmuStoreUs;
  }
  uint64_t nowUs() { return now; }
  // What happens between the frame starts, in time order: the panel's own events and the driver's thread call (DpuStill.h's look).
  struct Event {
    uint64_t due = 0;
    std::function<void()> run{};
  } events[3];   // the look, then two of the panel model's
  bool looksRun = true;
  void lookIn(uint32_t ms) { events[0].due = now + uint64_t(ms) * 1000; }
  // Every event before the next frame start and up to target. True: the frame start comes next.
  bool runEvents(uint64_t target)
  {
    for (;;) {
      Event *next = nullptr;
      for (Event &e : events)
        if (e.due && e.due <= nextFrame && e.due <= target && (!next || e.due < next->due)) next = &e;
      if (!next) return nextFrame <= target;
      if (next->due > now) now = next->due;
      next->due = 0;
      if (next->run && (next != events || looksRun)) next->run();
    }
  }
  void tick()   // one frame start: the DPU, then the interrupt when live
  {
    if (beforeFrame) beforeFrame();
    now = nextFrame;
    nextFrame += frameUs;
    dpu.frame();
    if (irqLive() && deliver && (dpu.rd(kMdss + kMdssIntrStatus) & kMdssIntrMdp)) {
      const uint32_t bits = serviceIrq([&](uint64_t pa) { return dpu.rd(pa); }, [&](uint64_t pa, uint32_t v) { dpu.wr(pa, v); });
      if (bits) {
        if (bits & kVsyncIntf1) { vsyncAbs = now; ++vsyncSeq; }
        sticky |= bits;
        if (delivered) delivered(bits);
        ++handled;
        ++gen;
      } else {
        ++strays;
      }
    }
    if (afterFrame) afterFrame();
  }
  void advance(uint64_t us)
  {
    const uint64_t target = now + us;
    while (runEvents(target)) tick();
    now = target;
  }
  void delayUs(uint32_t us) { advance(us); }
  void sleepMs(uint32_t ms) { advance(uint64_t(ms) * 1000); }
  void sleepLatchPollUs(uint32_t us)
  {
    latchSleeps.push_back(us);
    advance(us + extraLatchSleepUs);
    extraLatchSleepUs = 0;
  }
  template <class Fn> void withIntrLock(Fn fn) { fn(); }
  void vsyncArm() { armed = gen; }
  bool waitVsync(uint32_t us)
  {
    if (!irqLive()) {
      advance((us < 1000 ? us : 1000) + extraLatchSleepUs);
      extraLatchSleepUs = 0;
      return false;
    }
    const uint64_t target = now + us;
    while (runEvents(target)) {
      tick();
      if (gen != armed) {
        armed = gen;
        return true;
      }
    }
    now = target;
    return false;
  }
  bool attached = false;
  void attachIrq() { attached = irq; }
  bool irqLive() const { return attached && !irqDead; }
  uint32_t clientVsync() const { return clientBits; }
  unsigned tlbDepth = 0;
  template <class F> void withTlbLock(F f) { CHECK(!tlbDepth++); f(); --tlbDepth; }
  void irqMiss()
  {
    if (++misses >= 3) irqDead = true;
  }
  void irqDelivered() { misses = 0; }
  uint64_t irqCount() const { return handled + strays; }
  uint32_t takeIrqBits()
  {
    const uint32_t b = sticky;
    sticky = 0;
    return b;
  }
  void clean(const void *p, size_t n) { ram.clean(p, n); }
  bool allocTables(uint64_t **cpu, uint64_t *pa)
  {
    if (allocFails) return false;
    ram.alloc(size_t(sm::kTablePages) * 512);
    *cpu = ram.cpu.data();
    *pa = ram.pa;
    return true;
  }
  bool allocGuard(uint64_t *pa)
  {
    *pa = 0x8c2000000ull;
    return true;
  }
  uint64_t surfaceLength(const PianoDpuFlipRequest &r) { return static_cast<FakeSurface *>(r.surface)->length; }
  unsigned backingChecks = 0, failBackingCheck = 0;
  bool surfaceBackingCurrent(const PianoDpuFlipRequest &) { return ++backingChecks != failBackingCheck; }
  bool surfaceMap(const PianoDpuFlipRequest &r, uint64_t *pages, unsigned max, unsigned *count, void **cookie, const char **why,
                  bool = false)
  {
    FakeSurface *f = static_cast<FakeSurface *>(r.surface);
    if (f->mapFails || f->pages.size() > max) {
      *why = "the model refuses";
      return false;
    }
    const PianoPrepared how = f->md.prepareShared();   // as DpuFlip.cpp's KernelHw::surfaceMap
    if (how == pianoPrepareNone) {
      *why = "prepare failed";
      return false;
    }
    if (how == pianoPrepareReadOnly) ++readOnlyPrepares;
    for (size_t i = 0; i < f->pages.size(); ++i) pages[i] = f->pages[i];
    *count = unsigned(f->pages.size());
    *cookie = new Cookie{f, true};
    cleanSurfaces.push_back(f);
    ++f->refs;
    ++liveCookies;
    return true;
  }
  void surfaceLease(void *cookie, void *lease)
  {
    Cookie *c = static_cast<Cookie *>(cookie);
    auto *next = static_cast<FakeLease *>(lease);
    if (c->lease == next) return;
    if (c->lease) {
      CHECK(c->lease->references);
      --c->lease->references;
      ++c->lease->drops;
    }
    c->lease = next;
    if (c->lease) ++c->lease->references;
  }
  uint32_t surfaceCacheMode(void *cookie) { return static_cast<Cookie *>(cookie)->s->cacheMode; }
  CleanPages surfaceAttributes(const uint64_t *pages, unsigned count)
  {
    if (traceClean) cleanEvents.emplace_back("walk");
    ++walks;
    advance(10);
    // The window's leaves are the wired pages of one of the mapped surfaces.
    const FakeSurface *owner = nullptr;
    for (const FakeSurface *f : cleanSurfaces)
      if (f->pages[0] == (pages[0] & sm::kOutMask)) owner = f;
    CHECK(owner && count == owner->pages.size());
    const auto result = cachePages(count, [&](unsigned i) { CHECK((pages[i] & sm::kOutMask) == owner->pages[i]); return i; },
                                   [&](unsigned i, unsigned &attr) { attr = !owner->cacheable[i]; return true; }, 1, 1);
    if (duringWalk) duringWalk();
    return result;
  }
  uint64_t surfaceWimgGeneration(void *cookie) { return static_cast<Cookie *>(cookie)->s->generation; }
  bool surfaceCleanPhysical(const uint64_t *, uint64_t offset, uint64_t bytes)
  {
    cleanOffset = offset;
    cleanBytes = bytes;
    if (traceClean) cleanEvents.emplace_back("clean");
    advance(100);
    barrier();
    return failCleanBytes != bytes && failCleanBytes != UINT64_MAX;
  }
  std::function<void()> duringDirectClean{};
  bool surfaceDirectClean(const uint64_t *ptes, unsigned, uint64_t bytes, uint64_t offset = 0)
  {
    if (duringDirectClean) duringDirectClean();
    return surfaceCleanPhysical(ptes, offset, bytes);
  }
  bool surfaceDirectProducer(const PianoDpuDirectRequest &r)
  {
    const auto *lease = static_cast<const FakeLease *>(r.lease);
    return lease && lease->effective && producer.covers(r.producer);
  }
  bool surfaceDirectCurrent(const PianoDpuFlipRequest &r, uint32_t seed)
  {
    const auto *surface = static_cast<FakeSurface *>(r.surface);
    return surface && (r.memory == &surface->length || (surface->memoryAlt && r.memory == surface->memoryAlt)) &&
           seed == surface->seed;
  }
  void surfaceRelease(void *cookie)
  {
    Cookie *c = static_cast<Cookie *>(cookie);
    if (c->prepared) c->s->md.complete();
    --c->s->refs;
    if (const auto at = std::find(cleanSurfaces.begin(), cleanSurfaces.end(), c->s); at != cleanSurfaces.end()) cleanSurfaces.erase(at);
    if (c->lease) {
      CHECK(c->lease->references);
      --c->lease->references;
      ++c->lease->drops;
    }
    --liveCookies;
    delete c;
  }
  bool cursorTestBuffer(uint64_t *pages, unsigned max, unsigned *count, void **cookie)
  {
    if (testGlyph.pages.size() > max) return false;
    for (size_t i = 0; i < testGlyph.pages.size(); ++i) pages[i] = testGlyph.pages[i];
    *count = unsigned(testGlyph.pages.size());
    *cookie = new Cookie{&testGlyph, false};
    ++testGlyph.refs;
    ++liveCookies;
    return true;
  }
  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    notes.push_back(line);
  }
  bool said(const char *needle) const
  {
    for (auto &n : notes)
      if (n.find(needle) != std::string::npos) return true;
    return false;
  }
};

// One whole rig: models, the survey of them, the engine.
struct Rig {
  Ram ram;
  SmmuModel smmu;
  DpuModel dpu;
  HostHw hw{dpu, smmu, ram};
  Survey s;
  SmmuSurvey m;
  Flipper<HostHw> f{hw};
  std::vector<uint64_t> pageList = std::vector<uint64_t>(sm::kWidePages);
  explicit Rig(int variant = 0, uint32_t sctlr = 0xe0) : smmu(sctlr)
  {
    f.pages = pageList.data();
    smmu.ram = &ram;
    dpu.smmu = &smmu;
    bootState(dpu, variant);
    survey(s, [&](uint64_t pa) { return dpu.rd(pa); });
    m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    smmu.writes.clear();
    dpu.writes.clear();
  }
  bool ready(bool identity = false)
  {
    return f.startServing(s, m, identity) && f.state == State::ready;
  }
};

static PianoDpuFlipRequest req(FakeSurface *surface, uint64_t row = 12800, uint32_t format = kFourccBgra)
{
  PianoDpuFlipRequest r{};
  r.size = sizeof r;
  r.version = kPianoDpuFlipVersion;
  r.surface = surface;
  r.memory = surface ? &surface->length : nullptr;   // any stable pointer per surface
  r.rowBytes = row;
  r.width = 3200;
  r.height = 2136;
  r.format = format;
  r.copyUs = 39000;
  return r;
}

// ----------------------------------------------------------------------------------------------------------------- tests
static void testTables()
{
  for (sm::Stage stage : {sm::Stage::s1, sm::Stage::s2}) {
    Ram ram;
    ram.alloc(size_t(sm::kTablePages) * 512);
    sm::Tables t;
    t.cpu = ram.cpu.data();
    t.pa = ram.pa;
    t.stage = stage;
    sm::buildTables(t, [&](const void *p, size_t n) { ram.clean(p, n); });
    CHECK(ram.coherent());
    Walk w = sm::lookup(t, uint32_t(kSplash) + 0x1234);
    CHECK(w.ok && w.pa == kSplash + 0x1234 && w.level == 1);
    CHECK(sm::lookup(t, 0x80000000u).ok && sm::lookup(t, 0x80000000u).pa == 0x80000000u);
    CHECK(sm::lookup(t, 0xffffffffu).ok && sm::lookup(t, 0xffffffffu).pa == 0xffffffffu);
    CHECK(!sm::lookup(t, 0x1000).ok);                     // nothing below the windows
    CHECK(!sm::lookup(t, sm::kWindowBase).ok);            // windows empty
    CHECK(!sm::lookup(t, 0x40000000).ok);                 // 1-2 GiB unmapped
    const uint64_t l1_3 = t.page(sm::kL1Page)[3];
    CHECK((l1_3 & sm::kAf) && sm::descWritable(stage, l1_3) && (l1_3 & 3u) == 1u && (l1_3 & sm::kXn));
    for (unsigned i : {2u, 3u}) CHECK(bool(t.page(sm::kL1Page)[i] >> 11 & 1) == (stage == sm::Stage::s1));   // not-global
    if (stage == sm::Stage::s1) CHECK(((l1_3 >> 2) & 7u) == 0 && ((l1_3 >> 6) & 3u) == 1);   // AttrIndx 0, AP 01
    else CHECK(((l1_3 >> 2) & 0xfu) == 5 && ((l1_3 >> 6) & 3u) == 3);                    // MemAttr NC, S2AP RW
    // A surface in slot 1: 16 KiB pages, not contiguous.
    FakeSurface a(0x8d0000000ull, 2136ull * 12800);
    const char *why = nullptr;
    CHECK(sm::mapSlot(t, 1, a.pages.data(), unsigned(a.pages.size()), 0x8c2000000ull, [&](const void *p, size_t n) { ram.clean(p, n); }, &why));
    CHECK(ram.coherent());
    bool all = true;
    for (size_t i = 0; i < a.pages.size(); i += 97) {
      const Walk p = sm::lookup(t, sm::slotIova(1) + uint32_t(i) * 4096 + 8);
      all &= p.ok && p.pa == a.pages[i] + 8 && p.level == 3 && !sm::descWritable(stage, p.desc[2]) && bool(p.desc[2] >> 11 & 1) == (stage == sm::Stage::s1);
    }
    CHECK(all);
    const uint32_t end = sm::slotIova(1) + uint32_t(a.pages.size()) * 4096;
    CHECK(sm::lookup(t, end).ok && sm::lookup(t, end).pa == 0x8c2000000ull);                       // the guard
    CHECK(sm::lookup(t, end + 3 * 4096).ok && sm::lookup(t, end + 3 * 4096).pa == 0x8c2003000ull);
    CHECK(!sm::lookup(t, end + 4 * 4096).ok);
    CHECK(!sm::lookup(t, sm::slotIova(0)).ok && !sm::lookup(t, sm::slotIova(2)).ok);
    // A table write without a clean is not seen by the walker's memory.
    t.slotL3(2)[0] = sm::pageDesc(stage, 0x8d0000000ull, false);
    CHECK(!ram.coherent());
    ram.clean(t.slotL3(2), 8);
    sm::unmapSlot(t, 1, [&](const void *p, size_t n) { ram.clean(p, n); });
    sm::unmapSlot(t, 2, [&](const void *p, size_t n) { ram.clean(p, n); });
    CHECK(ram.coherent() && !sm::lookup(t, sm::slotIova(1)).ok);
    // Refusals: a page the kernel does not manage, unaligned, too many, a bad guard.
    uint64_t upper[] = {0xc00000000ull, testram::kTopPage};   // window pages, up to the 24 GB fixture page: accepted
    for (uint64_t bad : {uint64_t(testram::kWindowStretch - 4096), uint64_t(testram::kWindowEnd), uint64_t(0x8d0000800ull)})
      CHECK(!sm::mapSlot(t, 0, &bad, 1, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    for (uint64_t fw : testram::kFirmwarePages)   // the video/cdsp/splash carve-outs, the holes, the gap, the top
      CHECK(!sm::mapSlot(t, 0, &fw, 1, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    CHECK(sm::mapSlot(t, 0, upper, 2, 0x8c2000000ull, [&](const void *p, size_t n) { ram.clean(p, n); }, &why));
    CHECK(sm::lookup(t, sm::slotIova(0)).pa == upper[0]);
    CHECK(sm::lookup(t, sm::slotIova(0) + 4096).pa == upper[1]);
    std::vector<uint64_t> many(sm::kWidePages, 0x8d0000000ull);
    CHECK(!sm::mapSlot(t, 0, many.data(), sm::kWidePages - sm::kGuardPages + 1, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    CHECK(sm::mapSlot(t, 0, many.data(), sm::kSlotPages - sm::kGuardPages, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    CHECK(!sm::mapSlot(t, 0, many.data(), 4, 0x8c2001000ull, [&](const void *, size_t) {}, &why));
    CHECK(!sm::mapSlot(t, sm::kSlots + sm::kCursorSlots, many.data(), 4, 0x8c2000000ull, [&](const void *, size_t) {}, &why));
    for (unsigned slot = sm::kSlots; slot < sm::kSlots + sm::kCursorSlots; ++slot) {
      CHECK(sm::mapSlot(t, slot, many.data(), 16, 0x8c2000000ull, [&](const void *p, size_t n) { ram.clean(p, n); }, &why));
      const uint32_t iova = sm::windowIova(slot);
      const auto glyph = sm::lookup(t, iova);
      CHECK(glyph.ok && glyph.pa == many.front() && !sm::descWritable(stage, glyph.desc[2]) && bool(glyph.desc[2] >> 11 & 1) == (stage == sm::Stage::s1));
      CHECK(sm::lookup(t, iova + 19 * 4096).pa == 0x8c2003000ull && !sm::lookup(t, iova + 20 * 4096).ok);
    }
    sm::unmapSlot(t, sm::kSlots, [&](const void *p, size_t n) { ram.clean(p, n); });
    CHECK(!sm::lookup(t, sm::windowIova(sm::kSlots)).ok && sm::lookup(t, sm::windowIova(sm::kSlots + 1)).ok);
  }
  CHECK(sm::kTablePages == 98 && sm::slotIova(3) == 0x16000000u && sm::kSlotPages == 8192);
  CHECK(sm::kTcrS1 == 0x00800020u && sm::tcr2S1(5) == 0x00038005u && sm::tcrS2(5) == 0x00050060u);
}

static void testSlotClockWrap()
{
  sm::Slots windows;
  int keys[sm::kSlots] = {};
  windows.clock = UINT64_MAX - 2;
  for (unsigned i = 0; i < sm::kSlots; ++i)
    windows.take(i, &keys[i], &keys[i], nullptr, 1);
  windows.shown = 3;
  windows.pending = 1;
  CHECK(windows.clock == 1 && windows.victim() == 0);
  CHECK(windows.find(&keys[0], &keys[0]) == 0 && windows.victim() == 2);
}

static void testPlan()
{
  {   // the expected case: bank off, stage 1, VA64
    SmmuModel smmu(0xe0);
    const SmmuSurvey m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    const sm::BankPlan p = sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), false);
    CHECK(p.ok && p.route == Route::bankOff && p.stage == sm::Stage::s1 && p.bank == 2 && p.group == 5 && p.cb == (128 + 2) * 4096u);
    CHECK(p.pasize == 5);
    CHECK(!sm::planBank(m, smmu.rd(0x20), 0x00001005, false).ok);            // OAS 32 bits
    const auto oas36 = sm::planBank(m, smmu.rd(0x20), 0x00001015, false);
    CHECK(oas36.ok && oas36.pasize == 1);                                  // OAS 36 bits covers the 56 GiB ceiling
    CHECK(sm::planBank(m, smmu.rd(0x20), 0x00001025, false).pasize == 2);    // OAS 40 bits
    CHECK(sm::planBank(m, smmu.rd(0x20), 0x00001075, false).pasize == 5);    // above 48: 48
    CHECK(!sm::planBank(m, smmu.rd(0x20), 0x00000055, false).ok);            // no 4 KiB AArch64 tables
    CHECK(!sm::planBank(m, 0x2000007f, smmu.rd(0x28), false).ok);            // no stage 1
    const sm::BankRegs found{0xe0, 0, 0x12345000, 0x00030000, 0x80000000, 0xff44, 0};
    const sm::BankRegs w = sm::wantRegs(p, found, 0x8c1000000ull);
    CHECK(w.ttbr0lo == 0xc1000000u && w.ttbr0hi == 0x00020008u && w.tcr == 0x00800020u && w.tcr2 == 0x00038005u && w.mair0 == 0x44);
    CHECK(w.sctlr == 0x161);   // 0xe0 without CFCFG, with M, CFRE, CFIE, HUPCF
  }
  {   // translation on: only with the boot loader's tables verified
    SmmuModel smmu(0x1e5);
    const SmmuSurvey m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), false).ok);
    const sm::BankPlan p = sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true);
    CHECK(p.ok && p.route == Route::bankOn);
    CHECK(sm::wantRegs(p, sm::BankRegs{0x1e5, 0, 0, 0, 0, 0, 0}, 0x8c1000000ull).sctlr == 0x165);   // CFCFG off, M CFRE CFIE HUPCF on
  }
  {   // bypass, none, fault, level 1: refused
    SmmuModel smmu(0);
    smmu.regs[0xc00 + 4 * 5] = 0x00010000;
    SmmuSurvey m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true).ok);
    smmu.regs[0x800 + 4 * 5] = 0;
    m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true).ok);
    SmmuModel s1(0xe0);
    m = surveySmmu(1, [&](uint32_t off) { return s1.rd(off); });
    CHECK(!sm::planBank(m, s1.rd(0x20), s1.rd(0x28), true).ok);
  }
  {   // stage 2 alone, off: ours, the stage 2 format; stage 2 on, nested, stage-2-fault and AArch32 banks: refused
    SmmuModel smmu(0);
    smmu.regs[0x1000 + 4 * 2] = 0x00000005;   // type 0, VMID 5
    SmmuSurvey m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    sm::BankPlan p = sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), false);
    CHECK(p.ok && p.stage == sm::Stage::s2 && route(m) == Route::other);
    CHECK(sm::wantRegs(p, sm::BankRegs{}, 0x8c1000000ull).tcr == 0x00050060u);
    smmu.regs[smmu.cb()] = 1;
    m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true).ok);
    smmu.regs[smmu.cb()] = 0;
    for (uint32_t type : {2u, 3u}) {
      smmu.regs[0x1000 + 4 * 2] = type << 16;
      m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
      CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), true).ok);
    }
    smmu.regs[0x1000 + 4 * 2] = 0x0001f000;
    smmu.regs[0x1800 + 4 * 2] = 0;
    m = surveySmmu(2, [&](uint32_t off) { return smmu.rd(off); });
    CHECK(!sm::planBank(m, smmu.rd(0x20), smmu.rd(0x28), false).ok);
  }
}

struct Io {
  SmmuModel &m;
  HostHw *hw = nullptr;
  uint32_t rd(uint32_t off) { return m.rd(off); }
  void wr(uint32_t off, uint32_t v) { m.wr(off, v); }
  void delayUs(uint32_t us)
  {
    if (hw) hw->advance(us);
  }
};

static void testEnable()
{
  {   // the expected case, with the display fetching the splash through the new table every frame of the watch
    Rig r;
    Io io{r.smmu, &r.hw};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    uint64_t *cpu = nullptr, pa = 0;
    r.hw.allocTables(&cpu, &pa);
    sm::Tables t{cpu, pa, p.stage};
    sm::buildTables(t, [&](const void *q, size_t n) { r.ram.clean(q, n); });
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const unsigned before = r.smmu.translations;
    const sm::EnableResult e = sm::enableBank(p, found, pa, 50000, io);
    CHECK(e.ok && e.watchedUs == 50000 && e.fsr == 0);
    CHECK(r.smmu.translations > before + 20);              // 6 frames x 4 fetches, all identity
    CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[0] == kSplash && !(r.dpu.status & (1u << 26)));
    CHECK(r.smmu.onlyBankWrites());                        // the route is never written
    // Order: TTBR0 first, SCTLR (M) last; the TLB synced before M.
    size_t ttbr = 99, sync = 99, sctlr = 99;
    for (size_t i = 0; i < r.smmu.writes.size(); ++i) {
      const uint32_t off = r.smmu.writes[i].first - p.cb;
      if (off == sm::kTtbr0Lo && ttbr == 99) ttbr = i;
      if (off == sm::kTlbSync) sync = i;
      if (off == sm::kSctlr) sctlr = i;
    }
    CHECK(ttbr < sync && sync < sctlr && sctlr == r.smmu.writes.size() - 1);
    for (auto &w : r.smmu.writes)   // the TLB operations' ignored values are never 0; MAIR1 is not written
      CHECK((w.second != 0 || (w.first - p.cb != sm::kTlbiAll && w.first - p.cb != sm::kTlbSync)) && w.first - p.cb != sm::kMair1);
    CHECK(r.smmu.rd(p.cb) == 0x161 && r.smmu.rd(p.cb + sm::kTcr2) == 0x38005 && r.smmu.rd(p.cb + sm::kMair0) == 0x44);
    // Back as found.
    CHECK(sm::restoreBank(p, found, io));
    const sm::BankRegs now = sm::readBank(io, p.cb);
    CHECK(now.sctlr == found.sctlr && now.ttbr0lo == found.ttbr0lo && now.ttbr0hi == found.ttbr0hi && now.tcr == found.tcr &&
          now.tcr2 == found.tcr2 && now.mair0 == found.mair0);
  }
  {   // the bank ignores TTBR0: refused, as found
    Rig r;
    r.smmu.ignoreTtbr = true;
    Io io{r.smmu, &r.hw};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const sm::EnableResult e = sm::enableBank(p, found, 0x8c1000000ull, 50000, io);
    CHECK(!e.ok && std::strstr(e.why, "ignores") && e.restored);
    CHECK(r.smmu.rd(p.cb) == 0xe0 && r.smmu.rd(p.cb + sm::kTcr) == found.tcr);
  }
  {   // a stuck TLB sync: refused before M, as found
    Rig r;
    r.smmu.syncStuck = true;
    Io io{r.smmu, nullptr};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const sm::EnableResult e = sm::enableBank(p, found, 0x8c1000000ull, 50000, io);
    CHECK(!e.ok && std::strstr(e.why, "TLB") && !(r.smmu.rd(p.cb) & 1u));
  }
  {   // M does not stick: refused, SCTLR exactly as found
    Rig r;
    r.smmu.ignoreSctlrM = true;
    Io io{r.smmu, &r.hw};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const sm::EnableResult e = sm::enableBank(p, found, 0x8c1000000ull, 50000, io);
    CHECK(!e.ok && e.restored && r.smmu.rd(p.cb) == 0xe0);
  }
  {   // the walk starts at level 0 (what SM8550 seemed to do with SEP 0): the splash faults, the watch catches it, undone
    Rig r;
    r.smmu.walkFromLevel0 = true;
    Io io{r.smmu, &r.hw};
    const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
    uint64_t *cpu = nullptr, pa = 0;
    r.hw.allocTables(&cpu, &pa);
    sm::Tables t{cpu, pa, p.stage};
    sm::buildTables(t, [&](const void *q, size_t n) { r.ram.clean(q, n); });
    const sm::BankRegs found = sm::readBank(io, p.cb);
    const sm::EnableResult e = sm::enableBank(p, found, pa, 50000, io);
    CHECK(!e.ok && (e.fsr & 2u) && e.farLo == uint32_t(kSplash) && e.watchedUs < 10000 && e.restored);
    CHECK(r.smmu.rd(p.cb) == 0xe0 && !(r.smmu.rd(p.cb + sm::kFsr) & sm::kFsrFaults));
    r.dpu.status = 0;
    r.hw.advance(9000);
    CHECK(!(r.dpu.status & (1u << 26)) && r.dpu.lastFetch[0] == kSplash);   // the bank off again: the splash fetched as before
  }
}

static void testBankOn()
{
  // The boot loader's table at 0x9e000000: 1 GiB identity blocks for 2-4 GiB (SunUEFI's "translation on?" case).
  BootTables boot;
  boot.mem[0x9e000000 + 8 * 2] = 0x80000000ull | 0x401;
  boot.mem[0x9e000000 + 8 * 3] = 0xc0000000ull | 0x401;
  Rig r(0, 0x1e5);
  r.smmu.boot = &boot;
  r.smmu.regs[r.smmu.cb() + sm::kTcr] = 32;
  r.smmu.regs[r.smmu.cb() + sm::kTcr2] = 0x38005;
  r.smmu.regs[r.smmu.cb() + sm::kTtbr0Lo] = 0x9e000000;
  r.smmu.regs[r.smmu.cb() + sm::kTtbr0Hi] = 0x00050000;
  r.m = surveySmmu(2, [&](uint32_t off) { return r.smmu.rd(off); });
  r.hw.advance(9000);
  CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[0] == kSplash);
  unsigned walks = 0;
  uint64_t bad = 0;
  CHECK(splashIdentity(r.m.found[0].bank, [&](uint64_t a) { return boot.load64(a); }, &walks, &bad) && walks == 23);
  BootTables shifted = boot;
  shifted.mem[0x9e000000 + 8 * 3] = 0x880000000ull | 0x401;   // the splash elsewhere: not identity
  CHECK(!splashIdentity(r.m.found[0].bank, [&](uint64_t a) { return shifted.load64(a); }, &walks, &bad) && bad == kSplash);
  CHECK(!r.ready(false) && r.hw.said("walk them first"));
  Rig q(0, 0x1e5);
  q.smmu.boot = &boot;
  q.smmu.regs[q.smmu.cb() + sm::kTcr] = 32;
  q.smmu.regs[q.smmu.cb() + sm::kTcr2] = 0x38005;
  q.smmu.regs[q.smmu.cb() + sm::kTtbr0Lo] = 0x9e000000;
  q.smmu.regs[q.smmu.cb() + sm::kTtbr0Hi] = 0x00050000;
  q.m = surveySmmu(2, [&](uint32_t off) { return q.smmu.rd(off); });
  CHECK(q.ready(true));
  CHECK(q.smmu.writes.size() > 3 && q.smmu.writes[0].first == q.smmu.cb() && q.smmu.writes[0].second == (0x1e5u & ~1u));   // off first
  CHECK(q.smmu.rd(q.smmu.cb() + sm::kTtbr0Lo) == uint32_t(q.ram.pa) && (q.smmu.rd(q.smmu.cb() + sm::kTtbr0Hi) >> 16) == q.smmu.bank);   // our ASID
  CHECK(q.f.smmuStop("test") && q.smmu.rd(q.smmu.cb()) == 0x1e5 && q.smmu.rd(q.smmu.cb() + sm::kTtbr0Lo) == 0x9e000000 &&
        q.smmu.rd(q.smmu.cb() + sm::kTtbr0Hi) == 0x00050000);   // and back as found
  q.hw.advance(9000);
  CHECK(q.dpu.lastFetch[0] == kSplash && q.smmu.onlyBankWrites());
}

static void testStartup()
{
  {   // one boot reflush before taking over the SMMU bank
    Rig r;
    CHECK(r.f.startServing(r.s, r.m, false));
    CHECK(r.hw.said("flip 1: reflush 1/1") && r.hw.handled >= 1 && r.hw.strays == 0);
    CHECK(r.f.state == State::ready && r.dpu.flushWrites == 1 && r.smmu.onlyBankWrites());
    // Only the pipes' address/stride/format, the CTL flush and the interrupt enable/clear were written, all pipe values as found.
    std::set<uint64_t> allowed = {DpuModel::kFlush, kMdp + kTopIntrEn, kMdp + kTopIntrClear};
    for (unsigned v = 0; v < 2; ++v)
      for (uint32_t off : {kSrc0Addr, kYStride0, kSrcFormat}) allowed.insert(kMdp + kPipes[v].base + off);
    bool ok = true;
    for (auto &w : r.dpu.writes) {
      ok &= allowed.count(w.first) != 0;
      if (w.first == kMdp + kPipes[0].base + kSrc0Addr || w.first == kMdp + kPipes[1].base + kSrc0Addr) ok &= w.second == uint32_t(kSplash);
      if (w.first == kMdp + kPipes[1].base + kYStride0) ok &= w.second == kSplashStride;
      if (w.first == kMdp + kPipes[1].base + kSrcFormat) ok &= w.second == 0x000237ffu;
      if (w.first == DpuModel::kFlush) ok &= w.second == 0x3;
    }
    CHECK(ok);
    CHECK(r.dpu.en == 0);   // the vsync enable only while a flush is pending
  }
  {   // polled
    Rig r;
    r.f.cfg.irq = false;
    r.hw.irq = false;
    CHECK(r.f.startServing(r.s, r.m, false) && r.hw.handled == 0);
  }
  {   // a flush that never latches: failed, nothing more
    Rig r;
    r.dpu.latchNever = true;
    CHECK(!r.f.startServing(r.s, r.m, false) && r.f.state == State::failed && r.hw.said("did NOT latch") && r.smmu.writes.empty());
  }
  {   // an underrun before any flip: stopped
    Rig r;
    r.dpu.underrunNext = true;
    CHECK(!r.f.startServing(r.s, r.m, false) && r.hw.said("an underrun before any flip"));
    Rig q;
    q.f.cfg.underrun = false;
    q.dpu.underrunNext = true;
    CHECK(q.f.startServing(q.s, q.m, false));
  }
  {   // another block holds the MDSS line: no interrupt wanted
    Rig r;
    r.dpu.mdssOther = 1u << 4;
    CHECK(r.f.startServing(r.s, r.m, false) && !r.f.interruptWanted() && !r.hw.attached && r.hw.handled == 0);
    CHECK(r.hw.said("another block holds the line"));
  }
  {   // the status does not latch with its enable off: underruns enabled to latch
    Rig r;
    r.dpu.rawLatch = false;
    r.hw.irq = false;
    r.f.cfg.irq = false;
    CHECK(r.f.setup(r.s) && !r.f.rawLatch && r.f.baseEn == kUnderrunBits && r.dpu.en == kUnderrunBits);
  }
  {   // startup refused: tables not allocatable, bank changed since the survey
    Rig r;
    r.hw.allocFails = true;
    CHECK(!r.ready() && r.f.state == State::failed && r.hw.said("no memory for the tables"));
    BootTables boot;   // the bank turned on behind the survey's back, with an identity table (the display keeps fetching)
    boot.mem[0x9e000000 + 8 * 2] = 0x80000000ull | 0x401;
    boot.mem[0x9e000000 + 8 * 3] = 0xc0000000ull | 0x401;
    Rig q;
    q.smmu.boot = &boot;
    q.smmu.regs[q.smmu.cb() + sm::kTcr] = 32;
    q.smmu.regs[q.smmu.cb() + sm::kTcr2] = 0x38005;
    q.smmu.regs[q.smmu.cb() + sm::kTtbr0Lo] = 0x9e000000;
    q.smmu.regs[q.smmu.cb()] = 0xe1;
    CHECK(!q.ready() && q.hw.said("changed since the survey"));
  }
}

static void testService()
{
  Rig r;
  CHECK(r.ready() && r.hw.said("serving flips"));
  CHECK(r.smmu.rd(r.smmu.cb()) == 0x161);
  FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800), c(0x8f0000000ull, 2136ull * 12800),
      d(0x900000000ull + 0x4000000, 2136ull * 12800), e(0x910000000ull, 2136ull * 12800 + 16384);
  PianoDpuFlipRequest q = req(&a);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && q.latchUs > 0 && q.latchUs < 8400);
  r.hw.advance(9000);
  CHECK(r.dpu.act(0, kSrc0Addr) == sm::slotIova(0) && r.dpu.act(1, kSrc0Addr) == sm::slotIova(0) && r.dpu.act(1, kSrcXy) == 1600);
  CHECK(r.dpu.lastFetch[0] == a.pages[0] && r.dpu.lastFetch[2] == a.pages[1] + 6400 % 4096 && r.dpu.lastFetch[3] == a.pages.back() + 4095);
  CHECK(a.refs == 1 && r.f.st.cleans == 1 && r.f.slots.shown == 0 && r.dpu.act(0, kSrcFormat) == 0x000236ffu);
  CHECK(r.hw.said("flip 1: 3200x2136 row 12800 -> window 0 iova 0x10000000 (mapped now)"));
  // B, then A again (its window kept), C, D: four windows.
  q = req(&b);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.slots.shown == 1 && a.refs == 1);
  q = req(&a);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.slots.shown == 0 && r.f.st.maps == 2);
  q = req(&c);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.slots.shown == 2);
  q = req(&d);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.slots.shown == 3 && r.f.slots.used() == 4);
  // E takes the least recently used window that is not on screen: B's (window 1). The TLB had B's translations of it.
  r.hw.advance(9000);
  q = req(&e);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.slots.shown == 1 && b.refs == 0 && e.refs == 1 && r.f.st.evictions == 1);
  r.hw.advance(9000);
  CHECK(r.dpu.lastFetch[0] == e.pages[0] && r.dpu.lastFetch[3] == e.pages[(2135ull * 12800 + 12799) / 4096] + (2135ull * 12800 + 12799) % 4096);
  // E again: no flush, cleaned again.
  const unsigned flushes = r.dpu.flushWrites;
  const uint64_t cleans = r.f.st.cleans;
  q = req(&e);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.dpu.flushWrites == flushes && r.f.st.cleans == cleans + 1 && r.f.st.reshows == 1);
  // Refusals: nothing written to the pipes.
  const size_t writes = r.dpu.writes.size();
  q = req(&a, 12800, 0x52476841);   // 'RGhA'
  CHECK(r.f.request(q) == kPianoDpuFlipFormat);
  q = req(&a, 12804);
  CHECK(r.f.request(q) == kPianoDpuFlipStride);
  q = req(&a, 0x10000);
  CHECK(r.f.request(q) == kPianoDpuFlipStride);
  q = req(&a, 12736);
  CHECK(r.f.request(q) == kPianoDpuFlipStride);
  q = req(&a);
  q.width = 1600;
  CHECK(r.f.request(q) == kPianoDpuFlipSize);
  q = req(&a);
  q.offset = 32;
  CHECK(r.f.request(q) == kPianoDpuFlipAlign);
  q = req(&e);
  q.planes = 1;
  q.offset = 32768;
  CHECK(r.f.request(q) == kPianoDpuFlipSize && r.f.st.cleans == cleans + 1);
  q = req(&a);
  q.planes = 2;
  CHECK(r.f.request(q) == kPianoDpuFlipPlanes);
  q = req(&a);
  q.version = 7;
  CHECK(r.f.request(q) == kPianoDpuFlipVersionMismatch);
  FakeSurface small(0x920000000ull, 2135ull * 12800);
  q = req(&small);
  CHECK(r.f.request(q) == kPianoDpuFlipSize);
  FakeSurface huge(0x930000000ull, 33ull << 20);
  q = req(&huge);
  CHECK(r.f.request(q) == kPianoDpuFlipSize && huge.refs == 0);
  FakeSurface broken(0x940000000ull, 2136ull * 12800);
  broken.mapFails = true;
  q = req(&broken);
  CHECK(r.f.request(q) == kPianoDpuFlipMemory && broken.refs == 0);
  CHECK(r.dpu.writes.size() == writes && r.f.slots.shown == 1);
  // A wider row (13312) and a surface larger than the panel.
  FakeSurface wide(0x950000000ull, 2200ull * 13312);
  q = req(&wide, 13312);
  q.width = 3328;
  q.height = 2200;
  CHECK(r.f.request(q) == kPianoDpuFlipShown);
  r.hw.advance(9000);
  CHECK((r.dpu.act(0, kYStride0) & 0xffffu) == 13312 && r.dpu.lastFetch[3] == wide.pages[(2135ull * 13312 + 12799) / 4096] + (2135ull * 13312 + 12799) % 4096);
  // Back to the boot framebuffer.
  q = req(nullptr);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.slots.shown == -1 && r.dpu.act(0, kSrc0Addr) == uint32_t(kSplash));
  CHECK((r.dpu.act(0, kYStride0) & 0xffffu) == kSplashStride && r.dpu.act(0, kSrcFormat) == 0x000237ffu);
  const unsigned again = r.dpu.flushWrites;
  q = req(nullptr);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.dpu.flushWrites == again);   // already there
  // All windows in use with one on screen and none free: the LRU one that is not shown goes.
  q = req(&a);
  CHECK(r.f.request(q) == kPianoDpuFlipShown);
  CHECK(r.f.slots.victim() >= 0 && r.f.slots.victim() != r.f.slots.shown);
  // The summary after a minute.
  r.hw.advance(61000000);
  q = req(&c);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.hw.said("flips: ") && r.hw.said("copies avoided"));
  CHECK(r.smmu.onlyBankWrites() && r.hw.irqLive() && r.hw.strays == 0);
}

static void testClean()
{
  constexpr uint64_t pixels = 2136ull * 12800;
  constexpr uint64_t allocation = pixels + 8192;
  FakeSurface a(0x8d0000000ull, allocation), b(0x8e0000000ull, allocation), c(0x8f0000000ull, allocation);
  FakeSurface d(0x900000000ull, allocation), e(0x910000000ull, allocation);
  Rig r;
  CHECK(r.ready());
  const auto show = [&](FakeSurface &surface, bool complete = true) {
    auto q = req(&surface);
    return r.f.request(q, complete);
  };
  const auto reason = [&](CleanReason why) { return r.f.st.cleanReasons[unsigned(why)]; };

  r.hw.traceClean = true;
  for (int i = 0; i < 5; ++i) {
    for (auto *surface : {&a, &b, &c}) {
      r.hw.cleanEvents.clear();
      r.hw.cleanEvents.emplace_back(i % 2 ? "CPU published" : "GPU retired");
      CHECK(show(*surface) == kPianoDpuFlipShown);
      const auto &events = r.hw.cleanEvents;
      const auto walk = std::find(events.begin(), events.end(), "walk");
      const auto clean = std::find(events.begin(), events.end(), "clean");
      const auto flush = std::find(events.begin(), events.end(), "flush");
      CHECK(flush != events.end() && std::find(events.begin(), flush, "barrier") != flush);
      if (i == 0) CHECK(walk < clean && clean < flush);
      else CHECK(walk == events.end() && clean == events.end());
    }
  }
  CHECK(r.f.st.maps == 3 && r.f.st.cleanInits == 3 && r.f.st.cleans == 3 && r.f.st.cleanSkips == 12 && r.hw.walks == 3);
  CHECK(r.f.st.cleanUs == 300 && r.f.st.cleanCheckUs == 30 && !r.f.st.cleanRenewed);   // 12 flips that looked at no page
  CHECK(r.hw.said("clean map 1: span 27348992 off 0 row 12800 mode 0x400 generation ") && r.hw.said(" WC/other/unknown 6677/0/0 init 1 reason eligible"));
  CHECK(r.ram.cleans >= 3 && r.smmu.onlyBankWrites());

  r.hw.cleanEvents.clear();
  CHECK(show(c) == kPianoDpuFlipShown && r.f.st.cleanSkips == 13);
  CHECK((r.hw.cleanEvents == std::vector<std::string>{"barrier"}));
  auto q = req(&c);
  q.offset = 4096;
  CHECK(r.f.request(q, true) == kPianoDpuFlipShown && r.f.current.base % sm::kSlotBytes == 4096);
  CHECK(r.f.st.cleanInits == 3 && r.f.st.cleanSkips == 14);
  q.offset = UINT64_MAX - 63;
  CHECK(r.f.request(q, true) == kPianoDpuFlipSize && r.f.st.cleanSkips == 14);

  c.cacheMode = 0x700;
  CHECK(show(c) == kPianoDpuFlipShown && reason(CleanReason::mode) == 1);
  c.cacheMode = 0;
  CHECK(show(c) == kPianoDpuFlipShown && reason(CleanReason::unknownMode) == 1);
  c.cacheMode = kSurfaceWriteCombined;
  CHECK(show(c, false) == kPianoDpuFlipShown && reason(CleanReason::handoff) == 1);
  CHECK(show(c) == kPianoDpuFlipShown && r.f.st.cleanInits == 4 && r.hw.walks == 4 && !r.f.st.cleanRenewed);

  // No generation (the memory is no VM object's, or is being changed): this flip's range, no walk, nothing remembered.
  const uint64_t generation = c.generation;
  c.generation = 0;
  for (int i = 1; i <= 2; ++i) {
    r.hw.cleanEvents.clear();
    CHECK(show(c) == kPianoDpuFlipShown && reason(CleanReason::generation) == unsigned(i) && r.hw.cleanBytes == pixels);
    CHECK((r.hw.cleanEvents == std::vector<std::string>{"clean", "barrier"}) && !r.f.cleanEpochs[r.f.slots.shown].known());
  }
  c.generation = generation;
  CHECK(show(c) == kPianoDpuFlipShown && r.f.st.cleanInits == 5 && r.f.st.cleanFull == 5);

  r.hw.failCleanBytes = allocation;   // the required initial clean fails; the scanout-only fallback works
  CHECK(show(d) == kPianoDpuFlipShown && reason(CleanReason::initialClean) == 1);
  CHECK(r.f.st.cleanFailures == 1 && r.f.st.cleanInits == 5 && r.f.st.cleanFull == 6);
  r.hw.failCleanBytes = UINT64_MAX;
  CHECK(show(e) == kPianoDpuFlipClean && r.f.st.cleanFailures == 3);
  CHECK(r.f.slots.slot[r.f.slots.shown].key == &d && r.f.st.cleanSkips == 14);
  CHECK(a.refs == 0 && r.f.st.evictions == 1);
  r.hw.failCleanBytes = 0;
  CHECK(show(e) == kPianoDpuFlipShown && r.f.st.cleanInits == 6);
  CHECK(show(a) == kPianoDpuFlipShown && r.f.st.cleanInits == 7 && a.refs == 1);
  q = req(&a);
  q.memory = &q;   // new descriptor for the same surface identity
  CHECK(r.f.request(q, true) == kPianoDpuFlipShown && r.f.st.cleanInits == 8 && a.refs == 2);
  CHECK(show(a) == kPianoDpuFlipShown && r.f.st.cleanInits == 9);

  e.mapFails = true;
  q = req(&e);
  q.memory = &q;
  CHECK(r.f.request(q, true) == kPianoDpuFlipMemory && r.f.st.cleanInits == 9);
  // The failed replacement invalidated e's old epoch. Initialize it again before testing a failed skip.
  CHECK(show(e) == kPianoDpuFlipShown && r.f.st.cleanInits == 10);
  r.dpu.latchNever = true;
  // A successful acquisition clean preceding a failed latch is a pass, but never a shown initialization.
  CHECK(show(c) == kPianoDpuFlipLatch && r.f.st.cleanInits == 10 && r.f.st.cleanSkips == 14 && r.f.st.cleanFull == 6);
  CHECK(r.f.st.flips + r.f.st.reshows == r.f.st.cleanInits + r.f.st.cleanSkips + r.f.st.cleanFull);
}

// The attributes of a displayed surface change under its window. Each change: the pages read once and the whole backing cleaned once,
// at the surface's next flip; then nothing again.
static void testCleanGeneration()
{
  constexpr uint64_t pixels = 2136ull * 12800, allocation = pixels + 8192;
  FakeSurface a(0x8d0000000ull, allocation), b(0x8e0000000ull, allocation);
  Rig r;
  CHECK(r.ready());
  const auto show = [&](FakeSurface &surface) {
    auto q = req(&surface);
    CHECK(r.f.request(q, true) == kPianoDpuFlipShown);
  };
  const auto turns = [&](unsigned n) {
    for (unsigned i = 0; i < n; ++i) {
      show(a);
      show(b);
    }
  };
  turns(10);
  CHECK(r.hw.walks == 2 && r.f.st.cleans == 2 && r.f.st.cleanSkips == 18);

  // Each writer the kernel has, as this driver sees it: one value for each change, whatever number of pages it touched.
  uint64_t renewed = 0;
  const auto changed = [&](FakeSurface &surface, bool pagesWc) {
    const auto walks = r.hw.walks;
    const auto cleans = r.f.st.cleans, inits = r.f.st.cleanInits, skips = r.f.st.cleanSkips;
    r.hw.cleanBytes = 0;
    show(surface);
    CHECK(r.hw.walks == walks + 1 && r.f.st.cleans == cleans + 1 && r.f.st.cleanInits == inits + 1);
    CHECK(r.hw.cleanOffset == 0 && r.hw.cleanBytes == allocation && r.f.st.cleanRenewed == ++renewed);
    turns(5);
    CHECK(r.hw.walks == walks + 1 && r.f.st.cleans == cleans + 1 + (pagesWc ? 0 : 5) && r.f.st.cleanInits == inits + 1);
    CHECK(r.f.st.cleanSkips == skips + (pagesWc ? 10 : 5));
  };
  a.setCacheable(0, a.pages.size(), true);    // the object rewritten to copyback (vm_object_change_wimg_mode)
  changed(a, false);
  a.setCacheable(0, a.pages.size(), false);   // and back
  changed(a, true);
  b.setCacheable(b.pages.size() - 1, 1, true);   // one page outside the pixels (the per-page setter)
  changed(b, false);
  b.setCacheable(b.pages.size() - 1, 1, false);
  changed(b, true);
  a.setCacheable(100, 3000, false);   // a batch of pages that had the attribute already
  changed(a, true);
  a.setCacheable(0, a.pages.size(), true);    // two changes between two flips of the surface: one walk, one clean
  a.setCacheable(0, a.pages.size(), false);
  changed(a, true);

  // A change during the walk: the flip is shown, the next one of that surface looks again.
  a.setCacheable(0, 16, true);
  a.setCacheable(0, 16, false);
  auto walks = r.hw.walks;
  auto inits = r.f.st.cleanInits;
  r.hw.duringWalk = [&] {
    r.hw.duringWalk = {};
    a.setCacheable(0, 16, true);
  };
  show(a);
  show(b);
  show(a);
  show(b);
  CHECK(r.hw.walks == walks + 2 && r.f.st.cleanInits == inits + 2);
  show(a);
  CHECK(r.hw.walks == walks + 2 && r.f.st.cleanReasons[unsigned(CleanReason::attributes)] == 5 + 5 + 1);
  a.setCacheable(0, 16, false);
  turns(3);
  CHECK(r.f.cleanEpochs[r.f.slots.find(&a, &a.length)].writeCombined);

  // A window given up and taken again by the same surface knows nothing, although the generation is the same.
  walks = r.hw.walks;
  auto q = req(nullptr);
  CHECK(r.f.request(q) == kPianoDpuFlipShown);
  r.f.revert("model done");
  CHECK(!a.refs && !b.refs);
  Rig again;
  CHECK(again.ready());
  q = req(&a);
  CHECK(again.f.request(q, true) == kPianoDpuFlipShown && again.hw.walks == 1 && again.f.st.cleanInits == 1 && !again.f.st.cleanRenewed);
}

// A surface freed and another one made at the same addresses (the surface, its descriptor and its VM object recycled) while the window of the
// first one was already given away: a new window, a new epoch. The generation of a recycled object is a new value too.
static void testCleanRecycledSurface()
{
  constexpr uint64_t bytes = 2136ull * 12800;
  Rig r;
  CHECK(r.ready());
  const auto show = [&](FakeSurface &surface) {
    auto q = req(&surface);
    CHECK(r.f.request(q, true) == kPianoDpuFlipShown);
  };
  alignas(FakeSurface) uint8_t storage[sizeof(FakeSurface)];
  auto *first = new (storage) FakeSurface(0x8d0000000ull, bytes);
  show(*first);
  show(*first);
  const uint64_t old = first->generation;
  CHECK(r.f.st.cleanInits == 1 && r.f.st.cleanSkips == 1);
  FakeSurface others[] = {{0x8e0000000ull, bytes}, {0x8f0000000ull, bytes}, {0x900000000ull, bytes}, {0x910000000ull, bytes}};
  for (auto &other : others) show(other);
  CHECK(!first->refs && r.f.st.evictions == 1);
  first->~FakeSurface();
  auto *second = new (storage) FakeSurface(0x8d0000000ull, bytes);   // the same pages, cacheable this time
  second->setCacheable(0, second->pages.size(), true);
  CHECK(second->generation != old);
  const auto walks = r.hw.walks;
  show(*second);
  CHECK(r.hw.walks == walks + 1 && !r.f.cleanEpochs[r.f.slots.shown].writeCombined);
  show(*second);
  CHECK(r.f.st.cleanReasons[unsigned(CleanReason::attributes)] == 1);
  r.f.revert("model done");
  CHECK(!second->refs);
  second->~FakeSurface();
}

static void testBackingChangesDuringClean()
{
  FakeSurface frame(0x8d0000000ull, 2136ull * 12800);
  Rig r;
  CHECK(r.ready());
  auto q = req(&frame);
  CHECK(r.f.request(q, true) == kPianoDpuFlipShown);
  const int shown = r.f.slots.shown;
  const auto target = r.f.current;

  int replacement;
  q.memory = &replacement;
  r.hw.failBackingCheck = r.hw.backingChecks + 2;
  CHECK(r.f.request(q, true) == kPianoDpuFlipStale);
  const int staged = r.f.slots.find(q.surface, q.memory);
  CHECK(staged >= 0 && staged != shown);
  CHECK(r.f.slots.shown == shown && r.f.slots.pending < 0 && sameTarget(r.f.current, target));
  CHECK(!r.f.cleanEpochs[shown].known() && !r.f.cleanEpochs[staged].known());
  CHECK(frame.refs == 2 && r.f.st.cleanInits == 1 && r.f.st.cleans == 2);
  CHECK(r.f.request(q, true) == kPianoDpuFlipShown && r.f.st.cleanInits == 2 && r.f.st.cleans == 3);
  CHECK(r.f.request(q, true) == kPianoDpuFlipShown && r.f.st.cleanSkips == 1);
}

static void testVariants()
{
  {   // VIG1 by its address (+6400), SRC_XY 0
    Rig r(1);
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2136ull * 13312);
    PianoDpuFlipRequest q = req(&a, 13312);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    CHECK(r.dpu.act(1, kSrc0Addr) == sm::slotIova(0) + 6400 && r.dpu.act(0, kSrc0Addr) == sm::slotIova(0));
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.dpu.act(1, kSrc0Addr) == uint32_t(kSplash) + 6400);
  }
  {   // one DMA pipe, multirect: SRC0 and SRC1, both stride halves, the DMA0 flush bit
    Rig r(2);
    CHECK(r.ready() && r.f.path.count == 1 && r.f.path.rects == 2 && r.f.path.flushMask == (1u << 11) && !r.f.path.alpha);
    FakeSurface a(0x8d0000000ull, 2136ull * 12800);
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    CHECK(r.dpu.act(4, kSrc0Addr) == sm::slotIova(0) && r.dpu.act(4, kSrc1Addr) == sm::slotIova(0) + 6400);
    CHECK(r.dpu.act(4, kYStride0) == (12800u << 16 | 12800u));
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[2] == a.pages[1] + 6400 % 4096);
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.dpu.act(4, kSrc1Addr) == uint32_t(kSplash) + 6400);
  }
  {   // the flush override
    Rig r;
    r.f.cfg.flush = 0x20003;
    CHECK(r.f.startServing(r.s, r.m, false) && r.f.path.flushMask == 0x20003);
  }
  {   // not flippable: command mode, no splash pipe, an RGBA format
    Rig r;
    r.dpu.regs[kMdp + kCtlBase + kCtlTop] |= 1u << 17;
    survey(r.s, [&](uint64_t pa) { return r.dpu.rd(pa); });
    CHECK(!flipPath(r.s, 0).ok);
    Rig q;
    q.dpu.regs[kMdp + kPipes[0].base + kUnpack] = 0x03010002;
    survey(q.s, [&](uint64_t pa) { return q.dpu.rd(pa); });
    CHECK(!flipPath(q.s, 0).ok);
    Rig z;
    z.dpu.regs[kMdp + kPipes[0].base + kSrc0Addr] = 0x10000000;
    z.dpu.regs[kMdp + kPipes[1].base + kSrc0Addr] = 0x10000000;
    survey(z.s, [&](uint64_t pa) { return z.dpu.rd(pa); });
    CHECK(!flipPath(z.s, 0).ok);
  }
  CHECK(rectAddress(6400, Target{0x10000000, 13312, true}) == 0x10000000 + 6400);
  CHECK(rectAddress(10 * 12800 + 6400, Target{0x10000000, 13312, true}) == 0x10000000 + 10 * 13312 + 6400);
}

static void testSafety()
{
  {   // a flip that never latches: each frame is dropped and counted (flips stay on), the windows an unanswered flush can still
      // reach stay held (then no window is left for a frame: refused like the drops), and the 8th in a row gives flips up: its
      // own flush to the boot framebuffer does not latch either (windows and translation stay), off for the boot
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800), c(0x8d4000000ull, 2136ull * 12800),
               d(0x8e4000000ull, 2136ull * 12800), e(0x8d8000000ull, 2136ull * 12800);
    FakeSurface *frames[] = {&a, &b, &c, &d, &e, &e, &e, &e};
    r.dpu.latchNever = true;
    for (unsigned i = 0; i < 7; ++i) {
      PianoDpuFlipRequest q = req(frames[i]);
      CHECK(r.f.request(q) == (i < 4 ? kPianoDpuFlipLatch : kPianoDpuFlipSlots) && r.f.state == State::ready && !r.f.suspended() &&
            r.f.rec.streak == i + 1);
    }
    CHECK(r.f.st.dropped == 4 && r.f.st.settled == 0 && r.f.st.unsettled == 4 && r.f.rec.held == 0xfu);
    CHECK(a.refs == 1 && b.refs == 1 && c.refs == 1 && d.refs == 1 && !e.refs);   // nothing let go while a flush may reach it
    CHECK(r.hw.said("recovery: dropped: a flip did not latch") && r.hw.said("every window is held by flushes that did not latch"));
    PianoDpuFlipRequest q = req(&e);
    CHECK(r.f.request(q) == kPianoDpuFlipOff && r.f.state == State::failed);
    CHECK(r.hw.said("did NOT latch") && r.f.smmuOn && a.refs == 1);   // the pipe may fetch window 0: nothing let go
    CHECK(r.hw.said("revert: the boot framebuffer did NOT latch"));
    q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipOff);
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
  }
  {   // a missed latch whose settle latches (the timeout shorter than a frame): the frame is dropped, the one before it stays on
      // the panel, flips stay on and the next flip is served as any other
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    r.f.cfg.latchMs = 5;   // shorter than a frame: this flush misses, the settle's lands inside its 5 ms...
    q = req(&b);
    const uint32_t res = r.f.request(q);
    CHECK(res == kPianoDpuFlipLatch && r.f.state == State::ready && r.f.rec.streak == 1 && r.f.rec.held == 0);
    CHECK(r.f.slots.shown == 0 && r.f.st.settled == 1 && a.refs == 1 && r.f.smmuOn);
    r.f.cfg.latchMs = 50;
    q = req(&b);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.rec.streak == 0 && r.f.slots.shown == 1);
  }
  {   // an underrun at a flip: the frame latched and stays on the panel; counted, and the next clean flip ends the streak
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
    r.dpu.underrunNext = true;
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.state == State::ready && a.refs == 1 && r.f.smmuOn);
    CHECK(r.f.st.underrunFrames == 1 && r.f.rec.streak == 1 && r.f.slots.shown == 0 && r.hw.said("flip: underrun"));
    q = req(&b);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.rec.streak == 0 && r.f.st.underrunFrames == 1);
  }
  {   // the watch: an underrun the handler cleared (sticky bits) is counted, the surface stays; a clean check ends the streak of
      // checks, a second one in a row with an underrun gives flips up (copies until a flip latches again, not off for the boot)
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2136ull * 12800);
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    r.hw.sticky |= 1u << 28;
    r.f.watch();
    CHECK(r.f.state == State::ready && !r.f.suspended() && r.f.watchUnderruns == 1 && r.f.st.cleanUnderruns == 1);
    CHECK(r.f.st.underrunFrames == 1 && a.refs == 1 && r.hw.said("underrun"));
    r.f.watch();
    CHECK(r.f.watchUnderruns == 0);
    r.hw.sticky |= 1u << 28;
    r.f.watch();
    r.hw.sticky |= 1u << 28;
    r.f.watch();
    CHECK(r.f.suspended() && r.f.state == State::ready && !a.refs && r.f.smmuOn && r.hw.said("recovery: gave up flips"));
    CHECK(!r.f.watching());
  }
}

static PianoDpuDirectRequest directRequest(Rig &r, FakeSurface *target);
static bool faultPending(Rig &r) { return r.smmu.rd(r.smmu.cb() + sm::kFsr) & sm::kFsrFaults; }
static bool readyCursor(Rig &r, bool firmware);
static PianoDpuCursorRequest cursorReq(FakeSurface *glyph, int32_t x, int32_t y);

// The display engine takes no flush until the request wrote `target` flushes in all (DpuFlip.h's Recovery: a storm that ends in a
// give-up whose own flush to the boot framebuffer must latch). The hook clears with r.hw.beforeFrame = {}.
static void stallUntil(Rig &r, unsigned target)
{
  r.dpu.latchNever = true;
  r.hw.beforeFrame = [target, &r] { r.dpu.latchNever = r.dpu.flushWrites < target; };
}

// A storm of cfg.missStreak drops: one frame shown, then the engine takes nothing. The first three dropped frames each hold a
// window (their settle does not latch either), the ones after find every window held, and the last gives flips up, which latches
// (faultAtGiveUp: that latch's fetch faults instead).
static void storm(Rig &r, unsigned streak, bool faultAtGiveUp = false)
{
  FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800), c(0x8d4000000ull, 2136ull * 12800),
             d(0x8e4000000ull, 2136ull * 12800), e(0x8d8000000ull, 2136ull * 12800);
  FakeSurface *frames[] = {&b, &c, &d, &e, &e, &e, &e, &e};
  PianoDpuFlipRequest q = req(&a);
  CHECK(r.f.request(q) == kPianoDpuFlipShown);
  r.dpu.latchNever = true;
  for (unsigned i = 0; i + 1 < streak; ++i) {
    q = req(frames[i % 8]);
    CHECK(r.f.request(q) == (i < 3 ? kPianoDpuFlipLatch : kPianoDpuFlipSlots) && r.f.state == State::ready && !r.f.suspended());
    CHECK(r.f.rec.streak == i + 1 && a.refs == 1);
  }
  stallUntil(r, r.dpu.flushWrites + 1);   // ... the give-up's flush to the boot framebuffer is taken
  if (faultAtGiveUp) r.smmu.faultAfter = 1;
  q = req(&e);
  CHECK(r.f.request(q) == (faultAtGiveUp ? kPianoDpuFlipOff : kPianoDpuFlipSlots));
  if (faultAtGiveUp) CHECK(r.f.state == State::failed && !r.f.suspended() && !r.f.smmuOn && !r.hw.liveCookies);
  else CHECK(r.f.suspended() && r.f.state == State::ready && r.f.rec.streak == 0);
  r.hw.beforeFrame = {};
  r.dpu.latchNever = false;
}

// Every frame latches, with an underrun: the streak counts them as storm()'s misses, and the last gives flips up. between two of
// them: 0 nothing, 1 a cursor-only update (its own flush latches clean), 2 the frame shown requested again (a reshow: no flush
// goes out). Neither is a flush of the base pipes, so neither ends the streak: the give-up comes at the same frame, with the same
// counts. (A cursor's latch or a reshow used to end the streak: underrunning frames then stayed for as long as the cursor moved.)
static void underrunStorm(Rig &r, unsigned streak, unsigned between)
{
  using R = PianoDpuCursorResult;
  FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800), c(0x8d4000000ull, 2136ull * 12800),
             d(0x8e4000000ull, 2136ull * 12800);
  FakeSurface *frames[] = {&a, &b, &c, &d};
  FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536);
  if (between == 1) {
    CHECK(readyCursor(r, false));
    auto show = cursorReq(&glyph, 100, 100);
    CHECK(r.f.requestCursor(show) == R::shown);
  } else {
    CHECK(r.ready());
  }
  for (unsigned i = 0; i < streak; ++i) {
    if (i && between == 1) {
      auto move = cursorReq(&glyph, 100 + int32_t(i), 100);
      const unsigned flushes = r.dpu.flushWrites;
      CHECK(r.f.requestCursor(move) == R::shown && move.moved && r.dpu.flushWrites == flushes + 1);
    }
    if (i && between == 2) {
      PianoDpuFlipRequest again = req(frames[(i - 1) % 4]);
      const unsigned flushes = r.dpu.flushWrites;
      CHECK(r.f.request(again) == kPianoDpuFlipShown && r.dpu.flushWrites == flushes);   // a reshow: nothing to latch
    }
    CHECK(r.f.rec.streak == i && !r.f.suspended());   // what came between the two frames ended nothing
    r.dpu.underrunNext = true;
    PianoDpuFlipRequest q = req(frames[i % 4]);
    const bool last = i + 1 == streak;   // the frames before the last stay on the panel (Shown); the last is refused with the give-up
    CHECK(r.f.request(q) == (last ? kPianoDpuFlipUnderrun : kPianoDpuFlipShown) && r.f.state == State::ready &&
          r.f.st.underrunFrames == i + 1);
    CHECK(r.f.suspended() == last && r.f.rec.streak == (last ? 0u : i + 1) && r.f.rec.gaveUp == (last ? 1u : 0u));
  }
  CHECK(r.f.st.reshows == (between == 2 ? streak - 1 : 0u) && r.f.st.dropped == 0 && r.f.st.gaveUps == 1);
  CHECK(r.f.smmuOn && r.f.slots.shown == -1 && r.f.rec.held == 0 && r.f.rec.cursorHeld == -1 && !r.hw.liveCookies);
  CHECK(!a.refs && !b.refs && !c.refs && !d.refs && !glyph.refs && r.hw.said("recovery: gave up flips (1)") && !r.hw.said("revert:"));
}

static void testRecovery()
{
  {   // the policy alone: a streak ages out of its window, a limit below 1 is 1, the re-arm's quiet time doubles five times
    Recovery x;
    for (unsigned i = 0; i < 7; ++i) CHECK(!trouble(x, i * 100000, 8, 2000));
    CHECK(trouble(x, 700000, 8, 2000) && x.streak == 8);
    CHECK(!trouble(x, 9000000, 8, 2000) && x.streak == 1);   // 8 s later: a new streak
    CHECK(!trouble(x, 9200000, 8, 2000) && x.streak == 2);   // within 2 s of that one's first
    CHECK(!trouble(x, 13000000, 8, 2000) && x.streak == 1);  // 4 s after it: another
    CHECK(!trouble(x, 13000000 + 2000000, 8, 2000) && x.streak == 2);   // exactly the window later is still the same streak
    CHECK(!trouble(x, 13000000 + 2000001, 8, 2000) && x.streak == 1);    // one microsecond more: the next
    Recovery y;
    CHECK(trouble(y, 0, 0, 0) && y.streak == 1);
    CHECK(rearmWaitUs(1000, 0) == 1000000 && rearmWaitUs(1000, 1) == 2000000 && rearmWaitUs(1000, 3) == 8000000 &&
          rearmWaitUs(1000, 5) == 32000000 && rearmWaitUs(1000, 9) == 32000000);
    CHECK(!x.suspended());
  }
  {   // the window follows the latch timeout (piano-dpu-latch up to 500 ms: a drop takes up to a second): the storm still gives
      // up; drops further apart than the window are not a storm
    Rig r;
    r.f.cfg.latchMs = 500;
    CHECK(r.ready() && r.f.missWindowMs() == 8500);
    storm(r, 8);
    CHECK(r.f.suspended() && r.f.state == State::ready && r.f.rec.gaveUp == 1);
    Rig slow;
    CHECK(slow.ready() && slow.f.missWindowMs() == 2000);
    slow.f.cfg.missStreak = 3;
    FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800), c(0x8d4000000ull, 2136ull * 12800);
    FakeSurface *frames[] = {&a, &b, &c};
    slow.dpu.latchNever = true;
    for (unsigned i = 0; i < 3; ++i) {
      PianoDpuFlipRequest q = req(frames[i]);
      CHECK(slow.f.request(q) == kPianoDpuFlipLatch && slow.f.rec.streak == 1 && !slow.f.suspended());
      CHECK(slow.f.state == State::ready);
      slow.hw.advance(3000000);
    }
    slow.dpu.latchNever = false;
    slow.f.revert("model done");
    CHECK(!a.refs && !b.refs && !c.refs);
  }
  {   // one missed latch (the engine takes no flush for a while): the frame is dropped, the frame before it settles again on the
      // registers, flips stay on, the next flip is shown, and the summary says so
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    r.dpu.stallFrames = 8;   // longer than the latch timeout; the settle's flush lands after it
    q = req(&b);
    CHECK(r.f.request(q) == kPianoDpuFlipLatch && r.f.state == State::ready && r.f.rec.streak == 1);
    CHECK(r.f.st.dropped == 1 && r.f.st.cursorDrops == 0 && r.f.st.settled == 1 && r.f.st.unsettled == 0);
    CHECK(r.f.rec.held == 0 && r.f.slots.shown == 0 && r.f.slots.pending == -1 && r.f.smmuOn && !r.f.quarantined());
    CHECK(a.refs == 1 && b.refs == 1 && r.hw.said("recovery: dropped: a flip did not latch") && !r.hw.said("revert:"));
    r.hw.advance(9000);
    CHECK(r.dpu.act(0, kSrc0Addr) == sm::slotIova(0) && r.dpu.act(1, kSrc0Addr) == sm::slotIova(0));   // a, both pipes
    CHECK(r.dpu.lastFetch.size() == 4 && !r.f.fsr());
    q = req(&b);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.rec.streak == 0 && r.f.slots.shown == 1);
    r.f.summary(true);
    CHECK(r.hw.said("recovery: dropped 1 frames (cursor 0), underrun 0 frames stayed, settled 1 unsettled 0; gave up 0, re-armed 0; "
                    "serving") && r.hw.said("state serving"));
  }
  {   // the settle does not latch either: the dropped window stays held with the shown one; the registers hold the frame shown, so
      // once frames flow that is what the panel takes; the next flip back to the boot framebuffer (the caller copied the frame)
      // latches and only then is a window releasable
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800), c(0x8d4000000ull, 2136ull * 12800);
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    r.dpu.latchNever = true;
    q = req(&b);
    CHECK(r.f.request(q) == kPianoDpuFlipLatch && r.f.state == State::ready && r.f.rec.streak == 1 && r.f.rec.held == 2);
    CHECK(r.f.st.unsettled == 1 && r.f.slots.shown == 0 && r.f.slots.pending == 1 && a.refs == 1 && b.refs == 1);
    CHECK(r.f.slots.victim(r.f.rec.held) != 1);
    r.dpu.latchNever = false;
    r.hw.advance(9000);   // frames flow: the settle's program is what the panel takes
    CHECK(r.dpu.act(0, kSrc0Addr) == sm::slotIova(0) && r.dpu.act(1, kSrc0Addr) == sm::slotIova(0) && !r.f.fsr());
    CHECK(r.f.rec.held == 2 && b.refs == 1);   // software has not seen that latch yet: still held
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.rec.held == 0 && r.f.rec.streak == 0);
    CHECK(r.f.slots.shown == -1 && r.f.slots.pending == -1 && sameTarget(r.f.current, Target{}));
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch[0] == kSplash && !r.f.fsr());
    q = req(&c);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    r.f.revert("model done");
    CHECK(!a.refs && !b.refs && !c.refs && !r.hw.liveCookies);
  }
  {   // the settle's program is not taken as written: the flip's flush is not taken, and the cursor shown that the settle puts
      // back has its position word refused by the registers. The registers are then not what software shows and cannot be put
      // back: the memory safety's (the boot framebuffer back, off for the boot), not a drop that leaves flips on
    Rig r;
    CHECK(readyCursor(r, false));
    FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
    FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536);
    auto show = cursorReq(&glyph, 100, 100);
    CHECK(r.f.requestCursor(show) == PianoDpuCursorResult::shown);
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.rec.streak == 0);
    const unsigned flushes = r.dpu.flushWrites;
    r.hw.beforeFrame = [&] {
      // the flip's own flush is never taken, the settle's (or the revert's) is
      r.dpu.latchNever = r.dpu.flushWrites < flushes + 2;
      if (r.dpu.flushWrites == flushes + 1) r.dpu.ignoredWriteOnce = overlay::kCursorSspp + kOutXy;   // armed while the flip waits
    };
    PianoDpuCursorRequest withFrame = cursorReq(&glyph, 1701, 100);
    withFrame.flipFrame = true;
    withFrame.frame = req(&b);
    CHECK(r.f.requestCursor(withFrame) == PianoDpuCursorResult::latch && r.f.state == State::failed && !r.f.smmuOn);
    CHECK(r.f.st.dropped == 1 && r.f.st.unsettled == 1 && r.f.rec.held == 0 && r.f.rec.cursorHeld == -1 && !r.f.quarantined());
    CHECK(r.hw.said("recovery: dropped: a flip did not latch") && r.hw.said("did not read back") && r.hw.said("revert: done") &&
          !r.hw.said("NOT settled"));
    CHECK(!a.refs && !b.refs && !glyph.refs && !r.hw.liveCookies);
    r.hw.beforeFrame = {};
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch[0] == kSplash && !r.f.fsr() && !r.f.watching());
  }
  {   // a storm: eight drops in a row give flips up (the give-up's own flush latches): the boot framebuffer back, the windows
      // released, the translation left as it is, copies; nothing before "B1b off for the boot". A flip before the quiet time
      // is refused; the one after it latches and takes flips back
    Rig r;
    CHECK(r.ready());
    storm(r, 8);
    CHECK(r.f.rec.gaveUp == 1 && r.f.rec.streak == 0 && r.f.st.gaveUps == 1 && r.f.st.dropped == 3 && r.f.rec.held == 0);
    CHECK(r.f.st.settled == 0 && r.f.st.unsettled == 3);
    CHECK(r.f.smmuOn && r.f.slots.shown == -1 && r.f.slots.pending == -1 && sameTarget(r.f.current, Target{}));
    CHECK(!r.hw.liveCookies && !r.f.watching() && !r.f.quarantined());
    CHECK(r.hw.said("recovery: gave up flips (1)") && r.hw.said("copies until a flip latches again"));
    CHECK(!r.hw.said("B1b off for the boot") && !r.hw.said("revert:"));
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch[0] == kSplash && !r.f.fsr());
    PianoDpuFlipRequest q = req(nullptr);
    r.f.summary(true);
    CHECK(r.hw.said("state gave up (copies until a flip latches again)") && r.hw.said("re-armed 0; suspended, re-arm tries spent 0"));
    FakeSurface a(0x8d0000000ull, 2136ull * 12800);
    q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipOff && r.f.suspended());
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    r.f.cfg.scaler = r.f.cfg.directScanout = true;
    auto scale = req(nullptr);
    scale.version = kPianoDpuScaleVersion;
    CHECK(r.f.requestScale(scale, false) == kPianoDpuFlipOff);
    auto direct = directRequest(r, &a);
    CHECK(r.f.requestDirect(direct) == kPianoDpuFlipOff);
    r.hw.advance(990000);   // 999 ms since the give-up
    q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipOff && r.f.suspended());
    r.hw.advance(2000);
    q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && !r.f.suspended() && r.f.state == State::ready);
    CHECK(r.f.st.rearmed == 1 && r.f.rec.streak == 0 && r.f.slots.shown == 0 && r.f.rec.gaveUp == 1);
    CHECK(r.hw.said("recovery: flips back") && !r.f.fsr());
  }
  {   // a memory fault while a give-up puts the boot framebuffer back is the memory fault it is anywhere else: off for the boot,
      // the translation back as found
    Rig r;
    CHECK(r.ready());
    storm(r, 8, true);
    CHECK(r.f.rec.gaveUp == 1 && r.f.rec.held == 0);
    CHECK(r.hw.said("an SMMU fault at the give-up's flush") && r.hw.said("revert: done") && !r.hw.said("copies until a flip"));
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch[0] == kSplash && r.smmu.onlyBankWrites());
  }
  {   // the engine stays dead after a give-up: each re-arm flip after its quiet time drops (1 s, then 2 s, then 4 s); the third
      // ends flips for the boot
    Rig r;
    CHECK(r.ready());
    storm(r, 8);
    r.dpu.latchNever = true;
    for (unsigned i = 0; i < 3; ++i) {
      r.hw.advance(rearmWaitUs(1000, i) - 1);
      FakeSurface a(0x8d0000000ull, 2136ull * 12800);
      PianoDpuFlipRequest q = req(&a);
      CHECK(r.f.request(q) == kPianoDpuFlipOff && r.f.rec.probes == i);
      r.hw.advance(2);
      q = req(&a);
      CHECK(r.f.request(q) == (i < 2 ? kPianoDpuFlipLatch : kPianoDpuFlipOff) && r.f.rec.probes == i + 1);
      CHECK(r.f.state == (i < 2 ? State::ready : State::failed));
    }
    CHECK(r.hw.said("re-arm flip did not latch either (3 tries)") && r.hw.said("B1b off for the boot") && r.f.smmuOn);
    r.hw.beforeFrame = {};
  }
  {   // bounded: three give-ups of a boot are taken back, the fourth is the last (the revert: translation back as found)
    Rig r;
    CHECK(r.ready());
    r.f.cfg.missStreak = 2;
    r.f.cfg.rearmMs = 10;
    FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800), c(0x8d4000000ull, 2136ull * 12800);
    for (unsigned gaveUp = 0; gaveUp < 4; ++gaveUp) {
      PianoDpuFlipRequest q = req(&a);
      CHECK(r.f.request(q) == kPianoDpuFlipShown && !r.f.suspended() && r.f.rec.gaveUp == gaveUp);
      stallUntil(r, r.dpu.flushWrites + 2);
      q = req(&b);
      CHECK(r.f.request(q) == kPianoDpuFlipLatch && r.f.rec.streak == 1);
      stallUntil(r, r.dpu.flushWrites + 3);
      q = req(&c);
      if (gaveUp < 3) {
        CHECK(r.f.request(q) == kPianoDpuFlipLatch && r.f.suspended() && r.f.state == State::ready && r.f.rec.gaveUp == gaveUp + 1);
        CHECK(r.f.smmuOn && r.f.st.rearmed == gaveUp);
      } else {
        CHECK(r.f.request(q) == kPianoDpuFlipOff && r.f.state == State::failed && !r.f.suspended() && r.f.rec.gaveUp == 3);
        CHECK(!r.f.smmuOn && r.hw.said("the boot's last give-up") && r.hw.said("revert: done"));
      }
      r.hw.beforeFrame = {};
      r.dpu.latchNever = false;
      r.hw.advance(20000);
    }
    CHECK(!a.refs && !b.refs && !c.refs && !r.hw.liveCookies && r.f.st.rearmed == 3);
  }
  {   // the flip back to the boot framebuffer: a first miss is tried once more at once (the caller holds the boot framebuffer as
      // shown whatever the answer), so one is lateness and two are a drop; a storm of them gives flips up and the request stands
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2136ull * 12800);
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    r.dpu.latchNever = true;
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipLatch && r.f.state == State::ready && r.f.rec.streak == 1 && r.f.slots.shown == 0);
    // the caller holds the boot framebuffer as shown (current), the pipes until a frame start the window shown
    CHECK(r.hw.said("the flip back to the boot framebuffer did not latch") && !r.f.current.surface && r.f.slots.shown == 0);
    r.dpu.latchNever = false;
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.rec.streak == 0 && r.f.slots.shown == -1);
    q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    stallUntil(r, r.dpu.flushWrites + 2);
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.rec.streak == 1 && r.f.slots.shown == -1);
    CHECK(r.hw.said("the flip back to the boot framebuffer was late"));
    r.hw.beforeFrame = {};
    r.f.cfg.missStreak = 3;
    q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.rec.streak == 0);
    r.dpu.latchNever = true;   // two flushes not taken: a drop
    for (unsigned i = 0; i < 2; ++i) {
      q = req(nullptr);
      CHECK(r.f.request(q) == kPianoDpuFlipLatch && r.f.rec.streak == i + 1 && r.f.slots.shown == 0);
    }
    stallUntil(r, r.dpu.flushWrites + 3);   // two not taken, the give-up's taken
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.suspended() && r.f.slots.shown == -1 && !a.refs);
    r.hw.beforeFrame = {};
  }
  {   // that flip did not latch twice: the registers hold the boot framebuffer's program and the pipes, until a frame start takes
      // it, the frame shown. The caller holds the boot framebuffer as shown (current), so the next flip of that same surface is
      // a flush (it was a reshow: Shown with nothing written, the panel a frame behind), and the settle of a later drop writes the
      // boot framebuffer's program, never the frame that was on the panel before
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800), c(0x8d4000000ull, 2136ull * 12800);
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.slots.shown == 0);
    r.dpu.latchNever = true;
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipLatch && r.f.rec.streak == 1 && r.f.slots.shown == 0 && !r.f.current.surface);
    // a frame start takes the pending program: the boot framebuffer is on the panel. Software has not seen that latch: the
    // window stays the one shown to it (never a victim), and the surface's next flip is a flush
    r.dpu.latchNever = false;
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch[0] == kSplash && r.f.slots.shown == 0 && r.f.slots.victim(r.f.rec.held) != 0 && a.refs == 1);
    unsigned flushes = r.dpu.flushWrites;
    q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.dpu.flushWrites == flushes + 1 && r.f.st.reshows == 0 && r.f.rec.streak == 0);
    CHECK(r.f.slots.shown == 0);
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch[0] == a.pages[0] && r.dpu.act(0, kSrc0Addr) == sm::slotIova(0) && !r.f.fsr());
    // once more, with no frame start in between: the flip's program goes over the pending one, and a frame start shows the surface
    r.dpu.latchNever = true;
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipLatch && r.f.rec.streak == 1);
    r.dpu.latchNever = false;
    flushes = r.dpu.flushWrites;
    q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.dpu.flushWrites == flushes + 1 && r.f.rec.streak == 0);
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch[0] == a.pages[0] && !r.f.fsr());
    // another surface after it is a flush as any other, and leaves nothing pending
    q = req(&b);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.slots.shown == 1);
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch[0] == b.pages[0]);
    // a flip back that does not latch, then a frame flip that does not either: its settle puts the boot framebuffer's program
    // back (not b's); once it latches nothing is shown
    r.dpu.latchNever = true;
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipLatch && r.f.rec.streak == 1);
    r.dpu.latchNever = false;
    r.f.cfg.missStreak = 4;
    stallUntil(r, r.dpu.flushWrites + 2);   // the frame's flush is not taken, the settle's is
    q = req(&c);
    CHECK(r.f.request(q) == kPianoDpuFlipLatch && r.f.rec.streak == 2 && r.f.st.settled == 1 && r.f.rec.held == 0);
    CHECK(!r.f.current.surface && r.f.slots.shown == -1 && r.f.slots.pending == -1);
    r.hw.beforeFrame = {};
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch[0] == kSplash && !r.f.fsr());
    q = req(&c);   // and c is flipped as any other frame: nothing of the pending program is left to take its place
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.slots.shown == 2);
    r.hw.advance(9000);
    CHECK(r.dpu.lastFetch[0] == c.pages[0] && !r.f.fsr());
    r.f.revert("model done");
    CHECK(!a.refs && !b.refs && !c.refs && !r.hw.liveCookies);
  }
  {   // eight frames that each latch with an underrun give flips up at the eighth, with a cursor moving between them or the frame
      // shown requested again, exactly as with nothing between them
    for (unsigned between : {0u, 1u, 2u}) {
      Rig r;
      underrunStorm(r, 8, between);
    }
  }
  {   // the watch's streak the same way: an underrun at one check, a cursor move (its latch clean), an underrun at the next check:
      // that is the second in a row, and flips are given up
    Rig r;
    CHECK(readyCursor(r, false));
    FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536), a(0x8d0000000ull, 2136ull * 12800);
    auto move = cursorReq(&glyph, 100, 100);
    CHECK(r.f.requestCursor(move) == PianoDpuCursorResult::shown);
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.watching());
    r.dpu.status |= 1u << 26;
    r.f.watch();
    CHECK(r.f.watchUnderruns == 1 && !r.f.suspended() && a.refs == 1 && glyph.refs == 1);
    move = cursorReq(&glyph, 1701, 100);
    CHECK(r.f.requestCursor(move) == PianoDpuCursorResult::shown && move.flushed && r.f.watchUnderruns == 1);
    r.dpu.status |= 1u << 26;
    r.f.watch();
    CHECK(r.f.suspended() && r.f.state == State::ready && r.f.smmuOn && !a.refs && !glyph.refs && !r.hw.liveCookies);
    CHECK(r.hw.said("recovery: gave up flips (1)") && !r.hw.said("revert:"));
  }
  std::puts("PianoDpu recovery: policy, single miss, storm, give-up, re-arm, bounded re-arms, boot framebuffer");
}

static void testRecoveryOwnership()
{
  // What a flush that did not latch can still reach is never released early. The model's frame start between two words of the
  // settle leaves one pipe on the dropped frame's window (a frame start never finds a whole program): that window is held, never a
  // victim, never let go, and every fetch of it translates until a latch has taken the settle.
  Rig r;
  CHECK(r.ready());
  FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800), c(0x8d4000000ull, 2136ull * 12800),
             d(0x8e4000000ull, 2136ull * 12800), e(0x8d8000000ull, 2136ull * 12800);
  PianoDpuFlipRequest q = req(&a);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.slots.shown == 0);
  r.dpu.latchNever = true;
  r.dpu.latchAtWrite = 9;   // the settle's fourth word: pipe 0 is back on the frame shown, pipe 1 still on the dropped one
  q = req(&b);
  CHECK(r.f.request(q) == kPianoDpuFlipLatch && r.f.state == State::ready && r.f.rec.held == 2 && r.f.st.unsettled == 1);
  CHECK(r.dpu.latchAtWrite == -1 && r.f.slots.shown == 0 && r.f.slots.pending == 1);
  CHECK(r.dpu.act(0, kSrc0Addr) == sm::slotIova(0) && r.dpu.act(1, kSrc0Addr) == sm::slotIova(1));
  r.hw.advance(9000);
  CHECK(r.dpu.lastFetch.size() == 4 && !r.f.fsr());
  bool dropped = false;
  for (uint32_t iova : r.dpu.fetchIova) dropped |= iova >= sm::slotIova(1) && iova < sm::slotIova(2);
  CHECK(dropped);   // the panel fetches the dropped frame's window: it has to stay mapped
  // More frames while the engine takes nothing: windows 2 and 3, then none (b's is held, not free).
  q = req(&c);
  CHECK(r.f.request(q) == kPianoDpuFlipLatch && r.f.rec.held == 0x6);
  q = req(&d);
  CHECK(r.f.request(q) == kPianoDpuFlipLatch && r.f.rec.held == 0xe);
  q = req(&e);
  CHECK(r.f.request(q) == kPianoDpuFlipSlots && r.f.slots.victim(r.f.rec.held) == -1 && !e.refs);
  CHECK(a.refs == 1 && b.refs == 1 && c.refs == 1 && d.refs == 1 && r.hw.liveCookies == 4);
  // The engine takes flushes again: the settle's program (the frame shown) latches by itself; software sees that at its next
  // latch, and only then is a held window anybody's victim.
  r.dpu.latchNever = false;
  r.hw.advance(9000);
  CHECK(r.dpu.act(0, kSrc0Addr) == sm::slotIova(0) && r.dpu.act(1, kSrc0Addr) == sm::slotIova(0) && !r.f.fsr());
  CHECK(r.f.rec.held == 0xe && b.refs == 1);
  q = req(nullptr);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.rec.held == 0 && b.refs == 1);
  r.hw.advance(9000);
  CHECK(r.dpu.lastFetch[0] == kSplash && !r.f.fsr());
  // Least recently used first: a, then b (only now), while c and d are still cached.
  FakeSurface f(0x8e8000000ull, 2136ull * 12800), g(0x8ec000000ull, 2136ull * 12800);
  q = req(&f);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && a.refs == 0 && b.refs == 1);
  q = req(&g);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && b.refs == 0 && c.refs == 1 && d.refs == 1);
  CHECK(!(r.smmu.regs[r.smmu.cb() + sm::kFsr] & sm::kFsrFaults));   // no fetch ever reached an unmapped page
  r.f.revert("model done");
  CHECK(!c.refs && !d.refs && !e.refs && !f.refs && !g.refs && !r.hw.liveCookies);
  std::puts("PianoDpu recovery: a window a pending flush can reach is held until a latch takes it");
}

static void testIrq()
{
  DpuModel d;
  auto rd = [&](uint64_t pa) { return d.rd(pa); };
  auto wr = [&](uint64_t pa, uint32_t v) { d.wr(pa, v); };
  CHECK(serviceIrq(rd, wr) == 0);                         // nothing pending: a stray
  d.status = kVsyncIntf1 | 1u << 29;
  CHECK(serviceIrq(rd, wr) == 0);                         // pending but not enabled: the line is low, a stray
  d.en = kVsyncIntf1;
  CHECK(serviceIrq(rd, wr) == kVsyncIntf1 && d.status == 1u << 29);   // ours cleared, the rest kept
  d.mdssOther = 1u << 4;
  CHECK(serviceIrq(rd, wr) == 0);                         // DSI0's: not the DPU's
  for (const uint64_t closedAt : {kMdss + kMdssIntrStatus, kMdp + kTopIntrStatus, kMdp + kTopIntrEn}) {
    d.status = d.en = kVsyncIntf1;
    CHECK(serviceIrq([&](uint64_t pa) { return pa == closedAt ? UINT32_MAX : rd(pa); }, wr) == 0);
    CHECK(d.status == kVsyncIntf1);
  }
  // Interrupts that never come: three misses, then polled; the flips still latch.
  Rig r;
  CHECK(r.ready());
  r.hw.deliver = false;
  FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
  PianoDpuFlipRequest q = req(&a);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && q.latchUs < 11000);
  for (int i = 0; i < 4 && r.hw.irqLive(); ++i) {
    q = req(i & 1 ? &a : &b);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
  }
  CHECK(!r.hw.irqLive());
  q = req(&a);
  CHECK(r.f.request(q) == kPianoDpuFlipShown);
}

static void testSlowVsyncIrq()
{
  Rig r;
  CHECK(r.ready());
  r.hw.frameUs = 33333;
  r.hw.nextFrame = r.hw.nowUs() + r.hw.frameUs;
  r.dpu.regs[kMdp + kIntfBase + kIntfStride + kIntfVsyncPeriod] = 576u * 9240u;
  const auto slow = r.f.flushTo(Target{});
  CHECK(slow.ok && slow.irqs == 1 && slow.slices == 1 && r.f.irqWaitTimeouts == 0 && r.hw.irqLive());

  r.hw.deliver = false;
  r.hw.beforeFrame = [&] { --r.dpu.frameCount; };
  for (unsigned i = 0; i < 4; ++i)
    CHECK(r.f.flushTo(Target{}).ok && r.hw.irqLive());
  CHECK(r.f.irqWaitTimeouts == 4 && r.f.irqMissedEdges == 0);

  r.hw.beforeFrame = {};
  for (unsigned i = 0; i < 3; ++i)
    CHECK(r.f.flushTo(Target{}).ok);
  CHECK(r.f.irqWaitTimeouts == 7 && r.f.irqMissedEdges == 3 && !r.hw.irqLive());
  CHECK(r.f.flushTo(Target{}).ok);   // the missing IRQ falls back to polling
  std::puts("PianoDpu slow vsync: one 30 Hz wait, frame-counter-qualified misses and polling fallback");
}

// 2026-11-15 (zcflip1, zcflip-nc1): WindowServer's three frames got windows 0/1/2 at the first flips and kept them (a window is kept
// for the next flip of its surface, also once the boot framebuffer is back). Prepared kIODirectionOut, each was "prepared read only"
// for as long, and NativeGopDisplay's copy of it (a prepare with the memory's own direction) was refused: every copied frame black.
// Now a window prepares with the memory's own direction and only falls back to read-only, so a copy of any flipped surface prepares.
static void testSharedPrepare()
{
  {   // the model: the tablet's failure, and the rule's way out of it
    PrepareModel m;
    CHECK(m.prepare(true) && m.readOnly);           // the old window prepare: read-only first
    CHECK(!m.prepare(false) && m.refusals == 1);    // the copy: refused ("prepared read only")
    CHECK(m.prepareShared() == pianoPrepareReadOnly && m.wired == 2);   // the rule: read-only as a fallback
    m.complete();
    m.complete();
    CHECK(m.wired == 0 && !m.readOnly && m.prepare(false) && !m.readOnly);   // the last complete clears the mark
    m.complete();
    PrepareModel locked;
    locked.writable = false;
    CHECK(locked.prepareShared() == pianoPrepareReadOnly && locked.readOnly);   // cannot be written: read-only is all there is
    PrepareModel broken;
    broken.broken = true;
    CHECK(broken.prepareShared() == pianoPrepareNone && broken.wired == 0);   // refused both ways: nothing to complete
  }
  Rig r;
  CHECK(r.ready());
  CHECK(r.hw.said("prepared with its own direction"));
  FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800), c(0x8f0000000ull, 2136ull * 12800);
  for (FakeSurface *s : {&a, &b, &c, &a, &b, &c}) {   // the boot's first frames: each takes a window once, then is shown again
    PianoDpuFlipRequest q = req(s);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    r.hw.advance(9000);
  }
  CHECK(r.f.st.maps == 3 && a.md.wired == 1 && b.md.wired == 1 && c.md.wired == 1);
  CHECK(!a.md.readOnly && !b.md.readOnly && !c.md.readOnly && r.hw.readOnlyPrepares == 0);
  PianoDpuFlipRequest back = req(nullptr);   // a cursor shows: the frame is copied into the boot framebuffer, that goes back on the panel
  CHECK(r.f.request(back) == kPianoDpuFlipShown && r.f.slots.shown == -1);
  CHECK(a.refs == 1 && b.refs == 1 && c.refs == 1);   // the windows keep their surfaces (and their prepares) for the next flips
  for (FakeSurface *s : {&a, &b, &c}) {   // the copy thread's map of each: prepared with the memory's own direction, no refusal
    CHECK(s->md.prepareShared() == pianoPrepareShared && s->md.refusals == 0);
    s->md.complete();
  }
  // The copy had a surface first (its kept map), then the flip: both shared, the copy's map stays good.
  FakeSurface d(0x900000000ull + 0x4000000, 2136ull * 12800);
  CHECK(d.md.prepareShared() == pianoPrepareShared);
  PianoDpuFlipRequest q = req(&d);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && d.md.wired == 2 && !d.md.readOnly && r.hw.readOnlyPrepares == 0);
  d.md.complete();
  // Someone else prepared a surface read-only first: the window falls back to read-only (counted), the flip is shown.
  FakeSurface e(0x910000000ull, 2136ull * 12800);
  CHECK(e.md.prepare(true));
  q = req(&e);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.hw.readOnlyPrepares == 1 && e.md.wired == 2 && e.md.refusals == 1);
  // A surface whose memory cannot be prepared at all: refused as memory, nothing held.
  FakeSurface g(0x920000000ull, 2136ull * 12800);
  g.md.broken = true;
  q = req(&g);
  CHECK(r.f.request(q) == kPianoDpuFlipMemory && g.refs == 0 && g.md.wired == 0 && r.hw.said("not mapped: prepare failed"));
  // An evicted window completed its prepare: each surface is held once per window it has (e also by its other holder).
  CHECK(r.f.st.evictions >= 1);
  for (FakeSurface *s : {&a, &b, &c, &d}) CHECK(s->md.wired == unsigned(s->refs));
  CHECK(e.md.wired == unsigned(e.refs) + 1 && e.refs == 1);
}

static void testCheckSurface()
{
  PianoDpuFlipRequest q = req(nullptr);
  CHECK(checkSurface(q).result == kPianoDpuFlipShown && checkSurface(q).bytes == 2135ull * 12800 + 12800);
  q.rowBytes = 15360;   // the widest row whose 2136 rows still fit a 32 MiB window with the guard
  CHECK(checkSurface(q).result == kPianoDpuFlipShown);
  q.rowBytes = 0xffc0;
  CHECK(checkSurface(q).result == kPianoDpuFlipSize);
  // a raw '&BGA' request (its producer did not normalize it) is still refused by format, so it is copied
  q = req(nullptr);
  q.format = 0x26424741u;
  CHECK(checkSurface(q).result == kPianoDpuFlipFormat);
  // the normalized one ('BGRA' at plane 0's rows, one plane) passes exactly as a plain 'BGRA' frame
  q.format = kFourccBgra;
  q.planes = 1;
  q.rowBytes = 12800;
  CHECK(checkSurface(q).result == kPianoDpuFlipShown);
  q.rowBytes = 3200;   // the top-level row flip4 logged for '&BGA': not a pixel pitch, refused as a stride
  CHECK(checkSurface(q).result == kPianoDpuFlipStride);
  q = req(nullptr);
  q.size = 8;
  CHECK(checkSurface(q).result == kPianoDpuFlipVersionMismatch);
  CHECK(std::strcmp(pianoDpuFlipResultName(kPianoDpuFlipUnderrun), "underrun") == 0 && std::strcmp(pianoDpuFlipResultName(99), "?") == 0);
}


// piano-dpu-cadence's portable part (DpuCadence.h), then the flipper's cadence on the 120 Hz model.
static void testCadence()
{
  Hist h;
  CHECK(h.pct(500) == 0 && h.n == 0);
  for (int i = 0; i < 90; ++i) h.add(8333);
  for (int i = 0; i < 9; ++i) h.add(16666);
  h.add(70000);   // overflow bucket
  CHECK(h.n == 100 && h.maxUs == 70000);
  CHECK(h.pct(500) == 8500 && h.pct(900) == 8500 && h.pct(950) == 16750 && h.pct(990) == 16750 && h.pct(1000) == 70000);
  uint64_t band[6];
  h.bands(band);
  CHECK(band[0] == 90 && band[1] == 0 && band[2] == 9 && band[3] == 0 && band[4] == 0 && band[5] == 1);
  CHECK(h.atMost(9500) == 90 && h.atMost(8250) == 0 && h.atMost(8333) == 90);
  Hist edges;
  for (uint64_t us : {0, 250, 251, 9500, 9501, 50000, 50001}) edges.add(us);
  edges.bands(band);
  CHECK(edges.atMost(250) == 2 && edges.atMost(50000) == 6 && edges.atMost(50001) == 7);
  CHECK(edges.pct(1000) == 50001 && band[0] == 4 && band[1] == 1 && band[5] == 2);
  Hist full;
  full.b[0] = UINT32_MAX;
  full.n = UINT32_MAX;
  full.add(1);
  full.add(UINT64_MAX);
  full.add(251);
  CHECK(full.atMost(250) == UINT32_MAX && full.n == uint64_t(UINT32_MAX) + 2 && full.sumUs == UINT64_MAX);
  CHECK(full.pct(1000) == UINT64_MAX);
  Hist one;
  one.add(12);
  CHECK(one.pct(500) == 250 && one.pct(999) == 250);
  // the flipper: two surfaces in turn, one flip per frame (8333 us), then one flip every 10 ms (each lands a frame later)
  Rig r;
  CHECK(r.ready());
  r.f.cfg.cadenceS = 1;
  FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
  for (int i = 0; i < 120; ++i) {
    PianoDpuFlipRequest q = req(i & 1 ? &b : &a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
  }
  CHECK(r.f.cad.flips + r.f.cad.lines > 0);
  r.f.cadenceReport(true);
  CHECK(r.hw.said("cadence 1:") || r.hw.said("cadence 2:"));
  CHECK(r.hw.said("p50 8500 "));
  CHECK(r.hw.said(" cpu: clean p50 ") && r.hw.said("; arrive p50 "));
  // each line well under the console's 256-byte line ("PianoDpu: " + the note), the run of gpu-hz120-1 lost the tail of a longer one
  for (const std::string &n : r.hw.notes)
    if (n.find("cadence ") != std::string::npos) CHECK(n.size() + 10 < 240);
  for (int i = 0; i < 60; ++i) {
    r.hw.advance(10000);
    PianoDpuFlipRequest q = req(i & 1 ? &b : &a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
  }
  r.f.cadenceReport(true);
  CHECK(r.hw.said("p50 16750 "));
  // the same surface again is not a new frame: counted as shown again
  const uint64_t flips = r.f.cad.flips;
  PianoDpuFlipRequest q = req(r.f.slots.shown == 0 ? &a : &b);
  r.f.request(q);
  CHECK(r.f.cad.flips == flips);
  // off: nothing counted, no line
  Rig off;
  CHECK(off.ready());
  PianoDpuFlipRequest q2 = req(&a);
  off.f.request(q2);
  CHECK(off.f.cad.flips == 0 && !off.hw.said("cadence "));
}

// The flip ring has one record per latched new surface, none for a reshow or a refused flip, nothing without slots.
static void testFlipRing()
{
  Rig r;
  CHECK(r.ready());
  std::vector<flipring::Entry> slots(64);
  r.f.ring.capacity = 64;
  r.f.ring.slots = slots.data();
  FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
  for (int i = 0; i < 40; ++i) {
    r.hw.advance(8333);
    PianoDpuFlipRequest q = req(i & 1 ? &b : &a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
  }
  CHECK(r.f.ring.total == r.f.st.flips && r.f.st.flips == 40);
  flipring::Entry out[64];
  uint64_t first = 0, seen = 0;
  const uint32_t n = r.f.ring.snapshot(out, 64, &first, &seen);
  CHECK(n == 40 && first == 0 && seen == 40);
  for (uint32_t i = 1; i < n; ++i) CHECK(out[i].us > out[i - 1].us);
  // the same surface again is shown again, not recorded; a refused request is not recorded
  PianoDpuFlipRequest again = req(r.f.slots.shown == 0 ? &a : &b);
  CHECK(r.f.request(again) == kPianoDpuFlipShown);
  PianoDpuFlipRequest bad = req(&a);
  bad.width = 0;
  CHECK(r.f.request(bad) != kPianoDpuFlipShown);
  CHECK(r.f.ring.total == 40);
  // off (the default): no slots, nothing recorded
  Rig off;
  CHECK(off.ready());
  PianoDpuFlipRequest q2 = req(&a);
  CHECK(off.f.request(q2) == kPianoDpuFlipShown);
  CHECK(!off.f.ring.on() && off.f.ring.total == 0);
}

static void directCrossbar(Rig &r)
{
  // The inherited split crossbar must match the base-only plan on both mixers.
  const auto base = overlay::makePlan({true, 6});
  for (unsigned i = 0; i < 2; ++i) {
    const uint64_t lm = kMdp + kLmBase + i * kLmStride;
    r.dpu.regs[lm + kLmBgSrcSel] = base.lm[i].bgSource;
    for (unsigned st = 0; st < kLmStages; ++st) {
      const uint64_t reg = lm + lmStage(st);
      const auto &stage = base.lm[i].fg[st];
      r.dpu.regs[reg + kLmFgSrcSel] = stage.source;
      r.dpu.regs[reg + kLmBlendOp] = stage.op;
      r.dpu.regs[reg + kLmConstAlpha] = stage.constAlpha;
    }
    r.dpu.regs[kMdp + kPipes[i].base + kOutXy] = base.base[i].outXY();
  }

  for (unsigned link : {1u, 2u}) {
    const uint64_t intf = kMdp + kIntfBase + link * kIntfStride;
    r.dpu.regs[intf + kIntfHsyncCtl] = 576u << 16;
    r.dpu.regs[intf + kIntfVsyncPeriod] = 576u * 2310u;
    r.dpu.regs[intf + kIntfLineCount] = 100;
    r.dpu.regs[intf + kIntfEn] = 1;
  }
}

static void testPresentTiming()
{
  Rig r;
  directCrossbar(r);
  CHECK(r.ready() && !r.f.ring.on());
  FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
  auto &timing = r.f.presentTiming;
  timing.observedUs = r.hw.nowUs();
  timing.pending = true;
  r.hw.advance(350);
  r.dpu.stallFrames = 2;
  auto q = req(&a);
  CHECK(r.f.request(q) == kPianoDpuFlipShown);
  CHECK(!timing.pending && timing.late[2] == 1 && timing.fenceToFlush[2] == 1);

  timing.pending = true;
  CHECK(r.f.request(q) == kPianoDpuFlipShown);
  CHECK(timing.pending && timing.late[2] == 1);   // no base flush for a reshow

  timing.observedUs = 0;
  r.dpu.frameCount = r.dpu.rightFrameCount = UINT32_MAX;
  const auto bonded = r.f.flushTo(r.f.current, r.f.path.flushMask);
  CHECK(bonded.ok && bonded.acceptedFrame && bonded.frame == 0 && r.dpu.frameCount == 0);
  CHECK(timing.late[0] == 1 && !timing.late[1] && !timing.latchTimeouts);

  timing.pending = true;
  r.dpu.latchNever = true;
  q = req(&b);
  CHECK(r.f.request(q) == kPianoDpuFlipLatch);
  CHECK(timing.latchTimeouts == 1 && timing.late[0] == 1 && timing.late[2] == 1);
  std::puts("PianoDpu present timing: late CTL acceptance, fence timestamp, reshow, bonded wrap and timeout");
}

static void testLatchTimer()
{
  const auto polls = [](bool enabled, bool irq) {
    Rig r;
    r.hw.irq = irq;
    r.f.cfg.latch2Stage = enabled;
    CHECK(r.ready() && r.hw.latchSleeps.empty());
    unsigned total = 0, worst = 0;
    for (unsigned i = 0; i < 64; ++i) {
      const uint64_t edge = r.hw.nextFrame;
      r.hw.advance(edge - r.hw.nowUs() - 6237 + i % 7 * 411);
      if (!irq) r.hw.extraLatchSleepUs = 13 + i % 4 * 7;
      const Latch l = r.f.flushTo(Target{});
      CHECK(l.ok && r.hw.nowUs() >= edge);
      total += l.slices;
      const unsigned delay = unsigned(r.hw.nowUs() - edge);
      if (delay > worst) worst = delay;
      if (irq) CHECK(l.irqs == 1 && r.hw.latchSleeps.empty());
    }
    return std::array<unsigned, 2>{total, worst};
  };
  const auto baseline = polls(false, false), adaptive = polls(true, false);
  const auto irqBaseline = polls(false, true), irqAdaptive = polls(true, true);
  CHECK(adaptive[0] * 4 < baseline[0] * 3 && adaptive[1] <= 150 && baseline[1] > 150);
  CHECK(irqBaseline == irqAdaptive && irqAdaptive[0] == 64);

  Rig r;
  r.hw.irq = false;
  r.f.cfg.latch2Stage = true;
  directCrossbar(r);
  CHECK(r.ready());
  const auto begin = [&] {
    r.hw.advance(r.hw.nextFrame - r.hw.nowUs() - 2300);
    r.hw.latchSleeps.clear();
  };
  const auto coarse = [&] { return !r.hw.latchSleeps.empty() && r.hw.latchSleeps.front() > 150; };
  const auto fine = [&] { return !r.hw.latchSleeps.empty() && r.hw.latchSleeps.front() == 150; };
  const auto submit = [&] { return r.f.flushTo(Target{}); };

  begin();
  r.dpu.frameCount = UINT32_MAX;
  CHECK(submit().ok && fine());      // cold acquisition, including 32-bit counter wrap
  begin();
  r.hw.extraLatchSleepUs = 900;
  CHECK(submit().ok && coarse());    // coarse wake after hardware accepted the flip
  begin();
  CHECK(submit().ok && fine());      // overshoot never trains the phase
  begin();
  CHECK(submit().ok && coarse());    // one fine frame heals
  r.hw.advance(uint64_t(r.hw.frameUs) * 17);
  begin();
  CHECK(submit().ok && fine());      // stale after 16 frames

  for (unsigned link : {1u, 2u})
    r.dpu.regs[kMdp + kIntfBase + link * kIntfStride + kIntfVsyncPeriod] *= 2;
  r.hw.frameUs = 16667;
  begin();
  CHECK(submit().ok && fine());      // timing changed, invalidating the old phase
  begin();
  CHECK(submit().ok && coarse());    // learn and predict at the new rate
  begin();
  r.dpu.latchNever = true;
  const Latch timeout = submit();
  CHECK(!timeout.ok && coarse() && timeout.us == 50000);
  r.dpu.latchNever = false;
  begin();
  CHECK(submit().ok && fine());      // a real latch timeout invalidates the anchor

  begin();
  const uint32_t before = r.dpu.frameCount;
  CHECK(r.f.flushTo(Target{}, r.f.path.flushMask).ok && coarse());
  CHECK(uint32_t(r.dpu.frameCount - before) == 1);   // the edge that takes it retires the frame before it (testDirectEdge)
  begin();
  r.dpu.rightStalled = true;
  CHECK(!r.f.flushTo(Target{}, r.f.path.flushMask).ok && coarse());
  r.dpu.rightStalled = false;

  const uint64_t intf = kMdp + kIntfBase + kIntfStride;
  r.dpu.regs[intf + kIntfCountEn] = 0;
  begin();
  CHECK(submit().ok && r.hw.latchSleeps.empty());    // unsupported timing uses the old poll
  std::printf("PianoDpu latch timer, 64 flips: polls %u -> %u, worst wake lag %u -> %u us, IRQ waits %u -> %u\n",
              baseline[0], adaptive[0], baseline[1], adaptive[1], irqBaseline[0], irqAdaptive[0]);
}

// The bonded pair as it scans, INTF2 lag lines behind INTF1 (negative: ahead). The model's frame start (the flush is taken, then the
// interrupt) is INTF1's programmable fetch start, and FRAME_COUNT moves where the lines wrap, 67 lines later: as the tablet reads.
struct Scan {
  static constexpr int kLines = 2310, kFetch = 2243, kEdge = kFetch + 1;   // the start is one pixel into its line
  int lag = 0, edge = kEdge;
  bool readsTotal = false;                  // line 0 reads as the total of the frame that ended (live, 2026-12-13)
  std::function<void(uint64_t)> before{};   // a register read about to happen (what can come between two of them)
  int64_t written[2] = {}, stands = -1;     // where each link was at the last flush write; where a standing INTF2 is
  Rig &r;
  explicit Scan(Rig &rig, bool fetch = true) : edge(fetch ? kEdge : 0), r(rig)
  {
    r.hw.observeWrite = [this](uint64_t pa, uint32_t) {
      if (pa == DpuModel::kFlush) written[0] = at(0), written[1] = at(1);
    };
    r.hw.observeRead = [this](uint64_t pa, uint32_t v) {
      for (unsigned link = 0; link < 2; ++link) {
        const uint64_t intf = kMdp + kIntfBase + (link + 1) * kIntfStride;
        if (pa != intf + kIntfLineCount && pa != intf + kIntfFrameCount) continue;
        if (before) before(pa);
        const int64_t now = at(link);
        if (pa == intf + kIntfFrameCount) return uint32_t(now / kLines);
        return uint32_t(readsTotal && now % kLines == 0 ? kLines : now % kLines);
      }
      return v;
    };
  }
  // A link's place in lines since frame 0.
  int64_t at(unsigned link)
  {
    if (link && r.dpu.rightStalled && stands >= 0) return stands;
    const int64_t since = int64_t(r.hw.now + r.hw.frameUs - r.hw.nextFrame) * kLines / r.hw.frameUs;
    const int64_t place = int64_t(r.dpu.frameCount - (edge ? 1 : 0)) * kLines + edge + since - (link ? lag : 0);
    if (link) stands = place;
    return place;
  }
  int line() { return int(at(0) % kLines); }
  uint64_t sinceEdge() const { return r.hw.now + r.hw.frameUs - r.hw.nextFrame; }
  void to(int target)   // the next time INTF1 is at that line
  {
    do r.hw.advance(1);
    while (line() != target);
  }
  // Every fetch start a link had not reached at the flush write and that took the flush is behind it.
  bool gone(unsigned link, unsigned edges = 1)
  {
    const int start = edge ? kEdge : 0;
    const int64_t first = (written[link] - start) / kLines * kLines + kLines + start;
    return at(link) >= first + int64_t(edges - 1) * kLines;
  }
};

// W-203: a direct frame retires the one before it at the edge that takes it, when that edge proves it.
static void testDirectEdge()
{
  constexpr int kFetch = Scan::kFetch;
  const auto rig = [](Rig &r, bool fetch = true, unsigned hz = 120) {
    directCrossbar(r);
    CHECK(r.ready());
    const unsigned h = hz == 144 ? 480 : 576;
    r.hw.frameUs = 1000000 / hz;
    for (unsigned link : {1u, 2u}) {
      const uint64_t intf = kMdp + kIntfBase + link * kIntfStride;
      r.dpu.regs[intf + kIntfHsyncCtl] = h << 16 | (r.dpu.regs[intf + kIntfHsyncCtl] & 0xffff);
      r.dpu.regs[intf + kIntfVsyncPeriod] = h * Scan::kLines;
      r.dpu.regs[intf + kIntfProgFetch] = kFetch * h + 1;
      r.dpu.regs[intf + kIntfConfig] = fetch ? modes::kIntfConfigProgFetchEn : 0;
    }
    r.hw.advance(2 * r.hw.frameUs);
  };
  struct Result { bool ok; unsigned edges; Latch latch; };
  const auto flush = [](Rig &r) {
    const uint32_t before = r.dpu.frameCount;
    const Latch l = r.f.flushTo(r.f.current, r.f.path.flushMask);
    CHECK(!l.ok || (l.acceptedFrame && (!r.hw.irq || (l.latchSeq && l.latchTimeAbs))));
    return Result{l.ok, r.dpu.frameCount - before, l};
  };
  for (unsigned hz : {120u, 144u})
    for (bool irq : {true, false})
      for (int lag : {0, 5, 12, -5, -12})
        for (int at : {0, 3, 100, 1200, 2218, 2230, 2231, 2240, 2243, 2244, 2250, 2300, 2309}) {
          Rig r;
          r.hw.irq = irq;
          rig(r, true, hz);
          Scan scan(r);
          scan.lag = lag;
          scan.readsTotal = at & 1;
          scan.to(at);
          const Result got = flush(r);
          // Just before the start that takes it one link may have begun its next frame already: that frame has to end too. A flush
          // written behind the start waits for the next one like any other.
          const bool close = at <= kFetch && (at > at - lag ? at : at - lag) + 12 >= kFetch;
          CHECK(got.ok && got.edges == (close ? 2u : 1u));
          CHECK(scan.gone(0, got.edges) && scan.gone(1));
          if (irq) CHECK(scan.sinceEdge() <= 100 && got.latch.latchSeq + got.edges == r.hw.vsyncSeq + 1);   // the edge that took it
          CHECK(r.f.edgeCounters.atOnce + r.f.edgeCounters.another == 1 && !r.f.edgeCounters.no[EdgeCounters::pair]);
        }
  // Without programmable fetch the pipes read ahead only from the edge on: any line but the frame's last ones will do.
  for (auto [at, edges] : {std::pair{2290, 1u}, std::pair{2300, 2u}}) {
    Rig r;
    rig(r, false);
    Scan scan(r, false);
    scan.to(at);
    const Result got = flush(r);
    CHECK(got.ok && got.edges == edges);
  }
  // The hardware passes one fetch start: the program is taken at the next, and so is the proof. INTF2 may still end the old picture
  // when INTF1 takes it, though its counter has moved since the flush.
  for (bool irq : {true, false})
    for (int lag : {0, 5, 12, -12}) {
      Rig r;
      r.hw.irq = irq;
      rig(r);
      Scan scan(r);
      scan.lag = lag;
      scan.to(100);
      r.dpu.stallFrames = 1;
      const Result got = flush(r);
      CHECK(got.ok && got.edges == 2 && scan.gone(0, 2) && scan.gone(1, 2));
    }
  // Either link short of its fetch start, or on the line it begins in, is a no, and the next look is near.
  for (auto [lag, line, proven] : {std::tuple{-12, 2235, false}, std::tuple{12, 2250, false}, std::tuple{0, 2243, false}, std::tuple{0, 2244, true},
                                   std::tuple{12, 2256, true}}) {
    Rig r;
    rig(r);
    Scan scan(r);
    scan.lag = lag;
    scan.to(100);
    const auto proof = r.f.edgeProof();
    scan.to(line);
    bool soon = false;
    CHECK(proof.armed && r.f.edgeProven(proof, r.f.frames(), r.f.intf(2, kIntfFrameCount), soon) == proven && soon == !proven);
  }
  // CTL_FLUSH reads 0 though no edge has come: nothing is proven before one does.
  {
    Rig r;
    rig(r);
    Scan scan(r);
    scan.to(100);
    const auto counters = r.hw.observeRead;
    r.hw.observeRead = [&](uint64_t pa, uint32_t v) { return pa == DpuModel::kFlush ? 0u : counters(pa, v); };
    const uint32_t before = r.dpu.frameCount;
    CHECK(r.f.flushTo(r.f.current, r.f.path.flushMask).ok && r.dpu.frameCount - before == 1 && scan.gone(0) && scan.gone(1));
    CHECK(r.f.edgeCounters.no[EdgeCounters::left] == 1 && r.f.edgeCounters.another == 1);
  }
  // A link that stands, or a pair that is not in step, proves nothing.
  for (bool stalled : {true, false}) {
    Rig r;
    rig(r);
    Scan scan(r);
    scan.to(100);
    if (stalled) (void)scan.at(1), r.dpu.rightStalled = true;
    else scan.lag = 20;
    CHECK(!flush(r).ok);
    CHECK(r.f.edgeCounters.no[stalled ? EdgeCounters::right : EdgeCounters::pair] && !r.f.edgeCounters.atOnce && !r.f.edgeCounters.another);
    if (stalled) CHECK(uint32_t(r.f.edgeCounters.lines) == 100 && !uint32_t(r.f.edgeCounters.steps));
  }
  // The long still frames have no line a flush can be placed by, and two links that begin their fetch apart have no common one.
  {
    Rig r;
    rig(r);
    Scan scan(r);
    scan.to(100);
    CHECK(r.f.edgeProof().armed);
    r.f.still.stretched = true;
    CHECK(!r.f.edgeProof().armed && !r.f.edgeProof().fetch);
    r.f.still.stretched = false;
    r.dpu.regs[kMdp + kIntfBase + 2 * kIntfStride + kIntfProgFetch] -= 576;
    CHECK(!r.f.edgeProof().armed && !r.f.edgeProof().fetch);
    const Result got = flush(r);
    CHECK(got.ok && got.edges == 2 && r.f.edgeCounters.no[EdgeCounters::noLines] == 1 && r.f.edgeCounters.late == 1);
  }
  // A drag: three surfaces, each asked for when the one before it is answered, 2 ms of work before each. One picture every refresh,
  // and the surface before it is its producer's again within 0.1 ms of the edge that replaced it.
  for (unsigned hz : {120u, 144u})
    for (int lag : {0, 12, -12}) {
      Rig r;
      rig(r, true, hz);
      r.f.cfg.directScanout = true;
      Scan scan(r);
      scan.lag = lag;
      constexpr uint64_t bytes = kSplashStride * kPanelHeight;
      FakeSurface surfaces[3] = {{0x8c3000000ull, bytes}, {0x8d3000000ull, bytes}, {0x8e3000000ull, bytes}};
      for (auto &surface : surfaces) {
        auto q = directRequest(r, &surface);
        CHECK(r.f.requestDirect(q) == kPianoDpuFlipShown);
      }
      const uint32_t before = r.dpu.frameCount;
      uint64_t seq = 0;
      for (unsigned i = 0; i < 120; ++i) {
        r.hw.advance(2000);
        auto q = directRequest(r, &surfaces[i % 3]);
        CHECK(r.f.requestDirect(q) == kPianoDpuFlipShown);
        CHECK(surfaces[i % 3].lease.references == 1 && !surfaces[(i + 2) % 3].lease.references);
        CHECK(scan.sinceEdge() <= 100 && q.flip.latchTimeAbs == r.hw.nextFrame - r.hw.frameUs && q.flip.latchFrame == r.dpu.frameCount - 1);
        if (i) CHECK(q.flip.latchSeq == seq + 1);
        seq = q.flip.latchSeq;
      }
      CHECK(r.dpu.frameCount - before == 120);
      auto shadow = directRequest(r, nullptr);
      CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !r.f.directBusy());
      CHECK(!r.f.edgeCounters.another && r.f.edgeCounters.atOnce >= 120);
    }
  std::puts("PianoDpu direct edge: 120 pictures in 120 refreshes at 120 and 144 Hz, the counter behind the fetch start, the pair's phase, "
            "a missed edge and a standing link");
}

static void testRgbScaler()
{
  Rig r;
  directCrossbar(r);
  CHECK(r.ready());
  const auto request = [](overlay::BaseSize size) {
    PianoDpuFlipRequest q{};
    q.size = sizeof q;
    q.version = kPianoDpuScaleVersion;
    q.width = size.width;
    q.height = size.height;
    q.rowBytes = overlay::scaledStride(size);
    return q;
  };
  auto up = request({2700, 1800});
  const auto originalWrites = r.dpu.writes.size();
  auto oldVersion = up;
  oldVersion.version = kPianoDpuFlipVersion;
  CHECK(r.f.requestScale(oldVersion, false) == kPianoDpuFlipVersionMismatch && r.dpu.writes.size() == originalWrites);
  CHECK(r.f.requestScale(up, true) == kPianoDpuFlipOff && r.dpu.writes.size() == originalWrites);
  r.f.cfg.scaler = true;
  auto invalid = request({12800, 8544});
  CHECK(r.f.requestScale(invalid, true) == kPianoDpuFlipPlan && r.dpu.writes.size() == originalWrites);

  // The complete identity programming trace is identical with the switch off or on.
  FakeSurface desktop(0x8d0000000ull, uint64_t(kPanelHeight) * kSplashStride);
  const auto nativeTrace = [&] {
    r.dpu.writes.clear();
    auto q = req(&desktop);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    return r.dpu.writes;
  };
  // Warm the surface window, then measure register writes independent of its mapping.
  nativeTrace();
  r.f.cfg.scaler = false;
  const auto old = nativeTrace();
  r.f.cfg.scaler = true;
  CHECK(!old.empty() && old == nativeTrace());
  for (const auto &[address, value] : old) {
    (void)value;
    for (unsigned side = 0; side < 2; ++side)
      for (uint32_t reg : scaler::kRegisters)
        CHECK(address != kMdp + kPipes[side].base + reg);
  }

  // Save non-default firmware words to prove the return restores the actual state.
  r.dpu.regs[kMdp + kPipes[0].base + scaler::kPreload] = 0x104;
  r.dpu.regs[kMdp + kPipes[1].base + scaler::kMode] = 0x4000;
  const auto inherited0 = scaler::read(r.hw, 0), inherited1 = scaler::read(r.hw, 1);
  const auto checkMode = [&](overlay::BaseSize size, uint32_t leftW, uint32_t rightW, uint32_t x0, uint32_t x1, uint32_t y) {
    auto q = request(size);
    const auto writes = r.dpu.writes.size();
    const auto flushes = r.dpu.flushWrites;
    CHECK(r.f.requestScale(q, true) == kPianoDpuFlipShown && r.dpu.writes.size() == writes);
    CHECK(r.f.requestScale(q, false) == kPianoDpuFlipShown && r.dpu.flushWrites == flushes + 1);
    const auto flush = std::find(r.dpu.writes.begin() + writes, r.dpu.writes.end(),
                                 std::pair<uint64_t, uint32_t>{DpuModel::kFlush, 0x200c3});
    CHECK(flush != r.dpu.writes.end());
    for (unsigned side = 0; side < 2; ++side) {
      const uint64_t base = kMdp + kPipes[side].base;
      for (const uint32_t offset : scaler::kRegisters)
        CHECK(std::find_if(r.dpu.writes.begin() + writes, flush, [&](auto word) { return word.first == base + offset; }) != flush);
    }
    CHECK(r.f.current.scale == size && r.f.current.stride == q.rowBytes && !r.f.current.surface && r.f.watching());
    CHECK(r.dpu.act(0, kSrcSize) == (size.height << 16 | leftW));
    CHECK(r.dpu.act(1, kSrcSize) == (size.height << 16 | rightW));
    CHECK(r.dpu.act(0, kSrcXy) == 0 && r.dpu.act(1, kSrcXy) == leftW);
    CHECK(r.dpu.act(0, kOutSize) == 0x08580640 && r.dpu.act(1, kOutSize) == 0x08580640);
    CHECK(r.dpu.act(0, kOutXy) == 0 && r.dpu.act(1, kOutXy) == 1600);
    CHECK(r.dpu.act(0, scaler::kStepX) == x0 && r.dpu.act(1, scaler::kStepX) == x1);
    for (unsigned side = 0; side < 2; ++side) {
      CHECK(r.dpu.act(side, scaler::kStepY) == y && r.dpu.act(side, scaler::kMode) == 0x80024001);
      CHECK(filterHeld(r, side) && r.dpu.act(side, kYStride0) == q.rowBytes);
    }
    CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch[2] == kSplash + leftW * 4 &&
          r.dpu.lastFetch.back() == kSplash + (size.height - 1) * q.rowBytes + size.width * 4 - 1);
    const auto latched = r.dpu.writes.size();
    CHECK(r.f.requestScale(q, false) == kPianoDpuFlipShown && r.dpu.writes.size() == latched);
  };
  checkMode({2700, 1800}, 1350, 1350, 0x1b0000, 0x1b0000, 0x1af75e);
  checkMode({3600, 2400}, 1800, 1800, 0x240000, 0x240000, 0x23f47e);
  checkMode({2701, 1801}, 1350, 1351, 0x1b028f, 0x1b028f, 0x1afb34);   // one grid for both pipes
  const auto beforeInvalid = r.dpu.writes.size();
  CHECK(r.f.requestScale(invalid, false) == kPianoDpuFlipPlan && r.dpu.writes.size() == beforeInvalid);
  auto boot = req(nullptr);
  CHECK(r.f.request(boot) == kPianoDpuFlipShown && sameTarget(r.f.current, Target{}));
  CHECK(scaler::read(r.hw, 0) == inherited0 && scaler::read(r.hw, 1) == inherited1);
  CHECK(r.dpu.act(1, kSrcXy) == 1600 && r.dpu.act(1, scaler::kMode) == 0x4000);
  CHECK(old == nativeTrace());

  r.dpu.underrunNext = true;
  CHECK(r.f.requestScale(up, false) == kPianoDpuFlipShown && r.f.state == State::ready && r.f.current.scale.scaled());
  CHECK(r.f.st.underrunFrames == 1 && r.f.rec.streak == 1 && r.dpu.act(0, kYStride0) == up.rowBytes);
  {   // the desktop's frame faulted before the scaled one took its place: counted, the scaled picture stays
    CHECK(r.f.request(boot) == kPianoDpuFlipShown);
    FakeSurface desk(0x8d0000000ull, 2136ull * 12800);
    auto q = req(&desk);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    r.smmu.fault(r.f.current.base, 3, 2);
    CHECK(r.f.requestScale(up, false) == kPianoDpuFlipShown && r.f.state == State::ready && r.f.st.faults[0] == 1 && !faultPending(r));
    r.f.revert("model done");
    CHECK(!desk.refs && scaler::read(r.hw, 0) == inherited0 && scaler::read(r.hw, 1) == inherited1);
  }
  {   // a streak: the mixers blank until the copy worker brought the native picture, flips off for a while
    Rig s;
    directCrossbar(s);
    CHECK(s.ready());
    s.f.cfg.scaler = true;
    for (unsigned i = 1; i <= s.f.cfg.missStreak; ++i) {
      s.dpu.underrunNext = true;
      auto next = request(i & 1 ? overlay::BaseSize{3600, 2400} : overlay::BaseSize{2700, 1800});
      CHECK(s.f.requestScale(next, false) == (i < s.f.cfg.missStreak ? kPianoDpuFlipShown : kPianoDpuFlipPaused));
    }
    CHECK(s.f.suspended() && s.f.needsNativeCopy() && s.f.state == State::ready && s.f.finishNativeCopy());
  }

  Rig dma(2);
  CHECK(dma.ready());
  dma.f.cfg.scaler = true;
  const auto beforeDma = dma.dpu.writes.size();
  CHECK(dma.f.requestScale(up, false) == kPianoDpuFlipPlan && dma.dpu.writes.size() == beforeDma);

  Rig stuck;
  directCrossbar(stuck);
  CHECK(stuck.ready());
  stuck.f.cfg.scaler = true;
  CHECK(stuck.f.requestScale(up, true) == kPianoDpuFlipShown);
  stuck.dpu.latchNever = true;
  CHECK(stuck.f.requestScale(up, false) == kPianoDpuFlipIndeterminate && stuck.f.quarantined());
  CHECK(!stuck.f.current.scale.scaled() && stuck.dpu.act(0, scaler::kMode) == 0);

  // The flip back from the scaled splash does not latch: the registers hold the boot framebuffer's program and software holds the
  // boot framebuffer as shown (current). The shortcut of a repeated geometry no longer reads the scaler words over that program
  // and finds them lost (that was a revert): the scaler's route check refuses while the flush is pending, and the next present
  // after a frame start took it is a flush again.
  Rig pending;
  directCrossbar(pending);
  CHECK(pending.ready());
  pending.f.cfg.scaler = true;
  auto again = request({3600, 2400});
  CHECK(pending.f.requestScale(again, false) == kPianoDpuFlipShown && pending.f.current.scale.scaled());
  pending.dpu.latchNever = true;
  auto back = req(nullptr);
  CHECK(pending.f.request(back) == kPianoDpuFlipIndeterminate && pending.f.rec.streak == 1 && pending.f.scalerStaged);
  CHECK(!pending.f.current.scale.scaled() && pending.f.state == State::ready && !pending.f.quarantined());
  pending.dpu.latchNever = false;
  CHECK(pending.f.requestScale(again, false) == kPianoDpuFlipPlan && pending.f.state == State::ready && !pending.f.quarantined());
  CHECK(pending.f.rec.streak == 1 && pending.f.bootPending && !pending.hw.said("the active RGB scaler state was lost"));
  pending.hw.advance(9000);   // a frame start takes the pending program
  CHECK(pending.dpu.lastFetch[0] == kSplash && pending.f.current.scale == overlay::BaseSize{});
  const auto flushes = pending.dpu.flushWrites;
  CHECK(pending.f.requestScale(again, false) == kPianoDpuFlipShown && pending.dpu.flushWrites == flushes + 1);
  CHECK(pending.f.state == State::ready && !pending.f.quarantined() && !pending.f.bootPending && pending.f.current.scale.scaled());
  CHECK(pending.dpu.act(0, kYStride0) == again.rowBytes && !pending.hw.said("the active RGB scaler state was lost"));
  pending.f.revert("model done");

  // The hardware passes one edge and takes the flush at the one after it: later than the latch limit of a plain flip.
  for (bool underrun : {false, true}) {
    Rig late;
    directCrossbar(late);
    CHECK(late.ready());
    late.f.cfg.scaler = true;
    late.f.cfg.latchMs = 10;
    late.f.measuredFramePeriodUs = 8500;
    CHECK(late.f.framePeriodUs == 0 && late.f.latchLimitUs() == 10000);
    CHECK(late.f.scalerLatchLimitUs() == 19000);
    late.hw.advance(late.hw.nextFrame - late.hw.now - 5000);
    late.dpu.underrunNext = underrun;
    late.dpu.stallFrames = 1;
    auto down = request({3600, 2400});
    const auto flushes = late.dpu.flushWrites;
    CHECK(late.f.requestScale(down, false) == kPianoDpuFlipShown);
    CHECK(down.latchUs > 10000 && !late.f.quarantined());
    CHECK(late.dpu.flushWrites == flushes + 1 && late.f.st.underrunFrames == underrun);
    CHECK(late.dpu.act(0, kYStride0) == down.rowBytes);
  }

  Rig idle;
  directCrossbar(idle);
  CHECK(idle.ready());
  idle.f.cfg.scaler = true;
  const uint64_t source0 = kMdp + kLmBase + lmStage(5) + kLmFgSrcSel;
  const uint64_t source1 = source0 + kLmStride;
  const uint64_t border0 = kMdp + kLmBase + kLmBorder0;
  idle.dpu.regs[border0] = 0x123;
  auto packed = request({3600, 2400});
  CHECK(idle.f.requestScale(packed, false) == kPianoDpuFlipShown && idle.dpu.act(0, kYStride0) == 14464);
  CHECK(idle.dpu.active[source0] == 0x4140 && idle.dpu.active[source1] == 0x4140);
  idle.hw.advance(1000000);  // no swaps or refreshes
  idle.dpu.status |= 1u << 26;
  idle.f.watch();
  // One underrun in a check is counted: the scaled splash stays (a burst elsewhere in the system is not a reason to leave).
  CHECK(idle.f.state == State::ready && !idle.f.suspended() && !idle.f.needsNativeCopy() && idle.f.watchUnderruns == 1);
  CHECK(idle.dpu.act(0, kYStride0) == 14464 && idle.dpu.active[source0] == 0x4140);
  idle.dpu.status |= 1u << 26;
  idle.f.watch();
  // The second check in a row: flips given up the watchdog's way (the mixers blank, the copy worker asked for a native frame).
  CHECK(idle.f.suspended() && idle.f.state == State::ready);
  CHECK(idle.dpu.act(0, kYStride0) == 12800);
  CHECK(idle.dpu.active[source0] == overlay::kNoSource && idle.dpu.active[source1] == overlay::kNoSource);
  CHECK(idle.dpu.active[border0] == 0);
  CHECK(idle.f.needsNativeCopy() && !idle.f.quarantined());
  auto recover = req(nullptr);
  CHECK(idle.f.request(recover) == kPianoDpuFlipPaused);
  idle.hw.advance(1000000);
  CHECK(idle.dpu.active[source0] == overlay::kNoSource && idle.dpu.active[source1] == overlay::kNoSource);
  CHECK(idle.f.finishNativeCopy() && !idle.f.needsNativeCopy());
  CHECK(idle.dpu.active[source0] == 0x4140 && idle.dpu.active[source1] == 0x4140 && idle.dpu.active[border0] == 0x123);
  CHECK(idle.dpu.act(0, kYStride0) == kSplashStride && idle.f.request(recover) == kPianoDpuFlipShown);

  Rig badNative;
  directCrossbar(badNative);
  CHECK(badNative.ready());
  badNative.f.cfg.scaler = true;
  CHECK(badNative.f.requestScale(packed, false) == kPianoDpuFlipShown);
  badNative.dpu.status |= 1u << 26;
  badNative.f.watch();
  badNative.dpu.status |= 1u << 26;
  badNative.f.watch();
  CHECK(badNative.f.needsNativeCopy());
  badNative.dpu.regs[kMdp + kPipes[1].base + kYStride0] = uint32_t(packed.rowBytes);
  CHECK(!badNative.f.finishNativeCopy() && badNative.f.quarantined());
  CHECK(badNative.dpu.active[source0] == overlay::kNoSource && badNative.dpu.active[source1] == overlay::kNoSource);

  // Readback masks: unused UV chroma words, write-only/self-clearing kMode bits (31, 14), and unrelated OP_MODE/step upper bits
  // pass rgbMatches without tripping a false refusal.
  {
    const auto want = scaler::rgb(0, {2700, 1800}, 0);
    auto got = want;
    unsigned diffIdx = 0;
    CHECK(scaler::rgbMatches(got, want, &diffIdx));
    for (unsigned i = 0; i < scaler::kRegisterCount; ++i) {
      const uint32_t off = scaler::kRegisters[i];
      if ((off >= 0x110 && off <= 0x128) || off == scaler::kBlock + 0x98 || off == scaler::kBlock + 0x9c ||
          off == scaler::kBlock + 0x18 || off == scaler::kBlock + 0x1c || off == scaler::kBlock + 0x44)
        got.value[i] ^= 0xdeadbeefu;
      if (off == scaler::kMode) got.value[i] &= ~((1u << 31) | (1u << 14));
      if (off == kOpMode) got.value[i] ^= 0x00000010u;
      if (off == scaler::kStepX || off == scaler::kStepY) got.value[i] |= 0xff000000u;
      if (off == kSrcSize || off == kSrcXy || off == kOutSize || off == kOutXy ||
          off == scaler::kBlock + 0x40 || off == scaler::kBlock + 0x48)
        got.value[i] |= 0xe000e000u;
    }
    CHECK(scaler::rgbMatches(got, want, &diffIdx));
    // Active RGB step mismatch must fail and report its exact index.
    auto badStep = want;
    for (unsigned i = 0; i < scaler::kRegisterCount; ++i)
      if (scaler::kRegisters[i] == scaler::kStepX) badStep.value[i] ^= 1u;
    CHECK(!scaler::rgbMatches(badStep, want, &diffIdx) && scaler::kRegisters[diffIdx] == scaler::kStepX);

    // Repeated requestScale with kMode bits 31/14 cleared must stay Shown without reverting.
    Rig mask;
    directCrossbar(mask);
    CHECK(mask.ready());
    mask.f.cfg.scaler = true;
    auto q = request({2700, 1800});
    CHECK(mask.f.requestScale(q, false) == kPianoDpuFlipShown);
    mask.dpu.regs[kMdp + kPipes[0].base + scaler::kMode] &= ~((1u << 31) | (1u << 14));
    mask.dpu.regs[kMdp + kPipes[1].base + scaler::kMode] &= ~((1u << 31) | (1u << 14));
    CHECK(mask.f.requestScale(q, false) == kPianoDpuFlipShown && mask.f.state == State::ready && !mask.f.quarantined());

    // Real active RGB readback mismatch: disable only requestScale, restore inherited 1:1 pipe state, keep 3200x2136 direct UBWC alive.
    Rig mismatch;
    directCrossbar(mismatch);
    CHECK(mismatch.ready());
    mismatch.f.cfg.scaler = true;
    mismatch.f.cfg.directScanout = true;
    mismatch.dpu.regs[kMdp + kPipes[0].base + scaler::kStepX] = scaler::kUnityStep;
    mismatch.dpu.regs[kMdp + kPipes[1].base + scaler::kStepX] = scaler::kUnityStep;
    mismatch.hw.observeRead = [&](uint64_t reg, uint32_t val) {
      if (reg == kMdp + kPipes[0].base + scaler::kStepX && (mismatch.dpu.act(0, scaler::kMode) & scaler::kEnabled))
        return val ^ 0x10u;
      return val;
    };
    auto mreq = request({2700, 1800});
    CHECK(mismatch.f.requestScale(mreq, false) == kPianoDpuFlipPlan);
    CHECK(!mismatch.f.cfg.scaler && !mismatch.f.scalerStaged && mismatch.f.state == State::ready && !mismatch.f.quarantined());
    CHECK(mismatch.hw.said("RGB scaler VIG0 readback reg 0xa10"));
    CHECK(mismatch.f.requestScale(mreq, false) == kPianoDpuFlipOff);
    mismatch.hw.observeRead = nullptr;
    const uint64_t metaBytes = 256ull * 544, dataBytes = 12800ull * 2144;
    FakeSurface ubwcBuf(0x8e1000000ull, metaBytes + dataBytes);
    PianoDpuDirectRequest direct = directRequest(mismatch, &ubwcBuf);
    direct.flip.format = kFourccBgra;
    direct.flip.planes = 2;
    direct.flip.offset = metaBytes;
    direct.plane = {0, 256, kQcomCompressed, metaBytes, dataBytes, ubwcBuf.seed};
    CHECK(mismatch.f.requestDirect(direct) == kPianoDpuFlipShown && mismatch.f.current.ubwc && !mismatch.f.quarantined());
  }
  std::puts("PianoDpu scaler P1: two short-deadline and two idle watchdog cases passed");
  std::puts("PianoDpu RGB scaler: native trace, three scaled geometries, restoration, underrun, DMA refusal and latch quarantine");
}

static PianoDpuDirectRequest directRequest(Rig &r, FakeSurface *target)
{
  PianoDpuDirectRequest q{};
  q.flip = req(target);
  q.flip.size = sizeof q;
  q.flip.version = kPianoDpuDirectVersion;
  q.activeSlots = q.changedSlots = 1;
  q.producer = r.hw.producer;
  q.lease = target ? &target->lease : nullptr;
  q.seed = target ? target->seed : 0;
  return q;
}

static void testDirectScanout()
{
  const uint64_t bytes = kSplashStride * kPanelHeight;
  Rig r;
  CHECK(r.ready());
  directCrossbar(r);
  FakeSurface a(0x8c3000000ull, bytes), b(0x8d3000000ull, bytes), bad(0x8e3000000ull, bytes);
  const auto direct = [&](FakeSurface *target) { return directRequest(r, target); };
  auto qa = direct(&a), qb = direct(&b), shadow = direct(nullptr);
  const auto bootWrites = r.dpu.writes.size();
  const auto bootMaps = r.smmu.writes.size();
  CHECK(r.f.requestDirect(qa) == kPianoDpuFlipOff);
  CHECK(!r.f.directBusy() && !a.refs && r.dpu.writes.size() == bootWrites && r.smmu.writes.size() == bootMaps);

  const auto startup = slices::readStartupArgs([](const char *arg, uint32_t *value, size_t) {
    if (std::strcmp(arg, "piano-dpu") != 0) return false;
    *value = 2;
    return true;
  }, [](auto...) { return false; });
  CHECK(startup.presentationRefresh && startup.nativeRefresh && startup.directScanout);
  r.f.cfg.directScanout = startup.directScanout;
  const auto reject = [&](PianoDpuDirectRequest invalid, uint32_t reason) {
    const auto dpuWrites = r.dpu.writes.size();
    CHECK(r.f.requestDirect(invalid) == reason && r.dpu.writes.size() == dpuWrites && !bad.refs);
  };
  auto invalid = direct(&bad);
  invalid.flip.version = kPianoDpuFlipVersion;
  reject(invalid, kPianoDpuFlipVersionMismatch);
  invalid = direct(&bad);
  invalid.activeSlots = 6;
  invalid.changedSlots = 7;
  reject(invalid, kPianoDpuFlipPlan);  // flash2242 clears slot 0 and brings in slots 1 and 2
  invalid = direct(&bad);
  invalid.activeSlots = 3;
  reject(invalid, kPianoDpuFlipCursorRefused);
  invalid = direct(&bad);
  invalid.lease = nullptr;
  reject(invalid, kPianoDpuFlipFence);
  invalid = direct(&bad);
  invalid.flip.width = overlay::kVigMaxLineWidth * 2;
  reject(invalid, kPianoDpuFlipSize);
  invalid = direct(&bad);
  invalid.flip.height -= 1;
  reject(invalid, kPianoDpuFlipScale);   // a desktop of another size, with the scaler off
  invalid = direct(&bad);
  invalid.flip.rowBytes += 4;
  reject(invalid, kPianoDpuFlipStride);
  invalid = direct(&bad);
  invalid.flip.format = 0x34323076u;
  reject(invalid, kPianoDpuFlipFormat);
  invalid = direct(&bad);
  invalid.seed += 1;
  reject(invalid, kPianoDpuFlipStale);
  auto &rightStage = r.dpu.regs[kMdp + kLmBase + kLmStride + lmStage(5) + kLmFgSrcSel];
  rightStage = 0x4041;
  reject(direct(&bad), kPianoDpuFlipPlan);
  rightStage = 0x4140;
  bad.mapFails = true;
  reject(direct(&bad), kPianoDpuFlipMemory);
  bad.mapFails = false;
  r.hw.failCleanBytes = bytes;
  reject(direct(&bad), kPianoDpuFlipClean);
  r.hw.failCleanBytes = 0;
  CHECK(!r.f.directBusy() && flip::sameTarget(r.f.current, Target{}));

  // Drive the same NativeGopDisplay admission predicate, then the actual
  // DPU request and its pinned SMMU windows. The model surfaces are scattered.
  gopdirect::Layer layer;
  layer.src = layer.dst = {0, 0, kPanelWidth, kPanelHeight};
  layer.identityTransform = true;
  layer.color = gopdirect::Color::matchingSdr;
  layer.surface = {{1, a.seed}, kFourccBgra, 0, 4, kPanelWidth, kPanelHeight, 0, kSplashStride, bytes,
                   gopdirect::Layout::unknown, gopdirect::Fence::retired, {}};
  // Round 5 had only format fallbacks on both pads. No request reached the flipper.
  for (unsigned fallbacks : {5795u, 898u}) {
    for (unsigned n = 0; n < fallbacks; ++n)
      CHECK(gopdirect::compositorHandoff(true, qa.activeSlots, qa.changedSlots, layer) == gopdirect::Reason::format);
    idle::Controller refresh;
    refresh.configure(startup.idle);
    if (!startup.idleRefusal(r.f.directBusy())) refresh.arm(100);
    CHECK(refresh.armed() && refresh.bits() == idle::kBitDark && refresh.decide(1500).hz == 120);
    CHECK(refresh.display(false, 1600) && refresh.decide(1600).hz == 30);
    refresh.setDarkIdle(true);
    CHECK(refresh.darkIdle() && refresh.decide(1600).hz == 30);
    refresh.applied(30);
    refresh.setDarkIdle(false);
    CHECK(refresh.display(true, 1700) && refresh.decide(1700).hz == 120);
  }

  layer.surface.layout = gopdirect::Layout::linear;
  FakeSurface *shown = nullptr;
  for (unsigned n = 0; n < 12; ++n) {
    auto &next = n % 2 ? b : a;
    auto q = direct(&next);
    CHECK(gopdirect::compositorHandoff(true, q.activeSlots, q.changedSlots, layer) == gopdirect::Reason::none);
    r.hw.beforeFrame = [&] { CHECK(next.refs == 1 && (!shown || shown->refs == 1)); };
    CHECK(r.f.requestDirect(q) == kPianoDpuFlipShown);
    r.hw.beforeFrame = {};
    CHECK(r.f.directBusy() && next.refs == 1 && (!shown || shown->refs == 1));
    CHECK(startup.idleRefusal(r.f.directBusy()));
    CHECK(r.hw.liveCookies == (shown ? 2 : 1) && !r.dpu.lastFetch.empty() && r.dpu.lastFetch.front() == next.pages.front());
    shown = &next;
  }

  const auto beforeSameBacking = r.dpu.writes.size();
  CHECK(r.f.requestDirect(qb) == kPianoDpuFlipStale && r.dpu.writes.size() == beforeSameBacking && b.refs == 1);
  invalid = direct(&bad);
  invalid.producer.reset -= 2;
  reject(invalid, kPianoDpuFlipFence);

  const auto stillShown = r.dpu.lastFetch;
  invalid = direct(&bad);
  invalid.activeSlots = 6;
  invalid.changedSlots = 7;
  reject(invalid, kPianoDpuFlipPlan);
  CHECK(r.dpu.lastFetch == stillShown && b.refs == 1);
  rightStage = 0x4041;
  const auto beforeInvalidShadow = r.dpu.writes.size();
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate && r.dpu.writes.size() == beforeInvalidShadow && b.refs == 1);
  rightStage = 0x4140;
  for (unsigned transition = 0; transition < 3; ++transition) {  // blank, sleep, runtime mode
    CHECK(r.f.directBusy());  // timing and power check this guard while holding the flip lock
    r.hw.beforeFrame = [&] { CHECK(b.refs == 1); };
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
    r.hw.beforeFrame = {};
    CHECK(!r.f.directBusy() && !b.refs && a.refs == 1 && r.hw.liveCookies == 1 && r.dpu.lastFetch.front() == kSplash);
    CHECK(!startup.idleRefusal(r.f.directBusy()));
    CHECK(r.f.requestDirect(qb) == kPianoDpuFlipShown);
  }

  r.dpu.latchNever = true;
  CHECK(r.f.requestDirect(qa) == kPianoDpuFlipIndeterminate);
  CHECK(a.refs == 1 && b.refs == 1 && a.lease.references == 1 && b.lease.references == 1 && r.f.directBusy());
  const auto timeoutWrites = r.dpu.writes.size();
  CHECK(r.f.requestDirect(qb) == kPianoDpuFlipIndeterminate && r.dpu.writes.size() == timeoutWrites);
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate && a.refs == 1 && b.refs == 1);
  r.dpu.latchNever = false;
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !r.f.directBusy());
  CHECK(!a.refs && !b.refs && !r.hw.liveCookies && r.dpu.lastFetch.front() == kSplash);
}

// The direct lease's window choice avoids a held one too. Two settles latched by themselves (frames came back before software saw
// a latch): to software those windows are still held, and a refused request for an older one made them the least recently used.
static void testRecoveryDirectVictim()
{
  Rig r;
  CHECK(r.ready());
  directCrossbar(r);
  r.f.cfg.directScanout = true;
  const uint64_t bytes = kSplashStride * kPanelHeight;
  FakeSurface a(0x8d0000000ull, bytes), d(0x8e0000000ull, bytes), b(0x8d4000000ull, bytes), c(0x8e4000000ull, bytes),
             e(0x8d8000000ull, bytes);
  for (FakeSurface *shown : {&a, &d}) {
    PianoDpuFlipRequest q = req(shown);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
  }
  r.dpu.latchNever = true;
  for (FakeSurface *frame : {&b, &c}) {
    PianoDpuFlipRequest q = req(frame);
    CHECK(r.f.request(q) == kPianoDpuFlipLatch);
  }
  CHECK(r.f.rec.held == 0xc && r.f.slots.shown == 1 && a.refs == 1 && b.refs == 1 && c.refs == 1 && d.refs == 1);
  r.dpu.latchNever = false;
  r.hw.advance(9000);   // frames came back: the last settle latched by itself; software has not seen a latch since
  CHECK(r.dpu.pendingFlush == 0 && r.f.rec.held == 0xc);
  r.hw.failCleanBytes = UINT64_MAX;
  PianoDpuFlipRequest again = req(&a);
  CHECK(r.f.request(again) == kPianoDpuFlipClean && r.f.rec.held == 0xc);   // used again, no latch: now the least recently used
  r.hw.failCleanBytes = 0;
  CHECK(r.f.slots.victim(r.f.rec.held) == 0 && r.f.slots.victim() == 2);
  auto direct = directRequest(r, &e);
  CHECK(r.f.requestDirect(direct) == kPianoDpuFlipShown);
  CHECK(a.refs == 0 && d.refs == 1 && b.refs == 1 && c.refs == 1);   // a made room, d (shown before) stayed cached; the held windows stayed
  CHECK(r.f.rec.held == 0 && r.f.slots.shown == 0 && e.lease.references == 1);
  auto shadow = directRequest(r, nullptr);
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !e.lease.references);
  r.f.revert("model done");
  CHECK(!b.refs && !c.refs && !e.refs && !r.hw.liveCookies);
}

static void testDirectLeaseHandoff()
{
  Rig r;
  CHECK(r.ready());
  directCrossbar(r);
  r.f.cfg.directScanout = true;
  constexpr uint64_t bytes = kSplashStride * kPanelHeight;
  FakeSurface ordinary(0x8c3000000ull, bytes), a(0x8d3000000ull, bytes), b(0x8e3000000ull, bytes);
  auto frame = req(&ordinary);
  auto first = directRequest(r, &a), next = directRequest(r, &b), shadow = directRequest(r, nullptr);
  CHECK(r.f.request(frame) == kPianoDpuFlipShown && ordinary.refs == 1);
  CHECK(r.f.requestDirect(first) == kPianoDpuFlipShown && a.lease.references == 1 && ordinary.refs == 1);
  r.hw.beforeFrame = [&] {
    CHECK(a.lease.references == 1 && b.lease.references == 1);
    b.lease.effective = false;
  };
  CHECK(r.f.requestDirect(next) == kPianoDpuFlipIndeterminate);
  CHECK(a.lease.references == 1 && b.lease.references == 1 && !a.lease.drops && !b.lease.drops);
  r.hw.beforeFrame = {};
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
  CHECK(!a.lease.references && !b.lease.references && a.lease.drops == 1 && b.lease.drops == 1);
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && a.lease.drops == 1 && b.lease.drops == 1);
}

// The lease alone ends (kPianoDpuFlipKeepFrame, a refresh-rate change): no register is written, the frame stays on the panel, and its
// window keeps the surface retained and mapped by itself until a later flush has replaced it. A frame not settled is refused as it is.
static void testDirectKept()
{
  Rig r;
  CHECK(r.ready());
  directCrossbar(r);
  r.f.cfg.directScanout = true;
  constexpr uint64_t bytes = kSplashStride * kPanelHeight;
  FakeSurface a(0x8d3000000ull, bytes), b(0x8e3000000ull, bytes), c(0x8d8000000ull, bytes);
  PianoDpuFlipRequest keep{};
  CHECK(r.f.keepDirect(keep) == kPianoDpuFlipOff);   // no direct frame: the caller must not take the boot framebuffer for one
  auto first = directRequest(r, &a), next = directRequest(r, &b), shadow = directRequest(r, nullptr);
  CHECK(r.f.requestDirect(first) == kPianoDpuFlipShown && a.lease.references == 1);
  const uint64_t writes = r.dpu.writes.size(), toBoot = r.f.st.toBoot;
  const auto shown = r.f.current;
  CHECK(r.f.keepDirect(keep) == kPianoDpuFlipShown && r.dpu.writes.size() == writes && r.f.st.toBoot == toBoot);
  CHECK(!a.lease.references && a.lease.drops == 1 && !r.f.directBusy() && a.refs == 1);
  CHECK(shown.surface && flip::sameTarget(shown, r.f.current) && r.f.slots.shown >= 0);
  CHECK(r.f.keepDirect(keep) == kPianoDpuFlipOff);
  // The producer has let go of the surface; the pipes go on fetching it without a fault until the next frame is there.
  for (unsigned i = 0; i < 4; ++i) r.hw.advance(9000);
  r.f.watch();
  CHECK(a.refs == 1 && flip::sameTarget(shown, r.f.current) && !r.f.st.withdrawn && r.f.state == flip::State::ready);
  CHECK(r.f.requestDirect(next) == kPianoDpuFlipShown && b.lease.references == 1 && a.refs == 1);
  CHECK(r.f.keepDirect(keep) == kPianoDpuFlipShown && !b.lease.references);
  auto ordinary = req(&c);
  CHECK(r.f.request(ordinary) == kPianoDpuFlipShown);   // an ordinary flip replaces it as well
  auto back = req(nullptr);
  CHECK(r.f.request(back) == kPianoDpuFlipShown && !r.f.current.surface);
  // A flush with no answer: either window can be on the panel, so both leases stay until the shadow is there.
  CHECK(r.f.requestDirect(first) == kPianoDpuFlipShown);
  r.hw.beforeFrame = [&] { b.lease.effective = false; };
  CHECK(r.f.requestDirect(next) == kPianoDpuFlipIndeterminate);
  r.hw.beforeFrame = {};
  CHECK(r.f.keepDirect(keep) == kPianoDpuFlipOff && r.f.directBusy() && a.lease.references == 1 && b.lease.references == 1);
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !a.lease.references && !b.lease.references);
}

static void testDirectTimeoutAndReset()
{
  const uint64_t bytes = kSplashStride * kPanelHeight;
  enum Failure { mapTlb, rightLink, reset, restart };
  for (auto failure : {mapTlb, rightLink, reset, restart}) {
    Rig r;
    CHECK(r.ready());
    directCrossbar(r);
    r.f.cfg.directScanout = true;
    FakeSurface a(0x8c3000000ull, bytes), b(0x8d3000000ull, bytes);
    auto qa = directRequest(r, &a), qb = directRequest(r, &b), shadow = directRequest(r, nullptr);
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
    if (failure == mapTlb) r.smmu.syncStuck = true;                 // map and map-error cleanup
    if (failure == rightLink) r.dpu.rightStalled = true;               // CTL/left progress alone
    if (failure == reset) r.hw.beforeFrame = [&] { r.hw.producer.reset = 4; };  // reset during latch
    if (failure == restart) r.hw.beforeFrame = [&] { r.hw.producer.producer += 1ull << 32; };  // producer restart
    CHECK(r.f.requestDirect(qb) == (failure == mapTlb ? kPianoDpuFlipMemory : kPianoDpuFlipIndeterminate));
    r.hw.beforeFrame = {};
    // The map failed before its flush: the frame shown is still served, the new window has a pin and no lease.
    CHECK(a.refs == 1 && b.refs == 1 && a.lease.references == 1 && b.lease.references == (failure != mapTlb) && r.f.directBusy());
    CHECK(r.f.directUncertain == (failure != mapTlb));
    if (failure == mapTlb) {
      CHECK(r.f.slots.find(qb.flip.surface, qb.flip.memory) == -1);
      const int victim = r.f.slots.victim();
      CHECK(victim < 0 || !r.f.slots.slot[victim].quarantined);
      // The shadow is on both links: the surface is its producer's again. The unacknowledged invalidations keep the pins alone.
      CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !r.f.directBusy());
      CHECK(r.dpu.lastFetch.front() == kSplash && !a.lease.references && a.refs == 1 && b.refs == 1);
      // Another window is tried for it, and keeps a pin of its own.
      CHECK(r.f.requestDirect(qa) == kPianoDpuFlipMemory && a.refs == 2 && !a.lease.references && !r.f.directBusy());
      r.smmu.syncStuck = false;
      CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown && a.refs == 1 && !b.refs && r.hw.liveCookies == 1);
      CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
    } else {
      if (failure == rightLink) {
        CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate && a.refs == 1 && b.refs == 1);
        r.dpu.rightStalled = false;
      }
      CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
    }
    CHECK(!r.f.directBusy() && !a.refs && !b.refs && !a.lease.references && !b.lease.references && !r.hw.liveCookies);
    CHECK(r.dpu.lastFetch.front() == kSplash);
  }
  // A cached window's eviction: an unacknowledged TLB invalidation keeps the window quarantined with its pin until a later one is
  // acknowledged, while the other cached windows stay mapped.
  Rig r;
  CHECK(r.ready());
  directCrossbar(r);
  r.f.cfg.directScanout = true;
  FakeSurface a(0x8c3000000ull, bytes), b(0x8d3000000ull, bytes), c(0x8e3000000ull, bytes), d(0x8f3000000ull, bytes),
             e(0x903000000ull, bytes);
  auto qa = directRequest(r, &a), qb = directRequest(r, &b), qc = directRequest(r, &c), qd = directRequest(r, &d),
       qe = directRequest(r, &e), shadow = directRequest(r, nullptr);
  CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown && r.f.requestDirect(qb) == kPianoDpuFlipShown &&
        r.f.requestDirect(qc) == kPianoDpuFlipShown && r.f.requestDirect(qd) == kPianoDpuFlipShown);
  CHECK(a.refs == 1 && b.refs == 1 && c.refs == 1 && d.refs == 1 && d.lease.references == 1 && !a.lease.references);
  const int victim = r.f.slots.victim();
  CHECK(victim >= 0 && r.f.slots.slot[victim].key == &a);   // the least recently used cached window
  r.smmu.syncStuck = true;
  CHECK(r.f.requestDirect(qe) == kPianoDpuFlipMemory && !r.f.directUncertain && r.f.slots.slot[victim].quarantined);
  CHECK(a.refs == 1 && !a.lease.references && d.refs == 1 && d.lease.references == 1 && e.refs == 0 && r.f.directBusy());
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !r.f.directBusy());
  CHECK(a.refs == 1 && d.refs == 1 && !d.lease.references && b.refs == 1 && c.refs == 1 && r.hw.liveCookies == 4);
  // The next window wanted, by an ordinary flip here, takes both back.
  r.smmu.syncStuck = false;
  auto ordinary = req(&e);
  CHECK(r.f.request(ordinary) == kPianoDpuFlipShown && e.refs == 1);
  CHECK(!a.refs && !d.refs && b.refs == 1 && c.refs == 1 && r.hw.liveCookies == 3);
  r.f.revert("model done");
  CHECK(!a.refs && !b.refs && !c.refs && !d.refs && !e.refs && !r.hw.liveCookies);
}

// The first direct request can fail while replacing an ordinary window, before a direct frame has ever been staged: that is a
// refusal, with no shadow handoff to wait for.
static void testDirectFirstEviction()
{
  Rig r;
  CHECK(r.ready());
  directCrossbar(r);
  r.f.cfg.directScanout = true;
  constexpr uint64_t bytes = kSplashStride * kPanelHeight;
  FakeSurface a(0x8c3000000ull, bytes), b(0x8d3000000ull, bytes);
  auto first = req(&a), second = req(&b);
  CHECK(r.f.request(first) == kPianoDpuFlipShown && r.f.request(second) == kPianoDpuFlipShown);
  auto next = directRequest(r, &a), shadow = directRequest(r, nullptr);
  next.flip.memory = a.memoryAlt = &a.memoryAlt;
  r.smmu.syncStuck = true;
  const auto flushes = r.dpu.flushWrites;
  CHECK(r.f.requestDirect(next) == kPianoDpuFlipMemory && !r.f.directBusy() && r.dpu.flushWrites == flushes);
  CHECK(a.refs == 2 && b.refs == 1 && !a.lease.references && r.f.slots.slot[0].quarantined && r.f.slots.slot[2].quarantined);
  // Nothing to hand back: the ordinary frame is still the panel's, and flips go on.
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && r.dpu.flushWrites == flushes && r.f.slots.shown == 1);
  r.smmu.syncStuck = false;
  CHECK(r.f.requestDirect(next) == kPianoDpuFlipShown);   // the old window's invalidation is acknowledged first
  CHECK(a.refs == 1 && b.refs == 1 && a.lease.references == 1 && !r.f.slots.slot[0].quarantined && r.hw.liveCookies == 2);
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
  CHECK(!r.f.directBusy() && !a.refs && b.refs == 1 && r.hw.liveCookies == 1 && r.dpu.lastFetch.front() == kSplash);
  r.f.revert("model done");
}

// The direct mapping cache: a swapchain's surfaces keep their SMMU windows across frames (no map, no per-page TLB invalidate),
// a changed backing is unmapped with its TLB invalidation acknowledged before the new pages are listed, and a bounded LRU keeps
// at most kSlots windows, each pinning its surface, descriptor and wired pages until it is unmapped and released.
static void testDirectMappingCache()
{
  const uint64_t bytes = kSplashStride * kPanelHeight;
  const auto show = [](Rig &rig, FakeSurface *target) {
    auto request = directRequest(rig, target);
    CHECK(rig.f.requestDirect(request) == kPianoDpuFlipShown);
  };
  {   // A three-surface swapchain: three maps, then 30 frames with none; the shown frame holds the one display lease.
    Rig r;
    CHECK(r.ready());
    directCrossbar(r);
    r.f.cfg.directScanout = true;
    r.f.sharedContext = r.hw.sharedSmmu = true;
    FakeSurface a(0x8c3000000ull, bytes), b(0x8d3000000ull, bytes), c(0x8e3000000ull, bytes);
    FakeSurface *surfaces[3] = {&a, &b, &c};
    PianoDpuDirectRequest q[3];
    for (unsigned i = 0; i < 3; ++i) q[i] = directRequest(r, surfaces[i]);
    for (unsigned i = 0; i < 3; ++i) {
      CHECK(r.f.requestDirect(q[i]) == kPianoDpuFlipShown);
      CHECK(r.f.st.maps == i + 1 && r.f.st.evictions == 0);
      CHECK(surfaces[i]->refs == 1 && surfaces[i]->lease.references == 1 && r.hw.liveCookies == int(i) + 1);
    }
    CHECK(a.refs == 1 && b.refs == 1 && c.refs == 1 && r.f.st.maps == 3);
    CHECK(a.lease.references == 0 && b.lease.references == 0 && c.lease.references == 1);
    CHECK(a.lease.drops == 1 && b.lease.drops == 1 && c.lease.drops == 0);
    CHECK(a.md.wired == 1 && b.md.wired == 1 && c.md.wired == 1);
    const uint64_t maps = r.f.st.maps, evictions = r.f.st.evictions;
    const unsigned invalidations = r.hw.invalidations();
    for (unsigned n = 0; n < 30; ++n) {
      const unsigned i = n % 3;
      auto request = directRequest(r, surfaces[i]);
      CHECK(r.f.requestDirect(request) == kPianoDpuFlipShown);
      CHECK(surfaces[i]->refs == 1 && surfaces[i]->lease.references == 1);
      CHECK(a.lease.references + b.lease.references + c.lease.references == 1);
      CHECK(r.f.st.maps == maps && r.f.st.evictions == evictions && r.hw.invalidations() == invalidations);
      CHECK(r.hw.liveCookies == 3 && r.f.slots.shown >= 0 &&
            sm::lookup(r.f.tables, sm::slotIova(unsigned(r.f.slots.shown))).pa == surfaces[i]->pages[0]);
      CHECK(a.md.wired == 1 && b.md.wired == 1 && c.md.wired == 1);
    }
    CHECK(r.dpu.lastFetch.front() == c.pages.front());
    auto shadow = directRequest(r, nullptr);
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !r.f.directBusy());
    CHECK(!c.refs && a.refs == 1 && b.refs == 1 && r.hw.liveCookies == 2);   // c was shown: retired; a, b stay cached
    CHECK(!a.lease.references && !b.lease.references && !c.lease.references);
    CHECK(a.md.wired == 1 && b.md.wired == 1 && c.md.wired == 0);
    r.f.revert("model done");
    CHECK(!a.refs && !b.refs && !c.refs && !r.hw.liveCookies);
  }
  {   // The same descriptor with another layout: the cached window is unmapped, its TLB entries invalidated, then mapped again.
    Rig r;
    CHECK(r.ready());
    directCrossbar(r);
    r.f.cfg.directScanout = true;
    r.f.sharedContext = r.hw.sharedSmmu = true;
    const uint64_t allocation = bytes + 262144;
    FakeSurface a(0x8c3000000ull, allocation), b(0x8d3000000ull, allocation);
    show(r, &a);
    show(r, &b);
    const uint64_t maps = r.f.st.maps, evictions = r.f.st.evictions;
    const unsigned invalidations = r.hw.invalidations();
    auto resized = directRequest(r, &a);
    resized.flip.rowBytes = 12864;
    CHECK(r.f.requestDirect(resized) == kPianoDpuFlipShown && r.f.current.stride == 12864);
    CHECK(r.f.st.maps == maps + 1 && r.f.st.evictions == evictions + 1);
    CHECK(r.hw.invalidations() == invalidations + 2);   // unmap the old window, map the new layout
    CHECK(a.refs == 1 && b.refs == 1 && a.lease.references == 1 && !b.lease.references && a.md.wired == 1);
    CHECK(sm::lookup(r.f.tables, r.f.current.base).pa == a.pages[0] && r.dpu.lastFetch.front() == a.pages[0]);
    r.f.revert("model done");
    CHECK(!a.refs && !b.refs && !r.hw.liveCookies);
  }
  {   // Another descriptor and page list for the same surface (a re-allocation): the old mapping goes before the new one.
    Rig r;
    CHECK(r.ready());
    directCrossbar(r);
    r.f.cfg.directScanout = true;
    r.f.sharedContext = r.hw.sharedSmmu = true;
    FakeSurface a(0x8c3000000ull, bytes), b(0x8d3000000ull, bytes);
    show(r, &a);
    show(r, &b);
    a.memoryAlt = &a.memoryAlt;
    const uint64_t newLength = bytes + 65536, newBase = 0x8f8000000ull;
    a.length = newLength;
    a.pages.clear();
    for (uint64_t pa = newBase, end = newBase + newLength; pa < end; pa += 4096) a.pages.push_back(pa);
    const uint64_t maps = r.f.st.maps, evictions = r.f.st.evictions;
    const unsigned invalidations = r.hw.invalidations();
    auto reallocated = directRequest(r, &a);
    reallocated.flip.memory = a.memoryAlt;
    CHECK(r.f.requestDirect(reallocated) == kPianoDpuFlipShown);
    CHECK(r.f.st.maps == maps + 1 && r.f.st.evictions == evictions + 1);
    CHECK(r.hw.invalidations() == invalidations + 2);
    CHECK(r.f.slots.find(&a, &a.length) == -1 && r.f.slots.find(&a, a.memoryAlt) >= 0);
    CHECK(r.f.slots.slot[r.f.slots.shown].key == &a && r.f.slots.slot[r.f.slots.shown].key2 == a.memoryAlt);
    CHECK(r.f.slots.slot[r.f.slots.shown].pages == unsigned(a.pages.size()));
    CHECK(sm::lookup(r.f.tables, r.f.current.base).pa == newBase && r.dpu.lastFetch.front() == newBase);
    CHECK(a.refs == 1 && b.refs == 1 && a.lease.references == 1 && !b.lease.references && a.md.wired == 1);
    r.f.revert("model done");
    CHECK(!a.refs && !b.refs && !r.hw.liveCookies);
  }
  {   // More unique surfaces than windows: bounded LRU eviction, never the shown one; shadow leaves the cached ones mapped.
    Rig r;
    CHECK(r.ready());
    directCrossbar(r);
    r.f.cfg.directScanout = true;
    r.f.sharedContext = r.hw.sharedSmmu = true;
    FakeSurface a(0x8c3000000ull, bytes), b(0x8d3000000ull, bytes), c(0x8e3000000ull, bytes), d(0x8f3000000ull, bytes),
               e(0x903000000ull, bytes), f(0x913000000ull, bytes);
    FakeSurface *surfaces[6] = {&a, &b, &c, &d, &e, &f};
    for (unsigned i = 0; i < 4; ++i) show(r, surfaces[i]);
    CHECK(r.f.st.maps == 4 && r.f.st.evictions == 0 && r.hw.liveCookies == 4);
    CHECK(a.refs == 1 && b.refs == 1 && c.refs == 1 && d.refs == 1);
    CHECK(a.lease.references == 0 && b.lease.references == 0 && c.lease.references == 0 && d.lease.references == 1);
    unsigned invalidations = r.hw.invalidations();
    show(r, &e);
    CHECK(!a.refs && b.refs == 1 && c.refs == 1 && d.refs == 1 && e.refs == 1 && r.hw.liveCookies == 4);
    CHECK(r.f.st.maps == 5 && r.f.st.evictions == 1 && r.hw.invalidations() == invalidations + 2);
    CHECK(e.lease.references == 1 && d.lease.references == 0 && b.lease.references == 0 && c.lease.references == 0);
    invalidations = r.hw.invalidations();
    show(r, &f);
    CHECK(!a.refs && !b.refs && c.refs == 1 && d.refs == 1 && e.refs == 1 && f.refs == 1 && r.hw.liveCookies == 4);
    CHECK(r.f.st.maps == 6 && r.f.st.evictions == 2 && r.hw.invalidations() == invalidations + 2);
    CHECK(f.lease.references == 1 && c.lease.references == 0 && d.lease.references == 0 && e.lease.references == 0);
    invalidations = r.hw.invalidations();
    show(r, nullptr);
    CHECK(!f.refs && c.refs == 1 && d.refs == 1 && e.refs == 1 && r.hw.liveCookies == 3);
    CHECK(r.f.st.evictions == 3 && r.hw.invalidations() == invalidations + 1);
    CHECK(!c.lease.references && !d.lease.references && !e.lease.references && !f.lease.references);
    r.f.revert("model done");
    CHECK(!a.refs && !b.refs && !c.refs && !d.refs && !e.refs && !f.refs && !r.hw.liveCookies);
  }
}

// The clean of a direct frame (GitHub #29): between the GPU's fence and the flush, so its time is taken from the frame. A backing
// whose pages stay write-combined is cleaned once, as in an ordinary flip and with the same epoch. Everything else as before: whole.
static void testDirectCleanOnce()
{
  const uint64_t bytes = kSplashStride * kPanelHeight;
  Rig r;
  CHECK(r.ready());
  directCrossbar(r);
  r.f.cfg.directScanout = true;
  r.f.sharedContext = r.hw.sharedSmmu = true;
  FakeSurface a(0x8c3000000ull, bytes), b(0x8d3000000ull, bytes), c(0x8e3000000ull, bytes);
  FakeSurface *surfaces[3] = {&a, &b, &c};
  uint64_t frames = 0;
  // One frame of the swapchain; what it took from the fence to the flush.
  const auto show = [&](FakeSurface *target) {
    auto request = directRequest(r, target);
    CHECK(r.f.requestDirect(request) == kPianoDpuFlipShown);
    CHECK(r.f.st.flips == ++frames && frames == r.f.st.cleanInits + r.f.st.cleanSkips + r.f.st.cleanFull);
    return request.flip.workUs;
  };
  uint32_t first = 0;
  for (FakeSurface *s : surfaces) first = show(s);
  CHECK(r.f.st.cleans == 3 && r.f.st.cleanInits == 3 && r.hw.walks == 3 && r.hw.cleanBytes == bytes && !r.hw.cleanOffset);
  const uint64_t cleanUs = r.f.st.cleanUs;
  CHECK(cleanUs >= 300 && first >= 100);   // the model's clean is 100 us
  for (unsigned n = 0; n < 30; ++n) CHECK(show(surfaces[n % 3]) < 100);
  CHECK(r.f.st.cleans == 3 && r.f.st.cleanSkips == 30 && r.hw.walks == 3 && r.f.st.cleanUs == cleanUs);

  // The kernel changed an attribute: that window is mapped anew, read once and cleaned whole, the others are not.
  a.setCacheable(0, 1, true);
  a.setCacheable(0, 1, false);
  for (unsigned n = 0; n < 6; ++n) show(surfaces[n % 3]);
  CHECK(r.f.st.cleans == 4 && r.f.st.cleanInits == 4 && r.f.st.cleanSkips == 35 && r.hw.walks == 4);
  // One cacheable page: cleaned whole for every frame, read once.
  a.setCacheable(7, 1, true);
  for (unsigned n = 0; n < 6; ++n) show(surfaces[n % 3]);
  CHECK(r.f.st.cleans == 6 && r.f.st.cleanInits == 5 && r.f.st.cleanFull == 1 && r.f.st.cleanSkips == 39 && r.hw.walks == 5);
  CHECK(r.hw.cleanBytes == bytes && r.f.st.cleanReasons[unsigned(CleanReason::attributes)] == 1);
  // No answer from the kernel, or another cache mode: nothing is known of the window, cleaned for every frame.
  const uint64_t generation = b.generation;
  for (unsigned i = 0; i < 2; ++i) {
    if (i) b.cacheMode = 0;
    else b.generation = 0;
    const uint64_t cleans = r.f.st.cleans, full = r.f.st.cleanFull;
    for (unsigned n = 0; n < 3; ++n) {
      show(&b);
      show(&c);
    }
    CHECK(r.f.st.cleans == cleans + 3 && r.f.st.cleanFull == full + 3);
    b.generation = generation;
  }
  b.cacheMode = kSurfaceWriteCombined;
  show(&b);   // known again only after a clean of its own
  CHECK(r.f.st.cleanInits == 6);
  // An ordinary flip and a direct frame of the same window share what is known of it.
  auto shadow = directRequest(r, nullptr);
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
  const uint64_t cleans = r.f.st.cleans;
  auto ordinary = req(&c);
  CHECK(r.f.request(ordinary, true) == kPianoDpuFlipShown);
  ++frames;
  CHECK(r.f.st.cleans == cleans);
  show(&b);   // the return to the shadow let go of b's window: mapped and cleaned again
  show(&c);
  CHECK(r.f.st.cleans == cleans + 1);
  r.f.revert("model done");
  CHECK(!a.refs && !b.refs && !c.refs && !r.hw.liveCookies);
  printf("PianoDpu direct clean: a write-combined backing once, %llu of %llu frames with the barrier alone\n",
         (unsigned long long)r.f.st.cleanSkips, (unsigned long long)frames);
}

// A direct cache hit on a window still pending or held by an ordinary flip's unanswered flush: any refusal keeps the window
// mapped and pinned (no eviction, no unmap) as that flip left it, with the lease the request brought, and asks for the shadow. The
// shadow's drain ends the lease and the marks.
static void testDirectCacheHeldRejection()
{
  const uint64_t bytes = kSplashStride * kPanelHeight;
  enum class Refusal { clean, fence, stale };
  for (Refusal refusal : {Refusal::clean, Refusal::fence, Refusal::stale}) {
    Rig r;
    CHECK(r.ready());
    directCrossbar(r);
    r.f.cfg.directScanout = true;
    r.f.sharedContext = r.hw.sharedSmmu = true;
    FakeSurface a(0x8d0000000ull, bytes), b(0x8e0000000ull, bytes);
    PianoDpuFlipRequest qa = req(&a), qb = req(&b);
    CHECK(r.f.request(qa) == kPianoDpuFlipShown && a.refs == 1);
    r.dpu.latchNever = true;
    CHECK(r.f.request(qb) == kPianoDpuFlipLatch);
    CHECK(r.f.rec.held == 2 && r.f.slots.pending == 1 && r.f.slots.shown == 0);
    const int slot = r.f.slots.find(&b, qb.memory);
    CHECK(slot == 1 && a.refs == 1 && b.refs == 1 && b.lease.references == 0);
    r.dpu.latchNever = false;
    r.hw.advance(9000);   // frames flow: the settle's program latches, software still holds the slot until a request sees it
    CHECK(r.dpu.pendingFlush == 0 && r.f.rec.held == 2 && r.f.slots.pending == 1 && b.refs == 1);
    const uint32_t iova = sm::slotIova(unsigned(slot));
    const unsigned invalidations = r.hw.invalidations();
    const uint64_t evictions = r.f.st.evictions, maps = r.f.st.maps;
    if (refusal == Refusal::clean) r.hw.failCleanBytes = UINT64_MAX;
    if (refusal == Refusal::fence) r.hw.duringDirectClean = [&] { b.lease.effective = false; };
    if (refusal == Refusal::stale) r.hw.duringDirectClean = [&] { b.seed += 1; };
    auto direct = directRequest(r, &b);
    const auto flushes = r.dpu.flushWrites;
    CHECK(r.f.requestDirect(direct) == kPianoDpuFlipIndeterminate && r.dpu.flushWrites == flushes);
    CHECK(r.f.slots.slot[slot].key == &b && r.f.slots.slot[slot].key2 == qb.memory && !r.f.slots.slot[slot].quarantined);
    CHECK(r.f.rec.held == 2 && r.f.slots.pending == 1 && r.f.directBusy() && !r.f.directFailed);
    CHECK(sm::lookup(r.f.tables, iova).pa == b.pages[0]);
    CHECK(a.refs == 1 && b.refs == 1 && r.hw.liveCookies == 2);
    CHECK(r.f.st.evictions == evictions && r.f.st.maps == maps && r.hw.invalidations() == invalidations);
    CHECK(b.lease.references == 1);
    r.hw.duringDirectClean = {};
    r.hw.failCleanBytes = 0;
    b.lease.effective = true;
    b.seed = 1;
    auto shadow = directRequest(r, nullptr);
    const auto streak = r.f.rec.streak;
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && r.dpu.flushWrites == flushes + 1);
    CHECK(!r.f.rec.held && r.f.slots.pending == -1 && r.f.slots.shown == -1 && !b.lease.references && b.lease.drops == 1);
    CHECK(r.f.rec.streak == streak);   // a refusal is no failed frame
    direct = directRequest(r, &b);
    CHECK(r.f.requestDirect(direct) == kPianoDpuFlipShown && b.lease.references == 1 && r.f.rec.held == 0);
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
    CHECK(!r.f.directBusy() && r.f.slots.pending == -1 && r.f.slots.shown == -1 && !sm::lookup(r.f.tables, iova).ok);
    CHECK(!b.lease.references);
    r.f.revert("model done");
    CHECK(!a.refs && !b.refs && !r.hw.liveCookies);
  }
  {   // A window only held (the pending slot is another): the refusal keeps it mapped, pinned and leased until the shadow drained it.
    Rig r;
    CHECK(r.ready());
    directCrossbar(r);
    r.f.cfg.directScanout = true;
    r.f.sharedContext = r.hw.sharedSmmu = true;
    FakeSurface a(0x8d0000000ull, bytes), b(0x8e0000000ull, bytes), c(0x8f0000000ull, bytes);
    PianoDpuFlipRequest qa = req(&a), qb = req(&b), qc = req(&c);
    CHECK(r.f.request(qa) == kPianoDpuFlipShown);
    r.dpu.latchNever = true;
    CHECK(r.f.request(qb) == kPianoDpuFlipLatch && r.f.request(qc) == kPianoDpuFlipLatch);
    CHECK(r.f.rec.held == 6 && r.f.slots.pending == 2 && r.f.slots.shown == 0);
    r.dpu.latchNever = false;
    r.hw.advance(9000);
    CHECK(r.dpu.pendingFlush == 0 && r.f.rec.held == 6 && r.f.slots.pending == 2);
    const int slot = r.f.slots.find(&b, qb.memory);
    CHECK(slot == 1 && a.refs == 1 && b.refs == 1 && c.refs == 1 && b.lease.references == 0);
    const uint32_t iova = sm::slotIova(unsigned(slot));
    const unsigned invalidations = r.hw.invalidations();
    const uint64_t evictions = r.f.st.evictions, maps = r.f.st.maps;
    r.hw.failCleanBytes = UINT64_MAX;
    auto direct = directRequest(r, &b);
    CHECK(r.f.requestDirect(direct) == kPianoDpuFlipIndeterminate);
    CHECK(r.f.slots.slot[slot].key == &b && r.f.slots.slot[slot].key2 == qb.memory && !r.f.slots.slot[slot].quarantined);
    CHECK(r.f.rec.held == 6 && r.f.slots.pending == 2 && r.f.slots.shown == 0 && r.f.directBusy());
    CHECK(sm::lookup(r.f.tables, iova).pa == b.pages[0]);
    CHECK(a.refs == 1 && b.refs == 1 && c.refs == 1 && r.hw.liveCookies == 3);
    CHECK(r.f.st.evictions == evictions && r.f.st.maps == maps && r.hw.invalidations() == invalidations);
    CHECK(b.lease.references == 1);
    r.hw.failCleanBytes = 0;
    auto shadow = directRequest(r, nullptr);
    CHECK(r.f.request(qb) == kPianoDpuFlipPaused && r.f.requestDirect(shadow) == kPianoDpuFlipShown);
    CHECK(!r.f.directBusy() && !b.lease.references && b.lease.drops == 1 && !r.f.rec.held && b.refs == 1 && !a.refs && !c.refs);
    // The next ordinary flip of it is served from the same window.
    CHECK(r.f.request(qb) == kPianoDpuFlipShown && r.f.rec.held == 0 && r.f.slots.shown == slot && r.f.st.maps == maps);
    CHECK(sm::lookup(r.f.tables, iova).pa == b.pages[0]);
    r.f.revert("model done");
    CHECK(!a.refs && !b.refs && !c.refs && !r.hw.liveCookies);
  }
  {   // Without a refusal the held window is shown as it is: no map, no eviction, one lease, retired by shadow.
    Rig r;
    CHECK(r.ready());
    directCrossbar(r);
    r.f.cfg.directScanout = true;
    r.f.sharedContext = r.hw.sharedSmmu = true;
    FakeSurface a(0x8d0000000ull, bytes), b(0x8e0000000ull, bytes);
    PianoDpuFlipRequest qa = req(&a), qb = req(&b);
    CHECK(r.f.request(qa) == kPianoDpuFlipShown);
    r.dpu.latchNever = true;
    CHECK(r.f.request(qb) == kPianoDpuFlipLatch && r.f.rec.held == 2 && r.f.slots.pending == 1);
    const uint64_t maps = r.f.st.maps, evictions = r.f.st.evictions;
    r.dpu.latchNever = false;
    r.hw.advance(9000);
    CHECK(r.dpu.pendingFlush == 0 && r.f.rec.held == 2 && r.f.slots.pending == 1);
    auto direct = directRequest(r, &b);
    CHECK(r.f.requestDirect(direct) == kPianoDpuFlipShown);
    CHECK(r.f.st.maps == maps && r.f.st.evictions == evictions && r.f.slots.shown == 1 && r.f.slots.pending == -1);
    CHECK(r.f.rec.held == 0 && b.lease.references == 1 && b.lease.drops == 0 && a.refs == 1 && b.refs == 1);
    auto shadow = directRequest(r, nullptr);
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !r.f.directBusy());
    CHECK(!b.lease.references && b.lease.drops == 1 && a.lease.references == 0);
    r.f.revert("model done");
    CHECK(!a.refs && !b.refs && !r.hw.liveCookies);
  }
}

static void testModeQuarantineHoldsScanout()
{
  for (bool direct : {false, true}) {
    Rig r;
    CHECK(r.ready());
    r.f.cfg.watchS = 1;
    const uint64_t bytes = kSplashStride * kPanelHeight;
    FakeSurface a(0x8c3000000ull, bytes), b(0x8d3000000ull, bytes);
    auto next = req(&b), boot = req(nullptr);
    auto shadow = directRequest(r, nullptr);
    if (direct) {
      directCrossbar(r);
      r.f.cfg.directScanout = true;
      auto first = directRequest(r, &a), second = directRequest(r, &b);
      CHECK(r.f.requestDirect(first) == kPianoDpuFlipShown);
      r.dpu.latchNever = true;
      CHECK(r.f.requestDirect(second) == kPianoDpuFlipIndeterminate);
      CHECK(b.refs == 1 && b.lease.references == 1);
    } else {
      auto first = req(&a);
      CHECK(r.f.request(first) == kPianoDpuFlipShown);
    }
    CHECK(r.f.watching() && a.refs == 1);
    const int shown = r.f.slots.shown, pending = r.f.slots.pending;
    const auto before = r.f.current;
    const auto dpuWrites = r.dpu.writes.size(), smmuWrites = r.smmu.writes.size();
    r.f.quarantine();
    r.dpu.latchNever = false;
    CHECK(!r.f.watching());
    r.f.watch();
    CHECK(r.f.request(next) == kPianoDpuFlipIndeterminate);
    CHECK(r.f.request(boot) == kPianoDpuFlipIndeterminate);
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate);
    CHECK(!r.f.startServing(r.s, r.m, false));
    CHECK(r.f.slots.shown == shown && r.f.slots.pending == pending && flip::sameTarget(before, r.f.current));
    CHECK(r.dpu.writes.size() == dpuWrites && r.smmu.writes.size() == smmuWrites);
    CHECK(a.refs == 1 && (direct ? a.lease.references == 1 && b.refs == 1 && b.lease.references == 1 : !b.refs));
    // End the model's lifetime without performing a hardware retirement.
    for (auto &slot : r.f.slots.slot)
      if (slot.cookie) r.hw.surfaceRelease(slot.cookie);
    CHECK(!r.hw.liveCookies && !a.refs && !b.refs);
  }
}

static void testDirectFaultOwnership()
{
  for (bool sibling : {false, true}) {
    Rig r;
    CHECK(r.ready());
    directCrossbar(r);
    r.f.cfg.directScanout = true;
    r.f.sharedContext = r.hw.sharedSmmu = true;
    FakeSurface surface(0x8c3000000ull, kSplashStride * kPanelHeight);
    auto frame = directRequest(r, &surface), shadow = directRequest(r, nullptr);
    CHECK(r.f.requestDirect(frame) == kPianoDpuFlipShown);
    r.smmu.fault(sibling ? external::kSurfaces.iova(0) : r.f.current.base, 3, 2);
    r.f.watch();
    CHECK(!faultPending(r) && r.f.st.faults[sibling] == 1 && r.f.directUncertain == !sibling);
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
    CHECK(r.dpu.act(0, kSrc0Addr) == kSplash && r.dpu.act(1, kSrc0Addr) == kSplash);
    CHECK(!surface.refs && surface.lease.drops == 1 && !r.hw.liveCookies);
  }
}

// A direct frame that faulted or underran goes back to the shadow and its lease with it, and the next one is direct again. A streak
// gives flips up for a while.
static void testDirectFailedFrame()
{
  for (bool faulted : {false, true}) {
    Rig r;
    CHECK(r.ready());
    directCrossbar(r);
    r.f.cfg.directScanout = true;
    FakeSurface a(0x8c3000000ull, kSplashStride * kPanelHeight), b(0x8d3000000ull, kSplashStride * kPanelHeight);
    auto qa = directRequest(r, &a), qb = directRequest(r, &b), shadow = directRequest(r, nullptr);
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
    const auto fail = [&] {
      if (faulted) r.smmu.badWindow = sm::slotIova(unsigned(r.f.slots.victim()));
      else r.dpu.underrunNext = true;
    };
    fail();
    CHECK(r.f.requestDirect(qb) == kPianoDpuFlipIndeterminate && a.refs == 1 && b.refs == 1);   // both leases until the shadow drained
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !a.refs && !b.refs && !faultPending(r));
    CHECK(r.f.state == State::ready && r.f.rec.streak == 1 && r.f.st.faults[0] == faulted && !r.f.st.faults[1]);
    r.smmu.badWindow = 0;
    CHECK(r.f.requestDirect(qb) == kPianoDpuFlipShown && r.f.rec.streak == 0 && b.refs == 1);
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
    for (unsigned i = 1; i <= r.f.cfg.missStreak; ++i) {
      fail();
      CHECK(r.f.requestDirect(qa) == kPianoDpuFlipIndeterminate && r.f.requestDirect(shadow) == kPianoDpuFlipShown);
      r.smmu.badWindow = 0;
      CHECK(r.f.suspended() == (i == r.f.cfg.missStreak) && r.f.state == State::ready);
    }
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipOff && !a.refs && !b.refs && !r.hw.liveCookies);
  }
}

// Which windows hold a producer's lease. The GPU cannot write a leased surface, and only a direct return to the shadow asks for the
// leases back: with no direct frame out (directBusy) there is nobody left to end one.
static unsigned windowLeases(Rig &r)
{
  unsigned n = 0;
  for (const auto &slot : r.f.slots.slot)
    n += slot.cookie && static_cast<Cookie *>(slot.cookie)->lease;
  return n;
}
static bool leasesOwned(Rig &r) { return !windowLeases(r) || r.f.directBusy(); }

// The lease ends with the last frame that can fetch the surface (pad1 2026-12-30: two Submits of WindowServer were each refused for
// their whole 5 s on a surface the panel had left). The guard: it is held at every frame start until the shadow has latched and both
// links have drained the frame before it.
static void testDirectLeaseEnds()
{
  constexpr uint64_t bytes = kSplashStride * kPanelHeight;
  const auto prepare = [](Rig &r) {
    CHECK(r.ready());
    directCrossbar(r);
    r.f.cfg.directScanout = true;
  };
  // The return to the boot framebuffer did not latch in time (bootPending) and lands with the direct frame's flush, or with the
  // shadow's. Either latch forgets which window was pending.
  for (bool frameLatches : {true, false}) {
    Rig r;
    prepare(r);
    FakeSurface ordinary(0x8c3000000ull, bytes), a(0x8d3000000ull, bytes);
    auto frame = req(&ordinary), boot = req(nullptr);
    CHECK(r.f.request(frame) == kPianoDpuFlipShown);
    r.dpu.latchNever = true;
    CHECK(r.f.request(boot) == kPianoDpuFlipLatch && r.f.bootPending);
    r.dpu.latchNever = false;
    r.hw.advance(9000);
    CHECK(!r.dpu.pendingFlush && r.dpu.lastFetch.front() == kSplash);
    auto direct = directRequest(r, &a), shadow = directRequest(r, nullptr);
    if (frameLatches) r.dpu.underrunNext = true;
    else r.dpu.latchNever = true;
    CHECK(r.f.requestDirect(direct) == kPianoDpuFlipIndeterminate && a.lease.references == 1 && r.f.directBusy());
    r.dpu.latchNever = false;
    r.hw.beforeFrame = [&] { CHECK(a.lease.references == 1); };
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
    r.hw.beforeFrame = {};
    CHECK(r.dpu.lastFetch.front() == kSplash && !r.f.directBusy());
    CHECK(!a.lease.references && leasesOwned(r));
    r.f.revert("model done");
    CHECK(!r.hw.liveCookies);
  }
  // The shadow latched and drained. Underruns of the way there are counted, and hold neither the lease nor the display.
  for (bool failed : {false, true}) {
    Rig r;
    prepare(r);
    FakeSurface a(0x8c3000000ull, bytes), b(0x8d3000000ull, bytes);
    auto qa = directRequest(r, &a), qb = directRequest(r, &b), shadow = directRequest(r, nullptr);
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
    r.hw.beforeFrame = [&] { r.dpu.underrunNext = true; };   // every frame, as with a starved memory path
    if (failed) CHECK(r.f.requestDirect(qb) == kPianoDpuFlipIndeterminate && b.lease.references == 1);
    CHECK(a.lease.references == 1);
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
    CHECK(r.dpu.lastFetch.front() == kSplash && !r.f.directBusy() && !a.lease.references && !b.lease.references && leasesOwned(r));
    CHECK(r.f.st.underrunFrames == 1 && r.f.state == State::ready);
    r.hw.beforeFrame = {};
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown && r.f.requestDirect(shadow) == kPianoDpuFlipShown);
    r.f.revert("model done");
    CHECK(!r.hw.liveCookies);
  }
  // A fault nobody can attribute (testDirectReturnFault): the producer has its surface back at the shadow's drain, and flips go on.
  {
    Rig r;
    prepare(r);
    r.f.sharedContext = r.hw.sharedSmmu = true;
    FakeSurface a(0x8c3000000ull, bytes);
    auto qa = directRequest(r, &a), shadow = directRequest(r, nullptr);
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
    r.smmu.fault(external::kSurfaces.iova(0), 3, 2);
    r.smmu.fault(r.f.current.base, 3, 2);
    r.f.watch();
    CHECK(r.f.directUncertain && faultPending(r) && a.lease.references == 1);
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
    CHECK(r.dpu.act(0, kSrc0Addr) == kSplash && r.dpu.act(1, kSrc0Addr) == kSplash);
    CHECK(!a.lease.references && !r.f.directBusy() && !r.hw.liveCookies && r.f.state == State::ready && !faultPending(r));
  }
  // A stuck TLB sync keeps the window's pin and mapping, not the producer's lease: the pipes are off the surface.
  {
    Rig r;
    prepare(r);
    FakeSurface a(0x8c3000000ull, bytes);
    auto qa = directRequest(r, &a), shadow = directRequest(r, nullptr);
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
    r.smmu.syncStuck = true;
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !r.f.directBusy());
    CHECK(r.dpu.lastFetch.front() == kSplash && a.refs == 1 && a.md.wired == 1 && !a.lease.references);
    r.smmu.syncStuck = false;
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown && a.refs == 1 && a.md.wired == 1);
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !a.refs && !a.md.wired);
  }
  // The guard. A shadow flush the panel did not take, or one link did not drain, ends no lease.
  for (bool accepted : {false, true}) {
    Rig r;
    prepare(r);
    FakeSurface a(0x8c3000000ull, bytes);
    auto qa = directRequest(r, &a), shadow = directRequest(r, nullptr);
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
    (accepted ? r.dpu.rightStalled : r.dpu.latchNever) = true;
    for (unsigned i = 0; i < 3; ++i)
      CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate && a.lease.references == 1 && a.refs == 1 && r.f.directBusy());
    r.dpu.rightStalled = r.dpu.latchNever = false;
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !a.lease.references && !a.refs);
  }
  // The same guard when flips are given up or go off for the boot under a direct frame. The return to the shadow is still answered then.
  for (bool off : {false, true}) {
    Rig r;
    prepare(r);
    FakeSurface a(0x8c3000000ull, bytes);
    auto qa = directRequest(r, &a), shadow = directRequest(r, nullptr);
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
    r.dpu.rightStalled = true;   // CTL takes the shadow, the right link still scans the frame before it
    if (off) r.f.revert("model fault");
    else CHECK(!r.f.giveUp("model storm"));
    CHECK(r.f.state == State::failed && a.lease.references == 1 && a.refs == 1 && r.f.directBusy());
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate && a.lease.references == 1 && a.refs == 1);
    r.dpu.rightStalled = false;
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !a.lease.references && !a.refs && !r.f.directBusy());
  }
  // A first direct frame over an ordinary one is uncertain when flips are given up, or the watch finds a fault: a give-up that lands
  // lets the windows go, and the watch leaves them to the return. Either way the display ends not busy with them (else the panel never
  // sleeps again and the shadow is asked for forever).
  for (bool lost : {false, true}) {
    Rig r;
    prepare(r);
    r.f.sharedContext = r.hw.sharedSmmu = true;
    r.f.cfg.missStreak = 1;
    FakeSurface ordinary(0x8c3000000ull, bytes), a(0x8d3000000ull, bytes);
    auto frame = req(&ordinary);
    auto direct = directRequest(r, &a), shadow = directRequest(r, nullptr);
    CHECK(r.f.request(frame) == kPianoDpuFlipShown);
    r.dpu.latchNever = true;
    CHECK(r.f.requestDirect(direct) == kPianoDpuFlipIndeterminate && !r.f.directShown && a.lease.references == 1);
    r.dpu.latchNever = false;
    r.hw.advance(9000);
    if (lost) {
      r.smmu.fault(external::kSurfaces.iova(0), 3, 2);
      r.smmu.fault(r.f.current.base, 3, 2);
      r.f.watch();
      CHECK(r.f.directBusy() && a.lease.references == 1 && r.f.requestDirect(shadow) == kPianoDpuFlipShown);
    } else {
      r.f.giveUp("model storm");
    }
    CHECK(r.f.state == State::ready && !a.refs && !a.lease.references && !r.hw.liveCookies);
    CHECK(!r.f.directBusy() && leasesOwned(r));
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
  }
}

// A refusal before the flush leaves the display as it was: no lease taken over, nothing uncertain, the frame on the panel still served.
static void testDirectRefusedBeforeFlush()
{
  constexpr uint64_t bytes = kSplashStride * kPanelHeight;
  enum class Refusal { clean, fence, stale, evict, map };
  for (bool shown : {false, true})
    for (Refusal refusal : {Refusal::clean, Refusal::fence, Refusal::stale, Refusal::evict, Refusal::map}) {
      Rig r;
      CHECK(r.ready());
      directCrossbar(r);
      r.f.cfg.directScanout = true;
      FakeSurface a(0x8c3000000ull, bytes), b(0x8d3000000ull, bytes), c(0x8e3000000ull, bytes);
      auto qa = directRequest(r, &a), qb = directRequest(r, &b), qc = directRequest(r, &c), shadow = directRequest(r, nullptr);
      if (refusal == Refusal::clean || refusal == Refusal::fence || refusal == Refusal::stale) {   // b cached
        b.cacheMode = 0;   // cleaned for every frame: the refusal comes at that clean
        auto cached = req(&b);
        CHECK(shown ? r.f.requestDirect(qb) == kPianoDpuFlipShown : r.f.request(cached) == kPianoDpuFlipShown);
      } else if (refusal == Refusal::evict) {   // b cached with another backing: it goes before the new one is mapped
        auto cached = req(&b);
        CHECK(shown ? r.f.requestDirect(qb) == kPianoDpuFlipShown : r.f.request(cached) == kPianoDpuFlipShown);
        qb.flip.memory = b.memoryAlt = &b.memoryAlt;
      }
      auto under = req(&c);
      CHECK(shown ? r.f.requestDirect(qa) == kPianoDpuFlipShown : r.f.request(under) == kPianoDpuFlipShown);
      if (refusal == Refusal::clean) r.hw.failCleanBytes = UINT64_MAX;
      if (refusal == Refusal::fence) r.hw.duringDirectClean = [&] { b.lease.effective = false; };
      if (refusal == Refusal::stale) r.hw.duringDirectClean = [&] { b.seed += 1; };
      if (refusal == Refusal::evict || refusal == Refusal::map) r.smmu.syncStuck = true;
      const auto flushes = r.dpu.flushWrites;
      const uint32_t want = refusal == Refusal::clean ? kPianoDpuFlipClean : refusal == Refusal::fence ? kPianoDpuFlipFence :
                            refusal == Refusal::stale ? kPianoDpuFlipStale : kPianoDpuFlipMemory;
      CHECK(r.f.requestDirect(qb) == want && r.dpu.flushWrites == flushes);
      CHECK(!r.f.directUncertain && !r.f.directFailed && r.f.directBusy() == shown && !b.lease.references && leasesOwned(r));
      CHECK(windowLeases(r) == shown && a.lease.references == shown);
      r.hw.failCleanBytes = 0;
      r.hw.duringDirectClean = {};
      r.smmu.syncStuck = false;
      // The next frame is direct again, and a window left behind by the stuck invalidation is taken back with it.
      auto next = shown ? qc : qa;
      CHECK(r.f.requestDirect(next) == kPianoDpuFlipShown);
      for (const auto &slot : r.f.slots.slot) CHECK(!slot.quarantined);
      CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !r.f.directBusy() && !windowLeases(r));
      r.f.revert("model done");
      CHECK(!r.hw.liveCookies && !a.refs && !b.refs && !c.refs);
    }
}

static void testSharedBankPrimaryRecovery()
{
  Rig r;
  CHECK(r.ready());
  r.f.sharedContext = r.hw.sharedSmmu = true;
  const auto cb = r.smmu.cb();
  const uint64_t dpPage = external::kSurfaces.iova(0) >> 12;
  r.smmu.tlb[dpPage] = 0x8c1000;
  r.smmu.writes.clear();
  const unsigned whole = r.hw.wholeInvalidations;
  FakeSurface surface(0x8c3000000ull, kSplashStride * kPanelHeight);
  auto flip = req(&surface);
  CHECK(r.f.request(flip) == kPianoDpuFlipShown);
  CHECK(r.hw.wholeInvalidations == whole + 1);
  const auto panel = r.ram.cpu;
  r.smmu.fault(external::kSurfaces.iova(0), 3, 1u << 1);
  // The external output's fault: the panel's next frame is whole, the fault is the external output's, both go on.
  r.hw.advance(9000);
  CHECK(r.dpu.lastFetch.size() == 4 && r.f.externalHealthy());
  CHECK(r.f.state == State::ready && surface.refs == 1 && r.ram.cpu == panel && !faultPending(r));
  CHECK(r.f.st.faults[1] == 1 && !r.f.st.faults[0]);
  // The panel's, found by the external output: it stays healthy, the panel's check still counts its own.
  r.smmu.fault(sm::slotIova(0), 3, 1u << 1);
  CHECK(r.f.externalHealthy() && r.f.st.faults[0] == 1);
  r.f.watch();
  CHECK(r.f.state == State::ready && r.f.watchUnderruns == 1 && surface.refs == 1);
  r.smmu.writes.clear();
  r.smmu.fault(external::kSurfaces.iova(0), 3, 1u << 1);
  r.smmu.fault(sm::slotIova(0), 3, 1u << 1); // MULTI means attribution is ambiguous
  CHECK(!r.f.externalHealthy() && faultPending(r));
  r.f.watch();
  CHECK(r.f.state == State::failed && r.f.smmuOn && !surface.refs && r.hw.wholeInvalidations == whole + 2);
  CHECK(!r.smmu.tlb.count(dpPage) && !r.hw.leafInvalidations);   // walked again, from the external output's own unchanged tables
  for (const auto &[offset, value] : r.smmu.writes)
    CHECK((offset == cb + sm::kTlbSync || offset == cb + sm::kTlbiAll) && value == UINT32_MAX);
}

// A panel window in the shared bank: 6,679 stores through the trap were 71 ms at every map and again at every unmap. One TLBIALL leaves
// no more of the window behind, in either of its views.
static void testWindowInvalidation()
{
  Rig r;
  CHECK(r.ready());
  r.f.sharedContext = r.hw.sharedSmmu = true;
  r.hw.smmuStoreUs = 10;
  const unsigned s = 0;
  const char *why = nullptr;
  const auto put = [&](unsigned pages) {
    for (unsigned i = 0; i < pages; ++i) r.f.pages[i] = 0x8c3000000ull + 4096ull * i;
    r.f.slots.slot[s].pages = pages;
    return pages;
  };
  // Entries of what the window held before, all of them stale once its tables change.
  const auto poison = [&](unsigned pages) {
    for (unsigned i = 0; i < pages + sm::kGuardPages; ++i) r.smmu.tlb[(sm::mappingIova(s, pages) >> 12) + i] = 0xbad;
  };
  const auto stale = [&] { return std::any_of(r.smmu.tlb.begin(), r.smmu.tlb.end(), [](const auto &e) { return e.second == 0xbad; }); };
  for (const unsigned size : {unsigned(kSplashStride * kPanelHeight / 4096), sm::kWidePages - sm::kGuardPages}) {
    const unsigned pages = put(size), whole = r.hw.wholeInvalidations;
    poison(pages);
    const uint64_t from = r.hw.now;
    CHECK(r.f.mapPages(s, pages, &why) && !stale());
    poison(pages);
    CHECK(r.f.unmap(s) && !stale() && !sm::lookup(r.f.tables, sm::mappingIova(s, pages)).ok);
    CHECK(r.hw.wholeInvalidations == whole + 2 && !r.hw.leafInvalidations && r.hw.now - from < 200);
  }
  // A cursor window's worth of pages goes by address and leaves the others' entries alone; one page more does not.
  const uint64_t dpPage = external::kSurfaces.iova(0) >> 12;
  r.smmu.tlb[dpPage] = 0x8c1000;
  unsigned pages = put(sm::kCursorPages - sm::kGuardPages);
  poison(pages);
  CHECK(r.f.mapPages(s, pages, &why) && !stale() && r.hw.leafInvalidations == sm::kCursorPages && r.smmu.tlb.at(dpPage) == 0x8c1000);
  pages = put(pages + 1);
  poison(pages);
  CHECK(r.f.mapPages(s, pages, &why) && !stale() && r.hw.leafInvalidations == sm::kCursorPages && !r.smmu.tlb.count(dpPage));
  // A stage 2 bank goes by IPA, whatever the size.
  r.f.plan.stage = sm::Stage::s2;
  r.hw.stage2 = true;
  r.hw.leafInvalidations = 0;
  pages = put(unsigned(kSplashStride * kPanelHeight / 4096));
  const unsigned whole = r.hw.wholeInvalidations;
  poison(pages);
  CHECK(r.f.mapPages(s, pages, &why) && !stale() && r.hw.leafInvalidations == pages + sm::kGuardPages && r.hw.wholeInvalidations == whole);
  r.f.plan.stage = sm::Stage::s1;
  r.hw.stage2 = false;
  // Without an acknowledgement neither a map nor an unmap counts, and the wait for one is short.
  r.smmu.syncStuck = true;
  const uint64_t from = r.hw.now;
  CHECK(!r.f.unmap(s) && r.hw.now - from < 10000);
  CHECK(!r.f.mapPages(s, pages, &why) && r.f.slots.slot[s].quarantined && !sm::lookup(r.f.tables, sm::slotIova(s)).ok);
  CHECK(sm::lookup(r.f.tables, uint32_t(kSplash)).pa == kSplash);
}

static uint64_t cursorStagePa(unsigned side)
{
  return kMdp + kLmBase + side * kLmStride + lmStage(overlay::kCursorStage);
}

// The firmware's words for the route as the pads' boot surveys recorded them (private ROOT-CAUSE-cursor.md: `op 80000000`, a QSEED3
// scaler no survey ever read, an unused mixer stage whose selector is not exactly 0xc0c0): the VIG pipes in pixel-extension
// override, their scaler on at 1:1 (one size in and out, unit steps), and LM1's stage 2 written over its idle word.
static void firmwareRouteWords(Rig &r)
{
  for (unsigned side = 0; side < 2; ++side) {
    const uint64_t b = kMdp + kPipes[side].base;
    r.dpu.regs[b + kOpMode] = 0x80000000;
    r.dpu.regs[b + scaler::kMode] = scaler::kRgbBilinear8;
    r.dpu.regs[b + scaler::kStepX] = r.dpu.regs[b + scaler::kStepY] = scaler::kUnityStep;
  }
  r.dpu.regs[kMdp + kLmBase + kLmStride + lmStage(2) + kLmFgSrcSel] = 0x00c0c0c0;
}

static bool readyCursor(Rig &r, bool firmware = false)
{
  if (firmware) firmwareRouteWords(r);
  r.dpu.regs[kMdp + kPipes[1].base + kOutXy] = 1600;
  for (unsigned side = 0; side < 2; ++side) {
    const uint64_t lm = kMdp + kLmBase + side * kLmStride;
    const uint64_t base = lm + lmStage(5);
    r.dpu.regs[lm + kLmBgSrcSel] = overlay::kNoSource;
    r.dpu.regs[lm + lmStage(0) + kLmFgSrcSel] = overlay::kNoSource;
    r.dpu.regs[base + kLmFgSrcSel] = 0x4140;
    r.dpu.regs[base + kLmBlendOp] = 0x400;
    r.dpu.regs[base + kLmConstAlpha] = 0xffff0000;
    r.dpu.active[cursorStagePa(side) + kLmFgSrcSel] = overlay::kNoSource;
  }
  survey(r.s, [&](uint64_t addr) { return r.dpu.rd(addr); });
  return r.ready() && r.f.cursorRoute();
}

static PianoDpuCursorRequest cursorReq(FakeSurface *glyph, int32_t x = 100, int32_t y = 100)
{
  PianoDpuCursorRequest r{};
  r.glyph = req(glyph, 512);
  r.glyph.width = r.glyph.height = 128;
  r.glyphSeed = glyph ? glyph->seed : 0;
  r.glyphW = r.glyphH = 128;
  r.x = x;
  r.y = y;
  return r;
}

static void checkCursorStage(Rig &r, bool shown)
{
  for (unsigned side = 0; side < 2; ++side)
    CHECK(r.dpu.active[cursorStagePa(side) + kLmFgSrcSel] == (shown ? 0xc004u : 0xc0c0u));
  const auto ctl = kMdp + kCtlBase;
  CHECK((r.dpu.active[ctl + kCtlFetchActive] & overlay::kCursorFetch) == (shown ? overlay::kCursorFetch : 0));
  CHECK((r.dpu.active[ctl + kCtlPipeActive] & overlay::kCursorFetch) == (shown ? overlay::kCursorFetch : 0));
}

static void testDirectCursor()
{
  using R = PianoDpuCursorResult;
  Rig r;
  CHECK(readyCursor(r, true));
  r.f.cfg.directScanout = true;
  FakeSurface a(0x8c3000000ull, kSplashStride * kPanelHeight), b(0x8d3000000ull, kSplashStride * kPanelHeight);
  FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536);
  auto show = cursorReq(&glyph, 1577);
  auto qa = directRequest(r, &a), qb = directRequest(r, &b), shadow = directRequest(r, nullptr);
  qa.activeSlots = qb.activeSlots = qa.changedSlots = 3;
  const auto expectFlush = [&](uint32_t mask, auto present) {
    const unsigned flushes = r.dpu.flushWrites;
    const size_t first = r.dpu.writes.size();
    present();
    CHECK(r.dpu.flushWrites == flushes + 1);
    CHECK(std::count(r.dpu.writes.begin() + first, r.dpu.writes.end(),
                     std::pair<uint64_t, uint32_t>{DpuModel::kFlush, mask}) == 1);
  };
  constexpr uint32_t both = overlay::kCursorStageFlush | overlay::flushBit(0) | overlay::flushBit(1);
  expectFlush(both, [&] {
    CHECK(r.f.requestDirect(qa, &show) == kPianoDpuFlipShown && show.flushed && show.result == R::shown);
  });
  checkCursorStage(r, true);
  const uint32_t aIova = r.dpu.act(0, kSrc0Addr);
  const uint32_t glyphIova = r.dpu.act(overlay::kCursorPipe, kSrc0Addr);
  CHECK(aIova != kSplash && r.dpu.act(1, kSrc0Addr) == aIova);
  CHECK(r.dpu.act(0, kYStride0) == kSplashStride && r.dpu.act(1, kYStride0) == kSplashStride);
  CHECK(glyphIova == smmu::windowIova(smmu::kSlots) && r.dpu.act(overlay::kCursorPipe, kYStride0) == 512);
  CHECK(r.dpu.lastFetch.size() == 6 && r.dpu.lastFetch[0] == a.pages[0] && r.dpu.lastFetch[4] == glyph.pages[0]);
  CHECK(a.lease.references == 1 && r.f.directBusy());

  auto move = cursorReq(&glyph, 1701, 101);
  expectFlush(overlay::kCursorFlush, [&] { CHECK(r.f.requestCursor(move) == R::shown && move.moved); });
  CHECK(!r.dpu.pendingFlush && r.dpu.act(overlay::kCursorPipe, kOutXy) == move.y * 65536u + move.x);
  r.hw.advance(r.hw.frameUs);
  CHECK(r.dpu.act(0, kSrc0Addr) == aIova && r.dpu.act(1, kSrc0Addr) == aIova && a.lease.references == 1);
  CHECK(r.dpu.act(overlay::kCursorPipe, kOutXy) == move.y * 65536u + move.x);
  CHECK(r.dpu.act(overlay::kCursorPipe, kSrc0Addr) == glyphIova && r.f.directBusy());

  CHECK(r.f.requestCursor(show, true) == R::shown && show.moved);
  CHECK(!(r.f.directFlush & overlay::kCursorFlush));
  expectFlush(r.f.directFlush, [&] {
    CHECK(r.f.requestDirect(shadow, nullptr, true) == kPianoDpuFlipShown);
  });
  checkCursorStage(r, true);
  CHECK(!r.f.directBusy() && !a.refs && !a.lease.references && glyph.refs == 1);
  CHECK(r.dpu.lastFetch.size() == 6 && r.dpu.lastFetch.front() == kSplash && r.dpu.lastFetch[4] == glyph.pages[0]);
  CHECK(r.f.requestCursor(move, true) == R::shown && move.moved);
  CHECK(r.f.requestDirect(qa, &move) == kPianoDpuFlipShown);

  const unsigned flushes = r.dpu.flushWrites;
  r.f.cfg.scaler = true;
  PianoDpuVideoRequest video{};
  video.flip.size = sizeof video;
  video.flip.version = kPianoDpuVideoVersion;
  CHECK(r.f.requestVideo(video) == kPianoDpuFlipPaused);
  PianoDpuFlipRequest scaled{};
  scaled.size = sizeof scaled;
  scaled.version = kPianoDpuScaleVersion;
  scaled.width = 1600;
  scaled.height = 1068;
  scaled.rowBytes = 6400;
  CHECK(r.f.requestScale(scaled, true) == kPianoDpuFlipPlan);
  auto oversized = move;
  oversized.glyph.width = 513;
  CHECK(r.f.requestDirect(qb, &oversized) == kPianoDpuFlipCursorRefused && oversized.result == R::size);
  CHECK(r.dpu.flushWrites == flushes && !b.refs && !b.lease.references && a.lease.references == 1);
  checkCursorStage(r, true);

  // An unchanged glyph is still included when a desktop frame replaces the base.
  expectFlush(both, [&] { CHECK(r.f.requestDirect(qb, &move) == kPianoDpuFlipShown && move.flushed); });
  CHECK(a.refs == 1 && !a.lease.references && b.lease.references == 1 && r.dpu.lastFetch.front() == b.pages[0]);
  qa.activeSlots = 1;
  expectFlush(both, [&] { CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown); });
  checkCursorStage(r, false);
  CHECK(b.refs == 1 && !b.lease.references && a.lease.references == 1 && r.dpu.lastFetch.size() == 4);

  // A cursor-only show, hide and re-show leave the producer's base pinned.
  auto hide = cursorReq(nullptr);
  expectFlush(overlay::kCursorStageFlush, [&] { CHECK(r.f.requestCursor(show) == R::shown); });
  expectFlush(overlay::kCursorStageFlush, [&] { CHECK(r.f.requestCursor(hide) == R::shown); });
  expectFlush(overlay::kCursorStageFlush, [&] { CHECK(r.f.requestCursor(show) == R::shown); });
  CHECK(a.lease.references == 1 && r.dpu.lastFetch.front() == a.pages[0]);

  // Failed co-flush: neither backing is reusable until a bonded shadow
  // flush has retired the pending base and removed the staged cursor.
  r.dpu.latchNever = true;
  CHECK(r.f.requestDirect(qb, &move) == kPianoDpuFlipIndeterminate);
  CHECK(a.lease.references == 1 && b.lease.references == 1 && glyph.refs == 1);
  CHECK(r.f.requestCursor(show) == R::direct && r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate);
  CHECK(a.lease.references == 1 && b.lease.references == 1 && glyph.refs == 1);
  r.dpu.latchNever = false;
  // A foreign mixer selector is outside the DMA4 state this unwind owns.
  auto &stage = r.dpu.regs[cursorStagePa(1) + kLmFgSrcSel];
  const uint32_t saved = stage;
  stage = 0x4140;
  const unsigned beforeForeign = r.dpu.flushWrites;
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate && r.dpu.flushWrites == beforeForeign);
  CHECK(a.lease.references == 1 && b.lease.references == 1);
  stage = saved;
  expectFlush(both, [&] { CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown); });
  checkCursorStage(r, false);
  CHECK(!r.f.directBusy() && !a.refs && !a.lease.references && !b.refs && !b.lease.references);
  CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch.front() == kSplash);

  r.f.revert("model done");
  CHECK(!glyph.refs && !r.hw.liveCookies);
  std::puts("PianoDpu direct cursor: one CTL flush, cursor-only moves, size fallback, and confirmed lease retirement");
}

static void testCursorGeometry()
{
  using R = PianoDpuCursorResult;
  Rig r;
  CHECK(readyCursor(r));
  r.f.sharedContext = r.hw.sharedSmmu = true;
  FakeSurface glyph(testram::kRegion1Page, 65536), alt(testram::kWindowStretch + 0x7000000, 65536);   // region1 below the old base: managed
  struct Case {
    int32_t x, y;
    overlay::Rect src, dst;
  };
  const Case placements[] = {
    {100, 100, {0, 0, 128, 128}, {100, 100, 128, 128}},
    {1701, 101, {0, 0, 128, 128}, {1701, 101, 128, 128}},
    {1577, 100, {0, 0, 128, 128}, {1577, 100, 128, 128}},
    {-23, 100, {23, 0, 105, 128}, {0, 100, 105, 128}},
    {3191, 100, {0, 0, 9, 128}, {3191, 100, 9, 128}},
    {100, -9, {0, 9, 128, 119}, {100, 0, 128, 119}},
    {100, 2129, {0, 0, 128, 7}, {100, 2129, 128, 7}},
  };
  const auto pack = [](int32_t high, int32_t low) { return (uint32_t(high) << 16) | uint32_t(low); };
  for (unsigned i = 0; i < sizeof placements / sizeof *placements; ++i) {
    const auto &p = placements[i];
    auto move = cursorReq(&glyph, p.x, p.y);
    r.dpu.writes.clear();
    CHECK(r.f.requestCursor(move) == R::shown && move.flushed && move.moved == (i != 0) && move.newSurface == (i == 0));
    CHECK(!r.dpu.pendingFlush);
    checkCursorStage(r, true);
    CHECK(r.dpu.act(8, kSrcSize) == pack(p.src.h, p.src.w) && r.dpu.act(8, kSrcXy) == pack(p.src.y, p.src.x));
    CHECK(r.dpu.act(8, kOutSize) == pack(p.dst.h, p.dst.w) && r.dpu.act(8, kOutXy) == pack(p.dst.y, p.dst.x));
    CHECK(r.dpu.lastFetch.size() == 6 && r.dpu.lastFetch[4] == glyph.pages[p.src.y / 8] + (p.src.y % 8) * 512 + p.src.x * 4);
    CHECK(std::count(r.dpu.writes.begin(), r.dpu.writes.end(),
                     std::pair<uint64_t, uint32_t>{DpuModel::kFlush, i ? 0x2000 : 0x220c0}) == 1);
    if (!i) {
      const auto writeAt = [&](uint64_t reg) {
        return std::find_if(r.dpu.writes.begin(), r.dpu.writes.end(), [&](auto w) { return w.first == reg; });
      };
      const auto ctlWrite = writeAt(kMdp + kCtlBase + kCtlFetchActive);
      for (unsigned side = 0; side < 2; ++side) {
        const auto stage = cursorStagePa(side);
        CHECK(writeAt(overlay::kCursorSspp + kSrcFormat) < writeAt(stage + kLmConstAlpha));
        CHECK(writeAt(stage + kLmConstAlpha) < writeAt(stage + kLmBlendOp) && writeAt(stage + kLmBlendOp) < ctlWrite);
        CHECK(ctlWrite < writeAt(stage + kLmFgSrcSel) && writeAt(stage + kLmFgSrcSel) < writeAt(DpuModel::kFlush));
      }
    }
    for (const auto &write : r.dpu.writes) {
      CHECK(write.first < kMdp + kPipes[0].base || write.first >= kMdp + kPipes[1].base + 0x344);
      if (i) CHECK(write.first < kMdp + kLmBase || write.first >= kMdp + kLmBase + 2 * kLmStride);
      if (i == 1 || i == 2)
        CHECK(write.first == overlay::kCursorSspp + kOutXy || write.first == DpuModel::kFlush ||
              write.first == kMdp + kTopIntrEn || write.first == kMdp + kTopIntrClear);
    }
  }
  for (unsigned side = 0; side < 2; ++side) {
    CHECK(r.dpu.rd(cursorStagePa(side) + kLmBlendOp) == 0x40000602);
    CHECK(r.dpu.rd(cursorStagePa(side) + kLmConstAlpha) == 0x03ff0000);
  }
  CHECK(r.dpu.act(8, kSrcFormat) == 0x237ff && r.dpu.rd(overlay::kCursorSspp + kUnpack) == 0x03020001);
  const uint32_t firstIova = r.dpu.act(8, kSrc0Addr);
  auto different = cursorReq(&alt, 100, 2129);
  r.hw.traceClean = true;
  r.hw.cleanEvents.clear();
  CHECK(r.f.requestCursor(different) == R::shown && different.flushed && !different.moved && different.newSurface);
  CHECK(r.dpu.act(8, kSrc0Addr) != firstIova && glyph.refs == 1 && alt.refs == 1);
  auto clean = std::find(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "clean");
  auto flush = std::find(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "flush");
  CHECK(clean != r.hw.cleanEvents.end() && flush != r.hw.cleanEvents.end() && clean < flush);
  r.hw.cleanEvents.clear();
  different.glyphSeed = ++alt.seed; // same address, rewritten glyph
  CHECK(r.f.requestCursor(different) == R::shown && different.flushed && !different.moved && different.newSeed && !different.newSurface);
  CHECK(std::find(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "clean") != r.hw.cleanEvents.end());
  auto outside = cursorReq(&glyph, INT32_MIN, INT32_MAX);
  CHECK(r.f.requestCursor(outside) == R::shown && outside.flushed);
  checkCursorStage(r, false);
  auto hide = cursorReq(nullptr);
  CHECK(r.f.requestCursor(hide) == R::shown && !hide.flushed);
  CHECK(r.dpu.lastFetch.size() == 4);
  r.f.revert("model done");
  CHECK(!glyph.refs && !alt.refs && !r.hw.liveCookies);
  CHECK(r.hw.leafInvalidations == 4 * (16 + sm::kGuardPages));
  std::puts("PianoDpu DMA4: 7 placements, seam, off-panel and hidden, new surface and seed change");
}

static void testCursorPositionOnly()
{
  using R = PianoDpuCursorResult;
  Rig r;
  CHECK(readyCursor(r));
  FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536), other(testram::kWindowStretch + 0x7000000, 65536);
  auto show = cursorReq(&glyph, 100, 100);
  CHECK(r.f.requestCursor(show) == R::shown && glyph.refs == 1);
  auto move = cursorReq(&glyph, 180, 185);
  r.hw.traceClean = true;
  r.hw.cleanEvents.clear();
  r.dpu.writes.clear();
  const auto start = r.hw.nowUs();
  CHECK(r.f.requestCursor(move, true) == R::shown && move.moved && move.flushed);
  CHECK(r.hw.nowUs() > start && !r.dpu.pendingFlush && glyph.refs == 1 && !other.refs);
  for (auto [reg, value] : r.dpu.writes)
    CHECK(reg == overlay::kCursorSspp + kOutXy || (reg == DpuModel::kFlush && value == overlay::kCursorFlush) ||
          reg == kMdp + kTopIntrEn || reg == kMdp + kTopIntrClear);
  CHECK(std::find(r.hw.cleanEvents.begin(), r.hw.cleanEvents.end(), "clean") == r.hw.cleanEvents.end());

  const auto refuse = [&](PianoDpuCursorRequest request, R expected) {
    r.dpu.writes.clear();
    const auto before = r.hw.nowUs();
    CHECK(r.f.requestCursor(request, true) == expected && !request.flushed && !request.moved);
    CHECK(r.dpu.writes.empty() && r.hw.nowUs() == before);
  };
  refuse(cursorReq(&other, 185, 185), R::mapping);
  ++glyph.seed;
  refuse(cursorReq(&glyph, 185, 185), R::mapping);
  --glyph.seed;
  refuse(cursorReq(&glyph, -4, 185), R::mapping);
  refuse(cursorReq(nullptr), R::mapping);
  CHECK(glyph.refs == 1 && !other.refs);

  r.dpu.latchNever = true;
  r.hw.advance(r.f.latchLimitUs());
  auto late = cursorReq(&glyph, 195, 195);
  CHECK(r.f.requestCursor(late, true) == R::latch);
  r.dpu.latchNever = false;
  CHECK(r.f.clearCursor());   // the mode worker removes DMA4 before changing timing
  refuse(move, R::mapping);
  CHECK(r.f.requestCursor(show) == R::shown);
  CHECK(r.f.cursorDisplay(false));
  refuse(move, R::paused);
  CHECK(r.f.cursorDisplay(true));
  refuse(move, R::mapping);   // wake needs a normally ordered show before it can move
  CHECK(r.f.requestCursor(show) == R::shown);
  CHECK(r.f.requestCursor(move, true) == R::shown && move.moved);

  FakeSurface base(testram::kRegion1Page, kSplashStride * kPanelHeight);
  move.flipFrame = move.producerComplete = true;
  move.frame = req(&base);
  CHECK(r.f.requestCursor(move) == R::shown);
  auto shadow = req(nullptr);
  CHECK(r.f.request(shadow, false, true) == kPianoDpuFlipShown);
  CHECK(shadow.flushMask == (overlay::flushBit(0) | overlay::flushBit(1)) && r.f.cursorVisible());
  checkCursorStage(r, true);
  CHECK(r.dpu.lastFetch.size() == 6 && r.dpu.lastFetch.front() == kSplash && r.dpu.lastFetch[4] == glyph.pages[0]);
  CHECK(r.f.requestCursor(show, true) == R::shown && show.moved);
  r.f.revert("model done");
  CHECK(!glyph.refs && !other.refs && !r.hw.liveCookies);
  std::puts("PianoDpu DMA4 hold bypass: position and flush only, image and clipping guards, late latch, mode and wake");
}

static void testCursorFrameOrder()
{
  using R = PianoDpuCursorResult;
  Rig r;
  CHECK(readyCursor(r));
  FakeSurface a(testram::kRegion1Page, kPanelHeight * kSplashStride);   // region1 below the old base: managed
  FakeSurface b(testram::kRegion0Page, kPanelHeight * kSplashStride);   // adopted region0 page: managed
  FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536);
  auto show = cursorReq(&glyph, 1560);
  auto move = cursorReq(&glyph, 1580);
  auto hide = cursorReq(nullptr);
  show.frame = req(&a);
  move.frame = req(&b);
  hide.frame = req(&a);
  show.flipFrame = move.flipFrame = hide.flipFrame = true;
  for (auto *swap : {&show, &move, &hide}) {
    const bool moved = swap == &move;
    const bool visible = swap != &hide;
    const auto previous = r.dpu.act(0, kSrc0Addr);
    unsigned withFlush = 0;
    r.hw.beforeFrame = [&] {
      if (!r.dpu.pendingFlush) return;
      ++withFlush;
      CHECK(r.dpu.pendingFlush == (moved ? 0x2003u : 0x220c3u) && r.dpu.act(0, kSrc0Addr) == previous);
      CHECK(r.dpu.rd(kMdp + kPipes[0].base + kSrc0Addr) != previous);
      checkCursorStage(r, swap != &show);
    };
    const unsigned flushes = r.dpu.flushWrites;
    CHECK(r.f.requestCursor(*swap) == R::shown && withFlush == 1 && r.dpu.flushWrites == flushes + 1);
    CHECK(swap->flushed && swap->moved == moved);
    checkCursorStage(r, visible);
    CHECK(r.dpu.act(0, kSrc0Addr) != previous && r.dpu.lastFetch.front() == (moved ? b : a).pages.front());
  }
  r.hw.beforeFrame = {};
  r.f.revert("model done");
  CHECK(!a.refs && !b.refs && !glyph.refs && !r.hw.liveCookies);
  std::puts("PianoDpu DMA4: show, move and hide share the frame flip's CTL latch");
}

static void testCursorRefusals()
{
  using R = PianoDpuCursorResult;
  const R reasons[] = {R::off, R::format, R::size, R::mapping, R::clean, R::route, R::readback, R::direct, R::scaled,
                       R::paused, R::frame, R::latch, R::fault};
  for (auto reason : reasons) {
    Rig r;
    CHECK(readyCursor(r));
    FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536), alt(testram::kWindowStretch + 0x7000000, 65536);
    auto show = cursorReq(&glyph), next = cursorReq(&alt, 1701);
    CHECK(r.f.requestCursor(show) == R::shown);
    const auto flushes = r.dpu.flushWrites;
    switch (reason) {
      case R::off: r.f.state = State::off; break;
      case R::format: next.glyph.format = 1; break;
      case R::size: next.glyph.width = 513; break;
      case R::mapping: alt.mapFails = true; break;
      case R::clean: r.hw.failCleanBytes = alt.length; break;
      case R::route:
        r.dpu.regs[kMdp + kCtlBase + kCtlStride + kCtlFetchActive] = overlay::kCursorFetch;
        r.f.routeChanged();   // whoever stores there says so
        break;
      case R::readback: r.dpu.ignoredWrite = overlay::kCursorSspp + kOutXy; break;
      case R::direct: r.f.directShown = next.flipFrame = true; break;
      case R::scaled: r.f.current.scale = {1600, 1068}; break;
      case R::paused: CHECK(r.f.cursorDisplay(false)); break;
      case R::frame:
        next.flipFrame = true;
        next.frame = req(&alt, 12800, 1);
        break;
      case R::latch:
        r.dpu.latchNever = true;
        r.hw.beforeFrame = [&] {
          if (r.dpu.flushWrites > flushes + 1) r.dpu.latchNever = false;
        };
        break;
      case R::fault: r.smmu.faultAfter = 5; break;
      default: CHECK(false); break;
    }
    const auto got = r.f.requestCursor(next);
    if (got != reason) std::printf("cursor refusal %s returned %s\n", kPianoDpuCursorResults[unsigned(reason)], kPianoDpuCursorResults[unsigned(got)]);
    CHECK(got == reason && !next.flushed && !r.f.quarantined());
    checkCursorStage(r, reason == R::direct);
    CHECK(r.dpu.lastFetch.size() == (reason == R::direct ? 6u : 4u));
    r.f.current.scale = {};
    r.hw.beforeFrame = {};
    if (r.f.smmuOn) r.f.revert("model done");
    CHECK(!glyph.refs && !alt.refs && !r.hw.liveCookies);
  }
  std::puts("PianoDpu DMA4: 13 refusals preserve the direct frame or clear the legacy cursor");
  {   // an underrun at a cursor swap is no refusal: the cursor latched and stays (counted like a dropped frame). The next clean
      // swap ends nothing of the streak (a cursor's latch says nothing of the base pipes); a frame flip that latches clean does
    Rig r;
    CHECK(readyCursor(r));
    FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536), alt(testram::kWindowStretch + 0x7000000, 65536);
    auto show = cursorReq(&glyph), next = cursorReq(&alt, 1701);
    CHECK(r.f.requestCursor(show) == R::shown);
    r.dpu.underrunNext = true;
    CHECK(r.f.requestCursor(next) == R::shown && next.flushed && r.f.state == State::ready && !r.f.suspended());
    CHECK(r.f.st.underrunFrames == 1 && r.f.rec.streak == 1 && r.f.cursorVisible());
    checkCursorStage(r, true);
    next = cursorReq(&alt, 1702);
    CHECK(r.f.requestCursor(next) == R::shown && r.f.rec.streak == 1);
    FakeSurface a(0x8d0000000ull, 2136ull * 12800);
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.rec.streak == 0);
    r.f.revert("model done");
    CHECK(!glyph.refs && !alt.refs && !a.refs && !r.hw.liveCookies);
  }
  std::puts("PianoDpu DMA4: an underrun at a swap keeps the cursor on the panel");
}

// The cursor's own requests through a latch that does not come: dropped and counted, the glyph a frame to come may still take
// kept, the plane back on the cursor software shows, and the removal the slices need tried once more.
static void testRecoveryCursor()
{
  using R = PianoDpuCursorResult;
  const uint64_t glyphs = testram::kWindowStretch + 0x6000000;
  {   // A timed-out hide cannot retire the scanned window. Piano re-stages the shown cursor
      // and requires a separate confirmed hide before returning to the boot framebuffer.
    Rig r;
    CHECK(readyCursor(r));
    r.f.cfg.missStreak = 8;   // keep this case below the independent give-up threshold
    FakeSurface glyph(glyphs, 65536), frame(0x8d0000000ull, 2136ull * 12800);
    auto q = req(&frame);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    auto show = cursorReq(&glyph);
    CHECK(r.f.requestCursor(show) == R::shown);
    const auto shown = r.dpu.act(8, kSrc0Addr);
    r.dpu.latchNever = true;
    CHECK(!r.f.clearCursor() && !r.f.clearCursor());
    auto move = cursorReq(&glyph, 1800);
    CHECK(r.f.requestCursor(move, true) != R::shown);
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipIndeterminate);
    CHECK(r.f.cursorVisible() && r.dpu.act(8, kSrc0Addr) == shown && glyph.refs && frame.refs && r.dpu.pendingFlush);
    checkCursorStage(r, true);
    r.dpu.latchNever = false;
    CHECK(r.f.request(q) == kPianoDpuFlipShown && !r.dpu.pendingFlush && !r.f.cursorVisible());
    checkCursorStage(r, false);
    r.f.revert("model done");
    CHECK(!glyph.refs && !frame.refs && !r.hw.liveCookies);
  }
  {
    Rig r;
    CHECK(readyCursor(r));
    FakeSurface glyph(glyphs, 65536), alt(glyphs + 0x1000000, 65536);
    auto show = cursorReq(&glyph), next = cursorReq(&alt, 1701);
    CHECK(r.f.requestCursor(show) == R::shown);
    r.dpu.latchNever = true;
    CHECK(r.f.requestCursor(next) == R::latch && r.f.state == State::ready && !r.f.suspended() && !r.f.quarantined());
    // the update, then the removal the refusal falls back to: two drops
    CHECK(r.f.rec.streak == 2 && r.f.st.dropped == 2 && r.f.st.cursorDrops == 2 && r.f.st.unsettled == 1);
    // what a frame to come may still take stays mapped (the new glyph's window held, the shown one the shown cursor's), and the
    // stage registers hold the cursor software shows
    CHECK(glyph.refs == 1 && alt.refs == 1 && r.f.cursorVisible() && r.f.rec.cursorHeld == int(sm::kSlots) + 1);
    CHECK(r.dpu.rd(cursorStagePa(0) + kLmFgSrcSel) == overlay::kCursorSource && !r.hw.said("revert:"));
    CHECK(r.hw.said("a DMA4 cursor update did not latch") && r.hw.said("recovery: dropped: DMA4 cursor removal failed"));
    // the engine latches again: the pending removal is finished first (the plane off), then the cursor is back
    r.dpu.latchNever = false;
    next = cursorReq(&alt, 1702);
    CHECK(r.f.requestCursor(next) == R::readback);
    checkCursorStage(r, false);
    CHECK(!r.f.cursorVisible() && r.f.rec.cursorHeld == -1);   // a latch of the cursor's pipes took the pending words
    next = cursorReq(&alt, 1702);
    CHECK(r.f.requestCursor(next) == R::shown && r.f.rec.streak == 2);   // the cursor's latch: the two drops stay in the streak
    checkCursorStage(r, true);
    FakeSurface frame(0x8d0000000ull, 2136ull * 12800);
    PianoDpuFlipRequest q = req(&frame);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.rec.streak == 0);   // a frame's flush ends it
    r.f.revert("model done");
    CHECK(!glyph.refs && !alt.refs && !frame.refs && !r.hw.liveCookies);
  }
  {   // a cursor update whose flush is not taken, the removal it falls back to not either, and then a settle (the cursor shown
      // put back at its old position) refused a word by the registers: not a drop that leaves flips on. The registers are not
      // what software shows: the memory safety's
    Rig r;
    CHECK(readyCursor(r));
    FakeSurface glyph(glyphs, 65536), alt(glyphs + 0x1000000, 65536);
    auto show = cursorReq(&glyph), next = cursorReq(&alt, 1701);
    CHECK(r.f.requestCursor(show) == R::shown);
    const unsigned flushes = r.dpu.flushWrites;
    r.hw.beforeFrame = [&] {
      // the update's flush and the removal's two are never taken, the settle's (or the revert's) is
      r.dpu.latchNever = r.dpu.flushWrites < flushes + 4;
      if (r.dpu.flushWrites == flushes + 3) r.dpu.ignoredWriteOnce = overlay::kCursorSspp + kOutXy;   // armed while the second waits
    };
    CHECK(r.f.requestCursor(next) == R::latch && r.f.state == State::failed && !r.f.smmuOn);
    CHECK(r.f.st.dropped == 2 && r.f.st.cursorDrops == 2 && r.f.st.unsettled == 1 && r.f.rec.cursorHeld == -1);
    CHECK(r.hw.said("recovery: dropped: DMA4 cursor removal failed") && r.hw.said("did not read back") && r.hw.said("revert: done") &&
          !r.hw.said("NOT settled") && !r.f.quarantined());
    CHECK(!glyph.refs && !alt.refs && !r.hw.liveCookies);
    r.hw.beforeFrame = {};
  }
  {   // a cursor window an unanswered flush can reach is never taken for another glyph
    Rig r;
    CHECK(readyCursor(r));
    FakeSurface glyph(glyphs, 65536), alt(glyphs + 0x1000000, 65536);
    auto show = cursorReq(&glyph);
    CHECK(r.f.requestCursor(show) == R::shown && r.f.window(sm::kSlots).key == &glyph);
    r.f.rec.cursorHeld = int(sm::kSlots) + 1;   // as a show that did not latch leaves it
    auto next = cursorReq(&alt, 1701);
    CHECK(r.f.requestCursor(next) == R::shown && alt.refs == 1 && glyph.refs == 1);
    CHECK(!r.f.window(sm::kSlots + 1).key && r.f.window(sm::kSlots + 2).key == &alt);
    r.f.revert("model done");
    CHECK(!glyph.refs && !alt.refs && !r.hw.liveCookies);
  }
  {   // a removal whose flush is not taken at once: tried once more (a slice's transaction needs the plane really off); the
      // lateness is counted, the plane is off and flips stay on
    Rig r;
    CHECK(readyCursor(r));
    FakeSurface glyph(glyphs, 65536);
    auto show = cursorReq(&glyph);
    CHECK(r.f.requestCursor(show) == R::shown);
    r.dpu.stallFrames = 8;
    CHECK(r.f.clearCursor() && r.f.state == State::ready && !r.f.suspended() && !r.f.quarantined());
    CHECK(!r.f.cursorVisible() && r.f.rec.streak == 1 && r.f.st.dropped == 0);
    checkCursorStage(r, false);
    CHECK(r.hw.said("DMA4 cursor removal was late"));
    r.dpu.stallFrames = 0;
    CHECK(r.f.clearCursor() && glyph.refs == 1);
    r.f.revert("model done");
    CHECK(!glyph.refs && !r.hw.liveCookies);
  }
  {   // PianoDpu not serving (flipFunction's gServing false): a cursor update is answered "off" (the caller copies), never the
      // zero result "shown"; the serving path is the requestCursor checks around it
    Rig r;
    FakeSurface glyph(glyphs, 65536);
    auto up = cursorReq(&glyph);
    up.result = R::shown;   // the caller's zero-initialised request reads as shown
    CHECK(decltype(r.f)::cursorNotServing(up) == R::off && up.result == R::off && !up.flushed && !up.moved && !glyph.refs);
  }
  {   // suspended: no cursor before the quiet time; after it a cursor update is served over the boot framebuffer (a cursor alone
      // does not take flips back), and a frame flip does
    Rig r;
    CHECK(readyCursor(r));
    storm(r, 8);
    CHECK(r.f.suspended() && r.f.rec.gaveUp == 1);
    FakeSurface glyph(glyphs, 65536);
    auto move = cursorReq(&glyph);
    CHECK(r.f.requestCursor(move) == R::off && r.f.suspended() && !glyph.refs);
    r.hw.advance(1000000);
    CHECK(r.f.requestCursor(move) == R::shown && r.f.suspended() && r.f.rec.probes == 0);
    checkCursorStage(r, true);
    // a cursor swap that latched with an underrun is no re-arm flip either: no try spent, the suspension waits for a frame flip
    r.dpu.underrunNext = true;
    move = cursorReq(&glyph, 1701);
    CHECK(r.f.requestCursor(move) == R::shown && r.f.suspended() && r.f.rec.probes == 0);
    move = cursorReq(&glyph, 1705);
    CHECK(r.f.requestCursor(move) == R::shown && r.f.suspended() && r.f.rec.probes == 0 && r.f.st.underrunFrames == 1);
    r.hw.advance(r.hw.frameUs);
    FakeSurface a(0x8d0000000ull, 2136ull * 12800);
    PianoDpuFlipRequest q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && !r.f.suspended() && r.f.st.rearmed == 1 && r.f.rec.streak == 0);
    r.f.revert("model done");
    CHECK(!glyph.refs && !a.refs && !r.hw.liveCookies);
  }
  std::puts("PianoDpu DMA4 recovery: a cursor update or removal that does not latch drops, a held glyph window is never reused");
}

// The pads' bank 2 as r5u9n found it on pad1 (2026-12-08 09:17): TCR2 0x60 (TBI0/TBI1) read back 0x38061 after our write of 0x38001 (the
// bank keeps its TBI bits), so the cursor route, comparing TCR2 exactly against wantRegs, refused every request ("smmu-tcr2: read 00038061
// expected 00038001"). wantRegs keeps the found TBI bits, the enable reads TCR2 back, and the route and the DP path's compare
// (dpBankOwned: bankMatches) read the same words.
static void testTcr2Tbi()
{
  using C = PianoDpuRouteCheck;
  const uint32_t liveIdr2 = 0x00001015;   // OAS 36 bits: PASize 1, the 0x38001 of the live TCR2
  {   // wantRegs: PASize and SEP ours, the TBI bits the bank's, nothing else of its word; stage 2: TCR2 not ours, as found
    sm::BankPlan p;
    p.stage = sm::Stage::s1;
    p.pasize = 1;
    sm::BankRegs found{0xe0, 0x60, 0x12345000, 0x00030000, 0x80000000, 0xff44, 0};
    CHECK(sm::wantRegs(p, found, 0x8c1000000ull).tcr2 == 0x00038061u);   // the live case
    found.tcr2 = 0;
    CHECK(sm::wantRegs(p, found, 0x8c1000000ull).tcr2 == 0x00038001u);
    found.tcr2 = 0x0003a0e1;   // a boot loader's PASize and SEP and another bit: only TBI survives
    CHECK(sm::wantRegs(p, found, 0x8c1000000ull).tcr2 == 0x00038061u);
    p.stage = sm::Stage::s2;
    CHECK(sm::wantRegs(p, found, 0x8c1000000ull).tcr2 == 0x0003a0e1);
  }
  {   // the device keeps TBI through our write: the enable's readback, the route and the DP compare all read 0x38061
    Rig r;
    r.smmu.regs[0x28] = liveIdr2;
    r.smmu.regs[r.smmu.cb() + sm::kTcr2] = 0x60;
    r.smmu.tbiKeep = 0x60;
    r.m = surveySmmu(2, [&](uint32_t off) { return r.smmu.rd(off); });
    CHECK(readyCursor(r, true));
    const uint32_t cb = r.smmu.cb();
    CHECK(r.f.smmuOn && r.f.plan.pasize == 1 && r.smmu.rd(cb + sm::kTcr2) == 0x38061);
    CHECK(r.hw.said("as found: sctlr 000000e0 tcr 80000000 tcr2 00000060") && r.hw.said("tcr2 00038061 ttbr0 00020008"));
    overlay::RouteRefusal why;
    CHECK(r.f.cursorRoute(&why) && why.check == C::none && r.f.routeRefused[unsigned(C::smmuTcr2)].count == 0);
    Io io{r.smmu, &r.hw};
    const sm::BankRegs expected = sm::wantRegs(r.f.plan, r.f.found, r.f.tables.pa), live = sm::readBank(io, cb);
    CHECK(expected.tcr2 == 0x38061 && live.tcr2 == 0x38061 && sm::bankMatches(live, expected));
    sm::BankRegs old = expected;   // the r5u9n write, without the TBI bits: the DP path would never own the bank either
    old.tcr2 = sm::tcr2S1(r.f.plan.pasize);
    CHECK(!sm::bankMatches(live, old) && old.tcr2 == 0x38001);
    r.dpu.regs[kMdp + kCtlBase + kCtlWbActive] = 1;   // any other refused check still names itself
    CHECK(!r.f.cursorRoute(&why) && why.check == C::ctlWb);
    r.dpu.regs[kMdp + kCtlBase + kCtlWbActive] = 0;
    FakeSurface glyph(testram::kRegion1Page, 65536);   // region1 below the old base: managed (WP3's PA domain; kXnuDramBase is gone)
    auto show = cursorReq(&glyph, 1560);
    CHECK(r.f.requestCursor(show) == PianoDpuCursorResult::shown && !show.routeReason);
    checkCursorStage(r, true);
    CHECK(r.f.cursorRoute(&why) && r.f.clearCursor());
    r.f.revert("model done");
    CHECK(!glyph.refs && !r.hw.liveCookies);
  }
  {   // a TBI bit the bank did not have as found, or a TCR2 write it ignores: the enable refuses by name and the bank is back as found
    for (unsigned kind = 0; kind < 2; ++kind) {
      Rig r;
      r.smmu.regs[0x28] = liveIdr2;
      r.smmu.regs[r.smmu.cb() + sm::kTcr2] = kind == 1 ? 0x60 : 0;
      r.smmu.tbiKeep = kind == 1 ? 0 : 0x60;
      r.smmu.ignoreTcr2 = kind == 1;
      r.m = surveySmmu(2, [&](uint32_t off) { return r.smmu.rd(off); });
      const uint32_t cb = r.smmu.cb(), before = r.smmu.rd(cb + sm::kTcr2);
      Io io{r.smmu, &r.hw};
      const sm::BankPlan p = sm::planBank(r.m, r.smmu.rd(0x20), r.smmu.rd(0x28), false);
      uint64_t *cpu = nullptr, pa = 0;
      r.hw.allocTables(&cpu, &pa);
      const sm::EnableResult e = sm::enableBank(p, sm::readBank(io, p.cb), pa, 50000, io);
      CHECK(!e.ok && std::strstr(e.why, "(TCR2 readback)") && e.restored);
      CHECK(!(r.smmu.rd(cb) & 1u) && r.smmu.rd(cb + sm::kTcr2) == (before | r.smmu.tbiKeep));
    }
  }
  std::puts("PianoDpu B1b: TCR2 keeps the bank's TBI bits (pad1 r5u9n: 0x60 -> 0x38061), the enable reads it back");
}

// The cursor plane's route names its first failing check (private ROOT-CAUSE-cursor.md: both pads refused every cursor request
// and the check inside the route was never named): the firmware's own words are taken, every other word is refused with the
// check, the side and the stage and the two words, and a refused request carries the reason for NativeGopDisplay's line.
static void testCursorRouteReasons()
{
  using C = PianoDpuRouteCheck;
  using R = PianoDpuCursorResult;
  Rig r;
  CHECK(readyCursor(r, true));
  overlay::RouteRefusal why;
  CHECK(r.f.cursorRoute(&why) && why.check == C::none && !why.reason());
  // The DisplayPort output on CTL1 with its own mixers, DMA0 to DMA2 and INTF0 (DpuExternal.h) leaves the panel's route alone.
  {
    const uint64_t output = kMdp + kCtlBase + kCtlStride;
    const std::pair<uint32_t, uint32_t> words[] = {{kCtlIntfActive, 1}, {kCtlLayerActive, 0x30}, {kCtlFetchActive, 7}, {kCtlPipeActive, 7}};
    for (const auto &[off, value] : words) r.dpu.regs[output + off] = value;
    r.f.routeChanged();
    CHECK(r.f.cursorRoute(&why) && why.check == C::none);
    for (const auto &[off, value] : words) r.dpu.regs[output + off] = 0;
    r.f.routeChanged();
  }
  // The names as PianoDpu and NativeGopDisplay print them.
  const auto named = [&](uint32_t reason) {
    char n[40];
    const size_t len = pianoDpuRouteReasonName(reason, n, sizeof n);
    CHECK(len == std::strlen(n));
    return std::string(n);
  };
  CHECK(named(0).empty());
  CHECK(named(pianoDpuRouteReason(C::base)) == "base" && named(pianoDpuRouteReason(C::counter)) == "counter");
  CHECK(named(pianoDpuRouteReason(C::bond)) == "bond" && named(pianoDpuRouteReason(C::smmuTtbr0)) == "smmu-ttbr0");
  CHECK(named(pianoDpuRouteReason(C::smmuS2cr)) == "smmu-s2cr" && named(pianoDpuRouteReason(C::smmuMair0)) == "smmu-mair0");
  CHECK(named(pianoDpuRouteReason(C::pipeQseed, 1)) == "pipe1-qseed" && named(pianoDpuRouteReason(C::pipeOpMode, 0)) == "pipe0-opmode");
  CHECK(named(pianoDpuRouteReason(C::pipeSrcXy, 0)) == "pipe0-srcxy" && named(pianoDpuRouteReason(C::pipeMultirect, 1)) == "pipe1-multirect");
  CHECK(named(pianoDpuRouteReason(C::ctlFlush, 0)) == "ctl0-flush" && named(pianoDpuRouteReason(C::ctlIntf, 5)) == "ctl5-intf");
  CHECK(named(pianoDpuRouteReason(C::lmOpMode, 1)) == "lm1-opmode" && named(pianoDpuRouteReason(C::lmBg, 0)) == "lm0-bg");
  CHECK(named(pianoDpuRouteReason(C::lmStageSource, 1, 5)) == "lm1-stage5");
  CHECK(named(pianoDpuRouteReason(C::lmStageBlend, 1, 10)) == "lm1-stage10-blend");
  CHECK(named(pianoDpuRouteReason(C::lmStageAlpha, 0, 3)) == "lm0-stage3-alpha");
  char small[5];
  CHECK(pianoDpuRouteReasonName(pianoDpuRouteReason(C::pipeQseed, 1), small, sizeof small) == 11 && !std::strcmp(small, "pipe"));
  // The whole-route facts: the counter, and no cursor base plan (piano-dpu-flush replaces the mask, so setup makes none).
  r.f.directCounterVerified = false;
  CHECK(!r.f.cursorRoute(&why) && why.check == C::counter && why.reason() == pianoDpuRouteReason(C::counter));
  r.f.directCounterVerified = true;
  {
    Rig b;
    b.f.cfg.flush = 1;
    CHECK(b.ready() && !b.f.cursorRoute(&why) && why.check == C::base && why.side == 0 && why.read == 2 && why.expected == 2);
  }
  // One register broken at a time: the first failing check, with what was read and what it wanted.
  const uint64_t vig0 = kMdp + kPipes[0].base, vig1 = kMdp + kPipes[1].base;
  const uint64_t ctl0 = kMdp + kCtlBase, ctl1 = ctl0 + kCtlStride, ctl2 = ctl0 + 2 * kCtlStride;
  const uint64_t lm0 = kMdp + kLmBase, lm1 = lm0 + kLmStride;
  const uint32_t cb = r.smmu.cb();
  const uint32_t ttbr = r.smmu.rd(cb + sm::kTtbr0Lo), asid = r.smmu.rd(cb + sm::kTtbr0Hi);
  const uint32_t tcr = r.smmu.rd(cb + sm::kTcr), tcr2 = r.smmu.rd(cb + sm::kTcr2), mair = r.smmu.rd(cb + sm::kMair0) & 0xffu;
  using Get = std::function<uint32_t(Rig &)>;
  using Set = std::function<void(Rig &, uint32_t)>;
  const auto dpuReg = [](uint64_t pa) {
    return std::pair<Get, Set>{[pa](Rig &g) { return g.dpu.rd(pa); }, [pa](Rig &g, uint32_t v) { g.dpu.regs[pa] = v; }};
  };
  const auto smmuReg = [](uint32_t off) {   // an absolute offset from kSmmu (the bank page's or the global registers')
    return std::pair<Get, Set>{[off](Rig &g) { return g.smmu.rd(off); }, [off](Rig &g, uint32_t v) { g.smmu.regs[off] = v; }};
  };
  const std::pair<Get, Set> flushReg{[](Rig &g) { return g.dpu.pendingFlush; }, [](Rig &g, uint32_t v) { g.dpu.pendingFlush = v; }};
  const std::pair<Get, Set> bothSizes{[](Rig &g) { return g.dpu.rd(vig1 + kSrcSize); },
                                      [](Rig &g, uint32_t v) { g.dpu.regs[vig1 + kSrcSize] = g.dpu.regs[vig1 + kOutSize] = v; }};
  struct Case {
    C check;
    unsigned side, stage;
    uint32_t bad, read, expected;
    std::pair<Get, Set> reg;
  };
  const Case cases[] = {
      {C::pipeQseed, 1, 0, 0x00100000, 0x00100000, 0x00200000, dpuReg(vig1 + scaler::kStepX)},   // the scaler at 2:1, not 1:1
      {C::pipeQseed, 1, 0, 0x00100000, 0x00100000, 0x00200000, dpuReg(vig1 + scaler::kStepY)},
      {C::pipeQseed, 1, 0, 2136u << 16 | 800, 2136u << 16 | 1600, 2136u << 16 | 800, dpuReg(vig1 + kOutSize)},
      {C::pipeAddr, 1, 0, uint32_t(kSplash) + kSplashStride, uint32_t(kSplash) + kSplashStride, uint32_t(kSplash), dpuReg(vig1 + kSrc0Addr)},
      {C::pipeStride, 0, 0, 12864, 12864, kSplashStride, dpuReg(vig0 + kYStride0)},
      {C::pipeUnpack, 1, 0, 0x03020000, 0x03020000, 0x03020001, dpuReg(vig1 + kUnpack)},
      {C::pipeOpMode, 0, 0, 0, 0, 0x80000000, dpuReg(vig0 + kOpMode)},   // the firmware's override cleared
      {C::pipeFormat, 0, 0, 0x000236ff, 0x000236ff, 0x000237ff, dpuReg(vig0 + kSrcFormat)},
      {C::smmuSctlr, 0, 0, 0x160, 0x160, 0x161, smmuReg(cb + sm::kSctlr)},
      {C::smmuTtbr0, 0, 0, ttbr ^ 0x1000, ttbr ^ 0x1000, ttbr, smmuReg(cb + sm::kTtbr0Lo)},
      {C::smmuTtbr0, 0, 0, asid ^ 0x10000, asid ^ 0x10000, asid, smmuReg(cb + sm::kTtbr0Hi)},
      {C::smmuTcr, 0, 0, tcr ^ 1, tcr ^ 1, tcr, smmuReg(cb + sm::kTcr)},
      {C::smmuTcr2, 0, 0, tcr2 ^ 1, tcr2 ^ 1, tcr2, smmuReg(cb + sm::kTcr2)},
      {C::smmuMair0, 0, 0, mair ^ 0x10, mair ^ 0x10, mair, smmuReg(cb + sm::kMair0)},   // the low byte
      {C::smmuS2cr, 0, 0, 3, 3, 2, smmuReg(0xc00 + 4 * 5)},                       // group 5 now to bank 3
      {C::smmuSmr, 0, 0, 0x80020000, 0x80020000, kStreamDpu, smmuReg(0x800 + 4 * 5)},   // the mask misses the DPU's stream
      {C::ctlFlush, 0, 0, 0x2000, 0x2000, 0, flushReg},
      {C::ctlWb, 0, 0, 1, 1, 0, dpuReg(ctl0 + kCtlWbActive)},
      {C::ctlCwb, 0, 0, 0x10, 0x10, 0, dpuReg(ctl0 + kCtlCwbActive)},
      {C::ctlTop, 0, 0, 0xf0000000u | (1u << 17), 1u << 17, 0, dpuReg(ctl0 + kCtlTop)},   // command mode
      {C::ctlFetch, 0, 0, 0x30000 | overlay::kCursorFetch, 0x30010, 0x30000, dpuReg(ctl0 + kCtlFetchActive)},
      {C::ctlPipe, 0, 0, 0x20000, 0x20000, 0x30000, dpuReg(ctl0 + kCtlPipeActive)},
      {C::ctlLayer, 0, 0, 0x7, 0x7, 0x3, dpuReg(ctl0 + kCtlLayerActive)},
      {C::ctlFetch, 1, 0, overlay::kCursorFetch, 0x10, 0, dpuReg(ctl1 + kCtlFetchActive)},   // another CTL owns DMA4
      {C::ctlLayer, 1, 0, 0x3, 0x3, 0, dpuReg(ctl1 + kCtlLayerActive)},
      {C::ctlIntf, 2, 0, 0x4, 0x4, 0, dpuReg(ctl2 + kCtlIntfActive)},
      {C::lmOpMode, 1, 0, 0, 0, overlay::kMixerSideMask, dpuReg(lm1 + kLmOpMode)},
      {C::lmOutSize, 0, 0, 2136u << 16 | 1598, 2136u << 16 | 1598, 2136u << 16 | 1600, dpuReg(lm0 + kLmOutSize)},
      {C::lmBg, 1, 0, 0x00c0c0c0, 0x00c0c0c0, overlay::kNoSource, dpuReg(lm1 + kLmBgSrcSel)},   // the background stays exact
      {C::lmStageBlend, 1, 5, 0x600, 0x600, 0x400, dpuReg(lm1 + lmStage(5) + kLmBlendOp)},
      {C::lmStageAlpha, 0, 5, 0x00ff0000, 0x00ff0000, 0xffff0000, dpuReg(lm0 + lmStage(5) + kLmConstAlpha)},
      {C::pipeSrcSize, 1, 0, 2136u << 16 | 1598, 2136u << 16 | 1598, 2136u << 16 | 1600, bothSizes},
      {C::pipeSrcXy, 1, 0, 0, 0, 1600, dpuReg(vig1 + kSrcXy)},
      {C::pipeOutXy, 0, 0, 1600, 1600, 0, dpuReg(vig0 + kOutXy)},
      {C::pipeMultirect, 1, 0, 1, 1, 0, dpuReg(vig1 + kMultirect)},
      {C::bond, 0, 0, 0, 0, 2, dpuReg(ctl0 + kCtlIntfMaster)},
      {C::bond, 0, 0, 100, 100, 0, dpuReg(kMdp + kIntfBase + 2 * kIntfStride + kIntfLineCount)},   // the slave 100 lines apart
  };
  unsigned reasons = 0;
  for (const auto &c : cases) {
    const uint32_t saved = c.reg.first(r);
    c.reg.second(r, c.bad);
    const bool ok = r.f.cursorRoute(&why);
    c.reg.second(r, saved);
    char name[40] = {};
    pianoDpuRouteReasonName(why.reason(), name, sizeof name);
    if (ok || why.check != c.check || why.side != c.side || why.stage != c.stage || why.read != c.read || why.expected != c.expected)
      std::printf("route case %s: %s check %u side %u stage %u read %08x expected %08x\n", name, ok ? "accepted" : "refused",
                  unsigned(why.check), why.side, why.stage, why.read, why.expected);
    CHECK(!ok && why.check == c.check && why.side == c.side && why.stage == c.stage && why.read == c.read && why.expected == c.expected);
    CHECK(why.reason() == pianoDpuRouteReason(c.check, c.side, c.stage) && r.f.cursorRoute());
    ++reasons;
  }
  // One slow read pair of the counter registers must not refuse the route: the first sample fails the
  // line-phase bound, bondedDirect re-reads the pair and the second sample lands in lockstep (it refuses
  // only on two consecutive failing samples, the pattern DpuPanel.h's counter-stability double-read uses).
  {
    Rig s;
    CHECK(readyCursor(s));
    s.dpu.lineGap = 100; s.dpu.lineGapOnce = true;   // the first pair reads 100 lines apart, the re-read is clean
    CHECK(s.f.cursorRoute(&why));
    s.dpu.lineGap = 0; s.dpu.lineGapOnce = false;
    CHECK(s.f.cursorRoute());
  }
  {
    Rig s;
    CHECK(readyCursor(s));
    // A counter at the frame boundary reads total (2310 = 0x906 here): line 0 of the next frame, in lockstep with a slave at 0..12
    // or at total itself; pad1 refused 316 cursor moves on exactly this read (2026-12-13).
    const uint64_t line1 = kMdp + kIntfBase + kIntfStride + kIntfLineCount, line2 = kMdp + kIntfBase + 2 * kIntfStride + kIntfLineCount;
    s.dpu.regs[line1] = 2310; s.dpu.regs[line2] = 2310;
    CHECK(s.f.cursorRoute(&why));
    s.dpu.regs[line2] = 3;
    CHECK(s.f.cursorRoute(&why));
    s.dpu.regs[line1] = 2309; s.dpu.regs[line2] = 2310;
    CHECK(s.f.cursorRoute(&why));
    s.dpu.regs[line2] = 2311;   // beyond the frame: still refused, named bond
    CHECK(!s.f.cursorRoute(&why) && why.check == C::bond && why.read == 2311 && why.expected == 2310);
    s.dpu.regs[line1] = s.dpu.regs[line2] = 0;
    s.dpu.lineGap = 100;   // both samples of the pair out of step: the route refuses, named bond
    CHECK(!s.f.cursorRoute(&why) && why.check == C::bond && why.read == 100 && why.expected == 0);
    s.dpu.lineGap = 0;
    CHECK(s.f.cursorRoute());
  }
  // Without its scaler on, a pipe's output size is the plan's to compare (the 1:1 check reads it first otherwise).
  {
    Rig s;
    CHECK(readyCursor(s));
    const uint32_t saved = s.dpu.regs[vig1 + kOutSize];
    s.dpu.regs[vig1 + kOutSize] = 2136u << 16 | 1598;
    CHECK(!s.f.cursorRoute(&why) && why.check == C::pipeOutSize && why.side == 1 && why.read == (2136u << 16 | 1598) && why.expected == (2136u << 16 | 1600));
    s.dpu.regs[vig1 + kOutSize] = saved;
    CHECK(s.f.cursorRoute());
  }
  // A pipe staged in any other stage, in either byte, on either mixer, is refused with that stage named; other idle words for an
  // unused stage (every byte selects nothing) are taken like the firmware's.
  for (unsigned side = 0; side < 2; ++side) {
    const uint64_t lm = side ? lm1 : lm0;
    for (unsigned stage = 0; stage < kLmStages; ++stage) {
      const uint64_t sel = lm + lmStage(stage) + kLmFgSrcSel;
      const uint32_t idle = r.dpu.regs[sel];
      if (stage == 5) {   // the plan's own stage: an idle word there loses the desktop
        r.dpu.regs[sel] = 0xc0c0c0c0u;
        CHECK(!r.f.cursorRoute(&why) && why.check == C::lmStageSource && why.side == side && why.stage == 5 && why.read == 0xc0c0c0c0u &&
              why.expected == 0x4140);
        ++reasons;
      } else
        for (const uint32_t idleWord : {0xc0c0c0c0u, 0x0000c0c0u, 0x00c0c0c0u, 0x8080c0c0u, 0x0000c006u}) {
          why = {};
          r.dpu.regs[sel] = idleWord;
          CHECK(r.f.cursorRoute(&why) && why.check == C::none);
        }
      if (stage != 5)
        for (const uint32_t staged : {0x40u, 0x43u, 0x50u, 0x00u, 0x04u, 0x05u})   // VIG0, VIG3, VIG0 rect 1, DMA0, DMA4, DMA5
          for (const unsigned which : {0u, 1u}) {
            const uint32_t bad = (idle & ~(0xffu << (8 * which))) | (staged << (8 * which));
            r.dpu.regs[sel] = bad;
            const bool ok = r.f.cursorRoute(&why);
            if (ok || why.check != C::lmStageSource || why.side != side || why.stage != stage || why.read != bad || why.expected != overlay::kNoSource)
              std::printf("stage case lm%u stage %u sel %08x: %s check %u side %u stage %u read %08x expected %08x\n", side, stage, bad,
                          ok ? "accepted" : "refused", unsigned(why.check), why.side, why.stage, why.read, why.expected);
            CHECK(!ok && why.check == C::lmStageSource && why.side == side && why.stage == stage && why.read == bad && why.expected == overlay::kNoSource);
            ++reasons;
          }
      r.dpu.regs[sel] = idle;
    }
  }
  CHECK(r.f.cursorRoute());
  // A request refused for the route carries its reason; PianoDpu notes a check once, with the words, and counts every refusal.
  FakeSurface glyph(testram::kRegion1Page, 65536);   // region1 below the old base: managed (WP3's PA domain; kXnuDramBase is gone)
  r.dpu.regs[vig1 + scaler::kStepX] = 0x00100000;
  auto show = cursorReq(&glyph);
  const auto notes = r.hw.notes.size();
  CHECK(r.f.requestCursor(show) == R::route && show.routeReason == pianoDpuRouteReason(C::pipeQseed, 1));
  CHECK(r.f.requestCursor(show) == R::route && r.f.routeRefused[unsigned(C::pipeQseed)].count == 2);
  CHECK(r.hw.notes.size() == notes + 1 && r.hw.notes.back() == "DMA4 cursor route refused: pipe1-qseed: read 00100000 expected 00200000");
  checkCursorStage(r, false);
  r.dpu.regs[vig1 + scaler::kStepX] = scaler::kUnityStep;
  r.dpu.regs[ctl1 + kCtlFetchActive] = overlay::kCursorFetch;
  CHECK(r.f.requestCursor(show) == R::route && show.routeReason == pianoDpuRouteReason(C::ctlFetch, 1));
  CHECK(r.hw.said("DMA4 cursor route refused: ctl1-fetch: read 00000010 expected 00000000"));
  CHECK(r.f.routeRefused[unsigned(C::pipeQseed)].count == 2 && r.f.routeRefused[unsigned(C::ctlFetch)].count == 1);
  r.dpu.regs[ctl1 + kCtlFetchActive] = 0;
  // The step 5 probe names its refusal too.
  r.dpu.regs[ctl0 + kCtlWbActive] = 1;
  CHECK(!r.f.cursorProbe() && r.hw.said("DMA4 cursor route refused: ctl0-wb: read 00000001 expected 00000000") &&
        r.hw.said("B1b step 5: DMA4 cursor route refused"));
  r.dpu.regs[ctl0 + kCtlWbActive] = 0;
  // Restored, the firmware's words included: the plane shows, moves and routes again while shown.
  CHECK(r.f.requestCursor(show) == R::shown && !show.routeReason);
  auto move = cursorReq(&glyph, 1701);
  CHECK(r.f.requestCursor(move) == R::shown && move.moved && r.f.cursorRoute());
  CHECK(r.f.clearCursor());
  r.f.revert("model done");
  CHECK(!glyph.refs && !r.hw.liveCookies);
  std::printf("PianoDpu DMA4: the route names its first failing check (%u cases), takes the firmware's 1:1 scaler and idle stages\n", reasons);
}

// The route is read back when it can have changed, not for every request (W-202): a request of an unchanged route costs a few register
// reads, each event that can change it one verification, and a verification that does not match has today's consequences.
static void testCursorRouteEpoch()
{
  using R = PianoDpuCursorResult;
  using C = PianoDpuRouteCheck;
  Rig r;
  CHECK(readyCursor(r));
  FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536), a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
  const Stats &st = r.f.st;
  int32_t x = 100;
  unsigned reads = 0;   // of the last request
  const auto move = [&](FakeSurface *frame = nullptr) {
    auto c = cursorReq(&glyph, ++x);
    if (frame) {
      c.flipFrame = true;
      c.frame = req(frame);
    }
    const unsigned before = r.hw.reads;
    const R got = r.f.requestCursor(c);
    reads = r.hw.reads - before;
    r.hw.advance(9000);
    return got;
  };
  const auto full = [&](uint64_t from) { return st.routeVerified - from; };
  // Power-up: the first request verifies, and pays for it.
  CHECK(st.routeVerified == 0 && move() == R::shown && st.routeVerified == 1 && st.routeMismatches == 0);
  const unsigned firstReads = reads;
  // A thousand moves, and a hide and a show (the plane's own mixer stage, read back where it is written): none.
  unsigned most = 0;
  for (unsigned i = 0; i < 1000; ++i) {
    CHECK(move() == R::shown);
    most = std::max(most, reads);
  }
  CHECK(st.routeVerified == 1 && st.routeBaseChecks == 0 && firstReads > 100);
  CHECK(r.f.clearCursor() && move() == R::shown && st.routeVerified == 1);
  // The first surface over the boot framebuffer is another program (the alpha bit): one verification, at the request after it.
  uint64_t was = st.routeVerified;
  CHECK(move(&a) == R::shown && full(was) == 0 && move() == R::shown && full(was) == 1 && move() == R::shown && full(was) == 1);
  // From then on a flip changes addresses: the request after it reads the four words the flip wrote, once.
  was = st.routeVerified;
  for (unsigned i = 0; i < 100; ++i) CHECK(move(i % 2 ? &a : &b) == R::shown);
  CHECK(full(was) == 0 && st.routeBaseChecks == 99);
  CHECK(move() == R::shown && move() == R::shown && full(was) == 0 && st.routeBaseChecks == 100 && st.routeMismatches == 0);
  // The store of another owner (a slice, the panel's power, DP): one.
  r.f.routeChanged();
  r.f.routeChanged();
  CHECK(move() == R::shown && move() == R::shown && full(was) == 1);
  // A frame whose latch does not come: the frame before it is put back, and the next request verifies once.
  was = st.routeVerified;
  const unsigned flushes = r.dpu.flushWrites;
  r.hw.beforeFrame = [&] { r.dpu.latchNever = r.dpu.flushWrites < flushes + 2; };   // the flip's flush is not taken, the settle's is
  auto q = req(&b);
  CHECK(r.f.request(q) == kPianoDpuFlipLatch && st.dropped == 1);
  r.hw.beforeFrame = {};
  r.dpu.latchNever = false;
  CHECK(move() == R::shown && full(was) == 1 && move() == R::shown && full(was) == 1);
  // A route that changed and does not match: refused with its reason, the plane taken off, and read back whole by each request until it
  // matches again: what every request did before.
  const uint64_t fetch1 = kMdp + kCtlBase + kCtlStride + kCtlFetchActive;
  was = st.routeVerified;
  r.dpu.regs[fetch1] = overlay::kCursorFetch;
  r.f.routeChanged();
  for (unsigned i = 1; i <= 3; ++i) {
    auto c = cursorReq(&glyph, 200);
    CHECK(r.f.requestCursor(c) == R::route && c.routeReason == pianoDpuRouteReason(C::ctlFetch, 1) && !r.f.cursorVisible());
    CHECK(full(was) == i && st.routeMismatches == i && r.f.routeRefused[unsigned(C::ctlFetch)].count == i);
  }
  checkCursorStage(r, false);
  r.dpu.regs[fetch1] = 0;
  CHECK(move() == R::shown && full(was) == 4 && move() == R::shown && full(was) == 4 && st.routeMismatches == 3);
  // The plane's own mixer stage lost under a visible cursor: a readback refusal, as before, and counted.
  r.dpu.regs[cursorStagePa(0) + kLmBlendOp] ^= 1u;
  r.f.routeChanged();
  CHECK(move() == R::readback && st.routeMismatches == 4 && !r.f.cursorVisible() && move() == R::shown);
  // A base address that is not the one the flip wrote: refused by the short check, and the next one is whole.
  q = req(&b);
  CHECK(r.f.request(q) == kPianoDpuFlipShown);
  was = st.routeVerified;
  const uint64_t base1 = kMdp + kPipes[1].base + kSrc0Addr;
  const uint32_t good = r.dpu.regs[base1];
  r.dpu.regs[base1] = good + 64;
  auto wrong = cursorReq(&glyph, 200);
  CHECK(r.f.requestCursor(wrong) == R::route && wrong.routeReason == pianoDpuRouteReason(C::pipeAddr, 1) && full(was) == 0 &&
        st.routeMismatches == 5);
  r.dpu.regs[base1] = good;
  CHECK(move() == R::shown && full(was) == 1);
  // The periodic lines carry the counters.
  r.f.summary(true);
  char want[128];
  std::snprintf(want, sizeof want, "cursor route: verified %llu after-flip %llu mismatched 5", (unsigned long long)st.routeVerified,
                (unsigned long long)st.routeBaseChecks);
  CHECK(r.hw.said(want));
  r.f.revert("model done");
  CHECK(!glyph.refs && !a.refs && !b.refs && !r.hw.liveCookies);
  std::printf("PianoDpu DMA4: the route is read back when it can have changed: %u register reads for the first request, at most %u for a move\n",
              firstReads, most);
}

// What a pointer costs, by the driver's own register reads alone: a move, and a move with a flip of the same program, are a small part
// of the first request, which reads the route (W-202).
static void testCursorReads()
{
  using R = PianoDpuCursorResult;
  Rig r;
  CHECK(readyCursor(r));
  FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536), a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
  unsigned first = 0, move = 0, position = 0, flip = 0;
  for (int32_t i = 0; i < 60; ++i) {
    auto c = cursorReq(&glyph, 100 + i);
    if (i >= 40) {
      c.flipFrame = true;
      c.frame = req(i % 2 ? &a : &b);
    }
    const unsigned before = r.hw.reads;
    CHECK(r.f.requestCursor(c, i >= 20 && i < 40) == R::shown);
    const unsigned n = r.hw.reads - before;
    unsigned &most = !i ? first : i < 20 ? move : i < 40 ? position : flip;
    if (i < 40 || i >= 44) most = std::max(most, n);   // the first flips change the program
    r.hw.advance(9000);
  }
  std::printf("PianoDpu DMA4: register reads: first request %u, a move %u, a position-only move %u, a move with a flip %u\n", first, move,
              position, flip);
  CHECK(first > 100 && move <= 18 && position <= 18 && flip <= 24);
  r.f.revert("model done");
  CHECK(!glyph.refs && !a.refs && !b.refs && !r.hw.liveCookies);
}

static void testCursorLifecycle()
{
  using Op = PianoDpuCursorOp;
  using R = PianoDpuCursorResult;
  Rig r;
  CHECK(readyCursor(r));
  CHECK(r.f.cursorProbe());
  CHECK(r.hw.said("step 5: DMA4 x=1472 latched fsr=00000000 underrun=00000000") &&
        r.hw.said("step 5: DMA4 x=1536 latched fsr=00000000 underrun=00000000") &&
        r.hw.said("step 5: DMA4 x=3136 latched fsr=00000000 underrun=00000000"));
  checkCursorStage(r, false);
  CHECK(!r.hw.testGlyph.refs && !r.hw.liveCookies);
  FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536);
  auto show = cursorReq(&glyph);
  // The panel and mode workers use clearCursor under the timing lock.
  for (unsigned transition = 0; transition < 2; ++transition) {
    CHECK(r.f.requestCursor(show) == R::shown);
    CHECK(r.f.clearCursor());
    checkCursorStage(r, false);
  }
  // Display-off holds the plane disabled through dark idle and late swaps.
  CHECK(r.f.requestCursor(show) == R::shown);
  PianoDpuCursorRequest power{};
  power.op = Op::displayOff;
  CHECK(r.f.requestCursor(power) == R::shown && r.f.requestCursor(show) == R::paused);
  checkCursorStage(r, false);
  power.op = Op::displayOn;
  CHECK(r.f.requestCursor(power) == R::shown && r.f.requestCursor(show) == R::shown);
  CHECK(r.f.watching());
  r.dpu.status |= kUnderrunBits;
  r.f.watch();
  // One underrun while the cursor is on the panel is counted: the cursor stays, nothing is let go.
  checkCursorStage(r, true);
  CHECK(r.f.state == State::ready && !r.f.suspended() && glyph.refs == 1);
  r.dpu.status |= kUnderrunBits;
  r.f.watch();
  // The second check in a row: flips given up for a while (not off for the boot): the cursor and its window let go.
  checkCursorStage(r, false);
  CHECK(r.f.state == State::ready && r.f.suspended() && !glyph.refs && !r.hw.liveCookies);
  r.f.revert("model done");
  std::puts("PianoDpu DMA4: panel and mode preparation, dark/late swap, wake and idle watchdog");
}

static void testCursorUnconfirmedRetirement()
{
  using R = PianoDpuCursorResult;
  Rig r;
  CHECK(readyCursor(r));
  FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536);
  auto show = cursorReq(&glyph);
  // One mixer rejects the initial selector. The other may have accepted it.
  r.dpu.ignoredWrite = cursorStagePa(1) + kLmFgSrcSel;
  CHECK(r.f.requestCursor(show) == R::readback);
  checkCursorStage(r, false);
  r.dpu.ignoredWrite = 0;
  CHECK(r.f.requestCursor(show) == R::shown);

  // The removal's flush does not latch, nor does its second try: no quarantine now. The stage registers go back to the cursor
  // software shows (a frame to come takes what software says is on the panel), the glyph stays mapped, the removal is refused
  // and counted; once the engine latches again the plane goes off.
  r.dpu.latchNever = true;
  CHECK(!r.f.clearCursor() && !r.f.quarantined() && r.f.state == State::ready);
  CHECK(r.f.smmuOn && glyph.refs == 1);
  CHECK(r.f.cursorVisible() && r.f.rec.streak == 1 && r.f.st.cursorDrops == 1 && r.f.st.unsettled == 1);
  CHECK(r.dpu.rd(cursorStagePa(0) + kLmFgSrcSel) == overlay::kCursorSource &&
        r.dpu.rd(cursorStagePa(1) + kLmFgSrcSel) == overlay::kCursorSource);
  r.dpu.latchNever = false;
  CHECK(r.f.clearCursor() && !r.f.quarantined());
  checkCursorStage(r, false);
  r.f.revert("model done");
  CHECK(!glyph.refs && !r.hw.liveCookies);
}

// Ready desktop and pointer changes consume a single latch, at each Piano rate.
static void testCursorJoinedDrag()
{
  for (unsigned hz : {60, 90, 120, 144}) {
    Rig r;
    r.hw.frameUs = 1000000 / hz;
    CHECK(readyCursor(r));
    FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536);
    FakeSurface a(0x8d0000000ull, kPanelHeight * kSplashStride), b(0x8e0000000ull, kPanelHeight * kSplashStride);
    for (unsigned i = 0; i < hz; ++i) {
      const unsigned x = (i & 1 ? 1601 : 1471) + i % 128;
      auto move = cursorReq(&glyph, x);
      move.frame = req(i & 1 ? &b : &a);
      move.flipFrame = move.producerComplete = true;
      const auto before = r.dpu.flushWrites;
      const auto edge = r.hw.nextFrame, seq = r.hw.vsyncSeq;
      CHECK(r.f.requestCursor(move) == PianoDpuCursorResult::shown);
      CHECK(move.frame.latchTimeAbs == edge && move.frame.latchSeq == seq + 1);
      CHECK(r.dpu.flushWrites == before + 1 && !r.dpu.pendingFlush);
      CHECK(r.dpu.act(8, kOutXy) == (100u << 16 | x) && r.dpu.lastFetch.front() == (i & 1 ? b : a).pages[0]);
    }
    r.f.revert("model done");
    CHECK(!r.hw.liveCookies);
  }
  Rig r;
  CHECK(readyCursor(r));
  FakeSurface a(testram::kWindowStretch + 0x6000000, 65536), b(testram::kWindowStretch + 0x8000000, 65536);
  auto move = cursorReq(&a);
  CHECK(r.f.requestCursor(move) == PianoDpuCursorResult::shown);
  Scan scan(r, false);
  const auto placed = r.hw.observeWrite;
  r.hw.observeWrite = [&](uint64_t pa, uint32_t v) {
    if (pa == DpuModel::kFlush) scan.to(2305);   // too late for a proof at the edge that takes it: the time is that edge's all the same
    placed(pa, v);
  };
  scan.to(100);
  const auto edge = r.hw.nextFrame;
  move = cursorReq(&b);
  CHECK(r.f.requestCursor(move) == PianoDpuCursorResult::shown);
  CHECK(move.frame.latchTimeAbs == edge && move.frame.latchSeq + 1 == r.hw.vsyncSeq);
  r.hw.observeWrite = placed;
  r.hw.irqDead = true;
  ++move.x;
  CHECK(r.f.requestCursor(move) == PianoDpuCursorResult::shown && !move.frame.latchTimeAbs && !move.frame.latchSeq);
  r.f.revert("model done");
  std::puts("DMA4 combined drag: 414 frames at 60/90/120/144 Hz, accepting IRQ, bonded drain and poll");
}

// A fullscreen video on the base pair (YUV base plane, increment 1): the route compares against the staged YUV program.
static void testYuvCursorRoute()
{
  using C = PianoDpuRouteCheck;
  using R = PianoDpuCursorResult;
  struct Direct {
    Rig &r;
    void wr(uint64_t pa, uint32_t v) { r.dpu.regs[pa] = v; }
  };
  Rig r;
  CHECK(readyCursor(r));
  overlay::RouteRefusal why;
  const auto route = [&] { why = {}; return r.f.cursorRoute(&why); };   // a success leaves why as it was
  const uint64_t vig0 = kMdp + kPipes[0].base, vig1 = kMdp + kPipes[1].base, lm0 = kMdp + kLmBase, lm1 = lm0 + kLmStride;
  const scaler::Nv12Planes planes{{r.f.current.base, r.f.current.base + 0x400000}, {r.f.current.stride, r.f.current.stride}};
  const auto plan = overlay::makeVideoPlan({true, overlay::kCursorStage}, {1920, 1080});
  CHECK(plan.ok && plan.yuv);
  scaler::YuvProgram program[2];
  for (unsigned side = 0; side < 2; ++side) program[side] = scaler::yuv(plan.base[side], r.f.path.pipe[side].opMode, planes);
  // What does not qualify: a BGRA plan, a plan at another stage, and nothing changes in the route.
  CHECK(!r.f.stageYuvBase(overlay::makePlan({true, overlay::kCursorStage}), program));
  CHECK(!r.f.stageYuvBase(overlay::makeVideoPlan({true, 3}, {1920, 1080}), program) && !r.f.stageYuvBase({}, program));
  CHECK(route() && why.check == C::none);
  CHECK(r.f.stageYuvBase(plan, program) && !r.f.stageYuvBase(plan, program));   // once
  // The pipes still hold the BGRA desktop: a route that would blend over a video the pipes do not show is refused.
  CHECK(!route() && why.check != C::none);
  Direct d{r};
  for (unsigned side = 0; side < 2; ++side) scaler::writeYuv(d, side, program[side]);
  CHECK(route() && why.check == C::none);
  CHECK(r.dpu.regs[vig0 + kSrcFormat] == scaler::kNv12Format && r.dpu.regs[vig1 + scaler::kCscOpMode] == 3);
  // The hardware cursor shows, moves and clears over the video.
  FakeSurface glyph(kXnuDramBase + 0x6000000, 65536);
  auto show = cursorReq(&glyph);
  CHECK(r.f.requestCursor(show) == R::shown && route() && why.check == C::none);
  auto move = cursorReq(&glyph, 1590, 200);
  CHECK(r.f.requestCursor(move) == R::shown && route() && why.check == C::none);
  CHECK(r.f.clearCursor() && route() && why.check == C::none);
  // A foreign pipe in any other stage of either mixer still refuses, the stage named.
  for (unsigned side = 0; side < 2; ++side) {
    const uint64_t lm = side ? lm1 : lm0;
    for (unsigned stage = 0; stage < kLmStages; ++stage) {
      if (stage == 5) continue;
      const uint64_t sel = lm + lmStage(stage) + kLmFgSrcSel;
      const uint32_t idle = r.dpu.regs[sel], bad = (idle & ~0xffu) | 0x43u;   // VIG3
      r.dpu.regs[sel] = bad;
      CHECK(!route() && why.check == C::lmStageSource && why.side == side && why.stage == stage && why.read == bad);
      r.dpu.regs[sel] = idle;
    }
  }
  CHECK(r.f.cursorRoute());
  // The pipes must carry the video's own words: the BGRA ones, a different CSC, a foreign matrix state or scaler are refused by name.
  struct Case { C check; uint64_t reg; uint32_t bad, expected; };
  const Case cases[] = {
    {C::pipeFormat, vig0 + kSrcFormat, r.f.path.pipe[0].format[0], scaler::kNv12Format},
    {C::pipeUnpack, vig1 + kUnpack, r.f.path.pipe[1].unpack, scaler::kNv12Unpack},
    {C::pipeOpMode, vig0 + scaler::kCscOpMode, 0, 3},
    {C::pipeQseed, vig1 + scaler::kMode, scaler::kRgbBilinear8, scaler::value(program[1].scaler, scaler::kMode)},
    {C::pipeQseed, vig0 + scaler::kStepX, scaler::kUnityStep, scaler::value(program[0].scaler, scaler::kStepX)},
    {C::pipeQseed, vig1 + scaler::kBlock + 0x1c, scaler::kUnityStep, scaler::value(program[1].scaler, scaler::kBlock + 0x1c)},
  };
  for (const auto &c : cases) {
    const uint32_t saved = r.dpu.regs[c.reg];
    r.dpu.regs[c.reg] = c.bad;
    CHECK(!route() && why.check == c.check && why.read == c.bad && why.expected == c.expected);
    r.dpu.regs[c.reg] = saved;
    CHECK(r.f.cursorRoute());
  }
  // Back to the desktop: the YUV words no longer belong, the BGRA ones do again once the pipes are restored.
  r.f.clearYuvBase();
  CHECK(!route() && why.check != C::none);
  CHECK(r.f.stageYuvBase(plan, program) && r.f.cursorRoute());
  r.f.revert("model done");
  CHECK(!glyph.refs && !r.hw.liveCookies);
  std::puts("PianoDpu YUV base: the cursor route takes the staged video program and refuses foreign pipes, formats and CSC/scaler state");
}

// ------------------------------------------------------------------------------------- the fullscreen video flip
// The programming trace of a BGRA session (flips, the cursor over them, the way back), as a hash: the same function runs on main's
// sources (docs/drivers/dpu.md, increment 2: the switch at 0 changes no register write).
static uint64_t traceHash(const std::vector<std::pair<uint64_t, uint32_t>> &writes)
{
  uint64_t h = 1469598103934665603ull;
  for (const auto &[pa, v] : writes) {
    h = (h ^ pa) * 1099511628211ull;
    h = (h ^ v) * 1099511628211ull;
  }
  return h;
}
static uint64_t bgraSessionHash()
{
  Rig r;
  CHECK(readyCursor(r));
  FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800), glyph(kXnuDramBase + 0x6000000, 65536);
  r.dpu.writes.clear();
  auto &timing = r.f.presentTiming;
  auto q = req(&a);
  timing.observedUs = r.hw.nowUs();
  timing.pending = true;
  CHECK(r.f.request(q) == kPianoDpuFlipShown);
  auto c = cursorReq(&glyph);
  CHECK(r.f.requestCursor(c) == PianoDpuCursorResult::shown);
  c = cursorReq(&glyph, 1590, 200);
  CHECK(r.f.requestCursor(c) == PianoDpuCursorResult::shown);
  q = req(&b);
  timing.observedUs = r.hw.nowUs();
  timing.pending = true;
  CHECK(r.f.request(q) == kPianoDpuFlipShown);
  CHECK(timing.late[0] == 2);
  CHECK(r.f.clearCursor());
  q = req(nullptr);
  CHECK(r.f.request(q) == kPianoDpuFlipShown);
  return traceHash(r.dpu.writes);
}

static void testLinearDirect(Rig &r)
{
  CHECK(r.ready());
  directCrossbar(r);
  r.f.cfg.directScanout = true;
  FakeSurface a(0x8c3000000ull, kSplashStride * kPanelHeight), b(0x8d3000000ull, kSplashStride * kPanelHeight);
  auto qa = directRequest(r, &a), qb = directRequest(r, &b), shadow = directRequest(r, nullptr);
  r.dpu.writes.clear();
  r.smmu.writes.clear();
  CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
  CHECK(r.f.requestDirect(qb) == kPianoDpuFlipShown);
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
  CHECK(a.refs == 1 && !b.refs);   // the earlier cached frame stays mapped; the retired frame's window is released
  CHECK(!r.dpu.writes.empty() && !r.smmu.writes.empty());
}

static constexpr uint64_t kUbwcMetaBytes = 256ull * 544, kUbwcDataBytes = 12800ull * 2144;
static constexpr uint64_t kUbwcBytes = kUbwcMetaBytes + kUbwcDataBytes;
static UbwcRequest ubwcRequest(FakeSurface *surface, uint32_t format = kFourccBgra)
{
  UbwcRequest u{req(surface, kSplashStride, format), {0, 256, kQcomCompressed, kUbwcMetaBytes, kUbwcDataBytes}};
  u.plane.seed = surface ? surface->seed : 0;
  u.flip.version = kUbwcVersion;
  u.flip.size = sizeof u;
  u.flip.planes = 2;
  u.flip.offset = kUbwcMetaBytes;
  u.producerComplete = true;
  return u;
}

static void checkRestoredRgb(Rig &r, uint32_t base, bool boot)
{
  for (unsigned side = 0; side < 2; ++side) {
    const auto &p = r.f.path.pipe[side];
    CHECK(r.dpu.act(side, kSrc0Addr) == base + p.offset[0]);
    CHECK(r.dpu.act(side, kUnpack) == p.unpack);
    CHECK(r.dpu.act(side, kSrc2Addr) == p.addr2);
    CHECK(r.dpu.act(side, kYStride0) == p.ystride0 && r.dpu.act(side, kYStride1) == p.ystride1);
    CHECK(r.dpu.act(side, kUbwcStatic) == p.ubwcStatic && r.dpu.act(side, kSrcXy) == p.srcXy);
    CHECK(r.dpu.rd(kMdp + kPipes[side].base + kFetchConfig) == p.fetchConfig);
    CHECK(r.dpu.act(side, kOpMode) == (p.opMode & ~1u));
    CHECK(r.dpu.act(side, kSrcFormat) == (boot ? 0x000237ffu : 0x000236ffu));
  }
  CHECK(!r.f.current.ubwc && !r.f.ubwcStaged);
}

static void testLiveUbwcAlias()
{
  Rig r;
  CHECK(r.ready());
  FakeSurface surface(0x8d0000000ull, kUbwcBytes);
  auto u = ubwcRequest(&surface);
  CHECK(r.f.requestUbwc(u) == kPianoDpuFlipShown);
  auto linear = req(&surface);
  const unsigned writes = r.dpu.flushWrites;
  CHECK(r.f.request(linear, true) == kPianoDpuFlipFormat && r.dpu.flushWrites == writes);
  CHECK(r.f.current.ubwc && surface.refs == 1);
  CHECK(r.f.current.compressed.metaBytes == kUbwcMetaBytes && r.f.current.compressed.offset == kUbwcMetaBytes);
  ++surface.seed;
  CHECK(r.f.requestUbwc(u) == kPianoDpuFlipStale);
  // WindowServer draws the frame on the panel again and offers it: the pipes fetch it already, and a capture has to find
  // the new revision.
  ++u.plane.seed;
  CHECK(r.f.requestUbwc(u) == kPianoDpuFlipShown && r.dpu.flushWrites == writes && surface.refs == 1);
  CHECK(r.f.current.ubwc && r.f.current.compressed.seed == surface.seed && r.f.st.reshows == 1);
  // Tiles at another place of the same backing are another program.
  auto moved = u;
  moved.flip.rowBytes += 256;
  moved.plane.dataBytes += 256 * 2144;
  surface.length += 256 * 2144;
  r.f.backingBytes[r.f.slots.shown] = surface.length;
  CHECK(r.f.requestUbwc(moved) != kPianoDpuFlipShown && r.dpu.flushWrites == writes);
  surface.length -= 256 * 2144;
  for (unsigned i = 0; i < 2; ++i) {
    r.dpu.regs[kMdp + kPipes[1].base + kUbwcError] = UINT32_MAX;
    r.f.watch();
  }
  CHECK(r.f.state == State::ready && r.f.suspended() && !surface.refs);
  if (surface.refs) r.f.revert("model done");
}

static PianoDpuDirectRequest directTiles(Rig &r, FakeSurface &surface)
{
  auto q = directRequest(r, &surface);
  const auto u = ubwcRequest(&surface, kFourccLosslessBgra);
  q.flip.offset = u.flip.offset;
  q.flip.format = u.flip.format;
  q.flip.planes = u.flip.planes;
  q.plane = u.plane;
  return q;
}

// The panel's own size through every native path of a desktop frame: rows and tiles under a lease with the cursor, a kept frame, the
// ordinary flips of both, and the way back to the boot framebuffer.
static uint64_t nativeSessionHash()
{
  Rig r;
  CHECK(readyCursor(r, true));
  r.f.cfg.directScanout = true;
  r.f.cfg.scaler = true;
  FakeSurface a(0x8c3000000ull, 12800ull * 2136), b(0x8d3000000ull, 12800ull * 2136), t(0x8e3000000ull, kUbwcBytes),
      u(0x8e8000000ull, kUbwcBytes), glyph(kXnuDramBase + 0x6000000, 65536);
  r.dpu.writes.clear();
  auto cursor = cursorReq(&glyph, 1577);
  auto qa = directRequest(r, &a), qb = directRequest(r, &b), qt = directTiles(r, t), qu = directTiles(r, u);
  auto shadow = directRequest(r, nullptr);
  qa.activeSlots = qa.changedSlots = qt.activeSlots = qt.changedSlots = 3;
  CHECK(r.f.requestDirect(qa, &cursor) == kPianoDpuFlipShown && r.f.requestDirect(qt, &cursor) == kPianoDpuFlipShown);
  auto move = cursorReq(&glyph, 1701, 101);
  CHECK(r.f.requestCursor(move) == PianoDpuCursorResult::shown);
  CHECK(r.f.requestDirect(shadow, nullptr, true) == kPianoDpuFlipShown && r.f.clearCursor());
  CHECK(r.f.requestDirect(qu) == kPianoDpuFlipShown);
  PianoDpuFlipRequest keep{};
  CHECK(r.f.keepDirect(keep) == kPianoDpuFlipShown);
  CHECK(r.f.requestDirect(qb) == kPianoDpuFlipShown && r.f.requestDirect(shadow) == kPianoDpuFlipShown);
  auto rows = req(&a);
  auto tiles = ubwcRequest(&t);
  CHECK(r.f.request(rows) == kPianoDpuFlipShown && r.f.requestUbwc(tiles) == kPianoDpuFlipShown);
  auto boot = req(nullptr);
  CHECK(r.f.request(boot) == kPianoDpuFlipShown);
  return traceHash(r.dpu.writes);
}

// The shadow is linear. A cached UBWC flip out of it can reach CTL acceptance without the later edge on both links.
// Once the links advance again, display-off must be able to flush the shadow over those staged tiles.
static void testDirectDisplayOff()
{
  Rig r;
  CHECK(readyCursor(r, true));
  r.f.cfg.directScanout = true;
  r.f.sharedContext = r.hw.sharedSmmu = true;
  FakeSurface a(0x8c3000000ull, kUbwcBytes), b(0x8d5000000ull, kUbwcBytes);
  auto qa = directTiles(r, a), qb = directTiles(r, b), shadow = directRequest(r, nullptr);
  FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536);
  auto cursor = cursorReq(&glyph);
  qa.activeSlots = qb.activeSlots = 3;
  auto ordinary = ubwcRequest(&a, kFourccLosslessBgra);
  CHECK(r.f.requestUbwc(ordinary) == kPianoDpuFlipShown);
  CHECK(r.f.requestDirect(qa, &cursor) == kPianoDpuFlipStale && !r.f.directBusy());
  CHECK(r.f.requestDirect(qb, &cursor) == kPianoDpuFlipShown);
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !r.f.current.ubwc);
  CHECK(a.refs == 1 && !a.lease.references && !b.refs);

  const auto maps = r.f.st.maps;
  const unsigned invalidations = r.hw.invalidations();
  r.f.presentTiming.pending = true;
  r.dpu.rightStalled = true;
  CHECK(r.f.requestDirect(qa, &cursor) == kPianoDpuFlipIndeterminate);
  CHECK(r.f.directUncertain && r.f.ubwcStaged && !r.f.current.ubwc && r.f.slots.pending >= 0);
  CHECK(r.f.presentTiming.late[0] == 1 && !r.f.presentTiming.latchTimeouts);
  CHECK(r.f.st.maps == maps && r.hw.invalidations() == invalidations && a.lease.references == 1);
  CHECK(r.f.requestUbwc(ordinary) == kPianoDpuFlipPaused && !r.f.clearCursor());
  r.dpu.rightStalled = false;
  const auto flushes = r.dpu.flushWrites;
  r.hw.beforeFrame = [&] { CHECK(a.refs == 1 && a.lease.references == 1); };
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
  r.hw.beforeFrame = {};
  CHECK(r.dpu.flushWrites == flushes + 1 && !r.f.directBusy() && r.f.slots.pending < 0);
  CHECK(!a.refs && !a.lease.references && !r.f.cursorVisible());
  checkCursorStage(r, false);
  checkRestoredRgb(r, uint32_t(kSplash), true);
  CHECK(r.f.requestDirect(qb, &cursor) == kPianoDpuFlipShown);
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !r.f.directBusy());
  r.f.revert("model done");
  CHECK(!r.hw.liveCookies && !glyph.refs);
}

// A cursor word that does not read back stops a direct frame, or a cursor update over one, before the flush. The frame shown stays
// served and leased, the refused one takes no lease, and the shadow's flush takes the staged cursor off.
static void testDirectCursorReadback()
{
  constexpr uint64_t bytes = kSplashStride * kPanelHeight;
  for (unsigned kind = 0; kind < 3; ++kind) {   // the first direct frame, the next one, a cursor update
    Rig r;
    CHECK(readyCursor(r, true));
    r.f.cfg.directScanout = true;
    FakeSurface a(0x8c3000000ull, bytes), b(0x8d3000000ull, bytes), glyph(testram::kWindowStretch + 0x6000000, 65536);
    auto qa = directRequest(r, &a), qb = directRequest(r, &b), shadow = directRequest(r, nullptr);
    if (kind) CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
    auto cursor = cursorReq(&glyph);
    qb.activeSlots = 3;
    r.dpu.ignoredWriteOnce = overlay::kCursorSspp + kOutXy;
    const auto flushes = r.dpu.flushWrites;
    if (kind == 2) CHECK(r.f.requestCursor(cursor) == PianoDpuCursorResult::readback);
    else CHECK(r.f.requestDirect(qb, &cursor) == kPianoDpuFlipCursorRefused && cursor.result == PianoDpuCursorResult::readback);
    CHECK(r.dpu.flushWrites == flushes && !r.dpu.ignoredWriteOnce);
    CHECK(!r.f.directUncertain && r.f.directBusy() == (kind != 0) && r.f.slots.pending < 0);
    CHECK(a.lease.references == (kind != 0) && !b.lease.references && !b.refs && leasesOwned(r));
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !r.f.directBusy() && !windowLeases(r));
    CHECK(r.f.clearCursor() && !r.f.cursorVisible());
    checkCursorStage(r, false);
    CHECK(r.f.requestDirect(qb, &cursor) == kPianoDpuFlipShown && r.f.cursorVisible());
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
    r.f.revert("model done");
    CHECK(!r.hw.liveCookies && !glyph.refs);
  }
}

// What a pipe scans while a producer can write it is the hazard: every window an active base address points into holds a lease.
static bool fetchesLeased(Rig &r)
{
  for (unsigned side = 0; side < 2; ++side) {
    const int w = sm::windowAt(r.dpu.act(side, kSrc0Addr));
    if (w >= 0 && w < int(sm::kSlots) && !(r.f.slots.slot[w].cookie && static_cast<Cookie *>(r.f.slots.slot[w].cookie)->lease)) return false;
  }
  return true;
}
static bool scansSplash(Rig &r) { return r.dpu.act(0, kSrc0Addr) == kSplash && r.dpu.act(1, kSrc0Addr) == kSplash; }

// CTL_FLUSH reads 0 and both links count on while one pipe never took its address, or while the flush itself never went out: that is
// no end of a lease, whichever flush it was (the next frame's, the return, a give-up, a revert), whatever fault is recorded. The next
// return is.
static void testDirectLostStore()
{
  enum class Way { frame, retire, giveUp, revert };
  enum class Lost { left, right, flush };
  for (Way way : {Way::frame, Way::retire, Way::giveUp, Way::revert})
    for (Lost lost : {Lost::left, Lost::right, Lost::flush})
      for (bool tiles : {false, true})
        for (bool faulted : {false, true}) {
          Rig r;
          CHECK(readyCursor(r, true));
          r.f.cfg.directScanout = true;
          r.f.sharedContext = r.hw.sharedSmmu = true;
          FakeSurface a(0x8c3000000ull, kUbwcBytes), b(0x8d5000000ull, kUbwcBytes), glyph(testram::kWindowStretch + 0x6000000, 65536);
          auto qa = tiles ? directTiles(r, a) : directRequest(r, &a), qb = directRequest(r, &b), shadow = directRequest(r, nullptr);
          auto cursor = cursorReq(&glyph);
          qa.activeSlots = 3;
          r.hw.afterFrame = [&] { CHECK(fetchesLeased(r)); };
          CHECK(r.f.requestDirect(qa, &cursor) == kPianoDpuFlipShown);
          if (faulted) r.smmu.fault(uint32_t(kSplash), 3, 2);   // no window's: unclear
          const unsigned side = lost == Lost::right;
          if (lost == Lost::flush) r.hw.refuseOnce = DpuModel::kFlush;
          else r.dpu.ignoredWriteOnce = kMdp + kPipes[side].base + kSrc0Addr;
          if (way == Way::frame) CHECK(r.f.requestDirect(qb) == kPianoDpuFlipIndeterminate && b.lease.references == 1);
          if (way == Way::retire) CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate);
          if (way == Way::giveUp) CHECK(!r.f.giveUp("model storm"));
          if (way == Way::revert) r.f.revert("model fault");
          CHECK(!r.hw.refuseOnce && !r.dpu.ignoredWriteOnce && !r.dpu.pendingFlush && sm::windowAt(r.dpu.act(side, kSrc0Addr)) == 0);
          CHECK(a.lease.references == 1 && a.refs == 1 && a.md.wired == 1 && r.f.directBusy() && fetchesLeased(r));
          r.hw.advance(20000);
          CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && scansSplash(r));
          CHECK(!a.lease.references && !b.lease.references && !windowLeases(r) && !r.f.directBusy() && !faultPending(r));
          CHECK(!(r.dpu.active[kMdp + kCtlBase + kCtlFetchActive] & overlay::kCursorFetch) && !r.f.cursorVisible());
          CHECK(!r.f.quarantined() && r.f.state == (way == Way::giveUp || way == Way::revert ? State::failed : State::ready));
          if (r.f.state == State::ready) {
            CHECK(r.f.requestDirect(qb) == kPianoDpuFlipShown && r.f.requestDirect(shadow) == kPianoDpuFlipShown);
            r.f.revert("model done");
            CHECK(!r.hw.liveCookies);
          }
        }
}

// An uncertain direct frame has one way out, the return, and it stays open: the watch does not end flips over it, and a give-up or a
// revert the panel does not take leaves the next return its lease to end.
static void testDirectReturnStaysOpen()
{
  constexpr uint64_t bytes = kSplashStride * kPanelHeight;
  enum class Way { watchFault, watchUnderrun, giveUp, revert };
  for (Way way : {Way::watchFault, Way::watchUnderrun, Way::giveUp, Way::revert}) {
    Rig r;
    CHECK(readyCursor(r, true));
    r.f.cfg.directScanout = true;
    r.f.sharedContext = r.hw.sharedSmmu = true;
    FakeSurface ordinary(0x8c3000000ull, bytes), a(0x8d3000000ull, bytes), glyph(testram::kWindowStretch + 0x6000000, 65536);
    auto under = req(&ordinary);
    auto direct = directRequest(r, &a), shadow = directRequest(r, nullptr);
    auto cursor = cursorReq(&glyph);
    direct.activeSlots = 3;
    r.hw.afterFrame = [&] { if (r.f.directBusy() && sm::windowAt(r.dpu.act(0, kSrc0Addr)) == 1) CHECK(fetchesLeased(r)); };
    CHECK(r.f.request(under) == kPianoDpuFlipShown);
    r.dpu.rightStalled = true;   // the first direct frame: taken, the right link not known to have left the ordinary one
    CHECK(r.f.requestDirect(direct, &cursor) == kPianoDpuFlipIndeterminate && !r.f.directShown && a.lease.references == 1);
    if (way != Way::watchUnderrun) r.smmu.fault(uint32_t(kSplash), 3, 2);
    if (way == Way::watchFault) r.f.watch();
    if (way == Way::watchUnderrun)
      for (unsigned i = 0; i < 3; ++i) {
        r.dpu.underrunNext = true;
        r.hw.advance(9000);
        r.f.watch();
      }
    if (way == Way::giveUp) CHECK(!r.f.giveUp("model storm"));
    if (way == Way::revert) r.f.revert("model fault");
    CHECK(a.lease.references == 1 && a.refs == 1 && r.f.directBusy() && !r.f.quarantined());
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate && a.lease.references == 1);
    r.dpu.rightStalled = false;
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && scansSplash(r) && !windowLeases(r) && !r.f.directBusy());
    CHECK(!r.f.quarantined() && r.f.state == (way == Way::giveUp || way == Way::revert ? State::failed : State::ready));
    r.hw.afterFrame = {};
  }
}

// The return is proven: the caller is told so whatever is found after it, with no further flush to miss. A fault that names no single
// output is told, counted and cleared (Linux arm_smmu_context_fault): it does not end flips or the hardware cursor, and a bank whose
// HUPCF reads 0 serves both outputs again. Only a bank that is not known to be ours is left alone, with every pin, and flips are off.
static void testDirectReturnFault()
{
  constexpr uint64_t bytes = kSplashStride * kPanelHeight;
  enum Case { both, splash, outside, highAddress, write, stalled, tlbConflict, changedBank, duplicate };
  for (Case which : {both, splash, outside, highAddress, write, stalled, tlbConflict, changedBank, duplicate})
    for (bool hupcf : {true, false})
      for (bool secondMissed : {false, true}) {
        Rig r;
        r.smmu.ignoreHupcf = !hupcf;
        CHECK(readyCursor(r, true));
        r.f.cfg.directScanout = true;
        r.f.sharedContext = r.hw.sharedSmmu = true;
        if (which == both) r.f.cfg.dpHoldsScanout = [] { return true; };
        FakeSurface a(0x8c3000000ull, bytes), b(0x8d3000000ull, bytes), glyph(testram::kWindowStretch + 0x6000000, 65536);
        auto qa = directRequest(r, &a), qb = directRequest(r, &b), shadow = directRequest(r, nullptr);
        CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
        const uint32_t cb = r.smmu.cb();
        r.smmu.fault(which == splash ? uint32_t(kSplash) : which == outside ? 0x1000 : r.f.current.base, 3, 2);
        if (which == both) r.smmu.fault(external::kSurfaces.iova(0), 3, 2);
        if (which == highAddress) r.smmu.regs[cb + sm::kFarHi] = 1;
        if (which == write) r.smmu.regs[cb + sm::kFsynr0] |= sm::kFsynr0Write;
        if (which == stalled) r.smmu.regs[cb + sm::kFsr] |= sm::kFsrSs;
        if (which == tlbConflict) r.smmu.regs[cb + sm::kFsr] |= 1u << 5;
        if (which == changedBank) r.smmu.regs[sm::s2crOffset(5)] = 3;
        if (which == duplicate) r.smmu.regs[sm::smrOffset(6)] = 0x80000802;
        const auto flushes = r.dpu.flushWrites;
        // The right link stops with a second flush, if there is one.
        if (secondMissed) r.hw.beforeFrame = [&] { r.dpu.rightStalled = r.dpu.flushWrites > flushes + 1; };
        CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && scansSplash(r) && r.dpu.flushWrites == flushes + 1);
        r.hw.beforeFrame = {};
        r.dpu.rightStalled = false;
        CHECK(!r.f.directBusy() && !a.lease.references && !windowLeases(r) && !r.f.quarantined());
        if (which == changedBank || which == duplicate) {
          CHECK(r.f.state == State::failed && faultPending(r) && a.refs == 1 && a.md.wired == 1);
          continue;
        }
        CHECK(r.f.state == State::ready && !faultPending(r) && !a.refs && !a.md.wired && r.f.st.unclearFaults == 1);
        r.hw.advance(9000);
        CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch.front() == kSplash);   // the bank serves every read again
        auto cursor = cursorReq(&glyph);
        qb.activeSlots = 3;
        CHECK(r.f.requestDirect(qb, &cursor) == kPianoDpuFlipShown && r.f.cursorVisible());
        CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
        r.f.revert("model done");
        CHECK(!r.hw.liveCookies);
      }
  // A streak of failed direct frames ends flips after a proven return, and that end does not reach the panel: still the return's answer.
  Rig r;
  CHECK(r.ready());
  directCrossbar(r);
  r.f.cfg.directScanout = true;
  r.f.sharedContext = r.hw.sharedSmmu = true;
  r.f.cfg.missStreak = 1;
  r.f.cfg.rearms = 0;
  FakeSurface a(0x8c3000000ull, bytes);
  auto qa = directRequest(r, &a), shadow = directRequest(r, nullptr);
  r.dpu.underrunNext = true;
  CHECK(r.f.requestDirect(qa) == kPianoDpuFlipIndeterminate && a.lease.references == 1);
  // The splash latched, then while the window's invalidation is waited for: a new fault, and no more latches.
  r.hw.frameUs = 3000;
  r.smmu.syncBusy = 4500;
  unsigned splashFrames = 0;
  r.hw.afterFrame = [&] {
    if (!scansSplash(r) || ++splashFrames != 2) return;
    r.smmu.fault(uint32_t(kSplash), 3, 2);
    r.dpu.latchNever = true;
  };
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && scansSplash(r) && splashFrames > 2);
  CHECK(!r.f.directBusy() && !a.lease.references && !a.refs && r.f.quarantined());
}

// An ordinary flush with no answer can still put its window on the panel. A direct request for that same surface that is refused before
// its own flush leaves the lease it brought on the window, asks for the shadow, and the shadow's drain ends both.
static void testDirectHeldLease()
{
  constexpr uint64_t bytes = kSplashStride * kPanelHeight;
  enum class Refusal { layout, revision, clean, fence, stale, cursorMap, cursorWord, restamped };
  for (bool pending : {true, false})   // the window waits to latch, or another one does and it is only held
    for (Refusal refusal : {Refusal::layout, Refusal::revision, Refusal::clean, Refusal::fence, Refusal::stale, Refusal::cursorMap,
                            Refusal::cursorWord, Refusal::restamped}) {
      Rig r;
      CHECK(readyCursor(r, true));
      r.f.cfg.directScanout = true;
      r.f.sharedContext = r.hw.sharedSmmu = true;
      FakeSurface a(0x8c3000000ull, bytes), b(0x8d3000000ull, kUbwcBytes), c(0x8e3000000ull, bytes),
                  glyph(testram::kWindowStretch + 0x6000000, 65536);
      auto fa = req(&a), fb = req(&b), fc = req(&c);
      CHECK(r.f.request(fa) == kPianoDpuFlipShown);
      // b's flush lands late: taken by a frame start, its settle is not, nor is c's after it.
      r.dpu.latchNever = true;
      CHECK(r.f.request(fb) == kPianoDpuFlipLatch);
      if (!pending) CHECK(r.f.request(fc) == kPianoDpuFlipLatch);
      const int slot = r.f.slots.find(&b, fb.memory);
      CHECK(slot == 1 && (r.f.rec.held & 2u) && (r.f.slots.pending == slot) == pending && !b.lease.references);
      for (unsigned side = 0; side < 2; ++side) r.dpu.active[kMdp + kPipes[side].base + kSrc0Addr] = sm::slotIova(1);
      r.dpu.latchNever = false;
      r.dpu.pendingFlush = 0;
      auto direct = directRequest(r, &b), shadow = directRequest(r, nullptr);
      auto cursor = cursorReq(&glyph);
      const auto flushes = r.dpu.flushWrites;
      if (refusal == Refusal::layout) direct = directTiles(r, b);   // tiles in the memory that flush can still show as rows
      if (refusal == Refusal::revision) ++direct.seed;
      if (refusal == Refusal::clean) r.hw.failCleanBytes = UINT64_MAX;
      if (refusal == Refusal::fence || refusal == Refusal::restamped) r.hw.duringDirectClean = [&] { b.lease.effective = false; };
      if (refusal == Refusal::stale) r.hw.duringDirectClean = [&] { b.seed += 1; };
      if (refusal == Refusal::restamped) b.setCacheable(0, 1, true);   // not the window the direct frame would use: that one is mapped anew
      if (refusal == Refusal::restamped) r.f.directStamp[1].valid = true;
      if (refusal == Refusal::cursorMap) glyph.mapFails = true;
      if (refusal == Refusal::cursorWord) r.dpu.ignoredWriteOnce = overlay::kCursorSspp + kOutXy;
      const bool withCursor = refusal == Refusal::cursorMap || refusal == Refusal::cursorWord;
      if (withCursor) direct.activeSlots = 3;
      CHECK(r.f.requestDirect(direct, withCursor ? &cursor : nullptr) == kPianoDpuFlipIndeterminate);
      CHECK(r.dpu.flushWrites == flushes && b.lease.references == 1 && r.f.directBusy() && fetchesLeased(r));
      CHECK(r.f.slots.slot[slot].key == &b && !r.f.slots.slot[slot].quarantined && sm::lookup(r.f.tables, sm::slotIova(1)).pa == b.pages[0]);
      r.hw.afterFrame = [&] { CHECK(fetchesLeased(r)); };
      r.dpu.rightStalled = true;
      CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate && b.lease.references == 1);
      r.dpu.rightStalled = false;
      CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && scansSplash(r) && !windowLeases(r) && !b.lease.references);
      CHECK(!r.f.directBusy() && !r.f.rec.held && r.f.state == State::ready);
      r.hw.afterFrame = {};
      r.hw.failCleanBytes = 0;
      r.hw.duringDirectClean = {};
      b.lease.effective = true;
      glyph.mapFails = false;
      direct = directRequest(r, &b);
      CHECK(r.f.requestDirect(direct) == kPianoDpuFlipShown && r.f.requestDirect(shadow) == kPianoDpuFlipShown && !windowLeases(r));
      r.f.revert("model done");
      CHECK(!r.hw.liveCookies);
    }
}

// One window's lost TLB sync is that window's: it keeps its pin, out of use, and a direct frame takes another one with its own sync.
static void testDirectSyncLost()
{
  constexpr uint64_t bytes = kSplashStride * kPanelHeight;
  for (bool same : {false, true}) {   // an unrelated surface's window, or an older backing of the one offered
    Rig r;
    CHECK(r.ready());
    directCrossbar(r);
    r.f.cfg.directScanout = true;
    r.f.sharedContext = r.hw.sharedSmmu = true;
    FakeSurface x(0x8c3000000ull, bytes), y(0x8d3000000ull, bytes), z(0x8e3000000ull, bytes);
    auto qx = directRequest(r, &x), qy = directRequest(r, &y), qz = directRequest(r, same ? &x : &z), shadow = directRequest(r, nullptr);
    if (same) qz.flip.memory = x.memoryAlt = &x.memoryAlt;
    CHECK(r.f.requestDirect(qx) == kPianoDpuFlipShown);
    r.smmu.syncsLost = 1;
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && r.f.slots.slot[0].quarantined && x.refs == 1);
    if (!same) {
      r.smmu.syncsLost = 1;   // its next try is lost too
      CHECK(r.f.requestDirect(qy) == kPianoDpuFlipShown && r.f.slots.slot[0].quarantined);
    }
    r.smmu.syncsLost = 1;
    CHECK(r.f.requestDirect(qz) == kPianoDpuFlipShown && !r.smmu.syncsLost);
    CHECK(r.f.slots.slot[0].quarantined && r.f.slots.shown > 0 && windowLeases(r) == 1);
    CHECK(sm::lookup(r.f.tables, r.f.current.base).pa == (same ? x : z).pages[0] && x.md.wired >= 1);
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !r.f.slots.slot[0].quarantined && x.md.wired == 0);
    r.f.revert("model done");
    CHECK(!r.hw.liveCookies);
  }
  // The offered surface's own window goes and its sync is lost. For a new backing the new mapping is another window's; for the same
  // memory with another attribute the window is tried once more before one is taken, and is that one.
  for (bool backing : {true, false}) {
    Rig r;
    CHECK(r.ready());
    directCrossbar(r);
    r.f.cfg.directScanout = true;
    r.f.sharedContext = r.hw.sharedSmmu = true;
    FakeSurface x(0x8c3000000ull, bytes), y(0x8d3000000ull, bytes);
    auto qx = directRequest(r, &x), qy = directRequest(r, &y), shadow = directRequest(r, nullptr);
    CHECK(r.f.requestDirect(qx) == kPianoDpuFlipShown && r.f.requestDirect(qy) == kPianoDpuFlipShown);
    if (backing) qx.flip.memory = x.memoryAlt = &x.memoryAlt;
    else x.setCacheable(0, 1, true);
    r.smmu.syncsLost = 1;
    CHECK(r.f.requestDirect(qx) == kPianoDpuFlipShown && r.f.slots.slot[0].quarantined == backing);
    CHECK(r.f.slots.shown == (backing ? 2 : 0) && x.md.wired == (backing ? 2u : 1u) && !r.smmu.syncsLost);
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && x.md.wired == 0 && !windowLeases(r));
    r.f.revert("model done");
    CHECK(!r.hw.liveCookies);
  }
}

// The producer's lease over a compressed desktop: the surface it drew is the one the pipes decode, from latch to retirement.
static void testUbwcLease()
{
  Rig r;
  CHECK(r.ready());
  directCrossbar(r);
  r.f.cfg.directScanout = true;
  FakeSurface a(0x8c3000000ull, kUbwcBytes), b(0x8d5000000ull, kUbwcBytes), rows(0x8e7000000ull, kSplashStride * kPanelHeight);
  const auto compressed = [&](FakeSurface &surface) { return directTiles(r, surface); };
  const auto refused = [&](PianoDpuDirectRequest q, uint32_t reason) {
    const auto writes = r.dpu.writes.size();
    CHECK(r.f.requestDirect(q) == reason && r.dpu.writes.size() == writes && !a.refs && !a.lease.references);
  };
  // Tiles offered as rows never reach the pipes, nor does a plane that overlaps its flags or leaves the backing.
  auto q = compressed(a);
  q.plane = {};
  refused(q, kPianoDpuFlipFormat);
  q = compressed(a);
  q.plane.metaOffset = 64;
  refused(q, kPianoDpuFlipSize);
  q = compressed(a);
  --a.length;
  refused(q, kPianoDpuFlipSize);
  ++a.length;
  q = compressed(a);
  q.flip.size -= sizeof q.plane;
  refused(q, kPianoDpuFlipVersionMismatch);

  const FakeSurface *shown = nullptr;
  for (unsigned frame = 0; frame < 4; ++frame) {
    auto &next = frame % 2 ? b : a;
    q = compressed(next);
    CHECK(r.f.requestDirect(q) == kPianoDpuFlipShown && r.f.directBusy() && r.f.current.ubwc);
    CHECK(r.f.current.compressed.metaBytes == kUbwcMetaBytes && r.f.current.compressed.offset == kUbwcMetaBytes);
    CHECK(r.f.slots.slot[r.f.slots.shown].key == &next && next.refs == 1 && next.lease.references == 1);
    CHECK(r.hw.cleanOffset == 0 && r.hw.cleanBytes == kUbwcBytes);   // the flags with the tiles
    for (unsigned side = 0; side < 2; ++side) {
      const auto &p = r.f.path.pipe[side];
      CHECK(r.dpu.act(side, kSrc0Addr) == r.f.current.base && r.dpu.act(side, kSrc2Addr) == r.f.current.base1);
      CHECK(r.f.current.base - r.f.current.base1 == kUbwcMetaBytes && r.dpu.act(side, kSrcXy) == p.ubwcSrcXy());
      CHECK(r.dpu.act(side, kUnpack) == kTileUnpack && (r.dpu.act(side, kOpMode) & kOpBwcEnable));
    }
    if (shown) CHECK(shown->refs == 1 && !shown->lease.references);
    shown = &next;
  }
  CHECK(!r.dpu.blackFrames);   // MDSS top was set for these tiles before the first of them was scanned
  // Rows follow tiles and tiles rows without the splash in between.
  auto linear = directRequest(r, &rows);
  CHECK(r.f.requestDirect(linear) == kPianoDpuFlipShown && !r.f.current.ubwc && b.refs == 1 && rows.refs == 1);
  CHECK(!(r.dpu.act(0, kOpMode) & kOpBwcEnable));
  q = compressed(a);
  CHECK(r.f.requestDirect(q) == kPianoDpuFlipShown && r.f.current.ubwc && rows.refs == 1);
  // A decode error while the lease is shown keeps both holds until the shadow has latched.
  r.dpu.regs[kMdp + kPipes[1].base + kUbwcError] = 4;
  r.f.watch();
  CHECK(r.f.directUncertain && a.refs == 1 && a.lease.references == 1);
  auto next = compressed(b);
  CHECK(r.f.requestDirect(next) == kPianoDpuFlipIndeterminate && b.refs == 1);
  auto shadow = directRequest(r, nullptr);
  CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !a.refs && !a.lease.references && !r.f.directBusy());
  checkRestoredRgb(r, uint32_t(kSplash), true);

  // A decoder that does not take the tiles' geometry: the lease is refused with nothing staged, not shown black.
  Rig deaf;
  CHECK(deaf.ready());
  directCrossbar(deaf);
  deaf.f.cfg.directScanout = true;
  deaf.dpu.ignoredWrite = kMdss + 0x144;
  FakeSurface d(0x8c3000000ull, kUbwcBytes);
  auto unread = directRequest(deaf, &d);
  const auto tiles = ubwcRequest(&d, kFourccLosslessBgra);
  unread.flip.offset = tiles.flip.offset;
  unread.flip.format = tiles.flip.format;
  unread.flip.planes = tiles.flip.planes;
  unread.plane = tiles.plane;
  const auto flushes = deaf.dpu.flushWrites;
  CHECK(deaf.f.requestDirect(unread) == kPianoDpuFlipFormat && deaf.dpu.flushWrites == flushes);
  CHECK(!deaf.f.directBusy() && !d.refs && !d.lease.references && !deaf.dpu.blackFrames);

  // An error at the flip itself: nothing is released before the shadow.
  Rig bad;
  CHECK(bad.ready());
  directCrossbar(bad);
  bad.f.cfg.directScanout = true;
  bad.dpu.ubwcErrorPipe = kMdp + kPipes[1].base;
  bad.dpu.ubwcErrorBits = 4;
  FakeSurface c(0x8c3000000ull, kUbwcBytes);
  q = compressed(c);
  q.producer = bad.hw.producer;
  CHECK(bad.f.requestDirect(q) == kPianoDpuFlipIndeterminate && c.refs == 1 && c.lease.references == 1);
  shadow = directRequest(bad, nullptr);
  CHECK(bad.f.requestDirect(shadow) == kPianoDpuFlipShown && !c.refs && !c.lease.references);
}

static void testUbwcAdmission()
{
  Rig off, on;
  testLinearDirect(off);
  CHECK(on.ready());
  CHECK(bgraSessionHash() == 0xdb82d5311a2e884bull);   // linear DMA4 setup, coverage, wait through OUT_XY

  FakeSurface surface(0x8d0000000ull, kUbwcBytes);
  const auto valid = ubwcRequest(&surface);
  const auto reject = [&](Rig &r, UbwcRequest u, uint32_t reason) {
    const auto dp = r.dpu.writes.size(), smmu = r.smmu.writes.size();
    const auto maps = r.f.st.maps;
    CHECK(r.f.requestUbwc(u) == reason && !u.flip.latchUs && !u.flip.workUs);
    CHECK(r.dpu.writes.size() == dp && r.smmu.writes.size() == smmu && r.f.st.maps == maps);
  };
  auto old = valid;
  old.flip.version = kPianoDpuFlipVersion;
  reject(off, old, kPianoDpuFlipVersionMismatch);  // do not downgrade a compressed request
  auto plain = valid.flip;
  plain.size = sizeof plain;
  plain.version = kPianoDpuFlipVersion;
  const auto dp = off.dpu.writes.size();
  CHECK(off.f.request(plain) == kPianoDpuFlipPlanes);
  plain.format = kFourccLosslessBgra;
  CHECK(off.f.request(plain) == kPianoDpuFlipFormat && off.dpu.writes.size() == dp);

  constexpr uint64_t limit = sm::kSlotBytes - sm::kGuardPages * 4096ull;
  const auto invalid = [&](auto change, uint32_t result) {
    auto u = valid;
    change(u);
    reject(on, u, result);
  };
  invalid([](auto &u) { u.flip.size = sizeof(PianoDpuFlipRequest); }, kPianoDpuFlipVersionMismatch);
  invalid([](auto &u) { u.flip.memory = nullptr; }, kPianoDpuFlipMemory);
  invalid([](auto &u) { u.plane.modifier = 0; }, kPianoDpuFlipFormat);
  invalid([](auto &u) { u.plane.modifier ^= 2; }, kPianoDpuFlipFormat);
  invalid([](auto &u) { ++u.plane.seed; }, kPianoDpuFlipStale);
  invalid([](auto &u) { u.plane.dataBytes = UINT64_MAX; }, kPianoDpuFlipSize);
  invalid([](auto &u) { u.plane.metaBytes = UINT64_MAX; }, kPianoDpuFlipSize);
  invalid([](auto &u) { ++u.plane.metaBytes; }, kPianoDpuFlipSize); // extent overlaps by one
  invalid([](auto &u) { ++u.plane.dataBytes; }, kPianoDpuFlipSize); // one past descriptor
  invalid([](auto &u) { --u.plane.metaBytes; }, kPianoDpuFlipSize);
  invalid([](auto &u) { --u.plane.dataBytes; }, kPianoDpuFlipSize);
  invalid([](auto &u) { u.flip.planes = 1; }, kPianoDpuFlipPlanes);
  auto auxiliary = valid;
  auxiliary.flip.planes = 3;
  auxiliary.flip.size += 16;
  CHECK(checkSurface(auxiliary.flip, kUbwcVersion, &auxiliary.plane).bytes == kUbwcBytes);
  invalid([](auto &u) { u.flip.format = kFourcc420v; }, kPianoDpuFlipFormat);
  invalid([](auto &u) { u.flip.width = UINT64_MAX; }, kPianoDpuFlipSize);
  invalid([](auto &u) { u.flip.height = UINT64_MAX; }, kPianoDpuFlipSize);
  invalid([](auto &u) { u.flip.height = kPanelHeight - 1; }, kPianoDpuFlipSize);
  invalid([](auto &u) { u.flip.height = UINT16_MAX; }, kPianoDpuFlipSize);
  invalid([](auto &u) { u.flip.rowBytes = 12864; }, kPianoDpuFlipStride);
  invalid([](auto &u) { u.flip.rowBytes = 12544; }, kPianoDpuFlipStride);
  invalid([](auto &u) { u.flip.rowBytes = UINT64_MAX; }, kPianoDpuFlipStride);
  invalid([](auto &u) { u.plane.metaStride = 192; }, kPianoDpuFlipStride);
  invalid([](auto &u) { u.plane.metaStride = UINT64_MAX; }, kPianoDpuFlipStride);
  invalid([](auto &u) { u.plane.metaOffset = 1; }, kPianoDpuFlipAlign);
  invalid([](auto &u) { u.flip.offset += 64; }, kPianoDpuFlipAlign);
  invalid([](auto &u) { u.plane.metaOffset = 64; }, kPianoDpuFlipSize);  // overlaps the bitstream by 64 bytes
  invalid([](auto &u) { u.plane.metaOffset = u.flip.offset; }, kPianoDpuFlipSize);
  invalid([](auto &u) { u.flip.offset = UINT64_MAX - 4095; }, kPianoDpuFlipSize);
  invalid([](auto &u) { u.plane.metaOffset = UINT64_MAX - 63; }, kPianoDpuFlipSize);
  invalid([](auto &u) { u.flip.offset = limit - kUbwcDataBytes + 4096; }, kPianoDpuFlipSize);
  invalid([](auto &u) { u.plane.metaOffset = limit - kUbwcMetaBytes + 64; }, kPianoDpuFlipSize);
  auto edge = valid;
  edge.flip.offset = limit - kUbwcDataBytes;
  const auto need = checkSurface(edge.flip, kUbwcVersion, &edge.plane);
  CHECK(need.result == kPianoDpuFlipShown && need.offset == 0 && need.bytes == limit);
  auto larger = valid;
  larger.flip.width += 1;
  larger.flip.height += 1;
  larger.flip.rowBytes += 256;
  larger.plane.dataBytes += 256 * 2144;
  CHECK(checkSurface(larger.flip, kUbwcVersion, &larger.plane).result == kPianoDpuFlipShown);

  // Reject a short descriptor, a short page list, and a cached linear window with too few pages for the compressed layout.
  --surface.length;
  reject(on, valid, kPianoDpuFlipSize);
  ++surface.length;
  surface.pages.pop_back();
  reject(on, valid, kPianoDpuFlipSize);
  CHECK(!surface.refs);
  auto linear = req(&surface);
  CHECK(on.f.request(linear) == kPianoDpuFlipShown);
  reject(on, valid, kPianoDpuFlipSize);
  on.f.revert("model done");
  CHECK(!surface.refs);

  Rig delayed;
  CHECK(delayed.ready());
  FakeSurface pending(0x8e0000000ull, kUbwcBytes);
  auto retry = ubwcRequest(&pending);
  retry.producerComplete = false;
  reject(delayed, retry, kPianoDpuFlipFence);
  retry.producerComplete = true;
  CHECK(delayed.f.requestUbwc(retry) == kPianoDpuFlipShown && pending.refs == 1);
  delayed.f.revert("model done");
  CHECK(!pending.refs);

  Rig multirect(2);
  CHECK(multirect.ready());
  reject(multirect, valid, kPianoDpuFlipPlan);
}

static void testUbwcProgram()
{
  for (int variant : {0, 1}) {
    Rig r(variant);
    for (unsigned side = 0; side < 2; ++side) {
      const uint64_t pipe = kMdp + kPipes[side].base;
      r.dpu.regs[pipe + kOpMode] = 0x80000000u | (side << 13);
      r.dpu.regs[pipe + kUbwcStatic] = 0x00004500u + side;
      r.dpu.regs[pipe + kYStride0] = 0x01000000u | kSplashStride;
      r.dpu.regs[pipe + kYStride1] = 0x01ff00ffu + side;
      r.dpu.regs[pipe + kSrc2Addr] = 0x12345678u + side;
      r.dpu.regs[pipe + kFetchConfig] = 0x87u;   // as the pads' boot survey read it (HBB 13)
      r.dpu.regs[pipe + kUbwcError] = 0x10u << side;   // a stale status from before the session
      r.dpu.latchPipe(side);
    }
    survey(r.s, [&](uint64_t pa) { return r.dpu.rd(pa); });
    CHECK(r.ready());
    // The split variants also cover either physical plane order, an aligned gap, a nonzero base offset,
    // and both accepted format tags.
    FakeSurface a(0x8d0000000ull, kUbwcBytes + 8192);
    a.cacheMode = 0; // require a physical clean even with a retired producer
    auto u = ubwcRequest(&a, variant ? kFourccLosslessBgra : kFourccBgra);
    u.flip.offset = variant ? 4096 : kUbwcMetaBytes + 4096;
    u.plane.metaOffset = variant ? 4096 + kUbwcDataBytes + 64 : 64;
    FakeSurface rgb(0x8e0000000ull, kSplashStride * kPanelHeight);
    auto linear = req(&rgb);
    CHECK(r.f.request(linear) == kPianoDpuFlipShown);
    const uint32_t linearBase = r.f.current.base;
    r.dpu.writes.clear();
    const auto flushes = r.dpu.flushWrites;
    CHECK(r.f.requestUbwc(u) == kPianoDpuFlipShown && r.f.current.ubwc && r.f.watching());
    CHECK(r.dpu.flushWrites == flushes + 1 && r.f.st.maps == 2 && a.refs == 1);
    const uint32_t base = sm::slotIova(unsigned(r.f.slots.shown));
    const uint32_t data = base + uint32_t(u.flip.offset), meta = base + uint32_t(u.plane.metaOffset);
    CHECK(r.hw.cleanOffset == (variant ? 4096u : 64u));
    CHECK(r.hw.cleanOffset + r.hw.cleanBytes == (variant ? u.plane.metaOffset + kUbwcMetaBytes : u.flip.offset + kUbwcDataBytes));
    for (unsigned side = 0; side < 2; ++side) {
      const auto &p = r.f.path.pipe[side];
      const uint64_t pipe = kMdp + kPipes[side].base;
      const std::pair<uint32_t, uint32_t> expected[] = {
        {0x14, data}, {0x1c, meta}, {0x24, 12800}, {0x28, 256},
        {0x30, 0x800236ffu}, {0x34, 0x03010002u}, {0x38, p.opMode | 1u}, {0x44, 0xc0000000u},
      };
      for (const auto &[reg, value] : expected) {
        CHECK(r.dpu.act(side, reg) == value);
        CHECK(std::count(r.dpu.writes.begin(), r.dpu.writes.end(), std::make_pair(pipe + reg, value)) == 1);
      }
      // Linux's UBWC 5.0 HBB16 words: FETCH_CONFIG 0x87 | 3 << 18, and the stale decode status cleared before the flush.
      CHECK(p.fetchConfig == 0x87u && r.dpu.rd(pipe + kFetchConfig) == 0x000c0087u);
      CHECK(std::count(r.dpu.writes.begin(), r.dpu.writes.end(), std::make_pair(pipe + kFetchConfig, 0x000c0087u)) == 1);
      CHECK(std::count(r.dpu.writes.begin(), r.dpu.writes.end(), std::make_pair(pipe + kUbwcError, 0x80000000u)) == 1);
      CHECK(r.dpu.rd(pipe + kUbwcError) == 0);
      const auto flushAt = std::find_if(r.dpu.writes.begin(), r.dpu.writes.end(),
                                        [](const auto &w) { return w.first == DpuModel::kFlush && w.second; });
      CHECK(std::find(r.dpu.writes.begin(), flushAt, std::make_pair(pipe + kUbwcError, 0x80000000u)) != flushAt);
      CHECK(r.dpu.act(side, kSrcXy) == side * 1600);
      const auto count = std::count_if(r.dpu.writes.begin(), r.dpu.writes.end(), [&](const auto &w) {
        return w.first >= pipe && w.first < pipe + 0x200;
      });
      CHECK(count == 10 + (variant && side));
    }
    CHECK((r.dpu.fetchIova == std::vector<uint32_t>{data, data + 2135 * 12800 + 6399,
           meta, meta + 533 * 256 + 99, data + 6400, data + 2135 * 12800 + 12799,
           meta + 100, meta + 533 * 256 + 199}));
    CHECK(r.dpu.lastFetch.size() == 8 && !r.dpu.blackFrames);

    CHECK(r.f.requestUbwc(u) == kPianoDpuFlipShown && r.dpu.flushWrites == flushes + 1);
    if (variant) u.plane.metaOffset += 64;
    else u.flip.offset += 4096;
    CHECK(r.f.requestUbwc(u) == kPianoDpuFlipFormat && r.dpu.flushWrites == flushes + 1);
    CHECK(r.f.request(linear) == kPianoDpuFlipShown && r.dpu.flushWrites == flushes + 2);
    checkRestoredRgb(r, linearBase, false);
    // The same backing can be reused with fresh plane positions after retirement.
    CHECK(r.f.requestUbwc(u) == kPianoDpuFlipShown && r.dpu.flushWrites == flushes + 3);
    CHECK(r.dpu.act(1, kSrc0Addr) == base + u.flip.offset && r.dpu.act(1, kSrc2Addr) == base + u.plane.metaOffset);
    auto shadow = req(nullptr);
    CHECK(r.f.request(shadow) == kPianoDpuFlipShown);
    checkRestoredRgb(r, uint32_t(kSplash), true);
    r.f.revert("model done");
    CHECK(!a.refs);
  }
}

// pad1, 2026-12-27: 280 of 360 filmed frames black, no decode error. The pipes said "compressed", MDSS top did not say how.
static void testUbwcDecoder()
{
  const auto mdss = [](const Rig &r) {
    std::vector<std::pair<uint32_t, uint32_t>> w;
    for (const auto &[pa, v] : r.dpu.writes)
      if (ubwc::isMdssWord(pa)) w.push_back({uint32_t(pa - kMdss), v});
    return w;
  };
  const std::vector<std::pair<uint32_t, uint32_t>> all(std::begin(kGpuTiles), std::end(kGpuTiles));
  for (uint32_t boot : {0u, 0x100eu, 0x103eu}) {   // unset; right but for the bank bit (13); STATIC right, the version not
    Rig r;
    r.dpu.regs[kMdss + 0x144] = boot;
    CHECK(r.ready());
    FakeSurface rgb(0x8e0000000ull, kSplashStride * kPanelHeight), a(0x8d0000000ull, kUbwcBytes), b(0x8f0000000ull, kUbwcBytes);
    auto linear = req(&rgb);
    auto first = ubwcRequest(&a), second = ubwcRequest(&b);
    CHECK(r.f.request(linear) == kPianoDpuFlipShown && mdss(r).empty());   // rows do not need it
    CHECK(r.f.requestUbwc(first) == kPianoDpuFlipShown && mdss(r) == all);
    r.dpu.frame();
    CHECK(!r.dpu.blackFrames && !r.dpu.refusedStores);
    CHECK(r.hw.said("MDSS UBWC decoder: static"));
    // In place before the flush that shows the tiles, and never stored again while they hold.
    const auto at = [&](uint64_t pa) {
      return std::find_if(r.dpu.writes.begin(), r.dpu.writes.end(), [&](const auto &w) { return w.first == pa; });
    };
    CHECK(at(kMdss + 0x154) < at(kMdp + kPipes[0].base + kUbwcStatic));
    r.dpu.writes.clear();
    CHECK(r.f.requestUbwc(second) == kPianoDpuFlipShown && r.f.request(linear) == kPianoDpuFlipShown &&
          r.f.requestUbwc(first) == kPianoDpuFlipShown && mdss(r).empty());
    // MDSS lost its power under rows: set again with the next compressed frame.
    CHECK(r.f.request(linear) == kPianoDpuFlipShown);
    for (const auto &[offset, value] : kGpuTiles) r.dpu.regs[kMdss + offset] = 0;
    CHECK(r.f.requestUbwc(second) == kPianoDpuFlipShown && mdss(r) == all);
    r.dpu.frame();
    CHECK(!r.dpu.blackFrames);
    r.f.revert("model done");
  }
  for (const auto &[offset, value] : kGpuTiles) {   // a word that is not taken: the frame is refused, rows still flip
    Rig r;
    CHECK(r.ready());
    r.dpu.ignoredWrite = kMdss + offset;
    FakeSurface rgb(0x8e0000000ull, kSplashStride * kPanelHeight), a(0x8d0000000ull, kUbwcBytes);
    auto u = ubwcRequest(&a);
    const auto flushes = r.dpu.flushWrites;
    CHECK(r.f.requestUbwc(u) == kPianoDpuFlipFormat && r.f.slots.pending < 0 && !r.f.ubwcStaged && r.dpu.flushWrites == flushes);
    CHECK(r.hw.said("compressed frames refused"));
    auto linear = req(&rgb);
    CHECK(r.f.request(linear) == kPianoDpuFlipShown && !r.dpu.blackFrames);
    r.f.revert("model done");
    CHECK(!a.refs);
  }
  // MDSS top is otherwise not the flips' to write.
  CHECK(ubwc::storable(kMdp) && ubwc::storable(kMdp + kMdpBytes - 4) && !ubwc::storable(kMdp + kMdpBytes));
  for (uint32_t offset = 0; offset < 0x1000; ++offset)
    CHECK(ubwc::storable(kMdss + offset) == (offset == 0x144 || offset == 0x150 || offset == 0x154));
}

static void testUbwcRecovery()
{
  enum class Failure { decodeAtFlip, decodeOnWatch, smmu, missedFirstLatch, missedRestore, stickyDecode };
  for (auto fail : {Failure::decodeAtFlip, Failure::decodeOnWatch, Failure::smmu, Failure::missedFirstLatch,
                    Failure::missedRestore, Failure::stickyDecode}) {
    Rig r;
    CHECK(r.ready());
    const uint64_t vig1 = kMdp + kPipes[1].base;
    FakeSurface surface(0x8d0000000ull, kUbwcBytes);
    auto u = ubwcRequest(&surface);
    if (fail == Failure::decodeAtFlip) {
      r.dpu.ubwcErrorPipe = vig1;
      r.dpu.ubwcErrorBits = 4;
      FakeSurface first(0x8e0000000ull, kUbwcBytes);
      auto before = ubwcRequest(&first);
      r.dpu.ubwcErrorBits = 0;
      CHECK(r.f.requestUbwc(before) == kPianoDpuFlipShown);
      r.dpu.ubwcErrorBits = 4;
      r.hw.beforeFrame = [&] { if (r.f.st.withdrawn) r.dpu.ubwcErrorBits = 0; };   // the new frame's tiles alone
      CHECK(r.f.requestUbwc(u) == kPianoDpuFlipFault && r.hw.said("VIG1: UBWC decode error status 00000004"));
      r.hw.beforeFrame = {};
      CHECK(r.f.state == State::ready && r.f.slots.shown == 0 && first.refs == 1 && !surface.refs && r.f.st.decodeErrors == 1);
      CHECK(r.f.requestUbwc(u) == kPianoDpuFlipShown && r.f.rec.streak == 0);
      r.f.revert("model done");
    } else if (fail == Failure::smmu) {
      r.smmu.faultAfter = 1;
      CHECK(r.f.requestUbwc(u) == kPianoDpuFlipFault && r.hw.said("SMMU fault at a flip"));
      CHECK(r.f.state == State::ready && !surface.refs);
      r.f.revert("model done");
    } else if (fail == Failure::decodeOnWatch) {
      CHECK(r.f.requestUbwc(u) == kPianoDpuFlipShown && r.f.watching());
      r.dpu.regs[vig1 + kUbwcError] = 8;
      r.f.watch();
      CHECK(r.f.state == State::ready && r.f.watchUnderruns == 1 && surface.refs == 1 && r.f.st.decodeErrors == 1);
      r.f.watch();
      CHECK(r.f.watchUnderruns == 0 && r.f.st.decodeErrors == 1);   // taken once
      for (unsigned i = 0; i < 2; ++i) {
        r.dpu.regs[vig1 + kUbwcError] = 8;
        r.f.watch();
      }
      CHECK(r.f.state == State::ready && r.f.suspended() && !surface.refs);
      r.f.revert("model done");
    } else {
      const bool initial = fail == Failure::missedFirstLatch;
      if (!initial) CHECK(r.f.requestUbwc(u) == kPianoDpuFlipShown);
      if (fail == Failure::stickyDecode) r.dpu.ignoredWrite = vig1 + kOpMode;
      else r.dpu.latchNever = true;
      FakeSurface rgb(0x8e0000000ull, kSplashStride * kPanelHeight);
      auto linear = req(&rgb);
      CHECK((initial ? r.f.requestUbwc(u) : r.f.request(linear)) == kPianoDpuFlipLatch);
      CHECK(r.f.smmuOn && surface.refs == 1 && r.f.ubwcStaged);
      if (fail == Failure::stickyDecode) {
        // latched with the decoder still on: the memory safety's (quarantined, off for the boot)
        CHECK(r.f.quarantined() && r.f.state == State::failed);
        CHECK(r.dpu.rd(vig1 + kOpMode) & 1u && !(r.dpu.rd(vig1 + kSrcFormat) >> 30));
      } else {
        // a latch that did not come: the frame is dropped and the registers go back to the frame shown (the boot framebuffer's
        // linear words at the first flip, the compressed program again over a compressed frame); the window stays held and
        // nothing is let go until a latch confirms
        CHECK(!r.f.quarantined() && r.f.state == State::ready && r.f.rec.held == (initial ? 1u : 2u) && r.f.st.dropped == 1);
        CHECK(bool(r.dpu.rd(vig1 + kOpMode) & 1u) == !initial && (r.dpu.rd(vig1 + kSrcFormat) >> 30) == (initial ? 0u : 2u));
      }
      r.dpu.latchNever = false;
      r.dpu.ignoredWrite = 0;
      r.f.revert("model confirms a later latch");
    }
    CHECK(r.f.state == State::failed && !r.f.smmuOn && !surface.refs && !r.f.watching());
    checkRestoredRgb(r, uint32_t(kSplash), true);
  }

  for (bool timeout : {false, true}) {
    Rig r;
    r.f.cfg.directScanout = true;
    CHECK(r.ready());
    directCrossbar(r);
    FakeSurface data(0x8d0000000ull, kUbwcBytes), rgb(0x8c3000000ull, kSplashStride * kPanelHeight);
    auto u = ubwcRequest(&data);
    auto direct = directRequest(r, &rgb), shadow = directRequest(r, nullptr);
    CHECK(r.f.requestUbwc(u) == kPianoDpuFlipShown);
    r.dpu.latchNever = timeout;
    CHECK(r.f.requestDirect(direct) == (timeout ? kPianoDpuFlipIndeterminate : kPianoDpuFlipShown));
    if (!timeout) checkRestoredRgb(r, r.f.current.base, false);
    else CHECK(data.refs == 1 && rgb.refs == 1);
    r.dpu.latchNever = false;
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
    checkRestoredRgb(r, uint32_t(kSplash), true);
    CHECK(timeout ? (!data.refs && !rgb.refs) : (data.refs == 1 && !rgb.refs));
  }
  {   // the flip back to the boot framebuffer does not latch, then a linear frame's flush does not either: the settle writes the
      // boot framebuffer's program (what the caller holds as shown, never the compressed frame's). It latches with the decoder
      // still on: the settle is not sound, the memory safety's (quarantined, off for the boot), not a drop that leaves flips on
    Rig r;
    CHECK(r.ready());
    const uint64_t vig1 = kMdp + kPipes[1].base;
    FakeSurface surface(0x8d0000000ull, kUbwcBytes), linear(0x8e0000000ull, 2136ull * 12800);
    auto u = ubwcRequest(&surface);
    PianoDpuFlipRequest q;
    CHECK(r.f.requestUbwc(u) == kPianoDpuFlipShown && r.f.ubwcStaged);
    r.dpu.ignoredWrite = vig1 + kOpMode;   // the decoder's enable word is not taken from here on
    r.dpu.latchNever = true;
    q = req(nullptr);
    CHECK(r.f.request(q) == kPianoDpuFlipLatch && r.f.ubwcStaged && r.f.rec.streak == 1);
    r.dpu.latchNever = false;
    stallUntil(r, r.dpu.flushWrites + 2);   // the frame's flush is not taken, the settle's is
    q = req(&linear);
    CHECK(r.f.request(q) == kPianoDpuFlipOff && r.f.state == State::failed && r.f.quarantined() && r.f.smmuOn);
    CHECK(r.f.st.dropped == 1 && r.f.st.unsettled == 1 && r.f.rec.held == 0);
    CHECK(r.hw.said("recovery: dropped: a flip did not latch") && r.hw.said("did not read back") && r.hw.said("B1b off for the boot"));
    // quarantined: the revert's own flush found the decoder on too, so translation and windows stay until a latch confirms
    CHECK(!r.hw.said("NOT settled") && surface.refs == 1 && linear.refs == 1);
    r.hw.beforeFrame = {};
    r.dpu.ignoredWrite = 0;
    r.f.revert("model confirms a later latch");
    CHECK(!surface.refs && !linear.refs && !r.hw.liveCookies && !r.f.smmuOn);
    checkRestoredRgb(r, uint32_t(kSplash), true);
  }
}

// What a proven route does not vouch for: the two links' line counters (no store moves them apart), a flush the hardware never took, and
// the second plane of a compressed base.
static void testCursorRouteHealth()
{
  using R = PianoDpuCursorResult;
  using C = PianoDpuRouteCheck;
  FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536);
  int32_t x = 100;
  for (const bool position : {false, true}) {   // the links leave step under a pointer that only moves
    Rig r;
    CHECK(readyCursor(r));
    auto c = cursorReq(&glyph, ++x);
    CHECK(r.f.requestCursor(c) == R::shown);
    r.hw.advance(9000);
    r.dpu.lineGap = 100;
    const uint32_t shownAt = r.dpu.regs[overlay::kCursorSspp + kOutXy];
    c = cursorReq(&glyph, ++x);
    CHECK(r.f.requestCursor(c, position) == R::route && c.routeReason == pianoDpuRouteReason(C::bond));
    CHECK(r.dpu.regs[overlay::kCursorSspp + kOutXy] == shownAt);   // the position was not written
    // Back in step. The removal a full request's refusal asks for waits for a frame of both links, so it is finished now, by the next one.
    r.dpu.lineGap = 0;
    r.hw.advance(9000);
    c = cursorReq(&glyph, ++x);
    CHECK(r.f.requestCursor(c, position) == (position ? R::shown : R::readback));
    c = cursorReq(&glyph, ++x);
    CHECK(r.f.requestCursor(c, position) == R::shown);
    r.f.revert("model done");
  }
  {   // a position-only move misses its own latch: refused, and the route is not proven any more
    Rig r;
    CHECK(readyCursor(r));
    auto c = cursorReq(&glyph, 200);
    CHECK(r.f.requestCursor(c) == R::shown);
    r.hw.advance(9000);
    r.dpu.latchNever = true;
    c = cursorReq(&glyph, 201);
    CHECK(r.f.requestCursor(c, true) == R::latch);
    r.dpu.latchNever = false;
    r.hw.advance(9000);
    CHECK(r.f.clearCursor() && !r.dpu.pendingFlush);
    // so a crossbar that is not the plan's is seen by the next request
    const uint64_t fetch1 = kMdp + kCtlBase + kCtlStride + kCtlFetchActive;
    r.dpu.regs[fetch1] = overlay::kCursorFetch;
    c = cursorReq(&glyph, 203);
    CHECK(r.f.requestCursor(c, true) == R::route && c.routeReason == pianoDpuRouteReason(C::ctlFetch, 1));
    r.dpu.regs[fetch1] = 0;
    c = cursorReq(&glyph, 204);
    CHECK(r.f.requestCursor(c) == R::shown);
    r.f.revert("model done");
  }
  for (const uint32_t reg : {kSrc2Addr, kYStride1}) {   // the metadata plane a compressed flip wrote is not what the pipe holds
    Rig r;
    CHECK(readyCursor(r));
    FakeSurface a(0x8d0000000ull, kUbwcBytes), b(0x8e0000000ull, kUbwcBytes);
    auto c = cursorReq(&glyph, ++x);
    for (FakeSurface *surface : {&a, &b, &a}) {
      auto u = ubwcRequest(surface);
      CHECK(r.f.requestUbwc(u) == kPianoDpuFlipShown);
      c = cursorReq(&glyph, ++x);
      CHECK(r.f.requestCursor(c) == R::shown);
      r.hw.advance(9000);
    }
    auto u = ubwcRequest(&b);
    CHECK(r.f.requestUbwc(u) == kPianoDpuFlipShown);
    const uint64_t word = kMdp + kPipes[1].base + reg;
    r.dpu.regs[word] ^= 0x40u;
    const auto reason = pianoDpuRouteReason(reg == kSrc2Addr ? C::pipeAddr : C::pipeStride, 1);
    for (unsigned i = 0; i < 2; ++i) {   // by the short check, then by the whole one
      c = cursorReq(&glyph, ++x);
      CHECK(r.f.requestCursor(c) == R::route && c.routeReason == reason);
    }
    r.dpu.regs[word] ^= 0x40u;
    c = cursorReq(&glyph, ++x);
    CHECK(r.f.requestCursor(c) == R::shown);
    r.f.revert("model done");
    CHECK(!a.refs && !b.refs && !r.hw.liveCookies);
  }
  CHECK(!glyph.refs);
  std::puts("PianoDpu DMA4: a proven route still refuses links out of step, a stuck flush and a lost metadata plane");
}

// The DMA4 cursor over a compressed base (the route check expects the decoder program, not the linear words) and the decode
// status: a stale status before the session and a clear request that reads back are not this frame's decode error.
static void testUbwcCursorAndStatus()
{
  using R = PianoDpuCursorResult;
  {
    Rig r;
    CHECK(readyCursor(r));
    FakeSurface frame(0x8d0000000ull, kUbwcBytes), icon(kXnuDramBase + 0x6000000, 65536);
    auto u = ubwcRequest(&frame);
    auto c = cursorReq(&icon);
    c.flipFrame = true;
    u.producerComplete = false;
    CHECK(r.f.requestUbwc(u, &c) == kPianoDpuFlipFence && !frame.refs && !icon.refs);
    u.producerComplete = true;
    const auto writes = r.dpu.flushWrites;
    CHECK(r.f.requestUbwc(u, &c) == kPianoDpuFlipShown && c.result == R::shown && r.f.current.ubwc);
    CHECK(r.dpu.flushWrites == writes + 1 && r.f.cursorVisible());
    r.f.revert("combined done");
    CHECK(!frame.refs && !icon.refs);
  }
  {
    Rig r;
    CHECK(readyCursor(r));
    FakeSurface surface(0x8d0000000ull, kUbwcBytes), glyph(kXnuDramBase + 0x6000000, 65536);
    auto u = ubwcRequest(&surface);
    CHECK(r.f.requestUbwc(u) == kPianoDpuFlipShown && r.f.current.ubwc);
    overlay::RouteRefusal why;
    CHECK(r.f.cursorRoute(&why));
    auto c = cursorReq(&glyph);
    CHECK(r.f.requestCursor(c) == R::shown && !c.routeReason);
    checkCursorStage(r, true);
    CHECK((r.dpu.act(0, kOpMode) & 1u) && (r.dpu.act(1, kOpMode) & 1u) && (r.dpu.act(1, kSrcFormat) >> 30) == 2);
    CHECK(r.f.cursorRoute(&why));
    // A base that lost either half of the decoder program is still refused.
    const uint64_t vig0 = kMdp + kPipes[0].base;
    const uint32_t op = r.dpu.regs[vig0 + kOpMode], format = r.dpu.regs[vig0 + kSrcFormat];
    r.dpu.regs[vig0 + kOpMode] = op & ~1u;
    CHECK(!r.f.cursorRoute(&why) && why.check == PianoDpuRouteCheck::pipeOpMode && why.expected == op);
    r.dpu.regs[vig0 + kOpMode] = op;
    r.dpu.regs[vig0 + kSrcFormat] = format & ~kFormatFrameMask;
    CHECK(!r.f.cursorRoute(&why) && why.check == PianoDpuRouteCheck::pipeFormat && why.expected == format);
    r.dpu.regs[vig0 + kSrcFormat] = format;
    // Back to the linear surface under the visible cursor: the linear words are the route's again.
    FakeSurface rgb(0x8e0000000ull, kSplashStride * kPanelHeight);
    auto linear = req(&rgb);
    CHECK(r.f.request(linear) == kPianoDpuFlipShown && !r.f.current.ubwc && !(r.dpu.act(0, kOpMode) & 1u));
    CHECK(r.f.cursorRoute(&why));
    c = cursorReq(&glyph, 1590, 200);
    CHECK(r.f.requestCursor(c) == R::shown);
    CHECK(r.f.clearCursor());
    r.f.revert("model done");
    checkRestoredRgb(r, uint32_t(kSplash), true);
    CHECK(!surface.refs && !glyph.refs);
  }
  {
    Rig r;
    CHECK(r.ready());
    const uint64_t vig0 = kMdp + kPipes[0].base, vig1 = kMdp + kPipes[1].base;
    r.dpu.regs[vig0 + kUbwcError] = 2;   // left by the boot loader
    r.dpu.ubwcClearReadsBack = true;
    FakeSurface surface(0x8d0000000ull, kUbwcBytes);
    auto u = ubwcRequest(&surface);
    CHECK(r.f.requestUbwc(u) == kPianoDpuFlipShown && r.f.current.ubwc);
    CHECK(r.dpu.rd(vig0 + kUbwcError) == 0x80000000u && !r.hw.said("UBWC decode error"));
    r.f.watch();
    CHECK(r.f.state == State::ready && r.f.watching());
    r.dpu.regs[vig1 + kUbwcError] = 0x80000001u;
    r.f.watch();
    CHECK(r.hw.said("VIG1: UBWC decode error status 80000001") && r.f.state == State::ready && surface.refs == 1);
    r.f.watch();
    CHECK(r.f.watchUnderruns == 0 && r.f.st.decodeErrors == 1);   // the clear request reads back; it is no new error
    r.f.revert("model done");
    CHECK(!surface.refs);
    checkRestoredRgb(r, uint32_t(kSplash), true);
  }
}

static void testUbwcAfterScaling()
{
  const auto enterScaled = [](Rig &r) {
    r.f.cfg.scaler = true;
    auto scale = req(nullptr, overlay::scaledStride({2700, 1800}));
    scale.version = kPianoDpuScaleVersion;
    scale.width = 2700;
    scale.height = 1800;
    CHECK(r.f.requestScale(scale, false) == kPianoDpuFlipShown && r.f.current.scale.scaled());
  };
  for (bool scaledFirst : {false, true}) {
    Rig r;
    CHECK(readyCursor(r));
    if (scaledFirst) enterScaled(r);
    FakeSurface surface(0x8d0000000ull, kUbwcBytes);
    auto u = ubwcRequest(&surface);
    CHECK(r.f.requestUbwc(u) == kPianoDpuFlipShown && r.f.current.ubwc && !r.f.scalerStaged);
    CHECK(r.dpu.act(0, kSrcSize) == r.f.path.pipe[0].srcSize && r.dpu.act(1, kSrcXy) == 1600);
    CHECK(r.dpu.act(1, kOpMode) == (r.f.path.pipe[1].opMode | 1u));
    enterScaled(r);
    CHECK(!r.f.current.ubwc && !(r.dpu.act(1, kOpMode) & 1u));
    r.f.revert("model done");
    checkRestoredRgb(r, uint32_t(kSplash), true);
    CHECK(!surface.refs);
  }
}

struct VoteRecord {
  uint32_t hz, kbps;
  bool staged;
  uint32_t format0, csc0;
};
static std::vector<VoteRecord> gVotes;
static Rig *gVoteRig;
static bool gVoteOk = true;
static bool videoVoteHook(uint32_t hz, uint32_t kbps)
{
  const uint64_t vig0 = kMdp + kPipes[0].base;
  gVotes.push_back({hz, kbps, gVoteRig->f.videoStaged, gVoteRig->dpu.regs[vig0 + kSrcFormat], gVoteRig->dpu.regs[vig0 + scaler::kCscOpMode]});
  return gVoteOk;
}
static PianoDpuVideoRequest videoReq(FakeSurface *surface, uint32_t w = 1920, uint32_t h = 1080)
{
  PianoDpuVideoRequest v{};
  v.flip = req(surface);
  v.flip.size = sizeof v;
  v.flip.version = kPianoDpuVideoVersion;
  v.flip.width = w;
  v.flip.height = h;
  v.flip.format = kFourcc420v;
  v.flip.planes = 2;
  v.flip.rowBytes = v.rowBytes1 = (w + 63) & ~63u;
  v.offset1 = (v.flip.rowBytes * h + 63) & ~63ull;
  return v;
}

static void testUbwcAfterVideo()
{
  Rig r;
  CHECK(readyCursor(r));
  FakeSurface video(0x8c3000000ull, 1920ull * 1080 * 3 / 2), surface(0x8d0000000ull, kUbwcBytes);
  auto v = videoReq(&video);
  CHECK(r.f.requestVideo(v) == kPianoDpuFlipShown && r.f.videoStaged);
  auto u = ubwcRequest(&surface);
  CHECK(r.f.requestUbwc(u) == kPianoDpuFlipShown && r.f.current.ubwc && !r.f.videoStaged && !r.f.videoVotedKBps);
  CHECK(r.dpu.act(0, kSrcSize) == r.f.path.pipe[0].srcSize && r.dpu.act(1, kSrcXy) == 1600);
  CHECK(r.dpu.act(0, kSrc1Addr) == 0 && r.dpu.rd(kMdp + kPipes[0].base + scaler::kCscOpMode) == 0);
  r.f.revert("model done");
  CHECK(!surface.refs && !video.refs);
}
static unsigned flushesSince(Rig &r, size_t from)
{
  unsigned n = 0;
  for (size_t i = from; i < r.dpu.writes.size(); ++i)
    n += r.dpu.writes[i].first == DpuModel::kFlush && r.dpu.writes[i].second;
  return n;
}
// The pipes carry the BGRA program again: the surveyed format and unpack, the colour conversion off, the inherited QSEED words.
static void checkBgraProgram(Rig &r, const char *where)
{
  for (unsigned side = 0; side < 2; ++side) {
    const uint64_t b = kMdp + kPipes[side].base;
    const auto &p = r.f.path.pipe[side];
    const uint32_t format = p.format[0] & ~(r.f.current.surface && r.f.path.alpha ? kFormatAlphaEnable : 0u);
    if (r.dpu.regs[b + kSrcFormat] != format || r.dpu.regs[b + kUnpack] != p.unpack || r.dpu.regs[b + scaler::kCscOpMode] != 0 ||
        !(scaler::read(r.hw, side) == r.f.inheritedScaler[side])) {
      std::printf("FAIL %s: pipe %u not back on the BGRA program\n", where, side);
      ++failures;
    }
    // The video's plane-1 address and pitch are gone with it (Linux's packed-RGB program): SRC1 0, the pitch word's upper half the inherited one.
    if (!p.multirect && (r.dpu.regs[b + kSrc1Addr] != 0 || (r.dpu.regs[b + kYStride0] & 0xffff0000u) != (p.ystride0 & 0xffff0000u))) {
      std::printf("FAIL %s: pipe %u keeps the video's plane-1 SRC1/YSTRIDE0 words\n", where, side);
      ++failures;
    }
  }
  CHECK(!r.f.videoStaged && !r.f.videoOn() && !r.f.current.video.scaled());
}

static void testVideoFlip()
{
  using R = PianoDpuCursorResult;
  using C = PianoDpuRouteCheck;
  const uint64_t vig0 = kMdp + kPipes[0].base, vig1 = kMdp + kPipes[1].base;
  FakeSurface a(kXnuDramBase + 0x2000000, 0x400000), b(kXnuDramBase + 0x3000000, 0x400000), big(kXnuDramBase + 0x4000000, 0xb00000);
  FakeSurface glyph(kXnuDramBase + 0x6000000, 65536);

  // A legacy header cannot be interpreted as a two-plane handoff.
  {
    Rig r;
    CHECK(readyCursor(r));
    const auto before = r.dpu.writes.size();
    auto old = videoReq(&a);
    old.flip.version = kPianoDpuFlipVersion;
    CHECK(r.f.requestVideo(old) == kPianoDpuFlipVersionMismatch && r.dpu.writes.size() == before);
  }

  Rig r;
  CHECK(readyCursor(r));
  gVoteRig = &r;
  gVotes.clear();
  gVoteOk = true;
  r.f.cfg.videoVote = videoVoteHook;
  // A frame that is no video leaves everything alone: no vote, no register write, the pipes still BGRA.
  {
    const size_t before = r.dpu.writes.size();
    auto bad = videoReq(&a);
    bad.flip.format = 0x34323066;   // '420f': no CSC table
    CHECK(r.f.requestVideo(bad) == kPianoDpuFlipFormat && r.dpu.writes.size() == before && gVotes.empty());
    bad = videoReq(&a, 1918, 1080);   // width not a multiple of 4
    CHECK(r.f.requestVideo(bad) == kPianoDpuFlipSize && r.dpu.writes.size() == before && gVotes.empty());
    bad = videoReq(&a);
    bad.flip.planes = 1;
    CHECK(r.f.requestVideo(bad) == kPianoDpuFlipPlanes);
    bad = videoReq(&a);
    bad.rowBytes1 = 1950;
    CHECK(r.f.requestVideo(bad) == kPianoDpuFlipStride);
    bad = videoReq(&a);
    bad.offset1 += 32;
    CHECK(r.f.requestVideo(bad) == kPianoDpuFlipAlign);
    bad = videoReq(&a);
    bad.offset1 = bad.flip.rowBytes * 1000;   // plane 1 inside plane 0
    CHECK(r.f.requestVideo(bad) == kPianoDpuFlipSize && gVotes.empty() && !r.f.videoStaged && r.dpu.writes.size() == before);
    // an unacknowledged vote stops the first frame before the flip
    gVoteOk = false;
    auto v = videoReq(&a);
    CHECK(r.f.requestVideo(v) == kPianoDpuFlipPlan && gVotes.size() == 1 && !r.f.videoStaged && flushesSince(r, before) <= 1);
    gVoteOk = true;
    gVotes.clear();
  }

  // The first frame: the vote goes up before the flip (the pipes still BGRA then), the program is read back, the cursor takes the route.
  auto v = videoReq(&a);
  const size_t first = r.dpu.writes.size();
  CHECK(r.f.requestVideo(v) == kPianoDpuFlipShown);
  CHECK(r.f.videoStaged && r.f.videoOn() && r.f.current.video == overlay::BaseSize({1920, 1080}) && r.f.watching());
  CHECK(gVotes.size() == 1 && gVotes[0].hz == 120 && gVotes[0].kbps == modes::videoFetchKBps(1920, 1080, 120) && !gVotes[0].staged &&
        gVotes[0].format0 == r.f.path.pipe[0].format[0] && gVotes[0].csc0 == 0);
  CHECK(r.f.videoVotedKBps == gVotes[0].kbps && gVotes[0].kbps == 447897);
  CHECK(flushesSince(r, first) == 1);   // one flip (the cursor was never shown)
  const uint32_t iova = sm::slotIova(unsigned(r.f.slots.shown)) + 0;
  for (unsigned side = 0; side < 2; ++side) {
    const uint64_t pipe = side ? vig1 : vig0;
    CHECK(r.dpu.regs[pipe + kSrcFormat] == scaler::kNv12Format && r.dpu.regs[pipe + kUnpack] == scaler::kNv12Unpack);
    CHECK(r.dpu.regs[pipe + scaler::kCscOpMode] == 3 && r.dpu.regs[pipe + kSrc0Addr] == iova);
    CHECK(r.dpu.regs[pipe + kSrc1Addr] == iova + uint32_t(v.offset1) && r.dpu.regs[pipe + kYStride0] == (1920u | 1920u << 16));
    CHECK(scaler::read(r.hw, side) == r.f.videoProgram(side).scaler);
    CHECK(r.dpu.regs[pipe + scaler::kStepX] == scaler::phaseStep(side ? 960 : 960, 1600));
  }
  CHECK(r.f.videoReadback() && r.f.cursorRoute());
  // readback matches the staged program, not the BGRA one: a pipe back on BGRA words is seen by name
  {
    const uint32_t saved = r.dpu.regs[vig1 + kSrcFormat];
    r.dpu.regs[vig1 + kSrcFormat] = r.f.path.pipe[1].format[0];
    CHECK(!r.f.videoReadback());
    overlay::RouteRefusal why;
    CHECK(!r.f.cursorRoute(&why) && why.check == C::pipeFormat);
    r.dpu.regs[vig1 + kSrcFormat] = saved;
    CHECK(r.f.videoReadback() && r.f.cursorRoute());
  }

  // The cursor over the video: shown, moved, cleared; the route follows the staged program, plane moves rise, no refusal.
  auto show = cursorReq(&glyph);
  CHECK(r.f.requestCursor(show) == R::shown && r.f.cursorRoute());
  auto move = cursorReq(&glyph, 1590, 200);
  CHECK(r.f.requestCursor(move) == R::shown && move.moved && r.f.cursorRoute());
  for (const auto &count : r.f.routeRefused) CHECK(!count.count);

  // The next frame of the same size: only the addresses change, no flush mask of the whole plan, no vote.
  const size_t next = r.dpu.writes.size();
  auto v2 = videoReq(&b);
  CHECK(r.f.requestVideo(v2) == kPianoDpuFlipShown && gVotes.size() == 1 && r.f.cursorRoute());
  CHECK(r.dpu.regs[vig0 + kSrc0Addr] != iova && r.dpu.regs[vig0 + kSrcFormat] == scaler::kNv12Format && flushesSince(r, next) == 1);

  // A larger video: the vote grows before the flip (the pipes still hold the smaller one); a smaller one gives back after it.
  auto v3 = videoReq(&big, 3200, 2136);
  CHECK(r.f.requestVideo(v3) == kPianoDpuFlipShown && gVotes.size() == 2 && gVotes[1].staged &&
        gVotes[1].kbps == modes::videoFetchKBps(3200, 2136, 120) && r.f.current.video == overlay::BaseSize({3200, 2136}));
  CHECK(r.dpu.regs[vig0 + kSrcSize] == overlay::PipeRect::word(2136, 1600) && r.f.cursorRoute());
  auto v4 = videoReq(&a, 1280, 720);
  CHECK(r.f.requestVideo(v4) == kPianoDpuFlipShown && gVotes.size() == 3 && gVotes[2].staged &&
        gVotes[2].kbps == modes::videoFetchKBps(1280, 720, 120) && gVotes[2].kbps < gVotes[1].kbps);
  CHECK(r.dpu.regs[vig0 + kSrcSize] == overlay::PipeRect::word(720, 640) && r.f.cursorRoute());

  // A foreign pipe in a mixer stage refuses the next frame: the BGRA program is back in one flip, the refusal named.
  {
    const uint64_t sel = kMdp + kLmBase + lmStage(2) + kLmFgSrcSel;
    const uint32_t idle = r.dpu.regs[sel];
    r.dpu.regs[sel] = (idle & ~0xffu) | 0x43u;
    const size_t before = r.dpu.writes.size();
    auto again = videoReq(&b, 1280, 720);
    CHECK(r.f.requestVideo(again) == kPianoDpuFlipPlan && pianoDpuRouteSide(again.routeReason) == 0);
    CHECK((again.routeReason & 0xff) == unsigned(C::lmStageSource) && flushesSince(r, before) >= 1);
    r.dpu.regs[sel] = idle;
    checkBgraProgram(r, "foreign pipe");
    CHECK(gVotes.size() == 4 && gVotes[3].kbps == 0 && !gVotes[3].staged && gVotes[3].format0 == r.f.path.pipe[0].format[0] && r.f.videoVotedKBps == 0);
  }

  // Refusals after the video is staged, each restoring the BGRA program with one flip and the vote's video part down.
  struct Refusal { const char *name; uint32_t expect; std::function<void(PianoDpuVideoRequest &)> bend; };
  const Refusal refusals[] = {
    {"420f", kPianoDpuFlipFormat, [](PianoDpuVideoRequest &q) { q.flip.format = 0x34323066; }},
    {"odd width", kPianoDpuFlipSize, [](PianoDpuVideoRequest &q) { q.flip.width = 1918; }},
    {"pitch", kPianoDpuFlipStride, [](PianoDpuVideoRequest &q) { q.rowBytes1 = 1950; }},
    {"offset", kPianoDpuFlipAlign, [](PianoDpuVideoRequest &q) { q.offset1 += 32; }},
    {"unmapped", kPianoDpuFlipMemory, [](PianoDpuVideoRequest &q) { static_cast<FakeSurface *>(q.flip.surface)->mapFails = true; }},
  };
  for (const auto &refusal : refusals) {
    FakeSurface fresh(kXnuDramBase + 0x5000000, 0x400000);
    CHECK(r.f.clearCursor());
    auto good = videoReq(&a);
    CHECK(r.f.requestVideo(good) == kPianoDpuFlipShown && r.f.videoStaged);
    const size_t before = r.dpu.writes.size();
    const size_t votes = gVotes.size();
    auto bad = videoReq(refusal.expect == kPianoDpuFlipMemory ? &fresh : &b);
    refusal.bend(bad);
    CHECK(r.f.requestVideo(bad) == refusal.expect);
    CHECK(flushesSince(r, before) == 1 && r.hw.liveCookies >= 0);   // one flip: back to the BGRA base
    checkBgraProgram(r, refusal.name);
    CHECK(gVotes.size() == votes + 1 && gVotes.back().kbps == 0 && !gVotes.back().staged && gVotes.back().format0 == r.f.path.pipe[0].format[0]);
    CHECK(r.f.cursorRoute());
  }

  // Leaving by a BGRA frame (the role gone, the desktop back): the same flip restores the program; the vote comes down after it.
  auto again = videoReq(&a);
  CHECK(r.f.requestVideo(again) == kPianoDpuFlipShown && r.f.videoStaged);
  FakeSurface desktop(0x8d0000000ull, 2136ull * 12800);
  const size_t votesBefore = gVotes.size(), writesBefore = r.dpu.writes.size();
  auto q = req(&desktop);
  CHECK(r.f.request(q) == kPianoDpuFlipShown);
  checkBgraProgram(r, "bgra frame");
  CHECK(flushesSince(r, writesBefore) == 1 && gVotes.size() == votesBefore + 1 && gVotes.back().kbps == 0 && !gVotes.back().staged);
  CHECK(gVotes.back().format0 == (r.f.path.pipe[0].format[0] & ~(r.f.path.alpha ? kFormatAlphaEnable : 0u)) && r.f.cursorRoute());

  // Leaving by the boot framebuffer (toBoot), and by a revert while the video is up.
  CHECK(r.f.requestVideo(again) == kPianoDpuFlipShown && r.f.videoStaged);
  auto boot = req(nullptr);
  CHECK(r.f.request(boot) == kPianoDpuFlipShown);
  checkBgraProgram(r, "toBoot");
  CHECK(gVotes.back().kbps == 0 && !gVotes.back().staged);
  auto last = videoReq(&b);
  CHECK(r.f.requestVideo(last) == kPianoDpuFlipShown && r.f.videoStaged);
  r.f.revert("model done");
  checkBgraProgram(r, "revert");
  CHECK(gVotes.back().kbps == 0 && r.f.videoVotedKBps == 0);
  // The hardware's troubles while the video is up. An underrun at a flip no longer ends flips: the frame latched and stays,
  // counted; a streak of them (8) gives flips up, and the boot framebuffer goes back with the BGRA program in the same flip, the
  // vote's video part down. The watchdog's sticky underrun is counted at the first check; the second in a row gives flips up (the
  // mixers blank first, the native copy follows).
  for (bool atFlip : {true, false}) {
    Rig w;
    CHECK(readyCursor(w));
    gVoteRig = &w;
    gVotes.clear();
    w.f.cfg.videoVote = videoVoteHook;
    auto up = videoReq(&a);
    CHECK(w.f.requestVideo(up) == kPianoDpuFlipShown && w.f.videoStaged && gVotes.size() == 1);
    if (atFlip) {
      for (unsigned i = 0; i < 7; ++i) {
        w.dpu.underrunNext = true;
        auto frame = videoReq(i & 1 ? &a : &b);
        CHECK(w.f.requestVideo(frame) == kPianoDpuFlipShown && w.f.videoStaged && w.f.state == State::ready && !w.f.suspended());
      }
      CHECK(w.f.st.underrunFrames == 7 && w.f.rec.streak == 7 && gVotes.size() == 1 && w.f.current.video.scaled());
      w.dpu.underrunNext = true;
      auto last = videoReq(&a);
      CHECK(w.f.requestVideo(last) == kPianoDpuFlipUnderrun && w.f.suspended() && w.f.state == State::ready);
    } else {
      w.hw.sticky |= 1u << 28;
      w.f.watch();
      CHECK(!w.f.needsNativeCopy() && w.f.state == State::ready && w.f.watchUnderruns == 1 && w.f.st.underrunFrames == 1);
      CHECK(gVotes.size() == 1 && w.f.current.video.scaled());
      w.hw.sticky |= 1u << 28;
      w.f.watch();
      CHECK(w.f.needsNativeCopy() && w.f.suspended() && w.f.state == State::ready);
    }
    CHECK(gVotes.size() == 2 && gVotes.back().kbps == 0 && w.f.videoVotedKBps == 0);
    checkBgraProgram(w, atFlip ? "underrun at flip" : "watchdog");
  }
  // The direct base plan's readback follows the staged program too (the scale and direct paths use it): the video's words pass, the BGRA
  // ones no longer do, and a pipe on other words than the staged program is refused.
  {
    Rig d;
    directCrossbar(d);
    CHECK(d.ready());
    const auto plan = overlay::makeVideoPlan({true, overlay::kCursorStage}, {1920, 1080});
    const scaler::Nv12Planes planes{{d.f.current.base, d.f.current.base + 0x400000}, {d.f.current.stride, d.f.current.stride}};
    scaler::YuvProgram program[2];
    for (unsigned side = 0; side < 2; ++side) program[side] = scaler::yuv(plan.base[side], d.f.path.pipe[side].opMode, planes);
    CHECK(d.f.directBasePlan().ok && d.f.stageYuvBase(plan, program));
    CHECK(!d.f.directBasePlan().ok);   // staged, but the pipes still hold the BGRA words
    struct Direct {
      Rig &r;
      void wr(uint64_t pa, uint32_t v) { r.dpu.regs[pa] = v; }
    } io{d};
    for (unsigned side = 0; side < 2; ++side) scaler::writeYuv(io, side, program[side]);
    CHECK(d.f.directBasePlan().ok);
    const uint32_t saved = d.dpu.regs[vig0 + kSrcFormat];
    d.dpu.regs[vig0 + kSrcFormat] = d.f.path.pipe[0].format[0];
    CHECK(!d.f.directBasePlan().ok);
    d.dpu.regs[vig0 + kSrcFormat] = saved;
    d.dpu.regs[vig1 + kUnpack] = d.f.path.pipe[1].unpack;
    CHECK(!d.f.directBasePlan().ok);
    d.dpu.regs[vig1 + kUnpack] = scaler::kNv12Unpack;
    CHECK(d.f.directBasePlan().ok);
    d.f.clearYuvBase();
    CHECK(!d.f.directBasePlan().ok);
  }
  std::puts("PianoDpu video: the video stages with vote up first, the cursor rides the staged route, "
            "every refusal and exit restores the BGRA program in one flip with the vote down after");
}

#include "full_still_1227.h"

// A new frame that faults in its own window: refused, the picture before it back on both links with every pin kept until they passed
// it, the next frame served. One bad access and a window that faults at every one of them (MULTI), linear and compressed, with and
// without the pointer, a producer's fence or not.
static void testFaultCostsItsFrame()
{
  unsigned cases = 0;
  for (bool whole : {false, true})
    for (bool compressed : {false, true})
      for (unsigned prior : {0u, 1u, 2u})       // the boot framebuffer, a linear frame, a compressed one
        for (bool pointer : {false, true}) {
          Rig r;
          CHECK(readyCursor(r));
          FakeSurface a(0x8d0000000ull, prior == 2 ? kUbwcBytes : 2136ull * 12800);
          FakeSurface b(0x8e0000000ull, compressed ? kUbwcBytes : 2136ull * 12800), c(0x900000000ull, 2136ull * 12800);
          FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536);
          const auto flip = [&](FakeSurface &s, bool ubwc, uint64_t *latched) {
            if (ubwc) {
              auto u = ubwcRequest(&s);
              const uint32_t result = r.f.requestUbwc(u);
              *latched = u.flip.latchTimeAbs;
              return result;
            }
            auto q = req(&s);
            const uint32_t result = r.f.request(q, whole);
            *latched = q.latchTimeAbs;
            return result;
          };
          uint64_t latched = 0;
          if (prior) CHECK(flip(a, prior == 2, &latched) == kPianoDpuFlipShown && latched);
          if (pointer) {
            auto show = cursorReq(&glyph);
            CHECK(r.f.requestCursor(show) == PianoDpuCursorResult::shown);
          }
          r.hw.advance(9000);
          const auto fetches = r.dpu.lastFetch.size();
          const Target before = r.f.current;
          const int shown = r.f.slots.shown, next = prior ? 1 : 0;
          if (whole) r.smmu.badWindow = sm::slotIova(unsigned(next));
          else r.smmu.faultAfter = 1;
          unsigned edges = 0;
          r.hw.beforeFrame = [&] {
            ++edges;
            CHECK(b.refs == 1 && a.refs == (prior ? 1 : 0));
          };
          CHECK(flip(b, compressed, &latched) == kPianoDpuFlipFault && !latched && edges >= 2);   // the latch, then the edge both links leave it at
          r.hw.beforeFrame = {};
          r.smmu.badWindow = 0;
          CHECK(r.f.state == State::ready && r.f.smmuOn && !r.f.quarantined() && !faultPending(r));
          CHECK(sameTarget(r.f.current, before) && r.f.slots.shown == shown && r.f.slots.pending == -1 && !b.refs);
          CHECK(r.dpu.act(0, kSrc0Addr) == before.base && r.f.cursorVisible() == pointer);
          CHECK(r.f.st.faults[0] == 1 && r.f.st.withdrawn == 1 && r.f.st.faults[1] == 0 && r.f.rec.streak == 1);
          CHECK(!r.hw.said("revert") && r.hw.said("the frame is taken off, the one before it is back"));
          r.hw.advance(9000);
          CHECK(r.dpu.lastFetch.size() == fetches && !faultPending(r));
          CHECK(flip(c, false, &latched) == kPianoDpuFlipShown && latched && r.f.rec.streak == 0);
          CHECK(flip(b, compressed, &latched) == kPianoDpuFlipShown);   // and the same surface in a window of its own again
          r.f.revert("model done");
          CHECK(!a.refs && !b.refs && !c.refs && !glyph.refs && !r.hw.liveCookies && r.smmu.onlyBankWrites());
          ++cases;
        }
  {   // a source that always faults: a streak like any other, copies for a while and flips again, not off for the boot
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
    auto q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    r.smmu.badWindow = sm::slotIova(1);
    for (unsigned i = 0; i < r.f.cfg.missStreak; ++i) {
      q = req(&b);
      CHECK(r.f.request(q) == kPianoDpuFlipFault);
    }
    CHECK(r.f.state == State::ready && r.f.suspended() && !a.refs && !b.refs && !faultPending(r));
    r.smmu.badWindow = 0;
    r.hw.advance(uint64_t(r.f.cfg.rearmMs) * 1000 + 1);
    q = req(&b);
    CHECK(r.f.request(q) == kPianoDpuFlipShown && !r.f.suspended());
  }
  {   // the same memory from another offset: the boot framebuffer until the caller has copied the frame
    Rig r;
    CHECK(r.ready());
    FakeSurface a(0x8d0000000ull, 2136ull * 12800 + 65536);
    auto q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    q = req(&a);
    q.offset = 4096;
    r.smmu.faultAfter = 1;
    CHECK(r.f.request(q) == kPianoDpuFlipFault && r.f.state == State::ready && r.f.slots.shown == -1 && !a.refs);
    CHECK(r.dpu.act(0, kSrc0Addr) == kSplash);
  }
  {   // the video: its program goes, the desktop's comes back
    Rig r;
    CHECK(readyCursor(r));
    FakeSurface a(0x8d0000000ull, 2136ull * 12800), v(0x8e0000000ull, 8u << 20);
    auto q = req(&a);
    CHECK(r.f.request(q) == kPianoDpuFlipShown);
    auto video = videoReq(&v);
    r.smmu.faultAfter = 1;
    CHECK(r.f.requestVideo(video) == kPianoDpuFlipFault && r.f.state == State::ready && !r.f.current.video.scaled());
    CHECK(!v.refs && r.f.slots.shown == 0 && r.f.current.surface && r.f.videoVotedKBps == 0);
  }
  std::printf("PianoDpu flips: %u faulted frames cost themselves, the picture before each came back\n", cases + 3);
}

// A cursor image that faults costs the plane, not the frame under it: the plane goes off, its window is let go, the next swap shows.
static void testCursorFault()
{
  using R = PianoDpuCursorResult;
  for (bool withFlip : {false, true})
    for (bool images : {false, true}) {   // the image staged now, or the one before it
      Rig r;
      CHECK(readyCursor(r));
      FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
      FakeSurface glyph(testram::kWindowStretch + 0x6000000, 65536), alt(testram::kWindowStretch + 0x7000000, 65536);
      auto q = req(&a);
      CHECK(r.f.request(q) == kPianoDpuFlipShown);
      auto show = cursorReq(&glyph), next = cursorReq(&alt, 1701);
      CHECK(r.f.requestCursor(show) == R::shown);
      if (withFlip) {
        next.flipFrame = true;
        next.frame = req(&b);
      }
      unsigned edge = 0;
      r.hw.beforeFrame = [&] {
        if (!edge++) r.smmu.fault(sm::windowIova(sm::kSlots + images), 3, 2);
      };
      const auto result = r.f.requestCursor(next);
      r.hw.beforeFrame = {};
      CHECK(result == (images ? R::fault : R::shown) && r.f.state == State::ready && !faultPending(r) && r.f.st.faults[0] == 1);
      CHECK(r.f.cursorVisible() == !images && alt.refs == !images && glyph.refs == 1 && !r.f.st.withdrawn);
      CHECK(r.f.slots.shown == int(withFlip) && r.f.current.base == sm::slotIova(withFlip) && a.refs == 1);
      if (withFlip) CHECK(next.frame.result == kPianoDpuFlipShown);
      next = cursorReq(&alt, 1702);
      CHECK(r.f.requestCursor(next) == R::shown);
      r.f.revert("model done");
      CHECK(!a.refs && !b.refs && !glyph.refs && !alt.refs && !r.hw.liveCookies);
    }
}

// Faults of the frame shown: the bank serves the next fetch before anybody looked, one is counted, two checks in a row give flips up
// for a while.
static void testFaultUnderShownFrame()
{
  Rig r;
  CHECK(r.ready());
  FakeSurface a(0x8d0000000ull, 2136ull * 12800);
  auto q = req(&a);
  CHECK(r.f.request(q) == kPianoDpuFlipShown);
  r.smmu.faultAfter = 1;
  r.hw.advance(9000);
  CHECK(faultPending(r) && r.dpu.lastFetch.size() == 3);
  r.hw.advance(9000);
  CHECK(r.dpu.lastFetch.size() == 4);
  r.f.watch();
  CHECK(r.f.state == State::ready && r.f.watching() && a.refs == 1 && !faultPending(r) && r.f.st.faults[0] == 1);
  CHECK(r.f.watchUnderruns == 1);
  r.f.watch();
  CHECK(r.f.watchUnderruns == 0 && a.refs == 1);
  r.smmu.fault(r.f.current.base, 3, 2);
  CHECK(r.f.request(q) == kPianoDpuFlipShown && r.f.st.reshows == 1 && r.f.st.faults[0] == 2 && !faultPending(r));
  r.f.watch();   // the reshow took it, the check still knows of it
  CHECK(r.f.watchUnderruns == 1);
  r.smmu.badWindow = sm::slotIova(0);
  r.hw.advance(9000);
  r.f.watch();
  CHECK(r.f.state == State::ready && r.f.suspended() && !a.refs && r.dpu.act(0, kSrc0Addr) == kSplash && !faultPending(r));
  // The log does not grow with a source that keeps faulting.
  Rig loud;
  CHECK(loud.ready());
  CHECK(loud.f.request(q = req(&a)) == kPianoDpuFlipShown);
  for (unsigned i = 0; i < 40; ++i) {
    loud.smmu.fault(loud.f.current.base, 3, 2);
    CHECK(loud.f.request(q) == kPianoDpuFlipShown);
  }
  CHECK(loud.f.st.faults[0] == 40 && std::count_if(loud.hw.notes.begin(), loud.hw.notes.end(), [](const std::string &n) {
          return n.find("SMMU fault under") != std::string::npos; }) == 8);
}

static void testPanelFaultGuards()
{
  // At the frame's latch: a fault no single output's read explains, or a bank that is not ours any more, is acted on as before. A frame
  // that cannot be taken off keeps every pin. The left ones: what a new frame is not charged for.
  enum Case { splash, outside, highAddress, write, stalled, tlbConflict, bothScan, changedBank, duplicate, rightLink, stale, outgoing,
              external, padding, stuckTlb };
  for (auto which : {splash, outside, highAddress, write, stalled, tlbConflict, bothScan, changedBank, duplicate, rightLink, stale,
                     outgoing, external, padding, stuckTlb}) {
    Rig r;
    CHECK(r.ready());
    r.f.sharedContext = r.hw.sharedSmmu = true;
    if (which == bothScan) r.f.cfg.dpHoldsScanout = [] { return true; };
    const uint32_t cb = r.smmu.cb();
    const uint32_t row = kSplashStride + 256;
    FakeSurface surface(0x8d3000000ull, row * kPanelHeight);
    auto q = req(&surface, row);
    const auto bad = [&](uint32_t address) { r.smmu.fault(address, 3, 2); };
    if (which == stale) bad(sm::slotIova(0));   // an earlier job's, in the window this one takes
    unsigned edge = 0;
    r.hw.beforeFrame = [&] {
      ++edge;
      if (edge == 1 && which != stale) {
        bad(which == splash ? uint32_t(kSplash) : which == outside ? 0x1000 : which == outgoing ? sm::slotIova(1) :
            which == padding ? sm::slotIova(0) + kSplashStride : which == external ? external::kSurfaces.iova(0) : sm::slotIova(0));
        if (which == highAddress) r.smmu.regs[cb + sm::kFarHi] = 1;
        if (which == write) r.smmu.regs[cb + sm::kFsynr0] |= sm::kFsynr0Write;
        if (which == stalled) r.smmu.regs[cb + sm::kFsr] |= sm::kFsrSs;
        if (which == tlbConflict) r.smmu.regs[cb + sm::kFsr] |= 1u << 5;
        if (which == bothScan) bad(external::kSurfaces.iova(0));
        if (which == changedBank) r.smmu.regs[sm::s2crOffset(5)] = 3;
        if (which == duplicate) r.smmu.regs[sm::smrOffset(6)] = 0x80000802;
      }
      if (edge == 2) {
        if (which == rightLink) r.dpu.rightStalled = true;
        if (which == stuckTlb) r.smmu.syncStuck = true;
      }
      CHECK(surface.refs == 1);
    };
    const auto result = r.f.request(q, true);
    r.hw.beforeFrame = {};
    if (which == stale || which == outgoing || which == external) {
      CHECK(result == kPianoDpuFlipShown && r.f.state == State::ready && surface.refs == 1 && !faultPending(r));
      CHECK(r.f.st.faults[which == external] == 1 && !r.f.st.withdrawn);
      r.f.revert("model done");
    } else if (which == padding || which == stuckTlb) {
      CHECK(result == kPianoDpuFlipFault && r.f.state == State::ready && !r.f.quarantined() && !faultPending(r));
      CHECK(r.f.st.withdrawn == 1 && surface.refs == (which == stuckTlb));
      if (which == stuckTlb) {   // off the panel, its translation perhaps still cached: the pin stays, the window is not used again
        CHECK(r.f.slots.slot[0].quarantined && r.f.slots.victim() != 0);
        r.smmu.syncStuck = false;
        CHECK(r.f.evict(0));
      }
    } else {
      CHECK(result == kPianoDpuFlipFault && r.f.state == State::failed && faultPending(r) && !r.f.st.faults[0] && !r.f.st.faults[1]);
      if (which == changedBank || which == duplicate || which == rightLink) {
        CHECK(r.f.quarantined() && surface.refs == 1 && r.hw.liveCookies == 1);
        // Model teardown after an explicit simulated stop. Production keeps
        // these pins indefinitely if the stop cannot be established.
        r.dpu.rightStalled = false;
        r.smmu.regs[sm::s2crOffset(5)] = 2;
        r.smmu.regs[sm::smrOffset(6)] = 0;
        CHECK(r.f.flushTo(Target{}, r.f.path.flushMask).ok);
        CHECK(r.f.evict(0));
      }
    }
    CHECK(!surface.refs && !r.hw.liveCookies);
  }
  // HUPCF is optional: a bank that reads it back 0 is still ours, and the faulted frame is still the only one lost.
  Rig r;
  r.smmu.ignoreHupcf = true;
  CHECK(r.ready() && r.f.bankOwned() && !(r.smmu.rd(r.smmu.cb()) & sm::kSctlrHupcf));
  FakeSurface a(0x8d0000000ull, 2136ull * 12800), b(0x8e0000000ull, 2136ull * 12800);
  auto q = req(&a);
  CHECK(r.f.request(q) == kPianoDpuFlipShown);
  r.smmu.faultAfter = 1;
  q = req(&b);
  CHECK(r.f.request(q) == kPianoDpuFlipFault && r.f.state == State::ready && r.f.slots.shown == 0);
  r.hw.advance(9000);
  CHECK(r.dpu.lastFetch.size() == 4);
  CHECK(sm::windowAt(sm::kWindowBase - 1) == -1 && sm::windowAt(sm::slotIova(1) - 1) == 0 && sm::windowAt(sm::slotIova(3)) == 3);
  CHECK(sm::windowAt(sm::windowIova(sm::kSlots)) == int(sm::kSlots) &&
        sm::windowAt(sm::windowIova(sm::kSlots + sm::kCursorSlots) - 1) == int(sm::kSlots + sm::kCursorSlots) - 1 &&
        sm::windowAt(sm::windowIova(sm::kSlots + sm::kCursorSlots)) == -1);
}

// Five desktop sizes, 150 to 250 % of the panel's density (two pixels a point, 3200x2136 at 200 %), at every rate the panel has.
// Those the reserved framebuffer and the core clock carry are the scaler's, with the bandwidth they fetch voted first; the caller
// composes the others at the panel's own size. The 200 % one is the panel's own and needs no scaler.
static void testScaledChoices()
{
  struct Choice { overlay::BaseSize size; uint32_t stride; unsigned topHz; uint32_t kbps120; };
  constexpr Choice choices[] = {
      {{4266, 2848}, 0, 0, 0},                // 48.7 MB: beyond the 45 MB of the reserved framebuffer
      {{3658, 2442}, 14720, 120, 1306662},    // 507 MHz at 120 Hz, 608 at 144
      {{2844, 1898}, 12800, 144, 0},
      {{2560, 1708}, 12800, 144, 0},
  };
  static_assert(overlay::scaledStride({kPanelWidth, kPanelHeight}) == 0);
  unsigned shown = 0, refused = 0;
  for (const Mode &mode : modes::kPanelModes)
    for (const Choice &c : choices) {
      Rig r;
      directCrossbar(r);
      CHECK(r.ready());
      gVoteRig = &r;
      gVotes.clear();
      gVoteOk = true;
      r.f.cfg.scaler = true;
      r.f.cfg.videoVote = videoVoteHook;
      r.f.framePeriodUs = (1000000 + mode.hz / 2) / mode.hz;
      CHECK(overlay::scaledStride(c.size) == c.stride);
      PianoDpuFlipRequest q{};
      q.size = sizeof q;
      q.version = kPianoDpuScaleVersion;
      q.width = c.size.width;
      q.height = c.size.height;
      q.rowBytes = c.stride;
      const auto writes = r.dpu.writes.size();
      if (mode.hz > c.topHz) {
        ++refused;
        CHECK(r.f.requestScale(q, true) == kPianoDpuFlipPlan && r.f.requestScale(q, false) == kPianoDpuFlipPlan);
        CHECK(r.dpu.writes.size() == writes && gVotes.empty() && r.f.state == State::ready);
        continue;
      }
      ++shown;
      CHECK(r.f.requestScale(q, true) == kPianoDpuFlipShown && gVotes.empty() && r.dpu.writes.size() == writes);
      CHECK(r.f.requestScale(q, false) == kPianoDpuFlipShown && r.f.current.scale == c.size);
      CHECK(r.dpu.lastFetch.size() == 4 && r.dpu.lastFetch.back() == kSplash + (c.size.height - 1) * c.stride + c.size.width * 4 - 1);
      if (c.kbps120) {
        // By line rate: the same at 120 Hz and below, but for 90 Hz and its fewer lines a second.
        CHECK(gVotes.size() == 1 && gVotes[0].hz == mode.hz && gVotes[0].kbps == (mode.hz == 90 ? 979996u : c.kbps120));
        CHECK(!gVotes.empty() && r.f.videoVotedKBps == gVotes[0].kbps);
      } else CHECK(gVotes.empty());
      auto native = req(nullptr);
      CHECK(r.f.request(native) == kPianoDpuFlipShown && !r.f.current.scale.scaled() && !r.f.videoVotedKBps);
      CHECK(gVotes.size() == (c.kbps120 ? 2u : 0u) && (gVotes.empty() || !gVotes.back().kbps));
    }
  CHECK(shown == 20 && refused == 8);
  {   // 144 Hz chosen with the larger desktop on the panel: the next frame is refused by the scaler and the caller's own takes over
    Rig r;
    directCrossbar(r);
    CHECK(r.ready());
    gVoteRig = &r;
    gVotes.clear();
    r.f.cfg.scaler = true;
    r.f.cfg.videoVote = videoVoteHook;
    r.f.framePeriodUs = 8333;
    PianoDpuFlipRequest q{};
    q.size = sizeof q;
    q.version = kPianoDpuScaleVersion;
    q.width = 3658;
    q.height = 2442;
    q.rowBytes = 14720;
    CHECK(r.f.requestScale(q, false) == kPianoDpuFlipShown);
    r.f.framePeriodUs = 6944;
    CHECK(r.f.requestScale(q, true) == kPianoDpuFlipPlan && r.f.state == State::ready && r.f.current.scale.scaled());
    auto native = req(nullptr);
    CHECK(r.f.request(native) == kPianoDpuFlipShown && !r.f.current.scale.scaled() && !r.f.videoVotedKBps);
    r.f.framePeriodUs = 8333;
    // A vote that is not acknowledged: nothing is staged on it.
    gVoteOk = false;
    const auto writes = r.dpu.writes.size();
    CHECK(r.f.requestScale(q, false) == kPianoDpuFlipPlan && r.dpu.writes.size() == writes && !r.f.current.scale.scaled());
    gVoteOk = true;
  }
  std::printf("PianoDpu scaled desktops: %u sizes and rates on the scaler, %u left to the caller\n", shown, refused);
}

// ------------------------------------------------------------------------------------- a desktop of another size, scanned out (W-465)
// Its own rows through the scaler of the base pair, under the producer's lease.
constexpr overlay::BaseSize kDesktops[] = {{3600, 2403}, {2800, 1869}, {2400, 1602}, {2000, 1335}};   // 9/8, 7/8, 6/8, 5/8 of the panel
static bool gDesktopTiles;   // the same desktops as UBWC tiles (W-463): every test of this part runs with both
// Linux's layout of a compressed RGB frame: dpu_formats.c _dpu_format_populate_plane_sizes_ubwc, its else branch. Metadata first.
struct TileLayout {
  uint64_t metaPitch, metaBytes, pitch, bytes;
};
static TileLayout tileLayout(overlay::BaseSize size)
{
  const auto up = [](uint64_t v, uint64_t a) { return (v + a - 1) / a * a; };
  const uint64_t metaPitch = up((size.width + 15) / 16, 64), pitch = up(size.width * 4ull, 256);
  return {metaPitch, up(metaPitch * up((size.height + 3) / 4, 16), 4096), pitch, up(pitch * up(size.height, 16), 4096)};
}
static uint64_t rowStride(overlay::BaseSize size) { return (uint64_t(size.width) * 4 + 63) & ~63ull; }
static uint64_t desktopStride(overlay::BaseSize size) { return gDesktopTiles ? tileLayout(size).pitch : rowStride(size); }
static uint64_t desktopStart(overlay::BaseSize size) { return gDesktopTiles ? tileLayout(size).metaBytes : 0; }   // of the pixels
static uint64_t desktopBytes(overlay::BaseSize size)
{
  const auto t = tileLayout(size);
  return ((gDesktopTiles ? t.metaBytes + t.bytes : rowStride(size) * size.height) + 0x3fff) & ~0x3fffull;
}
static PianoDpuDirectRequest scaledRequest(Rig &r, FakeSurface *surface, overlay::BaseSize size)
{
  auto q = directRequest(r, surface);
  q.flip.width = size.width;
  q.flip.height = size.height;
  q.flip.rowBytes = desktopStride(size);
  if (gDesktopTiles) {
    const auto t = tileLayout(size);
    q.flip.offset = t.metaBytes;
    q.flip.format = kFourccLosslessBgra;
    q.flip.planes = 2;
    q.plane = {0, t.metaPitch, kQcomCompressed, t.metaBytes, t.bytes, surface ? surface->seed : 0};
  }
  return q;
}
// The pads' crossbar with the firmware's own blend words, and the scaler as it may have left it: on at 1:1, or off.
static void scaledRig(Rig &r, bool scalerOn = true)
{
  CHECK(readyCursor(r, scalerOn));
  gVoteRig = &r;
  gVotes.clear();
  gVoteOk = true;
  r.f.cfg.directScanout = r.f.cfg.scaler = true;
  r.f.cfg.videoVote = videoVoteHook;
}

// Linux's arithmetic, on its own (drivers/gpu/drm/msm/disp/dpu1): dpu_plane.c _dpu_plane_setup_scaler3 and mult_frac, _dpu_plane_calc_clk
// and _dpu_plane_calc_bw with a fractional scale factor; dpu_hw_util.c dpu_hw_setup_scaler3's words; dpu_hw_sspp.c's rectangles.
namespace linuxdpu {
constexpr uint32_t multFrac(uint32_t x, uint32_t n, uint32_t d) { return x / d * n + uint32_t(uint64_t(x % d) * n / d); }
constexpr uint32_t step(uint32_t src, uint32_t dst) { return multFrac(1u << 21, src, dst); }
constexpr uint64_t planeClk(uint32_t srcH, uint32_t dstW, uint32_t dstH, uint32_t vtotal, uint32_t fps)
{
  const uint64_t clk = uint64_t(dstW) * vtotal * fps;
  return srcH > dstH ? clk * srcH / dstH : clk;
}
constexpr uint64_t planeBw(uint32_t srcW, uint32_t srcH, uint32_t dstH, uint32_t vtotal, uint32_t fps)
{
  const uint64_t bytes = uint64_t(srcW) * vtotal * fps * 4;
  return srcH > dstH ? bytes * srcH / dstH : bytes;
}
}

// Main's own sources write the same (dpu_flip_host hash of 8e045c5ff6): nothing of the panel's own size changed.
static void testNativeWrites()
{
  CHECK(bgraSessionHash() == 0xdb82d5311a2e884bull);
  CHECK(nativeSessionHash() == 0xdcf231725d29b594ull);
}

static void checkScaledPipes(Rig &r, FakeSurface &a, overlay::BaseSize size)
{
  const uint32_t half = size.width / 2, x = linuxdpu::step(half, 1600), y = linuxdpu::step(size.height, 2136);
  const uint32_t base = r.f.current.base;
  for (unsigned side = 0; side < 2; ++side) {
    const uint32_t src = size.height << 16 | (side ? size.width - half : half);
    CHECK(r.dpu.act(side, kSrcSize) == src && r.dpu.act(side, kSrcXy) == (side ? half : 0));
    CHECK(r.dpu.act(side, kOutSize) == (2136u << 16 | 1600u) && r.dpu.act(side, kOutXy) == side * 1600);
    CHECK(r.dpu.act(side, 0xa10) == x && r.dpu.act(side, 0xa14) == y);                    // QSEED3_PHASE_STEP_Y_H/V
    // SW_PIX_EXT_C0: five or six columns of the other half, none outside the picture; REQ_PIXELS and the scaler's source have them too.
    const uint32_t lr = r.dpu.act(side, 0x100), more = side ? lr >> 8 & 0xff : lr >> 24, wanted = src + more;
    CHECK(more >= 5 && more <= 6 && lr == (side ? more << 8 : more << 24) && !r.dpu.act(side, 0x104));
    CHECK(r.dpu.act(side, 0x108) == wanted && r.dpu.act(side, 0xa40) == wanted && r.dpu.act(side, 0xa48) == (2136u << 16 | 1600u));
    CHECK(r.dpu.act(side, 0xa04) == (1u | 1u << 14 | 2u << 16 | 1u << 31));               // enable, eight bits a colour, separable, blend_cfg
    CHECK(filterHeld(r, side));
    CHECK(r.dpu.act(side, kSrc0Addr) == base && (r.dpu.act(side, kYStride0) & 0xffff) == desktopStride(size));
    // One word turns on the pixel extension (bit 31) and the decoder (bit 0): each as this desktop needs it.
    CHECK(r.dpu.act(side, kOpMode) == ((r.f.path.pipe[side].opMode & ~1u) | 1u << 31 | (gDesktopTiles ? 1u : 0u)));
    CHECK((r.dpu.act(side, kSrcFormat) & (kFormatAlphaEnable | kFormatFrameMask)) == (gDesktopTiles ? 2u << 30 : 0u));
    CHECK(r.dpu.act(side, kUnpack) == (gDesktopTiles ? 0x03010002u : r.f.path.pipe[side].unpack));
    if (gDesktopTiles) {
      CHECK(r.dpu.act(side, kSrc2Addr) == base - tileLayout(size).metaBytes && r.dpu.act(side, kYStride1) == tileLayout(size).metaPitch);
      CHECK(r.dpu.act(side, kUbwcStatic) == 0xc0000000u && r.dpu.rd(kMdp + kPipes[side].base + kFetchConfig) == 0x000c0087u);
    }
  }
  // The first and the last pixel of both halves come from the surface's own pages.
  const auto page = [&](uint64_t offset) { return a.pages[offset / 4096] + offset % 4096; };
  const uint64_t start = desktopStart(size);
  const unsigned right = gDesktopTiles ? 4 : 2;   // the metadata of each half's ends comes after its pixels
  CHECK(r.dpu.lastFetch.size() >= 2 * right && r.dpu.lastFetch[0] == page(start) && r.dpu.lastFetch[right] == page(start + half * 4ull));
  CHECK(r.dpu.lastFetch[right + 1] == page(start + (size.height - 1) * desktopStride(size) + size.width * 4ull - 1) && !r.f.fsr());
  if (gDesktopTiles) {
    const uint64_t rows = (size.height - 1) / 4 * tileLayout(size).metaPitch;
    CHECK(r.dpu.lastFetch[2] == page(0) && r.dpu.lastFetch[6] == page(half / 16) && r.dpu.lastFetch[7] == page(rows + (size.width - 1) / 16));
    CHECK(!r.dpu.blackFrames);
  }
}

static void testScaledDirect()
{
  using R = PianoDpuCursorResult;
  for (unsigned n = 0; n < 8; ++n) {
    const auto size = kDesktops[n / 2];
    const bool scalerOn = n % 2;
    Rig r;
    scaledRig(r, scalerOn);
    FakeSurface a(0x8c3000000ull, desktopBytes(size)), b(0x8d3000000ull, desktopBytes(size)), t(0x8e3000000ull, kUbwcBytes);
    auto qa = scaledRequest(r, &a, size), qb = scaledRequest(r, &b, size), shadow = directRequest(r, nullptr);
    auto qt = directTiles(r, t);
    CHECK(r.f.requestDirect(qt) == kPianoDpuFlipShown && r.f.current.ubwc);   // the native desktop before it
    const uint32_t before[] = {r.dpu.act(0, kSrcSize), r.dpu.act(1, kSrcXy), r.dpu.act(0, scaler::kMode), r.dpu.act(1, kOpMode)};
    CHECK(gVotes.empty() && !filterWrites(r.dpu));
    for (unsigned frame = 0; frame < 4; ++frame) {
      auto &q = frame % 2 ? qb : qa;
      auto &shown = frame % 2 ? b : a, &old = frame % 2 ? a : b;
      const auto flushes = r.dpu.flushWrites;
      CHECK(r.f.requestDirect(q) == kPianoDpuFlipShown && r.dpu.flushWrites == flushes + 1 && r.f.current.scale == size);
      CHECK(shown.lease.references == 1 && !old.lease.references && r.f.directBusy());
      checkScaledPipes(r, shown, size);
      CHECK(filterWrites(r.dpu) == 2 * 34);   // with the first frame of the size, not with the next ones
    }
    // A frame the 32 MiB window cannot hold is reached through the wide view of the same slot; every other one where it always was.
    const bool wide = desktopBytes(size) > sm::kSlotBytes - 4 * 4096;
    CHECK(wide == (size.width == 3600));
    const unsigned slot = unsigned(r.f.slots.shown);
    CHECK(r.f.current.base == (wide ? 0x32000000u + slot * (40u << 20) : sm::slotIova(slot)) + desktopStart(size) &&
          sm::windowAt(r.f.current.base) == int(slot));
    CHECK(!r.dpu.blackFrames && r.f.st.maps <= 3);   // the two frames are mapped once each
    // The fetch beyond the native desktop's is voted before the first of them, once.
    CHECK(gVotes.size() == (wide ? 1u : 0u) && (gVotes.empty() || gVotes[0].kbps > 0));
    // The panel's own size again: the inherited words, the vote gone.
    CHECK(r.f.requestDirect(qt) == kPianoDpuFlipShown && r.f.current.ubwc && !r.f.current.scale.scaled() && !r.f.videoVotedKBps);
    CHECK(r.dpu.act(0, kSrcSize) == before[0] && r.dpu.act(1, kSrcXy) == before[1] && r.dpu.act(0, scaler::kMode) == before[2] &&
          r.dpu.act(1, kOpMode) == before[3]);
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !r.f.directBusy() && !a.lease.references && !a.refs && !r.f.scalerStaged);
    CHECK(flip::sameTarget(r.f.current, Target{}) && r.dpu.act(0, kSrcSize) == before[0] && r.dpu.act(0, scaler::kMode) == before[2]);
    r.f.revert("model done");
    CHECK(!r.hw.liveCookies);
  }
  {   // A fault of a wide mapping is its frame's; the pages past the frame are the guard's.
    Rig r;
    scaledRig(r);
    const auto size = kDesktops[0];
    FakeSurface a(0x8c3000000ull, desktopBytes(size));
    auto qa = scaledRequest(r, &a, size), shadow = directRequest(r, nullptr);
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
    const uint32_t base = r.f.current.base - uint32_t(desktopStart(size)), end = base + uint32_t(a.pages.size()) * 4096;
    CHECK(sm::lookup(r.f.tables, base).pa == a.pages[0] && sm::lookup(r.f.tables, end - 4096).pa == a.pages.back());
    CHECK(sm::lookup(r.f.tables, end).pa == r.f.guardPa && !sm::lookup(r.f.tables, end + 4 * 4096).ok);
    r.smmu.fault(base + 0x2010000, 3, 2);
    r.f.watch();
    CHECK(r.f.directUncertain && r.f.st.faults[0] == 1);
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !a.refs && !r.f.directBusy());
  }
  // What is refused leaves the picture and says which of them it was.
  const auto size = kDesktops[1];
  Rig r;
  scaledRig(r);
  FakeSurface a(0x8c3000000ull, desktopBytes(size)), b(0x8d3000000ull, desktopBytes(size)), glyph(testram::kWindowStretch + 0x6000000, 65536);
  auto qa = scaledRequest(r, &a, size), qb = scaledRequest(r, &b, size);
  CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
  const auto writes = r.dpu.writes.size();
  const auto refused = [&](PianoDpuDirectRequest q, uint32_t why) {
    CHECK(r.f.requestDirect(q) == why && r.dpu.writes.size() == writes && r.f.directBusy() && a.lease.references == 1 && !b.refs);
  };
  auto bad = qb;
  bad.plane = {0, 256, 5, 4096, 4096, 1};   // no layout the decoder knows
  refused(bad, kPianoDpuFlipFormat);
  bad = qb;
  bad.flip.rowBytes += 32;
  refused(bad, kPianoDpuFlipStride);
  bad = qb;
  bad.flip.width = 700;
  refused(bad, kPianoDpuFlipSize);
  bad = qb;
  bad.flip.offset = 16384;   // its last rows would lie behind the surface
  refused(bad, kPianoDpuFlipSize);
  b.mapFails = true;
  refused(qb, kPianoDpuFlipMemory);
  b.mapFails = false;
  r.f.cfg.scaler = false;
  refused(qb, kPianoDpuFlipScale);
  r.f.cfg.scaler = true;
  auto oversized = cursorReq(&glyph, 100, 100);
  oversized.glyph.width = 1024;
  auto withCursor = qb;
  withCursor.activeSlots = withCursor.changedSlots = 3;
  CHECK(r.f.requestDirect(withCursor, &oversized) == kPianoDpuFlipCursorRefused && oversized.result == R::size && !b.refs);
  CHECK(r.f.requestDirect(qb) == kPianoDpuFlipShown && b.lease.references == 1);
  std::puts("PianoDpu scaled scanout: the four sizes' registers against Linux's arithmetic, the middle, the wide window, the vote, refusals");
}

static void testScaledDirectRates()
{
  unsigned shown = 0, composed = 0;
  for (const Mode &mode : modes::kPanelModes)
    for (const auto size : kDesktops) {
      Rig r;
      scaledRig(r);
      r.f.framePeriodUs = (1000000 + mode.hz / 2) / mode.hz;
      FakeSurface a(0x8c3000000ull, desktopBytes(size));
      auto qa = scaledRequest(r, &a, size);
      const uint64_t clk = linuxdpu::planeClk(size.height, 1600, 2136, modeVtotal(mode), mode.hz);
      const bool fits = clk <= (mode.hz == 144 ? 575000000ull : 532000000ull);
      const auto writes = r.dpu.writes.size();
      const uint32_t got = r.f.requestDirect(qa);
      CHECK(got == (fits ? kPianoDpuFlipShown : kPianoDpuFlipScale) && fits == (size.height <= scaleRows(mode)));
      if (!fits) {
        ++composed;
        CHECK(size.width == 3600 && mode.hz == 144 && clk / 1000000 == 598 && r.dpu.writes.size() == writes && gVotes.empty() && !a.refs);
        continue;
      }
      ++shown;
      checkScaledPipes(r, a, size);
      // Base vote and addition together: this picture's fetch and 20 %, and never less than the panel's own.
      const uint64_t want = linuxdpu::planeBw(size.width, size.height, 2136, modeVtotal(mode), mode.hz) * 120 / 100 / 1000;
      const uint64_t voted = uint64_t(modes::scanoutAvgKBps(mode)) + r.f.videoVotedKBps;
      CHECK(voted + 1 >= want && (size.width < 3200 ? !r.f.videoVotedKBps : voted <= want + 1));
    }
  CHECK(shown == 27 && composed == 1);
  // The rows published for piano-panel-rate are where the refusal begins, at any size.
  CHECK(scaleRows(kModes[0]) == 2307 && scaleRows(kModes[1]) == 2562 && scaleRows(kModes[2]) == 3416 && scaleRows(kModes[3]) == 2562);
  for (const Mode &mode : {kModes[0], kModes[1], kModes[3]})
    for (const uint32_t past : {0u, 1u}) {
      Rig r;
      scaledRig(r);
      r.f.framePeriodUs = (1000000 + mode.hz / 2) / mode.hz;
      const overlay::BaseSize size{3600, scaleRows(mode) + past};
      FakeSurface a(0x8c3000000ull, desktopBytes(size));
      auto qa = scaledRequest(r, &a, size);
      CHECK(r.f.requestDirect(qa) == (past ? kPianoDpuFlipScale : kPianoDpuFlipShown));
    }

  // A rate chosen with a scaled desktop on the panel: its lease ends and it stays (keepDirect), the links change, the next one is shown
  // at the new rate; the 9/8 one is composed at 144 Hz, and scanned out again after it.
  for (const auto size : kDesktops) {
    Rig r;
    scaledRig(r);
    r.f.framePeriodUs = 8333;
    FakeSurface a(0x8c3000000ull, desktopBytes(size)), b(0x8d3000000ull, desktopBytes(size));
    auto qa = scaledRequest(r, &a, size), qb = scaledRequest(r, &b, size), shadow = directRequest(r, nullptr);
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
    PianoDpuFlipRequest keep{};
    const auto writes = r.dpu.writes.size();
    CHECK(r.f.keepDirect(keep) == kPianoDpuFlipShown && !a.lease.references && r.dpu.writes.size() == writes);
    r.f.framePeriodUs = 6944;
    r.f.routeChanged();
    for (unsigned i = 0; i < 4; ++i) r.hw.advance(9000);
    CHECK(a.refs == 1 && !r.f.fsr() && r.f.current.scale == size);
    checkScaledPipes(r, a, size);
    if (size.width == 3600) {
      CHECK(r.f.requestDirect(qb) == kPianoDpuFlipScale && !b.refs && a.refs == 1);
      auto boot = req(nullptr);   // the caller's own copy
      CHECK(r.f.request(boot) == kPianoDpuFlipShown && !r.f.current.scale.scaled() && !r.f.scalerStaged && !r.f.videoVotedKBps);
      r.f.framePeriodUs = 8333;
    }
    CHECK(r.f.requestDirect(qb) == kPianoDpuFlipShown && b.lease.references == 1);
    checkScaledPipes(r, b, size);
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !r.f.directBusy() && !b.lease.references);
  }
  {   // A vote that is not acknowledged: nothing is staged on it.
    Rig r;
    scaledRig(r);
    FakeSurface a(0x8c3000000ull, desktopBytes(kDesktops[0]));
    auto qa = scaledRequest(r, &a, kDesktops[0]);
    gVoteOk = false;
    const auto writes = r.dpu.writes.size();
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipScale && !a.refs && !a.lease.references);
    // The decoder's own words in MDSS top can be set by then (every compressed frame needs the same ones); no pipe's are.
    for (size_t i = writes; i < r.dpu.writes.size(); ++i) CHECK(gDesktopTiles && pianodpu::ubwc::isMdssWord(r.dpu.writes[i].first));
    gVoteOk = true;
  }
  std::printf("PianoDpu scaled scanout: %u sizes and rates on the pipes, %u composed (its core clock), a rate change under each\n", shown, composed);
}

static void testScaledDirectReturns()
{
  for (const auto size : kDesktops) {
    // To the composed picture and back: the packed desktop in the boot framebuffer uses the same scaler.
    Rig r;
    scaledRig(r);
    FakeSurface a(0x8c3000000ull, desktopBytes(size)), b(0x8d3000000ull, desktopBytes(size));
    auto qa = scaledRequest(r, &a, size), qb = scaledRequest(r, &b, size), shadow = directRequest(r, nullptr);
    PianoDpuFlipRequest packed{};
    packed.size = sizeof packed;
    packed.version = kPianoDpuScaleVersion;
    packed.width = size.width;
    packed.height = size.height;
    packed.rowBytes = overlay::scaledStride(size);
    for (unsigned n = 0; n < 3; ++n) {
      CHECK(r.f.requestDirect(n % 2 ? qb : qa) == kPianoDpuFlipShown);
      CHECK(r.f.requestScale(packed, false) == kPianoDpuFlipPlan && r.f.current.surface);   // the lease first
      CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !r.f.directBusy());
      CHECK(r.f.requestScale(packed, false) == kPianoDpuFlipShown && !r.f.current.surface && r.f.current.scale == size);
      CHECK(r.dpu.act(0, kSrc0Addr) == kSplash);
    }
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);   // straight over the packed one
    checkScaledPipes(r, a, size);
    // The lease ends with the frame on the panel, as the display does it before a packed one (NativeGopDisplay::keepDirect). Once
    // that one is shown, the frame's surface is its producer's, and may be leased again.
    PianoDpuFlipRequest keep{};
    CHECK(r.f.keepDirect(keep) == kPianoDpuFlipShown && !r.f.directBusy() && r.dpu.act(0, kSrc0Addr) != kSplash);
    checkScaledPipes(r, a, size);
    CHECK(r.f.requestScale(packed, true) == kPianoDpuFlipShown);
    checkScaledPipes(r, a, size);
    CHECK(r.f.requestScale(packed, false) == kPianoDpuFlipShown && r.dpu.act(0, kSrc0Addr) == kSplash && !r.f.current.surface);
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
    checkScaledPipes(r, a, size);
    // An ordinary frame of the panel's own size over a kept one.
    CHECK(r.f.keepDirect(keep) == kPianoDpuFlipShown);
    FakeSurface native(0x8e3000000ull, 12800ull * 2136);
    auto rows = req(&native);
    CHECK(r.f.request(rows) == kPianoDpuFlipShown && !r.f.current.scale.scaled() && !r.f.scalerStaged && r.dpu.act(1, kSrcXy) == 1600);
    r.f.revert("model done");
    CHECK(!r.hw.liveCookies);
  }
  // The flush of a scaled frame is not taken: the pipes' words are the new frame's, the panel's the old one's. Nothing is let go until
  // the return has latched, from the native desktop, from another scaled one and from the boot framebuffer.
  for (unsigned under : {0u, 1u, 2u})
    for (bool again : {false, true}) {
      Rig r;
      scaledRig(r);
      const auto size = kDesktops[3];
      FakeSurface a(0x8c3000000ull, desktopBytes(size)), b(0x8d3000000ull, desktopBytes(kDesktops[2])), t(0x8e3000000ull, kUbwcBytes);
      auto qa = scaledRequest(r, &a, size), qb = scaledRequest(r, &b, kDesktops[2]), shadow = directRequest(r, nullptr);
      auto qt = directTiles(r, t);
      if (under) CHECK(r.f.requestDirect(under == 1 ? qt : qb) == kPianoDpuFlipShown);
      r.dpu.latchNever = true;
      CHECK(r.f.requestDirect(qa) == kPianoDpuFlipIndeterminate && r.f.directBusy() && a.lease.references == 1);
      if (again) CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate && a.lease.references == 1);   // the return's own flush too
      r.dpu.latchNever = false;
      CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !r.f.directBusy() && !windowLeases(r) && scansSplash(r));
      CHECK(!r.f.scalerStaged && r.f.state == State::ready && r.dpu.act(1, kSrcXy) == 1600);
      CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
      checkScaledPipes(r, a, size);
      // And the native desktop's flush over a scaled one.
      r.dpu.latchNever = true;
      CHECK(r.f.requestDirect(qt) == kPianoDpuFlipIndeterminate && t.lease.references == 1 && a.lease.references == 1);
      if (again) CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipIndeterminate);
      r.dpu.latchNever = false;
      CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !windowLeases(r) && scansSplash(r) && !r.f.current.ubwc);
    }
  {   // A scaler word that does not read back: the shadow, then the caller composes for the rest of the boot; the native desktop goes on.
    Rig r;
    scaledRig(r, false);
    const auto size = kDesktops[2];
    FakeSurface a(0x8c3000000ull, desktopBytes(size)), t(0x8e3000000ull, kUbwcBytes);
    auto qa = scaledRequest(r, &a, size), shadow = directRequest(r, nullptr);
    auto qt = directTiles(r, t);
    r.hw.observeRead = [&](uint64_t reg, uint32_t val) {
      return reg == kMdp + kPipes[1].base + scaler::kStepY && (r.dpu.act(1, scaler::kMode) & 1u) ? val ^ 0x10u : val;
    };
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipIndeterminate && !r.f.cfg.scaler && a.lease.references == 1);
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && scansSplash(r) && !a.lease.references && r.f.state == State::ready);
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipScale && r.f.requestDirect(qt) == kPianoDpuFlipShown);
  }
  {   // The firmware's scaler at another ratio than 1:1: not ours to put back, so never taken.
    Rig r;
    scaledRig(r);
    r.dpu.regs[kMdp + kPipes[1].base + scaler::kStepX] = 0x180000;
    FakeSurface a(0x8c3000000ull, desktopBytes(kDesktops[2]));
    auto qa = scaledRequest(r, &a, kDesktops[2]);
    const auto writes = r.dpu.writes.size();
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipScale && r.dpu.writes.size() == writes && !a.refs);
  }
  std::puts("PianoDpu scaled scanout: composed and back, flushes without an answer, a word that does not read back");
}

static void testScaledDirectCursor()
{
  using R = PianoDpuCursorResult;
  for (const auto size : kDesktops) {
    Rig r;
    scaledRig(r);
    FakeSurface a(0x8c3000000ull, desktopBytes(size)), b(0x8d3000000ull, desktopBytes(size)), glyph(testram::kWindowStretch + 0x6000000, 65536);
    auto qa = scaledRequest(r, &a, size), qb = scaledRequest(r, &b, size), shadow = directRequest(r, nullptr);
    qa.activeSlots = qa.changedSlots = qb.activeSlots = qb.changedSlots = 3;
    auto show = cursorReq(&glyph, 1577);
    CHECK(r.f.requestDirect(qa, &show) == kPianoDpuFlipShown && show.result == R::shown && r.f.cursorVisible());
    checkCursorStage(r, true);
    checkScaledPipes(r, a, size);
    // The pointer alone: its own pipe's flush, over the frame that stays.
    for (int32_t x = 1590; x < 1610; x += 4) {
      auto move = cursorReq(&glyph, x, 101);
      const auto flushes = r.dpu.flushWrites;
      CHECK(r.f.requestCursor(move, x % 8 == 0) == R::shown && move.moved && r.dpu.flushWrites == flushes + 1);
      CHECK(r.dpu.writes.back().second == overlay::kCursorFlush || !r.dpu.pendingFlush);
      CHECK(r.dpu.act(overlay::kCursorPipe, kOutXy) == move.y * 65536u + move.x && a.lease.references == 1);
    }
    auto move = cursorReq(&glyph, 40, 60);
    CHECK(r.f.requestDirect(qb, &move) == kPianoDpuFlipShown && b.lease.references == 1 && !a.lease.references);
    checkScaledPipes(r, b, size);
    PianoDpuFlipRequest keep{};
    CHECK(r.f.keepDirect(keep) == kPianoDpuFlipShown && r.f.requestCursor(show) == R::shown);   // over a kept one too
    CHECK(r.f.requestDirect(qa, &move) == kPianoDpuFlipShown);
    // The return keeps it up as over the native desktop; the packed desktop has it in its pixels and takes it down.
    CHECK(r.f.requestDirect(shadow, nullptr, true) == kPianoDpuFlipShown && r.f.cursorVisible());
    PianoDpuFlipRequest packed{};
    packed.size = sizeof packed;
    packed.version = kPianoDpuScaleVersion;
    packed.width = size.width;
    packed.height = size.height;
    packed.rowBytes = overlay::scaledStride(size);
    CHECK(r.f.requestScale(packed, false) == kPianoDpuFlipShown && !r.f.cursorVisible());
    CHECK(r.f.requestCursor(show) == R::scaled);
    CHECK(r.f.requestDirect(qa, &show) == kPianoDpuFlipShown && show.result == R::shown && r.f.cursorVisible());
    checkScaledPipes(r, a, size);
    // Another block's word: the plane is refused with the check that failed.
    r.dpu.regs[kMdp + kPipes[1].base + scaler::kStepX] ^= 0x100;
    r.f.routeChanged();
    auto foreign = cursorReq(&glyph, 300, 300);
    CHECK(r.f.requestCursor(foreign) == R::route && foreign.routeReason == pianoDpuRouteReason(PianoDpuRouteCheck::pipeQseed, 1));
  }
  std::puts("PianoDpu scaled scanout: the hardware pointer over it, alone and with a frame, kept, returned and refused");
}

// WindowServer's desktop changes its size, and a surface with no room for tiles comes as rows: every order of the four kinds of frame,
// one flush each, and no word of the one before left in the pipes.
static void testScaledTilesAndRows()
{
  unsigned changes = 0;
  for (const auto size : kDesktops)
    for (unsigned order = 0; order < 16; ++order) {
      Rig r;
      scaledRig(r, order & 1);
      FakeSurface surface[2][2] = {{{0x8c3000000ull, 12800ull * 2136}, {0x8d3000000ull, kUbwcBytes}},
                                   {{0x8e3000000ull, 36ull << 20}, {0x8f3000000ull, 36ull << 20}}};
      for (unsigned step = 0; step < 6; ++step) {
        const unsigned kind = step % 2 ? order >> 2 : order & 3;   // bit 0: tiles, bit 1: scaled
        const bool tiles = kind & 1, scaled = kind & 2;
        auto &a = surface[scaled][tiles];
        gDesktopTiles = tiles;
        auto q = scaled ? scaledRequest(r, &a, size) : tiles ? directTiles(r, a) : directRequest(r, &a);
        const auto flushes = r.dpu.flushWrites;
        const uint32_t got = r.f.requestDirect(q);
        if (step && (order >> 2) == (order & 3)) {
          CHECK(got == kPianoDpuFlipStale);   // the one surface of that kind is on the panel
          break;
        }
        CHECK(got == kPianoDpuFlipShown && r.dpu.flushWrites == flushes + 1 && r.f.current.ubwc == tiles && r.f.current.scale.scaled() == scaled);
        ++changes;
        if (scaled) {
          checkScaledPipes(r, a, size);
        } else {
          for (unsigned side = 0; side < 2; ++side) {
            const auto &p = r.f.path.pipe[side];
            CHECK(r.dpu.act(side, kOpMode) == ((p.opMode & ~1u) | (tiles ? 1u : 0u)) && r.dpu.act(side, kSrcXy) == side * 1600 &&
                  r.dpu.act(side, kSrcSize) == (2136u << 16 | 1600u) && (r.dpu.act(side, scaler::kMode) & 1u) == (order & 1));
          }
        }
        if (!tiles)
          for (unsigned side = 0; side < 2; ++side) {
            const auto &p = r.f.path.pipe[side];
            CHECK(r.dpu.act(side, kSrc2Addr) == p.addr2 && r.dpu.act(side, kYStride1) == p.ystride1 && r.dpu.act(side, kUbwcStatic) == p.ubwcStatic &&
                  r.dpu.rd(kMdp + kPipes[side].base + kFetchConfig) == p.fetchConfig);
          }
      }
      auto shadow = directRequest(r, nullptr);
      CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && scansSplash(r) && !windowLeases(r) && !r.f.current.ubwc && !r.f.scalerStaged);
    }
  // A tile the decoder refuses: the frame is held for its copy, as at the panel's own size, and the next one is offered again.
  gDesktopTiles = true;
  for (const auto size : kDesktops) {
    Rig r;
    scaledRig(r);
    FakeSurface a(0x8c3000000ull, desktopBytes(size));
    auto qa = scaledRequest(r, &a, size), shadow = directRequest(r, nullptr);
    r.dpu.ubwcErrorPipe = kMdp + kPipes[1].base;
    r.dpu.ubwcErrorBits = 4;
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipIndeterminate && a.lease.references == 1 && r.f.st.decodeErrors == 1);
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && scansSplash(r) && !a.lease.references);
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipShown);
    checkScaledPipes(r, a, size);
    // The pixel extension's bit does not hold beside the decoder's: the frame is not taken for shown.
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown);
    r.hw.observeRead = [&](uint64_t reg, uint32_t val) {
      return reg == kMdp + kPipes[0].base + kOpMode && (r.dpu.act(0, kOpMode) & 1u) ? val & ~(1u << 31) : val;
    };
    CHECK(r.f.requestDirect(qa) == kPianoDpuFlipIndeterminate && a.lease.references == 1);
    r.hw.observeRead = nullptr;
    CHECK(r.f.requestDirect(shadow) == kPianoDpuFlipShown && !a.lease.references);
  }
  gDesktopTiles = false;
  std::printf("PianoDpu scaled scanout: %u changes between rows and tiles, the panel's size and the four others; decode errors\n", changes);
}

int main(int argc, char **argv)
{
  testram::bind();   // the probed PA domain, before any page is offered to a window
  if (argc > 1 && !std::strcmp(argv[1], "hash")) {   // the BGRA session's register-write hash (compared against main's sources)
    std::printf("bgra-session-writes %016llx\nnative-session-writes %016llx\n", (unsigned long long)bgraSessionHash(),
                (unsigned long long)nativeSessionHash());
    return failures != 0;
  }
  testTables();
  testSlotClockWrap();
  testPlan();
  testEnable();
  testBankOn();
  testStartup();
  testService();
  testClean();
  testCleanGeneration();
  testCleanRecycledSurface();
  testBackingChangesDuringClean();
  testVariants();
  testSafety();
  testRecovery();
  testRecoveryOwnership();
  testIrq();
  testFullStill();
  testSlowVsyncIrq();
  testSharedPrepare();
  testCheckSurface();
  testCadence();
  testFlipRing();
  testPresentTiming();
  testLatchTimer();
  testDirectEdge();
  testRgbScaler();
  testScaledChoices();
  testNativeWrites();
  for (const bool tiles : {false, true}) {
    gDesktopTiles = tiles;
    std::printf("the scaled desktops as %s:\n", tiles ? "tiles" : "rows");
    testScaledDirect();
    testScaledDirectRates();
    testScaledDirectReturns();
    testScaledDirectCursor();
  }
  gDesktopTiles = false;
  testScaledTilesAndRows();
  testDirectScanout();
  testRecoveryDirectVictim();
  testDirectLeaseHandoff();
  testDirectKept();
  testDirectTimeoutAndReset();
  testDirectFirstEviction();
  testDirectMappingCache();
  testDirectCleanOnce();
  testDirectCacheHeldRejection();
  testModeQuarantineHoldsScanout();
  testFaultCostsItsFrame();
  testCursorFault();
  testFaultUnderShownFrame();
  testPanelFaultGuards();
  testDirectFaultOwnership();
  testDirectFailedFrame();
  testDirectLeaseEnds();
  testDirectRefusedBeforeFlush();
  testDirectCursorReadback();
  testDirectLostStore();
  testDirectReturnStaysOpen();
  testDirectReturnFault();
  testDirectHeldLease();
  testDirectSyncLost();
  testSharedBankPrimaryRecovery();
  testWindowInvalidation();
  testDirectCursor();
  testCursorGeometry();
  testCursorPositionOnly();
  testCursorFrameOrder();
  testCursorRefusals();
  testRecoveryCursor();
  testTcr2Tbi();
  testCursorRouteReasons();
  testYuvCursorRoute();
  testLiveUbwcAlias();
  testDirectDisplayOff();
  testUbwcLease();
  testUbwcAdmission();
  testUbwcProgram();
  testUbwcDecoder();
  testUbwcRecovery();
  testUbwcCursorAndStatus();
  testUbwcAfterScaling();
  testUbwcAfterVideo();
  testVideoFlip();
  std::puts("PianoDpu UBWC: linear write trace, plane admission, split fetch, linear restoration and fail-soft recovery");
  testCursorRouteEpoch();
  testCursorReads();
  testCursorRouteHealth();
  testCursorLifecycle();
  testCursorUnconfirmedRetirement();
  testCursorJoinedDrag();
  if (failures) {
    std::printf("%d failures\n", failures);
    return 1;
  }
  std::printf("PianoDpu B1b host tests: all passed\n");
  return 0;
}
