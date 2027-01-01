// SPDX-License-Identifier: BSD-2-Clause-Patent
// The battery's temperature from every sensor that has one (W-578; docs/drivers/charging-policy.md 36.4). No I/O, no clock of its own.
//
// Sources: the two packs' gauges, the PMIC's battery thermistor on the board, the charger firmware's own 0x202a. Stock decides from the
// packs alone: the hotter one, and below 18 degC the colder one (mca_strategy_fg_comp.ko, strategy_fg_get_parallel_temp, cool_threshold
// 180). So do the rows here. The board's thermistor sits beside the charger: it read up to 9.6 degC above both packs at 10 A (tablet 2,
// 2027-01-01). It is the witness for a pack that cannot be right, and the guard when no pack is left. Beside packs that count it says how
// warm the cells are at least, 12 degC under its own reading; more than 20 degC above both of them, it counts as it reads.
//
// One reading is never a decision. The gauges measure once a second and give that value as it is, the board's sensor is one conversion
// a round, and nothing between them and here filters. The value in force is the median of the readings of the last 3.5 s, three at least:
//   - 3.5 s are five readings at the pump's 0.7 s: a wrong register value stands for one second and is read twice, which leaves three.
//   - three of five over a limit move the median: a real rise acts with its third reading, 1.4 s after the first.
//   - 55 degC does not wait, unless the reading came by a jump no battery can make.
#ifndef PIANO_BATTERY_HEAT_H
#define PIANO_BATTERY_HEAT_H
#include <stdint.h>

