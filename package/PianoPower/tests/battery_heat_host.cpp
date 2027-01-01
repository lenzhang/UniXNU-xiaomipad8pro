// SPDX-License-Identifier: BSD-2-Clause-Patent
// W-578: the battery's temperature from all its sensors (BatteryHeat.h), what of it reaches the rows (48, 46, 55 degC), and the
// averaged power of the state line. Every scenario runs twice: as the code was until 2027-01-01 (the newest reading of the warmest of
// both gauges and the board's thermistor; a word no battery can have failed the pack) and as it is.
//   c++ -std=c++20 -Wall -Wextra -Werror -I .. -I ../../include battery_heat_host.cpp -o t && ./t
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>

#include "../BatteryHeat.h"
#include "../BatteryMap.h"
#include "../ChargePumpStatus.h"
#include "gauge_model.h"

using namespace pianopower;

static int checks, failures;
#define CHECK(c, ...) do {++checks; if (!(c)) {++failures; std::printf("FAIL line %d: %s ", __LINE__, #c); std::printf("" __VA_ARGS__); std::printf("\n");}} while (0)

// ------------------------------------------------------------------------------------------------ the tablet
struct Read {bool ok; int word;};                       // the gauge's word, 0.1 K
static Read good(double dc) {return {true, int(std::lround(dc)) + 2732};}
struct World {
  std::function<double(double)> pack[2], board;         // the truth, 0.1 degC, by the second
  std::function<Read(unsigned, double, double)> gauge = [](unsigned, double, double dc) {return good(dc);};   // pack, second, truth
  std::function<double(double, double)> ntc = [](double, double dc) {return dc;};                             // -9999: no reading
  int packMa = 5000;
  unsigned stepMs = 700;
};
struct Row {double from = -1, seconds = 0; unsigned times = 0;};   // when it first acted, for how long in all, how often
struct Seen {
  Row warm48, stop55, gone, none;                       // the 48 degC row (until below 46), the stop (until below 53), a pack failed, no sensor left
  int top = -9999, low = 9999, cool = 9999;             // what the rows took
  double over = 0;                                      // the most it was away from the truth
  std::string out, text;                                // sensors that were left out, at least once; the state line at the end
};
static Seen run(const World &w, double seconds, bool now)
{
  Seen s;
  BatteryHeat h;
  bool warm = false, stop = false, gone = false, none = false;
  const auto act = [&](Row &r, bool &was, bool is, double t) {
    if (is && !was) {++r.times; if (r.from < 0) r.from = t;}
    if (is) r.seconds += w.stepMs / 1000.0;
    was = is;
  };
  for (uint64_t ms = 1000; ms < uint64_t(seconds * 1000); ms += w.stepMs) {
    const double t = double(ms) / 1000, reg = std::floor(t);          // the gauge measures once a second
    const double truth = std::max(w.pack[0](t), w.pack[1](t));
    Read g[2];
    for (unsigned i = 0; i < 2; ++i) g[i] = w.gauge(i, reg, w.pack[i](reg));
    const double b = w.ntc(t, w.board(t));
    int hot = kHeatNone;
    bool lost = false, blind = false;
    if (now) {
      for (unsigned i = 0; i < 2; ++i) h.gauge(i, g[i].ok, uint16_t(g[i].word), w.packMa, ms);
      h.feed(kHeatBoard, b > -9000, int(std::lround(b)), heatLoad(w.packMa), ms);
      h.decide(ms);
      blind = !h.valid;
      if (h.valid) {hot = h.warm; s.cool = std::min(s.cool, h.cool);}
      unsigned source; HeatWhy why;
      while (h.news(source, why)) s.out += std::string(s.out.empty() ? "" : ", ") + heatSourceName(source) + " " + heatWhyName(why);
    } else {
      for (unsigned i = 0; i < 2; ++i) {
        const int dc = g[i].word - 2732;
        if (!g[i].ok || dc <= -400 || dc >= 900) lost = true;         // gaugeWordCredible: the whole pack's reading failed
        else hot = std::max(hot, dc);
      }
      if (b >= -400 && b <= 1250) hot = std::max(hot, int(b));
    }
    if (!blind && !lost) {
      s.top = std::max(s.top, hot); s.low = std::min(s.low, hot);
      if (t > 10) s.over = std::max(s.over, std::abs(hot - truth));
    }
    act(s.gone, gone, lost, t);
    act(s.none, none, blind, t);
    if (!blind && !lost) {
      act(s.warm48, warm, hot >= (warm ? 460 : 480), t);
      act(s.stop55, stop, hot >= (stop ? 530 : 550), t);
    }
  }
  if (now) heatText(h, [&](const char *f, auto... a) {char b[120]; std::snprintf(b, sizeof b, f, a...); s.text += b;});
  return s;
}
static std::string say(const Seen &s)
{
  std::string o;
  const auto add = [&](const char *name, const Row &r) {
    char b[120];
    if (!r.times) return;
    std::snprintf(b, sizeof b, "%s%s at %.1f s, %u time%s, %.1f s in all", o.empty() ? "" : "; ", name, r.from, r.times, r.times == 1 ? "" : "s", r.seconds);
    o += b;
  };
  add("48 C row", s.warm48); add("55 C stop", s.stop55); add("pack reading lost", s.gone); add("no sensor", s.none);
  return o.empty() ? "nothing acts" : o;
}

