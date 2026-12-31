// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 drivers/soc/display/Sm8750Dpu/{DpuOutput.h,
// DpuCursor.h,DpuUbwc.h,DpuFlip.h}
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// The DisplayPort output: CTL1, LM4 and LM5 behind a MERGE_3D, DMA0 and DMA1 for the picture, DMA2 for the cursor, INTF0 to the
// DisplayPort controller. No DSPP, no DSC, one pixel a clock. It shares the panel's translation and TOP's interrupt enables, nothing
// else: its frames have their own lock, latch and vsync. It starts black, then shows what is flipped to it. A fault or an underrun is
// counted and cleared and the frame stays (Linux arm_smmu_context_fault, dpu_encoder_underrun_callback).
// Registers, their order and their values: Linux drm/msm/disp/dpu1 dpu_encoder_phys_vid.c, dpu_encoder.c
// (dpu_encoder_helper_phys_cleanup), dpu_hw_intf.c, dpu_hw_ctl.c, dpu_hw_lm.c, dpu_hw_merge3d.c, dpu_hw_top.c, dpu_hw_sspp.c,
// dpu_plane.c, dpu_crtc.c, catalog/dpu_12_0_sm8750.h.
//
// Hw, besides what DpuFlip.h asks of its own (rd, wr, barrier, smmuRd, smmuWr, smmuWr64, clean, nowUs, delayUs, sleepMs, surface*,
// note, vsyncArm, waitVsync, irqLive, irqMiss, irqDelivered, takeIrqBits), all of them this output's:
//   void enable(uint32_t bits)    this output's part of TOP INTR_EN
//   bool vsyncClient()            somebody else has the vsync enabled and takes its status
//   void withTlbLock(f)           one invalidation or fault acknowledgement of the shared bank at a time
#pragma once
#include "DpuFlip.h"
#include "DpuDpDsc.h"
#include "../include/PianoDpuOutput.h"

