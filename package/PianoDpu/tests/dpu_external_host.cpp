// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 drivers/soc/display/Sm8750Dpu/tests/external_host.cpp
// Copyright (c) 2026, Leo Zhang. All rights reserved.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -O1 -I.. dpu_external_host.cpp -o /tmp/dpu_external_host && /tmp/dpu_external_host
// Host test of the DisplayPort output (DpuExternal.h, DpuExternalDma.h) on a model of what it drives:
//   - CTL1, its mixers, MERGE_3D, INTF0 and the DMA pipes have shadow and latched registers; a block latches at a frame's start when its
//     flush bit is set; the timing engine starts and stops at a frame's end; CTL_SW_RESET takes a while;
//   - each frame is put together from the latched registers alone: which mixer has a column, which pipe is staged there, where that pipe
//     fetches it, through the SMMU's TLB and the tables as DRAM holds them (only what was cleaned). A hole, an idle pipe, sizes that do
//     not add up and a fault are recorded;
//   - the surfaces are not contiguous: a pixel from the wrong place has another physical address;
//   - every store outside the output's own blocks is recorded.
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include "DpuExternal.h"
#include "RamModel.h"

using namespace pianodpu;
using namespace pianodpu::external;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

struct Memory {
  std::vector<uint64_t> cpu, dram;
  uint64_t pa;
  Memory(uint64_t at, size_t bytes) : cpu(bytes / 8, 0x5a5a5a5a5a5a5a5aull), dram(bytes / 8, 0xa5a5a5a5a5a5a5a5ull), pa(at) {}
  bool contains(const void *p) const { return p >= cpu.data() && p < cpu.data() + cpu.size(); }
  void clean(const void *p, size_t n)
  {
    const size_t at = size_t(static_cast<const uint64_t *>(p) - cpu.data());
    for (size_t i = at / 8 * 8; i < (at + n / 8 + 7) / 8 * 8 && i < cpu.size(); ++i) dram[i] = cpu[i];
  }
};

struct FakeSurface {
  std::vector<uint64_t> pages;
  uint64_t length, generation = 7;
  uint32_t cacheMode = flip::kSurfaceWriteCombined;
  unsigned cookies = 0;
  bool unmappable = false;
  FakeSurface(uint64_t pa, uint64_t bytes) : length(bytes)
  {
    for (uint64_t i = 0; i * 4096 < bytes; ++i) pages.push_back(pa + (i ^ 1) * 4096);   // not contiguous
  }
};

struct Display {
  std::map<uint64_t, uint32_t> regs, latched;
  std::map<uint32_t, uint64_t> tlb;
  std::map<uint32_t, uint32_t> smmu;
  std::vector<uint64_t> foreign;    // stores to a block that is not the output's
  std::vector<std::pair<uint64_t, uint32_t>> stores;
  Memory root{testram::kWindowStretch + 0x1000000, smmu::kTableBytes}, leaves{testram::kWindowStretch + 0x2000000, kDmaTableBytes};
  uint32_t flush1 = 0, frames1 = 0, status = 0, en = 0;
  unsigned resetReads = 0, syncs = 0, lostSyncs = 0;   // lostSyncs: the next ones do not end, and what they should end stays in the TLB
  bool running = false, stuck = false, ignoreFlush = false, underrun1 = false, syncing = false;
  uint32_t badPage = 0, across = 0, down = 0;   // the picture's size, from INTF0
  std::set<std::string> problems;
  std::map<std::pair<uint32_t, uint32_t>, uint64_t> shown, pointer;   // the base's and the cursor's pixels: physical addresses, 0 black
  static constexpr uint64_t kC = kMdp + kCtlBase + kCtlStride, kI = kMdp + kIntfBase;
  static constexpr uint32_t kCb = 0x82000;

