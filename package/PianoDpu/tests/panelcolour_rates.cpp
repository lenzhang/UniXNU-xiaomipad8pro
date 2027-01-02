// SPDX-License-Identifier: GPL-2.0-or-later
// Piano native selector, using the same timed INTF, DSI and PLL model as M3.
#include "DpuModeSwitch.h"
#include "dpu_model.h"
#include <cstdio>
#include <cstdlib>

using namespace pianodpu;
using namespace pianodpu::slices;
namespace m = pianodpu::modes;
namespace {
unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #expr); std::exit(1); } } while (0)

struct Timing {
  unsigned hz, line, lines, b2, b3;
};
constexpr Timing timings[] = {
  {120, 576, 2310, 0x91, 0x40}, {60, 576, 4620, 0x91, 0x40}, {144, 480, 2310, 0, 0},
  {90, 768, 2310, 0, 0x80}, {50, 576, 5544, 0x91, 0x40}, {48, 576, 5775, 0x91, 0x40},
  {30, 576, 9240, 0x91, 0x40},
};

void verify(model::Dpu &io, Timing t)
{
  const auto path = readPath(io);
  CHECK(path.ok && !io.ctlFlush && !io.modeUnderruns());
  m::LinkLive live[2];
  for (unsigned l = 0; l < 2; ++l) {
    live[l] = m::readTiming(io, path.link[l], l);
    CHECK(live[l].hsyncCtl == ((t.line << 16) | 16));
    CHECK(live[l].period == t.line * t.lines && live[l].period * t.hz == 159667200);
    CHECK(live[l].dsiTotal == (((t.lines - 1) << 16) | (t.line - 1)));
    CHECK(live[l].progFetch == (t.lines - 67) * t.line + 1);
    CHECK(io.half[l].b2 == t.b2 && io.half[l].b3 == t.b3 && !io.dsi[l].armed && !io.dsi[l].db);
  }
  CHECK(m::classify(live).hz == t.hz);
  live[1].period++;
  CHECK(!m::classify(live).hz);
  CHECK(!io.irqDepth && io.refused.empty());
}

// True Tone's matrix, on through every change.
constexpr ucsc::Words kTint = ucsc::words(pcc::Matrix{{{pcc::kOne, 0, 0}, {0, pcc::kOne / 2, 0}, {0, 0, pcc::kOne / 4}}});

m::Result change(model::Dpu &io, Timing from, Timing to)
{
  const m::Options opt{.fixedHz = 120, .runtime = true, .nativeModes = true, .previousHz = from.hz};
  pcc::PanelPcc last;
  CHECK(pcc::capturePanelPcc(io, readPath(io), last));
  last.ucsc = kTint;
  return m::switchRuntime(io, to.hz, opt, [] {}, [&] {
    return m::replayModePcc(io, readPath(io), last, m::frameBudgetUs(60));
  });
}

void transition(Timing from, Timing to)
{
  auto io = model::modeSwitchFixture();
  const m::Options boot{ .fixedHz = m::bootModeHz(from.hz)};
  CHECK(!m::switchTiming(io, from.hz, boot).why);
  verify(io, from);
  io.resetPccOnTimingChange = true;
  for (unsigned l = 0; l < 2; ++l) {
    io.pccActive[l][0] = io.pccShadow[l][0] = 1;
    io.pccActive[l][4] = io.pccShadow[l][4] = 0x8000 - l;
  }
  auto first = io.dcs.size();
  const auto r = change(io, from, to);
  if (r.why) std::fprintf(stderr, "%u -> %u: %s\n", from.hz, to.hz, r.why);
  CHECK(m::outcome(r) == m::ModeOutcome::committed && r.from == from.hz && r.timingTouched);
  CHECK(!r.clockWhy && !r.underruns && r.rate.lockstep && r.rate.frames[0] == 1 && r.rate.frames[1] == 1);
  CHECK(r.rate.milliHz > to.hz * 980 && r.rate.milliHz < to.hz * 1020);
  verify(io, to);
  for (unsigned l = 0; l < 2; ++l) CHECK(io.pccActive[l][0] == 1 && io.pccActive[l][4] == 0x8000 - l);
  CHECK(io.tinted(kTint.w));
  const bool group = from.b2 != to.b2 || from.b3 != to.b3;
  if (group && from.hz == 60) {   // the pen clear: three low-power writes a link ahead of the group
    for (unsigned i = 0; i < 6; ++i) CHECK(io.dcs.at(first + i).lowPower);
    first += 6;
  }
  CHECK(io.dcs.size() == first + (group ? 8 : 0));
  unsigned seen[2]{};
  for (auto i = first; i < io.dcs.size(); ++i) {
    const auto &cmd = io.dcs[i];
    CHECK(cmd.link < 2 && !cmd.lowPower);
    const unsigned n = seen[cmd.link]++;
    CHECK(cmd.command == (n == 0 ? 0xff : n == 1 ? 0xfb : n == 2 ? 0xb2 : 0xb3));
    CHECK(cmd.parameter == (n == 0 ? 0x10 : n == 1 ? 1 : cmd.command == 0xb2 ? to.b2 : to.b3));
  }
  CHECK(seen[0] == seen[1] && !io.glitches && !io.desync && !io.commandsInFrame);
}

void failures()
{
  auto io = model::modeSwitchFixture();
  CHECK(!m::switchTiming(io, 120, {.fixedHz = 120}).why);
  const auto slow = timings[6], high = timings[2];
  CHECK(!change(io, timings[0], slow).why);
  for (unsigned l : {0u, 1u}) {
    io.dsiTimingDelay[l] = 1;
    const auto r = change(io, slow, high);
    CHECK(m::outcome(r) == m::ModeOutcome::rolledBack && !r.clockUnsafe);
    CHECK(io.regs[mdpclock::kL] == mdpclock::kInherited.l && io.regs[mdpclock::kAlpha] == mdpclock::kInherited.alpha);
    verify(io, slow);
  }
  io.pllLockFailures = 1;
  const auto pll = change(io, slow, high);
  CHECK(pll.why && !pll.timingTouched && !pll.clockUnsafe);
  verify(io, slow);
  CHECK(!change(io, slow, high).why);
  verify(io, high);
  io.dsiTimingDelay[1] = 1;
  CHECK(m::outcome(change(io, high, slow)) == m::ModeOutcome::rolledBack);
  CHECK(io.regs[mdpclock::kL] == mdpclock::kHigh.l);
  verify(io, high);
  CHECK(!change(io, high, slow).why);
  verify(io, slow);
}
} // namespace