namespace pianodpu::external {

constexpr unsigned kCtl = 1, kIntf = 0, kFirstMixer = 4, kMerge = kFirstMixer / 2;
constexpr unsigned kPipe[2] = {4, 5}, kCursorPipe = 6;   // kPipes: DMA0, DMA1; DMA2
constexpr uint32_t kVsync = 1u << kIntrIntfVsync[kIntf], kUnderrun = 1u << kIntrIntfUnderrun[kIntf];
constexpr uint32_t kFormat = 0x000236ffu;            // linear BGRA8888, its alpha not used
constexpr uint32_t kCursorFormat = 0x000237ffu;      // ... with per-pixel alpha (SRCC3_EN)
constexpr uint32_t kSolidFill = 1u << 22;            // SRC_FORMAT: the constant color, nothing fetched
constexpr uint32_t kLinearUnpack = 0x03020001u;      // B, G, R, A
constexpr uint32_t kPixelExtOverride = 1u << 31;     // SRC_OP_MODE: MDSS_MDP_OP_PE_OVERRIDE
constexpr uint32_t kPixExt[3] = {0x100, 0x110, 0x120};  // SSPP_SW_PIX_EXT C0, C1/C2, C3
constexpr uint32_t kOpaque = 0x100, kOpaqueAlpha = 0x03ff0000u;   // BLEND_OP and CONST_ALPHA
// Straight alpha (DRM_MODE_BLEND_COVERAGE): FG_ALPHA = FG_PIXEL, BG_ALPHA = FG_PIXEL inverted, COLOR_OUT3.
constexpr uint32_t kCoverage = 0x40000602u;
constexpr unsigned kCursorStage = 6;
constexpr uint32_t kNoSource = 0xc0c0u;
constexpr uint32_t kRightMixer = 1u << 31;           // LM_OP_MODE
constexpr uint32_t kMergeRows = 3;                   // MERGE_3D_MODE: on, BLEND_3D_H_ROW_INT
constexpr uint32_t kFlushCtl = 1u << 17, kFlushDsc = 1u << 22, kFlushMerge3d = 1u << 23, kFlushPeriph = 1u << 30,
                   kFlushIntf = 1u << 31;
constexpr uint32_t kDpPhySelect = 1u | 2u << 3 | 1u << 6 | 2u << 9;   // INTF0 to PHY0, INTF1 to PHY1, and back
constexpr uint32_t kFetchLines = 24;                 // catalog intf_0 prog_fetch_lines_worst_case
constexpr uint32_t kConfigActive = 1u << 29 | 1u << 30, kConfigFetch = 1u << 31;
constexpr uint32_t kConfig2Wide = 1u << 0, kConfig2DataHctl = 1u << 4, kConfig2Compressed = 1u << 12;
constexpr uint32_t kPanelFormat8 = 0x213f, kUnderflowColor = 0xff;
constexpr uint32_t kLatchMs = 84;                    // dpu_encoder.c KICKOFF_TIMEOUT_MS
constexpr uint32_t kCursorAlign = 16, kCursorMax = 512;

struct Word {
  uint32_t offset, value;
};
// What a pipe fetches plain rows with and what compressed ones: Linux dpu_hw_setup_format_impl, dpu_setup_cdp (tiled: all of it) and
// the QoS tables sm8750_perf_data / sc7180_qos_linear, _macrotile.
constexpr Word kLinearWords[] = {{kUnpack, kLinearUnpack}, {kUbwcStatic, 0}, {kFetchConfig, 0x87},
                                 {kCdpCntl, 0x9}, {kCreqLut0, 0x22335777}, {kCreqLut1, 0x00112222}};
constexpr Word kUbwcWords[] = {{kUnpack, flip::kTileUnpack}, {kUbwcStatic, flip::kUbwcStaticRgb}, {kFetchConfig, flip::kFetchConfigUbwc},
                               {kCdpCntl, 0xf}, {kCreqLut0, 0x44556677}, {kCreqLut1, 0x00112233}};

constexpr uint64_t ctl(uint32_t off) { return kMdp + kCtlBase + kCtlStride * kCtl + off; }
constexpr uint64_t intf(uint32_t off) { return kMdp + kIntfBase + kIntfStride * kIntf + off; }
constexpr uint64_t mixer(unsigned m, uint32_t off) { return kMdp + kLmBase + kLmStride * (kFirstMixer + m) + off; }
constexpr uint64_t merge3d(uint32_t off) { return kMdp + kMerge3dBase[kMerge] + off; }
constexpr uint64_t pipe(unsigned i, uint32_t off) { return kMdp + kPipes[i].base + off; }

struct Layout {
  Timing timing{};
  unsigned mixers = 0;
  DscConfig dsc{};
  constexpr uint32_t part() const { return timing.width / mixers; }
  constexpr uint32_t mixerFlush() const
  {
    return kFlushCtl | 1u << kLmFlushBit[kFirstMixer] | (mixers == 2 ? 1u << kLmFlushBit[kFirstMixer + 1] : 0u);
  }
  constexpr uint32_t pipeBits(unsigned Pipe::*bit) const
  {
    return 1u << kPipes[kPipe[0]].*bit | (mixers == 2 ? 1u << kPipes[kPipe[1]].*bit : 0u);
  }
  constexpr uint32_t pathFlush() const
  {
    return mixerFlush() | (dsc.slices ? kFlushDsc | kFlushPeriph : 0u) | kFlushMerge3d | kFlushIntf | pipeBits(&Pipe::flushBit);
  }
};

template <class Hw>
void programTiming(Hw &hw, const Timing &t, const DscConfig &dsc)
{
  // INTF0 counts pairs of pixels, and Linux gives DP's front porches to the back ones. The blanking is halved as a whole: a line of
  // DMT's 1366x768, whose sync is 143 pixels, would lose a pair otherwise.
  const uint32_t left = (t.htotal() - t.width) / 2, htotal = left + t.width / 2;
  const uint32_t vtotal = t.vtotal(), above = vtotal - t.height;
  const uint32_t across = (htotal - 1) << 16 | left, first = above * htotal + left;
  hw.wr(intf(kIntfHsyncCtl), htotal << 16 | t.hsync / 2);
  hw.wr(intf(kIntfVsyncPeriod), vtotal * htotal);
  hw.wr(intf(kIntfVsyncWidth), t.vsync * htotal);
  hw.wr(intf(kIntfDispHctl), across);
  hw.wr(intf(kIntfDispVStart), first);
  hw.wr(intf(kIntfDispVEnd), vtotal * htotal - 1);
  hw.wr(intf(kIntfActHctl), across);
  hw.wr(intf(kIntfActVStart), first);
  hw.wr(intf(kIntfActVEnd), first + t.height * htotal - 1);
  hw.wr(intf(kIntfBorder), 0);
  hw.wr(intf(kIntfUnderflowColor), kUnderflowColor);
  hw.wr(intf(kIntfHsyncSkew), 0);
  hw.wr(intf(kIntfPolarity), uint32_t(t.vsyncLow) << 1 | uint32_t(t.hsyncLow));
  hw.wr(intf(kIntfCountEn), 3);
  hw.wr(intf(kIntfPanelFormat), kPanelFormat8);
  const uint32_t data = (left + dsc.lineClocks() - 1) << 16 | left;   // of a compressed line
  hw.wr(intf(kIntfConfig2), kConfig2DataHctl | kConfig2Wide | (dsc.slices ? kConfig2Compressed : 0));
  hw.wr(intf(kIntfDataHctl), dsc.slices ? data : across);
  hw.wr(intf(kIntfActDataHctl), dsc.slices ? data : 0);
  // No vertical front porch remains for programmable fetch.
  hw.wr(intf(kIntfConfig), (hw.rd(intf(kIntfConfig)) & ~kConfigFetch) | kConfigActive);
}

template <class Hw>
void clearMixers(Hw &hw, const Layout &l)
{
  for (unsigned m = 0; m < l.mixers; ++m)
    for (unsigned s = 0; s < kLmStages; ++s) hw.wr(mixer(m, lmStage(s) + kLmFgSrcSel), kNoSource);
}

// A DMA pipe that was not in use: every word but its address, position and size, in Linux's reset values for 8-bit rows.
template <class Hw>
void startPipe(Hw &hw, unsigned i, uint32_t format)
{
  constexpr uint32_t zero[] = {kSrc1Addr, kSrc2Addr, kSrc3Addr, kYStride1, kMultirect, kConstColor};
  for (uint32_t off : zero) hw.wr(pipe(i, off), 0);
  for (const Word &w : kLinearWords) hw.wr(pipe(i, w.offset), w.value);
  hw.wr(pipe(i, kDangerLut), 0x0003ffff);
  hw.wr(pipe(i, kSafeLut), 0x0000fe00);
  hw.wr(pipe(i, kQosCtrl), 1);
  hw.wr(pipe(i, kSrcFormat), format);
  hw.wr(pipe(i, kOpMode), kPixelExtOverride);
  hw.wr(pipe(i, kUbwcError), flip::kUbwcErrorClear);
  for (uint32_t ext : kPixExt) {
    hw.wr(pipe(i, ext), 0);
    hw.wr(pipe(i, ext + 4), 0);
  }
}

// The path programmed with black on it and its timing engine started. The pixel clock runs.
template <class Hw>
void connect(Hw &hw, const Layout &l)
{
  const uint32_t size = l.timing.height << 16 | l.part(), active = l.pipeBits(&Pipe::activeBit);
  clearMixers(hw, l);
  for (unsigned i = 0; i < l.mixers; ++i) {
    startPipe(hw, kPipe[i], kFormat | kSolidFill);
    for (uint32_t ext : kPixExt) hw.wr(pipe(kPipe[i], ext + 8), size);
    hw.wr(pipe(kPipe[i], kSrcSize), size);
    hw.wr(pipe(kPipe[i], kSrcXy), i * l.part());
    hw.wr(pipe(kPipe[i], kOutSize), size);
    hw.wr(pipe(kPipe[i], kOutXy), i * l.part());
    hw.wr(mixer(i, kLmOutSize), size);
    hw.wr(mixer(i, kLmOpMode), i ? kRightMixer : 0);
    hw.wr(mixer(i, kLmBgSrcSel), kNoSource);
    hw.wr(mixer(i, kLmBorder0), 0);
    hw.wr(mixer(i, kLmBorder1), 0);
    hw.wr(mixer(i, lmStage(0) + kLmConstAlpha), kOpaqueAlpha);
    hw.wr(mixer(i, lmStage(0) + kLmBlendOp), kOpaque);
    // Both mixers of a pair are staged alike: each draws its half of the picture's columns.
    hw.wr(mixer(i, lmStage(0) + kLmFgSrcSel),
          l.mixers == 2 ? kPipes[kPipe[0]].id | kPipes[kPipe[1]].id << 8 : 0xc000u | kPipes[kPipe[0]].id);
  }
  hw.wr(kMdp + kTopDpPhyIntfSel, kDpPhySelect);
  programTiming(hw, l.timing, l.dsc);
  hw.wr(intf(kIntfMux), (hw.rd(intf(kIntfMux)) & ~0xfu) | kFirstMixer);   // the first mixer's PINGPONG
  const bool merges = l.mixers == 2 && !l.dsc.slices;
  hw.wr(merge3d(kMerge3dMode), merges ? kMergeRows : 0);
  if (!merges) hw.wr(merge3d(kMerge3dMux), 0);
  for (unsigned half = 0; l.dsc.slices && half < 2; ++half) dpdsc::start(hw, half, l.dsc, kFirstMixer + half);
  hw.wr(ctl(kCtlTop), 0xf0000000u);
  hw.wr(ctl(kCtlIntfActive), 1u << kIntf);
  hw.wr(ctl(kCtlDscActive), l.dsc.slices ? dpdsc::kEncoders : 0);
  hw.wr(ctl(kCtlMerge3dActive), merges ? 1u << kMerge : 0);
  hw.wr(ctl(kCtlLayerActive), (l.mixers == 2 ? 3u : 1u) << kFirstMixer);
  hw.wr(ctl(kCtlFetchActive), active);
  hw.wr(ctl(kCtlPipeActive), active);
  if (l.dsc.slices) {
    hw.wr(ctl(kCtlDscFlush), dpdsc::kEncoders);
    hw.wr(ctl(kCtlPeriphFlush), 1u << kIntf);   // the controller's picture parameter set with it
  }
  hw.wr(ctl(kCtlMerge3dFlush), 1u << kMerge);
  hw.wr(ctl(kCtlIntfFlush), 1u << kIntf);
  hw.barrier();
  hw.wr(ctl(kCtlFlush), l.pathFlush());
  hw.barrier();
  hw.wr(intf(kIntfEn), 1);
  hw.barrier();
}

// The timing engine stopped at a frame's end, then the path taken apart. False: it did not stop within timeoutMs, or CTL1 stayed in
// reset (DPU_REG_RESET_TIMEOUT_US).
template <class Hw>
bool disconnect(Hw &hw, const Layout &l, uint32_t timeoutMs)
{
  hw.wr(intf(kIntfEn), 0);
  hw.barrier();
  bool stopped = false;
  for (uint32_t ms = 0; !(stopped = !(hw.rd(intf(kIntfStatus)) & 1u)) && ms < timeoutMs; ++ms) hw.sleepMs(1);
  hw.wr(ctl(kCtlSwReset), 1);
  bool reset = false;
  for (uint32_t us = 0; !(reset = !(hw.rd(ctl(kCtlSwReset)) & 1u)) && us < 2000; us += 50) hw.delayUs(50);
  clearMixers(hw, l);
  hw.wr(ctl(kCtlLayerActive), 0);
  hw.wr(ctl(kCtlFetchActive), 0);
  hw.wr(ctl(kCtlPipeActive), 0);
  if (l.dsc.slices) {
    for (unsigned half = 0; half < 2; ++half) dpdsc::stop(hw, half);
    hw.wr(ctl(kCtlDscActive), 0);
    hw.wr(ctl(kCtlDscFlush), dpdsc::kEncoders);
  }
  hw.wr(intf(kIntfMux), hw.rd(intf(kIntfMux)) | 0xfu);
  hw.wr(merge3d(kMerge3dMode), 0);
  hw.wr(merge3d(kMerge3dMux), 0);
  hw.wr(ctl(kCtlMerge3dActive), 0);
  hw.wr(ctl(kCtlIntfActive), 0);
  hw.wr(ctl(kCtlMerge3dFlush), 1u << kMerge);
  hw.wr(ctl(kCtlIntfFlush), 1u << kIntf);
  hw.barrier();
  hw.wr(ctl(kCtlFlush), l.pathFlush());
  hw.wr(ctl(kCtlStart), 1);
  hw.barrier();
  return stopped && reset;
}

// ---------------------------------------------------------------------------------------------------------------- the cursor
struct Glyph {
  bool visible = false;
  uint32_t addr = 0, stride = 0;
  uint16_t srcX = 0, srcY = 0, x = 0, y = 0, w = 0, h = 0;
  constexpr bool operator==(const Glyph &o) const
  {
    return visible == o.visible && (!visible || (addr == o.addr && stride == o.stride && srcX == o.srcX && srcY == o.srcY && x == o.x &&
                                                 y == o.y && w == o.w && h == o.h));
  }
  constexpr uint32_t size() const { return uint32_t(h) << 16 | w; }
};

// The glyph's part of the cursor's surface at iova, clipped to the output.
constexpr Glyph clip(const Timing &t, const PianoDpuExternalCursor &c, uint32_t iova)
{
  const int64_t left = int64_t(c.x) + c.glyphX, top = int64_t(c.y) + c.glyphY, right = left + c.glyphW, bottom = top + c.glyphH;
  const int64_t l = left < 0 ? 0 : left, u = top < 0 ? 0 : top;
  const int64_t r = right > t.width ? t.width : right, b = bottom > t.height ? t.height : bottom;
  if (l >= r || u >= b) return {};
  return {true, iova, uint32_t(c.rowBytes), uint16_t(l - c.x), uint16_t(u - c.y), uint16_t(l), uint16_t(u), uint16_t(r - l), uint16_t(b - u)};
}

constexpr flip::Need checkCursor(const PianoDpuExternalCursor &c)
{
  if (!c.surface || !c.memory) return {kPianoDpuFlipMemory};
  if (c.format != flip::kFourccBgra) return {kPianoDpuFlipFormat};
  if (!c.width || !c.height || c.width > kCursorMax || c.height > kCursorMax || c.glyphX < 0 || c.glyphY < 0 || c.glyphW < 0 ||
      c.glyphH < 0 || uint64_t(c.glyphX) + uint64_t(c.glyphW) > c.width || uint64_t(c.glyphY) + uint64_t(c.glyphH) > c.height)
    return {kPianoDpuFlipSize};
  if (c.rowBytes > 0xffff || c.width > c.rowBytes / 4 || c.rowBytes % kCursorAlign) return {kPianoDpuFlipStride};
  if (c.offset % kCursorAlign) return {kPianoDpuFlipAlign};
  const uint64_t bytes = (c.height - 1) * c.rowBytes + c.width * 4;
  if (c.offset > kCursors.slotBytes || c.offset + bytes > kCursors.slotBytes - smmu::kGuardPages * 4096ull) return {kPianoDpuFlipSize};
  return {kPianoDpuFlipShown, bytes, c.offset};
}

// ---------------------------------------------------------------------------------------------------------------- the engine
struct Stats {
  uint64_t flips = 0, compressed = 0, cursorFlips = 0, maps = 0, underruns = 0, smmuFaults = 0, decodeErrors = 0, latchTimeouts = 0,
           cursorRefused = 0, refused[kPianoDpuFlipResults] = {};
};
constexpr bool told(uint64_t count) { return count <= 8 || count % 1000 == 0; }

// One caller at a time, the output's lock held.
template <class Hw>
class Output {
 public:
  constexpr explicit Output(Hw &h) : hw(h) {}