namespace pianopower {

enum HeatSource : uint8_t { kHeatPack0, kHeatPack1, kHeatBoard, kHeatFirmware, kHeatSources };
enum class HeatWhy : uint8_t {
  counts,    // plausible: a pack counts, the board and the firmware stand by
  silent,    // never read since boot
  missing,   // most of the last readings failed
  range,     // most of them outside -30..90 degC
  stuck,     // the same tenth for too long while the battery carried current
  far,       // far from the other pack and from the board, and it did not get there by warming up
  jumps,     // up and down by more than a battery can
  kinds
};

constexpr int kHeatNone = -32768;
constexpr int kHeatMin = -300, kHeatMax = 900;      // what a battery in a tablet can have, 0.1 degC
constexpr int kHeatTop = 550;                       // the hardest limit
constexpr unsigned kHeatRing = 5;
constexpr uint64_t kHeatWindowMs = 3500;            // the median's window
constexpr uint64_t kHeatGapMs = 500;                // two readings closer than this are one register value
constexpr uint64_t kHeatForgetMs = 90000;           // after a longer gap (a sleep) the source starts anew
// The same tenth for too long: 5 min with 2 A or more in a pack (any charge through the pump; recorded at 3-10 A: a pack changes within
// 50 s, the board within 76 s), 30 min from 0.75 A on, where a battery may come to a balance, never below. Six times that for the
// firmware's whole degrees.
constexpr uint64_t kHeatStuckMs = 1800000;
constexpr int kHeatBusyMa = 750, kHeatFastMa = 2000;
constexpr unsigned kHeatFast = 6;                   // how much faster the time runs from kHeatFastMa on
constexpr unsigned heatLoad(int packMa)
{
  const int ma = packMa < 0 ? -packMa : packMa;
  return ma >= kHeatFastMa ? kHeatFast : ma >= kHeatBusyMa ? 1 : 0;
}
// Between two readings a pack makes at most 5 degC plus 0.5 degC/s (recorded: 2.0 degC in 5 s when the pump stopped and started); the
// board's sensor warms faster (recorded: 7.5 degC in 46 s, 3.3 in one round).
constexpr int kHeatJump = 50, kHeatJumpPerS = 5, kHeatBoardJump = 100, kHeatBoardJumpPerS = 20;
// The packs are up to 4.9 degC apart and the board up to 13.3 above the cooler one.
constexpr int kHeatFarPack = 100, kHeatFarAbove = 100, kHeatFarBelow = 200, kHeatNear = 20;
constexpr int kHeatBoardOver = 140;                 // ... so the cells may be this much colder than the board when it guards alone,
constexpr int kHeatBoardAbove = 120;                // and the hottest cell is at most this much under it (recorded: 9.6 at 10.2 A)
constexpr int kHeatFlat = 30, kHeatMore = 30;
constexpr unsigned kHeatBack = 5;                   // good readings in a row before a source that was left out counts again
constexpr uint64_t kHeatFlipMs = 60000, kHeatLostHotMs = 300000;

// Stock knows one battery for this tablet (P81_9200mah_67w, 4620 mAh a pack); the packs of our tablets answer 4600.
inline bool heatPackKnown(int designMah) {return designMah >= 4550 && designMah <= 4650;}

inline const char *heatSourceName(unsigned i)
{
  static const char *const names[] = {"pack 0", "pack 1", "board", "firmware"};
  return i < kHeatSources ? names[i] : "?";
}
inline const char *heatWhyName(HeatWhy w)
{
  static const char *const names[] = {"ok", "-", "missing", "out-of-range", "stuck", "far-off", "jumps"};
  return w < HeatWhy::kinds ? names[unsigned(w)] : "?";
}

struct HeatTrack {
  int16_t dc[kHeatRing] = {};       // newest first; kHeatNone: no reading
  bool ranged[kHeatRing] = {};      // ... because it was outside the range
  uint64_t ms[kHeatRing] = {};
  uint8_t n = 0;
  HeatWhy why = HeatWhy::silent;
  int16_t value = kHeatNone, hot = kHeatNone, cold = kHeatNone;   // the median; while there are fewer than three the extremes
  int16_t last = kHeatNone;         // the newest good reading
  uint8_t run = 0;                  // good readings in a row
  uint64_t stillMs = 0, flipMs = 0, lostHotMs = 0;
  int8_t dir = 0;
  uint8_t flips = 0;
  int16_t lostHot = kHeatNone;      // what it read when it went away at 55 degC or more
  bool near = false;                // it has been where the others are
  int16_t over = 0, left = 0;       // left out as far too hot: the least it was above the others since, and the least it read
  uint8_t celsius = 0, celsiusRun = 0;   // a gauge that answers in 0.1 degC (its range as 0.1 K is another one)
  uint8_t said = 0, saidBack = 0;
};

struct BatteryHeat {
  HeatTrack at[kHeatSources];
  bool valid = false;               // a source is left: the battery's temperature is known
  int warm = kHeatNone, cool = kHeatNone;   // what the rows take, 0.1 degC
  int pack[2] = {kHeatNone, kHeatNone};     // each pack's own, or the stricter of what is known when its sensor is left out
  bool packs = false;               // a pack's own sensor counts

  static int median(const int16_t *v, unsigned n)
  {
    int s[kHeatRing] = {};
    for (unsigned i = 0; i < n; ++i) {
      unsigned j = i;
      for (; j && s[j - 1] > v[i]; --j) s[j] = s[j - 1];
      s[j] = v[i];
    }
    return n & 1 ? s[n / 2] : (s[n / 2 - 1] + s[n / 2]) / 2;
  }
  static int jumpOf(unsigned i, uint64_t dt)
  {
    const int s = int((dt > 20000 ? 20000 : dt) / 100);   // tenths of a second
    return i == kHeatBoard ? kHeatBoardJump + kHeatBoardJumpPerS * s / 10 : kHeatJump + kHeatJumpPerS * s / 10;
  }
  bool usable(unsigned i) const
  {
    const HeatWhy w = at[i].why;
    return w == HeatWhy::counts || w == HeatWhy::far;
  }

