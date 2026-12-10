// SPDX-License-Identifier: GPL-2.0-or-later
// PianoDpu: the MDP core clock, owned for 144 Hz (docs/drivers/dpu-m3-144.md, "MDP clock ownership"). Portable; every register
// access goes through a Hal (the kernel's in DpuSlices.cpp, the timed register model in tests/dpu_model.h; tests/dpu_mdp_clock_host.cpp):
//   uint32_t rd(uint64_t pa)          a 32-bit load
//   bool wr(uint64_t pa, uint32_t v)  a 32-bit store, refused (false, nothing written) unless storeAllowed() says so
//   void delayUs(uint32_t us)         a short spin
//   uint64_t nowUs()                  a monotonic clock
//
// What the boot stages leave, and what 144 Hz needs. The fixed-120 qualification console read the MDP RCG (DISPCC +0x8150) at
// CMD 0, CFG 0x00100105: source 1 = PLL0, HID 5 = divide by 3 (docs/drivers/dpu-clkread.md:17-20); the stock Android clock summary
// read PLL0 at 1596 MHz, so the inherited core clock is 532 MHz. 144 Hz is admitted at 558.8 MHz (dpu-m3-144.md, ranked cause 1),
// and Linux votes its MDP OPP of 575 MHz at both 120 and 144 Hz: PLL0 at 1725 MHz through the same divide-by-3 (dpu-m3-bandwidth.md).
// So the 144 Hz transaction steps PLL0 between the two rates and changes nothing else: not the RCG, and not the link. PLL0's only
// consumer among the DISPCC clock sources is the MDP's; the DSI byte and pixel clocks come from the DSI PHY PLLs.
//
// Facts, read from linux-sm8750-latest at piano-v1.6.5 (the msm clock drivers, the specification only; no code taken):
//   - PLL0 is a Taycan ELU alpha PLL (drivers/clk/qcom/dispcc-sm8750.c:77-106) on the Lucid EVO register map and ops
//     (drivers/clk/qcom/clk-alpha-pll.h:200, 249-250). From DISPCC: MODE +0x00, OPMODE +0x04, STATUS +0x0c, L +0x10, ALPHA +0x14
//     (clk-alpha-pll.c:220-233). The MDP RCG is at +0x8150 (dispcc-sm8750.c:683-702) and every row of its table is PLL0 over 3,
//     532 and 575 MHz among them (:670-681); the other clock sources name the DSI, DP and PLL1/PLL2 parents (:172-326).
//   - the rate is the reference times L plus a 16-bit fraction: 19.2 MHz x (L[15:0] + ALPHA[15:0] / 65536)
//     (alpha_pll_lucid_evo_recalc_rate, clk-alpha-pll.c:2536-2551, with the L mask LUCID_EVO_PLL_L_VAL_MASK at :369), which the
//     decoder DpuClockRead.h already applies.
//   - a rate change, in this order (the sequence retune() mirrors): write L's low half and ALPHA, set the latch input (PLL_MODE
//     bit 14), wait one microsecond (two reference cycles), require the latch acknowledgement (bit 13), return the latch input to
//     0, then, the clock being enabled, wait for the lock detector (PLL_MODE bit 31: at most 1500 reads one microsecond apart) and
//     let the output settle 100 us. That is __alpha_pll_trion_set_rate (clk-alpha-pll.c:1796-1841) as the Taycan ELU ops reach it
//     (alpha_pll_lucid_5lpe_set_rate :2082-2088, clk_alpha_pll_lucid_evo_ops :2575-2584) with the two bits at :362-363; the lock
//     wait is wait_for_pll (:396-423) through wait_for_pll_enable_lock (:428-429).
//   - Linux raises the rail with the clock: it sets the OPP after the bandwidth vote (dpu_core_perf.c:382-399) and the MDP's
//     opp-575000000 requires rpmhpd NOM_L1 (sm8750.dtsi:4140-4143). Here the rail is only READ: DpuSlices.cpp refuses 144 unless MMCX stands at NOM_L1 (PianoDp owns the PIANO_MM_DISPLAY vote).
#pragma once
#include <stdint.h>
#include "DpuClockRead.h"

