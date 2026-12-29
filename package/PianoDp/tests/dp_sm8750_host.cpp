// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpAuxEngine.h"
#include "PianoUsbcContract.h"
#include "DpSm8750.h"
#include "gpl-2.0-only/DpTransport.h"
#include "gpl-2.0-only/ComboPhy.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>

using namespace pianodp;

namespace {

unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); std::abort(); } } while (0)

// Fixture addresses and behavior are independent of the provider's constants.
constexpr uint64_t kGcc = 0x100000, kQmp = 0x88e8000, kDisp = 0xaf00000;
constexpr uint64_t kAux = 0xaf54200, kLink = 0xaf55000, kRef = 0xf207008;
constexpr uint64_t kQmpPower = kGcc + 0x50018, kQmpAux = kGcc + 0x39064, kQmpComAux = kGcc + 0x39068;
constexpr uint64_t kAuxCbcr = kDisp + 0x8064, kLinkCbcr = kDisp + 0x804c, kIntfCbcr = kDisp + 0x8054;
constexpr uint32_t kOff = 0x80000000;

struct Board {
  std::map<uint64_t, uint32_t> regs{
    {kGcc + 0x39004, 1}, {kQmpPower, 1}, {kGcc + 0x27004, 1},
    {kDisp + 0x9000, kOff}, {kDisp + 0x80b0, 1}, {kDisp + 0x8238, 0x400},
    {kDisp + 0x81ec, 0x400}, {kDisp + 0x54000, 0x10020000},
    {kQmp + 0x3c18, 2}, {kAux + 0x30, 0}, {kAux + 0x3c, 0x31}, {kAux + 0x40, 0x55},
  };
  std::vector<std::pair<uint64_t, uint32_t>> stores;
  uint64_t ignoredWrite = 0, blockedRcg = 0, now = 0;
  uint64_t slowBranch = 0;
  unsigned votes = 0;
  bool railsOn = true, mmcx = false, failVote = false, failUnvote = false;
  bool noPhyPower = false;

  // The port owner's PHY half: the real ComboPhy.h (PianoUsbHost) on these registers.
  struct Hal {
    Board &b;
    uint32_t rd(uint64_t reg) { return b.read(reg); }
    void wr(uint64_t reg, uint32_t value) { b.write(reg, value); }
    void delayUs(unsigned us) { b.now += us; }
    void sleepMs(unsigned ms) { b.now += 1000 * ms; }
    bool rails() { return b.railsOn; }
  } hal{*this};
  pianousbhost::ComboPhy<Hal> phy{hal};
  Board() = default;
  Board(const Board &) = delete;

  static Board &self(void *p) { return *static_cast<Board *>(p); }
  DpBoardIo io()
  {
    return {{this,
             [](void *p, uint64_t reg) { return self(p).read(reg); },
             [](void *p, uint64_t reg, uint32_t val) { self(p).write(reg, val); },
             [](void *p, unsigned us) { self(p).now += us; }},
            [](void *p, bool on) {
              auto &b = self(p);
              if (on ? b.failVote : b.failUnvote) return false;
              b.votes++;
              b.mmcx = on;
              return true;
            },
            [](void *p, bool on, uint8_t lanes, bool reversed) {
              auto &b = self(p);
              if (on) return b.phy.on(pianousbhost::kPhyDisplay, lanes == 4, reversed);
              b.phy.off(pianousbhost::kPhyDisplay);
              return true;
            }};
  }

