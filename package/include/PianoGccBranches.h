// SPDX-License-Identifier: BSD-2-Clause-Patent
// The serial engines' branch votes in the application processor's word GCC + 0x52008 (QUP1's wrapper and the I2C master hub), counted.
//
// Several drivers need the same wrapper clocks: PianoTouch's SPI engine and the USB-C switch's I2C engine both sit in QUP1. Linux counts
// the users of each clock (clk.c) and the clock goes off with the last one; here the count is one byte per bit of the word, next to the
// word's lock (sm8750_gcc_vote_owner, both in PianoA830). An engine's register read with its clock off stops the bus, so a driver must
// never clear a bit another one still counts on, and never restore a word it read before.
//
// What the boot chain left on and no driver counts is taken off by the owner of the wrapper when it gives its own clocks back, as
// Linux's clk_disable_unused and gcc_sync_state do: PianoTouch for QUP1, PianoAudio for the hub. On piano those are the engines of buses
// whose pins are driven by hand: the backlight's (hub engine 3) and the lower pack's gauge (QUP1 engine 5).
//
// Bits: Linux drivers/clk/qcom/gcc-sm8750.c (facts only). Pure functions on the word; the caller holds the lock word around its read,
// the call and its write. Host test: package/include/tests/gcc_branches_host.cpp.
#pragma once
#include <stdint.h>

extern "C" {
extern volatile uint32_t sm8750_gcc_vote_owner;       // who changes GCC's vote words now, 0: nobody
extern volatile uint8_t sm8750_gcc_branch_users[32];  // the users of each bit of 0x52008, under that word
}

namespace pianogcc {

constexpr uint32_t kBranchVote = 0x52008;
constexpr uint32_t kHub = 3u << 7;                      // gcc_qupv3_i2c_s_ahb, gcc_qupv3_i2c_core
constexpr uint32_t kHubEngines = 0xffu << 10;           // gcc_qupv3_i2c_s0 .. s7
constexpr uint32_t kQup1 = 0xfu << 18;                  // gcc_qupv3_wrap1_core_2x, _core, _wrap_1_m_ahb, _wrap_1_s_ahb
constexpr uint32_t kQup1Engines = 0x7fu << 22;          // gcc_qupv3_wrap1_s0 .. s6
constexpr uint32_t hubEngine(unsigned n) { return 1u << (10 + n); }
constexpr uint32_t qup1Engine(unsigned n) { return 1u << (22 + n); }

// One more user of each of `bits`: the word to write.
inline uint32_t taken(volatile uint8_t *users, uint32_t word, uint32_t bits)
{
  for (unsigned i = 0; i < 32; ++i)
    if ((bits >> i & 1) && users[i] != UINT8_MAX) users[i] = uint8_t(users[i] + 1);
  return word | bits;
}

// One user less of each of `bits`: those nobody uses any more leave the word, and with them the engines in `wrapper` that no driver ever
// counted.
inline uint32_t given(volatile uint8_t *users, uint32_t word, uint32_t bits, uint32_t wrapper)
{
  for (unsigned i = 0; i < 32; ++i) {
    const uint32_t bit = 1u << i;
    if ((bits & bit) && users[i]) users[i] = uint8_t(users[i] - 1);
    if (((bits | wrapper) & bit) && !users[i]) word &= ~bit;
  }
  return word;
}

}  // namespace pianogcc
