// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoVideo's video clock (ANALYSIS-clock-load.md): the load of the live sessions picks the core's operating point.
//   - the ladder (VideoSurvey.h loadStreamHz / oppForLoad): one stream's vote by the Linux vpu3x terms, the sums ceil'd into the
//     OPP table, above the top clipped to it; an unknown rate is 30;
//   - the tables: PLL0's L/alpha per OPP against pllHz (VideoHw.h kPllOppL/kPllOppAlpha), the rail corners per OPP, the video-mem
//     bandwidth table (bw_tbl_dec);
//   - the sequences on a scripted VIDEO_CC and DRV-2 model (VideoPower.h Power::setOpp, VideoRpmh.h railsOpp): a raise votes the
//     corners before PLL0 is touched and a lower touches PLL0 before the corners; a latch without ACK_LATCH puts the old L/alpha
//     back and keeps the OPP; a corner vote that fails means no PLL write; one stream at 1080p or 4K leaves the transcript empty.
//   The power-on's acceptance of a PLL0 found at a table rate (and its refusal of another) is bringup_host.cpp's (its SoC model).
//   The model the sequences run on (ClockModel.h) is shared with the thermal cap's tests (clock_thermal_host.cpp).
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. -I../../include clock_load_host.cpp -o /tmp/clock_load_host && /tmp/clock_load_host
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "VideoPower.h"
#include "ClockModel.h"