static World steady(double a, double b, double board)
{
  World w;
  const auto wave = [](double v, double phase) {return [=](double t) {return v + 3 * std::sin(t / 40 + phase);};};   // a battery at work moves
  w.pack[0] = wave(a, 0); w.pack[1] = wave(b, 1); w.board = wave(board, 2);
  return w;
}
struct Both {Seen was, is;};
static Both both(const char *name, const World &w, double seconds)
{
  const Both r{run(w, seconds, false), run(w, seconds, true)};
  std::printf("  %-58s before: %s\n  %-58s now:    %s%s%s\n", name, say(r.was).c_str(), "", say(r.is).c_str(), r.is.out.empty() ? "" : "; left out: ", r.is.out.c_str());
  return r;
}

// ------------------------------------------------------------------------------------------------ single wrong readings
static void spikes()
{
  std::printf("one wrong reading, packs 43 and 41 C, the board 42 C:\n");
  for (const int by : {80, -80, 200, -430, 820}) {
    for (const unsigned step : {700u, 5000u}) {
      World w = steady(430, 410, 420);
      w.stepMs = step;
      w.gauge = [by](unsigned i, double t, double dc) {return good(!i && t >= 60 && t < 61 ? dc + by : dc);};
      if (step == 5000) w.gauge = [by](unsigned i, double t, double dc) {return good(!i && t == 61 ? dc + by : dc);};
      char n[80];
      std::snprintf(n, sizeof n, "%+d C once, read every %.1f s", by / 10, step / 1000.0);
      const Both r = both(n, w, 200);
      CHECK(!r.is.warm48.times && !r.is.stop55.times && !r.is.none.times && r.is.out.empty() && r.is.over <= 15, "%s: %.0f off", n, r.is.over);
      CHECK(by < 0 || r.was.warm48.times || r.was.gone.times);
    }
  }
  // the same on the board's sensor, and from the other side of a limit: nothing lets go of the 48 C row either
  World w = steady(430, 410, 460);
  w.ntc = [](double t, double dc) {return t >= 60 && t < 60.7 ? 1100 : dc;};
  CHECK(!both("the board's sensor 110 C once", w, 200).is.stop55.times);
  w = steady(485, 470, 480);
  w.ntc = [](double, double) {return -9999.0;};
  w.gauge = [](unsigned, double t, double dc) {return good(t >= 60 && t < 61 ? dc - 80 : dc);};
  const Both r = both("packs at 48.5 C: -8 C once on both", w, 200);
  CHECK(r.is.warm48.times == 1 && r.was.warm48.times == 2);
  // every 10th second
  for (const int by : {80, -80, 300}) {
    w = steady(430, 410, 420);
    w.gauge = [by](unsigned i, double t, double dc) {return good(!i && std::fmod(t, 10) == 0 ? dc + by : dc);};
    char n[80];
    std::snprintf(n, sizeof n, "pack 0 off by %+d C every 10th reading", by / 10);
    const Both b = both(n, w, 600);
    CHECK(!b.is.warm48.times && !b.is.stop55.times && b.is.out.empty() && b.is.over <= 15, "%s", n);
  }
}

