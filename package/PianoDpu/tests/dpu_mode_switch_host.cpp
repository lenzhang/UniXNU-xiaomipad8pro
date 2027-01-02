// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoDpu M3 (DpuModeSwitch.h): every directed switch, 100 back-to-back switches, refusals and rollback.
//   c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. dpu_mode_switch_host.cpp -o /tmp/dpu_mode_switch_host && /tmp/dpu_mode_switch_host
#include "DpuModeSwitch.h"
#include "DpuBandwidth.h"
#include "DpuFlip.h"
#include "DpuNightShift.h"
#include "RamModel.h"   // the probed PA domain (IMPL-WP3): the model bound to DpuHw.h's hooks in main()
#include "dpu_model.h"

#include <cstdlib>
#include <cstring>

using namespace pianodpu;
using namespace pianodpu::slices;
namespace m = pianodpu::modes;

namespace {

constexpr m::Options kAllTimings{.allowUnqualified = true};
unsigned checks, failures;
#define CHECK(expr) do { ++checks; if (!(expr)) { ++failures; std::printf("FAIL line %d: %s\n", __LINE__, #expr); } } while (0)

bool switchOk(model::Dpu &io, unsigned hz, const m::Options &options = kAllTimings)
{
  const auto r = m::switchTiming(io, hz, options);
  if (r.why) {
    std::printf("switch %u -> %u: %s (restore: %s)\n", r.from, hz, r.why, r.restoreWhy ? r.restoreWhy : "no error");
    return false;
  }
  CHECK(!r.reverted);
  if (r.from != hz) {
    CHECK(r.rate.lockstep);
    CHECK(std::abs(int(r.rate.milliHz) - int(hz * 1000)) < int(hz * 20));
  }
  return true;
}

void checkMode(model::Dpu &io, unsigned hz)
{
  const uint32_t fetch = hz == 144 ? 0x106da1 : hz == 120 ? 0x13b6c1 : hz == 90 ? 0x1a4901 : 0x280441;
  const auto mode = m::modeByHz(hz);
  const auto path = readPath(io);
  const m::LinkLive live[] = {m::readTiming(io, path.link[0], 0), m::readTiming(io, path.link[1], 1)};
  CHECK(m::classify(live).hz == hz);
  for (unsigned l = 0; l < 2; ++l) {
    CHECK(live[l].progFetch == fetch);
    CHECK(io.intf[l + 1].fetch == fetch);
    CHECK(io.half[l].b2 == mode->b2 && io.half[l].b3 == mode->b3);
    CHECK(!io.dsi[l].db && !io.dsi[l].armed);
    CHECK(io.rd(dsiReg(l, kDsiTpgCtrl)) == 0);
    CHECK(io.rd(dsiReg(l, kDsiCmdDmaCtrl)) == 0x14000000);
  }
  CHECK(io.irqDepth == 0);
}

// The MDP core clock and its MMCX rail inside the transaction (DpuMdpClock.h, DpuModeSwitch.h, docs/drivers/dpu-m3-144.md
// "MDP clock ownership"): the order, the 60/120-only quiet, and the fail-closed and reported-failure paths.
void clockAndRail()
{
  // A fixed-144 boot profile (DpuModeSwitch.h's rail-and-clock block runs on it, and 144 asks for the MM0 vote first).
  const m::Options boot144{.fixedHz = m::kHighModeHz};
  auto io = model::modeSwitchFixture();
  io.minFetchLineNs = 3300;        // the inherited resources can feed 120 but would underrun at 144
  io.votedMinFetchLineNs = 2900;   // what a successful MM0 vote lets the model serve
  CHECK(switchOk(io, 144, boot144));
  checkMode(io, 144);
  CHECK(io.clockSteps.size() == 1 && io.clockSteps.front().ok && io.clockSteps.front().writes == 4);
  CHECK(io.mmcxReads.size() == 1);   // the rail is read once, and PianoDpu never writes it (the model has no rail write at all)
  const int rail = int(io.mmcxReads[0]);
  CHECK(io.bandwidthVotes.size() == 1 && int(io.bandwidthVotes.front()) <= rail);   // MM0 vote, then the rail read
  const int pll = io.firstStore(mdpclock::kL, mdpclock::kHigh.l);
  CHECK(rail == pll);                                                               // the read precedes the first PLL store
  CHECK(pll < io.firstStore(kMdp + kTopIntrClear, kUnderrunBits));                  // and the clock step precedes the timing
  CHECK(io.storesTo(mdpclock::kL) == 1 && io.storesTo(mdpclock::kAlpha) == 1 && io.storesTo(mdpclock::kMode) == 2);
  CHECK(io.regs[mdpclock::kL] == 0x59 && io.regs[mdpclock::kAlpha] == 0xd800);
  CHECK(io.regs[mdpclock::kMode] & mdpclock::kLockDet);

  CHECK(switchOk(io, 144));   // a re-request of the running 144 steps nothing (its own mode is not boot-qualified to step again)
  CHECK(io.clockSteps.size() == 2 && io.clockSteps[1].ok && io.clockSteps[1].writes == 0);
  CHECK(io.mmcxReads.size() == 2);

  const size_t start = io.stores.size();
  CHECK(switchOk(io, 120));
  checkMode(io, 120);
  CHECK(io.clockSteps.size() == 3 && io.clockSteps[2].ok && io.clockSteps[2].writes == 4);
  CHECK(io.mmcxReads.size() == 2);   // leaving 144 reads nothing and releases nothing: there is no PianoDpu vote
  const int down = io.firstStore(mdpclock::kL, mdpclock::kInherited.l);
  CHECK(down >= int(start));         // the step back belongs to this switch
  CHECK(down >= 0 && down + 1 == io.firstStore(mdpclock::kAlpha, mdpclock::kInherited.alpha));   // Linux's write order
  int latch = -1;
  for (size_t n = start; n < io.stores.size(); ++n)
    if (io.stores[n].pa == ctlReg(0, kCtlFlush)) { latch = int(n); break; }
  CHECK(latch >= 0 && down > latch);   // and only after the new timing latched
  CHECK(io.regs[mdpclock::kL] == 0x53 && io.regs[mdpclock::kAlpha] == 0x2000);
  CHECK(io.glitches == 0 && io.refused.empty());

  // A failed step keeps the mode and stages nothing (fail closed); the rail was read (and found at NOM_L1) before it.
  auto failCase = [](model::Dpu &blocked, const char *expected, mdpclock::Fail fail, bool restored) {
    const auto r = m::switchTiming(blocked, 144, kAllTimings);
    CHECK(r.why && std::strcmp(r.why, expected) == 0);
    CHECK(!r.reverted && !r.timingTouched);
    checkMode(blocked, 120);
    char line[256] = {};
    m::logFailure(r, 144, [&](const char *fmt, auto... args) { std::snprintf(line, sizeof(line), fmt, args...); });
    CHECK(std::strcmp(line, expected) != 0 && std::strstr(line, expected) && std::strstr(line, "refused"));
    CHECK(blocked.clockSteps.size() == 1 && blocked.clockSteps.front().fail == fail &&
          blocked.clockSteps.front().restored == restored);
    CHECK(blocked.mmcxReads.size() == 1);
  };

  io = model::modeSwitchFixture();
  io.pllLockFailures = 1;   // the step's release never locks; the restore's release does
  failCase(io, "PLL0 did not lock in time; the previous L and ALPHA are back and locked", mdpclock::Fail::lock, true);
  CHECK(io.clockSteps.front().writes == 8);   // the step's stores plus the restore's
  CHECK(io.regs[mdpclock::kL] == 0x53 && io.regs[mdpclock::kAlpha] == 0x2000 && (io.regs[mdpclock::kMode] & mdpclock::kLockDet));
  io = model::modeSwitchFixture();
  io.pllLockFailures = 2;   // the restore's release never locks either
  failCase(io, "PLL0 did not lock in time; the previous L and ALPHA are not restored", mdpclock::Fail::lock, false);
  io = model::modeSwitchFixture();
  io.pllAckFailures = 1;
  failCase(io, "PLL0 did not acknowledge the latch; the previous L and ALPHA are back and locked", mdpclock::Fail::latch, true);

  // Refusals before any PLL store (the RCG and PLL0 checks, and an exactness check on the rate).
  io = model::modeSwitchFixture();
  io.regs[kDispCc + kCcMdpRcg + 4] = 0x00100305;   // source 3, not PLL0
  failCase(io, "the MDP RCG does not run from PLL0", mdpclock::Fail::rcgSource, false);
  CHECK(io.clockSteps.front().writes == 0 && io.storesTo(mdpclock::kL) == 0);
  io = model::modeSwitchFixture();
  io.regs[kDispCc + kCcMdpRcg] = 1;                // the RCG is updating
  failCase(io, "the MDP RCG is updating its registers", mdpclock::Fail::rcgBusy, false);
  CHECK(io.clockSteps.front().writes == 0);
  io = model::modeSwitchFixture();
  io.regs[kDispCc + kCcMdpRcg] = 0x80000000;       // the clock root is off
  failCase(io, "the MDP clock root is off", mdpclock::Fail::rcgOff, false);
  CHECK(io.clockSteps.front().writes == 0);
  io = model::modeSwitchFixture();
  io.regs[mdpclock::kMode] = 0x00000001;           // running but not locked
  failCase(io, "PLL0 is not locked and running", mdpclock::Fail::pllOff, false);
  CHECK(io.clockSteps.front().writes == 0);
  io = model::modeSwitchFixture();
  io.regs[mdpclock::kAlpha] = clkread::kUnread;    // a word the gate cannot read
  failCase(io, "the DISPCC clock words did not read back", mdpclock::Fail::unreadable, false);
  CHECK(io.clockSteps.front().writes == 0);

  // The MMCX read gates the step: below NOM_L1 or a read error refuses 144 with no PLL0 store and no timing store, mode kept.
  auto railCase = [&](uint32_t vlvl, bool readFails) {
    auto blocked = model::modeSwitchFixture();
    blocked.minFetchLineNs = 3300;
    blocked.votedMinFetchLineNs = 2900;
    blocked.mmcxVlvl = vlvl;
    blocked.mmcxReadFails = readFails;
    const auto r = m::switchTiming(blocked, 144, kAllTimings);
    CHECK(r.why && std::strcmp(r.why, "MMCX is below NOM_L1 (vlvl 0x140) for the 575 MHz MDP corner") == 0);
    CHECK(!r.reverted && !r.timingTouched);
    checkMode(blocked, 120);
    CHECK(blocked.mmcxReads.size() == 1 && blocked.clockSteps.empty());
    CHECK(blocked.storesTo(mdpclock::kL) == 0 && blocked.storesTo(mdpclock::kAlpha) == 0 && blocked.storesTo(mdpclock::kMode) == 0);
    // no timing staging: the INTF period/flush stores and the underrun clear never ran (the counter enables before the gate are not timing)
    CHECK(blocked.storesTo(kMdp + kTopIntrClear) == 0 && blocked.storesTo(intfReg(1, kIntfVsyncPeriod)) == 0 &&
          blocked.storesTo(ctlReg(0, kCtlFlush)) == 0 && blocked.dcs.empty());
    CHECK(blocked.regs[mdpclock::kL] == 0x53 && blocked.regs[mdpclock::kAlpha] == 0x2000);
  };
  railCase(0x100, false);   // one level below NOM_L1
  railCase(0, false);
  railCase(0x140, true);    // the read failed: fail closed even though the model's rail stands at NOM_L1
  {
    auto above = model::modeSwitchFixture();   // above NOM_L1 (a higher corner) is allowed
    above.minFetchLineNs = 3300;
    above.votedMinFetchLineNs = 2900;
    above.mmcxVlvl = 0x180;
    CHECK(switchOk(above, 144, boot144));
    CHECK(above.clockSteps.size() == 1 && above.clockSteps[0].ok);
  }

  // 60 and 120 alone never touch the PLL or read the rail.
  io = model::modeSwitchFixture();
  CHECK(switchOk(io, 60, {}));
  CHECK(switchOk(io, 120));
  checkMode(io, 120);
  CHECK(io.clockSteps.empty() && io.mmcxReads.empty() && io.storesTo(mdpclock::kL) == 0 && io.storesTo(mdpclock::kAlpha) == 0 &&
        io.storesTo(mdpclock::kMode) == 0);

  // Leaving 144 on a step that cannot lock is reported, not a switch failure: 120 is committed and keeps running at 575 MHz.
  io = model::modeSwitchFixture();
  io.minFetchLineNs = 3300;
  io.votedMinFetchLineNs = 2900;
  CHECK(switchOk(io, 144, boot144));
  io.pllLockFailures = 2;
  const auto left = m::switchTiming(io, 120, kAllTimings);
  CHECK(!left.why && !left.reverted && left.timingTouched);
  CHECK(left.clockWhy && std::strcmp(left.clockWhy, "PLL0 did not lock in time; the previous L and ALPHA are not restored") == 0);
  CHECK(io.clockSteps.size() == 2 && !io.clockSteps[1].ok && !io.clockSteps[1].restored);
  checkMode(io, 120);
}

// A fast mode (144 Hz) raises the MDP clock to 575 MHz before its timing is staged. A refusal before the timing is touched,
// a failed stage and a verified rollback all put the clock and its vote back: the prepared fast mode never started.
void fastModeAbortRestoresClock()
{
  struct NoClear : model::Dpu {
    explicit NoClear() : model::Dpu(model::modeSwitchFixture()) {}
    bool clearModeUnderruns()
    {
      irqUnderruns = 0;
      return false;
    }
  };
  const m::Options fixed144{.fixedHz = m::kHighModeHz};
  {
    NoClear io;
    const auto r = m::switchTiming(io, 144, fixed144);
    CHECK(r.why && std::strcmp(r.why, "could not clear stale INTF underrun status") == 0);
    CHECK(!r.timingTouched && !r.reverted && !r.clockWhy && !r.clockUnsafe);
    checkMode(io, 120);
    CHECK(io.regs[mdpclock::kL] == mdpclock::kInherited.l && io.regs[mdpclock::kAlpha] == mdpclock::kInherited.alpha);
    CHECK(io.clockSteps.size() == 2 && io.clockSteps[0].ok && io.clockSteps[1].ok && io.clockSteps[1].writes == 4);
    CHECK(io.bandwidthVotes.size() == 2);   // the 144 MHz vote, then the 120 Hz panel's vote restored
  }
  {
    auto io = model::modeSwitchFixture();
    io.dropStore = intfReg(2, kIntfProgFetch);
    io.dropValue = 0x106da1;
    io.dropCount = 1;
    const auto r = m::switchTiming(io, 144, fixed144);
    CHECK(r.why && r.reverted && r.timingTouched && !r.restoreWhy && !r.clockWhy && !r.clockUnsafe);
    checkMode(io, 120);
    CHECK(io.regs[mdpclock::kL] == mdpclock::kInherited.l && io.regs[mdpclock::kAlpha] == mdpclock::kInherited.alpha);
    CHECK(io.clockSteps.size() == 2 && io.clockSteps[0].ok && io.clockSteps[1].ok && io.clockSteps[1].writes == 4);
    CHECK(io.bandwidthVotes.size() == 2);
  }
  // The rail read refuses 144 before the step: the clock stays put and the vote is released.
  {
    auto io = model::modeSwitchFixture();
    io.mmcxVlvl = 0x100;
    const auto r = m::switchTiming(io, 144, fixed144);
    CHECK(r.why && std::strcmp(r.why, "MMCX is below NOM_L1 (vlvl 0x140) for the 575 MHz MDP corner") == 0);
    CHECK(io.clockSteps.empty() && io.bandwidthVotes.size() == 2);
    CHECK(io.regs[mdpclock::kL] == mdpclock::kInherited.l);
  }
}

void allPairs()
{
  // Both modules take the same words and the same commands (the stock device tree's two P81 nodes differ in neither).
  {
    const m::Options options = kAllTimings;
    for (const auto &from : kModes) {
      for (const auto &to : kModes) {
        auto io = model::modeSwitchFixture();
        CHECK(switchOk(io, from.hz, options));
        io.dcs.clear();
        const size_t fetchWrites = io.storesTo(intfReg(1, kIntfProgFetch));
        const size_t priorStores = io.stores.size();
        CHECK(switchOk(io, to.hz, options));
        checkMode(io, to.hz);
        const bool anyChange = from.hz != to.hz;
        CHECK(io.storesTo(intfReg(1, kIntfProgFetch)) == fetchWrites + anyChange);
        if (!anyChange) CHECK(io.stores.size() == priorStores);
        const bool group = !m::sameGroup(from, to);
        const unsigned pen = m::clearsPen(from, to) ? 6 : 0;
        CHECK(pen == (from.hz == 60 && (to.hz == 90 || to.hz == 144) ? 6u : 0u));
        CHECK(io.dcs.size() == pen + (group ? 8u : 0u));
        uint64_t cleared = 0;
        if (pen && io.dcs.size() == 14)
          for (unsigned l = 0; l < 2; ++l) {
            const auto *cmd = &io.dcs[l * 3];
            CHECK(cmd[0].command == 0xff && cmd[0].parameter == 0x10 && cmd[1].command == 0xfb && cmd[1].parameter == 1);
            CHECK(cmd[2].command == 0xb2 && cmd[2].parameter == 0x80);
            for (unsigned j = 0; j < 3; ++j) CHECK(cmd[j].lowPower && cmd[j].link == l);
            cleared = cmd[2].ns;
          }
        if (group && io.dcs.size() == pen + 8) {
          uint64_t latched = 0;   // DB mode dropped behind the latch
          for (size_t n = priorStores; n < io.stores.size(); ++n)
            if (io.stores[n].pa == dsiReg(0, kDsiTimingDb) && !io.stores[n].v) latched = io.stores[n].ns;
          for (unsigned l = 0; l < 2; ++l) {
            const auto *cmd = &io.dcs[pen + l * 4];
            CHECK(cmd[0].command == 0xff && cmd[0].parameter == 0x10);
            CHECK(cmd[1].command == 0xfb && cmd[1].parameter == 1);
            CHECK(cmd[2].command == 0xb2 && cmd[2].parameter == to.b2);
            CHECK(cmd[3].command == 0xb3 && cmd[3].parameter == to.b3);
            for (unsigned j = 0; j < 4; ++j) CHECK(!cmd[j].lowPower && cmd[j].link == l && cmd[j].ns == cmd[0].ns);
            CHECK(cmd[0].ns < latched);                                  // ahead of the frame that takes the timing
            CHECK(!pen || cmd[0].ns > cleared + 1000000000ull / 61);   // a frame behind the pen clear
          }
        }
        CHECK(io.glitches == 0 && io.commandsInFrame == 0 && io.refused.empty());
      }
    }
  }
}

void repeatedSwitches()
{
  auto io = model::modeSwitchFixture();
  unsigned hz = 120;
  const unsigned sequence[] = {60, 90, 144, 120};
  for (unsigned i = 0; i < 100; ++i) {
    hz = sequence[i % 4];
    CHECK(switchOk(io, hz));
  }
  checkMode(io, hz);
  CHECK(io.glitches == 0 && io.commandsInFrame == 0 && io.refused.empty());
}

void refusals()
{
  auto io = model::modeSwitchFixture();
  bool transmitted = false;
  const auto timing = m::plan(m::geometry(m::readTiming(io, readPath(io).link[0], 0)), *m::modeByHz(120));
  CHECK(m::sendRateGroup(io, m::rateGroup(*m::modeByHz(144)), {}, transmitted));
  CHECK(m::sendRateGroup(io, {}, timing, transmitted));
  CHECK(!transmitted && io.stores.empty());
  CHECK(m::switchTiming(io, 75, kAllTimings).why);
  CHECK(m::switchTiming(io, 60, {refresh::Db::direct}).why);
  io.regs[kGcc + kGccDispAhb] = 0x80000000;
  CHECK(m::switchTiming(io, 90, kAllTimings).why);
  io = model::modeSwitchFixture();
  io.regs[kDispCc + kCcPclk1] = 0x80000000;
  CHECK(m::switchTiming(io, 90, kAllTimings).why);
  io = model::modeSwitchFixture();
  io.regs[intfReg(1, kIntfProgFetch)] = 0;
  CHECK(m::switchTiming(io, 90, kAllTimings).why);
  io = model::modeSwitchFixture();
  io.dsi[0].total ^= 1;
  CHECK(m::switchTiming(io, 90, kAllTimings).why);
  io = model::modeSwitchFixture();
  io.regs[dsiReg(0, kDsiTpgCtrl)] = 1;
  CHECK(m::switchTiming(io, 90, kAllTimings).why);
  CHECK(io.stores.empty() && io.dcs.empty());
  CHECK(!storeAllowed(intfReg(1, kIntfHsyncCtl), 1));
  CHECK(storeAllowed(intfReg(1, kIntfHsyncCtl), 1, true));
  CHECK(storeAllowed(intfReg(1, kIntfProgFetch), 1));   // M5 already owns this register
  CHECK(!storeAllowed(intfReg(0, kIntfProgFetch), 1, true));
  CHECK(!storeAllowed(dsiReg(0, kDsiActiveV), 1, true));
  CHECK(!storeAllowed(kTlmm + uint64_t(kPanelIdGpio) * kTlmmStride, 1, true));
}

void counterAndFlushGate()
{
  auto io = model::modeSwitchFixture();
  for (unsigned l = 0; l < 2; ++l) {
    io.countEnableIgnored[l] = true;
    io.intf[l + 1].counting = true;
  }
  CHECK(switchOk(io, 60, {}));  // NativeGopDisplay's initial request on a 120 Hz boot
  checkMode(io, 60);
  CHECK(switchOk(io, 144));
  checkMode(io, 144);
  CHECK(io.rd(intfReg(1, kIntfCountEn)) == 0 && io.rd(intfReg(2, kIntfCountEn)) == 0);
  CHECK(io.glitches == 0 && io.commandsInFrame == 0 && io.refused.empty());

  auto wrapped = model::modeSwitchFixture();
  for (unsigned i = 1; i <= 2; ++i) wrapped.intf[i].frames = UINT32_MAX - 1;
  const auto acrossWrap = m::switchTiming(wrapped, 60, {});
  CHECK(!acrossWrap.why && acrossWrap.counters.moving && acrossWrap.rate.lockstep);
  CHECK(wrapped.intf[1].frames < 10 && wrapped.intf[2].frames < 10);

  auto disabled = model::modeSwitchFixture();
  const m::Options off{.fixedHz = m::bootModeHz(0)};
  const auto unexpected = [] { CHECK(false); };
  for (unsigned hz : {0u, 60u, 120u, 144u}) {
    const auto r = m::switchTo(disabled, hz, off, unexpected, unexpected);
    CHECK(r.why && !r.timingTouched && !r.counters.sampled);
  }
  CHECK(disabled.stores.empty() && disabled.dcs.empty() && disabled.bandwidthVotes.empty() && disabled.ns == 0);

  auto checkRefusal = [](model::Dpu &blocked, const char *expected) {
    const auto unexpected = [] { CHECK(false); };
    const auto r = m::switchTo(blocked, 60, {}, unexpected, unexpected);
    CHECK(r.from == 120 && r.why && !r.timingTouched && !r.reverted);
    CHECK(blocked.stores.empty() && blocked.dcs.empty());
    if (!r.why) return;
    char line[256] = {};
    m::logFailure(r, 60, [&](const char *fmt, auto... args) {
      std::snprintf(line, sizeof(line), fmt, args...);
    });
    CHECK(std::strcmp(line, expected) == 0);
    checkMode(blocked, 120);
  };

  io = model::modeSwitchFixture();
  for (unsigned i = 1; i <= 2; ++i)
    io.regs[intfReg(i, kIntfCountEn)] = 3;  // enable bits read back, both counters still frozen
  checkRefusal(io, "mode: 120 -> 60 Hz: INTF counters not advancing in lockstep "
                   "(count-en 3/3, frame deltas 0/0, lines 0/0 -> 0/0, line moved 0/0); refused");

  io = model::modeSwitchFixture();
  io.intf[1].counting = io.intf[2].counting = true;
  io.ctlFlush = kFlushIntf;
  io.flushStuck = true;
  checkRefusal(io, "mode: 120 -> 60 Hz: CTL flush is pending (CTL0, CTL_FLUSH 0x80000000); refused");
}

void commandClockWrap()
{
  struct WrappedDpu : model::Dpu {
    uint64_t nowUs() { return (UINT64_MAX - 8250) + model::Dpu::nowUs(); }
  } io;
  static_cast<model::Dpu &>(io) = model::modeSwitchFixture();
  io.intf[1].counting = io.intf[2].counting = true;
  const auto &mode = *m::modeByHz(120);
  const auto path = readPath(io);
  const auto timing = m::plan(m::geometry(m::readTiming(io, path.link[0], 0)), mode);
  bool transmitted = false;
  CHECK(!m::sendRateGroup(io, m::rateGroup(mode), timing, transmitted));
  CHECK(transmitted && io.dcs.size() == 8 && io.commandsInFrame == 0);
}

void rollback()
{
  auto io = model::modeSwitchFixture();
  io.dropStore = intfReg(2, kIntfProgFetch);
  io.dropValue = 0x106da1;
  io.dropCount = 1;
  auto r = m::switchTiming(io, 144, kAllTimings);
  CHECK(r.why && r.reverted && !r.restoreWhy);
  checkMode(io, 120);

  io = model::modeSwitchFixture();
  io.dropStore = dsiReg(1, kDsiTotal);
  io.dropValue = 0x120b023f;
  io.dropCount = 1;
  r = m::switchTiming(io, 60, {});
  CHECK(r.why && r.reverted && !r.restoreWhy);
  checkMode(io, 120);

  io = model::modeSwitchFixture();
  CHECK(switchOk(io, 144));
  io.underrunAfterDma = 1;   // in the switch itself: told, and the mode stays
  io.handleUnderrunIrq = true;
  r = m::switchTiming(io, 90, kAllTimings);
  CHECK(!r.why && !r.reverted && r.transitionUnderruns == kUnderrunBits && !r.underruns && !io.modeUnderruns());
  checkMode(io, 90);
  CHECK(switchOk(io, 144));
  io.dsiTimingDelay[1] = 1;   // both halves accepted the new group before the timing check failed
  r = m::switchTiming(io, 90, kAllTimings);
  CHECK(r.why && r.reverted && !r.restoreWhy);
  checkMode(io, 144);

  io = model::modeSwitchFixture();
  io.dmaHang[1] = true;
  r = m::switchTiming(io, 144, kAllTimings);
  CHECK(r.why && r.reverted && r.restoreWhy);
  CHECK(io.dsi[0].total == 0x0905023f && io.dsi[1].total == 0x0905023f);
  CHECK(io.half[0].b2 == 0x91 && io.half[0].b3 == 0x40);  // the idle link got the old group
  CHECK(io.dsi[1].dmaPending);  // still owned by hardware
  CHECK(io.glitches == 0 && io.commandsInFrame == 0);

  io = model::modeSwitchFixture();
  io.lateDmas = 2;   // both completions are seen after the porch: done is done
  r = m::switchTiming(io, 144, kAllTimings);
  CHECK(!r.why && !r.reverted);
  checkMode(io, 144);

  // A link that reports an error for the rate command, and for the one of the way back: the old rate was verified and runs on.
  for (unsigned errors = 1; errors <= 2; ++errors) {
    io = model::modeSwitchFixture();
    io.ackErrors = errors;
    r = m::switchTiming(io, 144, kAllTimings);
    CHECK(r.why && std::strstr(r.why, "reported an error") && r.reverted && !r.restoreWhy);
    CHECK(!r.commandWhy == (errors == 1) && m::outcome(r) == m::ModeOutcome::rolledBack);
    checkMode(io, 120);
  }

  io = model::modeSwitchFixture();
  io.flushStuck = true;
  r = m::switchTiming(io, 90, kAllTimings);
  CHECK(r.why && r.reverted && r.restoreWhy);
  CHECK(io.half[0].b2 == 0x91 && io.half[0].b3 == 0x40 && io.half[1].b2 == 0x91 && io.half[1].b3 == 0x40);   // the panel runs the old rate

  // The pen clear is out and the switch behind it fails: the 60 Hz group is back on both halves.
  for (unsigned fault = 0; fault < 3; ++fault) {
    io = model::modeSwitchFixture();
    CHECK(switchOk(io, 60, {}));
    if (fault == 0) io.dsiTimingDelay[0] = 1;
    if (fault == 1) {
      io.dropStore = intfReg(2, kIntfProgFetch);
      io.dropValue = 0x106da1;
      io.dropCount = 1;
    }
    if (fault == 2) io.minFetchLineNs = 3300;
    r = m::switchTiming(io, 144, kAllTimings);
    CHECK(r.why && r.from == 60 && r.reverted && !r.restoreWhy);
    checkMode(io, 60);
    CHECK(!io.commandsInFrame && io.refused.empty());
  }
}

void qual1Underrun()
{
  auto io = model::modeSwitchFixture();
  for (unsigned l = 0; l < 2; ++l) {
    io.countEnableIgnored[l] = true;
    io.intf[l + 1].counting = true;
  }
  io.minFetchLineNs = 3300;  // between the 144 and 120/60 Hz line times
  io.handleUnderrunIrq = true;
  CHECK(switchOk(io, m::kBootModeHz, {}));
  checkMode(io, m::kBootModeHz);

  const auto unexpected = [] { CHECK(false); };
  const auto stores = io.stores.size();
  // A stale WindowServer choice (144 Hz in qual1) cannot reach the timing or command path.
  for (unsigned hz : {144u, 90u, 120u}) {
    const auto refused = m::switchTo(io, hz, {}, unexpected, unexpected);
    CHECK(refused.why && !refused.timingTouched && !refused.reverted);
  }
  CHECK(io.stores.size() == stores && io.dcs.empty() && io.bandwidthVotes.empty() && !io.modeUnderruns());
  CHECK(switchOk(io, m::kBootModeHz, {}));  // an already running 60 Hz mode must verify without staging
  for (size_t n = stores; n < io.stores.size(); ++n)
    CHECK(io.stores[n].pa == intfReg(1, kIntfCountEn) || io.stores[n].pa == intfReg(2, kIntfCountEn));
  checkMode(io, m::kBootModeHz);

  // Exercise the old failing request in the timed model only. The same starvation continues
  // until the recovery latch. Those IRQ-sticky bits cannot fail the restored 60 Hz interval.
  const auto r = m::switchTiming(io, 144, kAllTimings);
  CHECK(r.from == 60 && r.reverted && r.timingTouched && r.rate.lockstep);
  CHECK(r.why && std::strcmp(r.why, "an INTF underran") == 0);
  CHECK(r.restoreTransitionUnderruns == kUnderrunBits && !r.restoreWhy && !io.modeUnderruns());
  CHECK(io.dcs.size() == 22 && io.glitches == 0);
  checkMode(io, 60);

  // Also exercise an accepted VFP-only boot switch with a missing latch on one link.
  io = model::modeSwitchFixture();
  io.dropStore = intfReg(2, kIntfProgFetch);
  io.dropValue = 0x280441;
  io.dropCount = 1;
  const auto restoredBoot = m::switchTiming(io, m::kBootModeHz, {});
  CHECK(restoredBoot.why && restoredBoot.reverted && !restoredBoot.restoreWhy);
  CHECK(restoredBoot.from == m::kInheritedModeHz && io.dcs.empty());
  checkMode(io, m::kInheritedModeHz);

  io = model::modeSwitchFixture();
  io.minFetchLineNs = 3700;  // a fault that continues after restoring the old timing
  const auto brokenBoot = m::switchTiming(io, m::kBootModeHz, {});
  CHECK(brokenBoot.why && brokenBoot.reverted && brokenBoot.restoreTransitionUnderruns);
  CHECK(brokenBoot.restoreWhy && std::strcmp(brokenBoot.restoreWhy, "an INTF underran") == 0);
  CHECK(io.modeUnderruns() && io.dcs.empty());

  io = model::modeSwitchFixture();
  CHECK(switchOk(io, 90));
  const auto inheritedStores = io.stores.size();
  const auto wrongBootMode = m::switchTiming(io, m::kBootModeHz, {});
  CHECK(wrongBootMode.why && wrongBootMode.from == 90 && !wrongBootMode.timingTouched);
  CHECK(io.stores.size() == inheritedStores);
}

void fixed120Boot()
{
  static_assert(m::bootModeHz(1) == 60 && m::bootModeHz(120) == 120);
  static_assert(!m::bootModeHz(0) && m::bootModeHz(60) == 60 && m::bootModeHz(90) == 90);
  const m::Options options{.fixedHz = m::bootModeHz(120)};
  auto io = model::modeSwitchFixture();
  for (unsigned l = 0; l < 2; ++l) {
    io.countEnableIgnored[l] = true;
    io.intf[l + 1].counting = true;
  }
  io.minFetchLineNs = 3300;  // the inherited resources can feed 120 but would underrun at 144
  const auto unexpected = [] { CHECK(false); };
  const auto inherited = m::switchTo(io, 120, options, unexpected, unexpected);
  CHECK(!inherited.why && inherited.from == 120 && !inherited.timingTouched && !inherited.reverted);
  CHECK(inherited.rate.lockstep && inherited.rate.milliHz >= 117600 && inherited.rate.milliHz <= 122400);
  for (const auto &s : io.stores)
    CHECK(s.pa == intfReg(1, kIntfCountEn) || s.pa == intfReg(2, kIntfCountEn));
  checkMode(io, 120);

  const auto stores = io.stores.size();
  for (unsigned hz : {60u, 90u, 144u}) {
    const auto refused = m::switchTo(io, hz, options, unexpected, unexpected);
    CHECK(refused.why && !refused.timingTouched && !refused.reverted);
  }
  CHECK(io.stores.size() == stores && io.dcs.empty() && io.bandwidthVotes.empty());

  // The measurement must catch starvation even when all inherited timing words already match.
  io.minFetchLineNs = 3700;
  const auto starved = m::switchTo(io, 120, options, unexpected, unexpected);
  CHECK(starved.why && std::strcmp(starved.why, "an INTF underran") == 0);
  CHECK(!starved.timingTouched && !starved.reverted && starved.rate.lockstep);

  io = model::modeSwitchFixture();
  io.minFetchLineNs = 3300;
  CHECK(switchOk(io, 60, {}));
  auto fail = io;
  const auto up = m::switchTiming(io, 120, options);
  CHECK(!up.why && up.from == 60 && up.timingTouched && !up.reverted && up.rate.lockstep);
  CHECK(io.dcs.empty() && !io.glitches && !io.modeUnderruns() && io.refused.empty());
  checkMode(io, 120);

  fail.dropStore = intfReg(2, kIntfProgFetch);
  fail.dropValue = 0x13b6c1;
  fail.dropCount = 1;
  const auto restored = m::switchTiming(fail, 120, options);
  CHECK(restored.why && restored.from == 60 && restored.reverted && !restored.restoreWhy);
  CHECK(fail.dcs.empty() && !fail.modeUnderruns());
  checkMode(fail, 60);
}

void fixed144Boot()
{
  static_assert(m::bootModeHz(144) == 144);
  static_assert(m::scanoutAvgKBps(kModes[0]) == 5109350 && m::scanoutAvgKBps(kModes[1]) == 4257792);
  static_assert(m::scanoutAvgKBps(kModes[3]) == 4257792);  // 60 Hz doubles the total lines
  static_assert(m::kMm0PeakKBps == 4257792);
  constexpr auto mm0At144 = m::mm0Vote(kModes[0], 2000000, 32);
  constexpr auto mm0At120 = m::mm0Vote(kModes[1], 2000000, 32);
  static_assert(mm0At144.average == 1277 && mm0At120.average == 1064);
  static_assert(mm0At144.peak == 2128 && mm0At120.peak == mm0At144.peak);
  static_assert(m::mm0Vote(kModes[0], 0, 32).average == 0 && m::mm0Vote(kModes[0], 1, 0).peak == 0);
  static_assert(m::mm0Vote(kModes[0], 1, 32).average == Sm8750RpmhBcmVoteMask);
  // The fullscreen video's fetch on top (piano-dpu-yuv, docs/drivers/dpu.md increment 2): NV12 is width * height * 1.5 bytes a frame at the
  // mode's rate with the base path's 20 % prefill margin; 0 leaves the base vote word for word, otherwise both fields carry it.
  static_assert(m::videoFetchKBps(1920, 1080, 120) == 447897 && m::videoFetchKBps(3200, 2136, 120) == 1476403 &&
                m::videoFetchKBps(1920, 1080, 144) == 537477 && m::videoFetchKBps(0, 1080, 120) == 0);
  static_assert(m::mm0Vote(kModes[1], 2000000, 32, 0).average == mm0At120.average &&
                m::mm0Vote(kModes[1], 2000000, 32, 0).peak == mm0At120.peak &&
                m::mm0Vote(kModes[0], 2000000, 32, 0).average == mm0At144.average);
  constexpr auto mm0Video = m::mm0Vote(kModes[1], 2000000, 32, m::videoFetchKBps(1920, 1080, 120));
  static_assert(mm0Video.average == 1176 && mm0Video.peak == 2352);
  static_assert(mm0Video.average > mm0At120.average && mm0Video.peak > mm0At120.peak);
  static_assert(m::mm0Vote(kModes[1], 0, 32, 1000).average == 0 && m::mm0Vote(kModes[1], 1, 32, 1000).average == Sm8750RpmhBcmVoteMask);
  // A mode switch while a video is staged (DpuSlices.cpp voteModeBandwidth): the acknowledged video vote keeps its bytes per frame and is
  // scaled to the new mode's rate, so base(new mode) + video(new rate) is voted, never the base alone; clearing returns the base word.
  constexpr m::VideoVote videoAt120 = [] { m::VideoVote v; v.set(120, m::videoFetchKBps(1920, 1080, 120)); return v; }();
  static_assert(videoAt120.kbpsAt(120) == 447897);              // the same rate: exactly the acknowledged vote
  static_assert(videoAt120.kbpsAt(144) == 537476 && videoAt120.kbpsAt(144) + 1 >= m::videoFetchKBps(1920, 1080, 144) &&
                videoAt120.kbpsAt(144) <= m::videoFetchKBps(1920, 1080, 144));   // bytes per frame x 144 (the direct form rounds up by 1)
  static_assert(videoAt120.kbpsAt(60) == 223949);               // 60 Hz: half the fetch
  constexpr auto mm0Switched = m::mm0Vote(kModes[0], 2000000, 32, videoAt120.kbpsAt(kModes[0].hz));
  static_assert(mm0Switched.average > mm0At144.average && mm0Switched.peak > mm0At144.peak);   // 144 + video, not 144 alone
  static_assert(mm0Switched.average == m::mm0Vote(kModes[0], 2000000, 32, 537476).average);
  constexpr m::VideoVote videoCleared = [] { m::VideoVote v; v.set(120, 447897); v.set(120, 0); return v; }();
  static_assert(videoCleared.kbps == 0 && videoCleared.hz == 0 && videoCleared.kbpsAt(144) == 0 && videoCleared.kbpsAt(120) == 0);
  static_assert(m::mm0Vote(kModes[0], 2000000, 32, videoCleared.kbpsAt(kModes[0].hz)).average == mm0At144.average &&
                m::mm0Vote(kModes[0], 2000000, 32, videoCleared.kbpsAt(kModes[0].hz)).peak == mm0At144.peak &&
                m::mm0Vote(kModes[1], 2000000, 32, videoCleared.kbpsAt(120)).average == mm0At120.average &&
                m::mm0Vote(kModes[1], 2000000, 32, videoCleared.kbpsAt(120)).peak == mm0At120.peak);   // none staged: the base word exactly
  static_assert(m::VideoVote{}.kbpsAt(144) == 0);
  constexpr m::Mm0Vote dp{113, 3000};
  const auto panelVote = [](uint32_t width, uint32_t height) {
    return m::mm0Vote(kModes[1], 2000000, 32, m::videoFetchKBps(width, height, 120));
  };
  for (const auto panel : {panelVote(0, 0), panelVote(1920, 1080), panelVote(3200, 2136), panelVote(0, 0)}) {
    const auto both = m::mergeDpMm0(panel, dp, mm0At120.average);
    CHECK(both.average == panel.average + dp.average && both.peak >= panel.peak && both.peak >= dp.peak);
  }

  const m::Options options{.fixedHz = m::kHighModeHz};
  for (unsigned from : {60u, 120u}) {
    auto io = model::modeSwitchFixture();
    io.minFetchLineNs = 3300;
    if (from == 60) CHECK(switchOk(io, from, {}));
    const size_t start = io.stores.size();

    auto refused = io;
    refused.bandwidthVoteFails = true;
    const auto blocked = m::switchTiming(refused, 144, options);
    CHECK(blocked.why && !blocked.timingTouched && !blocked.reverted);
    CHECK(refused.bandwidthVotes.size() == 1 && refused.dcs.empty());
    for (size_t n = start; n < refused.stores.size(); ++n)
      CHECK(refused.stores[n].pa == intfReg(1, kIntfCountEn) || refused.stores[n].pa == intfReg(2, kIntfCountEn));
    checkMode(refused, from);

    auto starved = io;
    const auto restored = m::switchTiming(starved, 144, options);
    CHECK(restored.why && restored.reverted && restored.from == from && !restored.restoreWhy);
    CHECK(restored.underruns == kUnderrunBits && starved.bandwidthVotes.size() == 2);   // the 144 MHz vote, then the restored rate
    checkMode(starved, from);

    io.votedMinFetchLineNs = 2900;
    const auto result = m::switchTiming(io, 144, options);
    CHECK(!result.why && result.timingTouched && !result.reverted && result.rate.lockstep && !result.underruns);
    CHECK(io.bandwidthVotes.size() == 1 && io.bandwidthVotes.front() < io.stores.size());
    if (!io.bandwidthVotes.empty())
      for (size_t n = start; n < io.bandwidthVotes.front(); ++n)
        CHECK(io.stores[n].pa == intfReg(1, kIntfCountEn) || io.stores[n].pa == intfReg(2, kIntfCountEn));
    CHECK(io.dcs.size() == (from == 60 ? 14u : 8u) && !io.glitches && io.refused.empty());
    checkMode(io, 144);

    const auto path = readPath(io);
    const panel::Options sleep;
    const auto off = panel::panelOff(io, path, sleep);
    CHECK(off.ok && off.enginesStopped);
    CHECK(panel::panelOn(io, path, sleep, off.enginesStopped, off.fetch).ok);
    checkMode(io, 144);
    CHECK(io.bandwidthVotes.size() == 1 && !io.modeUnderruns());
  }

  auto io = model::modeSwitchFixture();
  io.ctlFlush = 0x10;
  const auto pending = m::switchTiming(io, 144, options);
  CHECK(pending.why && !pending.timingTouched && io.bandwidthVotes.empty());
}

void sleepAndFetch()
{
  for (unsigned hz : {60u, 90u, 120u, 144u})
  for (bool stopEngines : {true, false}) {
    auto io = model::modeSwitchFixture();
    CHECK(switchOk(io, hz));
    const auto path = readPath(io);
    panel::Options options;
    options.engines = stopEngines;
    const auto off = panel::panelOff(io, path, options);
    CHECK(off.ok && off.enginesStopped == stopEngines);
    const auto stores = io.stores.size(), commands = io.dcs.size();
    m::Options modeOptions;
    modeOptions.panelUnavailable = off.ok;
    const auto unexpected = [] { CHECK(false); };
    const unsigned other = hz == 60 ? 90 : 60;
    const auto blocked = m::switchTo(io, other, modeOptions, unexpected, unexpected);
    CHECK(blocked.why && !blocked.timingTouched && !blocked.reverted);
    CHECK(io.stores.size() == stores && io.dcs.size() == commands);
    for (unsigned i = 1; i <= 2; ++i) {
      CHECK(io.half[i - 1].sleeping && !io.half[i - 1].displayOn);
      CHECK(bool(io.rd(intfReg(i, kIntfConfig)) & kIntfConfigProgFetch) == !stopEngines);
      CHECK(io.intf[i].on == !stopEngines);
    }
    CHECK(panel::panelOn(io, path, options, off.enginesStopped, off.fetch).ok);
    checkMode(io, hz);
    for (unsigned i = 1; i <= 2; ++i) CHECK(io.rd(intfReg(i, kIntfConfig)) & kIntfConfigProgFetch);
    CHECK(switchOk(io, other));   // the choice made while it slept, taken after the wake
    checkMode(io, other);
    CHECK(!io.glitches && !io.desync && !io.commandsInFrame && io.refused.empty());
  }
}

void nightShiftAndCleanEpochs()
{
  auto io = model::modeSwitchFixture();
  io.resetPccOnTimingChange = true;
  pcc::PanelPcc base;
  CHECK(pcc::capturePanelPcc(io, readPath(io), base));
  pcc::PanelPcc last = base;
  pcc::NightShift state;
  const uint64_t whitePoint[9] = {1ull << 32, 1ull << 29, 0, 0, 3ull << 30, 0, 0, 0, 1ull << 31};
  CHECK(state.setMatrix(whitePoint) == pcc::NightShift::Input::accepted);
  state.setCorrection(pcc::kOne / 2);
  const auto wanted = pcc::nightShiftPrograms(base, state);
  CHECK(pcc::updateNightShift(io, readPath(io), wanted, last, false).result.ok);

  struct TestFlipHardware {} hw;
  flip::Flipper flipper(hw);
  using Action = flip::CleanEpoch::Action;
  unsigned cleans = 0, walks = 0, barriers = 0;
  auto prepare = [&](unsigned slot) {
    constexpr uint64_t generation = 1;   // the memory's attributes never change here
    return flipper.cleanEpochs[slot].prepare(flip::CleanReason::eligible, generation, [&] {
      ++walks;
      return true;
    }, [&](bool whole) {
      CHECK(whole);
      ++cleans;
      return true;
    }, [&] { ++barriers; }).action;
  };
  for (unsigned i = 0; i < smmu::kSlots; ++i) CHECK(prepare(i) == Action::initialized);

  unsigned invalidations = 0, replays = 0;
  auto invalidate = [&] {
    ++invalidations;
    flipper.invalidateCleanEpochs();
  };
  auto replay = [&] {
    ++replays;
    CHECK(io.pccActive[0][0] == 0 && io.pccActive[1][0] == 0 && !io.ucscActive[0][0] && !io.ucscActive[1][0]);
    CHECK(pcc::updateNightShift(io, readPath(io), wanted, last, true).result.ok);
  };
  // The matrix in the pipes' UCSC, the correction in the PCC.
  const uint32_t tint[kUcscWords] = {0x00300256, 0x30003c00, 0, 0x3a000000, 0, 0, 0x3800, 0x3c000000, 0x3c000000, 0x3c000000, 0x3c000000};
  auto checkColor = [&] {
    for (unsigned d = 0; d < 2; ++d)
      for (unsigned k = 0; k < 9; ++k) CHECK(io.pccActive[d][0] == 1 && io.pccActive[d][4 + k] == (k % 4 ? 0u : 0x4000u));
    CHECK(io.tinted(tint));
  };
  checkColor();
  CHECK(!m::switchTo(io, 120, kAllTimings, invalidate, replay).why);
  CHECK(m::switchTo(io, 75, kAllTimings, invalidate, replay).why);
  CHECK(!invalidations && !replays && prepare(0) == Action::skipped);

  CHECK(!m::switchTo(io, 144, kAllTimings, invalidate, replay).why);
  CHECK(invalidations == 1 && replays == 1);
  checkColor();
  for (unsigned i = 0; i < smmu::kSlots; ++i) CHECK(prepare(i) == Action::initialized);
  CHECK(prepare(0) == Action::skipped);

  io.dsiTimingDelay[0] = 1;
  const auto failed = m::switchTo(io, 90, kAllTimings, invalidate, replay);
  CHECK(failed.why && failed.reverted && !failed.restoreWhy);
  CHECK(invalidations == 2 && replays == 2);
  checkColor();
  for (unsigned i = 0; i < smmu::kSlots; ++i) CHECK(prepare(i) == Action::initialized);
  CHECK(cleans == 3 * smmu::kSlots && walks == cleans && barriers == 2);

  io.flushStuck = true;
  const auto unrestored = m::switchTo(io, 90, kAllTimings, invalidate, replay);
  CHECK(unrestored.why && unrestored.restoreWhy);
  CHECK(invalidations == 3 && replays == 2 && !flipper.cleanEpochs[0].known());
}

struct RuntimeIo : model::Dpu {
  unsigned largestSleepMs = 0;
  bool hideTimingWindow = false;