int main()
{
  CHECK(m::selectableRate(30, true));
  CHECK(m::bootModeHz(1) == 60 && m::bootModeHz(60) == 60);
  CHECK(!m::vfpRate(90) && !m::vfpRate(144) && m::vfpRate(24));
  for (auto t : timings) {
    CHECK(m::modeByHz(t.hz) && m::bootModeHz(t.hz) == t.hz);
    CHECK(m::admitsRate(t.hz, 120, true, true));
    CHECK(m::admitsRate(t.hz, 120, true, false) == (t.hz == 60 || t.hz == 120));
  }
  for (unsigned bad : {0u, 24u, 49u, 59u, 145u, UINT32_MAX})
    CHECK(!m::modeByHz(bad) && !m::selectableRate(bad, true));
  CHECK(!m::selectableRate((uintptr_t(1) << 32) + 30, true));
  for (auto from : timings)
    for (auto to : timings)
      if (to.hz != from.hz) transition(from, to);
  // A second startup verifier can find the selected timing already active.
  for (auto t : timings) {
    auto io = model::modeSwitchFixture();
    const m::Options opt{.fixedHz = t.hz};
    CHECK(!m::switchTiming(io, t.hz, opt).why);
    const auto again = m::switchTiming(io, t.hz, opt);
    if (again.why) std::fprintf(stderr, "reverify %u: %s\n", t.hz, again.why);
    CHECK(!again.why && !again.timingTouched && again.rate.lockstep);
  }
  failures();
  std::printf("panelcolour rates: 42 directed transitions, %u checks passed\n", checks);
}