// ------------------------------------------------------------------------------------------------ real heat
static void rises()
{
  std::printf("real heat from 43 C, the other pack 2 C behind:\n");
  for (const double perS : {1.0, 10.0, 30.0}) {         // 0.1 degC a second
    for (const unsigned step : {700u, 5000u}) {
      World w = steady(0, 0, 0);
      w.stepMs = step;
      w.pack[0] = [=](double t) {return 430 + (t < 30 ? 0 : std::min(400.0, perS * (t - 30)));};
      w.pack[1] = [=](double t) {return w.pack[0](t) - 20;};
      w.board = [=](double t) {return w.pack[0](t) + 20;};
      w.ntc = [](double, double) {return -9999.0;};     // the packs alone: the board's is 2 C ahead and would hide the delay
      char n[80];
      std::snprintf(n, sizeof n, "%.0f C in 10 s, read every %.1f s", perS, step / 1000.0);
      const Both r = both(n, w, 30 + 200 / perS + 20);
      const double s = step / 1000.0, late48 = r.is.warm48.from - r.was.warm48.from, late55 = r.is.stop55.from - r.was.stop55.from;
      CHECK(r.is.warm48.times == 1 && late48 <= 2 * s + 0.1, "48 C: %.1f s later", late48);
      // the newest reading decides, unless it came faster than a battery can (here 15 C between two readings): then the next one does
      CHECK(r.is.stop55.times == 1 && late55 <= (perS * s > 50 + 5 * s ? s : 0) + 0.1, "55 C: %.1f s later", late55);
      std::printf("  %-58s later than one reading: 48 C by %.1f s, 55 C by %.1f s\n", "", late48, late55);
    }
  }
  // both limits for the board's own sensor when it is the one that sees it: a hot spot the packs do not have
  World w = steady(430, 410, 450);
  w.board = [](double t) {return 450 + (t < 60 ? 0 : std::min(200.0, 10 * (t - 60)));};
  const Both r = both("the board's sensor alone rises 1 C a second to 65 C", w, 120);
  CHECK(r.is.stop55.times == 1 && r.is.stop55.from <= 82, "%.1f", r.is.stop55.from);      // more than 20 C above both packs: they are not believed
  // ... and as far above them as it was recorded, at 46.5 C: stock's full row goes on, where the board's own 55 C ended it
  const Both hot = both("packs 46.5 and 44 C, the board 56.1 C", steady(462, 440, 558), 200);
  CHECK(!hot.is.stop55.times && !hot.is.warm48.times && hot.was.stop55.times >= 1);
  // both gauges say 30 C for good while the board goes up with the battery
  World lie = steady(300, 310, 350);
  lie.board = [](double t) {return 350 + std::min(300.0, t);};
  const Both l = both("both packs 15 C too low, the battery goes to 60", lie, 400);
  CHECK(l.is.warm48.times == 1 && l.is.stop55.times == 1 && l.is.stop55.from <= 202);
  // recorded, tablet 2, 2027-01-01: the board 46.4 C at packs of 33 and 37 C and 10.2 A
  const Both rec = both("recorded: packs 33 and 37 C, the board 46.4 C", steady(330, 370, 464), 200);
  CHECK(!rec.is.warm48.times && rec.is.top <= 375 && rec.is.low >= 320 && rec.is.out.empty());
}

