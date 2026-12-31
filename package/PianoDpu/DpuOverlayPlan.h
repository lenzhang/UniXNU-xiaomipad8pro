// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpuHw.h"
#include "DpuSurvey.h"   // stagedPipe: an LM stage's selector bytes
#include "PianoDpuFlipClient.h"

namespace pianodpu::overlay {

constexpr int32_t kSeam = kPanelWidth / 2;
constexpr unsigned kNoPipe = kPipeCount;
constexpr uint32_t kNoSource = 0xc0c0;
constexpr uint32_t kBaseFetch = (1u << kPipes[0].activeBit) | (1u << kPipes[1].activeBit);
constexpr uint32_t kOpaqueBlend = 0x100, kPremultipliedBlend = 0x600, kFullForegroundAlpha = 0x03ff0000;
constexpr uint32_t kMixerSideMask = 1u << 31;
constexpr uint32_t kVigMaxLineWidth = 8192; // SM8750 catalog
constexpr uint32_t kScaleLimit = 4;

struct Rect {
  int32_t x = 0, y = 0, w = 0, h = 0;
  constexpr bool operator==(const Rect &) const = default;
  constexpr int64_t right() const { return int64_t(x) + w; }
  constexpr int64_t bottom() const { return int64_t(y) + h; }
};
constexpr bool inside(Rect r, uint32_t width, uint32_t height)
{
  return r.x >= 0 && r.y >= 0 && r.w > 0 && r.h > 0 && r.right() <= width && r.bottom() <= height;
}
// Conservative integer/even rectangle policy.
constexpr bool even(Rect r) { return ((r.x | r.y | r.w | r.h) & 1) == 0; }

struct Geometry {
  Rect src, dst;
  uint32_t width = 0, height = 0;  // source plane extent
  bool yuv = false;                // NV12/420v: needs the colour conversion and the scaler of a VIG pipe, never a DMA pipe
};
constexpr bool valid(Geometry g)
{
  return inside(g.src, g.width, g.height) && inside(g.dst, kPanelWidth, kPanelHeight) &&
         g.width <= 8192 && g.height <= 8192 && g.src.w == g.dst.w && g.src.h == g.dst.h &&
         even(g.src) && even(g.dst);
}

struct Topology {
  // A surveyed, exclusive video CTL with LM0/LM1 and VIG0/VIG1 at the same stage in both mixers.
  bool qualified = false;
  unsigned baseStage = 0;  // 0 = background, 1..11 = foreground indices 0..10
};

struct PipeRect {
  unsigned pipe = kNoPipe;
  Rect src, dst;  // dst is in the paired mixer's panel coordinates, including on the right
  bool scaler = false;
  int32_t overlap = 0;  // the columns of src past the pipe's own half, which only the filter reads
  constexpr bool used() const { return pipe < kPipeCount; }
  static constexpr uint32_t word(int32_t high, int32_t low) { return (uint32_t(high) << 16) | uint32_t(low); }
  constexpr uint32_t srcSize() const { return word(src.h, src.w); }
  constexpr uint32_t srcXY() const { return word(src.y, src.x); }
  constexpr uint32_t outSize() const { return word(dst.h, dst.w); }
  constexpr uint32_t outXY() const { return word(dst.y, dst.x); }
};

constexpr bool scaleAxis(uint32_t src, uint32_t dst)
{
  return src && dst && src <= uint64_t(dst) * kScaleLimit && dst <= uint64_t(src) * kScaleLimit;
}

constexpr bool valid(PipeRect r, uint32_t width, uint32_t height)
{
  if (!r.used() || !inside(r.src, width, height) || !inside(r.dst, kPanelWidth, kPanelHeight))
    return false;
  if (!r.scaler)
    return r.src.w == r.dst.w && r.src.h == r.dst.h && even(r.src) && even(r.dst);
  return kPipes[r.pipe].vig && r.src.w <= int32_t(kVigMaxLineWidth) &&
         scaleAxis(uint32_t(r.src.w - r.overlap), uint32_t(r.dst.w)) && scaleAxis(uint32_t(r.src.h), uint32_t(r.dst.h));
}

struct BaseSize {
  uint32_t width = 0, height = 0;
  constexpr bool operator==(const BaseSize &) const = default;
  constexpr bool scaled() const { return width || height; } // empty selects inherited geometry
};

// The bilinear filter takes an output column from the two source columns around it, so the left half's last ones can need the right
// half's first: the left pipe then fetches that column too, or the seam would repeat its own last one. phase and step as scaler::rgb's.
constexpr int32_t seamOverlap(uint32_t src, uint32_t dst)
{
  const uint64_t last = uint64_t(dst - 1) * ((uint64_t(src) << 21) / dst);
  return (last >> 21) + 1 >= src && (last & ((1u << 21) - 1)) ? 1 : 0;
}

// yuv: the video's halves stay on whole chroma samples, without the overlap.
constexpr PipeRect baseRect(unsigned side, BaseSize size = {}, bool yuv = false)
{
  const Rect out{int32_t(side) * kSeam, 0, kSeam, kPanelHeight};
  if (!size.scaled())
    return {side, out, out};
  const int32_t left = int32_t(size.width / 2);
  const int32_t overlap = side || yuv || !left ? 0 : seamOverlap(uint32_t(left), uint32_t(kSeam));
  const Rect src{side ? left : 0, 0, side ? int32_t(size.width) - left : left + overlap, int32_t(size.height)};
  return {side, src, out, true, overlap};
}

constexpr bool validBaseSize(BaseSize size)
{
  return scaleAxis(size.width, kPanelWidth) && scaleAxis(size.height, kPanelHeight) &&
         (size.width != kPanelWidth || size.height != kPanelHeight) &&
         valid(baseRect(0, size), size.width, size.height) && valid(baseRect(1, size), size.width, size.height);
}

// A fullscreen YUV (NV12/420v) base source. 4:2:0 chroma needs every luma source coordinate even, including the source-split origin
// x = width / 2 of the right pipe, so the width is a multiple of 4 and the height even. The scale limits are the RGB base's (a VIG
// pair scales both planes), and the size may equal the panel: the scaler left on at 1:1 passes pixels unchanged.
constexpr bool validYuvSize(BaseSize size)
{
  return size.width && size.height && size.width % 4 == 0 && size.height % 2 == 0 &&
         scaleAxis(size.width, kPanelWidth) && scaleAxis(size.height, kPanelHeight) &&
         valid(baseRect(0, size, true), size.width, size.height) && valid(baseRect(1, size, true), size.width, size.height);
}

// The boot splash carve-out is the CPU compositor's scanout backing. Keep a
// trailing guard for burst reads. A native-width pitch can be reused on upscale.
constexpr uint32_t scaledStride(BaseSize size)
{
  if (!validBaseSize(size)) return 0;
  const uint32_t stride = size.width <= kPanelWidth && size.height <= kPanelHeight ?
                          kSplashStride : (size.width * 4 + 127) & ~127u;
  return uint64_t(stride) * size.height <= kSplashBytes - 4096 ? stride : 0;
}

struct BlendStage {
  uint32_t source = kNoSource;
  uint32_t op = 0;
  uint32_t constAlpha = 0;
};

struct Mixer {
  uint32_t opMode = 0;  // SPLIT_LEFT_RIGHT under kMixerSideMask
  uint32_t bgSource = kNoSource;
  BlendStage fg[kLmStages] = {};
};

struct Plan {
  bool ok = false;
  unsigned baseStage = 0;
  PipeRect base[2], overlay[2];
  bool yuv = false;  // the base pair fetches a two-plane NV12 video (the fullscreen-video plan), not the BGRA desktop
  Mixer lm[2];
  uint32_t fetchActive = 0, pipeActive = 0, layerActive = 0, flush = 0;
};

constexpr uint32_t fetchBit(unsigned pipe) { return 1u << kPipes[pipe].activeBit; }
constexpr uint32_t flushBit(unsigned pipe) { return 1u << kPipes[pipe].flushBit; }
constexpr uint32_t sourceByte(PipeRect r)
{
  if (!r.used()) return 0xc0;
  const Pipe &p = kPipes[r.pipe];
  return (p.vig ? 0x40u : 0u) | p.id;  // solo/rect 0
}
constexpr uint32_t sourceWord(const PipeRect (&r)[2])
{
  // A single source occupies the first byte on either mixer. For a split, left precedes right.
  if (!r[0].used()) return 0xc000 | sourceByte(r[1]);
  return sourceByte(r[0]) | (sourceByte(r[1]) << 8);
}

constexpr unsigned kCursorPipe = 8, kCursorStage = 6;
constexpr uint32_t kCursorFetch = fetchBit(kCursorPipe), kCursorFlush = flushBit(kCursorPipe);
constexpr uint32_t kCursorStageFlush = kCursorFlush | (1u << 17) | (1u << kLmFlushBit[0]) | (1u << kLmFlushBit[1]);
constexpr uint32_t kCursorSource = 0xc000 | sourceByte(PipeRect{kCursorPipe, {}, {}});


// A split mixer pair shares its source coordinate space. Keeping the
// selector on both LMs lets the cursor cross the seam with an SSPP-only flush.
constexpr PipeRect cursorRect(Rect glyph, int32_t x, int32_t y)
{
  const int64_t left = int64_t(x) + glyph.x, top = int64_t(y) + glyph.y;
  const int64_t right = left + glyph.w, bottom = top + glyph.h;
  const int64_t l = left < 0 ? 0 : left, t = top < 0 ? 0 : top;
  const int64_t r = right > kPanelWidth ? kPanelWidth : right;
  const int64_t b = bottom > kPanelHeight ? kPanelHeight : bottom;
  if (l >= r || t >= b) return {};
  const int32_t w = int32_t(r - l), h = int32_t(b - t);
  return {kCursorPipe, {int32_t(l - x), int32_t(t - y), w, h}, {int32_t(l), int32_t(t), w, h}};
}

// freeFetch uses CTL_FETCH_PIPE_ACTIVE bit numbering. Both used members of a pair must be leased.
// The caller may count already-owned overlay pipes as free for transition to another frame.
// video: the fullscreen-video plan (makeVideoPlan below): the base pair carries a YUV source of the given size.
constexpr Plan makePlan(Topology path, uint32_t freeFetch = 0, const Geometry *g = nullptr, BaseSize size = {}, bool video = false)
{
  if (!path.qualified || path.baseStage > kLmStages || (g && (!valid(*g) || path.baseStage == kLmStages)) ||
      (size.scaled() && !(video ? validYuvSize(size) : validBaseSize(size))))
    return {};
  // The video replaces the desktop on its own pair and stage: it needs a size, no overlay, and a stage below the cursor's.
  if (video && (g || !size.scaled() || path.baseStage == 0 || path.baseStage > kCursorStage)) return {};

  Plan out;
  if (g) {
    const bool left = g->dst.x < kSeam, right = g->dst.right() > kSeam;
    // Prefer unscaled DMA, then the remaining VIG pair. Reserve the cursor-specific DMA4/5.
    constexpr unsigned pairs[][2] = {{4, 5}, {6, 7}, {2, 3}};
    for (const auto &pair : pairs) {
      if (g->yuv && !kPipes[pair[0]].vig) continue;  // colour conversion exists on the VIG pipes only
      const uint32_t needed = (left ? fetchBit(pair[0]) : 0) | (right ? fetchBit(pair[1]) : 0);
      if ((freeFetch & needed) != needed) continue;
      const int32_t leftWidth = left && right ? kSeam - g->dst.x : left ? g->dst.w : 0;
      if (left)
        out.overlay[0] = {pair[0], {g->src.x, g->src.y, leftWidth, g->src.h},
                                  {g->dst.x, g->dst.y, leftWidth, g->dst.h}};
      if (right)
        out.overlay[1] = {pair[1], {g->src.x + leftWidth, g->src.y, g->src.w - leftWidth, g->src.h},
                                  {g->dst.x + leftWidth, g->dst.y, g->dst.w - leftWidth, g->dst.h}};
      break;
    }
    if (!out.overlay[0].used() && !out.overlay[1].used()) return {};
  }

  out.ok = true;
  out.yuv = video;
  out.baseStage = path.baseStage;
  out.fetchActive = kBaseFetch;
  out.layerActive = 3;  // LM0 and LM1
  out.flush = (1u << 17) | (1u << kLmFlushBit[0]) | (1u << kLmFlushBit[1]) | flushBit(0) | flushBit(1);
  for (unsigned side = 0; side < 2; ++side) {
    out.base[side] = baseRect(side, size, video);
    if (out.overlay[side].used()) {
      out.fetchActive |= fetchBit(out.overlay[side].pipe);
      out.flush |= flushBit(out.overlay[side].pipe);
    }
  }
  out.pipeActive = out.fetchActive;
  for (unsigned side = 0; side < 2; ++side) {
    Mixer &lm = out.lm[side];
    lm.opMode = side ? kMixerSideMask : 0;
    if (path.baseStage)
      lm.fg[path.baseStage - 1] = {sourceWord(out.base), kOpaqueBlend, kFullForegroundAlpha};
    else
      lm.bgSource = sourceWord(out.base);
    if (out.overlay[side].used())
      lm.fg[path.baseStage] = {sourceWord(out.overlay), kPremultipliedBlend, kFullForegroundAlpha};
  }
  return out;
}

// Fullscreen video: the 420v source on the desktop's own VIG0+VIG1 pair at the base stage, source-split at x = kSeam of the panel (each
// half of the source feeds one mixer), the desktop not staged. The cursor keeps DMA4 at kCursorStage above it, so the stage-6 collision
// of the two-plane overlay design (a second pair above the base) does not arise. A baseStage at or above the cursor's is refused.
constexpr Plan makeVideoPlan(Topology path, BaseSize size) { return makePlan(path, 0, nullptr, size, true); }

struct Transition {
  uint32_t flush = 0;
  uint32_t retiredFetch = 0;  // ownership may be released after this transition latches
};
constexpr Transition transition(const Plan &shown, const Plan &next)
{
  if (!next.ok) return {};
  Transition t{next.flush, shown.fetchActive & ~next.fetchActive};
  for (const Pipe &p : kPipes)
    if (t.retiredFetch & (1u << p.activeBit)) t.flush |= 1u << p.flushBit;
  return t;
}

// The live compositor can reconstruct only slot 0 and a cursor. A new
// fullscreen surface in any other slot is not a base-plane handoff.
constexpr bool singleBaseSwap(uint32_t active, uint32_t changed, bool hardwareCursor = false)
{
  return (active & ~(hardwareCursor ? 2u : 0u)) == 1 && (changed & 1u) && !(changed >> 4);
}

// The first failing sub-check of a crossbar comparison (cursorRoute, DpuFlip.h): which check, the pipe or mixer side (the CTL's
// index for the ctl* checks), the mixer's stage, and the words: what was read and what the plan needs (a masked check reports
// the masked word). check none: every check passed. The reason word is what the refusals line names (PianoDpuFlipClient.h).
struct RouteRefusal {
  PianoDpuRouteCheck check = PianoDpuRouteCheck::none;
  unsigned side = 0, stage = 0;
  uint32_t read = 0, expected = 0;
  uint32_t reason() const { return pianoDpuRouteReason(check, side, stage); }
};

// Match the inherited single-plane crossbar without staging any LM writes. why (optional) receives the first failing check.
// unusedStagesFree, the cursor plane's own route: a stage the plan leaves unused is accepted when its selector names no pipe in
// either byte (stagedPipe < 0, DpuSurvey.h), not only when it is exactly 0xc0c0: the firmware's words for a stage it wrote partly
// select nothing, and a stage that selects nothing blends nothing whatever its other words. A used stage and every other check
// compare exactly.
template<class Read>
bool matchesSingleBase(const Plan &base, unsigned ctl, Read rd, uint32_t allowedPending = 0, uint32_t reservedFetch = 0,
                       RouteRefusal *why = nullptr, bool unusedStagesFree = false)
{
  using C = PianoDpuRouteCheck;
  const auto fail = [&](C check, unsigned side, unsigned stage, uint32_t read, uint32_t expected) {
    if (why) *why = {check, side, stage, read, expected};
    return false;
  };
  if (!base.ok || ctl >= kCtlCount) return fail(C::base, ctl < kCtlCount ? 0 : ctl, 0, base.ok ? 1u : 0u, 1u);
  for (unsigned i = 0; i < kCtlCount; ++i) {
    const uint64_t b = kMdp + kCtlBase + i * kCtlStride;
    if (i == ctl) {
      const uint32_t intf = rd(b + kCtlIntfActive);
      if (intf != 6) return fail(C::ctlIntf, i, 0, intf, 6);
      const uint32_t top = rd(b + kCtlTop) & (1u << 17);
      if (top) return fail(C::ctlTop, i, 0, top, 0);
      const uint32_t fetch = rd(b + kCtlFetchActive);
      if (fetch != base.fetchActive) return fail(C::ctlFetch, i, 0, fetch, base.fetchActive);
      const uint32_t pipe = rd(b + kCtlPipeActive);
      if (pipe != base.pipeActive) return fail(C::ctlPipe, i, 0, pipe, base.pipeActive);
      const uint32_t layer = rd(b + kCtlLayerActive);
      if (layer != base.layerActive) return fail(C::ctlLayer, i, 0, layer, base.layerActive);
      const uint32_t wb = rd(b + kCtlWbActive);
      if (wb) return fail(C::ctlWb, i, 0, wb, 0);
      const uint32_t cwb = rd(b + kCtlCwbActive);
      if (cwb) return fail(C::ctlCwb, i, 0, cwb, 0);
      const uint32_t flush = rd(b + kCtlFlush) & ~allowedPending;
      if (flush) return fail(C::ctlFlush, i, 0, flush, 0);
    } else {
      const uint32_t intf = rd(b + kCtlIntfActive) & 6u;
      if (intf) return fail(C::ctlIntf, i, 0, intf, 0);
      const uint32_t layer = rd(b + kCtlLayerActive) & base.layerActive;
      if (layer) return fail(C::ctlLayer, i, 0, layer, 0);
      const uint32_t busy = (rd(b + kCtlFetchActive) | rd(b + kCtlPipeActive)) & (base.fetchActive | reservedFetch);
      if (busy) return fail(C::ctlFetch, i, 0, busy, 0);
    }
  }
  for (unsigned side = 0; side < 2; ++side) {
    const uint64_t lm = kMdp + kLmBase + side * kLmStride;
    const Mixer &m = base.lm[side];
    const uint32_t opMode = rd(lm + kLmOpMode) & kMixerSideMask;
    if (opMode != m.opMode) return fail(C::lmOpMode, side, 0, opMode, m.opMode);
    const uint32_t outSize = rd(lm + kLmOutSize);
    if (outSize != base.base[side].outSize()) return fail(C::lmOutSize, side, 0, outSize, base.base[side].outSize());
    const uint32_t bg = rd(lm + kLmBgSrcSel);
    if (bg != m.bgSource) return fail(C::lmBg, side, 0, bg, m.bgSource);
    for (unsigned i = 0; i < kLmStages; ++i) {
      const uint64_t stage = lm + lmStage(i);
      const BlendStage &fg = m.fg[i];
      const uint32_t source = rd(stage + kLmFgSrcSel);
      if (source != fg.source && !(unusedStagesFree && fg.source == kNoSource &&
                                   stagedPipe(source, 0, nullptr) < 0 && stagedPipe(source, 1, nullptr) < 0))
        return fail(C::lmStageSource, side, i, source, fg.source);
      if (fg.source == kNoSource) continue;
      const uint32_t op = rd(stage + kLmBlendOp);
      if (op != fg.op) return fail(C::lmStageBlend, side, i, op, fg.op);
      const uint32_t alpha = rd(stage + kLmConstAlpha);
      if (alpha != fg.constAlpha) return fail(C::lmStageAlpha, side, i, alpha, fg.constAlpha);
    }
    const auto &rect = base.base[side];
    const uint64_t pipe = kMdp + kPipes[side].base;
    const uint32_t multirect = rd(pipe + kMultirect);
    if (multirect) return fail(C::pipeMultirect, side, 0, multirect, 0);
    const uint32_t srcSize = rd(pipe + kSrcSize);
    if (srcSize != rect.srcSize()) return fail(C::pipeSrcSize, side, 0, srcSize, rect.srcSize());
    const uint32_t srcXy = rd(pipe + kSrcXy);
    if (srcXy != rect.srcXY()) return fail(C::pipeSrcXy, side, 0, srcXy, rect.srcXY());
    const uint32_t size = rd(pipe + kOutSize);
    if (size != rect.outSize()) return fail(C::pipeOutSize, side, 0, size, rect.outSize());
    const uint32_t outXy = rd(pipe + kOutXy);
    if (outXy != rect.outXY()) return fail(C::pipeOutXy, side, 0, outXy, rect.outXY());
  }
  return true;
}

// Logical equivalent for pre-v12 register dumps only. DPU 12 stages in the LM crossbar.
// Word order is LAYER, EXT, EXT2, EXT3, EXT4. None of these words is a DPU 12 write.
struct LegacyLayers {
  uint32_t word[5] = {};
};
constexpr LegacyLayers legacyLayers(const Plan &plan, unsigned mixer)
{
  if (!plan.ok || mixer > 1) return {};
  LegacyLayers result{{1u << 24}};  // border output
  // Single-rect stage fields for VIG0..3 and DMA0..3, in kPipes order.
  constexpr unsigned layerShift[] = {0, 3, 6, 26, 18, 21};
  constexpr unsigned extShift[] = {0, 2, 4, 6, 16, 18};
  const auto stage = [&](const PipeRect (&pipes)[2], unsigned code) {
    for (const PipeRect &r : pipes) {
      if (!r.used()) continue;
      if (r.pipe < 6) {
        result.word[0] |= (code & 7u) << layerShift[r.pipe];
        result.word[1] |= (code >> 3) << extShift[r.pipe];
      } else if (r.pipe < 8) {
        result.word[2] |= code << (4 * (r.pipe - 6));
      }
    }
  };
  stage(plan.base, plan.baseStage + 1);
  if (plan.overlay[mixer].used()) stage(plan.overlay, plan.baseStage + 2);
  return result;
}

}  // namespace pianodpu::overlay