  void guard(uint64_t reg)
  {
    const auto on = [&](uint64_t branch) { return (regs[branch] & (kOff | 1u)) == 1u; };
    const auto bus = [&](uint64_t branch) { return on(branch) || (regs[branch] & 3u) == 3u; };
    const auto mdss = [&] { return bus(kGcc + 0x27004) && (regs[kDisp + 0x9000] & (kOff | 1u)) == kOff && on(kDisp + 0x80b0); };
    const auto link = [&] { return mdss() && on(kAuxCbcr) && on(kLinkCbcr) && on(kIntfCbcr); };
    if (reg >= kDisp && reg < kDisp + 0x20000) CHECK(bus(kGcc + 0x27004));
    if (reg >= kQmp && reg < kQmp + 0x4000)
      CHECK(!(regs[kQmpPower] & 1) && on(kQmpAux) && on(kQmpComAux) && regs[kRef] && !noPhyPower);
    if (reg >= 0xaf54000 && reg < 0xaf55000) CHECK(mmcx && mdss() && on(kAuxCbcr));
    if ((reg >= kLink && reg < kLink + 0x770) || reg == kDpAhb + kAhbIntrStatus2) CHECK(mmcx && link());
    if (reg >= kDpP0 && reg < kDpP0 + 0x100) CHECK(mmcx && link() && on(kDisp + kCcDpPixel0));
  }

  uint32_t read(uint64_t reg)
  {
    guard(reg);
    switch (reg) {
      case kQmpPower: return regs[reg] | ((regs[reg] & 1) || noPhyPower ? 0u : kOff);
      case kQmpPower + 4: return (regs[kQmpPower] & 1) ? 1u << 15 : noPhyPower ? 0u : 1u << 16;
      case kAuxCbcr:
      case kLinkCbcr:
      case kIntfCbcr:
        if (reg == slowBranch && !regs[reg]) return 0;
        return regs[reg] ? 1 : kOff;
      case kDisp + 0x8050:
      case kDisp + 0x8058:
      case kDisp + 0x805c:
      case kDisp + 0x8060:
      case kQmpAux:
      case kQmpComAux:
      case kGcc + 0x3906c: return regs[reg] ? 1 : kOff;
      default: return regs[reg];
    }
  }

  void write(uint64_t reg, uint32_t value)
  {
    guard(reg);
    stores.emplace_back(reg, value);
    CHECK(reg != kDisp + 0x80b0 && reg != kDisp + 0x9000);
    if (reg == ignoredWrite) return;
    if (reg == kDisp + 0x8234 || reg == kDisp + 0x81e8 || reg == kDisp + kCcDpPixel0Rcg) {
      CHECK(value & 1);
      regs[reg] = reg == blockedRcg ? value : value & ~1u;
    } else {
      if (reg == kQmpPower) value &= ~kOff;
      if (reg == kQmpAux || reg == kQmpComAux || reg == kAuxCbcr ||
          reg == kLinkCbcr || reg == kIntfCbcr || reg == kDisp + kCcDpPixel0) value &= 1;
      regs[reg] = value;
    }
  }
};

PortEvent route(uint8_t pin, bool flip)
{
  return {.valid = true, .orientation = uint8_t(flip), .mux = uint8_t(pin == 3 || pin == 5 ? 2 : 3),
          .pin = pin, .dp = true, .hpd = true};
}

void testRoutes()
{
  using namespace pianousbhost;
  for (uint8_t pin : {3, 4, 5, 6}) {
    for (bool flip : {false, true}) {
      for (bool usb3 : {false, true}) {   // USB 3 runs beside the two-lane display already
        Board hw;
        const bool share = pin == 4 || pin == 6;
        if (usb3 && !share) continue;
        if (usb3) CHECK(hw.phy.on(kPhyUsb3, false, flip));
        const auto usbStores = hw.stores.size();
        DpSm8750 board(hw.io());
        const auto ops = board.ops();
        DpComboPhy combo(ops);
        DpAuxEngine aux(2, combo), other(2, combo);
        CHECK(aux.hpd(route(pin, flip)) && !other.hpd(route(pin, flip)));
        CHECK(hw.regs[kQmp] == (share ? 3u : 2u) && hw.regs[kQmp + 0x10] == (flip ? 3u : 2u));
        CHECK(hw.regs[kQmp + 0x3c1c] == (flip ? 0x4cu : 0x5cu));
        CHECK(hw.mmcx && hw.regs[kDisp + 0x8238] == 1);
        CHECK(hw.phy.fits(!share, flip) && !hw.phy.fits(share, flip) && !hw.phy.fits(!share, !flip));
        // Beside USB 3 the display writes its own half only.
        if (usb3)
          for (size_t i = usbStores; i < hw.stores.size(); ++i)
            CHECK(hw.stores[i].first < kQmp || hw.stores[i].first >= kQmp + 0x3000);

        for (uint32_t hz : {162000000u, 270000000u, 540000000u}) {
          CHECK(ops.acquire(ops.mmio.context, DpResource::LinkClocks, hz));
          CHECK(ops.ready(ops.mmio.context, DpResource::LinkClocks));
          CHECK(hw.regs[kDisp + 0x81ec] == 0x101);
          CHECK(ops.release(ops.mmio.context, DpResource::LinkClocks));
          CHECK(!hw.regs[kLinkCbcr] && !hw.regs[kIntfCbcr] && hw.regs[kDisp + 0x81ec] == 0x400);
        }

        CHECK(aux.close() && aux.close());
        CHECK(hw.regs[kQmp + 0x3c18] == 2 && !hw.mmcx && hw.votes == 2);
        CHECK(!hw.regs[kAuxCbcr] && hw.regs[kDisp + 0x8238] == 0x400);
        CHECK(hw.phy.fits(share, !flip) == !usb3);
        if (usb3) CHECK((hw.regs[kQmp + 0x1e44] & 3) == 3 && (hw.regs[kQmp + 0x1e40] & 1));   // USB 3 runs on
        hw.phy.off(kPhyUsb3);
      }
    }
  }
}