  Hw &hw;
  Stats st;
  Layout layout;
  uint64_t *pages = nullptr;   // a surface window's entries, the caller's

  bool running() const { return on; }
  uint32_t frames() { return hw.rd(intf(kIntfFrameCount)); }

  // Black at a timing. The bank translates, with the windows' tables under it, and the pixel clock runs.
  bool start(const Timing &t, Windows &w, const smmu::BankPlan &plan, uint64_t guard)
  {
    const unsigned count = mixers(t, t.dsc.slices != 0);
    if (on || !w.ready() || !pages || !guard || !count) return false;
    windows = &w;
    bank = plan;
    guardPa = guard;
    layout = {t, count, t.dsc};
    connect(hw, layout);
    current = programmed = {};
    programmedGlyph = {};
    glyphStarted = false;
    pendingFlush = 0;
    st = {};
    hw.wr(kMdp + flip::kTopIntrClear, hw.vsyncClient() ? kUnderrun : kVsync | kUnderrun);
    hw.takeIrqBits();
    hw.enable(kUnderrun);
    on = true;
    return true;
  }

  // The output down and every window let go; one the TLB does not acknowledge keeps its pin (evict). The pixel clock still runs. False:
  // the timing engine did not stop at a frame's end.
  bool stop()
  {
    if (!on) return true;
    on = false;
    hw.enable(0);
    const bool clean = disconnect(hw, layout, kLatchMs);
    surfaces.shown = surfaces.pending = cursors.shown = cursors.pending = -1;
    for (unsigned i = 0; i < kSurfaceSlots; ++i)
      if (surfaces.slot[i].key) evict(kSurfaces, surfaces, i);
    for (unsigned i = 0; i < kCursorSlots; ++i)
      if (cursors.slot[i].key) evict(kCursors, cursors, i);
    held = 0;
    return clean;
  }