// ------------------------------------------------------------------------------------------------ sensors that are wrong for good
static void broken()
{
  std::printf("a sensor that is wrong:\n");
  const auto text = [](const Seen &s, const char *part) {return s.text.find(part) != std::string::npos;};
  // stuck: the truth goes to 50 C. Pack 0's stays at 33.0; the other says so, and the stuck one is named.
  const auto rising = [](double at, double top) {return [=](double t) {return at + std::min(top - at, t * 0.25) + 3 * std::sin(t / 40);};};
  for (const unsigned which : {0u, 1u}) {
    World w = steady(330, 330, 380);
    w.pack[0] = w.pack[1] = rising(330, 500); w.board = rising(380, 560);
    w.gauge = [which](unsigned i, double, double dc) {return good(i == which ? 330 : dc);};
    const Both r = both(which ? "pack 1 stuck at 33 C, the battery goes to 50" : "pack 0 stuck at 33 C, the battery goes to 50", w, 1200);
    CHECK(r.is.warm48.times == 1 && !r.is.none.times);
    CHECK(text(r.is, which ? "pack1=33.0:stuck" : "pack0=33.0:stuck") && text(r.is, "guard=packs"), "%s", r.is.text.c_str());
  }
  {
    World w = steady(330, 330, 380);
    w.pack[0] = w.pack[1] = rising(330, 500); w.board = rising(380, 540);
    w.gauge = [](unsigned i, double, double) {return good(i ? 332 : 330);};
    const Both r = both("both packs stuck at 33 C, the battery goes to 50", w, 1200);
    CHECK(r.is.warm48.times == 1 && !r.is.none.times && text(r.is, "guard=board"), "%s", r.is.text.c_str());
    w.ntc = [](double, double) {return 380.0;};
    const Both all = both("both packs and the board's sensor stuck", w, 1200);
    CHECK(all.is.none.times == 1 && all.is.none.from <= 305 && text(all.is, "guard=none: 5 V only"), "%s", all.is.text.c_str());
    // the pump ends, next to no current flows, and they still stand: no sensor is right for that
    BatteryHeat h;
    uint64_t t = 1000;
    for (; t < 400000; t += 700) {for (unsigned i = 0; i < 3; ++i) h.feed(i ? i == 1 ? kHeatPack1 : kHeatBoard : kHeatPack0, true, 330 + int(i), t < 302000 ? kHeatFast : 0, t); h.decide(t);}
    CHECK(!h.valid);
    for (int k = 0; k < 6; ++k, t += 700) {h.feed(kHeatPack0, true, 331 + k % 2, 0, t); h.decide(t);}
    CHECK(h.valid && h.packs);
    w.packMa = 300;                                     // a battery at rest keeps its tenth: no sensor is stuck there
    const Both rest = both("the same with next to no current", w, 1200);
    CHECK(!rest.is.none.times && rest.is.out.empty());
    w.packMa = 1500;                                    // a charge from 9 V may come to a balance: half an hour there, not five minutes
    const Both slow = both("the same with 1.5 A in each pack", w, 2400);
    CHECK(slow.is.none.times == 1 && slow.is.none.from > 1795 && slow.is.none.from <= 1805, "%.1f", slow.is.none.from);
  }
  // nothing answers for two minutes: the first answer counts, and with it the rows. Beside one that answers it takes five.
  for (const bool other : {false, true}) {
    BatteryHeat h;
    uint64_t t = 1000;
    const auto one = [&](bool a, bool b) {h.feed(kHeatPack0, a, 300, 1, t); h.feed(kHeatPack1, b, 305, 1, t); h.decide(t); t += 5000;};
    one(true, true);
    for (int k = 0; k < 24; ++k) one(false, other);
    CHECK(h.valid == other);
    one(true, true);
    CHECK(h.valid && h.warm == 305 && h.pack[0] == (other ? 305 : 300), "%d %d", h.warm, h.pack[0]);
    for (int k = 0; k < 4; ++k) one(true, true);
    CHECK(h.pack[0] == 300);
  }
  // Pack 0 answers three times, then three times not; or its value goes up and down by 12 degC every four readings. Left out, and it stays
  // out while it goes on.
  for (const bool waves : {false, true}) {
    BatteryHeat h;
    unsigned counted = 0;
    uint64_t t = 1000;
    for (int k = 0; k < 200; ++k, t += 700) {
      h.feed(kHeatPack0, waves || k / 3 % 2, waves && k / 4 % 2 ? 420 : 300 + k % 2, kHeatFast, t);
      h.feed(kHeatPack1, true, 305 + k % 2, kHeatFast, t);
      h.feed(kHeatBoard, true, 350 + k % 2, kHeatFast, t);
      h.decide(t);
      if (k >= 30) counted += h.at[kHeatPack0].why == HeatWhy::counts;
      CHECK(h.valid && h.packs);
    }
    CHECK(!counted && h.at[kHeatPack0].why == (waves ? HeatWhy::jumps : HeatWhy::missing) && h.warm <= 306, "%u times, %s, %d", counted,
          heatWhyName(h.at[kHeatPack0].why), h.warm);
  }
  // one that reads 0, -40, 125 or nothing from the start
  for (const int dc : {0, -400, 1250, -9999}) {
    World w = steady(360, 370, 400);
    w.gauge = [dc](unsigned i, double, double v) {return i ? good(v) : dc == -9999 ? Read{false, 0} : good(dc);};
    char n[80];
    if (dc == -9999) std::snprintf(n, sizeof n, "pack 0 does not answer");
    else std::snprintf(n, sizeof n, "pack 0 reads %d C", dc / 10);
    const Both r = both(n, w, 200);
    CHECK(!r.is.warm48.times && !r.is.stop55.times && !r.is.none.times && !r.is.out.empty() && text(r.is, "guard=packs"), "%s", r.is.text.c_str());
    CHECK(r.is.cool >= 355 && r.is.top <= 380, "%d to %d", r.is.cool, r.is.top);
  }
  // off by 8 C: both are plausible, the hotter one counts. At 42 C that is the 48 C row for a battery that does not need it: safe.
  {
    World w = steady(360, 370, 400);
    w.gauge = [](unsigned i, double, double v) {return good(i ? v : v + 80);};
    const Both r = both("pack 0 reads 8 C too much, at 36 C", w, 200);
    CHECK(!r.is.warm48.times && r.is.out.empty() && r.is.top >= 437 && r.is.top <= 444);
    w.gauge = [](unsigned i, double, double v) {return good(i ? v : v - 80);};
    const Both c = both("pack 0 reads 8 C too little, at 36 C", w, 200);
    CHECK(c.is.out.empty() && c.is.top >= 370 && c.is.top <= 374);
    w = steady(360, 370, 400);
    w.gauge = [](unsigned i, double, double v) {return good(i ? v : v + 250);};
    const Both f = both("pack 0 reads 25 C too much, from the start", w, 200);
    CHECK(!f.is.stop55.times || f.is.stop55.seconds <= 8, "%.1f s", f.is.stop55.seconds);
    CHECK(text(f.is, "pack0=6") && text(f.is, ":far-off"), "%s", f.is.text.c_str());
  }
  // swapped units: the word is 0.1 degC
  {
    World w = steady(360, 370, 400);
    w.gauge = [](unsigned i, double, double v) {return i ? good(v) : Read{true, int(v)};};
    const Both one = both("pack 0 answers in 0.1 C", w, 200);
    CHECK(text(one.is, "pack0=36.") || text(one.is, "pack0=35."), "%s", one.is.text.c_str());
    CHECK(!one.is.none.times && one.is.top <= 380);
    w.gauge = [](unsigned, double, double v) {return Read{true, int(v)};};
    const Both two = both("both packs answer in 0.1 C, the board stands for them", w, 200);
    CHECK(!two.is.none.times && text(two.is, "guard=packs"), "%s", two.is.text.c_str());
  }
  // comes and goes
  for (const double period : {4.0, 40.0}) {
    World w = steady(360, 370, 400);
    w.gauge = [period](unsigned i, double t, double v) {return i || std::fmod(t, period) < period / 2 ? good(v) : Read{false, 0};};
    char n[80];
    std::snprintf(n, sizeof n, "pack 0 comes and goes, %.0f s each", period / 2);
    const Both r = both(n, w, 400);
    CHECK(!r.is.none.times && !r.is.warm48.times && r.is.cool >= 355 && r.is.top <= 380, "%d to %d", r.is.low, r.is.top);
    // ... and at heat: the other one guards, and it is hotter than any battery below 48 C
    for (auto &p : w.pack) p = rising(430, 570);
    w.board = rising(450, 590);
    const Seen hot = run(w, 900, true);
    CHECK(hot.warm48.times == 1 && hot.stop55.times == 1, "%u %u", hot.warm48.times, hot.stop55.times);
  }
  // a wire that opens while it reads 56 C: what it said last is held
  {
    World w = steady(430, 410, 470);
    w.pack[0] = [](double t) {return 430 + std::min(130.0, t);};
    w.pack[1] = [](double t) {return 410 + std::min(60.0, t / 2);};
    w.gauge = [](unsigned i, double t, double v) {return !i && t > 140 ? Read{true, 0} : good(v);};
    const Both r = both("pack 0 at 56 C, then its wire opens", w, 400);
    CHECK(r.is.stop55.times == 1 && r.is.stop55.seconds > 200, "%.0f s", r.is.stop55.seconds);
  }
  // a pack that really burns away from the other one is believed, however far apart they get
  {
    World w = steady(360, 360, 390);
    w.pack[0] = [](double t) {return 360 + (t < 60 ? 0 : std::min(400.0, 5 * (t - 60)));};
    const Both r = both("pack 0 really heats 0.5 C a second, the rest stays", w, 200);
    CHECK(r.is.warm48.times == 1 && r.is.stop55.times == 1 && r.is.stop55.from <= r.was.stop55.from + 0.1);
    CHECK(r.is.out.find("far") == std::string::npos, "%s", r.is.out.c_str());
  }
}