void testFailures()
{
  using namespace pianousbhost;
  for (unsigned fault = 0; fault != 9; ++fault) {
    Board hw;
    bool four = true;
    switch (fault) {
      case 0: hw.railsOn = false; break;
      case 1: hw.noPhyPower = true; break;
      case 2: hw.ignoredWrite = kQmpAux; break;
      case 3: hw.failVote = true; break;
      case 4: hw.regs[kDisp + 0x805c] = 1; break; // DP0 already in use.
      case 5: CHECK(hw.phy.on(kPhyUsb3, false, true)); four = false; break; // USB 3 on the other side of the plug.
      case 6: CHECK(hw.phy.on(kPhyUsb3, false, false)); break; // Live USB 3 cannot be removed by DP4.
      case 7: hw.regs[kDisp + 0x80b0] = kOff; break; // Shared MDSS AHB is borrowed read-only.
      case 8: hw.regs[kDisp + 0x9000] = kOff | 1; break; // Collapse requested.
    }
    DpSm8750 board(hw.io());
    DpComboPhy combo(board.ops());
    DpAuxEngine aux(2, combo);
    CHECK(!aux.hpd(route(four ? 3 : 4, false)) && !aux.restorePending() && aux.close());
    CHECK(!hw.mmcx && !hw.regs[kAuxCbcr]);
    hw.ignoredWrite = 0;
    hw.phy.off(kPhyUsb3);
    CHECK(hw.phy.fits(true, true) && hw.phy.fits(false, false));
  }

  for (unsigned failure : {0, 1}) {
    Board hw;
    DpSm8750 board(hw.io());
    DpComboPhy combo(board.ops());
    DpAuxEngine aux(2, combo), other(2, combo);
    CHECK(aux.hpd(route(5, true)));
    if (failure == 0) hw.ignoredWrite = kAux + 0x30;
    if (failure == 1) hw.failUnvote = true;
    CHECK(!aux.close() && aux.restorePending() && !hw.phy.fits(false, true));
    CHECK(!other.hpd(route(3, false)));
    hw.ignoredWrite = 0;
    hw.failUnvote = false;
    CHECK(aux.close() && !aux.restorePending() && hw.phy.fits(false, true));
  }

  {
    Board hw;
    DpSm8750 board(hw.io());
    DpComboPhy combo(board.ops());
    DpAuxEngine aux(2, combo);
    CHECK(aux.hpd(route(3, false)));
    hw.slowBranch = kAuxCbcr;
    CHECK(!aux.close() && aux.restorePending() && hw.mmcx);
    CHECK(hw.regs[kDisp + 0x8238] == 1 && !hw.phy.fits(false, false));
    hw.slowBranch = 0;
    CHECK(aux.close() && hw.regs[kDisp + 0x8238] == 0x400 && !hw.mmcx && hw.phy.fits(false, false));
  }
  {
    Board hw;
    DpSm8750 board(hw.io());
    DpComboPhy combo(board.ops());
    DpAuxEngine aux(2, combo);
    hw.blockedRcg = kDisp + 0x8234;
    CHECK(!aux.hpd(route(3, false)) && aux.restorePending() && !hw.phy.fits(false, false));
    hw.blockedRcg = 0;
    CHECK(aux.close() && !hw.mmcx && hw.phy.fits(false, false));
  }
}

