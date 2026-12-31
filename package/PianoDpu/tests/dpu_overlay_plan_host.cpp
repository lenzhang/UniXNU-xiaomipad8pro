// SPDX-License-Identifier: GPL-2.0-or-later
// c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I .. dpu_overlay_plan_host.cpp -o /tmp/dpu_overlay_plan_host && /tmp/dpu_overlay_plan_host
#include "DpuOverlayPlan.h"
#include "DpuScaler.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using namespace pianodpu::overlay;
using pianodpu::kLmStages;
using pianodpu::kPipes;

static void assertLegacy(const Plan &p, unsigned lm, uint32_t layer, uint32_t ext = 0, uint32_t ext2 = 0)
{
  const auto words = legacyLayers(p, lm);
  assert(words.word[0] == layer && words.word[1] == ext && words.word[2] == ext2);
  assert(words.word[3] == 0 && words.word[4] == 0);
}

static void registers()
{
  constexpr Topology stageOne{true, 1};  // foreground register index 0, above border
  constexpr Plan base = makePlan(stageOne);
  static_assert(base.ok && base.fetchActive == 0x30000 && base.pipeActive == 0x30000);
  static_assert(base.layerActive == 3 && base.flush == 0x200c3);
  static_assert(base.base[0].srcSize() == 0x08580640 && base.base[1].srcXY() == 1600);
  static_assert(base.base[1].outXY() == 1600 && base.base[1].outSize() == 0x08580640);
  static_assert(base.lm[0].opMode == 0 && base.lm[1].opMode == 0x80000000);
  assert(!makePlan({}).ok);
  assert(!makePlan({true, 12}).ok);
  for (unsigned lm = 0; lm < 2; ++lm) {
    assert(base.lm[lm].bgSource == 0xc0c0);
    assert(base.lm[lm].fg[0].source == 0x4140 && base.lm[lm].fg[0].op == 0x100);
    assert(base.lm[lm].fg[0].constAlpha == 0x03ff0000);
    assertLegacy(base, lm, 0x01000012);
  }

  constexpr Geometry across{{8, 10, 128, 64}, {1568, 24, 128, 64}, 256, 128};
  constexpr Plan dma = makePlan(stageOne, 0x3, &across);
  static_assert(dma.ok && dma.fetchActive == 0x30003 && dma.pipeActive == 0x30003 && dma.flush == 0x218c3);
  static_assert(dma.overlay[0].srcSize() == 0x00400020 && dma.overlay[1].srcSize() == 0x00400060);
  static_assert(dma.overlay[0].srcXY() == 0x000a0008 && dma.overlay[1].srcXY() == 0x000a0028);
  static_assert(dma.overlay[0].outXY() == 0x00180620 && dma.overlay[1].outXY() == 0x00180640);
  static_assert(dma.overlay[0].outSize() == 0x00400020 && dma.overlay[1].outSize() == 0x00400060);
  for (unsigned lm = 0; lm < 2; ++lm) {
    assert(dma.lm[lm].fg[1].source == 0x0100 && dma.lm[lm].fg[1].op == 0x600);
    assert(dma.lm[lm].fg[1].constAlpha == 0x03ff0000);
    assertLegacy(dma, lm, 0x016c0012);
  }

  const Plan dma23 = makePlan(stageOne, 0xd, &across);  // DMA1 held by another owner
  assert(dma23.ok && dma23.fetchActive == 0x3000c && dma23.flush == 0x030200c3);
  assert(dma23.lm[0].fg[1].source == 0x0302);
  assertLegacy(dma23, 0, 0x01000012, 0, 0x33);
  const Plan vig23 = makePlan(stageOne, 0xc0009, &across);  // free pipes from two different DMA pairs
  assert(vig23.ok && vig23.fetchActive == 0xf0000 && vig23.flush == 0x600c7);
  assert(vig23.lm[1].fg[1].source == 0x4342);
  assertLegacy(vig23, 1, 0x0d0000d2);
  assert(!makePlan(stageOne, 0x30039, &across).ok);

  const Geometry left{{8, 10, 128, 64}, {1472, 24, 128, 64}, 256, 128};
  const Plan leftOnly = makePlan(stageOne, 0x1, &left);
  assert(leftOnly.ok && leftOnly.fetchActive == 0x30001 && leftOnly.flush == 0x208c3);
  assert(leftOnly.overlay[0].used() && !leftOnly.overlay[1].used());
  assert(leftOnly.lm[0].fg[1].source == 0xc000 && leftOnly.lm[1].fg[1].source == 0xc0c0);
  assertLegacy(leftOnly, 0, 0x010c0012);
  assertLegacy(leftOnly, 1, 0x01000012);
  assert(!makePlan(stageOne, 0x2, &left).ok);
  const Geometry right{{8, 10, 128, 64}, {1600, 24, 128, 64}, 256, 128};
  const Plan rightOnly = makePlan(stageOne, 0x2, &right);
  assert(rightOnly.ok && rightOnly.fetchActive == 0x30002 && rightOnly.flush == 0x210c3);
  assert(!rightOnly.overlay[0].used() && rightOnly.overlay[1].srcXY() == 0x000a0008);
  assert(rightOnly.overlay[1].outXY() == 0x00180640);
  assert(rightOnly.lm[0].fg[1].source == 0xc0c0 && rightOnly.lm[1].fg[1].source == 0xc001);
  assertLegacy(rightOnly, 0, 0x01000012);
  assertLegacy(rightOnly, 1, 0x01600012);
  assert(!makePlan(stageOne, 0x1, &right).ok);

  const Plan background = makePlan({true, 0}, 0x3, &across);
  assert(background.ok && background.lm[0].bgSource == 0x4140 && background.lm[0].fg[0].source == 0x0100);
  const Plan bootLike = makePlan({true, 6}, 0x3, &across);  // surveyed foreground indices 5 and 6
  assert(bootLike.ok && bootLike.lm[1].fg[5].source == 0x4140 && bootLike.lm[1].fg[6].source == 0x0100);
  assertLegacy(bootLike, 0, 0x0100003f, 0x00050000);
  const Plan last = makePlan({true, 11});
  assert(last.ok && last.lm[0].fg[10].source == 0x4140);
  assertLegacy(last, 1, 0x01000024, 0x5);
  assert(!makePlan({true, 11}, 0x3, &across).ok);

  assert(transition(dma, base).flush == 0x218c3 && transition(dma, base).retiredFetch == 3);
  assert(transition(dma, rightOnly).retiredFetch == 1);
  assert(transition(dma, dma23).flush == 0x030218c3 && transition(dma, dma23).retiredFetch == 3);
  assert(transition(base, dma).retiredFetch == 0);
  assert(transition(dma, {}).flush == 0);
  assertLegacy(base, 2, 0);
}

