// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// Copyright (c) 2027, Leo Zhang.
// How the VIG pipes' scaler (QSEED3 v3.4) samples a desktop of another size: the filter, and where each pipe starts to read.
// axis() is yzddmr6/onepluspad-2pro-macos f54fbf6c57a8, drivers/soc/display/Sm8750Dpu/DpuScale.h (99dd20d1b7ff), adapted. That
// project's coefficient table is the vendor's and is not taken: the one here is computed from the formula below.
#pragma once
#include <stdint.h>

namespace pianodpu::scaler {

constexpr unsigned kPhaseBits = 21;
constexpr uint32_t kUnityStep = 1u << kPhaseBits;   // the scaler left on at 1:1 passes pixels unchanged
constexpr uint32_t phaseStep(uint32_t src, uint32_t dst)
{
  return uint32_t((uint64_t(src) << kPhaseBits) / dst);
}

// ------------------------------------------------------------------------------------------------------------------ the filter
// The separable filter takes four source pixels a direction, with weights from a memory of 33 words: one for each 1/64 of a pixel
// between the two middle ones, up to the half; the hardware mirrors the rest. A word has the weights of the pixels -1, 0, +1 and +2
// from the high byte down, in 1/256. The outer two are signed. The four add up to 256, and a middle weight of 256 is written as 0.
//
// The weights are the cubic convolution of R. Keys (1981) with a = -3/4:
//   |x| < 1:       (a + 2) |x|^3 - (a + 3) |x|^2 + 1
//   1 <= |x| < 2:  a |x|^3 - 5a |x|^2 + 8a |x| - 4a
// Of a = -0.4 to -1 and Lanczos-2, this one came closest to Lanczos-3 on text at all four sizes macOS offers (docs/drivers/dpu.md,
// "The scaler's filter"). It is not widened for a smaller picture: 9/8 is the largest desktop offered.
constexpr unsigned kFilterWords = 33, kFilterPhases = 64;

// 256 times the weight at a distance of n / 64 pixels, rounded.
constexpr int32_t keys(int32_t n)
{
  constexpr int32_t one = int32_t(kFilterPhases);
  // Four times the polynomial, in 1 / 64^3: whole numbers with a = -3/4.
  const int32_t v = n < one ? (5 * n - 9 * one) * n * n + 4 * one * one * one
                            : -3 * (((n - 5 * one) * n + 8 * one * one) * n - 4 * one * one * one);
  return (v + (v < 0 ? -2048 : 2048)) / 4096;
}
struct Filter {
  uint32_t word[kFilterWords] = {};
};
constexpr Filter makeFilter()
{
  Filter f;
  for (unsigned i = 0; i < kFilterWords; ++i) {
    const int32_t n = int32_t(i), one = int32_t(kFilterPhases);
    const int32_t before = keys(one + n), next = keys(one - n), after = keys(2 * one - n);
    const int32_t here = 256 - before - next - after;   // the largest takes the rounding
    f.word[i] = (uint32_t(before) & 0xffu) << 24 | (uint32_t(here) & 0xffu) << 16 | (uint32_t(next) & 0xffu) << 8 | (uint32_t(after) & 0xffu);
  }
  return f;
}
constexpr Filter kFilter = makeFilter();

// Linux _dpu_hw_setup_scaler3lite_lut: the words, then the swap, which the next flush takes with the pipe's other registers.
constexpr uint32_t kFilterBase = 0xa00 + 0x100, kFilterControl = 0xa00 + 0x4c, kFilterSwap = 1;
template <class Write>
void writeFilter(Write write)
{
  for (unsigned i = 0; i < kFilterWords; ++i) write(kFilterBase + 4 * i, kFilter.word[i]);
  write(kFilterControl, kFilterSwap);
}

// ------------------------------------------------------------------------------------------------------------------ the sampling
// Both pipes sample the picture on one grid, centred on the panel as a whole. A pipe keeps its own half of the source; the
// neighbours its filter needs from the other half are its pixel extension. Linux programs neither a start nor an extension, which
// showed as seams between the pipes of an OPPO Pad 4 Pro (99dd20d1b7ff).
constexpr uint32_t kSupportX = 5, kSupportY = 1;   // what the hardware holds on the near side of the middle two, across and down
constexpr int64_t kPhaseRound = 0x4000;            // half of 1/64: the hardware cuts a position down to the filter's steps

struct Axis {
  bool ok = false;
  uint32_t first = 0, count = 0;        // the pipe's own source pixels
  uint32_t step = 0, phase = 0;         // U3.21, U0.21
  uint32_t before = 0, after = 0;       // further ones it fetches on each side, inside the picture
  uint32_t preload = 0;                 // pixels in the filter before the first output; the picture's edge is repeated for the rest
  constexpr uint32_t fetched() const { return before + count + after; }
};
// The part [begin, begin + count) of `panel` pixels that show `source` ones.
constexpr Axis axis(uint32_t source, uint32_t panel, uint32_t begin, uint32_t count, uint32_t support)
{
  Axis a;
  if (!source || !panel || !count || begin >= panel || count > panel - begin) return a;
  a.first = uint32_t(uint64_t(begin) * source / panel);
  a.count = uint32_t(uint64_t(begin + count) * source / panel) - a.first;
  a.step = phaseStep(source, panel);
  if (!a.count || !a.step || a.step > 0xffffffu) return a;
  // Where the first and the last output pixel lie, in 1/2^21 of a source pixel, from the pipe's first and its last one. Arithmetic
  // shifts: a picture smaller than the panel starts left of its first pixel's centre.
  const int64_t start = ((int64_t(a.step) - int64_t(kUnityStep)) >> 1) + kPhaseRound + int64_t(uint64_t(begin) * a.step) - (int64_t(a.first) << kPhaseBits);
  const int64_t end = start + int64_t(uint64_t(count - 1) * a.step) - (int64_t(a.count - 1) << kPhaseBits);
  const int64_t wantBefore = int64_t(support) - (start >> kPhaseBits), wantAfter = (end >> kPhaseBits) + int64_t(support) + 1;
  if (wantBefore < 0 || wantAfter < 0) return a;
  const int64_t haveAfter = int64_t(source) - a.first - a.count;
  a.before = uint32_t(wantBefore < int64_t(a.first) ? wantBefore : int64_t(a.first));
  a.after = uint32_t(wantAfter < haveAfter ? wantAfter : haveAfter);
  const int64_t preload = int64_t(a.before) - wantBefore + 2 * int64_t(support + 1);
  if (preload < 0) return a;
  a.preload = uint32_t(preload);
  a.phase = uint32_t(uint64_t(start) & (kUnityStep - 1));
  a.ok = true;
  return a;
}

} // namespace pianodpu::scaler