// ------------------------------------------------------------------------------------------------ the rules one by one
static void rules()
{
  // cold: the colder pack decides the row, and the board, beside the charger, does not warm it
  {
    const Seen s = run(steady(120, 190, 240), 60, true);
    CHECK(s.top <= 195 && s.out.empty());
    BatteryHeat h;
    for (uint64_t t = 0; t < 5; ++t) {h.feed(kHeatPack0, true, 120, true, 700 * t); h.feed(kHeatPack1, true, 190, true, 700 * t); h.decide(700 * t);}
    CHECK(h.cool == 120 && h.warm == 190 && h.pack[0] == 120 && h.pack[1] == 190);
  }
  // the first reading counts at once (a start does not wait), the hotter of the first two
  {
    BatteryHeat h;
    h.decide(0);
    CHECK(!h.valid);
    h.feed(kHeatPack0, true, 300, true, 1000); h.decide(1000);
    CHECK(h.valid && h.warm == 300);
    h.feed(kHeatPack0, true, 340, true, 1700); h.decide(1700);
    CHECK(h.warm == 340 && h.cool == 300);
    h.feed(kHeatPack0, true, 310, true, 2400); h.decide(2400);
    CHECK(h.warm == 310);
  }
  // two readings within half a second are one register value, and a sleep starts anew
  {
    BatteryHeat h;
    for (int i = 0; i < 5; ++i) h.feed(kHeatPack0, true, 300, true, 700u * unsigned(i));
    for (int i = 0; i < 5; ++i) h.feed(kHeatPack0, true, 500, true, 3000u + unsigned(i));
    h.decide(3010);
    CHECK(h.warm == 300 && h.at[kHeatPack0].n == 5);
    h.feed(kHeatPack0, true, 480, true, 200000); h.decide(200000);
    CHECK(h.warm == 480);
  }
  // each thing is said once: left out, back, and not again for a sensor that goes on doing it
  {
    BatteryHeat h;
    unsigned said = 0, source = 9;
    HeatWhy why = HeatWhy::counts;
    std::string all;
    for (int i = 0; i < 2000; ++i) {
      const uint64_t t = 700u * unsigned(i);
      h.feed(kHeatPack0, i / 50 % 2 == 0, 300 + i % 3, true, t);
      h.feed(kHeatPack1, true, 305 + i % 3, true, t);
      h.decide(t);
      while (h.news(source, why)) {++said; all += heatWhyName(why); all += ' ';}
    }
    CHECK(said >= 2 && all.rfind("missing ok ", 0) == 0, "%s", all.c_str());
    CHECK(said <= 41, "%u lines", said);
  }
  CHECK(heatPackKnown(4600) && heatPackKnown(4620) && !heatPackKnown(5000) && !heatPackKnown(0));
  for (unsigned i = 0; i < kHeatSources; ++i) CHECK(std::strcmp(heatSourceName(i), "?"));
  CHECK(!std::strcmp(heatSourceName(kHeatSources), "?"));
  for (unsigned i = 0; i < unsigned(HeatWhy::kinds); ++i) CHECK(std::strcmp(heatWhyName(HeatWhy(i)), "?"));
}