static void allHorizontalIntervals()
{
  // Every allowed horizontal interval, including 2-pixel spans either side of the seam.
  for (int x = 0; x < 3200; x += 2) {
    for (int end = x + 2; end <= 3200; end += 2) {
      const Geometry g{{4, 2, end - x, 2}, {x, 2134, end - x, 2}, 3204, 4};
      const Plan p = makePlan({true, 0}, 3, &g);
      assert(p.ok && p.overlay[0].used() == (x < 1600) && p.overlay[1].used() == (end > 1600));
      int covered = x;
      uint32_t mask = 0x30000;
      for (unsigned side = 0; side < 2; ++side) {
        const auto &r = p.overlay[side];
        if (!r.used()) continue;
        assert(r.dst.x == covered && r.src.x == 4 + covered - x && r.src.w == r.dst.w);
        assert(r.src.y == 2 && r.dst.y == 2134 && r.src.h == 2 && r.dst.h == 2);
        assert(r.dst.x >= int(side) * 1600 && r.dst.right() <= int(side + 1) * 1600);
        assert(r.pipe == 4 + side);
        covered += r.dst.w;
        mask |= 1u << side;
      }
      assert(covered == end && p.fetchActive == mask && p.pipeActive == mask);
    }
  }
}

static void invalidGeometry()
{
  const Rect rect{0, 0, 64, 64};
  for (const Rect bad : {Rect{-2, 0, 64, 64}, Rect{0, 2080, 64, 64}, Rect{0, 0, 0, 64},
                        Rect{0, 0, 63, 64}, Rect{1, 0, 64, 64}, Rect{0, 0, 32, 64},
                        Rect{INT32_MAX, 0, INT32_MAX, 64}, Rect{0, 0, 64, INT32_MIN}}) {
    const Geometry src{bad, rect, 64, 64}, dst{rect, bad, 64, 64};
    assert(!makePlan({true, 0}, 3, &src).ok && !makePlan({true, 0}, 3, &dst).ok);
  }
}

