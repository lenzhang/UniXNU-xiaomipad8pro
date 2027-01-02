// SPDX-License-Identifier: GPL-2.0-or-later
// Timed register tests only. lit() models the digital route, not the LCD.
#include "DpuModeSwitch.h"
#include "DpuSliceArgs.h"
#include "dpu_model.h"
#include <cstdio>
#include <cstdlib>

using namespace pianodpu;
using namespace pianodpu::pcc;
namespace m = pianodpu::modes;
namespace {
unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #expr); std::exit(1); } } while (0)
constexpr uint64_t one = 1ull << 32;
constexpr uint64_t ref[9] = {one, 0, 0, 0, one, 0, 0, 0, one};
constexpr uint64_t warm[9] = {one, 0, 0, 0, one, 0, 0, 0, one / 2};
constexpr uint64_t blank[9]{};

void compare(model::Dpu &io, const PanelColour &wanted)
{
  PanelColour read;
  CHECK(captureColour(io, readPath(io), read));
  read.ucsc = wanted.ucsc;   // not captured: the latched words
  CHECK(same(read, wanted) && (wanted.ucsc.w[0] ? io.tinted(wanted.ucsc.w) : !io.ucscActive[0][0] && !io.ucscActive[1][0]));
  CHECK(!io.ctlFlush);
  for (unsigned d = 0; d < 2; ++d) {
    CHECK(io.pccActive[d][0] == unsigned(wanted.dspp[d].enabled));
    for (unsigned o = 0; o < 3; ++o)
      for (unsigned i = 0; i < 3; ++i)
        CHECK(io.pccActive[d][kPccCoef[o][i] / 4] == wanted.dspp[d].words.w[o][i]);
  }
}

void cycle(unsigned hz, bool stop)
{
  auto io = model::modeSwitchFixture();
  io.pixelsAtFrame = true;
  CHECK(!m::switchTiming(io, hz, {.fixedHz = hz}).why);
  const auto path = readPath(io);
  // A bypassed left half and a distinct enabled right calibration.
  for (unsigned d = 0; d < 2; ++d) {
    io.pccShadow[d][0] = io.pccActive[d][0] = d;
    for (unsigned c = 0; c < 3; ++c) {
      auto word = kPccCoef[c][c] / 4;
      io.pccShadow[d][word] = io.pccActive[d][word] = d ? 0x7000 : 0x1234;
    }
  }
  PanelColour base;
  CHECK(captureColour(io, path, base));
  PanelColour last = base;
  NightShift night;
  State profile;
  bool approx = false;
  auto wanted = [&] { return panelPrograms(base, night, profile.pcc(false, &approx)); };
  auto apply = [&](bool replay) {
    const auto next = wanted();
    const auto flushes = io.storesTo(ctlReg(0, kCtlFlush));
    CHECK(applyPanelColour(io, readPath(io), next, last, replay, m::frameBudgetUs(60)).result.ok);
    CHECK(io.storesTo(ctlReg(0, kCtlFlush)) == flushes + 1);
    compare(io, next);
  };
  CHECK(night.setMatrix(ref) == NightShift::Input::accepted);
  CHECK(night.setMatrix(warm) == NightShift::Input::accepted);
  night.setCorrection(kOne / 2);
  CHECK(profile.setMatrix(15, diagonal(kOne, kOne / 2, kOne)));
  uint32_t lut[kGammaWords + 2]{};
  for (unsigned c = 0; c < 3; ++c)
    for (unsigned i = 0; i < kGammaEntries; ++i)
      lut[c * kGammaChannelWords + i + 1] = (c == 2 ? 1 : 2) * i;
  const auto fit = fitGamma(lut, kGammaWords + 2);
  CHECK(fit.ok && replaceGamma(profile, fit, lut, kGammaWords + 2));
  apply(false);
  for (unsigned d = 0; d < 2; ++d) {
    const unsigned full = d ? 0x7000 : 0x8000;
    CHECK(io.pccActive[d][4] == full / 2 && io.pccActive[d][8] == full / 4 && io.pccActive[d][12] == full / 4);
  }

  const panel::Options opts{.engines = stop, .videoOnly = true, .rateHz = hz};
  const auto off = panel::panelOff(io, path, opts);
  CHECK(off.ok && off.enginesStopped == stop && !io.lit());
  const auto stores = io.stores.size();
  CHECK(night.setMatrix(blank) == NightShift::Input::blank);
  CHECK(!replaceGamma(profile, {}, lut, kGammaWords - 1));
  CHECK(same(wanted(), last));
  CHECK(m::switchTiming(io, 120, {.panelUnavailable = true, .fixedHz = 120}).why);
  CHECK(io.stores.size() == stores);
  // Wake can lose register state even without a new colour callback.
  for (unsigned d = 0; d < 2; ++d)
    for (unsigned i = 0; i < 13; ++i) io.pccActive[d][i] = io.pccShadow[d][i] = 0;
  io.loseUcsc();
  const auto on = panel::panelOn(io, path, opts, off.enginesStopped, off.fetch);
  if (!on.ok) std::fprintf(stderr, "%u Hz wake: %s\n", hz, on.why);
  CHECK(on.ok && on.scanoutRestored && io.lit());
  CHECK(!io.glitches && !io.desync && !io.commandsInFrame && !io.modeUnderruns());
  const auto live = readPath(io);
  const m::LinkLive links[] = {m::readTiming(io, live.link[0], 0), m::readTiming(io, live.link[1], 1)};
  CHECK(m::classify(links).hz == hz && m::matchesScanout(io, live, hz));
  auto split = live;
  split.link[1].dsiTotal ^= 1u << 16;
  CHECK(!m::matchesScanout(io, split, hz));
  apply(true);
  // A replacement curve that cannot be represented must drop the stale blue fit.
  for (unsigned i = 0; i < kGammaEntries; ++i) lut[2 * kGammaChannelWords + i + 1] = (i * i * 2) / 255;
  const auto curve = fitGamma(lut, kGammaWords);
  CHECK(!curve.ok && replaceGamma(profile, curve, lut, kGammaWords));
  apply(false);
  CHECK(io.pccActive[0][12] == 0x4000 && io.pccActive[1][12] == 0x3800);
  night.setCorrection(kOne);
  apply(false);
  CHECK(io.pccActive[0][12] == 0x8000 && io.pccActive[0][8] == 0x4000);
  CHECK(night.setMatrix(ref) == NightShift::Input::accepted);
  CHECK(profile.setMatrix(15, identity()));
  apply(false);
  CHECK(same(last, base));
  CHECK(!applyPanelColour(io, live, base, last, false, 60000).attempted);
}

void mixers()
{
  for (unsigned mask : {1u, 3u, 12u, 15u}) {
    auto io = model::modeSwitchFixture();
    io.regs[ctlReg(0, kCtlLayerActive)] = mask;
    const auto path = readPath(io);
    PanelColour base;
    CHECK(captureColour(io, path, base) && base.mask == mask);
    const auto next = panelPrograms(base, {}, diagonal(kOne, kOne, kOne / 2));
    auto last = base;
    CHECK(applyPanelColour(io, path, next, last, false, 60000).result.ok);
    CHECK(m::replayModePcc(io, path, last, 60000) == m::ColorReplay::verified);
    for (unsigned d = 0; d < kDsppCount; ++d) {
      const bool used = mask & (1u << d);
      CHECK(io.pccActive[d][12] == (used ? 0x4000u : 0u));
      CHECK(io.storesTo(pccReg(d, 0)) == (used ? 2u : 0u));
    }
    auto changed = path;
    changed.dspps = changed.lms = mask ^ 1;
    const auto stores = io.stores.size();
    CHECK(!applyPanelColour(io, changed, next, last, true, 60000).attempted);
    CHECK(m::replayModePcc(io, changed, last, 60000) == m::ColorReplay::unverified);
    CHECK(io.stores.size() == stores);
    if (mask & 8) {
      auto high = next;
      high.dspp[3].words.w[2][2] = 0x4100;
      io.dropStore = pccReg(3, kPccCoef[2][2]);
      io.dropValue = 0x4100;
      io.dropCount = 1;
      const auto r = applyPanelColour(io, path, high, last, false, 60000);
      CHECK(r.attempted && !r.result.ok && r.restored && same(next, last));
      CHECK(io.pccActive[3][12] == 0x4000);
    }
    changed = path;
    changed.lms |= 16;
    CHECK(!captureColour(io, changed, last) && same(last, next));
  }
}

void recovery()
{
  auto io = model::modeSwitchFixture();
  const auto path = readPath(io);
  PanelColour last;
  CHECK(captureColour(io, path, last));
  const auto saved = last;
  NightShift night;
  night.setCorrection(kOne / 2);
  const auto next = panelPrograms(saved, night, identity());
  io.dropStore = pccReg(1, kPccCoef[2][2]);
  io.dropValue = 0x4000;
  io.dropCount = 1;
  const auto r = applyPanelColour(io, path, next, last, true, 60000);
  CHECK(r.attempted && !r.result.ok && r.restored && same(last, saved));
  compare(io, saved);
  io.flushStuck = true;
  const auto n = io.storesTo(ctlReg(0, kCtlFlush));
  const auto stuck = applyPanelColour(io, path, next, last, true, 60000);
  CHECK(stuck.attempted && !stuck.result.ok && !stuck.restored && same(last, saved));
  CHECK(io.storesTo(ctlReg(0, kCtlFlush)) == n + 1);
  const auto count = io.stores.size();
  CHECK(!applyPanelColour(io, path, next, last, true, 60000).attempted && io.stores.size() == count);
  io.flushStuck = false;
  io.sleepMs(20);
  CHECK(applyPanelColour(io, path, next, last, true, 60000).result.ok);
  compare(io, next);
}
}  // namespace

int main()
{
  for (auto t : m::kPanelModes)
    for (bool stop : {false, true}) cycle(t.hz, stop);
  mixers();
  recovery();
  std::printf("panelcolour wake: 14 cycles, %u checks passed\n", checks);
}