  explicit RuntimeIo(unsigned fetchLines = 67) : model::Dpu(model::modeSwitchFixture())
  {
    for (unsigned i = 1; i <= 2; ++i) {
      intf[i].fetch = regs[intfReg(i, kIntfProgFetch)] = (2310 - fetchLines) * 576 + 1;
      intf[i].counting = true;
      regs[intfReg(i, kIntfCountEn)] = 3;
      regs[intfReg(i, kIntfConfig2)] |= kIntfDynamicRefresh;
    }
  }
  void sleepMs(uint32_t ms)
  {
    if (ms > largestSleepMs) largestSleepMs = ms;
    model::Dpu::sleepMs(ms);
  }
  uint32_t rd(uint64_t address)
  {
    const uint32_t value = model::Dpu::rd(address);
    if (hideTimingWindow && (address == intfReg(1, kIntfLineCount) || address == intfReg(2, kIntfLineCount)))
      return 2000 + value % 100;
    return value;
  }
};

constexpr m::Options kRuntime{.fixedHz = 120, .runtime = true};

void runtimeRoundTrips()
{
  const auto db = refresh::dbWords(kRuntime.db);
  const uint64_t expectedWrites[] = {
    kMdp + kTopIntrClear,
    dsiReg(0, db.mode), dsiReg(0, kDsiTotal), dsiReg(0, db.flush),
    dsiReg(1, db.mode), dsiReg(1, kDsiTotal), dsiReg(1, db.flush),
    intfReg(1, kIntfProgFetch), intfReg(1, kIntfVsyncPeriod), intfReg(1, kIntfProgDrStart),
    intfReg(2, kIntfProgFetch), intfReg(2, kIntfVsyncPeriod), intfReg(2, kIntfProgDrStart),
    ctlReg(0, kCtlIntfFlush), ctlReg(0, kCtlFlush), dsiReg(0, db.flush), dsiReg(0, db.mode), dsiReg(1, db.flush), dsiReg(1, db.mode)
  };
  for (unsigned fetchLines : {67u, 24u}) {
    RuntimeIo io(fetchLines);
    io.intf[1].frames = io.intf[2].frames = UINT32_MAX - 2;
    unsigned invalidations = 0, replays = 0;
    for (unsigned trip = 0; trip < 100; ++trip) {
      for (unsigned hz : {60u, 120u}) {
        const unsigned oldHz = hz == 60 ? 120 : 60;
        // Vary entry across the frame, including just after the timing window.
        io.delayUs((trip * 379) % (1000000 / oldHz));
        const auto start = io.nowUs();
        io.stores.clear();
        io.largestSleepMs = 0;
        auto options = kRuntime;
        options.previousHz = oldHz;
        const auto result = m::switchRuntime(io, hz, options, [&] { ++invalidations; }, [&] {
          ++replays;
          return m::ColorReplay::verified;
        });
        if (result.why)
          std::printf("runtime %u lines trip %u %u -> %u: %s (restore: %s, rate %llu mHz, elapsed %llu us)\n",
                      fetchLines, trip, result.from, hz, result.why, result.restoreWhy ? result.restoreWhy : "none",
                      (unsigned long long)result.rate.milliHz, (unsigned long long)(io.nowUs() - start));
        CHECK(!result.why && !result.reverted && result.timingTouched);
        CHECK(!result.counters.sampled && result.rate.lockstep && result.rate.frames[0] == 1 && result.rate.frames[1] == 1);
        CHECK(result.rate.milliHz > hz * 980 && result.rate.milliHz < hz * 1020);
        CHECK(io.nowUs() - start <= 2 * (m::frameBudgetUs(oldHz) + m::frameBudgetUs(hz)) + 1200);
        CHECK(io.largestSleepMs < 18);
        CHECK(io.stores.size() == sizeof expectedWrites / sizeof expectedWrites[0]);
        for (size_t i = 0; i < io.stores.size() && i < sizeof expectedWrites / sizeof expectedWrites[0]; ++i)
          CHECK(io.stores[i].pa == expectedWrites[i]);
        const unsigned vtotal = hz == 60 ? 4620 : 2310;
        for (unsigned l = 0; l < 2; ++l) {
          CHECK(io.intf[l + 1].fetch == (vtotal - fetchLines) * 576 + 1 && io.intf[l + 1].cur == vtotal * 576);
          CHECK(io.dsi[l].total == ((vtotal - 1) << 16 | 575) && !io.dsi[l].db && !io.dsi[l].armed);
        }
        CHECK(!io.ctlFlush && io.dcs.empty() && io.bandwidthVotes.empty() && !io.modeUnderruns());
      }
    }
    CHECK(io.glitches == 0 && io.refused.empty() && invalidations == 200 && replays == 200);
  }
}

void runtimeNativeModes()
{
  auto options = kRuntime;
  options.nativeModes = true;
  options.previousHz = 120;
  {
    RuntimeIo io;
    io.minFetchLineNs = 3300;
    io.votedMinFetchLineNs = 2900;
    options.previousHz = 120;
    unsigned invalidations = 0, replays = 0;
    for (unsigned hz : {90u, 60u, 90u, 144u, 90u, 120u, 144u, 60u, 144u, 120u, 60u, 120u}) {
      const size_t start = io.stores.size();
      const auto r = m::switchRuntime(io, hz, options, [&] { ++invalidations; }, [&] {
        ++replays;
        return m::ColorReplay::verified;
      });
      if (r.why)
        std::printf("native %u -> %u: %s (restore: %s)\n", r.from, hz, r.why, r.restoreWhy ? r.restoreWhy : "ok");
      CHECK(m::outcome(r) == m::ModeOutcome::committed && r.timingTouched && !r.clockWhy);
      if (r.why) break;  // no vote or clock record is guaranteed on refusal
      CHECK(r.from == options.previousHz && r.rate.lockstep && !r.underruns && !io.modeUnderruns());
      CHECK(r.rate.milliHz > hz * 980 && r.rate.milliHz < hz * 1020);
      checkMode(io, hz);
      if (hz == 144) {
        CHECK(io.bandwidthVotes.back() == start);
        CHECK(io.mmcxReads.back() >= start);
        CHECK(io.regs[mdpclock::kL] == mdpclock::kHigh.l && io.regs[mdpclock::kAlpha] == mdpclock::kHigh.alpha);
      } else if (options.previousHz == 144) {
        CHECK(io.bandwidthVotes.back() == io.stores.size());
        CHECK(io.regs[mdpclock::kL] == mdpclock::kInherited.l && io.regs[mdpclock::kAlpha] == mdpclock::kInherited.alpha);
      }
      options.previousHz = hz;
    }
    CHECK(invalidations == 12 && replays == 12 && io.bandwidthVotes.size() == 6 && io.clockSteps.size() == 6);
    CHECK(io.glitches == 0 && io.refused.empty());

    // One host misses the new TOTAL while the timing engines advance.
    // A verified rollback must permit another request with the old identity.
    io.dsiTimingDelay[1] = 1;
    auto change = [&] { return m::switchRuntime(io, 90, options, [] {}, m::noColorReplay); };
    CHECK(m::outcome(change()) == m::ModeOutcome::rolledBack);
    checkMode(io, 120);
    CHECK(m::outcome(change()) == m::ModeOutcome::committed);
    checkMode(io, 90);
  }

  options.previousHz = 120;
  for (unsigned fault = 0; fault < 5; ++fault) {
    RuntimeIo io;
    if (fault == 0) io.bandwidthVoteFails = true;
    if (fault == 1) io.mmcxVlvl = 0x100;
    if (fault == 2) io.pllLockFailures = 1;
    if (fault == 3) io.pllLockFailures = 2;
    if (fault == 4) {
      io.minFetchLineNs = 3300;
      io.votedMinFetchLineNs = 3200;  // MM0 succeeds but the 144 Hz line still underruns
    }
    const auto r = m::switchRuntime(io, 144, options, [] {}, m::noColorReplay);
    CHECK(r.why && r.from == 120);
    CHECK(r.clockUnsafe == (fault == 3));
    CHECK(r.timingTouched == (fault == 4));
    CHECK(m::outcome(r) == (fault == 4 ? m::ModeOutcome::rolledBack : m::ModeOutcome::unverified));
    CHECK(io.bandwidthVotes.size() == (fault == 0 || fault == 3 ? 1u : 2u));
    if (fault != 3) {
      checkMode(io, 120);
      CHECK(io.regs[mdpclock::kL] == mdpclock::kInherited.l);
    }
    if (fault == 4) CHECK(r.underruns && !io.modeUnderruns());
  }
  for (unsigned lockFailures : {1u, 2u}) {
    RuntimeIo io;
    options.previousHz = 120;
    CHECK(m::outcome(m::switchRuntime(io, 144, options, [] {}, m::noColorReplay)) == m::ModeOutcome::committed);
    io.pllLockFailures = lockFailures;
    options.previousHz = 144;
    const auto r = m::switchRuntime(io, 120, options, [] {}, m::noColorReplay);
    CHECK(r.clockWhy && r.clockUnsafe == (lockFailures == 2));
    CHECK(m::outcome(r) == (lockFailures == 1 ? m::ModeOutcome::committed : m::ModeOutcome::unverified));
    CHECK(io.bandwidthVotes.size() == 1);   // the high vote is retained until the clock is safe
    if (lockFailures == 1) checkMode(io, 120);
  }
}

// After an unverified change (Options::recover) the registers and the panel prove nothing: a timing that reads back right is written again
// with its rate group, and the frame cadence has to pass on both links. No fallback on moving counters.
struct CadenceIo : RuntimeIo {
  bool wrong = false;   // both halves count two frames in the time of one
  uint32_t rd(uint64_t pa)
  {
    const uint32_t v = RuntimeIo::rd(pa);
    return wrong && (pa == intfReg(1, kIntfFrameCount) || pa == intfReg(2, kIntfFrameCount)) ? 2 * v : v;
  }
};

void recoverWritesAgain()
{
  const m::Options native{.fixedHz = 120, .runtime = true, .nativeModes = true, .initialCadence = true, .recover = true};
  const m::Options family{.fixedHz = 120, .runtime = true, .vfpFamily = true, .initialCadence = true, .recover = true};
  const auto recover = [](CadenceIo &io, unsigned hz, const m::Options &o) {
    io.stores.clear();
    io.dcs.clear();
    return m::switchRuntime(io, hz, o, [] {}, m::noColorReplay);
  };
  CadenceIo io;
  for (auto &half : io.half) half.b2 = half.b3 = 0;   // a rate group that got lost
  auto r = recover(io, 120, native);
  CHECK(!r.why && r.from == 120 && r.timingTouched && !r.timingOnly && r.rate.frames[0] == 20 && r.rate.frames[1] == 20);
  CHECK(io.storesTo(dsiReg(0, kDsiTotal)) == 1 && io.storesTo(dsiReg(1, kDsiTotal)) == 1 && !io.glitches);
  checkMode(io, 120);
  for (const auto &half : io.half) CHECK(half.b2 == m::modeByHz(120)->b2 && half.b3 == m::modeByHz(120)->b3);
  r = recover(io, 120, family);
  CHECK(!r.why && r.timingTouched && io.dcs.empty() && io.storesTo(dsiReg(0, kDsiTotal)) == 1);
  // From 144 Hz, and with the 144 Hz clock left behind under a lower timing: the clock ends at the lower rate's.
  io.voteModeBandwidth(*m::modeByHz(144));
  CHECK(io.stepMdpClock(mdpclock::kHighMdpHz).ok);
  r = recover(io, 120, native);
  CHECK(!r.why && !r.clockWhy && io.regs[mdpclock::kL] == mdpclock::kInherited.l);
  // Counters that move at the wrong cadence never pass, whatever the registers say.
  for (const auto &o : {native, family}) {
    io.wrong = true;
    r = recover(io, 120, o);
    CHECK(r.why && !r.timingOnly && m::outcome(r) == m::ModeOutcome::unverified);
    io.wrong = false;
    CHECK(!recover(io, 120, o).why);
  }
}

// The display clock gate closes behind the Nth store of a switch.
struct GateIo : RuntimeIo {
  size_t closeAt = 0;
  bool wr(uint64_t pa, uint32_t v)
  {
    const bool ok = RuntimeIo::wr(pa, v);
    if (closeAt && stores.size() == closeAt) regs[kDispCc + kCcMdssGdsc] = 0;
    return ok;
  }
};

// Each way a switch can fail, on all twelve directed pairs of the four published rates. What the panel can be put back from ends at the
// old rate, verified, and the same request then succeeds; what it cannot is told as unverified.
void nativeFaults()
{
  auto options = kRuntime;
  options.nativeModes = true;
  enum Fault { dsiLate, ctlLate, storeLost, underruns, ctlStuck, commandHangs, gateCloses, faults };
  unsigned restored = 0, unverified = 0;
  for (unsigned from : {60u, 90u, 120u, 144u})
    for (unsigned to : {60u, 90u, 120u, 144u})
      for (unsigned fault = 0; from != to && fault < faults; ++fault) {
        GateIo io;
        io.handleUnderrunIrq = true;
        options.previousHz = 120;
        CHECK(from == 120 || !m::switchRuntime(io, from, options, [] {}, m::noColorReplay).why);
        options.previousHz = from;
        const bool lineChanges = !(from + to == 180 && (from == 60 || from == 120));
        if (fault == dsiLate) io.dsiTimingDelay[1] = 1;
        if (fault == ctlLate) io.timingFlushDelay = 1;
        if (fault == storeLost) {
          io.dropStore = intfReg(2, kIntfProgFetch);
          io.dropValue = to == 144 ? 0x106da1 : to == 120 ? 0x13b6c1 : to == 90 ? 0x1a4901 : 0x280441;
          io.dropCount = 1;
        }
        if (fault == underruns) {
          if (to != 144) continue;   // the one rate whose line needs more than the boot votes
          io.minFetchLineNs = 3300;
          io.votedMinFetchLineNs = 3200;
        }
        if (fault == ctlStuck) io.flushStuck = true;
        if (fault == commandHangs) {
          if (!lineChanges) continue;   // 60 and 120 share the rate group: no command
          io.dmaHang[1] = true;
        }
        if (fault == gateCloses) io.closeAt = io.stores.size() + 8;
        const auto r = m::switchRuntime(io, to, options, [] {}, m::noColorReplay);
        CHECK(r.why && r.from == from && r.timingTouched);
        if (fault < ctlStuck) {
          CHECK(m::outcome(r) == m::ModeOutcome::rolledBack && !r.restoreWhy && !r.clockUnsafe);
          checkMode(io, from);
          CHECK(!io.modeUnderruns() && !io.commandsInFrame);
          CHECK((io.regs[mdpclock::kL] == mdpclock::kHigh.l) == (from == 144));
          io.votedMinFetchLineNs = 0;
          io.minFetchLineNs = 0;
          CHECK(m::outcome(m::switchRuntime(io, to, options, [] {}, m::noColorReplay)) == m::ModeOutcome::committed);
          checkMode(io, to);
          ++restored;
        } else {
          CHECK(m::outcome(r) == m::ModeOutcome::unverified && r.restoreWhy);
          ++unverified;
        }
      }
  std::printf("native faults: %u put back and repeated, %u told as unverified\n", restored, unverified);
}

void runtimeRefusalsAndRollback()
{
  const auto unexpected = [] { CHECK(false); };
  RuntimeIo io;
  constexpr m::Options fixed120{.fixedHz = 120};
  CHECK(m::switchTo(io, 60, fixed120, unexpected, unexpected).why && io.stores.empty());
  for (unsigned hz : {0u, 90u, 144u, UINT32_MAX})
    CHECK(m::switchTo(io, hz, kRuntime, unexpected, unexpected).why && io.stores.empty());
  const auto start = io.nowUs();
  CHECK(!m::switchTo(io, 120, kRuntime, unexpected, unexpected).why && io.stores.empty() && io.nowUs() - start < 200);
  auto sleeping = kRuntime;
  sleeping.panelUnavailable = true;
  CHECK(m::switchTo(io, 60, sleeping, unexpected, unexpected).why && io.stores.empty());
  io.ctlFlush = kFlushIntf;
  const auto busy = m::switchTo(io, 60, kRuntime, unexpected, unexpected);
  CHECK(busy.pendingFlush == kFlushIntf && io.stores.empty());

  io = RuntimeIo{};
  io.hideTimingWindow = true;
  const auto timedOut = m::switchTo(io, 60, kRuntime, unexpected, unexpected);
  CHECK(timedOut.why && timedOut.timedOut && !timedOut.timingTouched && !timedOut.reverted);
  CHECK(io.stores.empty() && io.nowUs() <= m::frameBudgetUs(120) + 200 && io.largestSleepMs < 18);

  for (unsigned fault = 0; fault < 4; ++fault) {
    io = RuntimeIo{};
    if (fault == 0) {
      io.dropStore = dsiReg(1, kDsiTotal);
      io.dropValue = 0x120b023f;
      io.dropCount = 1;
    } else if (fault == 1) {
      io.dsiTimingDelay[1] = 1;
    } else if (fault == 2) {
      io.timingFlushDelay = 1;
    } else {
      io.flushStuck = true;
    }
    unsigned invalidations = 0, replays = 0;
    io.handleUnderrunIrq = true;
    const auto failure = m::switchRuntime(io, 60, kRuntime, [&] { ++invalidations; }, [&] {
      ++replays;
      return m::ColorReplay::verified;
    });
    CHECK(failure.why && failure.timingTouched && failure.reverted && invalidations == 1);
    CHECK(io.nowUs() < 8 * m::frameBudgetUs(60) && io.largestSleepMs < 18);
    if (fault == 3) {
      CHECK(failure.restoreWhy && replays == 0);
    } else {
      CHECK(!failure.restoreWhy && replays == 1);
      CHECK(failure.restoreTransitionUnderruns && !io.modeUnderruns());
      checkMode(io, 120);
    }
    CHECK(io.dcs.empty() && io.bandwidthVotes.empty());
  }
}

void runtimeSettlesPendingFlush()
{
  auto options = kRuntime;
  options.previousHz = 120;
  for (bool stuck : {false, true}) {
    RuntimeIo io;
    io.ctlFlush = kFlushDspp;  // the previous color transaction still owns this frame
    io.flushStuck = stuck;
    unsigned invalidations = 0;
    const auto result = m::switchRuntime(io, 60, options, [&] { ++invalidations; }, m::noColorReplay);
    if (stuck) {
      CHECK(m::outcome(result) == m::ModeOutcome::unverified);
      CHECK(result.pendingFlush == kFlushDspp && !invalidations && io.stores.empty());
      CHECK(io.nowUs() < m::frameBudgetUs(120) + 1200);
    } else {
      CHECK(m::outcome(result) == m::ModeOutcome::committed && invalidations == 1);
      CHECK(!io.ctlFlush && io.stores.front().ns >= 8000000);
      checkMode(io, 60);
    }
  }
  RuntimeIo drifted;
  options.previousHz = 60;
  const auto result = m::switchRuntime(drifted, 120, options, [] { CHECK(false); }, m::noColorReplay);
  CHECK(m::outcome(result) == m::ModeOutcome::unverified && result.from == 120 && drifted.stores.empty());
}

void runtimePccProof()
{
  auto options = kRuntime;
  options.previousHz = 120;
  enum class Fault { none, replay, replayUcsc, restorePcc, pendingPcc, pccAfterTimingRollback };
  for (Fault fault : {Fault::none, Fault::replay, Fault::replayUcsc, Fault::restorePcc, Fault::pendingPcc, Fault::pccAfterTimingRollback}) {
    RuntimeIo io;
    pcc::PanelPcc base;
    auto path = readPath(io);
    CHECK(pcc::capturePanelPcc(io, path, base));
    pcc::NightShift warm;
    const uint64_t matrix[9] = {1ull << 32, 0, 0, 0, 3ull << 30, 0, 0, 0, 1ull << 31};
    CHECK(warm.setMatrix(matrix) == pcc::NightShift::Input::accepted);
    warm.setCorrection(pcc::kOne / 2);
    const auto last = pcc::nightShiftPrograms(base, warm);
    CHECK(pcc::applyColour(io, path, last, 60000).ok && io.tinted(last.ucsc.w));
    io.resetPccOnTimingChange = true;
    if (fault == Fault::pccAfterTimingRollback) {
      io.dropStore = dsiReg(1, kDsiTotal);
      io.dropValue = 0x120b023f;
      io.dropCount = 1;
    }
    unsigned invalidations = 0, replays = 0;
    const auto result = m::switchRuntime(io, 60, options, [&] { ++invalidations; }, [&] {
      if (++replays == 1) {
        if (fault == Fault::pendingPcc) {
          io.flushStuck = true;
        } else if (fault == Fault::replayUcsc) {
          io.dropStore = ucscReg(1, 0);
          io.dropValue = ucsc::kControl;
          io.dropCount = 1;
        } else if (fault != Fault::none) {
          io.dropStore = pccReg(1, kPccCoef[2][2]);
          io.dropValue = last.dspp[1].words.w[2][2];
          io.dropCount = fault == Fault::replay ? 1 : 2;
        }
      }
      return m::replayModePcc(io, readPath(io), last, m::frameBudgetUs(60));
    });
    CHECK(invalidations == 1);
    if (fault == Fault::none || fault == Fault::replay || fault == Fault::replayUcsc) {
      CHECK(m::outcome(result) == (fault == Fault::none ? m::ModeOutcome::committed : m::ModeOutcome::rolledBack));
      CHECK(replays == (fault == Fault::none ? 1u : 2u) && !io.ctlFlush);
      checkMode(io, fault == Fault::none ? 60 : 120);
      pcc::PanelPcc active;
      CHECK(pcc::capturePanelPcc(io, readPath(io), active));
      active.ucsc = last.ucsc;   // not captured: the latched words below
      CHECK(pcc::same(active, last) && io.tinted(last.ucsc.w));
    } else {
      CHECK(m::outcome(result) == m::ModeOutcome::unverified && result.restoreWhy && replays == 1);
      CHECK(result.reverted == (fault == Fault::pccAfterTimingRollback));
      if (fault == Fault::pendingPcc) CHECK(io.ctlFlush == (kFlushDspp | 0x3u));   // with VIG0 and VIG1
    }
    CHECK(io.dcs.empty() && io.bandwidthVotes.empty());
  }
}

}  // namespace

int main()
{
  pianodpu::testram::bind();   // the probed PA domain, before any page is offered to a window
  clockAndRail();
  fastModeAbortRestoresClock();
  allPairs();
  repeatedSwitches();
  refusals();
  counterAndFlushGate();
  commandClockWrap();
  rollback();
  qual1Underrun();
  fixed120Boot();
  fixed144Boot();
  sleepAndFetch();
  nightShiftAndCleanEpochs();
  runtimeRoundTrips();
  runtimeNativeModes();
  recoverWritesAgain();
  nativeFaults();
  runtimeRefusalsAndRollback();
  runtimeSettlesPendingFlush();
  runtimePccProof();
  std::printf("PianoDpu M3 mode switch: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}