static void scaledBase()
{
  constexpr Topology path{true, 6};
  const auto native = makePlan(path);
  assert(native.ok && !native.base[0].scaler && !native.base[1].scaler);
  // The non-native panel eighths (including odd heights) and macOS's 1024 x 684 HiDPI desktop.
  for (const BaseSize size : {BaseSize{3600, 2403}, {2800, 1869}, {2400, 1602}, {2000, 1335}, {2048, 1368},
                              {2700, 1800}, {3600, 2400}, {2701, 1801}, {3201, 2136}, {12800, 534}, {800, 8544}}) {
    const auto plan = makePlan(path, 0, nullptr, size);
    assert(plan.ok && scaledStride(size) && plan.flush == native.flush && plan.fetchActive == native.fetchActive);
    // The right half starts at the middle; the left one ends there too, or takes the one column after it that its last pixels' filter reads.
    const int32_t middle = int32_t(size.width / 2);
    const uint64_t step = (uint64_t(middle) << 21) / kSeam, last = step * (kSeam - 1);
    const int32_t reads = int32_t(last >> 21) + (last % (1u << 21) ? 2 : 1);
    assert(plan.base[0].src.x == 0 && plan.base[0].src.w == (reads > middle ? middle + 1 : middle));
    assert(plan.base[0].overlap == plan.base[0].src.w - middle && reads <= plan.base[0].src.w);
    assert(plan.base[1].src.x == middle && !plan.base[1].overlap);
    assert(plan.base[1].src.right() == size.width);
    for (unsigned side = 0; side < 2; ++side) {
      const auto &rect = plan.base[side];
      assert(rect.pipe == side && rect.scaler && rect.src.bottom() == size.height);
      assert(rect.outSize() == native.base[side].outSize() && rect.outXY() == native.base[side].outXY());
      auto invalid = rect;
      invalid.pipe = 4;
      assert(!valid(invalid, size.width, size.height));
    }
  }
  const auto rect = baseRect(0, {2700, 1800});
  assert(!valid(PipeRect{rect.pipe, rect.src, rect.dst}, 2700, 1800));
  assert(!valid(PipeRect{0, {0, 0, int32_t(kVigMaxLineWidth + 1), 1000}, rect.dst, true}, 9000, 1800));
  for (const BaseSize invalid : {BaseSize{799, 534}, {800, 533}, {12801, 534}, {800, 8545}, {0, 1800},
                                 {UINT32_MAX, 1800}, {3200, 2136}})
    assert(!makePlan(path, 0, nullptr, invalid).ok && !scaledStride(invalid));
  assert(baseRect(0, {3600, 2403}).src.w == 1800 && baseRect(0, {2800, 1869}).src.w == 1401);
  assert(baseRect(0, {2400, 1602}).src.w == 1201 && baseRect(0, {2000, 1335}).src.w == 1001);
  assert(baseRect(0, {1920, 1080}, true).src.w == 960);   // a video's half: whole chroma samples
  assert(validBaseSize({12800, 8544}) && !scaledStride({12800, 8544}));
  assert(scaledStride({2700, 1800}) == 12800 && scaledStride({3600, 2400}) == 14464);
}