  uint32_t request(PianoDpuExternalRequest &r)
  {
    r.flip.latchUs = r.flip.workUs = r.flip.flushMask = r.flip.latchFrame = 0;
    if (!on) return r.flip.result = kPianoDpuFlipPaused;
    settle();
    const uint64_t t0 = hw.nowUs();
    Picture next = programmed;
    int s = -1;
    if (!r.keepBase) {
      const uint32_t why = prepare(r, next, s);
      if (why != kPianoDpuFlipShown) return refuse(r, why);
      if (next.metaStride && !ubwc::programDecoder(hw, decoderTold)) return refuse(r, kPianoDpuFlipFormat);
    }
    Glyph nextGlyph = programmedGlyph;
    int c = -1;
    r.cursor.result = prepareCursor(r.cursor, nextGlyph, c);
    if (r.cursor.result != kPianoDpuFlipShown) {
      ++st.cursorRefused;
      if (r.keepBase) return refuse(r, r.cursor.result);
      nextGlyph = {};   // nobody draws the cursor into the frame: shown without
    }
    uint32_t mask = pendingFlush;
    if (!r.keepBase && !(next == programmed)) mask |= layout.pipeBits(&Pipe::flushBit);
    const bool restage = nextGlyph.visible != programmedGlyph.visible;
    if (!(nextGlyph == programmedGlyph) || (nextGlyph.visible && r.cursor.op == PianoDpuExternalCursorOp::show))
      mask |= 1u << kPipes[kCursorPipe].flushBit | (restage ? layout.mixerFlush() : 0);
    r.flip.workUs = uint32_t(hw.nowUs() - t0);
    if (mask) {
      if (s >= 0) {
        if (surfaces.pending >= 0) held |= 1u << surfaces.pending;
        surfaces.pending = s;
      }
      if (c >= 0) cursors.pending = c;
      hw.vsyncArm();   // first: an interrupt right after the enable already counts
      if (!hw.vsyncClient()) hw.wr(kMdp + flip::kTopIntrClear, kVsync);
      hw.enable(kUnderrun | kVsync);
      if (!r.keepBase) program(next);
      programCursor(nextGlyph);
      hw.barrier();
      hw.wr(ctl(kCtlFlush), mask);
      hw.barrier();
      pendingFlush = mask;
      r.flip.flushMask = mask;
      const bool latched = waitLatch(mask, r.flip.latchUs);
      hw.enable(kUnderrun);
      watch();
      if (!latched) {   // the windows it names stay: the hardware may still latch it
        if (told(++st.latchTimeouts))
          hw.note("external: a frame did not latch in %u ms (flush %08x, %llu so far)", kLatchMs, hw.rd(ctl(kCtlFlush)),
                  (unsigned long long)st.latchTimeouts);
        return refuse(r, kPianoDpuFlipLatch);
      }
      settle();
      r.flip.latchFrame = frames();
    }
    if (!r.keepBase) {
      ++st.flips;
      st.compressed += next.metaStride != 0;
    }
    if (r.cursor.op != PianoDpuExternalCursorOp::keep && r.cursor.result == kPianoDpuFlipShown) ++st.cursorFlips;
    return r.flip.result = kPianoDpuFlipShown;
  }