void testTransport()
{
  struct Vector { uint32_t khz, lanes, width, total, m, n, size, boundary, moderation; };
  for (auto v : {
      Vector{74250, 2, 1280, 1650, 8965, 65200, 0x3e, 0x0058000d, 0},
      Vector{148500, 2, 1920, 2200, 17985, 65400, 0x1f, 0x0026000e, 0x0041001b},
      Vector{241500, 2, 2560, 2720, 28980, 64800, 0x34, 0x00200024, 0x00450047},
      Vector{297000, 2, 3840, 4400, 36025, 65500, 0x27, 0x000f0021, 0},
      Vector{594000, 4, 3840, 4400, 72050, 65500, 0x27, 0x000b0021, 0}}) {
    const auto p = planStream({540000, v.lanes}, v.khz * 1000, v.width, v.total);
    CHECK(p.mn.m == v.m && p.mn.n == v.n && p.tu.tu == v.size &&
          p.tu.validBoundary == v.boundary && p.tu.validBoundary2 == v.moderation);
  }
  constexpr DpLink link{540000, 2};
  for (auto bad : {DpLink{}, DpLink{540000, 0}, DpLink{0, 2}, DpLink{810000, 4}})
    CHECK(!planStream(bad, 148500000, 1920, 2200).fullHz);
  for (auto hz : {0u, 1000u, 148500001u, 594000000u, UINT32_MAX})
    CHECK(!planStream(link, hz, 1920, 2200).fullHz);
  for (auto width : {0u, 1u, 2200u, UINT32_MAX})
    CHECK(!planStream(link, 148500000, width, 2200).fullHz);
  CHECK(!planStream(link, 148500000, 1920, UINT32_MAX).fullHz);
  for (auto h : {1919u, 1920u, 1921u})
    for (auto blank : {1u, 4u, 280u, 65535u - h})
      CHECK(planStream(link, 148351000, h, h + blank).mn.n);
  CHECK(planStream({162000, 1}, 25175000, 640, 800).mn.m);
}