  static bool own(uint64_t pa)
  {
    const auto in = [&](uint64_t base, uint64_t bytes) { return pa >= kMdp + base && pa < kMdp + base + bytes; };
    return in(kCtlBase + kCtlStride, kCtlStride) || in(kLmBase + 4 * kLmStride, 2 * kLmStride) || in(kMerge3dBase[2], 0x10) ||
           in(kDscBase + 2 * kDscStride, kDscStride) || in(kIntfBase, kIntfStride) || in(0x24000, 0x344) || in(0x26000, 0x344) ||
           in(0x28000, 0x344) || pa == kMdp + kTopDpPhyIntfSel || pa == kMdp + flip::kTopIntrClear || ubwc::isMdssWord(pa);
  }
  uint32_t rd(uint64_t pa)
  {
    if (pa == kC + kCtlFlush) return flush1;
    if (pa == kC + kCtlSwReset) return resetReads ? (--resetReads, 1u) : 0u;
    if (pa == kI + kIntfStatus) return running;
    if (pa == kI + kIntfFrameCount) return frames1;
    if (pa == kMdp + kTopIntrStatus) return status;
    auto it = regs.find(pa);
    return it == regs.end() ? 0 : it->second;
  }
  void wr(uint64_t pa, uint32_t v)
  {
    stores.emplace_back(pa, v);
    if (!own(pa)) foreign.push_back(pa);
    if (pa == kC + kCtlFlush) flush1 |= v;
    else if (pa == kC + kCtlSwReset) {
      resetReads = 2;
      flush1 = 0;
    } else if (pa == kC + kCtlStart) {
      if (!running) latch();
    } else if (pa == kMdp + flip::kTopIntrClear) {
      status &= ~v;
    } else {
      regs[pa] = v;
      for (unsigned i : {4u, 5u})
        if (pa == pipe(i, kUbwcError)) regs[pa] = 0;
    }
  }
  uint32_t now(uint64_t pa) const
  {
    auto it = latched.find(pa);
    return it == latched.end() ? 0 : it->second;
  }
  void take(uint64_t from, uint64_t bytes)
  {
    for (auto it = regs.lower_bound(from); it != regs.end() && it->first < from + bytes; ++it) latched[it->first] = it->second;
  }
  void latch()
  {
    for (const Pipe &p : kPipes)
      if (flush1 >> p.flushBit & 1u) take(kMdp + p.base, 0x344);
    for (unsigned m = 0; m < kLmCount; ++m)
      if (flush1 >> kLmFlushBit[m] & 1u) take(kMdp + kLmBase + kLmStride * m, 0x400);
    if (flush1 >> 17 & 1u) take(kC, 0x200);
    if (flush1 >> 23 & 1u)
      for (unsigned i = 0; i < 4; ++i)
        if (regs[kC + kCtlMerge3dFlush] >> i & 1u) take(kMdp + kMerge3dBase[i], 0x10);
    if (flush1 >> 31 & 1u && regs[kC + kCtlIntfFlush] & 1u) take(kI, 0x300);
    flush1 = 0;
  }
  // The TLB still translates to one of s's pages.
  bool reaches(const FakeSurface &s) const
  {
    return std::any_of(tlb.begin(), tlb.end(), [&](auto &e) { return std::count(s.pages.begin(), s.pages.end(), e.second); });
  }
  void wrong(const char *what) { problems.insert(what); }
  void fault(uint32_t iova)
  {
    uint32_t &fsr = smmu[kCb + smmu::kFsr];
    fsr |= fsr & smmu::kFsrFaults ? 1u << 31 : 1u << 1;
    smmu[kCb + smmu::kFarLo] = iova;
  }
  uint64_t fetchAt(uint32_t iova)
  {
    if (iova >> 12 != badPage) {
      auto hit = tlb.find(iova >> 12);
      if (hit != tlb.end()) return hit->second | (iova & 0xfff);
      SmmuBank b{};
      b.tcr = smmu::kTcrS1;
      b.ttbr0lo = uint32_t(root.pa);
      b.ttbr0hi = uint32_t(root.pa >> 32);
      const Walk w = walk(b, iova, [&](uint64_t pa) -> uint64_t {
        for (const Memory *m : {&root, &leaves})
          if (pa >= m->pa && pa < m->pa + m->dram.size() * 8) return m->dram[(pa - m->pa) / 8];
        return 0;
      });
      if (w.ok) {
        tlb[iova >> 12] = w.pa & ~0xfffull;
        return w.pa;
      }
    }
    fault(iova);
    wrong("a fetch faulted");
    return UINT64_MAX;
  }
  // The pixel a pipe has at column x (of the mixers it is staged in) and row y; false outside of it.
  bool pixel(unsigned id, uint32_t x, uint32_t y, uint64_t *pa)
  {
    const Pipe &p = kPipes[4 + id];
    const uint64_t b = kMdp + p.base;
    const uint32_t size = now(b + kOutSize), at = now(b + kOutXy), source = now(b + kSrcXy);
    if ((at & 0xffffu) + (size & 0xffffu) > across || (at >> 16) + (size >> 16) > down) wrong("a pipe past the picture");
    if (x - (at & 0xffffu) >= (size & 0xffffu) || y - (at >> 16) >= size >> 16) return false;
    if (!(now(kC + kCtlPipeActive) >> p.activeBit & now(kC + kCtlFetchActive) >> p.activeBit & 1u)) wrong("an idle pipe is staged");
    if (now(b + kSrcSize) != size || now(b + kPixExt[0] + 8) != size) wrong("a pipe scales");
    *pa = 0;
    if (now(b + kSrcFormat) & kSolidFill) return true;
    const uint32_t sx = x - (at & 0xffffu) + (source & 0xffffu), sy = y - (at >> 16) + (source >> 16), start = now(b + kSrc0Addr);
    const bool tiles = (now(b + kSrcFormat) & flip::kFormatFrameMask) == flip::kFormatUbwc;
    for (const Word &w : tiles ? kUbwcWords : kLinearWords)
      if (now(b + w.offset) != w.value) wrong("a pipe set for the other kind of rows");
    if (bool(now(b + kOpMode) & flip::kOpBwcEnable) != tiles) wrong("the decoder does not fit the rows");
    if (tiles) {
      for (const auto &w : ubwc::kMdssWords)
        if (rd(kMdss + w.offset) != w.value) wrong("MDSS top is set for other tiles");
      fetchAt(now(b + kSrc2Addr) + sy / 4 * now(b + kYStride1) + sx / 16);
      *pa = fetchAt(start + sy / 4 * 4 * (now(b + kYStride0) & 0xffffu) + sx / 16 * 256);
    } else {
      *pa = fetchAt(start + sy * (now(b + kYStride0) & 0xffffu) + sx * 4);
    }
    return true;
  }
  void scan()
  {
    const uint32_t across_ = now(kI + kIntfActHctl), htotal = now(kI + kIntfHsyncCtl) >> 16;
    const uint32_t width = ((across_ >> 16) - (across_ & 0xffffu) + 1) * (1 + (now(kI + kIntfConfig2) & 1)),
                   height = (now(kI + kIntfActVEnd) - now(kI + kIntfActVStart) + 1) / htotal;
    across = width;
    down = height;
    if (now(kC + kCtlIntfActive) != 1 || now(kC + kCtlTop) != 0xf0000000u) wrong("CTL1 does not drive INTF0 in video mode");
    if ((now(kI + kIntfConfig2) & ~(external::kConfig2Wide | external::kConfig2DataHctl | external::kConfig2Compressed)) ||
        (now(kI + kIntfConfig2) & (external::kConfig2Wide | external::kConfig2DataHctl)) !=
            (external::kConfig2Wide | external::kConfig2DataHctl))
      wrong("INTF0 does not send two pixels a clock");
    std::vector<unsigned> mixers;
    for (unsigned m = 0; m < kLmCount; ++m)
      if (now(kC + kCtlLayerActive) >> m & 1u) mixers.push_back(m);
    if (mixers.empty() || mixers.size() > 2 || (now(kI + kIntfMux) & 0xfu) != mixers[0]) return wrong("INTF0 has no mixer");
    const unsigned pair = mixers[0] / 2;
    const bool two = mixers.size() == 2, dsc = now(kI + kIntfConfig2) >> 12 & 1, merges = two && !dsc;
    if (two && mixers[1] != mixers[0] + 1) wrong("the mixers are no pair");
    if (now(kMdp + kMerge3dBase[pair] + kMerge3dMode) != (merges ? 3u : 0u) ||
        now(kC + kCtlMerge3dActive) != (merges ? 1u << pair : 0u))
      wrong("MERGE_3D does not fit the mixers");
    if (now(kC + kCtlDscActive) != (dsc ? 0x30u : 0u) || (dsc && !two)) wrong("the encoders do not fit the picture");
    const uint32_t part = width / unsigned(mixers.size());
    shown.clear();
    pointer.clear();
    for (unsigned i = 0; i < mixers.size(); ++i) {
      const uint64_t lm = kMdp + kLmBase + kLmStride * mixers[i];
      if (now(lm + kLmOutSize) != (height << 16 | part) || now(lm + kLmOpMode) != (i ? 1u << 31 : 0u)) wrong("a mixer's part of the picture");
      std::set<uint32_t> xs{i * part, i * part + part - 1, i * part + part / 2}, ys{0, height - 1, height / 2};
      const uint64_t arrow = kMdp + kPipes[kCursorPipe].base;
      if (now(arrow + kOutSize))
        for (uint32_t edge : {0u, (now(arrow + kOutSize) & 0xffffu) - 1})
          if (const uint32_t x = (now(arrow + kOutXy) & 0xffffu) + edge; x / part == i) {
            xs.insert(x);
            ys.insert(now(arrow + kOutXy) >> 16);
          }
      for (uint32_t x : xs)
        for (uint32_t y : ys)
          for (unsigned stage = 0; stage < kLmStages; ++stage) {
            const uint32_t sources = now(lm + lmStage(stage) + kLmFgSrcSel);
            for (uint32_t s : {sources & 0xffu, sources >> 8 & 0xffu}) {
              if (s == 0xc0) continue;
              if (s > 5) {
                wrong("a stage names no DMA pipe");
                continue;
              }
              uint64_t pa;
              if (!pixel(s, x, y, &pa)) continue;
              auto &into = stage ? pointer : shown;
              if (into.count({x, y})) wrong("two pipes on one pixel");
              into[{x, y}] = pa;
            }
          }
      for (uint32_t x : xs)
        for (uint32_t y : ys)
          if (!shown.count({x, y})) wrong("a hole in the picture");
    }
  }
  void frame1()   // INTF0's frame start
  {
    const bool on = regs[kI + kIntfEn] & 1u;
    if (running && !on && !stuck) running = false;
    if (!running && !on) return;
    running = true;
    ++frames1;
    if (!ignoreFlush) latch();
    status |= external::kVsync;
    if (underrun1) status |= kUnderrun;
    underrun1 = false;
    scan();
  }
};

