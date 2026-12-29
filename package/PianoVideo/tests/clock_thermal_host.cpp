// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoVideo's thermal cap on the video clock: the operating point stays at OPP 0 (240 MHz) while PianoThermal's protection would
// cap the GPU. Pure parts under test (VideoSurvey.h), then the same setOpp model as the load ladder (ClockModel.h):
//   - the cap table: every die state (none, normal, warm, passive, critical, incomplete) x skin band (idle, limiting): capped
//     exactly on passive, critical, an incomplete poll or the band, and the final point is the lower of the load's and the cap;
//   - the GPU's skin band over PianoThermal's reading, with PianoA830's tables and hysteresis (A830R3bThermal.h): the envelope
//     from 42 C and each rung up to 47 C, its docked curve, the stock scene's 25 / 45 C trips and the XO trip, each left only
//     under its clear point; which readings count; a missing or stale reading keeps a cap and never lifts one, and at a first
//     evaluation without a reading nothing is capped (PianoA830 itself takes its fault level there);
//   - Power::setOpp with the cap: 8x AVC 4K30 (533 MHz) under a passive die goes to 240 by the lower's order (PLL0, then the
//     corners) and back to 533 when the state is normal; critical and an incomplete poll likewise; warm changes nothing; one
//     stream writes nothing; a latch not acknowledged is no thermal lower; a not powered core is not touched; without PianoThermal
//     the ladder is the load's own.
// The scheduling gate is exercised with a modeled thread call.
// c++ -std=c++20 -Wall -Wextra -Werror -I.. -I../../include clock_thermal_host.cpp -o /tmp/clock_thermal_host && /tmp/clock_thermal_host
#include "ClockModel.h"

using namespace pianovideo;

// A reading as PianoThermal gives it with its ADC running: every input valid, the virtual sensor over its four inputs (the
// charger's too with `used` 0x3f).
static SkinReading skinOf(int32_t virtualMilli, int32_t xoMilli = 40000, uint32_t policy = 1, uint32_t used = 0)
{
  SkinReading r;
  r.read = r.running = true;
  r.valid = 0x3fu;
  r.virtualMilli = virtualMilli;
  r.virtualValid = 1;
  r.virtualUsed = used ? used : (1u << kSkinBattery) | (1u << kSkinQuiet) | (1u << kSkinWifi) | (1u << kSkinMsm);
  r.xoMilli = xoMilli;
  r.skinPolicy = policy;
  return r;
}
// No reading: the service did not answer, or no round finished.
static SkinReading unread() { return SkinReading(); }