void testPixelAndStream()
{
  constexpr uint64_t pixel = kDisp + kCcDpPixel0, rcg = kDisp + kCcDpPixel0Rcg;
  const auto fractional = pixelClock({540000, 4}, 73003500);
  const uint32_t denominator = uint16_t(~fractional.d);
  CHECK(fractional.m && denominator && fractional.cfg == 0x2201);
  const auto generatedHz = uint64_t(fractional.m) * 1350000000 / denominator;
  CHECK(generatedHz >= 73003490 && generatedHz <= 73003510);
  const DpTiming mode{148500, 1920, 280, 88, 44, 1080, 45, 4, 5, true, true};
  for (uint32_t rate : {162000u, 270000u, 540000u}) {
    for (uint64_t blocked : {uint64_t(0), rcg, pixel, kDpP0 + kP0IntfConfig, kLink + 0x10}) {
      Board hw;
      hw.regs[rcg + kRcgCfg] = 0x400;
      hw.regs[kDpP0 + kP0IntfConfig] = 2;
      DpSm8750 board(hw.io());
      const auto ops = board.ops();
      DpComboPhy combo(ops);
      DpAuxEngine aux(2, combo);
      DpMsaTu msa;
      const DpLink link{rate, rate == 540000 ? 2u : 4u};
      const auto plan = planStream(link, 148500000, 1920, 2200);
      CHECK(computeDpMsaTu(mode, link, msa));
      CHECK(aux.hpd(route(3, false)));
      CHECK(ops.acquire(ops.mmio.context, DpResource::LinkClocks, rate * 1000));
      const auto beforeUpdate = hw.stores.size();
      CHECK(!board.startStream(link, UINT32_MAX, msa, plan) && hw.stores.size() == beforeUpdate);
      CHECK(!board.startStream(link, 74250000, msa, {}) && hw.stores.size() == beforeUpdate);
      CHECK(!board.soundOn(link) && hw.stores.size() == beforeUpdate); // no stream to carry it
      hw.regs[rcg] = 1; // An inherited UPDATE is still in flight.
      CHECK(!board.startStream(link, 74250000, msa, plan) && hw.stores.size() == beforeUpdate);
      hw.regs[rcg] = 0;
      if (blocked == rcg) hw.blockedRcg = rcg;
      else hw.ignoredWrite = blocked;
      CHECK(board.startStream(link, 74250000, msa, plan) == !blocked);
      CHECK(!ops.release(ops.mmio.context, DpResource::LinkClocks));
      if (!blocked) {
        const auto clock = pixelClock(link, 74250000);
        CHECK(clock.m == 11 && uint16_t(~clock.d) == (rate == 162000 ? 120 : 200));
        CHECK(hw.regs[rcg + kRcgCfg] == 0x2201 && hw.regs[pixel] == 1);
        CHECK(hw.regs[kDpP0 + kP0IntfConfig] == 0x12 && hw.regs[kDpP0 + kP0TimingEngineEn] == 0);
        CHECK((hw.regs[kLink + kLinkConfigCtrl] & 1) && hw.regs[kLink + kLinkMisc] == 0x21);
        CHECK(hw.regs[kLink + kLinkMvid] == plan.mn.m && hw.regs[kLink + kLinkNvid] == plan.mn.n);
        CHECK(hw.regs[kLink + kLinkTotalHorVer] == (1125u << 16 | 2200) && hw.regs[kLink + kLinkStartHorVer] == (41u << 16 | 192));
        CHECK(hw.regs[kLink + kLinkSyncWidth] == (5u << 16 | 44) && hw.regs[kLink + kLinkActiveHorVer] == (1080u << 16 | 1920));
        const auto tu = plan.tu;
        CHECK(hw.regs[kLink + kLinkTu] == tu.tu && hw.regs[kLink + kLinkTuBoundary] == tu.validBoundary &&
              hw.regs[kLink + kLinkTuModeration] == tu.validBoundary2);
        // The observation readback returns the words the stream was configured with.
        DpStreamSourceObs src;
        CHECK(board.readStreamSource(src));
        CHECK(src.pixBranch == 1 && src.pixRcgCmd == 0 && src.pixRcgCfg == 0x2201);
        CHECK(src.pixRcgM == clock.m && src.pixRcgN == clock.n && src.pixRcgD == clock.d);
        CHECK(src.p0IntfConfig == 0x12 && src.p0Bist == 0 && src.p0TimingEn == 0);
        CHECK(src.hwVersion == 0x10020000 && src.mainlinkReady != UINT32_MAX && src.intrStatus2 != UINT32_MAX);
        CHECK(src.mainlinkCtrl == hw.regs[kLink + kLinkMainlinkCtrl]);
        CHECK(src.laneMap == hw.regs[kLink + kLinkLaneMap] && src.configCtrl == hw.regs[kLink + kLinkConfigCtrl]);
        CHECK(src.mvid == plan.mn.m && src.nvid == plan.mn.n);
        CHECK(src.msaTotal == hw.regs[kLink + kLinkTotalHorVer] && src.msaStart == hw.regs[kLink + kLinkStartHorVer] &&
              src.msaSync == hw.regs[kLink + kLinkSyncWidth] && src.msaActive == hw.regs[kLink + kLinkActiveHorVer] &&
              src.msaMisc == hw.regs[kLink + kLinkMisc]);
        CHECK(src.tuSize == tu.tu && src.tuBoundary == tu.validBoundary && src.tuModeration == tu.validBoundary2);
        const uint32_t selector = rate == 162000 ? 0 : rate == 270000 ? 1 : 2;
        CHECK(board.soundOn(link) && (hw.regs[kLink + 0x200] & 1) && hw.regs[kLink + 0x210] == (0x80004100 | selector << 4));
        CHECK((hw.regs[kLink + 0x44] & 0x1f) == (link.lanes == 4 ? 5u : 8u));
        CHECK(board.soundOff() && !(hw.regs[kLink + 0x200] & 1));
        hw.ignoredWrite = kLink + 0x200;
        CHECK(!board.soundOn(link));
        hw.ignoredWrite = pixel;
        CHECK(!board.stopStream() && hw.regs[pixel] == 1);
      }
      if (blocked == rcg) {
        const auto beforeRestore = hw.stores.size();
        CHECK(!board.stopStream() && hw.stores.size() == beforeRestore);
        hw.regs[rcg] = 0; // The pending UPDATE has now completed.
      }
      hw.ignoredWrite = hw.blockedRcg = 0;
      CHECK(board.stopStream() && board.stopStream());
      CHECK(!hw.regs[pixel] && hw.regs[rcg + kRcgCfg] == 0x400 && hw.regs[kDpP0 + kP0IntfConfig] == 2);
      CHECK(!hw.regs[kLink + 0x10] && !hw.regs[kLink + 0x4c] && !hw.regs[rcg + kRcgM]);
      CHECK(ops.release(ops.mmio.context, DpResource::LinkClocks) && aux.close());
    }
  }
}