struct Hw {
  Display &d;
  uint64_t now = 1000, period = 16667, next = 5000;
  uint32_t sticky = 0;
  unsigned armed = 0, irqs = 0, live = 0, wholeCleans = 0, rangeCleans = 0, walks = 0, tlbDepth = 0;
  bool client = false, cleanFails = false;
  std::vector<std::string> notes{};

  void advance(uint64_t us)
  {
    const uint64_t target = now + us;
    while (next <= target) {
      now = next;
      next += period;
      d.frame1();
      if (const uint32_t mine = d.status & d.en) {
        d.status &= ~mine;
        sticky |= mine;
        ++irqs;
      }
    }
    now = target;
  }
  uint32_t rd(uint64_t pa) { return d.rd(pa); }
  void wr(uint64_t pa, uint32_t v) { d.wr(pa, v); }
  void barrier() {}
  uint32_t smmuRd(uint32_t off)
  {
    if (off == Display::kCb + smmu::kTlbStatus) return d.syncing;
    auto it = d.smmu.find(off);
    return it == d.smmu.end() ? 0 : it->second;
  }
  void smmuWr(uint32_t off, uint32_t v)
  {
    CHECK(tlbDepth == 1);
    if (off == Display::kCb + smmu::kFsr) d.smmu[off] &= ~v;
    else if (off == Display::kCb + smmu::kTlbSync) {
      ++d.syncs;
      d.syncing = d.lostSyncs != 0;
      d.lostSyncs -= d.syncing;
    } else if (off == Display::kCb + smmu::kTlbiAll) {
      if (!d.lostSyncs) d.tlb.clear();
    }
    else CHECK(!"a bank register that is the panel's");
  }
  void smmuWr64(uint32_t off, uint64_t v)
  {
    CHECK(tlbDepth == 1 && off == Display::kCb + smmu::kTlbival);
    if (!d.lostSyncs) d.tlb.erase(uint32_t(v & 0xfffff));
  }
  void clean(const void *p, size_t n) { (d.root.contains(p) ? d.root : d.leaves).clean(p, n); }
  uint64_t nowUs() { return now; }
  void delayUs(uint32_t us) { advance(us); }
  void sleepMs(uint32_t ms) { advance(uint64_t(ms) * 1000); }
  void enable(uint32_t bits) { d.en = bits | (client ? external::kVsync : 0); }
  bool vsyncClient() { return client; }
  template <class F> void withTlbLock(F f) { ++tlbDepth; f(); --tlbDepth; }
  void vsyncArm() { armed = irqs; }
  bool waitVsync(uint32_t us)
  {
    for (uint32_t i = 0; i < us; i += 100) {
      advance(100);
      if (irqs == armed) continue;
      armed = irqs;
      return true;
    }
    return false;
  }
  bool irqLive() { return true; }
  void irqMiss() { CHECK(!"a lost interrupt"); }
  void irqDelivered() {}
  uint32_t takeIrqBits() { return std::exchange(sticky, 0u); }
  uint64_t surfaceLength(const PianoDpuFlipRequest &r) { return static_cast<FakeSurface *>(r.surface)->length; }
  bool surfaceMap(const PianoDpuFlipRequest &r, uint64_t *pages, unsigned max, unsigned *count, void **cookie, const char **why, bool)
  {
    auto *s = static_cast<FakeSurface *>(r.surface);
    if (s->unmappable || s->pages.size() > max) {
      *why = "test";
      return false;
    }
    std::copy(s->pages.begin(), s->pages.end(), pages);
    *count = unsigned(s->pages.size());
    *cookie = s;
    ++s->cookies;
    ++live;
    return true;
  }
  void surfaceRelease(void *cookie)
  {
    auto *s = static_cast<FakeSurface *>(cookie);
    --live;
    if (!--s->cookies) CHECK(!d.reaches(*s));   // its pages are the system's again
  }
  uint32_t surfaceCacheMode(void *cookie) { return static_cast<FakeSurface *>(cookie)->cacheMode; }
  uint64_t surfaceWimgGeneration(void *cookie) { return static_cast<FakeSurface *>(cookie)->generation; }
  flip::CleanPages surfaceAttributes(const uint64_t *, unsigned count)
  {
    ++walks;
    return {count, 0, 0};
  }
  bool surfaceCleanPhysical(const uint64_t *, uint64_t offset, uint64_t bytes, uint64_t window)
  {
    CHECK(offset + bytes <= window);
    ++(offset ? rangeCleans : wholeCleans);
    return !cleanFails;
  }
  void note(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
  {
    char text[256];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    notes.push_back(text);
  }
};

struct Rig {
  Display dpu;
  Hw hw{dpu};
  Output<Hw> out{hw};
  smmu::Tables tables{dpu.root.cpu.data(), dpu.root.pa, smmu::Stage::s1};
  smmu::BankPlan bank;
  Windows windows;
  std::vector<uint64_t> list = std::vector<uint64_t>(kSurfaces.slotPages());
  static constexpr uint64_t kGuard = testram::kWindowStretch + 0x3000000;
  Rig()
  {
    bank.cb = Display::kCb;
    bank.bank = 2;
    const auto clean = [this](const void *p, size_t n) { hw.clean(p, n); };
    smmu::buildTables(tables, clean);
    CHECK(windows.reserve(tables, dpu.leaves.cpu.data(), dpu.leaves.pa, clean));
    CHECK(!windows.reserve(tables, dpu.leaves.cpu.data(), dpu.leaves.pa, clean));
    CHECK(dpu.root.cpu == dpu.root.dram && dpu.leaves.cpu == dpu.leaves.dram && empty());
    out.pages = list.data();
  }
  bool start(const Timing &t)
  {
    hw.period = uint64_t(t.htotal()) * t.vtotal() * 1000 / t.pixelKhz;
    return out.start(t, windows, bank, kGuard);
  }
  bool empty() const
  {
    return std::all_of(dpu.leaves.dram.begin(), dpu.leaves.dram.end(), [](uint64_t d) { return !d; });
  }
  void run(unsigned frames) { hw.advance(frames * hw.period); }
  bool black()
  {
    run(1);
    return !dpu.shown.empty() && std::all_of(dpu.shown.begin(), dpu.shown.end(), [](auto &p) { return !p.second; });
  }
  // Every sampled pixel is s's own at that place.
  bool shows(const FakeSurface &s, uint32_t stride)
  {
    run(1);
    if (dpu.shown.empty()) return false;
    for (auto &[at, pa] : dpu.shown) {
      const uint64_t off = uint64_t(at.second) * stride + at.first * 4;
      if (pa != s.pages[off / 4096] + off % 4096) return false;
    }
    return true;
  }
};

constexpr Timing k1440p60{2560, 48, 32, 80, 1440, 3, 5, 33, 241500, false, true};      // CVT-RB
constexpr Timing k2160p60{3840, 48, 32, 80, 2160, 3, 5, 54, 533250, false, true};      // CVT-RB
constexpr Timing k1440p144{2560, 8, 32, 40, 1440, 89, 8, 6, 586586, false, true};      // CVT-RB2
constexpr Timing k1080p60{1920, 88, 44, 148, 1080, 4, 5, 36, 148500, false, false};    // CTA-861
constexpr Timing k1366{1366, 70, 143, 213, 768, 3, 3, 24, 85500, false, false};        // DMT: an odd half
static_assert(mixers(k1440p60) == 1 && mixers(k1080p60) == 1 && mixers(k1366) == 1);
static_assert(mixers(k2160p60) == 2 && mixers(k1440p144) == 2);
static_assert(mixers({5120, 48, 32, 80, 2880, 3, 5, 80, 939000, false, true}) == 2);
static_assert(mixers({7680, 48, 32, 80, 4320, 3, 5, 80, 2000000, false, true}) == 0);

static PianoDpuExternalRequest frame(FakeSurface *s, const Timing &t, uint32_t row)
{
  PianoDpuExternalRequest r{};
  r.flip.size = sizeof r;
  r.flip.version = kPianoDpuExternalVersion;
  r.flip.surface = s;
  r.flip.memory = s;
  r.flip.rowBytes = row;
  r.flip.width = t.width;
  r.flip.height = t.height;
  r.flip.format = flip::kFourccBgra;
  r.producerComplete = true;
  return r;
}
static PianoDpuExternalCursor arrowAt(FakeSurface *s, int32_t x, int32_t y)
{
  PianoDpuExternalCursor c;
  c.op = s ? PianoDpuExternalCursorOp::show : PianoDpuExternalCursorOp::hide;
  c.format = flip::kFourccBgra;
  c.surface = c.memory = s;
  c.rowBytes = 256;
  c.width = c.height = c.glyphW = c.glyphH = 64;
  c.x = x;
  c.y = y;
  return c;
}

static void testMode(const Timing &t, unsigned count)
{
  Rig p;
  const uint32_t stride = (t.width * 4 + 63) & ~63u;
  const uint64_t base = testram::kWindowStretch + 0x10000000;
  FakeSurface a(base, uint64_t(stride) * t.height), b(base + 0x8000000, uint64_t(stride) * t.height), arrow(base + 0x10000000, 64 * 256);
  auto q = frame(&a, t, stride);
  CHECK(p.out.request(q) == kPianoDpuFlipPaused);   // no output yet: the caller keeps the frame
  CHECK(p.start(t) && p.out.layout.mixers == mixers(t, false));
  CHECK(p.black() && p.dpu.frames1 && p.empty() && !p.start(t));
  // INTF0's timing is the sink's, in pairs of pixels: blanking halved as a whole, full raster kept for MSA and TU.
  const auto word = [&](uint32_t off) { return p.dpu.now(Display::kI + off); };
  const uint32_t left = (t.htotal() - t.width) / 2, htotal = left + t.width / 2, vtotal = t.vtotal(), above = vtotal - t.height;
  const uint32_t across = (htotal - 1) << 16 | left, first = above * htotal + left;
  CHECK(word(kIntfHsyncCtl) == (htotal << 16 | t.hsync / 2) && word(kIntfVsyncPeriod) == vtotal * htotal);
  CHECK(word(kIntfVsyncWidth) == t.vsync * htotal && word(kIntfPolarity) == (t.vsyncLow ? 2u : 0u));
  CHECK(word(kIntfActHctl) == across && word(kIntfActVStart) == first && word(kIntfActVEnd) == first + t.height * htotal - 1);
  CHECK(word(kIntfDispVEnd) == vtotal * htotal - 1 && word(kIntfConfig2) == (kConfig2DataHctl | kConfig2Wide));
  CHECK(!(word(kIntfConfig) >> 31));   // no vertical front porch remains for programmable fetch

  CHECK(p.out.request(q) == kPianoDpuFlipShown && q.flip.flushMask && p.shows(a, stride));
  CHECK(p.hw.wholeCleans == 1 && p.hw.walks == 1);
  CHECK(p.out.request(q) == kPianoDpuFlipShown && !q.flip.flushMask && p.hw.wholeCleans == 1);   // the same again: nothing to do
  q = frame(&b, t, stride);
  q.cursor = arrowAt(&arrow, int32_t(t.width) / 2 - 20, 100);   // across the seam of two mixers
  CHECK(p.out.request(q) == kPianoDpuFlipShown && p.shows(b, stride));
  CHECK((p.dpu.pointer[{t.width / 2 - 20, 100}] == arrow.pages[0] && p.dpu.pointer[{t.width / 2 + 43, 100}] == arrow.pages[0] + 63 * 4));
  // The pointer alone, off the right edge, then away.
  auto c = frame(nullptr, t, 0);
  c.keepBase = true;
  c.cursor = arrowAt(&arrow, int32_t(t.width) - 10, int32_t(t.height) - 10);
  CHECK(p.out.request(c) == kPianoDpuFlipShown && c.flip.flushMask == 1u << 24 && p.shows(b, stride));
  CHECK((p.dpu.pointer[{t.width - 10, t.height - 10}] == arrow.pages[0] && p.dpu.pointer[{t.width - 1, t.height - 10}] == arrow.pages[0] + 36));
  c.cursor = arrowAt(nullptr, 0, 0);
  CHECK(p.out.request(c) == kPianoDpuFlipShown && p.shows(b, stride) && p.dpu.pointer.empty());
  // A pointer larger than the pipe takes: the picture is shown without, for there is no copy to draw it into.
  q = frame(&a, t, stride);
  q.cursor = arrowAt(&arrow, 100, 100);
  q.cursor.width = kCursorMax + 1;
  CHECK(p.out.request(q) == kPianoDpuFlipShown && q.cursor.result == kPianoDpuFlipSize && p.shows(a, stride) && p.dpu.pointer.empty());
  q = frame(&b, t, stride);
  CHECK(p.out.request(q) == kPianoDpuFlipShown);
  // A picture smaller than the output is refused; the one shown stays.
  FakeSurface small(base + 0x18000000, 640 * 4 * 480);
  q = frame(&small, t, 640 * 4);
  q.flip.width = 640;
  q.flip.height = 480;
  CHECK(p.out.request(q) == kPianoDpuFlipSize && p.shows(b, stride));
  // Compressed, then plain rows again.
  const uint32_t tileRow = (stride + 255) & ~255u;
  const uint64_t metaBytes = 0x40000, dataBytes = (uint64_t(tileRow) * ((t.height + 15) & ~15u) + 4095) & ~4095ull;
  FakeSurface tiles(base + 0x20000000, metaBytes + dataBytes);
  const auto compressed = [&] {
    q = frame(&tiles, t, tileRow);
    q.flip.planes = 2;
    q.flip.offset = metaBytes;
    q.compressed = true;
    q.plane = {0, 256, flip::kQcomCompressed, metaBytes, dataBytes, 0};
    CHECK(p.out.request(q) == kPianoDpuFlipShown);
    p.run(2);
    CHECK((p.dpu.shown[{0, 0}] == tiles.pages[0x40]));
  };
  compressed();
  q = frame(&a, t, stride);
  CHECK(p.out.request(q) == kPianoDpuFlipShown && p.shows(a, stride));
  q.flip.surface = q.flip.memory = nullptr;   // nothing to show: black
  CHECK(p.out.request(q) == kPianoDpuFlipShown && p.black());
  q = frame(&a, t, stride);
  CHECK(p.out.request(q) == kPianoDpuFlipShown && p.shows(a, stride));
  CHECK(!p.out.st.underruns && !p.out.st.smmuFaults && !p.out.st.latchTimeouts && p.out.st.compressed == 1);

  compressed();
  CHECK(p.out.stop() && p.start(t) && p.black());
  compressed();   // the path is new: nothing of it is taken for granted

  // Unplugged with a picture on it: nothing is fetched from a window that is gone.
  CHECK(!p.empty() && p.out.stop() && p.empty() && !p.hw.live);
  const uint32_t frames = p.dpu.frames1;
  p.run(3);
  CHECK(p.dpu.frames1 == frames && !p.dpu.running && !p.dpu.en);
  CHECK(p.out.request(q) == kPianoDpuFlipPaused && p.out.stop());
  // Back in another mode.
  const Timing &next = count == 2 ? k1080p60 : k2160p60;
  FakeSurface d(base + 0x28000000, uint64_t(next.width) * 4 * next.height);
  CHECK(p.start(next) && p.black());
  q = frame(&d, next, next.width * 4);
  CHECK(p.out.request(q) == kPianoDpuFlipShown && p.shows(d, next.width * 4));
  CHECK(p.out.stop() && p.empty() && p.dpu.foreign.empty());   // no block of the panel's was written
  for (const std::string &w : p.dpu.problems) std::printf("FAIL %ux%u: %s\n", t.width, t.height, w.c_str());
  failures += int(p.dpu.problems.size());
}

// A compressed picture takes the third DSC block, never the panel's two, and the next plain one is started as if there had been none.
static void testCompressed()
{
  const Timing &base = k2160p60;
  Timing t = base;
  t.dsc = DscConfig{.slices = 2, .versionMinor = 2, .lineBufDepth = 9, .blockPred = true, .width = 3840, .height = 2160,
                    .sliceWidth = 1920, .sliceHeight = 108, .initialDecDelay = 1216, .scaleIncrementInterval = 4257,
                    .scaleDecrementInterval = 26, .nflBpgOffset = 230, .sliceBpgOffset = 68, .finalOffset = 4336};
  Rig p;
  const uint32_t stride = (t.width * 4 + 63) & ~63u;
  const uint64_t at = testram::kWindowStretch + 0x10000000;
  FakeSurface a(at, uint64_t(stride) * t.height);
  auto q = frame(&a, t, stride);
  CHECK(p.start(t) && p.out.layout.mixers == 2 && p.out.layout.dsc.slices == 2);
  CHECK(p.black() && p.out.request(q) == kPianoDpuFlipShown && p.shows(a, stride));
  const auto word = [&](uint32_t off) { return p.dpu.now(Display::kI + off); };
  const uint32_t left = (base.htotal() - base.width) / 2;
  CHECK(word(kIntfConfig2) == (kConfig2DataHctl | kConfig2Wide | kConfig2Compressed));
  CHECK(word(kIntfActDataHctl) == ((left + 639u) << 16 | left) && word(kIntfDataHctl) == ((left + 639u) << 16 | left));
  CHECK(p.dpu.now(Display::kC + kCtlDscActive) == dpdsc::kEncoders && p.dpu.now(Display::kC + kCtlPeriphFlush) == 1u);
  CHECK(p.out.stop());
  const uint64_t block = kMdp + kDscBase + 2 * kDscStride;
  std::map<uint64_t, uint32_t> last;
  for (const auto &[pa, value] : p.dpu.stores)
    if (pa >= kMdp + kDscBase && pa < kMdp + kDscBase + kDscCount * kDscStride) {
      CHECK(pa >= block && pa < block + kDscStride);
      last[pa] = value;
    }
  for (unsigned i = 0; i < 2; ++i) {
    CHECK(last.at(block + kDscCtl[i]) == dpdsc::kNoPingpong);
    CHECK(!last.at(block + kDscCtl[i] + dpdsc::kCfg));
    CHECK(!last.at(block + kDscEnc[i] + dpdsc::kMainConf));
  }
  CHECK(p.dpu.regs[kMdp + kCtlBase + kCtlStride + kCtlDscActive] == 0);
  // Plain again: the path is started as if there had been no compression.
  CHECK(p.start(base) && p.black());
  CHECK(!p.out.layout.dsc.slices && p.out.layout.mixers == 2);
  CHECK(p.dpu.now(Display::kI + kIntfConfig2) == (kConfig2DataHctl | kConfig2Wide));
  CHECK(p.out.stop() && p.dpu.foreign.empty());
  for (const std::string &w : p.dpu.problems) std::printf("FAIL compressed: %s\n", w.c_str());
  failures += int(p.dpu.problems.size());
}

// 5120x2880 at 60 Hz over the wide bus: INTF0 counts pairs of pixels, blanking halved as a whole.
static void testWideBus5k()
{
  constexpr Timing wide{5120, 48, 32, 80, 2880, 3, 5, 80, 939000, false, true};
  static_assert(mixers(wide, false) == 2 && mixers(wide, true) == 2);
  struct Rec {
    std::map<uint64_t, uint32_t> regs;
    uint32_t rd(uint64_t pa) const
    {
      auto it = regs.find(pa);
      return it == regs.end() ? 0 : it->second;
    }
    void wr(uint64_t pa, uint32_t v) { regs[pa] = v; }
  } rec;
  programTiming(rec, wide, {});
  const uint32_t left = (wide.htotal() - wide.width) / 2, htotal = left + wide.width / 2;
  CHECK(rec.rd(intf(kIntfHsyncCtl)) == (htotal << 16 | wide.hsync / 2));
  CHECK(rec.rd(intf(kIntfVsyncPeriod)) == wide.vtotal() * htotal);
  CHECK(rec.rd(intf(kIntfConfig2)) == (kConfig2DataHctl | kConfig2Wide));
  CHECK(rec.rd(intf(kIntfDispVEnd)) == wide.vtotal() * htotal - 1);
  CHECK(rec.rd(intf(kIntfActVEnd)) == (wide.vtotal() - wide.height) * htotal + left + wide.height * htotal - 1);
}

static void testTrouble()
{
  const Timing &t = k1440p60;
  Rig p;
  const uint64_t base = testram::kWindowStretch + 0x10000000, bytes = uint64_t(t.width) * 4 * t.height;
  FakeSurface a(base, bytes), b(base + 0x8000000, bytes), c(base + 0x10000000, bytes);
  CHECK(p.start(t));
  auto q = frame(&a, t, t.width * 4);
  CHECK(p.out.request(q) == kPianoDpuFlipShown);
  // An underrun is counted once and the picture stays.
  p.dpu.underrun1 = true;
  p.run(1);
  p.out.watch();
  p.out.watch();
  CHECK(p.out.st.underruns == 1 && p.shows(a, t.width * 4));
  // So does a fault in one of its windows. The panel's is the panel's.
  p.dpu.tlb.clear();
  p.dpu.badPage = kSurfaces.iova(0) >> 12;
  p.run(1);
  p.out.watch();
  CHECK(p.out.st.smmuFaults == 1 && p.dpu.problems.count("a fetch faulted"));
  p.dpu.badPage = 0;
  p.run(1);
  p.out.watch();
  p.dpu.fault(smmu::slotIova(1));
  p.out.watch();
  CHECK(p.out.st.smmuFaults == 1 && (p.dpu.smmu[Display::kCb + smmu::kFsr] & smmu::kFsrFaults));
  p.dpu.smmu.clear();
  p.dpu.problems.clear();
  // A flush that does not latch refuses that frame. Its window is not used again before one latches, and then it is what is shown.
  p.dpu.ignoreFlush = true;
  q = frame(&b, t, t.width * 4);
  CHECK(p.out.request(q) == kPianoDpuFlipLatch && p.out.st.latchTimeouts == 1);
  q = frame(&c, t, t.width * 4);
  CHECK(p.out.request(q) == kPianoDpuFlipLatch && a.cookies == 1 && b.cookies == 1 && c.cookies == 1);
  FakeSurface e(base + 0x18000000, bytes), f(base + 0x20000000, bytes);
  q = frame(&e, t, t.width * 4);
  CHECK(p.out.request(q) == kPianoDpuFlipLatch);
  q = frame(&f, t, t.width * 4);
  CHECK(p.out.request(q) == kPianoDpuFlipSlots && a.cookies && b.cookies && c.cookies && e.cookies && !f.cookies);
  p.dpu.ignoreFlush = false;
  p.run(1);
  CHECK(p.shows(e, t.width * 4) && p.out.request(q) == kPianoDpuFlipShown && p.shows(f, t.width * 4) && p.dpu.problems.empty());
  // Memory that cannot be wired, a clean that fails, a producer that may still write.
  FakeSurface bad(base + 0x28000000, bytes);
  bad.unmappable = true;
  q = frame(&bad, t, t.width * 4);
  CHECK(p.out.request(q) == kPianoDpuFlipMemory && p.shows(f, t.width * 4));
  p.hw.cleanFails = true;
  q = frame(&a, t, t.width * 4);
  CHECK(p.out.request(q) == kPianoDpuFlipClean && p.shows(f, t.width * 4));
  p.hw.cleanFails = false;
  q.producerComplete = false;
  const unsigned before = p.hw.wholeCleans;
  CHECK(p.out.request(q) == kPianoDpuFlipShown && p.out.request(q) == kPianoDpuFlipShown && p.hw.wholeCleans == before + 2);
  // Somebody else counts the vsync: the enable is not taken from them.
  p.hw.client = true;
  q = frame(&b, t, t.width * 4);
  CHECK(p.out.request(q) == kPianoDpuFlipShown && (p.dpu.en & external::kVsync));
  p.hw.client = false;
  // A timing engine that does not stop is told, and the windows go all the same.
  p.dpu.stuck = true;
  CHECK(!p.out.stop() && p.empty() && !p.hw.live && !p.out.running());
  // Without tables of its own there is no output.
  Rig bare;
  Windows none;
  CHECK(!bare.out.start(t, none, bare.bank, Rig::kGuard) && !bare.dpu.frames1);
}

// The TLB does not answer. No surface is released while the display may still reach it (Hw::surfaceRelease checks each release): its
// window is out of use, the picture stays, and the next request that wants a window after the TLB answers again puts all of it right.
static void testUnanswered()
{
  constexpr unsigned kNever = ~0u;
  const Timing &t = k1440p60;
  const uint32_t row = t.width * 4;
  const uint64_t base = testram::kWindowStretch + 0x10000000, bytes = uint64_t(row) * t.height;
  std::vector<FakeSurface> s;
  for (unsigned i = 0; i < 6; ++i) s.emplace_back(base + i * 0x2000000ull, bytes);
  const auto show = [&](Rig &p, FakeSurface &f) {
    auto q = frame(&f, t, row);
    return p.out.request(q);
  };
  const auto notes = [](const Rig &p) {
    return std::count_if(p.hw.notes.begin(), p.hw.notes.end(), [](auto &n) { return n.find("keeping its pin") != n.npos; });
  };
  {   // a window makes room
    Rig p;
    CHECK(p.start(t));
    for (unsigned i = 0; i < 2 * kSurfaceSlots; ++i)   // twice: a new window empties the TLB, a known one leaves the others' entries
      CHECK(show(p, s[i % kSurfaceSlots]) == kPianoDpuFlipShown && p.shows(s[i % kSurfaceSlots], row));
    p.dpu.lostSyncs = kNever;
    CHECK(show(p, s[4]) == kPianoDpuFlipMemory && s[0].cookies == 1 && p.dpu.reaches(s[0]) && !s[4].cookies && p.shows(s[3], row));
    // Offered again at each vsync: every window but the one shown goes out of use, each told once, and nothing is released.
    for (unsigned i = 0; i < 6; ++i) CHECK(show(p, s[4]) == (i < 2 ? kPianoDpuFlipMemory : kPianoDpuFlipSlots));
    CHECK(p.hw.live == 4 && notes(p) == 3 && p.shows(s[3], row) && show(p, s[3]) == kPianoDpuFlipShown);
    CHECK(show(p, s[0]) == kPianoDpuFlipSlots);   // a window out of use shows nothing, its own surface neither
    p.dpu.lostSyncs = 0;
    CHECK(show(p, s[4]) == kPianoDpuFlipShown && p.shows(s[4], row) && p.hw.live == 2 && !s[0].cookies && !s[1].cookies && !s[2].cookies);
    CHECK(show(p, s[0]) == kPianoDpuFlipShown && p.shows(s[0], row));
    CHECK(p.out.stop() && p.empty() && !p.hw.live && p.dpu.problems.empty());
  }
  {   // a new window
    Rig p;
    CHECK(p.start(t) && show(p, s[0]) == kPianoDpuFlipShown);
    p.dpu.lostSyncs = 1;   // the map's; the cleanup's is answered
    CHECK(show(p, s[1]) == kPianoDpuFlipMemory && !p.dpu.lostSyncs && !s[1].cookies && p.hw.live == 1 && !notes(p));
    p.dpu.lostSyncs = 2;   // the cleanup's too
    CHECK(show(p, s[1]) == kPianoDpuFlipMemory && !p.dpu.lostSyncs && s[1].cookies == 1 && p.hw.live == 2 && notes(p) == 1);
    const uint64_t *leaf = p.windows.l3(kSurfaces, 1);
    CHECK(std::all_of(leaf, leaf + kSurfaces.slotPages(), [](uint64_t d) { return !d; }) && p.shows(s[0], row));
    CHECK(show(p, s[1]) == kPianoDpuFlipShown && p.shows(s[1], row) && s[1].cookies == 1 && p.hw.live == 2);
    CHECK(p.out.stop() && p.empty() && !p.hw.live && p.dpu.problems.empty());
  }
  {   // the pointer's windows: the picture is shown without it until then
    Rig p;
    std::vector<FakeSurface> arrows;
    for (unsigned i = 0; i < kCursorSlots + 2; ++i) arrows.emplace_back(base + 0x10000000 + i * 0x10000ull, 64 * 256);
    auto q = frame(&s[0], t, row);
    const auto point = [&](FakeSurface &a) {
      q.cursor = arrowAt(&a, 100, 100);
      return p.out.request(q) == kPianoDpuFlipShown ? q.cursor.result : ~0u;
    };
    CHECK(p.start(t));
    CHECK(p.out.request(q) == kPianoDpuFlipShown);
    p.dpu.lostSyncs = 2;
    CHECK(point(arrows[0]) == kPianoDpuFlipMemory && arrows[0].cookies == 1 && p.shows(s[0], row) && p.dpu.pointer.empty());
    for (unsigned i = 0; i < kCursorSlots; ++i) {
      CHECK(point(arrows[i]) == kPianoDpuFlipShown && arrows[i].cookies == 1);
      p.run(1);
    }
    p.dpu.lostSyncs = 1;
    CHECK(point(arrows[kCursorSlots]) == kPianoDpuFlipMemory && arrows[0].cookies == 1 && p.dpu.reaches(arrows[0]));
    CHECK(!arrows[kCursorSlots].cookies && p.shows(s[0], row) && p.dpu.pointer.empty());
    CHECK(point(arrows[kCursorSlots + 1]) == kPianoDpuFlipShown && !arrows[0].cookies && p.shows(s[0], row));
    CHECK((p.dpu.pointer[{100, 100}] == arrows[kCursorSlots + 1].pages[0]));
    CHECK(p.out.stop() && p.empty() && !p.hw.live && p.dpu.problems.empty());
  }
  {   // unplugged, or the display's sleep: the pins outlive the output, and the next picture after it is back lets them go
    Rig p;
    CHECK(p.start(t) && show(p, s[0]) == kPianoDpuFlipShown && show(p, s[1]) == kPianoDpuFlipShown);
    p.run(1);
    p.dpu.lostSyncs = kNever;
    CHECK(p.out.stop() && !p.out.running() && p.empty() && s[0].cookies == 1 && s[1].cookies == 1);
    CHECK(show(p, s[0]) == kPianoDpuFlipPaused);
    CHECK(p.start(t) && p.black() && p.hw.live == 2);
    CHECK(show(p, s[2]) == kPianoDpuFlipMemory && p.black() && s[2].cookies == 1);
    p.dpu.lostSyncs = 0;
    CHECK(show(p, s[0]) == kPianoDpuFlipShown && p.shows(s[0], row) && s[0].cookies == 1 && p.hw.live == 1);
    // Again, and the TLB answers by the second unplug.
    p.dpu.lostSyncs = kNever;
    CHECK(p.out.stop() && s[0].cookies == 1 && p.start(t));
    p.dpu.lostSyncs = 0;
    CHECK(p.out.stop() && p.empty() && !p.hw.live && p.dpu.problems.empty());
  }
}

static void testWindows()
{
  Display d;
  Hw hw{d};
  smmu::Tables tables{d.root.cpu.data(), d.root.pa, smmu::Stage::s1};
  const auto clean = [&](const void *p, size_t n) { hw.clean(p, n); };
  smmu::buildTables(tables, clean);
  const auto before = d.root.cpu;
  Windows w;
  CHECK(!w.reserve(tables, d.leaves.cpu.data(), d.root.pa, clean) && !w.reserve(tables, d.leaves.cpu.data(), d.leaves.pa + 1, clean));
  CHECK(!w.reserve(tables, d.leaves.cpu.data(), testram::kWindowEnd - 4096, clean) && d.root.cpu == before);
  CHECK(w.reserve(tables, d.leaves.cpu.data(), d.leaves.pa, clean));
  unsigned changed = 0;
  for (size_t i = 0; i < before.size(); ++i) changed += before[i] != d.root.cpu[i];
  CHECK(changed == kDmaTables);
  CHECK(externalIova(kSurfaces.base) && externalIova(kCursors.end() - 1) && !externalIova(kCursors.end()) && !externalIova(smmu::kWindowBase));
}

int main()
{
  testram::bind();
  testWindows();
  testMode(k1080p60, 1);
  testMode(k1440p60, 1);
  testMode(k2160p60, 2);
  testMode(k1440p144, 2);
  testMode(k1366, 1);
  testCompressed();
  testWideBus5k();
  testTrouble();
  testUnanswered();
  std::printf(failures ? "%d FAILED\n" : "dpu_external_host: pass\n", failures);
  return failures != 0;
}