// ------------------------------------------------------------------------------------------------------------------ the cap
static void capTests()
{
  constexpr ThermalDie none = ThermalDie::none, normal = ThermalDie::normal, warm = ThermalDie::warm, passive = ThermalDie::passive,
                       critical = ThermalDie::critical, incomplete = ThermalDie::incomplete;
  for (ThermalDie die : {none, normal, warm, passive, critical, incomplete})
    for (bool skin : {false, true}) {
      const bool capped = die == passive || die == critical || die == incomplete || skin;
      CHECK(thermalOppCap(die, skin) == (capped ? 0u : kThermalNoCap) && kOppMHz[thermalOppCap(die, skin)] == (capped ? 240u : 630u));
      CHECK(thermalOppCap(die, skin) < kOppCount);
    }
  CHECK(kThermalCapOpp == 0 && kThermalNoCap == kOppCount - 1);
  // The final point is the lower of the load's and the cap: 8x AVC 4K30 needs OPP 4 (533 MHz); under a cap it is 240.
  const uint64_t eight = sum(stream(LoadCodec::Avc, 3840, 2160, 30), 8);
  const auto finalOpp = [&](ThermalDie die, bool skin) {
    const unsigned cap = thermalOppCap(die, skin), load = oppForLoad(eight);
    return cap < load ? cap : load;
  };
  CHECK(oppForLoad(eight) == 4 && finalOpp(none, false) == 4 && finalOpp(normal, false) == 4 && finalOpp(warm, false) == 4);
  CHECK(finalOpp(passive, false) == 0 && finalOpp(critical, false) == 0 && finalOpp(incomplete, false) == 0);
  CHECK(finalOpp(none, true) == 0 && finalOpp(normal, true) == 0 && finalOpp(warm, true) == 0 && finalOpp(none, false) == 4);
  // A CPU-zone trip at 105 C publishes warm today (Policy.h skips cpu-* at the passive level), never PASSIVE: no passive die
  // cap and the load's own point stands for 8x AVC 4K30. Only an incomplete poll or a non-CPU zone trip caps the die here.
  CHECK(thermalOppCap(warm, false) == kThermalNoCap && finalOpp(warm, false) == oppForLoad(eight));
  // The words of the note: PianoThermal's own for its two tripped states; the skin's three.
  ThermalCap t;
  CHECK(!strcmp(thermalDieName(ThermalDie::none), "none") && !strcmp(thermalDieName(normal), "normal") &&
        !strcmp(thermalDieName(warm), "warm") && !strcmp(thermalDieName(passive), "PASSIVE") &&
        !strcmp(thermalDieName(critical), "CRITICAL") && !strcmp(thermalDieName(incomplete), "INCOMPLETE"));
  CHECK(t.die == none && !t.skinLimited && t.skinValid && !strcmp(thermalSkinWord(t), "ok") && !strcmp(thermalCapWord(0), "opp 0") &&
        !strcmp(thermalCapWord(kThermalNoCap), "none"));
  t.skinLimited = true;
  CHECK(!strcmp(thermalSkinWord(t), "LIMITED"));
  t.skinValid = false;
  CHECK(!strcmp(thermalSkinWord(t), "unknown"));
  // The 5 s tick runs while a point could come down or a cap could lift; at OPP 0 with no cap it stops. 5 s.
  CHECK(kVideoClockThermalMs == 5000 && !thermalTickAgain(0, -1) && thermalTickAgain(1, -1) && thermalTickAgain(6, -1) &&
        thermalTickAgain(0, 0) && thermalTickAgain(4, 0));
}

// ------------------------------------------------------------------------------------------------------------- the skin band
// What one reading leaves: the level PianoA830's rule gives the GPU, and whether that is below the top of its table.
static void bandIsAt(const SkinGuard &g, unsigned level, bool valid, int line)
{
  if (g.gpuCap() != level || g.limited() != (level < kSkinGpuTop) || g.valid() != valid)
    std::printf("FAIL %s:%d: the band: cap %u limited %d valid %d (expected %u, valid %d)\n", __FILE__, line, g.gpuCap(), g.limited(),
                g.valid(), level, valid);
  if (g.gpuCap() != level || g.limited() != (level < kSkinGpuTop) || g.valid() != valid) ++failures;
}
#define bandIs(g, level, valid) bandIsAt(g, level, valid, __LINE__)