  // Faults, underruns and decoder errors told and cleared.
  void watch()
  {
    if (!on) return;
    const uint32_t bits = (hw.rd(kMdp + kTopIntrStatus) | hw.takeIrqBits()) & kUnderrun;
    if (bits) {
      hw.wr(kMdp + flip::kTopIntrClear, bits);
      if (told(++st.underruns)) hw.note("external: underrun (%llu so far): the frame stays", (unsigned long long)st.underruns);
    }
    noteFault();
    if (!current.metaStride) return;
    for (unsigned i = 0; i < layout.mixers; ++i) {
      const uint32_t error = hw.rd(pipe(kPipe[i], kUbwcError)) & ~flip::kUbwcErrorClear;
      if (!error) continue;
      hw.wr(pipe(kPipe[i], kUbwcError), flip::kUbwcErrorClear);
      if (told(++st.decodeErrors))
        hw.note("external: decoder error %08x (%llu so far)", error, (unsigned long long)st.decodeErrors);
    }
  }

 private:
  struct Picture {
    uint32_t base = 0, stride = 0, meta = 0, metaStride = 0;   // base 0: black
    constexpr bool operator==(const Picture &) const = default;
  };
  struct SmmuIo {
    Hw &hw;
    uint32_t rd(uint32_t off) { return hw.smmuRd(off); }
    void wr(uint32_t off, uint32_t v) { hw.smmuWr(off, v); }
    void wr64(uint32_t off, uint64_t v) { hw.smmuWr64(off, v); }
    void barrier() { hw.barrier(); }
    void delayUs(uint32_t us) { hw.delayUs(us); }
    void clean(const void *p, size_t n) { hw.clean(p, n); }
  };