  // A pack's temperature word as the gauge gave it. Every gauge stock's driver knows (bq27z561 and its relatives, NFG1000, MPC7xxx and
  // MPC8011) answers 0x06 in 0.1 K. One that answers in 0.1 degC is understood once five readings fit another sensor.
  void gauge(unsigned i, bool read, uint16_t word, int packMa, uint64_t now)
  {
    HeatTrack &t = at[i];
    const int kelvin = int(word) - 2732, tenths = int16_t(word);
    const bool k = kelvin >= kHeatMin && kelvin <= kHeatMax, c = tenths >= 50 && tenths <= kHeatMax;
    if (read && t.n && now < t.ms[0] + kHeatGapMs) return;
    if (read && k) t.celsius = t.celsiusRun = 0;
    else if (read && c) {
      if (t.celsiusRun < 255) t.celsiusRun++;
      if (!t.celsius && t.celsiusRun >= kHeatRing)
        for (unsigned j = 0; j < kHeatSources; ++j)
          if (j != i && at[j].why == HeatWhy::counts && tenths <= at[j].value + 150 && tenths >= at[j].value - 150) t.celsius = 1;
    } else if (read) t.celsiusRun = 0;
    feed(i, read, read && c && t.celsius ? tenths : kelvin, heatLoad(packMa), now);
  }

  // One reading. `load` (heatLoad): the battery carries current, so its temperature has to move.
  void feed(unsigned i, bool read, int dc, unsigned load, uint64_t now)
  {
    HeatTrack &t = at[i];
    if (t.n && now < t.ms[0] + kHeatGapMs) return;
    if (t.n && now > t.ms[0] + kHeatForgetMs) {
      t.n = 0;
      t.stillMs = 0;
      t.near = false;
    }
    if (!read && t.why == HeatWhy::silent && i >= kHeatBoard) return;   // the packs have to be there
    const uint64_t since = t.n ? now - t.ms[0] : 0;
    const bool good = read && dc >= kHeatMin && dc <= kHeatMax;
    if (good && !valid && t.why == HeatWhy::missing) {   // the first that answers again when none was left: as after the start
      t.n = 0;
      t.why = HeatWhy::silent;
    }
    for (unsigned j = kHeatRing - 1; j; --j) {t.dc[j] = t.dc[j - 1]; t.ranged[j] = t.ranged[j - 1]; t.ms[j] = t.ms[j - 1];}
    t.dc[0] = int16_t(good ? dc : kHeatNone);
    t.ranged[0] = read && !good;
    t.ms[0] = now;
    if (t.n < kHeatRing) t.n++;
    t.run = good ? uint8_t(t.run < 255 ? t.run + 1 : 255) : 0;
    if (good && (dc != t.last || (!load && t.why != HeatWhy::stuck))) t.stillMs = 0;   // once stuck, only a change ends it
    else t.stillMs += since * load;
    if (good) t.last = int16_t(dc);
    settle(i, now);
  }

  void decide(uint64_t now)
  {
    for (unsigned i = 0; i < 2; ++i) judge(i);
    packs = at[0].why == HeatWhy::counts || at[1].why == HeatWhy::counts;
    valid = false;
    warm = cool = kHeatNone;
    for (unsigned i = 0; i < 2; ++i)
      if (at[i].why == HeatWhy::counts) join(at[i].hot, at[i].cold);
    // One pack alone, and it is not where the board is: no telling which of them is wrong.
    const bool lone = (at[0].why == HeatWhy::counts) != (at[1].why == HeatWhy::counts);
    for (unsigned i = kHeatBoard; i <= kHeatFirmware; ++i) {
      const HeatTrack &t = at[i];
      if (t.why != HeatWhy::counts) continue;
      if (!packs) {join(t.hot, t.cold - kHeatBoardOver); continue;}
      const int a = at[0].why == HeatWhy::counts ? at[0].value : at[1].value, b = at[1].why == HeatWhy::counts ? at[1].value : at[0].value;
      const int v = a > b ? a : b;
      const bool lies = v < t.value - kHeatFarBelow || (lone && i == kHeatBoard && v > t.value + kHeatFarAbove);
      join(lies ? t.hot : t.hot - kHeatBoardAbove, lies && lone ? t.cold : cool);
    }
    // A sensor that went away at 55 degC or more was no cool battery's.
    for (HeatTrack &t : at)
      if (t.lostHot != kHeatNone) {
        if (t.why == HeatWhy::counts || (t.why != HeatWhy::range && now > t.lostHotMs + kHeatLostHotMs)) t.lostHot = kHeatNone;
        else join(t.lostHot, t.lostHot);
      }
    for (unsigned i = 0; i < 2; ++i) pack[i] = at[i].why == HeatWhy::counts ? at[i].value : warm >= 480 ? warm : cool;
  }