static void bandTests()
{
  const SkinReading unread;   // no service answer, or no round yet
  CHECK(kSkinGpuTop == 14 && !unread.read && !unread.running);
  {
    // The envelope (the skin policy 1, the handheld profile): nothing under 42 C, then one rung per band up to 607 MHz at 47 C,
    // each left under its own clear point.
    SkinGuard g;
    g.selectTable(unread, 1, 1);
    g.tick(unread);
    CHECK(g.table() == 1 && !g.valid() && !g.limited());   // no reading to say which policy is in force: the stock docked table
    CHECK(g.gpuCap() == kSkinFaultLevel);   // PianoA830's rule gives its fault level here: the video cap takes none
    const SkinReading cool = skinOf(20000);
    g.selectTable(cool, 1, 1);
    g.tick(cool);
    CHECK(g.table() == 2);
    bandIs(g, 14, true);
    g.tick(skinOf(42000));
    bandIs(g, 13, true);
    g.tick(skinOf(41999));
    bandIs(g, 13, true);   // held under the clear point (41 C)
    g.tick(skinOf(41000));
    bandIs(g, 13, true);
    g.tick(skinOf(40999));
    bandIs(g, 14, true);
    g.tick(skinOf(43000));
    bandIs(g, 12, true);
    g.tick(skinOf(44000));
    bandIs(g, 10, true);
    g.tick(skinOf(44499));
    bandIs(g, 10, true);
    g.tick(skinOf(44500));
    bandIs(g, 9, true);
    g.tick(skinOf(45000));
    bandIs(g, 9, true);
    g.tick(skinOf(47000));
    bandIs(g, 7, true);
    // Cooling: each rung is left under its clear point (45.0 / 44.0 / 43.5 / 43.0 / 42.0 / 41.0 C), never at it.
    const int32_t cooling[][2] = {{46000, 7}, {45000, 7}, {44999, 9}, {44000, 9}, {43999, 9}, {43500, 9}, {43499, 10}, {43000, 10},
                                  {42999, 12}, {42000, 12}, {41999, 13}, {41000, 13}, {40999, 14}};
    for (const auto &row : cooling) {
      g.tick(skinOf(row[0]));
      bandIs(g, unsigned(row[1]), true);
    }
  }
  {
    // The envelope's docked curve (the cover attached): 46 C the first rung, 56 C the lowest (342 MHz).
    SkinGuard g;
    g.selectTable(skinOf(20000), 1, 0);
    g.tick(skinOf(20000));
    CHECK(g.table() == 3);
    bandIs(g, 14, true);
    const int32_t rungs[][2] = {{46000, 13}, {48000, 11}, {50000, 9}, {53000, 7}, {56000, 3}, {55000, 3}, {53999, 7}, {50999, 9},
                                {49999, 9}, {47999, 11}, {45999, 13}, {43999, 14}};
    for (const auto &row : rungs) {
      g.tick(skinOf(row[0]));
      bandIs(g, unsigned(row[1]), true);
    }
  }
  {
    // The stock scenes (the skin policy 0): Android's normal one with its two trips, 25 C to 1050 MHz and 45 C to 734 MHz, and
    // the XO thermistor's, 78 C to 734 MHz.
    SkinGuard g;
    g.selectTable(skinOf(20000, 40000, 0), 0, 1);   // machdep.piano_gpu_skin_table 0: the normal scene
    g.tick(skinOf(20000, 40000, 0));
    CHECK(g.table() == 0);
    bandIs(g, 14, true);
    g.tick(skinOf(25000, 40000, 0));
    bandIs(g, 13, true);
    g.tick(skinOf(23999, 40000, 0));
    bandIs(g, 13, true);
    g.tick(skinOf(23000, 40000, 0));
    bandIs(g, 13, true);                  // held at the clear point: the trip clears under 23 C, strictly
    g.tick(skinOf(22999, 40000, 0));
    bandIs(g, 14, true);
    g.tick(skinOf(45000, 40000, 0));
    bandIs(g, 9, true);
    g.tick(skinOf(42000, 40000, 0));
    bandIs(g, 9, true);
    g.tick(skinOf(41999, 40000, 0));
    bandIs(g, 13, true);                  // the 45 C trip cleared; the 25 C one (latched again at 45 C) holds 1050 MHz
    g.tick(skinOf(22999, 40000, 0));
    bandIs(g, 14, true);
    g.tick(skinOf(20000, 78000, 0));
    bandIs(g, 9, true);
    g.tick(skinOf(20000, 70000, 0));
    bandIs(g, 9, true);
    g.tick(skinOf(20000, 69999, 0));
    bandIs(g, 14, true);
    // The docked table (machdep.piano_gpu_skin_table 1, the boot default): one GMU level per 2 C band from 35 C, the XO trip on
    // top.
    SkinGuard d;
    d.selectTable(skinOf(20000, 40000, 0), 1, 1);
    d.tick(skinOf(20000, 40000, 0));
    CHECK(d.table() == 1);
    const int32_t rungs[][2] = {{35000, 13}, {45000, 12}, {47000, 11}, {49000, 10}, {51000, 9}, {53000, 7}, {55000, 6}, {54000, 6},
                                {50999, 9}, {32999, 14}};
    for (const auto &row : rungs) {
      d.tick(skinOf(row[0], 40000, 0));
      bandIs(d, unsigned(row[1]), true);
    }
    d.tick(skinOf(36000, 78000, 0));
    bandIs(d, 9, true);
  }
  {
    // Which readings count: nothing without the service's answer or a running ADC; a virtual skin needs its inputs (the four, the
    // charger's too when its pin is the DSP's) each valid and a plausible value; so must the XO reading. None of that caps: no
    // cap is put on unknown data.
    SkinGuard g;
    SkinReading r = skinOf(47000);
    r.read = false;   // the service did not answer with the version asked for: it says no policy either
    g.selectTable(r, 1, 1);
    g.tick(r);
    CHECK(g.table() == 1 && !g.valid() && !g.limited() && g.gpuCap() == kSkinFaultLevel);
    r = skinOf(47000);
    r.running = false;   // STARTING, or STOPPED for the boot
    g.selectTable(r, 1, 1);
    g.tick(r);
    CHECK(g.table() == 2 && !g.valid() && !g.limited());
    for (unsigned fault = 0; fault < 7; ++fault) {
      r = skinOf(47000);
      if (fault == 0) r.virtualValid = 0;
      if (fault == 1) r.virtualMilli = -40100;
      if (fault == 2) r.virtualMilli = 125001;
      if (fault == 3) r.virtualUsed &= ~(1u << kSkinMsm);
      if (fault == 4) r.valid &= ~(1u << kSkinWifi);   // an input of the sum is stale
      if (fault == 5) r.disabled |= 1u << kSkinWifi;   // or off for the boot
      if (fault == 6) {                  // the charger's input in the sum, its reading stale
        r.virtualUsed = 0x1fu;
        r.valid &= ~(1u << kSkinCharger);
      }
      g.tick(r);
      CHECK(!g.valid() && !g.limited());
    }
    g.tick(skinOf(47000, 40000, 1, 0x1fu));   // all five inputs, the charger's among them: it counts
    CHECK(g.valid() && g.limited());
  }
  {
    // A missing or stale reading is not cool: the cap a valid reading put in place stays (never looser than before); a valid
    // cool reading lifts it.
    SkinGuard g;
    g.selectTable(skinOf(47000), 1, 1);
    g.tick(skinOf(47000));
    bandIs(g, 7, true);
    SkinReading stale = skinOf(47000);
    stale.valid = 0;   // older than two periods: nothing counts
    g.tick(stale);
    CHECK(!g.valid() && g.limited() && g.gpuCap() == 7);
    g.tick(unread);
    CHECK(!g.valid() && g.limited() && g.gpuCap() == 7);
    g.tick(skinOf(20000));
    bandIs(g, 14, true);
    // The XO reading gone: the virtual skin still counts, but an envelope rung is left only with a valid XO reading.
    SkinGuard x;
    x.selectTable(skinOf(47000), 1, 1);
    x.tick(skinOf(47000));
    bandIs(x, 7, true);
    SkinReading noXo = skinOf(20000);
    noXo.valid &= ~(1u << kSkinXo);
    x.tick(noXo);
    CHECK(x.valid() && x.limited() && x.gpuCap() == 7);
    x.tick(skinOf(20000));
    bandIs(x, 14, true);
    // The XO trip alone (the virtual skin's inputs lost): 78 C caps at the 734 MHz level, and clears under 70 C on its own.
    SkinGuard o;
    o.selectTable(skinOf(20000), 1, 1);
    o.tick(skinOf(20000));
    SkinReading xoOnly = skinOf(20000, 78000);
    xoOnly.valid = 1u << kSkinXo;
    o.tick(xoOnly);
    CHECK(!o.valid() && o.limited() && o.gpuCap() == kSkinXoLevel);
    xoOnly.xoMilli = 69999;
    o.tick(xoOnly);
    CHECK(!o.valid() && !o.limited() && o.gpuCap() == kSkinFaultLevel);   // released; PianoA830's fault level stays its own
  }
  {
    // A table change (the cover attached): what the new table holds at once, and never looser than the rung the leaving envelope
    // held; that one a valid reading cooled under its clear point releases.
    SkinGuard g;
    g.selectTable(skinOf(43000), 1, 1);
    g.tick(skinOf(43000));
    CHECK(g.table() == 2);
    bandIs(g, 12, true);                  // handheld at 43 C: the 967 MHz rung
    g.selectTable(skinOf(47000), 1, 0);   // the cover goes on at 47 C: the docked curve's first rung, the left one still 900 MHz
    g.tick(skinOf(47000));
    CHECK(g.table() == 3);
    bandIs(g, 11, true);
    SkinGuard k;
    k.selectTable(skinOf(43000), 1, 1);
    k.tick(skinOf(43000));
    k.selectTable(unread, 1, 0);   // on while the reading is lost: the verdict stays, the table is taken
    k.tick(unread);
    CHECK(k.table() == 3 && !k.valid() && k.limited() && k.gpuCap() == kSkinFaultLevel);
    k.tick(skinOf(43000));   // back at 43 C: the left rung is cooled out under its clear point (44 C)
    bandIs(k, 14, true);
    // The docked curve from a cool start: 30 C nothing, 47 C its first rung (1050 MHz).
    SkinGuard h;
    h.selectTable(skinOf(30000), 1, 0);
    h.tick(skinOf(30000));
    bandIs(h, 14, true);
    h.tick(skinOf(47000));
    bandIs(h, 13, true);
    // The profile override (machdep.piano_gpu_skin_profile 2): the docked curve without a cover; under the stock scenes the
    // profile is nothing and machdep.piano_gpu_skin_table decides.
    SkinGuard p;
    p.selectTable(skinOf(30000), 1, 2);
    p.tick(skinOf(30000));
    CHECK(p.table() == 3);
    bandIs(p, 14, true);
    p.tick(skinOf(47000));
    bandIs(p, 13, true);
    p.selectTable(skinOf(30000, 40000, 0), 0, 2);
    p.tick(skinOf(30000, 40000, 0));
    CHECK(p.table() == 0);
  }
  {
    // Owner 2026-12-08 (PianoA830 91be26554): the automatic profile (machdep.piano_gpu_skin_profile 0) is the docked envelope with
    // no keyboard cover read at all, so the video cap uses the band the GPU uses: nothing at 45 C (the handheld curve would cap at
    // 734 MHz there), the docked curve's first rung at 46 C. Profile 2 is the same; only root's override 1 takes the handheld one.
    SkinGuard a;
    a.selectTable(skinOf(45000), 1, 0);
    a.tick(skinOf(45000));
    CHECK(a.table() == 3);
    bandIs(a, 14, true);
    CHECK(!a.limited());
    a.tick(skinOf(46000));
    bandIs(a, 13, true);
    SkinGuard two;
    two.selectTable(skinOf(45000), 1, 2);
    two.tick(skinOf(45000));
    CHECK(two.table() == 3 && !two.limited());
    SkinGuard hand;
    hand.selectTable(skinOf(45000), 1, 1);
    hand.tick(skinOf(45000));
    CHECK(hand.table() == 2 && hand.limited());
  }
}