// ---------------------------------------------------------------------------------------------------- YUV base plane, increment 1
static void yuvProgram()
{
  using namespace pianodpu;
  const scaler::Nv12Planes planes{{0x80000000u, 0x80ff0000u}, {1984, 1984}};
  constexpr uint32_t op = 0x10;
  // 1920x1080 -> 3200x2136: each pipe takes one 960-wide half of the source to one 1600-wide half of the panel.
  for (unsigned side = 0; side < 2; ++side) {
    const PipeRect rect = baseRect(side, {1920, 1080}, true);
    const auto p = scaler::yuv(rect, op, planes);
    const auto &r = p.scaler;
    assert(scaler::value(r, kSrcSize) == (1080u << 16 | 960u) && scaler::value(r, kSrcXy) == (side ? 960u : 0u));
    assert(scaler::value(r, kOutSize) == (2136u << 16 | 1600u) && scaler::value(r, kOutXy) == side * 1600u);
    // The SSPP OP_MODE keeps the caller's bits plus the pixel-extension override; the legacy 8-bit CSC bits are never set.
    assert(scaler::value(r, kOpMode) == (op | scaler::kPixelExtensionOverride));
    assert(!(scaler::value(r, kOpMode) & (scaler::kLegacyOpCscEnable | scaler::kLegacyOpCscSrcYuv)));
    // CSC enabled with a YUV source in the CSC block, written last by writeYuv.
    assert(p.csc[0] == (scaler::kCscEnable | scaler::kCscSrcYuv) && scaler::kCscRegisters[0] == 0x1a00);
    assert(p.format == 0x0192923f && p.unpack == 0x0201);
    assert((p.format >> 15 & 1) && (p.format >> 23 & 3) == 3 && (p.format >> 19 & 3) == 2);   // YUV source, 4:2:0, pseudo-planar
    assert(p.addr[0] == 0x80000000u && p.addr[1] == 0x80ff0000u && p.ystride0 == (1984u | 1984u << 16));
    // QSEED3: luma steps from the half, chroma steps from half the half, both against the same output.
    assert(scaler::value(r, scaler::kStepX) == 0x133333 && scaler::value(r, scaler::kStepY) == 0x102e05);
    assert(scaler::value(r, scaler::kBlock + 0x18) == 0x99999 && scaler::value(r, scaler::kBlock + 0x1c) == 0x81702);
    assert(scaler::value(r, scaler::kBlock + 0x40) == (1080u << 16 | 960u) && scaler::value(r, scaler::kBlock + 0x44) == (540u << 16 | 480u));
    assert(scaler::value(r, scaler::kBlock + 0x48) == (2136u << 16 | 1600u));
    assert(scaler::value(r, scaler::kMode) == (scaler::kRgbBilinear8 | scaler::kScalerYuv | scaler::kScalerUvBilinear));
    assert(scaler::value(r, 0x108) == (1080u << 16 | 960u) && scaler::value(r, 0x118) == (540u << 16 | 480u));   // pixel extension
    // The RGB program is untouched: the same rect gives the unchanged words, chroma steps equal to luma, one source size everywhere.
    const auto rgb = scaler::rgb(rect, op);
    assert(scaler::value(rgb, kOpMode) == (op | scaler::kPixelExtensionOverride) && scaler::value(rgb, scaler::kMode) == scaler::kRgbBilinear8);
    assert(scaler::value(rgb, scaler::kStepX) == 0x133333 && scaler::value(rgb, scaler::kBlock + 0x18) == 0x133333);
    assert(scaler::value(rgb, scaler::kBlock + 0x44) == (1080u << 16 | 960u) && scaler::value(rgb, 0x118) == (1080u << 16 | 960u));
  }
  // Native size: the scaler stays on at unity for luma and at half steps for chroma (a chroma sample covers two output pixels).
  for (unsigned side = 0; side < 2; ++side) {
    const auto p = scaler::yuv(baseRect(side, {3200, 2136}, true), op, planes);
    assert(scaler::value(p.scaler, scaler::kStepX) == scaler::kUnityStep && scaler::value(p.scaler, scaler::kStepY) == scaler::kUnityStep);
    assert(scaler::value(p.scaler, scaler::kBlock + 0x18) == scaler::kUnityStep / 2 && scaler::value(p.scaler, scaler::kBlock + 0x1c) == scaler::kUnityStep / 2);
    assert(scaler::value(p.scaler, kSrcSize) == (2136u << 16 | 1600u) && scaler::value(p.scaler, scaler::kBlock + 0x44) == (1068u << 16 | 800u));
  }
}

