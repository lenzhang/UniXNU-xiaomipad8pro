// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpuOverlayPlan.h"
#include "DpuScaleFilter.h"

namespace pianodpu::scaler {

// SM8750 VIG QSEED3 v3.4 and SSPP rect-0 software pixel extension.
constexpr uint32_t kBlock = 0xa00, kMode = kBlock + 0x04;
constexpr uint32_t kStepX = kBlock + 0x10, kStepY = kBlock + 0x14;
constexpr uint32_t kPreload = kBlock + 0x20;
constexpr uint32_t kEnabled = 1u, kPixelExtensionOverride = 1u << 31;
constexpr uint32_t kFilterField = 3u << 16;   // 2: the separable filter of DpuScaleFilter.h, 3: bilinear (the video's)
constexpr uint32_t kRgbBilinear8 = (1u << 31) | (3u << 16) | (1u << 14) | kEnabled;
constexpr uint32_t kRgbSeparable8 = (1u << 31) | (2u << 16) | (1u << 14) | kEnabled;

// Layout order keeps the mode word last. Reading the same set saves the
// firmware state verbatim before any scaled presentation changes it.
constexpr uint32_t kRegisters[] = {
  kSrcSize, kSrcXy, kOutSize, kOutXy,
  0x100, 0x104, 0x108, 0x110, 0x114, 0x118, 0x120, 0x124, 0x128,
  kOpMode,
  kBlock + 0x90, kBlock + 0x94, kBlock + 0x98, kBlock + 0x9c,
  kStepX, kStepY, kBlock + 0x18, kBlock + 0x1c,
  kPreload, kBlock + 0x40, kBlock + 0x44, kBlock + 0x48, kMode,
};
constexpr unsigned kRegisterCount = sizeof kRegisters / sizeof kRegisters[0];
struct Registers {
  uint32_t value[kRegisterCount] = {};
  constexpr bool operator==(const Registers &) const = default;
};

// One word of a program by its register offset (0 for an offset outside kRegisters).
constexpr uint32_t value(const Registers &r, uint32_t offset)
{
  for (unsigned i = 0; i < kRegisterCount; ++i)
    if (kRegisters[i] == offset) return r.value[i];
  return 0;
}

// Active RGB hardware readback masks for QSEED3 v3.4 / SSPP rect-0 pixel extension; unused UV chroma registers and
// write-only/self-clearing kMode bits (31, 14) return 0 so hardware readback quirks never falsely disable the scaler.
constexpr uint32_t rgbRegisterMask(uint32_t offset)
{
  switch (offset) {
    case kSrcSize:
    case kSrcXy:
    case kOutSize:
    case kOutXy:
    case kBlock + 0x40:
    case kBlock + 0x48:
      return 0x1fff1fffu;
    case 0x100:
    case 0x104:
    case 0x108:
    case kPreload:
      return 0xffffffffu;
    case kBlock + 0x90:
    case kBlock + 0x94:
      return kUnityStep - 1;
    case kOpMode:
      return kPixelExtensionOverride;
    case kStepX:
    case kStepY:
      return 0xffffffu;
    case kMode:
      return (3u << 16) | kEnabled;
    default:
      return 0u;
  }
}

constexpr bool rgbMatches(const Registers &got, const Registers &want, unsigned *diffIdx = nullptr)
{
  for (unsigned i = 0; i < kRegisterCount; ++i) {
    const uint32_t mask = rgbRegisterMask(kRegisters[i]);
    if (mask && (got.value[i] & mask) != (want.value[i] & mask)) {
      if (diffIdx) *diffIdx = i;
      return false;
    }
  }
  return true;
}

struct Snapshot {
  bool active = false;
  uint32_t stride = 0;
  struct Pipe {
    uint32_t srcSize, srcXY, outSize, outXY, mode, xStep, yStep, preload;
  } pipe[2] = {};
};

// One pipe's program of a desktop: SRC_SIZE and SRC_XY are its own half, the pixel extension adds the columns past it that the filter
// reads. Opaque RGB without subsampling, no detail enhancement. The filter's own words: writeFilter.
constexpr Registers rgb(unsigned side, overlay::BaseSize size, uint32_t opMode)
{
  const overlay::PipeRect rect = overlay::baseRect(side, size);
  const Axis x = axis(size.width, kPanelWidth, uint32_t(rect.dst.x), uint32_t(rect.dst.w), kSupportX);
  const Axis y = axis(size.height, kPanelHeight, 0, kPanelHeight, kSupportY);
  const uint32_t src = y.count << 16 | x.count, xy = y.first << 16 | x.first, out = rect.outSize();
  const uint32_t across = x.after << 24 | x.before << 8, down = y.after << 24 | y.before << 8;
  const uint32_t fetched = y.fetched() << 16 | x.fetched(), preload = y.preload << 8 | x.preload;
  return {{src, xy, out, rect.outXY(),
           across, down, fetched, across, down, fetched, across, down, fetched, opMode | kPixelExtensionOverride,
           x.phase, y.phase, x.phase, y.phase, x.step, y.step, x.step, y.step, preload << 16 | preload, fetched, fetched, out,
           kRgbSeparable8}};
}

template<class Hw>
Registers read(Hw &hw, unsigned pipe)
{
  Registers result;
  const uint64_t base = kMdp + kPipes[pipe].base;
  for (unsigned i = 0; i < kRegisterCount; ++i)
    result.value[i] = hw.rd(base + kRegisters[i]);
  return result;
}

template<class Hw>
void write(Hw &hw, unsigned pipe, const Registers &values)
{
  const uint64_t base = kMdp + kPipes[pipe].base;
  for (unsigned i = 0; i < kRegisterCount; ++i)
    hw.wr(base + kRegisters[i], values.value[i]);
}

// ------------------------------------------------------------------------------------------------------------------ YUV (NV12)
// The VIG pair's two-plane 4:2:0 fetch with colour conversion and the same QSEED3 block. Register facts from the Linux msm driver
// (dpu_formats / mdp_format NV12 entry, dpu_hw_sspp setup_format and sourceaddress, dpu_hw_util scaler3 and csc10, the sm8750
// catalog); no code is taken, only offsets, bit names and coefficient numbers. Nothing here is reached on a running image yet:
// IOMFBYUVSupportKey stays false, so CA never hands a detached 420v (docs/drivers/dpu.md, "YUV base plane, increment 1").
//
// SM8750's VIG feature mask is the 10-bit CSC (DPU_SSPP_CSC_10BIT), not the legacy 8-bit one: the colour conversion is enabled in the
// CSC block's own op-mode word at SSPP + 0x1a00 (EN bit 0, SRC_DATAFMT bit 1), and the matrix follows at +0x1a04. The legacy
// VIG_OP_CSC_EN / VIG_OP_CSC_SRC_DATAFMT bits (17/18) live in the scaler block's op-mode on 8-bit-CSC parts only (msm's setup_opmode
// returns early without that feature), so the SSPP OP_MODE this program writes never carries them. SRC_FORMAT bit 15 marks the
// source as YUV (the CSC input select).
constexpr uint32_t kCscBlock = 0x1a00, kCscOpMode = kCscBlock, kCscMatrix = kCscBlock + 0x04;
constexpr uint32_t kCscEnable = 1u << 0, kCscSrcYuv = 1u << 1;
constexpr uint32_t kLegacyOpCscEnable = 1u << 17, kLegacyOpCscSrcYuv = 1u << 18;   // 8-bit CSC parts only: never written here
constexpr uint32_t kScalerYuv = 1u << 12, kScalerUvBilinear = 3u << 24;           // QSEED3 OP_MODE: YUV source, chroma filter

constexpr uint32_t kChroma420 = 3, kFetchPseudoPlanar = 2, kBpc8 = 3;
constexpr uint32_t kElementCb = 1, kElementCr = 2;
// SRC_FORMAT: chroma sample 24:23, fetch type 20:19, tight unpack 17, YUV/CSC input 15, unpack count - 1 at 13:12, bytes per pixel - 1
// at 10:9, then the 2-bit component widths (Cr 5:4, Cb 3:2, Y 1:0; alpha 7:6 is zero). NV12: two components in the second plane.
constexpr uint32_t kNv12Format = (kChroma420 << 23) | (kFetchPseudoPlanar << 19) | (1u << 17) | (1u << 15) | (1u << 12) |
                                 (1u << 9) | (kBpc8 << 4) | (kBpc8 << 2) | kBpc8;
constexpr uint32_t kNv12Unpack = (kElementCr << 8) | kElementCb;   // plane 1 interleaves Cb then Cr
static_assert(kNv12Format == 0x0192923f && kNv12Unpack == 0x0201);

enum class Matrix { bt601Limited, bt709Limited };

// The 3x3 matrix in S4.9 (msm programs the S15.16 table >> 7), rows R, G, B over (Y, Cb, Cr). The 601 row values are msm's own
// table; the 709 ones are the standard BT.709 limited-range numbers rounded to 1/512.
struct Csc {
  int32_t mv[9];
  uint32_t preBias[3];        // 10-bit signed: Y - 16, Cb/Cr - 128, in 10-bit units
  uint32_t preClamp[6];       // unsigned limited-range input window (lo, hi) for Y, Cb, Cr
  uint32_t postClamp[6];      // full-range output
};
constexpr Csc cscTable(Matrix m)
{
  const bool bt709 = m == Matrix::bt709Limited;
  const int32_t rCr = bt709 ? 918 : 817, gCb = bt709 ? -109 : -201, gCr = bt709 ? -273 : -416, bCb = bt709 ? 1082 : 1033;
  return {{596, 0, rCr, 596, gCb, gCr, 596, bCb, 0}, {0xffc0, 0xfe00, 0xfe00},
          {0x40, 0x3ac, 0x40, 0x3c0, 0x40, 0x3c0}, {0x00, 0x3ff, 0x00, 0x3ff, 0x00, 0x3ff}};
}

// CSC block register order after the op-mode word: matrix 5 words, pre clamp 3, post clamp 3, pre bias 3, post bias 3.
constexpr unsigned kCscWords = 1 + 5 + 3 + 3 + 3 + 3;
constexpr uint32_t kCscRegisters[kCscWords] = {
  kCscOpMode,
  kCscMatrix, kCscMatrix + 0x04, kCscMatrix + 0x08, kCscMatrix + 0x0c, kCscMatrix + 0x10,
  kCscMatrix + 0x14, kCscMatrix + 0x18, kCscMatrix + 0x1c,   // pre clamp
  kCscMatrix + 0x20, kCscMatrix + 0x24, kCscMatrix + 0x28,   // post clamp
  kCscMatrix + 0x2c, kCscMatrix + 0x30, kCscMatrix + 0x34,   // pre bias
  kCscMatrix + 0x38, kCscMatrix + 0x3c, kCscMatrix + 0x40,   // post bias
};
constexpr uint32_t cscCoef(int32_t s49) { return uint32_t(s49) & 0x1fffu; }
constexpr void cscWords(const Csc &c, uint32_t (&w)[kCscWords])
{
  w[0] = kCscEnable | kCscSrcYuv;
  for (unsigned i = 0; i < 4; ++i) w[1 + i] = cscCoef(c.mv[2 * i]) | cscCoef(c.mv[2 * i + 1]) << 16;
  w[5] = cscCoef(c.mv[8]);
  for (unsigned i = 0; i < 3; ++i) {
    w[6 + i] = c.preClamp[2 * i] << 16 | c.preClamp[2 * i + 1];
    w[9 + i] = c.postClamp[2 * i] << 16 | c.postClamp[2 * i + 1];
    w[12 + i] = c.preBias[i];
    w[15 + i] = 0;   // post-bias
  }
}

// Plane addresses (IOVA) and pitches of a linear NV12 surface: plane 0 Y, plane 1 interleaved CbCr at half height.
struct Nv12Planes {
  uint32_t addr[2] = {};
  uint32_t pitch[2] = {};
};

struct YuvProgram {
  Registers scaler;                   // kRegisters order, as rgb(); the OP_MODE word carries pixel-extension override only
  uint32_t format = 0, unpack = 0;    // SRC_FORMAT, SRC_UNPACK_PATTERN
  uint32_t addr[2] = {};              // SRC0/SRC1_ADDR (SRC2/SRC3 are not used by a two-plane format)
  uint32_t ystride0 = 0;              // plane 0 pitch | plane 1 pitch << 16 (YSTRIDE1 stays 0)
  uint32_t csc[kCscWords] = {};       // kCscRegisters order
  constexpr bool operator==(const YuvProgram &) const = default;
};

constexpr YuvProgram yuv(overlay::PipeRect rect, uint32_t opMode, Nv12Planes planes, Matrix matrix = Matrix::bt709Limited)
{
  YuvProgram p;
  const uint32_t src = rect.srcSize(), out = rect.outSize();
  const uint32_t chroma = overlay::PipeRect::word(rect.src.h / 2, rect.src.w / 2);
  const uint32_t x = phaseStep(uint32_t(rect.src.w), uint32_t(rect.dst.w));
  const uint32_t y = phaseStep(uint32_t(rect.src.h), uint32_t(rect.dst.h));
  const uint32_t cx = phaseStep(uint32_t(rect.src.w) / 2, uint32_t(rect.dst.w));
  const uint32_t cy = phaseStep(uint32_t(rect.src.h) / 2, uint32_t(rect.dst.h));
  // Pixel extension asks exactly the source: luma size for component 0 and 3, chroma size for the two chroma components.
  // QSEED3: YUV mode, bilinear luma and chroma, 4/2 preload on both, chroma source = half size.
  p.scaler = {{src, rect.srcXY(), out, rect.outXY(),
               0, 0, src, 0, 0, chroma, 0, 0, src, opMode | kPixelExtensionOverride,
               0, 0, 0, 0, x, y, cx, cy, 0x02040204, src, chroma, out, kRgbBilinear8 | kScalerYuv | kScalerUvBilinear}};
  p.format = kNv12Format;
  p.unpack = kNv12Unpack;
  p.addr[0] = planes.addr[0];
  p.addr[1] = planes.addr[1];
  p.ystride0 = planes.pitch[0] | planes.pitch[1] << 16;
  cscWords(cscTable(matrix), p.csc);
  return p;
}

template<class Hw>
void writeYuv(Hw &hw, unsigned pipe, const YuvProgram &p)
{
  const uint64_t base = kMdp + kPipes[pipe].base;
  hw.wr(base + kSrc0Addr, p.addr[0]);
  hw.wr(base + kSrc1Addr, p.addr[1]);
  hw.wr(base + kYStride0, p.ystride0);
  hw.wr(base + kYStride1, 0);
  hw.wr(base + kSrcFormat, p.format);
  hw.wr(base + kUnpack, p.unpack);
  for (unsigned i = 1; i < kCscWords; ++i) hw.wr(base + kCscRegisters[i], p.csc[i]);
  hw.wr(base + kCscRegisters[0], p.csc[0]);   // enable last, once the matrix is in place
  write(hw, pipe, p.scaler);
}

} // namespace pianodpu::scaler