// ------------------------------------------------------------------------------------------------ the gauge's words
static void words()
{
  using pianopower::test::Gauge;
  Gauge a, b;
  test::fillGauge(a, 4000, 3000, 60, 2700, 4500, 310, 0);
  test::fillGauge(b, 4000, 3000, 60, 2700, 4500, 330, 0);
  I2cBus busA(a.io()), busB(b.io());
  // a thermistor that broke takes no voltage and no charge with it
  a.regs[0x06] = 0;
  GaugeReading g[2] = {readGauge(busA), readGauge(busB)};
  CHECK(g[0].ok && g[0].tempBad && g[0].voltageMv == 4000 && g[1].ok && !g[1].tempBad && g[1].tempDeciC == 330);
  PackReading p = combinePacks(g, 2);
  CHECK(p.ok && p.packs == 2 && !p.tempBad && p.tempDeciC == 330);
  b.regs[0x06] = 0xffff;
  g[1] = readGauge(busB);
  p = combinePacks(g, 2);
  CHECK(p.ok && p.tempBad && !mapBattery(g, 2, p, nullptr, 0).temperatureValid);
  // near a pack's 7 A, and near the end of charge, a word that ends the pump is read twice more: the middle one counts
  test::fillGauge(a, 4000, 3000, 60, 2700, 4500, 310, 0);
  const unsigned before = a.reads;
  (void)readGauge(busA);
  const unsigned plain = a.reads - before;
  a.regs[0x0c] = 7200;
  const unsigned at = a.reads;
  CHECK(readGauge(busA).currentMa == 7200 && a.reads - at == plain + 2);
  a.regs[0x0c] = uint16_t(-7200);
  CHECK(readGauge(busA).currentMa == -7200);
  a.regs[0x0c] = 3000; a.regs[0x08] = 4490;
  const unsigned end = a.reads;
  CHECK(readGauge(busA).voltageMv == 4490 && a.reads - end == plain + 2);
  a.regs[0x0c] = 0;                                     // full and idle: no more traffic than before
  const unsigned idle = a.reads;
  CHECK(readGauge(busA).voltageMv == 4490 && a.reads - idle == plain);
}