static void yuvCsc()
{
  using namespace pianodpu::scaler;
  // BT.601 limited: msm's S15.16 words >> 7 are the S4.9 values; the same words give the 13-bit register fields.
  constexpr int32_t linux601[9] = {0x00012A00, 0x00000000, 0x00019880, 0x00012A00, int32_t(0xFFFF9B80), int32_t(0xFFFF3000),
                                   0x00012A00, 0x00020480, 0x00000000};
  const Csc c601 = cscTable(Matrix::bt601Limited), c709 = cscTable(Matrix::bt709Limited);
  for (unsigned i = 0; i < 9; ++i) assert(cscCoef(c601.mv[i]) == ((uint32_t(linux601[i]) >> 7) & 0x1fff));
  // BT.709 limited: 1.164 Y + 1.793 Cr, 1.164 Y - 0.213 Cb - 0.533 Cr, 1.164 Y + 2.112 Cb (S15.16: 0x12a00, 0x1cb00, 0xffffc980, 0xffff7780, 0x21d00).
  const int32_t linux709[9] = {0x00012A00, 0, 0x0001CB00, 0x00012A00, int32_t(0xFFFFC980), int32_t(0xFFFF7780), 0x00012A00, 0x00021D00, 0};
  for (unsigned i = 0; i < 9; ++i) assert(cscCoef(c709.mv[i]) == ((uint32_t(linux709[i]) >> 7) & 0x1fff));
  uint32_t w[kCscWords];
  cscWords(c709, w);
  assert(w[0] == 3 && w[1] == 596u && w[2] == (918u | 596u << 16) && w[3] == (cscCoef(-109) | cscCoef(-273) << 16));
  assert(w[4] == (596u | 1082u << 16) && w[5] == 0);
  // Limited-range input window, full-range output, the 10-bit pre-bias Y-16 / C-128 in 10-bit units.
  assert(w[6] == (0x40u << 16 | 0x3ac) && w[7] == (0x40u << 16 | 0x3c0) && w[8] == w[7]);
  assert(w[9] == (0x3ffu) && w[10] == 0x3ff && w[11] == 0x3ff);
  assert(w[12] == 0xffc0 && w[13] == 0xfe00 && w[14] == 0xfe00 && w[15] == 0 && w[16] == 0 && w[17] == 0);
  // Register offsets in order, the CSC block's matrix at +4 then pre clamp, post clamp, pre bias, post bias.
  assert(kCscRegisters[1] == 0x1a04 && kCscRegisters[6] == 0x1a18 && kCscRegisters[9] == 0x1a24 &&
         kCscRegisters[12] == 0x1a30 && kCscRegisters[15] == 0x1a3c && kCscRegisters[17] == 0x1a44);
  // The two tables differ and both keep the luma gain.
  assert(c601.mv[2] != c709.mv[2] && c601.mv[0] == c709.mv[0]);
}