static void ladderTests()
{
  constexpr LoadCodec Avc = LoadCodec::Avc, Hevc = LoadCodec::Hevc, Vp9 = LoadCodec::Vp9, Av1 = LoadCodec::Av1;
  const LoadStream avc4k60 = stream(Avc, 3840, 2160, 60), hevc4k30 = stream(Hevc, 3840, 2160, 30), p1080p60 = stream(Avc, 1920, 1080, 60);
  // One stream's vote: the Linux terms, in the same integers (4K AVC 4K60 113.49 MHz, 4K30 56.74, 1080p60 31.64).
  CHECK(avc4k60.mbColumns == 240 && avc4k60.mbRows == 135 && loadStreamHz(avc4k60) == 113485617ull);
  CHECK(loadStreamHz(hevc4k30) == 56742808ull && loadStreamHz(p1080p60) == 31639469ull);
  CHECK(loadStreamHz(stream(Hevc, 3840, 2176, 30)) == 57163125ull);   // the CTB-aligned picture Linux's own mbpf would count
  // The kind is no term of the formula: every codec at the same picture and rate votes the same.
  CHECK(loadStreamHz(stream(Vp9, 3840, 2160, 60)) == loadStreamHz(avc4k60) && loadStreamHz(stream(Av1, 3840, 2160, 60)) == loadStreamHz(avc4k60));
  // An unknown rate is 30, as Linux's DEFAULT_FPS.
  CHECK(stream(Avc, 1920, 1080, 0).fps == 0 && loadStreamHz(stream(Avc, 1920, 1080, 0)) == loadStreamHz(stream(Avc, 1920, 1080, 30)));
  // VSP, iris_vpu_common.c:497-505: 60 * 1,000,000 * 8 = 480,000,000; / 2 = 240,000,000;
  // * 21 / 20 = 252,000,000. This exceeds the 113,485,617 VPP vote and ceils into the 338 MHz OPP.
  const LoadStream flood = stream(Avc, 3840, 2160, 60, 1000000);
  CHECK(loadStreamHz(flood) == 252000000ull && loadStreamHz(flood) > 240000000ull && oppForLoad(loadStreamHz(flood)) == 1 &&
        kOppMHz[oppForLoad(loadStreamHz(flood))] == 338);
  // AU size 0 has no VSP term: the result is exactly today's 113,485,617 Hz.
  CHECK(loadStreamHz(stream(Avc, 3840, 2160, 60, 0)) == 113485617ull);
  // 1080p30 STAGE_2 VPP: 120 * 68 * 30 * 200 / 4 = 12,240,000; + max(612,000, 1,987,020) =
  // 14,227,020; + 839,394 + 753,320 = 15,819,734. A 10,000-byte AU's VSP is
  // 30 * 10,000 * 8 / 2 * 21 / 20 = 1,260,000, so both the vote and OPP 0 stay unchanged.
  CHECK(loadStreamHz(stream(Avc, 1920, 1080, 30, 10000)) == 15819734ull && oppForLoad(loadStreamHz(stream(Avc, 1920, 1080, 30, 10000))) == 0);
  // 640x360 is STAGE_1. VPP adds no 5%: 40 * 23 * 30 * 200 / 4 = 1,380,000;
  // + max(69,000, 1,987,020) = 3,367,020; + 198,654 = 3,565,674. VSP for a 100,000-byte AU is
  // 30 * 100,000 * 8 / 2 * 21 / 20 = 12,600,000, then STAGE_1 * 3 = 37,800,000.
  const LoadStream stage1 = stream(Avc, 640, 360, 30, 100000);
  CHECK(!stage1.stage2 && loadStreamHz(stage1) == 37800000ull);
  // The ladder: the summed load ceil'd into the OPP table (devfreq's ceil: the first entry at or above the load). The pins the
  // analysis and the step brief list, as the formula gives them: 1x AVC 4K60 -> 240; 2x HEVC10 4K30 -> 240; 8x AVC 4K30 -> 533;
  // 4x AVC 4K60 -> 533; above 630 -> 630. Two of the brief's rows are not what its own formula gives, and the formula wins:
  // 4x HEVC10 4K30 is 228.7 MHz, inside 240 (REA-clock-scaling.md's "228.7 | 338" was not a ceil), and 16x 1080p60 is 506.2 MHz,
  // inside the 533 entry (630 needs 19).
  CHECK(oppForLoad(sum(avc4k60, 1)) == 0 && kOppMHz[oppForLoad(sum(avc4k60, 1))] == 240);
  CHECK(oppForLoad(sum(hevc4k30, 2)) == 0);
  // Four streams sum to 228.7 MHz, still inside 240 (devfreq's ceil is the first entry at or above the load); the fifth needs 338.
  CHECK(oppForLoad(sum(hevc4k30, 3)) == 0 && sum(hevc4k30, 4) == 226971232ull && oppForLoad(sum(hevc4k30, 4)) == 0 &&
        oppForLoad(sum(hevc4k30, 5)) == 1 && kOppMHz[oppForLoad(sum(hevc4k30, 5))] == 338);
  CHECK(oppForLoad(sum(hevc4k30, 6)) == 2 && oppForLoad(sum(hevc4k30, 7)) == 2 && kOppMHz[oppForLoad(sum(hevc4k30, 7))] == 420);
  const auto largeAu4k30 = stream(Hevc, 3840, 2160, 30, 800000);
  CHECK(oppForLoad(sum(largeAu4k30, 6)) == 6 && kOppMHz[6] == 630);
  CHECK(oppForLoad(sum(stream(Avc, 3840, 2160, 30), 7)) == 2 && oppForLoad(sum(stream(Avc, 3840, 2160, 30), 8)) == 4);
  CHECK(oppForLoad(sum(avc4k60, 2)) == 0 && oppForLoad(sum(avc4k60, 3)) == 2 && oppForLoad(sum(avc4k60, 4)) == 4 &&
        kOppMHz[oppForLoad(sum(avc4k60, 4))] == 533);
  // 1080p60: 31.64 MHz each, 15 streams 474.6 MHz and 16 streams 506.2 MHz are both below the 533 entry; 19 pass 570; more is clipped.
  CHECK(oppForLoad(sum(p1080p60, 15)) == 4 && sum(p1080p60, 16) == 506231504ull && oppForLoad(sum(p1080p60, 16)) == 4);
  CHECK(oppForLoad(sum(p1080p60, 18)) == 5 && oppForLoad(sum(p1080p60, 19)) == 6 && oppForLoad(sum(p1080p60, 24)) == 6);
  CHECK(oppForLoad(sum(avc4k60, 9)) == 6 && kOppMHz[6] == 630);
  // The table's edges: exactly an entry is that entry, one Hz more the next; the top holds everything above it.
  CHECK(oppForLoad(0) == 0 && oppForLoad(240000000ull) == 0 && oppForLoad(240000001ull) == 1 && oppForLoad(338000000ull) == 1);
  CHECK(oppForLoad(630000000ull) == 6 && oppForLoad(~0ull) == 6);
  // Use actual macroblocks/s for the DDR vote and extrapolate beyond the final Iris table entry.
  CHECK(videoMemKbps(hevc4k30) == 826000 && videoMemKbps(stream(Avc, 3840, 2160, 60)) == 1608000 && videoMemKbps(p1080p60) == 826000);
  CHECK(videoMemKbps(stream(Avc, 4096, 2160, 60)) == 1608000 && videoMemKbps(stream(Avc, 7680, 4320, 60)) == 6030000);
  CHECK(videoMemKbps(stream(Avc, 1280, 720, 30)) == 294000);
  const auto uhd240 = stream(Hevc, 3840, 2160, 240), uhd8k60 = stream(Hevc, 7680, 4320, 60);
  CHECK(loadStreamHz(uhd240) == loadStreamHz(uhd8k60) && kOppMHz[oppForLoad(loadStreamHz(uhd240))] == 533);
  CHECK(videoMemKbps(uhd240) == 6030000 && videoMemKbps(uhd8k60) == 6030000);
  CHECK(kOppMHz[oppForLoad(loadStreamHz(stream(Hevc, 3840, 2160, 240, 700000)))] == 630);
}

