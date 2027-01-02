// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from yzddmr6/onepluspad-2pro-macos, drivers/soc/display/Sm8750Dpu/DpuUcsc.h
// Copyright (c) 2026 yzddMr6 and contributors
//
// UCSC v1.1, the colour block of every VIG and DMA pipe: de-gamma, a matrix, re-gamma, in floating point, before the blend. Registers:
// Qualcomm's sde_hw_color_proc_v4.c (sde_setup_ucsc_{igc,csc,gc}v1_common, ucsc_setup_int2fp_fp2int), offsets in its sun-sde-common.dtsi.
#pragma once
#include "DpuOverlayPlan.h"
#include "DpuPcc.h"

namespace pianodpu {
namespace ucsc {
using slices::kUcscPipes;
using slices::ucscReg;

constexpr unsigned kBlockCount = sizeof kUcscPipes / sizeof kUcscPipes[0];
static_assert(kBlockCount == 3 && kUcscPipes[2] == overlay::kCursorPipe, "the panel's base pair and its cursor");

// The control word: IGC enable and gamma 2.2; CSC enable; GC enable and gamma 2.2; the conversions from and to the pipe's integers,
// which any of these needs. kOwned: those fields whole. Un-premultiply (bits 0, 18) is never used: the base is opaque and the cursor's
// alpha is straight. Alpha dither (17) is not touched.
constexpr uint32_t kIgc = 1u << 1 | 1u << 9, kOn = 1u << 2, kGc = 1u << 4 | 1u << 6, kConvert = 1u << 20 | 1u << 21;
constexpr uint32_t kControl = kIgc | kOn | kGc | kConvert, kOwned = 0x702u | kOn | 0xf8u | kConvert;

// Q16.16 to an IEEE half float, rounded to nearest. The magnitude is below 2^15.
constexpr uint32_t half(int32_t q16)
{
  const uint32_t sign = q16 < 0 ? 0x8000u : 0, a = q16 < 0 ? 0u - uint32_t(q16) : uint32_t(q16);
  if (a < 4) return a ? sign | a << 8 : 0;   // below 2^-14: subnormal, in steps of 2^-24
  const unsigned top = 31 - unsigned(__builtin_clz(a));
  const uint32_t m = top <= 10 ? a << (10 - top) : (a + (1u << (top - 11))) >> (top - 10);
  return sign | (((top - 1) << 10) + (m - 1024));   // a mantissa rounded up to 2 carries into the exponent
}

// The block's words from +0. The coefficients are drm_msm_ucsc_csc's, the type of drm_msm_fp16_csc: half floats, two a word, low half
// first: rows for R, G, B of three gains and an offset, then the lowest and highest value of R, G, B and a fourth pair (the matrices of
// Qualcomm's display HAL, sde-drm/drm_plane.cpp csc_fp16_convert). That UCSC reads them as FP16's block does is inferred from the
// shared type. All zero: off.
struct Words {
  uint32_t w[kUcscWords] = {};
  constexpr bool operator==(const Words &) const = default;
};
constexpr Words words(const pcc::Matrix &linear)
{
  Words r;
  r.w[0] = kControl;
  for (unsigned o = 0; o < 3; ++o) {
    r.w[1 + 2 * o] = half(linear.m[o][0]) | half(linear.m[o][1]) << 16;
    r.w[2 + 2 * o] = half(linear.m[o][2]);
  }
  for (unsigned k = 7; k < kUcscWords; ++k) r.w[k] = half(pcc::kOne) << 16;   // 0 to 1
  return r;
}

struct Staged {
  uint32_t flush = 0;     // CTL_FLUSH bits of the pipes that scan
  unsigned refused = 0;
  uint32_t readback[kBlockCount][kUcscWords] = {};   // holds()
};
// Every pipe of the panel. One that is idle (the cursor, hidden) latches its words with the flush that starts it.
template <class Io>
Staged stage(Io &io, unsigned ctl, const Words &words)
{
  Staged s;
  const auto wr = [&](uint64_t pa, uint32_t v) { s.refused += !io.wr(pa, v); };
  uint32_t others = io.rd(slices::ctlReg(ctl, kCtlFetchActive)) | io.rd(slices::ctlReg(ctl, kCtlPipeActive));
  for (unsigned p : kUcscPipes) {
    const uint32_t active = 1u << kPipes[p].activeBit;
    if (others & active) s.flush |= 1u << kPipes[p].flushBit;
    others &= ~active;
    if (words.w[0])
      for (unsigned k = 1; k < kUcscWords; ++k) wr(ucscReg(p, k), words.w[k]);
    wr(ucscReg(p, 0), (io.rd(ucscReg(p, 0)) & ~kOwned) | words.w[0]);
  }
  s.refused += others != 0;   // a pipe of another owner scans here: never a picture tinted in parts
  return s;
}
// Whether the control words read back as staged. Qualcomm's driver reads that word alone, so the coefficients are only reported.
template <class Io>
bool holds(Io &io, Staged &s, const Words &words)
{
  bool same = true;
  for (unsigned b = 0; b < kBlockCount; ++b) {
    for (unsigned k = 0; k < kUcscWords; ++k) s.readback[b][k] = io.rd(ucscReg(kUcscPipes[b], k));
    same &= (s.readback[b][0] & kOwned) == words.w[0];
  }
  return same;
}

}  // namespace ucsc
}  // namespace pianodpu