  bool on = false;
  unsigned decoderTold = 0;
  Windows *windows = nullptr;
  smmu::BankPlan bank;
  uint64_t guardPa = 0;
  smmu::SlotsOf<kSurfaceSlots> surfaces;
  smmu::SlotsOf<kCursorSlots> cursors;
  flip::CleanEpoch epochs[kSurfaceSlots];
  uint64_t backing[kSurfaceSlots] = {}, cursorBacking[kCursorSlots] = {};
  Picture current, programmed;   // what the pipes fetch; what their shadow registers hold
  Glyph programmedGlyph;
  bool glyphStarted = false;     // DMA2 has its words
  uint32_t pendingFlush = 0;     // flushed and not seen to latch
  uint32_t held = 0;             // surface slots an earlier flush that was not seen to latch can still reach

  uint32_t refuse(PianoDpuExternalRequest &r, uint32_t why)
  {
    ++st.refused[why];
    return r.flip.result = why;
  }
  // Slot s of a pool unmapped and its surface released. False: the TLB did not acknowledge it, and the pipes could still reach the pages
  // through an old entry. As for the panel's windows (DpuFlip.h evict) the slot then keeps its pin, out of use, until reclaim.
  template <class Slots>
  bool evict(const Pool &pool, Slots &slots, unsigned s)
  {
    smmu::Slot &slot = slots.slot[s];
    bool synced = false;
    hw.withTlbLock([&] {
      SmmuIo io{hw};
      synced = windows->unmap(pool, s, slot.pages, bank, io);
    });
    if (!synced) {
      if (!slot.quarantined)
        hw.note("external: TLB invalidation timed out for %s window %u; keeping its pin", &pool == &kCursors ? "cursor" : "surface", s);
      slot.quarantined = true;
      return false;
    }
    hw.surfaceRelease(slot.cookie);
    slots.clear(s);
    return true;
  }
  // The windows evict had to keep, tried again when a window is wanted. The sync is the whole bank's: one without an answer ends the round.
  template <class Slots>
  void reclaim(const Pool &pool, Slots &slots)
  {
    for (unsigned i = 0; i < pool.slots; ++i)
      if (slots.slot[i].quarantined && !evict(pool, slots, i)) return;
  }
  // The surface into slot s of a pool: wired, listed, mapped. 0 pages: why says.
  template <class Slots>
  uint32_t mapSurface(const Pool &pool, Slots &slots, const PianoDpuFlipRequest &r, unsigned s, uint64_t need, bool cursor)
  {
    unsigned count = 0;
    void *cookie = nullptr;
    const char *why = "?";
    if (!hw.surfaceMap(r, pages, pool.slotPages() - smmu::kGuardPages, &count, &cookie, &why, cursor)) {
      hw.note("external: a %llux%llu surface not mapped: %s", (unsigned long long)r.width, (unsigned long long)r.height, why);
      return kPianoDpuFlipMemory;
    }
    if (uint64_t(count) * kDmaPage < need) {
      hw.surfaceRelease(cookie);
      return kPianoDpuFlipSize;
    }
    slots.take(s, r.surface, r.memory, cookie, count);
    bool mapped = false;
    hw.withTlbLock([&] {
      SmmuIo io{hw};
      mapped = windows->map(pool, s, pages, count, guardPa, bank, io, &why);
    });
    if (!mapped) {
      hw.note("external: a %llux%llu surface not mapped into window %u: %s", (unsigned long long)r.width, (unsigned long long)r.height, s, why);
      evict(pool, slots, s);
      return kPianoDpuFlipMemory;
    }
    ++st.maps;
    return kPianoDpuFlipShown;
  }