// A 60-AU maximum tracks a sustained bitstream load without relocking for per-AU jitter.
static void auWindowTests()
{
  const LoadStream s = stream(LoadCodec::Avc, 3840, 2160, 60);
  // VSP at 950,000 bytes is 239,400,000 Hz (OPP 0); at 960,000 it is 241,920,000 (OPP 1).
  AuSizeWindow w;
  unsigned changes = w.observe(s, 950000) ? 1 : 0;
  for (unsigned i = 0; i < 60; ++i) changes += w.observe(s, i & 1 ? 950000 : 960000) ? 1 : 0;
  CHECK(changes == 1 && w.auBytes() == 960000);   // one rise, not one relock per alternating AU
  for (unsigned i = 0; i < 60; ++i) changes += w.observe(s, 950000) ? 1 : 0;
  CHECK(changes == 2 && w.auBytes() == 950000);   // one decay after the last large AU leaves the window

  AuSizeWindow rising;
  CHECK(!rising.observe(s, 10000));
  changes = 0;
  for (unsigned i = 0; i < 60; ++i) changes += rising.observe(s, 1000000) ? 1 : 0;
  CHECK(changes == 1 && rising.auBytes() == 1000000);   // a sustained rise votes 252 MHz on its first AU
  LoadStream vote = s;
  vote.auBytes = rising.auBytes();
  CHECK(loadStreamHz(vote) == 252000000ull && oppForLoad(loadStreamHz(vote)) == 1);
  rising.clear();   // closing the owner removes its whole contribution from coreLoad's sum
  vote.auBytes = rising.auBytes();
  CHECK(rising.auBytes() == 0 && loadStreamHz(vote) == 113485617ull && oppForLoad(loadStreamHz(vote)) == 0);
}

