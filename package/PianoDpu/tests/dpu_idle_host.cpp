// SPDX-License-Identifier: GPL-2.0-or-later
// The display-off worker, GPU burst accounting, frame budgets and M3
// transactions. The lit path is tested with the flipper in full_still_1227.h.
//   c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. dpu_idle_host.cpp -o /tmp/dpu_idle_host && /tmp/dpu_idle_host
#include "DpuIdle.h"
#include "DpuModeSwitch.h"
#include "DpuFlip.h"
#include "RamModel.h"   // the probed PA domain (IMPL-WP3): the model bound to DpuHw.h's hooks in main()
#include "dpu_model.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace pianodpu;
using namespace pianodpu::slices;
namespace m = pianodpu::modes;
using idle::Controller;
using idle::Reason;

namespace {

unsigned checks, failures;
#define CHECK(expr) do { ++checks; if (!(expr)) { ++failures; std::printf("FAIL line %d: %s\n", __LINE__, #expr); } } while (0)

idle::Settings settings(unsigned bits, unsigned darkHz = 30, uint32_t idleMs = 1100)
{
  return {.bits = bits, .darkHz = darkHz, .idleMs = idleMs};
}

void family()
{
  const unsigned good[] = {120, 110, 100, 80, 60, 50, 48, 40, 30, 25, 24, 20, 15, 12, 10};
  for (unsigned hz : good) {
    CHECK(m::vfpRate(hz) && idle::validRate(hz));
    const Mode fm = m::familyMode(hz);
    CHECK(fm.hz == hz && modeHtotal(fm) == modeHtotal(kModes[1]) && fm.b2 == 0x91 && fm.b3 == 0x40);
    CHECK(uint64_t(modeVtotal(fm)) * hz == m::kFamilyLinesPerSecond);
  }
  for (unsigned hz : {0u, 9u, 29u, 90u, 121u, 144u, 1000u}) CHECK(!m::vfpRate(hz) && !m::familyMode(hz).hz);
  CHECK(idle::valid(settings(15)) && !idle::valid(settings(16)) && !idle::valid(settings(1, 29)));
  CHECK(!idle::valid(settings(1, 30, 99)) && idle::valid(settings(1, 30, 100)));
}

void litHasOneOwner()
{
  for (unsigned mask = 0; mask <= idle::kBitsAll; ++mask) {
    Controller c;
    c.configure(settings(mask));
    c.arm(0);
    CHECK(c.decide(1100).hz == 120 && !c.decide(1100).nextMs);
    CHECK(!c.frame(1150) && !c.cursor(1200));
    CHECK(c.decide(10000).hz == 120 && !c.decide(10000).nextMs);
    CHECK(c.frames() == 1 && c.cursors() == 1 && c.contentFrames(1201) == 1);
    for (const auto &m : modes::kPanelModes) {
      c.holdFixed(m.hz);
      CHECK(!c.input(12000) && c.decide(12000).hz == m.hz);
    }
  }
}

void darkThenOnBeforeBacklight()
{
  Controller c;
  c.configure(settings(1));
  c.arm(0);
  CHECK(c.decide(10000).hz == 120);    // bit 0 alone: lit static stays at 120
  CHECK(c.display(false, 20000));      // display off: wake the worker
  CHECK(c.decide(20000).hz == 30 && c.decide(20000).why == Reason::dark);
  c.applied(30);
  CHECK(!c.frame(20500) && c.decide(20500).hz == 30);   // a frame while dark does not raise
  CHECK(c.input(21000));               // a key while dark (it will wake the display): 120 for idleMs
  CHECK(c.decide(21000).hz == 120 && c.decide(21000).nextMs == 22100);
  c.applied(120);
  CHECK(c.decide(22100).hz == 30);
  c.applied(30);
  CHECK(c.display(true, 30000));       // display on: raise, the caller waits for it before the backlight
  CHECK(c.decide(30000).hz == 120 && c.decide(30000).why == Reason::displayOn);
  c.applied(120);
  CHECK(!c.display(true, 30001) && c.decide(60000).hz == 120);

}

void darkIdleMode()
{
  // piano-dark-idle bit 0: with the user's bits 0 the dark state runs at the family floor, input while dark does not raise, the
  // display coming on does (before the backlight); the user's settings stay as they were.
  Controller c;
  c.configure(settings(0));
  c.arm(0);
  CHECK(c.decide(1000).hz == 120 && c.decide(1000).why == Reason::off);
  c.setDarkIdle(true);
  CHECK(c.darkIdle() && c.bits() == idle::kBitDark && c.darkHz() == idle::kDarkIdleHz && idle::validRate(idle::kDarkIdleHz));
  CHECK(c.decide(1000).hz == 120);      // lit: the mode changes nothing
  CHECK(c.display(false, 2000));        // display off: wake the worker
  CHECK(c.decide(2000).hz == 10 && c.decide(2000).why == Reason::dark);
  c.applied(10);
  CHECK(!c.frame(2100) && c.decide(2100).hz == 10);
  c.input(2200);                        // a key while dark: no raise in the mode (the display-on call raises)
  CHECK(c.decide(2200).hz == 10);
  CHECK(c.display(true, 3000));         // display on: raise, before the backlight
  CHECK(c.decide(3000).hz == 120 && c.decide(3000).why == Reason::displayOn);
  c.applied(120);
  c.setDarkIdle(false);                 // the slot's lit report
  CHECK(c.settings().bits == 0 && c.settings().darkHz == 30 && c.bits() == 0 && c.darkHz() == 30);
  CHECK(c.decide(4000).hz == 120 && c.decide(4000).why == Reason::off);

  // the mode on top of the user's dark bit: 10 Hz instead of 30; cleared while dark: back to the user's 30 Hz
  Controller u;
  u.configure(settings(1));
  u.arm(0);
  u.display(false, 1000);
  CHECK(u.decide(1000).hz == 30);
  u.setDarkIdle(true);
  CHECK(u.decide(1100).hz == 10);
  u.applied(10);
  u.setDarkIdle(false);
  CHECK(u.decide(1200).hz == 30);
  u.input(1300);                        // the user's input rule again
  CHECK(u.decide(1300).hz == 120);

  // a failure still wins: 120 and off
  Controller f;
  f.configure(settings(0));
  f.arm(0);
  f.setDarkIdle(true);
  f.display(false, 10);
  f.disable();
  CHECK(f.decide(20).hz == 120 && f.decide(20).why == Reason::off);
  // unarmed: nothing lowered
  Controller n;
  n.setDarkIdle(true);
  n.display(false, 10);
  CHECK(n.decide(20).hz == 120);
}

void settingsMidState()
{
  Controller c;
  c.configure(settings(3));
  c.arm(0);
  c.display(false, 2500);
  c.configure(settings(3, 10));
  CHECK(c.decide(2600).hz == 10);
  c.configure(settings(2, 10));
  CHECK(c.decide(2600).hz == 120);
  c.disable();                                  // a failure: 120 and off for the boot
  CHECK(c.broken() && c.decide(99999).hz == 120 && c.decide(99999).why == Reason::off);
}

void displayOnBound()
{
  // The display-on wait covers the up-switch's worst case from every family rate (checked against the model's below).
  CHECK(idle::displayOnWaitMs(120) == 150 && idle::displayOnWaitMs(60) == 150 && idle::displayOnWaitMs(30) == 150);
  CHECK(idle::displayOnWaitMs(10) >= 2 * m::frameBudgetUs(10) / 1000 + 2 * m::frameBudgetUs(120) / 1000);
  for (unsigned hz = 10; hz <= 120; ++hz)
    if (m::vfpRate(hz)) CHECK(idle::displayOnWaitMs(hz) * 1000 >= 2 * m::frameBudgetUs(hz) + 2 * m::frameBudgetUs(120) + 1200);
}

void failureRecordAndRearm()
{
  idle::Stats st;
  idle::Failure f;
  f.why = "frame counters disagree with the target cadence";
  f.outcome = idle::Outcome::rolledBack;
  f.from = 120;
  f.to = 30;
  f.milliHz = 29210;
  st.failed(f);
  static const char copy[] = "frame counters disagree with the target cadence";   // another pointer, the same reason
  f.why = copy;
  st.failed(f);
  f.why = "DSI TOTAL";
  f.outcome = idle::Outcome::unverified;
  st.failed(f);
  CHECK(st.failures == 3 && st.countsUsed == 2 && st.counts[0].n == 2 && st.counts[1].n == 1 && st.fail.outcome == idle::Outcome::unverified);
  CHECK(!strcmp(st.lastWhy, "DSI TOTAL") && st.fail.milliHz == 29210 && st.fail.to == 30);
  for (unsigned k = 0; k < 10; ++k) {
    static char names[10][8];
    snprintf(names[k], sizeof names[k], "r%u", k);
    f.why = names[k];
    st.failed(f);
  }
  CHECK(st.countsUsed == idle::Stats::kReasons && st.otherFailures == 4);
  CHECK(!strcmp(idle::outcomeName(idle::Outcome::rolledBack), "rolled-back"));

  Controller c;   // a failure, then a re-arm (the sysctl write) resumes the policy at once
  c.configure(settings(1));
  c.display(false, 10);
  c.arm(0);
  CHECK(c.decide(1100).hz == 30);
  c.disable();
  CHECK(c.decide(2000).hz == 120 && c.broken());
  c.rearm();
  CHECK(!c.broken() && c.decide(2000).hz == 30);
}

void displayDuringTransaction()
{
  // display on while a dark down-switch is still in flight: when it commits the rate is low, the next decision raises
  Controller e;
  e.configure(settings(3, 30));
  e.arm(0);
  e.applied(120);
  CHECK(e.display(false, 100) && e.decide(100).hz == 30);
  CHECK(!e.display(true, 120));                          // at 120 still (the switch not applied yet): nothing to raise
  e.applied(30);                                         // the dark switch commits after display-on
  CHECK(e.decide(130).hz == 120 && e.decide(130).why == Reason::displayOn);
}

void rateClock()
{
  idle::RateClock k;
  k.start(120, 1000);
  k.change(60, 3000);
  k.change(120, 3500);
  k.change(30, 4000);
  CHECK(k.ms(120, 5000) == 2500 && k.ms(60, 5000) == 500 && k.ms(30, 5000) == 1000);
  unsigned r[9];
  CHECK(k.rates(r, 9) == 3 && r[0] == 120 && r[1] == 60 && r[2] == 30);
  for (unsigned hz : {10u, 12u, 15u, 20u, 24u, 25u, 40u}) k.change(hz, 6000);
  CHECK(k.used() == 8 && k.otherMs() == 0);
  k.change(120, 7000);
  CHECK(k.otherMs() == 1000 && k.ms(40, 7000) == 0);
}

// ------------------------------------------------------------------------------------------------- the transaction
struct RuntimeIo : model::Dpu {
  uint64_t longestUs = 0;
  explicit RuntimeIo(unsigned fetchLines = 67) : model::Dpu(model::modeSwitchFixture())
  {
    for (unsigned i = 1; i <= 2; ++i) {
      intf[i].fetch = regs[intfReg(i, kIntfProgFetch)] = (2310 - fetchLines) * 576 + 1;
      intf[i].counting = true;
      regs[intfReg(i, kIntfCountEn)] = 3;
    }
  }
};

template <class Io>
bool atRate(Io &io, unsigned hz, unsigned fetchLines)
{
  const unsigned vt = m::familyVtotal(hz);
  bool ok = vt != 0;
  for (unsigned l = 0; l < 2; ++l) {
    ok &= io.intf[l + 1].cur == vt * 576 && io.intf[l + 1].fetch == (vt - fetchLines) * 576 + 1;
    ok &= io.dsi[l].total == ((vt - 1) << 16 | 575) && !io.dsi[l].db && !io.dsi[l].armed;
  }
  return ok;
}

template <class Io>
m::Result familySwitch(Io &io, unsigned from, unsigned hz, unsigned &replays, unsigned &invalidations)
{
  m::Options o{.fixedHz = 120, .runtime = true, .previousHz = from, .vfpFamily = true};
  return m::switchRuntime(io, hz, o, [&] { ++invalidations; }, [&] {
    ++replays;
    return m::ColorReplay::verified;
  });
}

void familyTransactions()
{
  for (unsigned fetchLines : {67u, 24u}) {
    RuntimeIo io(fetchLines);
    unsigned replays = 0, invalidations = 0, from = 120, switches = 0;
    const unsigned path[] = {60, 120, 30, 120, 20, 60, 10, 48, 120, 50, 24, 120, 10, 120};
    for (unsigned trip = 0; trip < 3; ++trip)
      for (unsigned hz : path) {
        io.delayUs((trip * 7919 + hz * 131) % (1000000 / from));   // enter anywhere in the (long) frame
        io.stores.clear();
        const uint64_t t0 = io.nowUs();
        const auto r = familySwitch(io, from, hz, replays, invalidations);
        const uint64_t us = io.nowUs() - t0;
        if (r.why) std::printf("family %u -> %u: %s (restore %s)\n", from, hz, r.why, r.restoreWhy ? r.restoreWhy : "none");
        CHECK(!r.why && !r.reverted && r.timingTouched && r.from == from);
        CHECK(r.rate.lockstep && r.rate.milliHz > hz * 980 && r.rate.milliHz < hz * 1020);
        CHECK(atRate(io, hz, fetchLines));
        CHECK(io.dcs.empty() && !io.ctlFlush && !io.modeUnderruns());   // no rate-group command inside the family
        // window + latch at the old rate, two edges at the new one, slack: the bound the notes quote
        CHECK(us <= 2 * m::frameBudgetUs(from) + 2 * m::frameBudgetUs(hz) + 1200);
        if (hz == 120 && us > io.longestUs) io.longestUs = us;
        if (trip == 0 && hz == 120)
          std::printf("idle family: up-switch %u -> 120 Hz took %llu us (fetch %u lines)\n", from, (unsigned long long)us, fetchLines);
        from = hz;
        ++switches;
      }
    CHECK(io.glitches == 0 && io.refused.empty() && replays == switches && invalidations == switches);
  }
}

void familyRefusals()
{
  RuntimeIo io;
  const auto unexpected = [] { CHECK(false); };
  const auto none = [] { CHECK(false); return m::ColorReplay::verified; };
  // Without vfpFamily the runtime path stays the 60/120 pair; with it, only family rates under the 120 Hz profile.
  CHECK(m::switchRuntime(io, 30, m::Options{.fixedHz = 120, .runtime = true, .previousHz = 120}, unexpected, none).why);
  for (unsigned hz : {0u, 9u, 90u, 144u, 121u})
    CHECK(m::switchRuntime(io, hz, m::Options{.fixedHz = 120, .runtime = true, .previousHz = 120, .vfpFamily = true}, unexpected, none).why);
  CHECK(m::switchRuntime(io, 30, m::Options{.fixedHz = 60, .runtime = true, .previousHz = 120, .vfpFamily = true}, unexpected, none).why);
  CHECK(m::switchRuntime(io, 30, m::Options{.fixedHz = 120, .runtime = false, .vfpFamily = true}, unexpected, none).why);
  CHECK(io.stores.empty());
  // The published-rate guard: the caller's rate must be the live one.
  CHECK(m::switchRuntime(io, 30, m::Options{.fixedHz = 120, .runtime = true, .previousHz = 60, .vfpFamily = true}, unexpected, none).why);
  CHECK(io.stores.empty());
  // A failed family switch rolls back to the low rate it came from.
  unsigned replays = 0, invalidations = 0;
  CHECK(!familySwitch(io, 120, 30, replays, invalidations).why);
  io.dropStore = dsiReg(1, kDsiTotal);
  io.dropValue = (m::familyVtotal(120) - 1) << 16 | 575;
  io.dropCount = 1;
  const auto failed = familySwitch(io, 30, 120, replays, invalidations);
  CHECK(failed.why && failed.reverted && !failed.restoreWhy && m::outcome(failed) == m::ModeOutcome::rolledBack);
  CHECK(atRate(io, 30, 67));
  CHECK(!familySwitch(io, 30, 120, replays, invalidations).why && atRate(io, 120, 67));   // the retry the worker makes
}

// pw10-1723 (2026-11-29): a 120 -> 30 Hz down-switch failed live as "frame counters disagree with the target cadence" while the
// tablet was deeply idle. The model: every sleep wakes up to lateMs late (timer coalescing, CPU idle exit). The old edge-to-edge
// measure is shown failing the 2 % check under it; the transaction (line-anchored positions, frame-counted latch) is not.
struct LateIo : RuntimeIo {
  uint32_t lateUs = 0, seed = 1;
  unsigned sleeps = 0;
  void sleepMs(uint32_t ms)
  {
    seed = seed * 1103515245u + 12345u;
    ++sleeps;
    RuntimeIo::sleepMs(ms);
    if (lateUs) tick(uint64_t((seed >> 8) % lateUs) * 1000);
  }
};

void lateWakeups()
{
  // The old measure: two polled bonded edges, the interval between them as the period.
  unsigned legacyBad = 0, trials = 0;
  for (unsigned trial = 0; trial < 60; ++trial) {
    LateIo io;
    io.lateUs = 6000;
    io.seed = trial + 1;
    unsigned replays = 0, invalidations = 0;
    io.lateUs = 0;
    CHECK(!familySwitch(io, 120, 30, replays, invalidations).why);
    io.lateUs = 6000;
    io.delayUs(trial * 997 % 33000);
    Frames first, second;
    const auto mode = m::plan(m::geometry(m::readTiming(io, readPath(io).link[0], 0)), m::familyMode(30));
    if (m::waitBondedEdge(io, mode, readFrames(io), first) && m::waitBondedEdge(io, mode, first, second)) {
      const uint64_t us = second.us - first.us;
      ++trials;
      if (us < 32680 || us > 34010) ++legacyBad;
    } else {
      ++trials;
      ++legacyBad;   // an edge "missed" its budget
    }
  }
  std::printf("late wakes (<= 6 ms): the old edge-to-edge cadence measure fails %u of %u at 30 Hz\n", legacyBad, trials);
  CHECK(legacyBad > 0);   // the reproduction: the live failure's mechanism exists on the model

  // The transaction itself: every family switch under late wake-ups up to 6 ms, both directions, many entry phases.
  for (uint32_t late : {2000u, 4000u, 6000u}) {
    LateIo io;
    io.lateUs = late;
    unsigned replays = 0, invalidations = 0, from = 120, ok = 0, total = 0;
    const unsigned path[] = {30, 120, 60, 120, 10, 120, 20, 30, 120, 48, 120};
    for (unsigned trip = 0; trip < 8; ++trip)
      for (unsigned hz : path) {
        io.delayUs((trip * 7919 + hz * 131) % 30000);
        auto r = familySwitch(io, from, hz, replays, invalidations);
        for (unsigned retry = 0; retry < 3 && r.why && !r.timingTouched; ++retry) {   // store-free: the worker retries in 25 ms
          io.sleepMs(25);
          r = familySwitch(io, from, hz, replays, invalidations);
        }
        ++total;
        if (r.why) std::printf("late %u us: %u -> %u: %s (rate %llu mHz frames %u/%u)\n", late, from, hz, r.why,
                               (unsigned long long)r.rate.milliHz, r.rate.frames[0], r.rate.frames[1]);
        if (!r.why) {
          ++ok;
          from = hz;
        } else if (m::outcome(r) == m::ModeOutcome::rolledBack) {
          /* stays at from */
        } else if (!r.timingTouched) {
          /* store-free (a window missed): the worker retries */
        } else {
          CHECK(false);
        }
        CHECK(!r.why || !r.timingTouched || m::outcome(r) == m::ModeOutcome::rolledBack);
      }
    std::printf("late wakes <= %u us: %u of %u family switches committed\n", late, ok, total);
    CHECK(ok == total);
    CHECK(io.glitches == 0 && io.refused.empty());
  }
}

// 2026-12-12 (Step 3.6.21 pad1 Boot 2): the 30 -> 120 Hz up-switch was refused live as "frame counters disagree with the target
// cadence" on frame 1/1 while the rate itself was in tolerance (120.127 mHz over 8325 us — the target period): right after the
// VFP-family latch the two bonded DSI halves are still re-locking their inter-link vsync phase, so their line-anchored frame-start
// estimates disagree by more than one line of the family's line time between the two runtime positions (verifyRate's lockstep
// clause, DpuModeSwitch.h). The Step 88 first sleep showed the same first-sample signature at 30 Hz. Keep the modeled phase
// within the scan-health limit while it changes in each of the first settleFrames frames.
struct SettleIo : RuntimeIo {
  int offsetLines = 0;
  unsigned settleFrames = 1, targetVtotal = 0, latchedFrame = 0;
  unsigned targetPositions = 0, stallAfterPositions = UINT32_MAX, lastPositionFrame = 0, extraFrames = 0;
  uint64_t previousReg = 0, stallAtUs = 0;
  bool latched = false, wrongCadence = false;
  void arm(unsigned hz)
  {
    latched = false;
    latchedFrame = 0;
    offsetLines = 0;
    targetVtotal = m::familyVtotal(hz);
  }
  // The family latch (INTF1's active timing reaches the target vtotal) and every frame after it move INTF2's estimated frame
  // start by alternating the line offset until it settles. The model advances INTF1 inside the base reads
  // (Dpu's own tick/delay are not virtual), so the counter is tracked around every read.
  void track()
  {
    const uint32_t f = intf[1].frames;
    if (!latched) {
      if (intf[1].cur == targetVtotal * 576) { latched = true; latchedFrame = f; }
      return;
    }
    if (intf[1].cur != targetVtotal * 576) return;   // the family timing is gone (the rollback re-latched): the offset freezes
    const unsigned frame = f - latchedFrame + 1u;    // the frame of the new timing (the latch edge starts frame 1)
    offsetLines = frame > settleFrames ? 0 : (frame % 2 ? 6 : -6);   // more than any reading error, inside the health limit of 12
    if (wrongCadence && frame > 2) extraFrames = frame - 2;
  }
  uint32_t rd(uint64_t pa)
  {
    const uint32_t v = RuntimeIo::rd(pa);   // advances model time (and INTF1's frames) inside
    track();
    const bool position = previousReg == intfReg(2, kIntfFrameCount) && pa == intfReg(2, kIntfLineCount);
    previousReg = pa;   // readPosition sandwiches the line read between two reads of the same frame counter
    if (position && intf[1].cur == targetVtotal * 576) {
      lastPositionFrame = intf[1].frames;
      if (++targetPositions > stallAfterPositions) {
        if (!stallAtUs) stallAtUs = nowUs();
        return 0;
      }
    }
    if (pa == intfReg(2, kIntfLineCount)) return uint32_t(int(v) + offsetLines);
    if (pa == intfReg(1, kIntfFrameCount) || pa == intfReg(2, kIntfFrameCount)) return v + extraFrames;
    return v;
  }
};

// 2026-12-31, tablet 2, display on: 30 -> 120 Hz refused as "frame counters disagree" at 119844 mHz over 1/1 frames (8344 us for 8333.4).
// The halves were in step; the reads of the first milliseconds after the dark were slow, now before the one line, now before the other.
struct SlowReadIo : RuntimeIo {
  unsigned stallUs = 0, positions = 0;
  uint32_t rd(uint64_t pa)
  {
    if (stallUs && irqDepth && pa == intfReg(positions % 2 ? 1 : 2, kIntfLineCount)) tick(uint64_t(stallUs) * 1000);
    if (irqDepth && pa == intfReg(2, kIntfLineCount)) ++positions;
    return RuntimeIo::rd(pa);
  }
};

void slowReads()
{
  for (unsigned stallUs : {0u, 7u, 14u, 30u}) {
    SlowReadIo io;
    unsigned replays = 0, invalidations = 0;
    CHECK(!familySwitch(io, 120, 30, replays, invalidations).why);
    io.stallUs = stallUs;
    const auto r = familySwitch(io, 30, 120, replays, invalidations);
    if (r.why) std::printf("reads stalled %u us: %s, %u of %u ns apart\n", stallUs, r.why, r.rate.apartNs, r.rate.apartMaxNs);
    CHECK(!r.why && !r.reverted && r.rate.lockstep && r.rate.apartNs <= r.rate.apartMaxNs);
    CHECK(r.rate.milliHz > 118000 && r.rate.milliHz < 122000 && atRate(io, 120, 67));
  }
  // Half a millisecond in one position is no measurement of a rate at all.
  SlowReadIo io;
  const auto mode = m::plan(m::geometry(m::readTiming(io, readPath(io).link[0], 0)), m::familyMode(120));
  io.stallUs = 500;
  Rate rate;
  Frames edges[2];
  CHECK(m::verifyRate(io, mode, rate, &edges) == m::kCadenceRefused && !rate.lockstep);
}

void lockstepSettle()
{
  // The transient: the first runtime measurement right after the latch disagrees, verifyRate's settle re-measurement passes on the
  // next frame, and the family up-switch commits (no rollback, no quarantine; the boot 30 -> 120 of pad1 Boot 2's race).
  {
    SettleIo io;
    unsigned replays = 0, invalidations = 0;
    CHECK(!familySwitch(io, 120, 30, replays, invalidations).why);   // at 30 Hz first, normally
    io.arm(120);
    io.delayUs(15000);                                               // enter mid-frame, as the idle worker does
    const auto r = familySwitch(io, 30, 120, replays, invalidations);
    CHECK(!r.why && !r.reverted && r.timingTouched && r.from == 30);
    CHECK(r.rate.lockstep && r.rate.milliHz > 120 * 980 && r.rate.milliHz < 120 * 1020);
    CHECK(atRate(io, 120, 67) && io.glitches == 0 && io.refused.empty());
    CHECK(r.runtimeEdges[0].f[0] == io.latchedFrame + 1 && r.runtimeEdges[1].f[0] == io.latchedFrame + 2);
    std::printf("lockstep settle: 30 -> 120 Hz committed through a 1-frame post-latch disagreement (%llu mHz, %u/%u frames)\n",
                (unsigned long long)r.rate.milliHz, r.rate.frames[0], r.rate.frames[1]);
  }
  for (unsigned settles : {2u, 3u}) {
    SettleIo io;
    unsigned replays = 0, invalidations = 0;
    io.settleFrames = settles;
    io.arm(30);
    const auto start = io.nowUs();
    const auto r = familySwitch(io, 120, 30, replays, invalidations);
    CHECK(m::outcome(r) == m::ModeOutcome::committed && r.timingTouched && !r.reverted);
    CHECK(r.rate.lockstep && r.rate.frames[0] == 1 && r.rate.frames[1] == 1);
    CHECK(r.rate.milliHz >= 29400 && r.rate.milliHz <= 30600);
    CHECK(r.runtimeEdges[0].f[0] == io.latchedFrame + settles && r.runtimeEdges[1].f[0] == io.latchedFrame + settles + 1);
    CHECK(atRate(io, 30, 67) && !io.ctlFlush && !io.glitches && replays == 1 && invalidations == 1);
    const auto downUs = io.nowUs() - start;
    CHECK(!familySwitch(io, 30, 120, replays, invalidations).why && atRate(io, 120, 67));
    const auto roundTripUs = io.nowUs() - start;
    CHECK(roundTripUs <= 2 * idle::displayOnWaitMs(30) * 1000);
    std::printf("lockstep settle: 120 -> 30 with %u settles took %llu us, then 120 Hz at %llu us\n",
                settles, (unsigned long long)downUs, (unsigned long long)roundTripUs);
  }
  for (bool wrongCadence : {false, true}) {
    SettleIo io;
    unsigned replays = 0, invalidations = 0;
    io.settleFrames = wrongCadence ? 1 : UINT32_MAX;
    io.wrongCadence = wrongCadence;
    io.arm(30);
    const auto r = familySwitch(io, 120, 30, replays, invalidations);
    CHECK(r.why == m::kCadenceRefused);
    // The stats get the first observation even if a later sample had equal but out-of-rate counters.
    CHECK(!r.rate.lockstep && r.rate.frames[0] == 1 && r.rate.frames[1] == 1);
    CHECK(r.rate.milliHz >= 29400 && r.rate.milliHz <= 30600);
    CHECK(io.lastPositionFrame == io.latchedFrame + 4);   // all four measurement intervals at the target
    CHECK(r.runtimeEdges[0].f[0] == io.latchedFrame && r.runtimeEdges[1].f[0] == io.latchedFrame + 1);
    CHECK(m::outcome(r) == m::ModeOutcome::rolledBack && !r.restoreWhy);
    CHECK(atRate(io, 120, 67) && !io.ctlFlush && !io.glitches && replays == 1 && invalidations == 1);
    CHECK(io.nowUs() <= 2 * idle::displayOnWaitMs(30) * 1000);
    std::printf("lockstep settle: %s refused and rolled back in %llu us\n",
                wrongCadence ? "wrong cadence" : "persistent disagreement", (unsigned long long)io.nowUs());
  }
  // A line position that disappears during extra settle must not consume a full per-position timeout.
  {
    SettleIo io;
    unsigned replays = 0, invalidations = 0;
    CHECK(!familySwitch(io, 120, 30, replays, invalidations).why);
    const auto mode = m::plan(m::geometry(m::readTiming(io, readPath(io).link[0], 0)), m::familyMode(30));
    io.settleFrames = UINT32_MAX;
    io.arm(30);
    io.stallAfterPositions = 4;   // after the first measurement and its first settle re-measurement
    Rate rate;
    Frames edges[2];
    CHECK(m::verifyRate(io, mode, rate, &edges) == m::kCadenceRefused);
    CHECK(!rate.lockstep && rate.frames[0] == 1 && rate.frames[1] == 1);
    CHECK(io.stallAtUs && io.nowUs() - io.stallAtUs <= 2 * m::frameBudgetUs(30) + 100);
    if (io.stallAtUs) std::printf("lockstep settle: missing position waited %llu us\n",
                                 (unsigned long long)(io.nowUs() - io.stallAtUs));
  }
}

// ------------------------------------------------------------------------------------------------- the worker, end to end
// A small copy of the kernel's idle step (DpuSlices.cpp idleStep / doIdleSwitch) on the model, with model time as the clock.
struct Loop {
  RuntimeIo io;
  Controller c;
  unsigned hz = 120, transitions = 0, replays = 0, invalidations = 0;
  uint64_t lastUs = 0;
  uint64_t ms() { return io.nowUs() / 1000; }
  void step()
  {
    const auto d = c.decide(ms());
    if (d.hz == hz) return;
    const uint64_t t0 = io.nowUs();
    const auto r = familySwitch(io, hz, d.hz, replays, invalidations);
    lastUs = io.nowUs() - t0;
    CHECK(!r.why);
    if (!r.why) {
      hz = d.hz;
      ++transitions;
    }
    c.applied(hz);
  }
  void runMs(uint64_t t)   // let time pass, deciding at each decision time
  {
    const uint64_t end = ms() + t;
    for (;;) {
      step();
      const auto d = c.decide(ms());
      const uint64_t next = d.nextMs && d.nextMs < end ? d.nextMs : end;
      if (next <= ms()) {
        if (ms() >= end) break;
        io.delayUs(1000);
        continue;
      }
      io.sleepMs(uint32_t(next - ms()));
      if (ms() >= end) {
        step();
        break;
      }
    }
  }
};

void endToEnd()
{
  Loop l;
  l.c.configure(settings(3, 30));
  l.c.arm(l.ms());
  l.runMs(1000);
  CHECK(l.hz == 120);
  l.runMs(200);
  CHECK(l.hz == 120 && !l.transitions && !l.c.frame(l.ms()) && !l.c.input(l.ms()));
  l.runMs(1);   // a later display-off stamp (a simultaneous input counts as a wake key)
  // Display off: the dark rate; display on: 120 Hz verified before the caller (the backlight) goes on.
  l.c.display(false, l.ms());
  l.step();
  CHECK(l.hz == 30 && atRate(l.io, 30, 67));
  l.c.configure(settings(3, 20));   // a sysctl write while dark
  l.runMs(10);
  CHECK(l.hz == 20 && atRate(l.io, 20, 67));
  l.runMs(5000);
  CHECK(l.hz == 20);
  const uint64_t onAt = l.io.nowUs();
  CHECK(l.c.display(true, l.ms()));
  l.step();
  const uint64_t backlightAt = l.io.nowUs();   // the synchronous display-on call returns here
  CHECK(l.hz == 120 && atRate(l.io, 120, 67) && l.io.intf[1].cur == 2310 * 576);
  CHECK(backlightAt - onAt <= idle::displayOnWaitMs(20) * 1000);
  std::printf("idle loop: display on from 20 Hz dark: 120 Hz verified %llu us after the call (wait bound %u ms)\n",
              (unsigned long long)(backlightAt - onAt), idle::displayOnWaitMs(20));
  l.runMs(1200);
  CHECK(l.hz == 120);
  l.c.configure(settings(0));         // the bits cleared: back to 120 and stay
  l.runMs(5000);
  CHECK(l.hz == 120);
  CHECK(l.io.glitches == 0 && l.io.refused.empty() && l.invalidations == l.transitions);
}

// ------------------------------------------------------------------------------------------------- the flip latch timeout
struct NoHw {};
void latchLimit()
{
  NoHw hw;
  flip::Flipper<NoHw> f(hw);
  CHECK(f.latchLimitUs() == 50000);          // 120 Hz: piano-dpu-latch as configured
  f.framePeriodUs = 16667;                   // 60 Hz: two frames are within the default
  CHECK(f.latchLimitUs() == 50000);
  f.framePeriodUs = 50000;                   // 20 Hz: two frames + 2 ms
  CHECK(f.latchLimitUs() == 102000);
  f.framePeriodUs = 100000;                  // 10 Hz
  CHECK(f.latchLimitUs() == 202000);
  f.cfg.latchMs = 500;
  CHECK(f.latchLimitUs() == 500000);
}


}  // namespace

int main()
{
  pianodpu::testram::bind();   // the probed PA domain, before any page is offered to a window
  family();
  litHasOneOwner();
  darkThenOnBeforeBacklight();
  darkIdleMode();
  settingsMidState();
  rateClock();
  failureRecordAndRearm();
  displayDuringTransaction();
  displayOnBound();
  familyTransactions();
  familyRefusals();
  lateWakeups();
  slowReads();
  lockstepSettle();
  endToEnd();
  latchLimit();
  std::printf("PianoDpu idle refresh: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}