  uint32_t prepare(PianoDpuExternalRequest &r, Picture &next, int &s)
  {
    const PianoDpuFlipRequest &f = r.flip;
    next = {};
    if (!f.surface) return kPianoDpuFlipShown;   // black
    if (!f.memory) return kPianoDpuFlipMemory;
    const flip::Need need = flip::checkSurface(f, kPianoDpuExternalVersion, r.compressed ? &r.plane : nullptr,
                                               {layout.timing.width, layout.timing.height, kSurfaces.slotBytes});
    if (need.result != kPianoDpuFlipShown) return need.result;
    const uint64_t length = hw.surfaceLength(f);
    if (need.offset > length || need.bytes > length - need.offset) return kPianoDpuFlipSize;
    for (unsigned i = 0; i < kSurfaceSlots; ++i)
      if (surfaces.slot[i].key == f.surface && surfaces.slot[i].key2 != f.memory) epochs[i] = {};
    s = surfaces.find(f.surface, f.memory);
    if (s >= 0 && length != backing[s]) return kPianoDpuFlipSize;
    if (s < 0) {
      reclaim(kSurfaces, surfaces);
      s = surfaces.victim(held);
      if (s < 0) return kPianoDpuFlipSlots;
      if (surfaces.slot[s].key && !evict(kSurfaces, surfaces, unsigned(s))) return kPianoDpuFlipMemory;
      const uint32_t why = mapSurface(kSurfaces, surfaces, f, unsigned(s), need.offset + need.bytes, false);
      if (why != kPianoDpuFlipShown) return why;
      backing[s] = length;
      epochs[s] = {};
    }
    if (!cleaned(unsigned(s), need, r.producerComplete)) return kPianoDpuFlipClean;
    const uint32_t at = kSurfaces.iova(unsigned(s));
    next = {at + uint32_t(f.offset), uint32_t(f.rowBytes), r.compressed ? at + uint32_t(r.plane.metaOffset) : 0,
            r.compressed ? uint32_t(r.plane.metaStride) : 0};
    return kPianoDpuFlipShown;
  }
  bool cleaned(unsigned s, const flip::Need &need, bool producerComplete)
  {
    const smmu::Slot &slot = surfaces.slot[s];
    const uint64_t *ptes = windows->l3(kSurfaces, s);
    const uint64_t generation = hw.surfaceWimgGeneration(slot.cookie);   // first: CleanEpoch::prepare
    const auto reason = flip::cleanEligibility(producerComplete, hw.surfaceCacheMode(slot.cookie), generation);
    return epochs[s].prepare(reason, generation, [&] { return hw.surfaceAttributes(ptes, slot.pages).allWriteCombined(); },
                             [&](bool whole) {
                               return hw.surfaceCleanPhysical(ptes, whole ? 0 : need.offset, whole ? backing[s] : need.bytes, kSurfaces.slotBytes);
                             },
                             [&] { hw.barrier(); }).action != flip::CleanEpoch::Action::refused;
  }
  uint32_t prepareCursor(const PianoDpuExternalCursor &c, Glyph &next, int &s)
  {
    if (c.op == PianoDpuExternalCursorOp::keep) return kPianoDpuFlipShown;
    next = {};
    if (c.op == PianoDpuExternalCursorOp::hide) return kPianoDpuFlipShown;
    const flip::Need need = checkCursor(c);
    if (need.result != kPianoDpuFlipShown) return need.result;
    if (!clip(layout.timing, c, 1).visible) return kPianoDpuFlipShown;
    PianoDpuFlipRequest r{};
    r.surface = c.surface;
    r.memory = c.memory;
    r.width = c.width;
    r.height = c.height;
    const uint64_t length = hw.surfaceLength(r);
    if (need.offset > length || need.bytes > length - need.offset) return kPianoDpuFlipSize;
    int at = cursors.find(c.surface, c.memory);
    if (at >= 0 && length != cursorBacking[at]) return kPianoDpuFlipSize;
    if (at < 0) {
      reclaim(kCursors, cursors);
      at = cursors.victim();
      if (at < 0) return kPianoDpuFlipSlots;
      if (cursors.slot[at].key && !evict(kCursors, cursors, unsigned(at))) return kPianoDpuFlipMemory;
      const uint32_t why = mapSurface(kCursors, cursors, r, unsigned(at), need.offset + need.bytes, true);
      if (why != kPianoDpuFlipShown) return why;
      cursorBacking[at] = length;
    }
    if (!hw.surfaceCleanPhysical(windows->l3(kCursors, unsigned(at)), c.offset + uint64_t(c.glyphY) * c.rowBytes,
                                 uint64_t(c.glyphH - 1) * c.rowBytes + uint64_t(c.glyphX + c.glyphW) * 4, kCursors.slotBytes))
      return kPianoDpuFlipClean;
    s = at;
    next = clip(layout.timing, c, kCursors.iova(unsigned(at)) + uint32_t(c.offset));
    return kPianoDpuFlipShown;
  }