  // What to say once per source and reason: false when there is nothing new.
  bool news(unsigned &source, HeatWhy &why)
  {
    for (unsigned i = 0; i < kHeatSources; ++i) {
      HeatTrack &t = at[i];
      const uint8_t bit = uint8_t(1u << unsigned(t.why));
      if (t.why == HeatWhy::silent || (t.why == HeatWhy::counts ? !t.said || t.saidBack : (t.said & bit) != 0)) continue;
      if (t.why == HeatWhy::counts) t.saidBack = 1;
      else {t.said |= bit; t.saidBack = 0;}
      source = i;
      why = t.why;
      return true;
    }
    return false;
  }

 private:
  void join(int hot, int cold)
  {
    if (!valid || hot > warm) warm = hot;
    if (!valid || cold < cool) cool = cold;
    valid = true;
  }

  // One source by itself: the median, the jumps, and whether it reads at all.
  void settle(unsigned i, uint64_t now)
  {
    HeatTrack &t = at[i];
    int16_t good[kHeatRing] = {};
    unsigned w = 0, g = 0, outside = 0;
    for (; w < t.n && (w < 3 || t.ms[0] - t.ms[w] <= kHeatWindowMs); ++w) {
      if (t.dc[w] != kHeatNone) good[g++] = t.dc[w];
      else if (t.ranged[w]) outside++;
    }
    const HeatWhy was = t.why;
    if (2 * g <= w && !(w == 2 && t.dc[0] != kHeatNone)) return leave(t, outside ? HeatWhy::range : HeatWhy::missing, now);
    const int before = t.value, value = median(good, g);
    const uint64_t dt = t.n > 1 ? t.ms[0] - t.ms[1] : 0;
    const int jump = jumpOf(i, dt);
    const bool known = t.n > 1 && before != kHeatNone && (was == HeatWhy::counts || was == HeatWhy::jumps);
    // the median itself went by more than a battery can: once may be a sensor that came right, up and down again is none
    if (known && (value > before + jump || value < before - jump)) {
      const int8_t dir = value > before ? 1 : -1;
      if (now > t.flipMs + kHeatFlipMs) t.flips = 0;
      if (t.dir && dir != t.dir && t.flips < 255) t.flips++;
      t.dir = dir;
      t.flipMs = now;
    }
    t.value = int16_t(value);
    t.hot = t.cold = t.value;
    if (g < 3)
      for (unsigned j = 0; j < g; ++j) {
        if (good[j] > t.hot) t.hot = good[j];
        if (good[j] < t.cold) t.cold = good[j];
      }
    const int newest = t.dc[0];
    if (newest != kHeatNone && newest >= kHeatTop && newest > t.hot && (!known || newest <= before + jumpOf(kHeatPack0, dt) || climbed(t))) t.hot = int16_t(newest);
    if (now > t.flipMs + kHeatFlipMs) {t.flips = 0; t.dir = 0;}
    if (t.flips >= 2) return leave(t, HeatWhy::jumps, now);
    if (t.stillMs >= (i == kHeatFirmware ? 6 : 1) * kHeatStuckMs) return leave(t, HeatWhy::stuck, now);
    if (was == HeatWhy::far) return;                             // judge() lets it back
    if (was != HeatWhy::counts && was != HeatWhy::silent && t.run < kHeatBack) return;
    t.why = HeatWhy::counts;
  }

  // The newest reading was reached step by step, none of the last three larger than a battery can make.
  static bool climbed(const HeatTrack &t)
  {
    if (t.n < 4) return false;
    for (unsigned j = 0; j < 3; ++j)
      if (t.dc[j] == kHeatNone || t.dc[j + 1] == kHeatNone || t.dc[j] > t.dc[j + 1] + jumpOf(kHeatPack0, t.ms[j] - t.ms[j + 1])) return false;
    return true;
  }