void testGate()
{
  CHECK(dpLiveProfile(2, 1, 1, false));
  CHECK(!dpLiveProfile(0, 1, 1, false));
  CHECK(!dpLiveProfile(1, 1, 1, false));
  CHECK(!dpLiveProfile(2, 0, 1, false));
  CHECK(!dpLiveProfile(2, 1, 0, false));
  CHECK(!dpLiveProfile(2, 1, 1, true));
}

void testClockLossDuringRetirement()
{
  const DpLink link{540000, 4};
  const DpTiming mode{148500, 1920, 280, 88, 44, 1080, 45, 4, 5, true, true};
  DpMsaTu msa;
  CHECK(computeDpMsaTu(mode, link, msa));
  const auto plan = planStream(link, 148500000, 1920, 2200);
  for (const auto gate : {kGcc + 0x27004, kDisp + 0x9000, kDisp + 0x80b0, kAuxCbcr,
                          kLinkCbcr, kIntfCbcr, kDisp + kCcDpPixel0, kQmpPower, kQmpAux, kQmpComAux}) {
    Board hw;
    DpSm8750 board(hw.io());
    const auto ops = board.ops();
    DpComboPhy combo(ops);
    DpAuxEngine aux(2, combo);
    CHECK(aux.hpd(route(3, true)) && ops.acquire(ops.mmio.context, DpResource::LinkClocks, 540000000));
    CHECK(board.startStream(link, 74250000, msa, plan) && board.soundOn(link));
    const auto saved = hw.regs[gate];
    if (gate == kQmpPower) hw.regs[gate] |= 1;
    else hw.regs[gate] = gate == kDisp + 0x9000 ? 1 : 0;
    if (gate == kQmpPower || gate == kQmpAux || gate == kQmpComAux) {
      CHECK(board.stopStream() && !aux.close() && aux.restorePending() && !hw.phy.fits(false, true));
    } else {
      CHECK(!board.stopStream() && aux.active());
    }
    // Without the link's clock nothing is written and the sound is not reported off.
    const auto writes = hw.stores.size();
    const bool off = board.soundOff();
    CHECK(gate == kLinkCbcr ? !off && hw.stores.size() == writes : off == !(hw.regs[kLink + 0x200] & 1));
    hw.regs[gate] = saved;
    CHECK(board.soundOff() && board.stopStream());
    CHECK(ops.release(ops.mmio.context, DpResource::LinkClocks) && aux.close() && hw.phy.fits(false, true));
  }
}

} // namespace

int main()
{
  testGate();
  testRoutes();
  testFailures();
  testTransport();
  testPixelAndStream();
  testClockLossDuringRetirement();
  std::printf("PianoDp SM8750 board provider host tests: %u checks, 0 failures\n", checks);
}