// The notes in their order (the transcript `events` holds the writes and the votes only).
static int lineIndex(const Model &m, const char *text)
{
  for (size_t i = 0; i < m.lines.size(); ++i)
    if (m.lines[i].find(text) != std::string::npos) return int(i);
  return -1;
}
static unsigned lineCount(const Model &m, const char *text)
{
  unsigned n = 0;
  for (const auto &l : m.lines)
    if (l.find(text) != std::string::npos) ++n;
  return n;
}

// The cap's inputs as the kext assembles them: a die state, a skin verdict over a valid reading.
static ThermalCap cap(ThermalDie die, bool skinLimited = false, bool skinValid = true)
{
  ThermalCap t;
  t.die = die;
  t.skinLimited = skinLimited;
  t.skinValid = skinValid;
  return t;
}

// ------------------------------------------------------------------------------------------------------------ the sequences
static void sequenceTests()
{
  constexpr ThermalDie normal = ThermalDie::normal, warm = ThermalDie::warm, passive = ThermalDie::passive,
                       critical = ThermalDie::critical, incomplete = ThermalDie::incomplete;
  const uint64_t eight = sum(stream(LoadCodec::Avc, 3840, 2160, 30), 8);   // 8x AVC 4K30: OPP 4 (533 MHz)
  const uint64_t one = loadStreamHz(stream(LoadCodec::Avc, 1920, 1080, 60));
  CHECK(oppForLoad(eight) == 4 && kOppMHz[4] == 533 && oppForLoad(one) == 0);
  {
    // No PianoThermal service: the ladder is the load's own, no cap line.
    Fixture x;
    CHECK(x.power.setOpp(4, 8, eight) == kOk && x.pst.opp == 4 && x.pst.thermalCap == -1 && x.pst.thermalLowers == 0);
    CHECK(!x.m.logged("thermal cap") && x.m.logged("video clock: opp 0 -> 4 (533 MHz)"));
  }
  {
    // Under a passive die the load's 533 is 240: the cap line, then the lower in its order (PLL0 first, the corners after), one
    // thermal lower; normal again lifts the cap and the load's point comes back (the corners first, then PLL0).
    Fixture x;
    // The service's first reading is a change from "no service": noted, though it caps nothing.
    CHECK(x.power.setOpp(4, 8, eight, cap(normal)) == kOk && x.pst.opp == 4 && x.pst.thermalCap == -1);
    CHECK(x.m.logged("video clock: thermal cap none (die normal skin ok)"));
    x.m.events.clear();
    CHECK(x.power.setOpp(4, 8, eight, cap(passive)) == kOk && x.pst.opp == 0 && x.pst.oppRails == 0);
    CHECK(x.pll() >= 0 && x.vote() > x.pll() && x.pst.oppLowers == 1 && x.pst.thermalLowers == 1 && x.pst.oppRaises == 1);
    CHECK(x.pst.thermalCap == 0 && x.pst.thermalDie == passive && x.m.logged("video clock: thermal cap opp 0 (die PASSIVE skin ok)") &&
          x.m.logged("video clock: opp 4 -> 0 (240 MHz)") && x.m.logged("latch ok"));
    CHECK(lineIndex(x.m, "video clock: thermal cap") < lineIndex(x.m, "video clock: opp 4 -> 0"));   // the reason first
    x.m.events.clear();
    CHECK(x.power.setOpp(4, 8, eight, cap(normal)) == kOk && x.pst.opp == 4 && x.pst.oppRails == 4 && x.pst.oppRaises == 2);
    CHECK(x.pst.thermalCap == -1 && x.pst.thermalLowers == 1 && x.vote() >= 0 && x.pll() > x.vote());
    CHECK(x.m.logged("video clock: thermal cap none (die normal skin ok)") && x.m.logged("video clock: opp 0 -> 4 (533 MHz)"));
    // Critical as passive; an incomplete poll too; warm is no cap.
    CHECK(x.power.setOpp(4, 8, eight, cap(warm)) == kOk && x.pst.opp == 4 && x.pst.thermalCap == -1 && x.pst.thermalLowers == 1);
    CHECK(x.m.logged("video clock: thermal cap none (die warm skin ok)"));
    x.m.events.clear();
    CHECK(x.power.setOpp(4, 8, eight, cap(incomplete)) == kOk && x.pst.opp == 0 && x.pst.thermalLowers == 2);
    CHECK(x.m.logged("video clock: thermal cap opp 0 (die INCOMPLETE skin ok)") && x.pst.thermalCap == 0);
    x.m.events.clear();
    x.m.lines.clear();
    CHECK(x.power.setOpp(4, 8, eight, cap(critical)) == kOk && x.pst.opp == 0 && x.pst.thermalLowers == 2 && x.m.events.empty());
    CHECK(x.m.logged("video clock: thermal cap opp 0 (die CRITICAL skin ok)") && !x.m.logged("video clock: opp"));
  }
  {
    // One stream is at OPP 0 already: a cap moves nothing (no vote, no register write) and is kept; the same reading is not
    // noted again, a new reason under the same cap is. The skin's cap stays through a lost reading and lifts on a valid cool one.
    Fixture x;
    const unsigned writes = x.m.writes, requests = x.votes.requests;
    CHECK(x.power.setOpp(0, 1, one, cap(passive)) == kOk && x.m.events.empty() && x.m.writes == writes && x.votes.requests == requests);
    CHECK(x.pst.thermalCap == 0 && x.pst.thermalLowers == 0 && x.pst.oppLowers == 0 && x.m.logged("video clock: thermal cap opp 0 (die PASSIVE skin ok)"));
    x.m.lines.clear();
    CHECK(x.power.setOpp(0, 1, one, cap(passive)) == kOk && x.m.lines.empty());
    CHECK(x.power.setOpp(0, 1, one, cap(passive, true)) == kOk && x.m.logged("video clock: thermal cap opp 0 (die PASSIVE skin LIMITED)"));
    CHECK(x.power.setOpp(0, 1, one, cap(passive, true, false)) == kOk && x.m.logged("video clock: thermal cap opp 0 (die PASSIVE skin unknown)"));
    x.m.lines.clear();
    CHECK(x.power.setOpp(0, 1, one, cap(normal, true, false)) == kOk && x.pst.thermalCap == 0 && x.m.lines.size() == 1);
    CHECK(x.power.setOpp(0, 1, one, cap(normal)) == kOk && x.pst.thermalCap == -1 && x.pst.thermalDie == normal);
    CHECK(x.m.logged("video clock: thermal cap none (die normal skin ok)") && x.m.events.empty());
  }
  {
    // The skin band alone, end to end: the GPU's band at 47 C skin caps the 533; the reading lost, the cap stays; cool again,
    // the load's point returns.
    Fixture x;
    SkinGuard g;
    g.selectTable(skinOf(20000), 1, 1);
    g.tick(skinOf(20000));
    CHECK(!g.limited() && g.valid());
    CHECK(x.power.setOpp(4, 8, eight, cap(normal, g.limited(), g.valid())) == kOk && x.pst.opp == 4 && x.pst.thermalLowers == 0);
    g.tick(skinOf(47000));
    CHECK(g.limited() && g.valid() && g.gpuCap() == 7);
    CHECK(x.power.setOpp(4, 8, eight, cap(normal, g.limited(), g.valid())) == kOk && x.pst.opp == 0 && x.pst.thermalLowers == 1);
    CHECK(x.m.logged("video clock: thermal cap opp 0 (die normal skin LIMITED)"));
    g.tick(unread());
    CHECK(!g.valid() && g.limited());
    x.m.events.clear();
    CHECK(x.power.setOpp(4, 8, eight, cap(normal, g.limited(), g.valid())) == kOk && x.pst.opp == 0 && x.m.events.empty());
    CHECK(x.m.logged("video clock: thermal cap opp 0 (die normal skin unknown)"));
    g.tick(skinOf(20000));
    CHECK(!g.limited() && g.valid());
    CHECK(x.power.setOpp(4, 8, eight, cap(normal, g.limited(), g.valid())) == kOk && x.pst.opp == 4 && x.pst.thermalLowers == 1);
    CHECK(x.m.logged("video clock: thermal cap none (die normal skin ok)"));
  }
  {
    // A thermal lower whose latch is not acknowledged: the OPP stays with the old L/alpha, one failed latch, no lower counted;
    // the next evaluation finishes it.
    Fixture x;
    CHECK(x.power.setOpp(4, 8, eight) == kOk);
    x.m.ackLatch = false;
    x.m.events.clear();
    CHECK(x.power.setOpp(4, 8, eight, cap(passive)) == kErrPll && x.pst.opp == 4 && x.pst.thermalCap == 0 && x.pst.latchFailed == 1);
    CHECK(x.pst.thermalLowers == 0 && x.pst.oppLowers == 0 && x.m.logged("latch failed: the old L/alpha restored, OPP 4 kept"));
    x.m.ackLatch = true;
    CHECK(x.power.setOpp(4, 8, eight, cap(passive)) == kOk && x.pst.opp == 0 && x.pst.thermalLowers == 1 && x.pst.latchFailed == 1);
    CHECK(lineCount(x.m, "video clock: thermal cap") == 1);   // the cap did not change: noted once
  }
  {
    // Not a powered core, or not an operating point: nothing, the cap's bookkeeping included.
    Fixture x;
    x.pst.on = false;
    CHECK(x.power.setOpp(4, 8, eight, cap(passive)) == kErrArgument && x.m.events.empty() && x.m.lines.empty() && x.pst.thermalCap == -1);
    x.pst.on = true;
    CHECK(x.power.setOpp(kOppCount, 8, eight, cap(passive)) == kErrArgument && x.m.events.empty() && x.m.lines.empty());
  }
}