// -------------------------------------------------------------------------------------------------------------- the tables
static void tableTests()
{
  // PLL0's L/alpha per OPP give OPP x 3 within 1 MHz, are the table's own entries, and through the /3 divider land on the OPP.
  for (unsigned i = 0; i < kOppCount; ++i) {
    const uint64_t hz = pllHz(kPllOppL[i], kPllOppAlpha[i]);
    const int64_t off = int64_t(hz) - int64_t(kPllOppMHz[i]) * 1000000;
    CHECK(off < 1000000 && off > -1000000);
    CHECK(pllOppIndex(kPllOppL[i], kPllOppAlpha[i]) == int(i));
    CHECK(oppIndex(hz / 3) == int(i) && (kPllOppMHz[i] + 1) / 3 == kOppMHz[i]);
  }
  CHECK(pllOppIndex(kPllOppL[0] | kPllCalL, kPllOppAlpha[0]) == 0);              // the calibration value above L is ignored
  CHECK(pllOppIndex(46, 0xe000) == -1 && pllOppIndex(48, 0) == -1 && pllOppIndex(52, 0xd001) == -1);   // 900 MHz, 921.6, a near miss
  CHECK(pllHz(46, 0xe000) == 900000000u && kPllOppMHz[0] == 720 && kPllOppL[0] == kPllConfigL);
  // The corners climb with the OPP and never fall: MXC svs, svs, svs_l1 x3, nom x2; MMCX's every need is at or above the floor once
  // voted (the helper's rule), and the 630 row's turbo is the only one above it.
  for (unsigned i = 1; i < kOppCount; ++i) CHECK(kOppMxcNeed[i] >= kOppMxcNeed[i - 1] && kOppMmcxNeed[i] >= kOppMmcxNeed[i - 1]);
  CHECK(kOppMxcNeed[0] == kMxcNeed && kOppMxcNeed[2] == kVlvlSvsL1 && kOppMxcNeed[5] == kVlvlNom && kOppMmcxNeed[6] == kVlvlTurbo);
  CHECK(kOppMmcxNeed[5] == kMmcxDisplayFloor && kOppMmcxNeed[6] > kMmcxDisplayFloor && kVlvlSvsL1 == 0xc0 && kVlvlNom == 0x100 && kVlvlTurbo == 0x180);
}