// ------------------------------------------------------------------------------------------------ the power we show
static void power()
{
  PowerMean m;
  unsigned n = 9;
  CHECK(!m.mean(1000, n) && !n);
  // 0.7 s apart, 50 W with the tablet's own load on and off
  uint64_t t = 1000;
  for (int i = 0; i < 40; ++i, t += 700) m.add(t, i & 1 ? 45000 : 55000);
  t -= 700;
  int32_t v = m.mean(t, n);
  CHECK(n == 15 && v >= 49600 && v <= 50400, "%d of %u", v, n);
  m.add(t + 100, 0);                                    // 0.1 s later: the same reading again
  CHECK(m.mean(t + 100, n) == v);
  CHECK(m.mean(t + 9000, n) && n == 2);
  CHECK(!m.mean(t + 10100, n) && !n);                   // older than ten seconds is no present power
  // 5 s apart: three readings, and a step down is in the mean after ten seconds
  PowerMean slow;
  for (uint64_t s = 0; s <= 60; s += 5) slow.add(s * 1000, s < 40 ? 27000 : 9000);
  CHECK(slow.mean(40000, n) == 21000 && n == 3);
  CHECK(slow.mean(60000, n) == 9000 && n == 3);
}

int main()
{
  spikes();
  rises();
  broken();
  rules();
  words();
  power();
  std::printf("battery_heat_host: %d checks, %d failures\n", checks, failures);
  return failures != 0;
}
