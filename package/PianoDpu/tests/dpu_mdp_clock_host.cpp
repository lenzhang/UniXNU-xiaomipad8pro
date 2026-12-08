// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoDpu's MDP core clock step (DpuMdpClock.h) on a small PLL model: the L/ALPHA math at both rates, the
// store guard's list, the step's sequence through the ELU hardware (latch input, acknowledgement, lock detector), the rate
// read back through the clkread decoder, a failed step writing the previous L and ALPHA back, and the refusals (the RCG not
// from PLL0 or not dividing by 3, busy or off, PLL0 not running, a rate with no exact L and ALPHA, an unreadable word, a
// write that does not read back).
//   c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. dpu_mdp_clock_host.cpp -o /tmp/dpu_mdp_clock_host && /tmp/dpu_mdp_clock_host
#include "DpuMdpClock.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <utility>
#include <vector>

using namespace pianodpu;

namespace {

unsigned checks, failures;
#define CHECK(expr) do { ++checks; if (!(expr)) { ++failures; std::printf("FAIL line %d: %s\n", __LINE__, #expr); } } while (0)

// PLL0 and the MDP RCG with the ELU rate-change hardware: a rate input write drops the lock detector, a latch input write is
// acknowledged, a latch release locks unless a fault is injected. Time moves only with delayUs, as the Hal contract says.
struct Pll {
  std::map<uint64_t, uint32_t> regs;
  std::vector<std::pair<uint64_t, uint32_t>> stores;
  unsigned ackFailures = 0, lockFailures = 0;
  bool dropWrites = false;    // accepted stores whose hardware read-back does not change
  uint64_t us = 0;