  void leave(HeatTrack &t, HeatWhy why, uint64_t now)
  {
    if (t.why == HeatWhy::counts && t.hot >= kHeatTop) {t.lostHot = t.hot; t.lostHotMs = now;}
    t.why = why;
  }

  // One pack beside its witnesses: the other pack and the board.
  void judge(unsigned i)
  {
    HeatTrack &t = at[i];
    if (!usable(i) || !t.n) return;
    const HeatTrack &o = at[1 - i], &b = at[kHeatBoard];
    const bool other = usable(1 - i) && o.n, board = b.why == HeatWhy::counts;
    if (!other || !board) {
      if (t.why == HeatWhy::far && t.run >= kHeatBack) t.why = HeatWhy::counts;   // nobody is left to say so
      return;
    }
    const int v = t.value, top = o.value > b.value ? o.value : b.value;
    const int slack = t.why == HeatWhy::far ? kHeatNear : 0;
    const bool fromPack = v > o.value + kHeatFarPack - slack || v < o.value - kHeatFarPack + slack;
    const bool fromBoard = v > b.value + kHeatFarAbove - slack || v < b.value - kHeatFarBelow + slack;
    if (!(fromPack && fromBoard)) {
      t.near = true;
      if (t.why == HeatWhy::far && t.run >= kHeatBack) t.why = HeatWhy::counts;
      return;
    }
    if (v < o.value) {t.why = HeatWhy::far; return;}             // far too cold: it can only slow charging down, and the others guard
    const int over = v - top;
    if (t.why == HeatWhy::far) {
      // It goes on warming, by itself and more than the others: that is heat.
      if (v < t.left) t.left = int16_t(v);
      if (over < t.over) t.over = int16_t(over);
      if (v >= t.left + kHeatMore && over >= t.over + kHeatMore) {t.near = true; t.why = HeatWhy::counts;}
      return;
    }
    // Far too hot. A pack that warmed up to it under our eyes is hot. One that always was there, or jumped there and stays flat, is not.
    int lo = t.dc[0], hi = t.dc[0];
    for (unsigned j = 1; j < 3 && j < t.n; ++j) {if (t.dc[j] < lo) lo = t.dc[j]; if (t.dc[j] > hi) hi = t.dc[j];}
    const bool flat = lo != kHeatNone && hi - lo <= kHeatFlat;
    const bool jumped = t.dir > 0;
    if (flat && (!t.near || jumped)) {
      t.why = HeatWhy::far;
      t.over = int16_t(over);
      t.left = int16_t(v);
      t.near = false;
    }
  }
};

// "battery-temp: warm=37.1 cool=33.0 pack0=33.0 pack1=37.1 board=46.3 firmware=- guard=packs": a sensor that is left out shows why.
template<class Print> inline void heatText(const BatteryHeat &h, Print print)
{
  const auto show = [&print](const char *name, int dc, const char *why) {
    if (dc == kHeatNone) print(" %s=-%s%s", name, *why ? ":" : "", why);
    else print(" %s=%s%d.%d%s%s", name, dc < 0 ? "-" : "", (dc < 0 ? -dc : dc) / 10, (dc < 0 ? -dc : dc) % 10, *why ? ":" : "", why);
  };
  print("%s", "battery-temp:");
  show("warm", h.valid ? h.warm : kHeatNone, "");
  show("cool", h.valid ? h.cool : kHeatNone, "");
  static const char *const names[kHeatSources] = {"pack0", "pack1", "board", "firmware"};
  for (unsigned i = 0; i < kHeatSources; ++i) {
    const HeatTrack &t = h.at[i];
    const bool counts = t.why == HeatWhy::counts;
    show(names[i], counts ? t.value : t.last, counts || t.why == HeatWhy::silent ? "" : heatWhyName(t.why));
  }
  print(" guard=%s", h.packs ? "packs" : h.valid ? "board" : "none: 5 V only, no sensor of the battery's temperature is left");
}

}  // namespace pianopower
#endif