  void program(const Picture &p)
  {
    const bool compressed = p.metaStride != 0;
    for (unsigned i = 0; i < layout.mixers; ++i) {
      const unsigned at = kPipe[i];
      if (compressed != (programmed.metaStride != 0)) {
        for (const Word &w : compressed ? kUbwcWords : kLinearWords) hw.wr(pipe(at, w.offset), w.value);
        hw.wr(pipe(at, kOpMode), kPixelExtOverride | (compressed ? flip::kOpBwcEnable : 0));
      }
      hw.wr(pipe(at, kSrc0Addr), p.base);
      hw.wr(pipe(at, kSrc2Addr), p.meta);
      hw.wr(pipe(at, kYStride0), p.stride);
      hw.wr(pipe(at, kYStride1), p.metaStride);
      if (compressed) hw.wr(pipe(at, kUbwcError), flip::kUbwcErrorClear);
      hw.wr(pipe(at, kSrcFormat), compressed ? (kFormat & ~flip::kFormatFrameMask) | flip::kFormatUbwc : p.base ? kFormat : kFormat | kSolidFill);
    }
    programmed = p;
  }
  void programCursor(const Glyph &g)
  {
    const uint32_t bit = 1u << kPipes[kCursorPipe].activeBit;
    if (g.visible) {
      if (!glyphStarted) startPipe(hw, kCursorPipe, kCursorFormat);
      glyphStarted = true;
      hw.wr(pipe(kCursorPipe, kSrc0Addr), g.addr);
      hw.wr(pipe(kCursorPipe, kYStride0), g.stride);
      hw.wr(pipe(kCursorPipe, kSrcSize), g.size());
      for (uint32_t ext : kPixExt) hw.wr(pipe(kCursorPipe, ext + 8), g.size());
      hw.wr(pipe(kCursorPipe, kSrcXy), uint32_t(g.srcY) << 16 | g.srcX);
      hw.wr(pipe(kCursorPipe, kOutSize), g.size());
      hw.wr(pipe(kCursorPipe, kOutXy), uint32_t(g.y) << 16 | g.x);
    }
    if (g.visible != programmedGlyph.visible) {
      for (unsigned m = 0; m < layout.mixers; ++m) {
        hw.wr(mixer(m, lmStage(kCursorStage) + kLmConstAlpha), g.visible ? kOpaqueAlpha : 0);
        hw.wr(mixer(m, lmStage(kCursorStage) + kLmBlendOp), g.visible ? kCoverage : 0);
        hw.wr(mixer(m, lmStage(kCursorStage) + kLmFgSrcSel), g.visible ? 0xc000u | kPipes[kCursorPipe].id : kNoSource);
      }
      const uint32_t active = layout.pipeBits(&Pipe::activeBit) | (g.visible ? bit : 0);
      hw.wr(ctl(kCtlFetchActive), active);
      hw.wr(ctl(kCtlPipeActive), active);
    }
    programmedGlyph = g;
  }

  // The flush bits read back 0 once the frame's start took them.
  bool waitLatch(uint32_t mask, uint32_t &us)
  {
    const uint64_t t0 = hw.nowUs(), limit = uint64_t(kLatchMs) * 1000;
    for (;;) {
      const uint32_t flush = hw.rd(ctl(kCtlFlush));
      const uint64_t dt = hw.nowUs() - t0;
      us = uint32_t(dt);
      if (!(flush & mask)) return true;
      if (dt >= limit) return false;
      const bool live = hw.irqLive();
      if (hw.waitVsync(uint32_t(limit - dt < 10000 ? limit - dt : 10000))) hw.irqDelivered();
      else if (live && (hw.rd(kMdp + kTopIntrStatus) & kVsync)) hw.irqMiss();   // pending with its enable on: the interrupt was lost
    }
  }
  // What was flushed is what the pipes fetch once the flush was taken, also after the wait for it ended.
  void settle()
  {
    if (!pendingFlush || (hw.rd(ctl(kCtlFlush)) & pendingFlush)) return;
    pendingFlush = held = 0;
    current = programmed;
    if (!current.base) surfaces.shown = -1;
    else if (surfaces.pending >= 0) surfaces.shown = surfaces.pending;
    if (!programmedGlyph.visible) cursors.shown = -1;
    else if (cursors.pending >= 0) cursors.shown = cursors.pending;
    surfaces.pending = cursors.pending = -1;
  }
  // Only what faulted in this output's windows: the panel judges its own.
  void noteFault()
  {
    if (!(hw.smmuRd(bank.cb + smmu::kFsr) & smmu::kFsrFaults)) return;
    uint32_t fsr = 0, at = 0, syndrome = 0;
    hw.withTlbLock([&] {
      SmmuIo io{hw};
      fsr = io.rd(bank.cb + smmu::kFsr) & smmu::kFsrFaults;
      at = io.rd(bank.cb + smmu::kFarLo);
      syndrome = io.rd(bank.cb + smmu::kFsynr0);
      if (io.rd(bank.cb + smmu::kFarHi) || !externalIova(at)) fsr = 0;
      if (fsr) smmu::clearFault(io, bank.cb);
    });
    if (fsr && told(++st.smmuFaults))
      hw.note("external: SMMU fault: fsr %08x far %08x fsynr0 %08x (%llu so far): cleared, the frame stays", fsr, at, syndrome,
              (unsigned long long)st.smmuFaults);
  }
};

}  // namespace pianodpu::external