// ------------------------------------------------------------------------------------------------------------ the sequences
static void sequenceTests()
{
  const LoadStream p1080p60 = stream(LoadCodec::Avc, 1920, 1080, 60), avc4k60 = stream(LoadCodec::Avc, 3840, 2160, 60),
                  hevc4k30 = stream(LoadCodec::Hevc, 3840, 2160, 30);
  const uint64_t seven = sum(hevc4k30, 7), five = sum(hevc4k30, 5);   // 397.2 MHz -> OPP 2; 285.7 MHz -> OPP 1
  {
    // One stream, 1080p or 4K60: OPP 0 is where the core already is. Nothing is written and nothing is voted: the transcript of
    // a single-session core is the power-on's own.
    Fixture x;
    const unsigned writes = x.m.writes, requests = x.votes.requests;
    for (const LoadStream &s : {p1080p60, avc4k60, stream(LoadCodec::Hevc, 3840, 2176, 60)}) {
      CHECK(oppForLoad(loadStreamHz(s)) == 0 && x.power.setOpp(oppForLoad(loadStreamHz(s)), 1, loadStreamHz(s)) == kOk);
      CHECK(x.m.events.empty() && x.m.writes == writes && x.votes.requests == requests && x.pst.opp == 0 && x.pst.oppRaises == 0 &&
            !x.m.logged("video clock") && x.pst.loadKhz == loadStreamHz(s) / 1000);
    }
    CHECK(x.pst.loadKhz == 114326);
  }
  {
    // A raise to OPP 2 (420 MHz: seven HEVC 4K30 streams' ceil): MXC to svs_l1 first, then PLL0 to 1260 MHz by the latch. MMCX's
    // row (svs) is below the display floor it already holds: nothing is sent for it.
    Fixture x;
    CHECK(x.power.setOpp(2, 7, seven) == kOk);
    CHECK(x.vote() == 0 && x.pll() > x.vote() && x.count("vote mxc 5") == 1 && x.count("vote mmcx") == 0 && x.m.mxc == kMxcSvsL1);
    CHECK(x.l() == (kPllCalL | kPllOppL[2]) && x.alpha() == kPllOppAlpha[2] && !(x.m.R(kVideoCc + kCcPll0) & kPllLatchInput));
    CHECK(x.pst.opp == 2 && x.pst.oppRails == 2 && x.pst.oppRaises == 1 && x.pst.oppLowers == 0 && x.pst.latchFailed == 0 &&
          x.pst.cornerFailed == 0 && x.pst.loadKhz == seven / 1000);
    CHECK(x.m.logged("video clock: opp 0 -> 2 (420 MHz) load-khz 397199 sessions 7 mxc hlvl 5 mmcx hlvl 8 latch ok"));
    // The latch itself: L, alpha, LATCH_INPUT, the acknowledge read a reference cycle later, LATCH_INPUT cleared, LOCK_DET, 100 us.
    CHECK(x.firstEvent("rsc trigger") == 0 && x.firstEvent("write videocc+16") == 2 && x.firstEvent("write videocc+20") == 3 &&
          x.firstEvent("write videocc+0") == 4 && x.firstEvent("latch") == 6 && x.count("write videocc+0") == 2 &&
          x.count("write videocc") == 4 && x.count("latch") == 1);
    CHECK(x.m.firstLatchReadUs == uint32_t(x.m.latchAtUs + 1) && x.m.now >= x.m.lockAtUs + 100);
    // On to the top (630 MHz): both rails move first (MXC nom, MMCX turbo above the floor), then PLL0 to 1890 MHz.
    x.m.events.clear();
    CHECK(x.power.setOpp(6, 1, 900000000ull) == kOk && x.count("vote mxc 6") == 1 && x.count("vote mmcx 10") == 1 && x.pll() > x.vote());
    CHECK(x.m.mxc == kMxcNom && x.m.mmcx == kMmcxTurboH && x.l() == (kPllCalL | 98) && x.alpha() == 0x7000 && x.pst.opp == 6 && x.pst.oppRaises == 2);
    // The lower, back to 240 MHz with no session left: PLL0 first, then the rails (MXC svs, MMCX to the floor).
    x.m.events.clear();
    CHECK(x.power.setOpp(0, 0, 0) == kOk && x.pll() >= 0 && x.vote() > x.pll() && x.count("vote mxc 4") == 1 && x.count("vote mmcx 8") == 1);
    CHECK(x.m.mxc == kMxcSvs && x.m.mmcx == kMmcxFloorH && x.l() == (kPllCalL | kPllConfigL) && x.alpha() == kPllConfigAlpha);
    CHECK(x.pst.opp == 0 && x.pst.oppRails == 0 && x.pst.oppLowers == 1 && x.pst.oppRaises == 2 && x.pst.latchFailed == 0);
    x.m.events.clear();
    CHECK(x.power.setOpp(0, 0, 0) == kOk && x.m.events.empty());
  }
  {
    // ACK_LATCH withheld: the old L/alpha go back through the same latch and the OPP stays; one attempt, one count (the rails'
    // bookkeeping holds OPP 1's corners, which are OPP 0's: nothing was sent for them).
    Fixture x;
    x.m.ackLatch = false;
    CHECK(x.power.setOpp(1, 5, five) == kErrPll);
    CHECK(x.l() == (kPllCalL | kPllConfigL) && x.alpha() == kPllConfigAlpha && x.pst.opp == 0 && x.pst.oppRails == 1 &&
          x.pst.latchFailed == 1 && x.pst.oppRaises == 0 && x.pst.oppLowers == 0);
    CHECK(x.count("latch") == 2 && x.count("write videocc+16") == 2 && x.count("write videocc+20") == 2 && x.count("write videocc+0") == 4);
    CHECK(x.vote() == -1 && x.m.logged("latch failed: the old L/alpha restored, OPP 0 kept") && x.m.logged("no ACK_LATCH after 100 us"));
    // With corners to raise they are voted first and stay there when the latch fails (above the OPP kept: harmless); the next
    // attempt sends nothing for them and the raise completes.
    Fixture y;
    y.m.ackLatch = false;
    CHECK(y.power.setOpp(2, 7, seven) == kErrPll && y.count("vote mxc 5") == 1 && y.pst.opp == 0 && y.pst.oppRails == 2 && y.pst.latchFailed == 1);
    y.m.ackLatch = true;
    CHECK(y.power.setOpp(2, 7, seven) == kOk && y.count("vote mxc") == 1 && y.pst.opp == 2 && y.pst.oppRails == 2 && y.pst.oppRaises == 1 &&
          y.pst.latchFailed == 1 && y.m.logged("video clock: opp 0 -> 2 (420 MHz) load-khz 397199 sessions 7 mxc hlvl 5 mmcx hlvl 8 latch ok"));
  }
  {
    // An acknowledged latch whose LOCK_DET does not come back: the same recovery, the same count.
    Fixture x;
    x.m.noLock = true;
    CHECK(x.power.setOpp(2, 7, seven) == kErrPll && x.l() == (kPllCalL | kPllConfigL) && x.pst.opp == 0 && x.pst.latchFailed == 1 &&
          x.m.logged("LOCK_DET did not come back after the latch"));
  }
  {
    // A corner vote that does not complete: no PLL write at all, the OPP kept, counted; the next TCS carries the retry.
    Fixture x;
    x.m.rpmhNoComplete = true;
    CHECK(x.power.setOpp(2, 7, seven) == kErrRpmh);
    CHECK(x.pll() == -1 && x.count("write videocc") == 0 && x.pst.opp == 0 && x.pst.oppRails == 0 && x.pst.cornerFailed == 1 &&
          x.pst.oppRaises == 0 && x.m.mxc == kMxcSvs && x.m.logged("corner-failed: no clock raise"));
    CHECK(x.votes.stuck[0] + x.votes.stuck[1] + x.votes.stuck[2] == 1);
    x.m.rpmhNoComplete = false;
    CHECK(x.power.setOpp(2, 7, seven) == kOk && x.pst.opp == 2 && x.m.mxc == kMxcSvsL1 && x.count("vote mxc 5") == 1 && x.pst.oppRaises == 1);
  }
  {
    // A lower whose corner vote fails: the clock is already lower (counted), the rails stay above the OPP, counted; the next
    // evaluation only finishes the rails.
    Fixture x;
    CHECK(x.power.setOpp(2, 7, seven) == kOk);
    x.m.rpmhNoComplete = true;
    x.m.events.clear();
    CHECK(x.power.setOpp(0, 0, 0) == kErrRpmh && x.pll() >= 0 && x.vote() > x.pll() && x.m.mxc == kMxcSvsL1);
    CHECK(x.l() == (kPllCalL | kPllConfigL) && x.pst.opp == 0 && x.pst.oppRails == 2 && x.pst.oppLowers == 1 && x.pst.cornerFailed == 1);
    CHECK(x.m.logged("latch ok corner-failed: the rails stay above this OPP"));
    x.m.rpmhNoComplete = false;
    x.m.events.clear();
    // MMCX never left the display floor (OPP 2's row is below it): only MXC is voted.
    CHECK(x.power.setOpp(0, 0, 0) == kOk && x.count("write videocc") == 0 && x.count("vote mxc 4") == 1 && x.count("vote mmcx") == 0);
    CHECK(x.m.mxc == kMxcSvs && x.m.mmcx == kMmcxFloorH && x.pst.oppRails == 0 && x.pst.oppLowers == 1 && x.pst.cornerFailed == 1);
  }
  {
    // Not a powered core, or not an operating point: nothing is touched.
    Fixture x;
    x.pst.on = false;
    CHECK(x.power.setOpp(2, 7, seven) == kErrArgument && x.m.events.empty());
    x.pst.on = true;
    CHECK(x.power.setOpp(kOppCount, 4, seven) == kErrArgument && x.power.setOpp(7, 4, seven) == kErrArgument && x.m.events.empty());
  }
}

int main()
{
  ladderTests();
  auWindowTests();
  tableTests();
  sequenceTests();
  if (!failures)
    std::puts("video clock PASS: the load ladder (240..630, above clipped), L/alpha table within 1 MHz, corners before PLL0 on a raise "
              "and PLL0 before corners on a lower, latch without ACK_LATCH restores the old L/alpha, a failed corner vote writes no "
              "PLL word, one stream at 1080p/4K writes nothing");
  return failures ? 1 : 0;
}