static void schedulingTests()
{
  ThermalSchedule work;
  bool pending = false;
  unsigned calls = 0, cancels = 0;
  const auto queue = [&] { pending = true; ++calls; };
  const auto cancel = [&] { pending = false; ++cancels; };

  // Publication and temperature notifications at boot or on an idle core.
  work.requestEvaluation(queue);
  CHECK(!pending && calls == 0);
  work.setActive(true, cancel);
  work.requestEvaluation(queue);   // active session's thermal notification
  CHECK(pending && calls == 1);
  work.setActive(true, cancel);    // another session stays open
  CHECK(pending && cancels == 0);
  work.setActive(false, cancel);   // last close cancels a pending notification
  work.requestEvaluation(queue);
  CHECK(!pending && calls == 1 && cancels == 1);

  work.setActive(true, cancel);    // reopen while the live cap calls for a tick
  if (thermalTickAgain(0, 0)) work.requestEvaluation(queue);
  CHECK(pending && calls == 2);
  work.setActive(false, cancel);   // cancel the delayed tick, too
  if (thermalTickAgain(0, 0)) work.requestEvaluation(queue);  // stale cap cannot rearm
  CHECK(!pending && calls == 2 && cancels == 2);
}

int main()
{
  decodeQuiet = 0;
  capTests();
  bandTests();
  sequenceTests();
  schedulingTests();
  if (!failures)
    std::puts("video clock thermal cap PASS: capped on passive, critical, an incomplete poll or the GPU's skin band, else the "
              "load's point; the band with PianoA830's tables and hysteresis, an unknown reading keeps a cap and never lifts one; "
              "8x AVC 4K30 at 533 goes to 240 under a passive die (PLL0, then the corners) and back; warm and no service change "
              "nothing. Zero sessions cancel thermal work and do not rearm a timer");
  return failures ? 1 : 0;
}