  Pll()
  {
    regs[kDispCc + kCcMdpRcg] = 0;
    regs[kDispCc + kCcMdpRcg + 4] = 0x00100105u;   // source 1 = PLL0, HID 5 = divide by 3 (what the boot stages leave)
    regs[mdpclock::kMode] = 0x80000001u;
    regs[mdpclock::kMode + 4] = 1;                 // OPMODE: the PLL is on
    regs[mdpclock::kMode + 8] = 0;
    regs[mdpclock::kL] = mdpclock::kInherited.l;    // 1596 MHz: the inherited 532 MHz core
    regs[mdpclock::kAlpha] = mdpclock::kInherited.alpha;
  }
  uint32_t rd(uint64_t pa)
  {
    auto it = regs.find(pa);
    return it == regs.end() ? clkread::kUnread : it->second;
  }
  bool wr(uint64_t pa, uint32_t v)
  {
    if (!mdpclock::storeAllowed(pa, v, rd(mdpclock::kMode), rd(mdpclock::kL))) return false;
    stores.push_back({pa, v});
    if (dropWrites) return true;
    const uint32_t previous = regs[pa];
    regs[pa] = v;
    if (pa != mdpclock::kMode) {
      regs[mdpclock::kMode] &= ~mdpclock::kLockDet;   // the rate input moved
    } else if (v & mdpclock::kLatchInput) {
      if (ackFailures) --ackFailures;
      else regs[pa] |= mdpclock::kAckLatch;
    } else if (!(previous & mdpclock::kAckLatch)) {
      // a latch input cleared without an acknowledgement: no release, so no lock (the step failed at the latch)
    } else if (lockFailures) {
      --lockFailures;
    } else {
      regs[pa] |= mdpclock::kLockDet;
    }
    return true;
  }
  void delayUs(uint32_t u) { us += u; }
  uint64_t nowUs() const { return us; }
};

ClockGate gate()
{
  ClockGate g;
  g.readable = true;
  g.nonGdscAhb = 1u << 31;   // the CRM window is not the step's: gated
  return g;
}

void rateMath()
{
  CHECK(mdpclock::kInherited.valid && mdpclock::kHigh.valid);
  CHECK(clkread::pllRate(mdpclock::kInherited.l, mdpclock::kInherited.alpha) == 1596000000);
  CHECK(clkread::pllRate(mdpclock::kHigh.l, mdpclock::kHigh.alpha) == 1725000000);
  CHECK(clkread::pllRate(mdpclock::kInherited.l, mdpclock::kInherited.alpha) * 2 / mdpclock::kDividerX2 == 532000000);
  CHECK(clkread::pllRate(mdpclock::kHigh.l, mdpclock::kHigh.alpha) * 2 / mdpclock::kDividerX2 == 575000000);
  const mdpclock::Words high = mdpclock::wordsForMdp(575000000);
  CHECK(high.valid && high.l == 0x59 && high.alpha == 0xd800);
  const mdpclock::Words inherited = mdpclock::wordsForMdp(532000000);
  CHECK(inherited.valid && inherited.l == 0x53 && inherited.alpha == 0x2000);
  // Nothing is rounded: a rate the reference does not divide into exactly has no words.
  CHECK(!mdpclock::wordsForMdp(532000001).valid && !mdpclock::wordsForMdp(575000001).valid);
  CHECK(!mdpclock::wordsForMdp(0).valid && !mdpclock::wordsFor(0).valid);
  CHECK(mdpclock::wordsFor(clkread::kXoHz).valid);                              // 19.2 MHz: L 1, ALPHA 0
  CHECK(!mdpclock::wordsFor(clkread::kXoHz * (mdpclock::kLField + 1ull)).valid);   // L does not fit the field
}

void guardMatrix()
{
  const uint32_t mode = 0x80000001u, l = 0x53;
  CHECK(mdpclock::storeAllowed(mdpclock::kL, 0x59, mode, l));
  CHECK(mdpclock::storeAllowed(mdpclock::kL, (l & ~mdpclock::kLField) | 0x59, mode, l));   // the upper half as it reads
  CHECK(!mdpclock::storeAllowed(mdpclock::kL, 0x59 | (1u << 16), mode, l));                // the upper half moves
  CHECK(mdpclock::storeAllowed(mdpclock::kAlpha, 0xd800, mode, l));
  CHECK(!mdpclock::storeAllowed(mdpclock::kAlpha, 0xd800 | (1u << 16), mode, l));
  CHECK(mdpclock::storeAllowed(mdpclock::kMode, mode | mdpclock::kLatchInput, mode, l));   // the latch input
  CHECK(mdpclock::storeAllowed(mdpclock::kMode, mode, mode, l));                            // its return to 0
  CHECK(mdpclock::storeAllowed(mdpclock::kMode, mode & ~mdpclock::kLockDet, mode, l));     // the lock detector's own bit
  CHECK(mdpclock::storeAllowed(mdpclock::kMode, mode | mdpclock::kAckLatch, mode, l));     // the acknowledgement's own bit
  CHECK(!mdpclock::storeAllowed(mdpclock::kMode, mode | (1u << 20), mode, l));             // a bit that is not the step's
  CHECK(!mdpclock::storeAllowed(kDispCc + kCcMdpRcg, 0, mode, l));                         // not a PLL0 register
  CHECK(!mdpclock::storeAllowed(mdpclock::kMode + 8, 1, mode, l));                         // STATUS is not written
}

void stepSequence()
{
  Pll io;
  const auto high = mdpclock::step(io, mdpclock::kHighMdpHz);
  CHECK(high.ok && high.fail == mdpclock::Fail::none && high.writes == 4 && high.lockUs == 0);
  CHECK(high.from.l == 0x53 && high.from.alpha == 0x2000 && high.to.l == 0x59 && high.to.alpha == 0xd800);
  CHECK(io.stores.size() == 4 && io.stores[0].first == mdpclock::kL && io.stores[1].first == mdpclock::kAlpha);
  CHECK(io.stores[2].first == mdpclock::kMode && io.stores[2].second & mdpclock::kLatchInput);
  CHECK(io.stores[3].first == mdpclock::kMode && !(io.stores[3].second & mdpclock::kLatchInput));
  CHECK(io.regs[mdpclock::kL] == 0x59 && io.regs[mdpclock::kAlpha] == 0xd800);
  CHECK(io.regs[mdpclock::kMode] & mdpclock::kLockDet);
  const auto load = [&](uint64_t pa) { return io.rd(pa); };
  const clkread::Clocks clocks = clkread::capture(gate(), load);
  CHECK(std::strcmp(clocks.status, "ok") == 0 && std::strcmp(clocks.pllStatus, "ok") == 0);
  CHECK(clocks.pllHz == 1725000000 && clocks.mdpHz == 575000000);

  const auto again = mdpclock::step(io, mdpclock::kHighMdpHz);   // PLL0 already runs there: no store
  CHECK(again.ok && again.writes == 0 && io.stores.size() == 4);
  const auto back = mdpclock::step(io, mdpclock::kInheritedMdpHz);
  CHECK(back.ok && back.writes == 4 && io.regs[mdpclock::kL] == 0x53 && io.regs[mdpclock::kAlpha] == 0x2000);
  CHECK(clkread::capture(gate(), load).mdpHz == 532000000);
  CHECK(clkread::capture(gate(), load).crm.version == clkread::kUnread);   // the step does not read the CRM
}

void faults()
{
  const auto load = [](Pll &io) { return [&io](uint64_t pa) { return io.rd(pa); }; };

  Pll io;
  io.lockFailures = 1;   // the step's release never locks (the lock wait times out); the restore's release does
  const auto lockedBack = mdpclock::step(io, mdpclock::kHighMdpHz);
  CHECK(!lockedBack.ok && lockedBack.fail == mdpclock::Fail::lock && lockedBack.restored && lockedBack.writes == 8);
  CHECK(std::strcmp(lockedBack.why, mdpclock::text(mdpclock::Fail::lock, true)) == 0);
  CHECK(io.regs[mdpclock::kL] == 0x53 && io.regs[mdpclock::kAlpha] == 0x2000);
  CHECK(io.regs[mdpclock::kMode] & mdpclock::kLockDet);
  CHECK(clkread::capture(gate(), load(io)).pllHz == 1596000000 && clkread::capture(gate(), load(io)).mdpHz == 532000000);

  io = Pll();
  io.lockFailures = 2;   // the restore's release never locks either
  const auto stuck = mdpclock::step(io, mdpclock::kHighMdpHz);
  CHECK(!stuck.ok && stuck.fail == mdpclock::Fail::lock && !stuck.restored);
  CHECK(std::strcmp(stuck.why, mdpclock::text(mdpclock::Fail::lock, false)) == 0);

  io = Pll();
  io.ackFailures = 1;    // the step's latch is never acknowledged; the restore's latch is
  const auto latch = mdpclock::step(io, mdpclock::kHighMdpHz);
  CHECK(!latch.ok && latch.fail == mdpclock::Fail::latch && latch.restored);
  // The unacknowledged latch input was cleared before the restore, so the restore's own latch has a rising edge: two latch
  // input stores with a clear between, and bit 14 low at the end.
  {
    unsigned rises = 0, falls = 0;
    bool high = false;
    for (const auto &st : io.stores) {
      if (st.first != mdpclock::kMode) continue;
      const bool now = st.second & mdpclock::kLatchInput;
      rises += now && !high;
      falls += !now && high;
      high = now;
    }
    CHECK(rises == 2 && falls == 2 && !high && !(io.regs[mdpclock::kMode] & mdpclock::kLatchInput));
  }
  CHECK(std::strcmp(latch.why, mdpclock::text(mdpclock::Fail::latch, true)) == 0);
  CHECK(io.regs[mdpclock::kL] == 0x53 && io.regs[mdpclock::kAlpha] == 0x2000 && (io.regs[mdpclock::kMode] & mdpclock::kLockDet));

  io = Pll();
  io.ackFailures = 2;    // neither latch is acknowledged
  const auto noAck = mdpclock::step(io, mdpclock::kHighMdpHz);
  CHECK(!noAck.ok && noAck.fail == mdpclock::Fail::latch && !noAck.restored);
  CHECK(!(io.regs[mdpclock::kMode] & mdpclock::kLatchInput));   // the failed latch leaves bit 14 clear

  io = Pll();
  io.dropWrites = true;   // the hardware takes the stores but nothing reads back
  const auto dropped = mdpclock::step(io, mdpclock::kHighMdpHz);
  CHECK(!dropped.ok && dropped.fail == mdpclock::Fail::readBack && !dropped.restored && dropped.writes == 6);
  CHECK(io.stores.size() == 6);   // two for the step, the restore's L, ALPHA, latch input and its clearing
  // The restore writes the previous words back (they read back as-is), but this hardware never acknowledges the latch
  // either, so the restore reports a latch failure and the step stays failed.
  CHECK(io.regs[mdpclock::kL] == 0x53 && io.us >= mdpclock::kLatchWaitUs);
}

void refusals()
{
  auto refused = [](Pll &io, uint64_t mdpHz, mdpclock::Fail expected) {
    const auto s = mdpclock::step(io, mdpHz);
    CHECK(!s.ok && s.fail == expected && std::strcmp(s.why, mdpclock::text(expected, false)) == 0);
    CHECK(s.writes == 0 && io.stores.empty());
  };
  Pll io;
  io.regs[kDispCc + kCcMdpRcg + 4] = 0x00100305;   // source 3: not PLL0
  refused(io, mdpclock::kHighMdpHz, mdpclock::Fail::rcgSource);
  io = Pll();
  io.regs[kDispCc + kCcMdpRcg + 4] = 0x00100103;   // HID 3: divide by 2, not by 3
  refused(io, mdpclock::kHighMdpHz, mdpclock::Fail::rcgDivider);
  io = Pll();
  io.regs[kDispCc + kCcMdpRcg] = 1;                // the RCG is updating its registers
  refused(io, mdpclock::kHighMdpHz, mdpclock::Fail::rcgBusy);
  io = Pll();
  io.regs[kDispCc + kCcMdpRcg] = 0x80000000;       // the clock root is off
  refused(io, mdpclock::kHighMdpHz, mdpclock::Fail::rcgOff);
  io = Pll();
  io.regs[mdpclock::kMode] = 0x00000001;           // running but not locked
  refused(io, mdpclock::kHighMdpHz, mdpclock::Fail::pllOff);
  io = Pll();
  io.regs[mdpclock::kMode + 4] = 0;                // OPMODE off
  refused(io, mdpclock::kHighMdpHz, mdpclock::Fail::pllOff);
  io = Pll();
  io.regs.erase(mdpclock::kL);                     // a word the gate cannot read
  refused(io, mdpclock::kHighMdpHz, mdpclock::Fail::unreadable);
  io = Pll();
  refused(io, 575000001, mdpclock::Fail::unrepresentable);   // no exact L and ALPHA
  io = Pll();
  const auto same = mdpclock::step(io, 532000000);           // already the running rate: a success without a store
  CHECK(same.ok && same.writes == 0 && io.stores.empty());
}

}  // namespace

int main()
{
  rateMath();
  guardMatrix();
  stepSequence();
  faults();
  refusals();
  std::printf("PianoDpu MDP clock step: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}