static void yuvPlan()
{
  constexpr Topology top{true, kCursorStage};   // foreground index 5, the desktop's own stage
  constexpr Plan video = makeVideoPlan(top, {1920, 1080});
  static_assert(video.ok && video.yuv && video.baseStage == 6 && video.fetchActive == kBaseFetch && video.pipeActive == kBaseFetch);
  static_assert(video.layerActive == 3 && !video.overlay[0].used() && !video.overlay[1].used());
  for (unsigned side = 0; side < 2; ++side) {
    const auto &lm = video.lm[side];
    assert(video.base[side].pipe == side && video.base[side].scaler && video.base[side].dst.x == int32_t(side) * kSeam);
    assert(video.base[side].src.w == 960 && video.base[side].src.x == int32_t(side) * 960);
    for (unsigned stage = 0; stage < kLmStages; ++stage) {
      if (stage == 5) {
        assert(lm.fg[stage].source == 0x4140 && lm.fg[stage].op == kOpaqueBlend);   // the video, VIG0 then VIG1, replaces the desktop
      } else {
        assert(lm.fg[stage].source == kNoSource);   // the desktop is not staged; the cursor's stage 6 is free
      }
    }
    assert(lm.bgSource == kNoSource && lm.opMode == (side ? kMixerSideMask : 0u));
  }
  // The cursor's own plane layered on the video plan lands above the base: stage 6 against the base at 5.
  static_assert(kCursorStage > video.baseStage - 1);
  assert(video.flush == makePlan(top).flush);
  // Native size and a different shape.
  assert(makeVideoPlan(top, {3200, 2136}).ok && makeVideoPlan(top, {1280, 720}).ok && makeVideoPlan({true, 1}, {1920, 1080}).ok);
  // Refusals: not qualified, background stage, a base stage the cursor would not stay above, a size 4:2:0 cannot split, scale limits.
  assert(!makeVideoPlan({}, {1920, 1080}).ok && !makeVideoPlan({true, 0}, {1920, 1080}).ok);
  assert(!makeVideoPlan({true, kCursorStage + 1}, {1920, 1080}).ok);
  for (const BaseSize bad : {BaseSize{}, {1922, 1080}, {1920, 1081}, {0, 1080}, {1920, 0}, {600, 400}, {1920, 100}, {12800, 8544 + 2}})
    assert(!makeVideoPlan(top, bad).ok && !validYuvSize(bad));
  assert(validYuvSize({3200, 2136}) && !validBaseSize({3200, 2136}));   // a 1:1 video is valid, a 1:1 RGB "scaled" base is not
  // The RGB path never takes a video-only size, and a video plan takes no overlay geometry.
  assert(!makePlan(top, 0, nullptr, {3200, 2136}).ok && makePlan(top, 0, nullptr, {1920, 1080}).ok && !makePlan(top, 0, nullptr, {1920, 1080}).yuv);
  const Geometry window{{0, 0, 128, 64}, {64, 64, 128, 64}, 256, 128};
  assert(!makePlan(top, 0x3f | (3u << 18), &window, {1920, 1080}, true).ok);
  // The overlay ladder: a YUV surface only ever takes a VIG pair; the same surface as BGRA prefers the DMA pairs.
  constexpr uint32_t allFree = 0x3f | (0xfu << 16);
  Geometry g{{0, 0, 128, 64}, {64, 64, 128, 64}, 256, 128};
  const Plan rgbOverlay = makePlan({true, 1}, allFree, &g);
  assert(rgbOverlay.ok && rgbOverlay.overlay[0].pipe == 4);
  g.yuv = true;
  const Plan yuvOverlay = makePlan({true, 1}, allFree, &g);
  assert(yuvOverlay.ok && yuvOverlay.overlay[0].pipe == 2 && kPipes[yuvOverlay.overlay[0].pipe].vig);
  assert(!makePlan({true, 1}, 0xf, &g).ok);                              // DMA0..3 free, no VIG pair: refused, never a DMA pipe
  assert(!makePlan({true, 1}, 0x3f | (1u << 19), &g).ok);                // a left window needs VIG2; VIG3 alone is refused
  assert(makePlan({true, 1}, 0x3f | (1u << 18), &g).ok);
  assert(!makePlan({true, 1}, (1u << 4) | (1u << 5), &g).ok);            // only the cursor's DMA4/5: refused
  Geometry across{{0, 0, 256, 64}, {1568, 64, 256, 64}, 256, 128, true};
  const Plan acrossPlan = makePlan({true, 1}, allFree, &across);
  assert(acrossPlan.ok && acrossPlan.overlay[0].pipe == 2 && acrossPlan.overlay[1].pipe == 3);
  assert(!makePlan({true, 1}, 0x3f | (1u << 18), &across).ok);
  across.yuv = false;
  assert(makePlan({true, 1}, 0xf, &across).ok);
}

int main()
{
  registers();
  allHorizontalIntervals();
  invalidGeometry();
  scaledBase();
  yuvProgram();
  yuvCsc();
  yuvPlan();
  std::puts("DPU overlay plan OK");
}
