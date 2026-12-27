// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos dd442b98652b41a21fec65b171d2de1b86985e3e drivers/soc/display/Sm8750Dpu/DpuUbwc.h
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// MDSS top's half of a compressed (UBWC 5.0) surface: how the tiles' bank swizzle and macrotiles were laid out by whoever wrote them.
// One setting for every pipe, outside the DPU's own registers. A pipe's own words (DpuFlip.h, DpuExternal.h) only say that a frame is
// compressed. The boot loader shows plain rows and nobody else programs these: with them unset the flags still decode, so tiles of
// one colour are right, but every tile with a payload is black, and UBWC_ERROR_STATUS stays 0 (pad1, filmed 2026-12-27).
// Values: Linux msm_mdss.c msm_mdss_6x_setup_ubwc for ubwc_config.c's ubwc_5_0_hbb16 (sm8750); the GPU that writes the tiles is set
// up alike (PianoA830 A830Regs.h, A830_UBWC_*; tests/dpu_flip_host.cpp compares the two).
#pragma once
#include "DpuHw.h"

namespace pianodpu::ubwc {

struct MdssWord {
  uint32_t offset, value;
};
constexpr uint32_t kSwizzle = 6;            // bank swizzle levels 2 and 3
constexpr uint32_t kHighestBankBit = 16;    // LPDDR5X, 8 channels
constexpr uint32_t kMacrotile8 = 1, kBankSpread = 1;
constexpr uint32_t kVersionTag = 4;         // UBWC 5.0 (qcom_ubwc_version_tag)
constexpr MdssWord kMdssWords[] = {
  {0x144, kSwizzle | kBankSpread << 3 | (kHighestBankBit - 13) << 4 | kMacrotile8 << 12},   // UBWC_STATIC
  {0x150, kVersionTag},                                                                     // UBWC_CTRL_2
  {0x154, 1},                                                                               // UBWC_PREDICTION_MODE
};
static_assert(kMdssWords[0].value == 0x103e);

constexpr bool isMdssWord(uint64_t pa)
{
  for (const MdssWord &w : kMdssWords)
    if (pa == kMdss + w.offset) return true;
  return false;
}
// The registers a flip may store to: the DPU, and of MDSS top these words alone.
constexpr bool storable(uint64_t pa)
{
  return !(pa & 3u) && ((pa >= kMdp && pa <= kMdp + kMdpBytes - 4) || isMdssWord(pa));
}

// Before a compressed frame is staged: the decoder's words as the tiles need them, read back. They take effect at once, not at a
// latch, but are only stored when they differ, so never under a compressed frame, and rows do not use them. False: they do not
// hold, and the frame has to be refused (its producer has rows, or keeps the frame before). told: the caller's count of lines logged.
template <class Hw>
bool programDecoder(Hw &hw, unsigned &told)
{
  uint32_t was[3];
  bool right = true;
  for (unsigned i = 0; i < 3; ++i) right &= (was[i] = hw.rd(kMdss + kMdssWords[i].offset)) == kMdssWords[i].value;
  if (right) return true;
  for (const MdssWord &w : kMdssWords) hw.wr(kMdss + w.offset, w.value);
  hw.barrier();
  uint32_t now[3];
  right = true;
  for (unsigned i = 0; i < 3; ++i) right &= (now[i] = hw.rd(kMdss + kMdssWords[i].offset)) == kMdssWords[i].value;
  if (told < 8) {
    ++told;
    hw.note("MDSS UBWC decoder: static %08x ctrl2 %08x prediction %08x -> %08x %08x %08x%s", was[0], was[1], was[2], now[0], now[1],
            now[2], right ? "" : " (not taken: compressed frames refused)");
  }
  return right;
}

}  // namespace pianodpu::ubwc