namespace pianodpu {
namespace mdpclock {

// The two core rates: what the boot stages leave, and Linux's MDP OPP.
constexpr uint64_t kInheritedMdpHz = 532000000, kHighMdpHz = 575000000;
constexpr uint32_t kDividerX2 = 6;   // the RCG's divider as DpuClockRead.h reads it: HID 5 is divide by 3

constexpr uint64_t kMode = kDispCc + 0x00, kL = kDispCc + 0x10, kAlpha = kDispCc + 0x14;
constexpr uint32_t kLField = 0xffffu, kAlphaField = 0xffffu;
constexpr uint32_t kLatchInput = 1u << 14, kAckLatch = 1u << 13, kLockDet = 1u << 31;
constexpr unsigned kLatchWaitUs = 1, kLockTimeoutUs = 1500, kSettleUs = 100;

struct Words {
  uint32_t l = 0, alpha = 0;
  bool valid = false;
};

// L and ALPHA for a PLL0 rate: exact, or invalid. Nothing is rounded: an inexact rate would make the core clock differ from the OPP.
constexpr Words wordsFor(uint64_t pllHz)
{
  const uint64_t whole = pllHz / clkread::kXoHz, rest = pllHz % clkread::kXoHz;
  const uint64_t alpha = rest ? rest * 65536 / clkread::kXoHz : 0;
  if (!whole || whole > kLField || (rest && alpha * clkread::kXoHz != rest * 65536)) return {};
  return {uint32_t(whole), uint32_t(alpha), true};
}
constexpr Words wordsForMdp(uint64_t mdpHz) { return wordsFor(mdpHz * kDividerX2 / 2); }
constexpr Words kInherited = wordsForMdp(kInheritedMdpHz), kHigh = wordsForMdp(kHighMdpHz);
static_assert(kInherited.valid && kInherited.l == 0x53 && kInherited.alpha == 0x2000, "1596 MHz: L 83, ALPHA 8192");
static_assert(kHigh.valid && kHigh.l == 0x59 && kHigh.alpha == 0xd800, "1725 MHz: L 89, ALPHA 55296");
static_assert(clkread::pllRate(kInherited.l, kInherited.alpha) == 1596000000 && clkread::pllRate(kHigh.l, kHigh.alpha) == 1725000000);
static_assert(!wordsForMdp(532000001).valid && !wordsFor(0).valid, "only rates the reference divides into exactly");

// The step's whole store list, as DpuSlices.h's guard is for the slices' writes: L's low half (the upper half is left as it reads:
// msm's L mask is the low 16 bits), ALPHA's 16 bits, and PLL_MODE with nothing but the latch input changed. `mode` and `l` are the
// words as they read now; the lock, active, offline and acknowledgement bits are the PLL's own and may move between two reads.
constexpr uint32_t kModeOwn = kLockDet | 1u << 30 | 1u << 29 | 1u << 28 | kAckLatch;
constexpr bool storeAllowed(uint64_t pa, uint32_t v, uint32_t mode, uint32_t l)
{
  if (pa == kL) return (v & ~kLField) == (l & ~kLField);
  if (pa == kAlpha) return !(v & ~kAlphaField);
  if (pa == kMode) return !((v ^ mode) & ~(kLatchInput | kModeOwn));
  return false;
}

enum class Fail : uint8_t {
  none, unreadable, rcgBusy, rcgOff, rcgSource, rcgDivider, pllOff, unrepresentable, store, readBack, latch, lock
};
// What a failure says. `restored`: a failed retune wrote the previous L/ALPHA back and found them locked.
constexpr const char *text(Fail f, bool restored)
{
  switch (f) {
    case Fail::unreadable: return "the DISPCC clock words did not read back";
    case Fail::rcgBusy: return "the MDP RCG is updating its registers";
    case Fail::rcgOff: return "the MDP clock root is off";
    case Fail::rcgSource: return "the MDP RCG does not run from PLL0";
    case Fail::rcgDivider: return "the MDP RCG does not divide PLL0 by 3";
    case Fail::pllOff: return "PLL0 is not locked and running";
    case Fail::unrepresentable: return "the rate has no exact L and ALPHA";
    case Fail::store: return "a PLL0 store was refused";
    case Fail::readBack: return "L and ALPHA did not read back as written";
    case Fail::latch:
      return restored ? "PLL0 did not acknowledge the latch; the previous L and ALPHA are back and locked"
                      : "PLL0 did not acknowledge the latch; the previous L and ALPHA are not restored";
    case Fail::lock:
      return restored ? "PLL0 did not lock in time; the previous L and ALPHA are back and locked"
                      : "PLL0 did not lock in time; the previous L and ALPHA are not restored";
    case Fail::none: return "ok";
  }
  return "ok";
}

struct Step {
  bool ok = false;                 // PLL0 is locked at the target and the RCG decodes it to the asked MDP rate
  Fail fail = Fail::none;
  const char *why = text(Fail::none, false);
  Words from, to;                  // PLL0's words before the step, and the target's
  unsigned writes = 0;             // stores this step made (0: PLL0 already ran at the target, nothing was written)
  unsigned lockUs = 0;             // the lock wait after the latch
  bool retuneStarted = false;
  bool restored = false;           // a failed step wrote the previous L and ALPHA back and found them locked
};

// One latch of `to`, Linux's order (clk-alpha-pll.c:1811-1839). Nothing is written unless the words are on the step's list.
template <class Hal>
Fail retune(Hal &hal, const Words &to, unsigned &writes, unsigned &lockUs)
{
  const uint32_t l = hal.rd(kL);
  if (!hal.wr(kL, (l & ~kLField) | to.l) || !hal.wr(kAlpha, to.alpha)) return Fail::store;
  writes += 2;
  if ((hal.rd(kL) & kLField) != to.l || (hal.rd(kAlpha) & kAlphaField) != to.alpha) return Fail::readBack;
  if (!hal.wr(kMode, hal.rd(kMode) | kLatchInput)) return Fail::store;   // latch the input
  ++writes;
  hal.delayUs(kLatchWaitUs);
  if (!(hal.rd(kMode) & kAckLatch)) {
    // No acknowledgement: clear the latch input again (best effort) so the restore's own latch has a rising edge.
    if (hal.wr(kMode, hal.rd(kMode) & ~kLatchInput)) ++writes;
    return Fail::latch;
  }
  if (!hal.wr(kMode, hal.rd(kMode) & ~kLatchInput)) return Fail::store;   // return the latch input to 0
  ++writes;
  const uint64_t start = hal.nowUs();
  while (!(hal.rd(kMode) & kLockDet)) {
    if (hal.nowUs() - start >= kLockTimeoutUs) return Fail::lock;
    hal.delayUs(1);
  }
  lockUs = unsigned(hal.nowUs() - start);
  hal.delayUs(kSettleUs);   // the output settles
  return Fail::none;
}

// Take the MDP core clock to `mdpHz` through PLL0, with the RCG left as it is: refused (nothing written) unless the RCG still
// selects PLL0 over 3 and PLL0 is locked and running; on a failed retune the previous L and ALPHA are written back the same way.
// PLL0 already running at the target is a success without a store.
template <class Hal>
Step step(Hal &hal, uint64_t mdpHz)
{
  Step s;
  auto fail = [&](Fail f) {
    s.fail = f;
    s.why = text(f, s.restored);
    return s;
  };
  // DISPCC behind the survey's gate (readPath ran first). The CRM window is not this step's: not read.
  ClockGate gate;
  gate.readable = true;
  gate.nonGdscAhb = 1u << 31;
  const auto load = [&](uint64_t pa) { return hal.rd(pa); };
  const clkread::Clocks before = clkread::capture(gate, load);
  const clkread::ClockWords &w = before.words;
  s.to = wordsForMdp(mdpHz);
  if (w.pllMode == clkread::kUnread || w.pllL == clkread::kUnread || w.pllAlpha == clkread::kUnread || w.cmd == clkread::kUnread ||
      w.cfg == clkread::kUnread)
    return fail(Fail::unreadable);
  if (!before.pllHz) return fail(Fail::pllOff);
  if (w.cmd & 1u) return fail(Fail::rcgBusy);
  if (w.cmd >> 31) return fail(Fail::rcgOff);
  if (clkread::source(w.cfg) != 1) return fail(Fail::rcgSource);
  if (clkread::dividerX2(w.cfg) != kDividerX2) return fail(Fail::rcgDivider);
  if (!s.to.valid) return fail(Fail::unrepresentable);
  s.from = {w.pllL & kLField, w.pllAlpha & kAlphaField, true};
  if (s.from.l == s.to.l && s.from.alpha == s.to.alpha) {
    s.ok = true;
    s.why = text(Fail::none, false);
    return s;   // already there
  }
  s.retuneStarted = true;
  Fail f = retune(hal, s.to, s.writes, s.lockUs);
  const clkread::Clocks after = clkread::capture(gate, load);
  if (f == Fail::none && (after.pllHz != clkread::pllRate(s.to.l, s.to.alpha) || after.mdpHz != mdpHz)) f = Fail::readBack;
  if (f == Fail::none) {
    s.ok = true;
    return s;
  }
  // The retune failed: the previous words back, the same way.
  unsigned lockUs = 0;
  s.restored = retune(hal, s.from, s.writes, lockUs) == Fail::none &&
               clkread::capture(gate, load).pllHz == clkread::pllRate(s.from.l, s.from.alpha);
  return fail(f);
}

}  // namespace mdpclock
}  // namespace pianodpu
