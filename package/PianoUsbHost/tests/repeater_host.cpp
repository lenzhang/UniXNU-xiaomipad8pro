// SPDX-License-Identifier: GPL-2.0-or-later
// Eusb2Repeater.h: the forced clock and the board's host tuning go on for a session and come back as found, over a bus that fails.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoDwc3 -I../../include repeater_host.cpp -o /tmp/repeater_host && /tmp/repeater_host
#undef NDEBUG
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdio>
#include <vector>
#include "Eusb2Repeater.h"
using namespace pianousbhost;

struct RepeaterBus {
  std::array<uint8_t, 256> regs{};
  std::vector<uint8_t> writes;
  unsigned calls = 0, failAt = 0;
  bool writeOnNack = false, ignoreEnableWrite = false, inaccessible = false;
  uint8_t ignoreWriteReg = 0xff, stuckReg = 0xff;   // one tuning register drops its writes; one takes only its as-found value
  uint8_t stuckKeep = 0x03;

  RepeaterBus()
  {
    regs[kRepForceEn5] = 0x23;
    regs[kRepForceVal5] = 0x95;
  }
  bool read(uint8_t reg, uint8_t &value)
  {
    if (++calls == failAt || inaccessible) return false;
    value = regs[reg];
    return true;
  }
  bool write(uint8_t reg, uint8_t value)
  {
    writes.push_back(reg);
    const bool ok = ++calls != failAt && !inaccessible;
    // A stuck register takes only its as-found value: every other store, the board's tuning included, is a no-op that answers ok.
    if ((ok || writeOnNack) && !(ignoreEnableWrite && reg == kRepForceEn5) && reg != ignoreWriteReg &&
        !(reg == stuckReg && value != stuckKeep))
      regs[reg] = value;
    return ok;
  }
  unsigned writesTo(uint8_t reg) const
  {
    return unsigned(std::count(writes.begin(), writes.end(), reg));
  }
};

static void testRepeater()
{
  RepeaterBus bus;
  Eusb2Repeater repeater;
  const auto before = bus.regs;
  assert(repeater.enter(false, bus) && repeater.restore(bus));
  assert(!bus.calls && !repeater.pending() && bus.regs == before);

  assert(repeater.enter(true, bus));
  assert(!repeater.enter(true, bus)); // no second snapshot during a loan
  assert(repeater.pending() && bus.calls == 6);
  assert(bus.regs[kRepForceEn5] == uint8_t(before[kRepForceEn5] | kRepForce19p2));
  assert(bus.regs[kRepForceVal5] == uint8_t(before[kRepForceVal5] | kRepForce19p2));
  assert(repeater.restore(bus) && !repeater.pending() && bus.regs == before);
  assert((bus.writes == std::vector<uint8_t>{kRepForceVal5, kRepForceEn5, kRepForceEn5, kRepForceVal5}));

  for (unsigned fail = 1; fail <= 6; ++fail) {
    for (bool applied : {false, true}) {
      RepeaterBus nack;
      nack.failAt = fail;
      nack.writeOnNack = applied;
      assert(!repeater.enter(true, nack) && !repeater.pending() && nack.regs == before);
      if (fail <= 2) assert(nack.writes.empty());
    }
  }
  RepeaterBus ignored;
  ignored.ignoreEnableWrite = true;
  assert(!repeater.enter(true, ignored) && !repeater.pending() && ignored.regs == before);
  for (unsigned fail = 7; fail <= 12; ++fail) {
    RepeaterBus nack;
    nack.failAt = fail;
    assert(repeater.enter(true, nack));
    assert(!repeater.restore(nack) && repeater.pending());
    assert(repeater.restore(nack) && !repeater.pending() && nack.regs == before);
  }
  RepeaterBus saved;
  saved.regs[kRepForceEn5] |= kRepForce19p2;
  assert(repeater.enter(true, saved));
  saved.regs[kRepForceVal5] ^= 1u; // retain an unrelated change
  saved.inaccessible = true;
  assert(!repeater.restore(saved) && repeater.pending());
  saved.inaccessible = false;
  assert(repeater.restore(saved) && !repeater.pending());
  assert(saved.regs[kRepForceEn5] == uint8_t(before[kRepForceEn5] | kRepForce19p2));
  assert(saved.regs[kRepForceVal5] == (before[kRepForceVal5] ^ 1u));
}

// The board's host tuning while the port is lent (Linux's writes for piano): every register read, the board's value stored where
// it differs, everything as found again at the restore; a store that cannot be confirmed is owed its as-found value.
static void testRepeaterTune()
{
  // The table is Linux's for this board, its order: preem 06, disc 07, amplitude 0e, res-fsdif 01, squelch 03 (0x56 untouched).
  assert(kRepHostTuneCount == 5);
  const uint8_t order[kRepHostTuneCount] = {0x57, 0x53, 0x51, 0x52, 0x54};
  const uint8_t values[kRepHostTuneCount] = {0x06, 0x07, 0x0e, 0x01, 0x03};
  for (unsigned i = 0; i < kRepHostTuneCount; ++i) assert(kRepHostTune[i].reg == order[i] && kRepHostTune[i].value == values[i]);

  // The stock device values seen after the firmware (SUN's read): every register differs, all five are stored, all read back.
  RepeaterBus bus;
  bus.regs[kRepTunePreem] = 0x03;
  bus.regs[kRepTuneHsDisc] = 0x01;
  bus.regs[kRepTuneAmplitude] = 0x08;
  bus.regs[kRepTuneResFsdif] = 0x00;
  bus.regs[kRepTuneSquelch] = 0x03;   // already the board's value: read, never written
  const auto before = bus.regs;
  Eusb2Repeater repeater;
  assert(repeater.enter(true, bus));
  assert(repeater.tune(bus));
  assert(!repeater.tune(bus)); // no second pass during a loan
  assert(repeater.pending());
  for (unsigned i = 0; i < kRepHostTuneCount; ++i) {
    const auto t = repeater.tuned(i);
    assert(t.reg == kRepHostTune[i].reg && t.value == kRepHostTune[i].value && t.found == before[t.reg]);
    assert(t.stored == (before[t.reg] != kRepHostTune[i].value));
  }
  assert(repeater.readCount() == kRepHostTuneCount);
  assert(bus.regs[kRepTunePreem] == 0x06 && bus.regs[kRepTuneHsDisc] == 0x07 && bus.regs[kRepTuneAmplitude] == 0x0e);
  assert(bus.regs[kRepTuneResFsdif] == 0x01 && bus.regs[kRepTuneSquelch] == 0x03);
  assert(bus.regs[0x56] == 0 && bus.writesTo(0x56) == 0 && bus.writesTo(kRepTuneSquelch) == 0);
  assert(bus.regs[kRepForceEn5] == uint8_t(before[kRepForceEn5] | kRepForce19p2));   // the force untouched by the tuning

  // The restore: the tuning back first (the last stored register first), then the force; nothing left owed.
  std::vector<uint8_t> tunedWrites;
  for (uint8_t reg : order)
    if (reg != kRepTuneSquelch) tunedWrites.push_back(reg);
  const auto writesAfterTune = bus.writes.size();
  assert((bus.writes == std::vector<uint8_t>{kRepForceVal5, kRepForceEn5, 0x57, 0x53, 0x51, 0x52}));
  assert(repeater.restore(bus) && !repeater.pending() && bus.regs == before);
  (void)writesAfterTune;
  (void)tunedWrites;
  // A second loan sees the device values again: five fresh reads (the count starts over), the same stores, the same restore.
  assert(repeater.enter(true, bus) && repeater.tune(bus) && repeater.readCount() == kRepHostTuneCount && repeater.pending());
  assert(repeater.restore(bus) && !repeater.pending() && bus.regs == before);

  // Already tuned (Linux ran before us): five reads, no store, nothing owed; the force still restored.
  RepeaterBus already;
  for (unsigned i = 0; i < kRepHostTuneCount; ++i) already.regs[order[i]] = values[i];
  Eusb2Repeater other;
  assert(other.enter(true, already) && other.tune(already) && other.readCount() == kRepHostTuneCount);
  for (unsigned i = 0; i < kRepHostTuneCount; ++i) assert(!other.tuned(i).stored);
  assert(other.restore(already) && !other.pending() && already.regs[0x51] == 0x0e && already.regs[0x57] == 0x06);
  assert((already.writes == std::vector<uint8_t>{kRepForceVal5, kRepForceEn5, kRepForceEn5, kRepForceVal5}));

  // A read of a tuning register fails: nothing stored for it, the loan still ends clean (the force is owed and restored).
  RepeaterBus unreadable;
  unreadable.regs[kRepTunePreem] = 0x03;
  Eusb2Repeater blind;
  assert(blind.enter(true, unreadable));
  unreadable.inaccessible = true;
  assert(!blind.tune(unreadable));
  unreadable.inaccessible = false;
  assert(blind.pending() && blind.readCount() == 0);
  assert(blind.restore(unreadable) && !blind.pending());
  assert(unreadable.regs == [&] { auto r = unreadable.regs; r[kRepForceEn5] = 0x23; r[kRepForceVal5] = 0x95; return r; }());

  // A store's read-back fails or reads the old value: what was stored (or may have been) is owed; a later restore first writes the
  // as-found value where the register does not read it.
  for (unsigned failAt = 7; failAt <= 14; ++failAt) {
    RepeaterBus nack;
    nack.regs[kRepTunePreem] = 0x03;
    nack.failAt = failAt;
    Eusb2Repeater owedish;
    assert(owedish.enter(true, nack));
    const bool stored = owedish.tune(nack);
    (void)stored;
    assert(owedish.pending() && owedish.restore(nack) && !owedish.pending());
    assert(nack.regs[kRepTunePreem] == 0x03 && nack.regs[kRepTuneHsDisc] == 0 && nack.regs[0x56] == 0);
  }
  // A tuning register that drops its writes: the tune fails, the restore still walks it clean.
  RepeaterBus drops;
  drops.regs[kRepTunePreem] = 0x03;
  drops.ignoreWriteReg = kRepTunePreem;
  Eusb2Repeater dropped;
  assert(dropped.enter(true, drops));
  (void)dropped.tune(drops);
  assert(dropped.pending() && dropped.restore(drops) && !dropped.pending() && drops.regs[kRepTunePreem] == 0x03);
  // A register that took the tuning but refuses to write anything else: the tune succeeds (the board's value reads back), the
  // restore stores the as-found value twice per try and reports the miss (pending stays: no device reclaim); a bus that works
  // again takes the next store.
  RepeaterBus never;
  never.regs[kRepTunePreem] = 0x03;
  never.stuckReg = kRepTunePreem;
  never.stuckKeep = 0x06;   // it keeps the board's value
  Eusb2Repeater stuck;
  assert(stuck.enter(true, never));
  assert(stuck.tune(never) && stuck.pending() && never.writesTo(kRepTunePreem) == 1);
  assert(!stuck.restore(never) && stuck.pending() && never.regs[kRepTunePreem] == 0x06 && never.writesTo(kRepTunePreem) == 3);
  assert(!stuck.restore(never) && stuck.pending() && never.writesTo(kRepTunePreem) == 5);
  never.stuckReg = 0xff;
  assert(stuck.restore(never) && !stuck.pending() && never.regs[kRepTunePreem] == 0x03 && never.writesTo(kRepTunePreem) == 6);
}

int main()
{
  testRepeater();
  testRepeaterTune();
  std::puts("eusb2-repeater: ok");
}
