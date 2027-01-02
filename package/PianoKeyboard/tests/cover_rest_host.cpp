// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. cover_rest_host.cpp -o /tmp/cover_rest_host && /tmp/cover_rest_host [-v]
// A resting thumb or a finger of a scroll (W-582, GitHub #49; Wn8030Piano.h RestJudge): the report's gestures 51-69 and 160, scrolls
// into and out of the bottom fifth, pointing, pressing and tapping beside a thumb, three fingers, each as the pad's reports every 8 ms,
// with the multitouch device on and off. Every case runs, so that the list of failures of an older Wn8030Piano.h can be read:
// point -I at it. -v prints each of the report's gestures as the driver's log line has it.
#include "CoverFixture.h"

#include <cmath>
#include <functional>

struct P { double x, y; };
using Path = std::function<std::optional<P>(int ms)>;   // one contact: where it is at a time, or not down

constexpr int kReportMs = 8;
constexpr double kMmX = 3199 / 94.0, kMmY = 2135 / 42.0;
static bool gVerbose = false;
static unsigned gFailed = 0, gChecks = 0;
static std::string_view gCase;
#define EXPECT(c) do { ++gChecks; if (!(c)) { ++gFailed; std::printf("FAIL %.*s, line %d: %s\n", int(gCase.size()), gCase.data(), \
  __LINE__, #c); } } while (false)

// Down from `from` to `to`, along the points at an even speed; `still` ms at the first point before it moves.
static Path along(int from, int to, std::vector<P> points, int still = 16)
{
  return [=](int ms) -> std::optional<P> {
    if (ms < from || ms >= to) return {};
    double length = 0;
    for (size_t i = 1; i < points.size(); ++i) length += std::hypot(points[i].x - points[i - 1].x, points[i].y - points[i - 1].y);
    const int span = to - kReportMs - from - still;
    double at = ms <= from + still || span <= 0 ? 0 : length * std::min(1.0, double(ms - from - still) / span);
    for (size_t i = 1; i < points.size(); ++i) {
      const P a = points[i - 1], b = points[i];
      const double leg = std::hypot(b.x - a.x, b.y - a.y);
      if (at <= leg && leg > 0) return P{a.x + (b.x - a.x) * at / leg, a.y + (b.y - a.y) * at / leg};
      at -= leg;
    }
    return points.back();
  };
}
// A contact that lies at a point and trembles by up to `mm` around it.
static Path lying(int from, int to, P at, double mm = 0)
{
  return [=](int ms) -> std::optional<P> {
    if (ms < from || ms >= to) return {};
    const double t = ms * 0.11;
    return P{at.x + mm * kMmX * std::sin(t) * 0.7, at.y + mm * kMmY * std::cos(1.7 * t) * 0.7};
  };
}
static Path beside(Path other, P offset, int from, int to, int lagMs = 0)   // another finger of the same hand
{
  return [=](int ms) -> std::optional<P> {
    if (ms < from || ms >= to) return {};
    std::optional<P> p;
    for (int t = ms - lagMs; !p && t < ms + 400; t += kReportMs) p = other(t);   // before the other is down: where it will be
    for (int t = ms - lagMs; !p && t > 0; t -= kReportMs) p = other(t);          // after it is up: where it was
    return P{p->x + offset.x, std::min(p->y + offset.y, 2135.0)};
  };
}

struct Run {
  CoverFixture cover;
  bool mt;
  int pointerX = 0, pointerY = 0, wheel = 0, pan = 0, pointerReports = 0;   // the plain pointer's
  unsigned twoFrames = 0, threeFrames = 0, starts = 0, lifts = 0, ends = 0;  // the multitouch device's frames by fingers; fingers
  double mtTravelMm = 0;   // what the fingers on the multitouch device went, up and down, of the one that went farthest
  int firstPointerMs = -1;
  std::vector<uint8_t> clicks;

  explicit Run(bool multitouch, bool resting = true) : cover(config(multitouch, resting)), mt(multitouch)
  {
    CHECK(cover.i2cRead(packet({coverState(0x23)}), 0));
  }
  static PointerConfig config(bool multitouch, bool resting)
  {
    PointerConfig c;
    c.mt = multitouch;
    c.restingThumb = resting;
    return c;
  }
  void play(const std::vector<Path> &paths, int ms, const std::function<bool(int)> &press = {})
  {
    const int base = clock_;
    for (int t = 0; t <= ms; t += kReportMs) {
      TouchReport report{kIdTouchpad, uint8_t(press && press(t) ? 1 : 0)};
      unsigned n = 0;
      for (size_t i = 0; i < paths.size(); ++i) {
        auto p = paths[i](t);
        const bool down = p.has_value();
        if (!down && t) p = paths[i](t - kReportMs);   // the report after the last one says that it lifted
        if (!p) continue;
        uint8_t *slot = report.data() + 2 + 8 * n++;
        slot[0] = down ? 7 : 4;
        slot[1] = uint8_t(i + 1);
        putLe16(slot + 4, uint16_t(std::lround(p->x)));
        putLe16(slot + 6, uint16_t(std::lround(p->y)));
      }
      report.back() = uint8_t(n);
      CHECK(cover.i2cRead(packet({report}), uint64_t(base + t)));
      take(t);
    }
    clock_ = base + ms + 400;
  }

  void take(int t)
  {
    for (; reports_ < cover.pointer.size(); ++reports_) {
      const PointerReport &r = cover.pointer[reports_];
      const int x = int16_t(le16(r.data() + 1)), y = int16_t(le16(r.data() + 3));
      pointerX += x;
      pointerY += y;
      if ((x || y) && firstPointerMs < 0) firstPointerMs = t;
      pointerReports += x || y;
      wheel += int8_t(r[5]);
      pan += int8_t(r[6]);
      if (r[0] && r[0] != buttons_) clicks.push_back(r[0]);
      buttons_ = r[0];
    }
    for (; frames_ < cover.mt.size(); ++frames_)
      for (unsigned i = 0; i < cover.mt[frames_].frameCount; ++i) {
        const CoverMtFrame &f = cover.mt[frames_].frames[i];
        unsigned down = 0;
        double farthest = 0;
        for (unsigned j = 0; j < f.n; ++j) {
          const auto &c = f.f[j];
          starts += c.state == pianotouch::kMtStateStart;
          lifts += c.state == pianotouch::kMtStateLift;
          if (c.state != pianotouch::kMtStateStart && c.state != pianotouch::kMtStateTouching) continue;
          ++down;
          if (c.state == pianotouch::kMtStateTouching)
            farthest = std::max(farthest, std::abs(c.y - lastY_[c.id]) * 42.0 / (pianotouch::kMtMaxY - pianotouch::kMtMinY));
          lastY_[c.id] = c.y;
        }
        mtTravelMm += farthest;
        twoFrames += down == 2;
        threeFrames += down == 3;
        ends += !f.n;
      }
  }
 private:
  size_t reports_ = 0, frames_ = 0;
  uint8_t buttons_ = 0;
  int clock_ = 1000;
  int32_t lastY_[16] = {};
};

// One scroll, whole: no pointer, one gesture that ends once, and all of the way but what the decision takes.
static void expectScroll(const Run &r, double wayMm, double lostMm)
{
  EXPECT(r.pointerReports == 0);
  EXPECT(r.clicks.empty());
  if (r.mt) {
    EXPECT(r.starts == 2 && r.lifts == 2 && r.ends == 1);
    EXPECT(r.mtTravelMm >= wayMm - lostMm);
    EXPECT(r.wheel == 0 && r.pan == 0);
  } else {
    EXPECT(r.wheel != 0);
  }
}

// The report's log lines: the time, where the counted fingers began and ended, their way in X counts. `mean`: the way fits an end with
// both fingers down (their mean), not with the upper one alone. Where the lower finger was is not in the log: at Y 1800 here.
struct Logged { int number, ms; P from, to; int travel; bool mean; std::vector<P> turns; };
static const Logged kLogged[] = {
  {51, 275, {1073, 1156}, {903, 846}, 497, true, {}},   {52, 187, {1083, 1218}, {834, 1093}, 748, true, {}},
  {53, 192, {1128, 1138}, {1082, 587}, 780, true, {}},  {55, 429, {1143, 1114}, {1233, 401}, 544, false, {}},
  {56, 376, {1192, 1256}, {1385, 141}, 883, false, {}}, {61, 288, {1188, 1034}, {1329, 240}, 626, false, {}},
  {63, 500, {1236, 942}, {1389, 59}, 692, false, {}},   {65, 225, {1207, 1213}, {1461, 92}, 874, false, {}},
  {69, 281, {1111, 1326}, {1178, 451}, 1051, true, {}},
  {160, 1425, {1346, 1159}, {1406, 1210}, 1868, true, {{1360, 150}, {1370, 1100}, {1380, 571}}},   // up and down again: 1868 counts of way
};

static void testReportedGestures()
{
  constexpr double kLowY = 1800;
  for (const Logged &g : kLogged) {
    const P offset{330, kLowY - g.from.y};   // 10 mm to the right
    P end = g.to;
    if (g.mean) end = {g.to.x - offset.x / 2, g.to.y - offset.y / 2};
    std::vector<P> points{g.from};
    points.insert(points.end(), g.turns.begin(), g.turns.end());
    points.push_back(end);
    double way = 0;
    for (size_t i = 1; i < points.size(); ++i) way += std::abs(points[i].y - points[i - 1].y) / kMmY;
    for (const bool mt : {true, false})
      for (const int stagger : {0, 8, 24, 48, -8, -24, -48})   // the lower finger lands after the upper one, or before
        for (const int lag : {0, 8, 16}) {                     // and follows its movement
          const int first = std::max(0, -stagger), start = 100;
          Run r(mt);
          const Path upper = along(start + first, start + first + g.ms, points, 16 + std::abs(stagger));
          const int lowFrom = start + first + stagger, lowTo = start + first + g.ms - (g.mean ? 0 : kReportMs);
          r.play({upper, beside(upper, offset, lowFrom, lowTo, lag)}, start + first + g.ms + 100);
          const double speed = way / (g.ms - 24 - std::abs(stagger));   // mm in a millisecond
          expectScroll(r, way, 2.0 + speed * (3 * kReportMs + lag));   // the decision's 1.5 mm, the lag, the reports' steps
          if (gVerbose && mt && !stagger && !lag) {
            const Gesture &l = r.cover.gestures.back();
            std::printf("gesture %d: %u fingers, %u ms, (%d,%d) -> (%d,%d), travel %u (the report: %d), %u moves%s; %.1f of %.1f mm "
                        "scrolled\n", g.number, l.most, l.ms, l.x0, l.y0, l.x1, l.y1, l.travel, g.travel, l.moves,
                        l.rested ? ", a resting thumb left out" : "", r.mtTravelMm, way);
          }
        }
  }
}

static void testScrollsAndTheZone()
{
  for (const bool mt : {true, false}) {
    for (const double ms : {200, 400, 1200}) {
      const int to = 100 + int(ms);
      {   // down into the bottom fifth: the lower finger from 900 to 1950, the upper one stays above
        Run r(mt);
        const Path upper = along(100, to, {{1500, 400}, {1500, 1450}});
        r.play({upper, beside(upper, {300, 500}, 100, to)}, to + 100);
        expectScroll(r, 1050 / kMmY, 0.5);
      }
      {   // on until both are in it
        Run r(mt);
        const Path upper = along(100, to, {{1500, 400}, {1500, 1900}});
        r.play({upper, beside(upper, {300, 200}, 100, to)}, to + 100);
        expectScroll(r, 1500 / kMmY, 0.5);
      }
      {   // up out of it, the lower finger from 1850
        Run r(mt);
        const Path upper = along(100, to, {{1500, 1300}, {1500, 300}});
        r.play({upper, beside(upper, {300, 550}, 100, to)}, to + 100);
        expectScroll(r, 1000 / kMmY, 3.5);
      }
      {   // both from within it
        Run r(mt);
        const Path upper = along(100, to, {{1500, 1750}, {1500, 300}});
        r.play({upper, beside(upper, {300, 200}, 100, to)}, to + 100);
        expectScroll(r, 1450 / kMmY, 0.5);
      }
      {   // from it, down and up again without a lift
        Run r(mt);
        const Path upper = along(100, to, {{1500, 1300}, {1500, 300}, {1500, 1350}, {1500, 800}});
        r.play({upper, beside(upper, {300, 550}, 100, to)}, to + 100);
        expectScroll(r, 2600 / kMmY, 3.5 * (ms < 400 ? 2 : 1));
      }
    }
    {   // both lie for a second first, then scroll: nothing was decided while they lay
      Run r(mt);
      const Path upper = along(100, 1500, {{1500, 1300}, {1500, 300}}, 1000);
      r.play({upper, beside(upper, {300, 550}, 100, 1500)}, 1600);
      expectScroll(r, 1000 / kMmY, 3.0);
    }
  }
}

// One finger points while a thumb lies in the bottom fifth, still or trembling by half a millimetre.
static void testPointingBesideThumb()
{
  const P thumb{1600, 1900};
  for (const bool mt : {true, false})
    for (const double tremble : {0.0, 0.5}) {
      const auto pointer = [&](const Run &r) {
        EXPECT(r.starts == 0 && r.wheel == 0 && r.pan == 0 && r.clicks.empty());
      };
      {   // the thumb was there before: the pointer has every count, stroke after stroke, short ones too
        Run r(mt);
        r.play({lying(0, 3000, thumb, tremble), along(300, 600, {{1400, 900}, {1900, 700}}), along(900, 1200, {{1400, 900}, {1434, 900}}),
                along(1400, 2000, {{1200, 1000}, {1800, 1000}})}, 2400);
        pointer(r);
        EXPECT(std::abs(r.pointerX - (500 + 34 + 600)) <= (tremble > 0 ? 40 : 3));   // the thumb alone trembles too, as one finger does
        EXPECT(r.firstPointerMs <= (tremble > 0 ? 400 : 330));
      }
      {   // both came down together: the pointer starts when it is decided, and does not make up for it
        Run r(mt);
        r.play({lying(100, 1000, thumb, tremble), along(100, 400, {{1400, 900}, {2000, 900}})}, 399);
        pointer(r);
        EXPECT(r.pointerX > 600 - 4.5 * kMmX && r.pointerX <= 600);
      }
      {   // together and slowly, 3 mm in 300 ms: 0.1 s after the first 1.5 mm, not never
        Run r(mt);
        r.play({lying(100, 1000, thumb, tremble), along(100, 400, {{1400, 900}, {1400 + 3 * kMmX, 900}})}, 399);
        pointer(r);
        EXPECT(r.pointerX > 0.3 * kMmX && r.pointerX <= 1.6 * kMmX);
      }
      {   // the thumb comes down while the finger is under way: no stop
        Run r(mt);
        r.play({lying(300, 1000, thumb, tremble), along(100, 700, {{1000, 900}, {2000, 900}})}, 699);
        pointer(r);
        EXPECT(std::abs(r.pointerX - 1000) <= 3);
      }
      {   // decided, the thumb is dragged along with the hand: it stays a thumb
        Run r(mt);
        r.play({along(100, 900, {{1600, 1900}, {1600, 1900}, {1500, 1650}}, 400), along(300, 900, {{1400, 900}, {1700, 900}, {1600, 600}}, 0)},
               899);
        EXPECT(r.starts == 0 && r.wheel == 0 && r.clicks.empty() && r.pointerReports > 50);
      }
    }
}

static void testPressesAndTaps()
{
  const P thumb{1600, 1900}, finger{1500, 900};
  const auto pressed = [](int from, int to) { return [=](int t) { return t >= from && t < to; }; };
  using Clicks = std::vector<uint8_t>;
  for (const bool mt : {true, false}) {
    for (const double tremble : {0.0, 0.5})
      for (const int thumbFrom : {0, 200, 260}) {   // long before the finger, with it, after it
        Run r(mt);
        r.play({lying(thumbFrom, 900, thumb, tremble), lying(200, 800, finger, tremble / 2)}, 1000, pressed(400, 600));
        EXPECT((r.clicks == Clicks{1}));
        EXPECT(r.cover.gestures.size() && r.starts == 0);
      }
    {   // a drag with the finger beside the thumb: the button stays left, the pointer goes
      Run r(mt);
      r.play({lying(200, 900, thumb), along(200, 800, {{1500, 900}, {2100, 900}}, 250)}, 1000, pressed(400, 780));
      EXPECT((r.clicks == Clicks{1}) && r.pointerX > 400 && r.starts == 0);
    }
    {   // the thumb itself presses, a finger drags
      Run r(mt);
      r.play({lying(100, 900, thumb), along(400, 800, {{1500, 900}, {2100, 900}}, 50)}, 1000, pressed(200, 780));
      EXPECT((r.clicks == Clicks{1}) && r.pointerX > 500 && r.starts == 0);
    }
    for (const P second : {P{2100, 950}, P{2100, 1690}}) {   // two fingers above the zone: the right button
      Run r(mt);
      r.play({lying(100, 800, {1500, 900}), lying(110, 800, second)}, 900, pressed(300, 500));
      EXPECT((r.clicks == Clicks{2}));
    }
    {   // two fingers in it
      Run r(mt);
      r.play({lying(100, 800, {1500, 1900}), lying(110, 800, {2000, 1950})}, 900, pressed(300, 500));
      EXPECT((r.clicks == Clicks{2}));
    }
    {   // two fingers that scrolled into it, then press
      Run r(mt);
      const Path upper = along(100, 900, {{1500, 700}, {1500, 1450}, {1500, 1450.5}}, 0);
      r.play({upper, beside(upper, {400, 450}, 100, 900)}, 1000, pressed(892, 900));
      EXPECT((r.clicks == Clicks{2}));
    }
    {   // a tap beside the thumb: one left click; with two fingers: one right click, no pointer
      Run r(mt);
      r.play({lying(0, 900, thumb), lying(300, 380, finger)}, 1000);
      EXPECT((r.clicks == Clicks{1}) && r.pointerReports == 0);
      Run s(mt);
      s.play({lying(100, 180, {1500, 900}), lying(108, 180, {1900, 1000})}, 300);
      if (mt) EXPECT(s.clicks.empty() && s.ends == 1);   // the multitouch device's pulse
      else EXPECT((s.clicks == Clicks{2}));
      EXPECT(s.pointerReports == 0);
    }
    {   // the switch: no thumb is looked for
      Run r(mt, false);
      r.play({lying(0, 900, thumb), lying(200, 800, finger)}, 1000, pressed(400, 600));
      EXPECT((r.clicks == Clicks{2}));
    }
  }
}

static void testThreeFingersAndLater()
{
  for (const bool mt : {true, false}) {
    for (const double low : {1750.0, 1950.0})
      for (const int late : {0, 8})   // the low finger with the others, or a report later: then the other two are under way for 1.5 mm
      for (const int more : {0, 1}) {   // a swipe up with one finger in the zone, with two
        Run r(mt);
        const Path middle = along(100, 400, {{1500, 1300}, {1500, 500}});
        r.play({middle, beside(middle, {400, low - 1300}, 100 + late, 400), beside(middle, {-400, more ? 430.0 : 100.0}, 100, 400)}, 500);
        EXPECT(r.pointerReports == 0);
        if (mt) EXPECT(r.starts == 3 && r.lifts == 3 && r.ends == 1 && r.threeFrames > 20 && r.twoFrames <= (late ? 5 : 0));
        EXPECT(r.cover.gestures.back().most == 3 && r.cover.gestures.back().swipe == Swipe::up);
      }
    {   // a swipe down into the zone keeps its three fingers
      Run r(mt);
      const Path middle = along(100, 400, {{1500, 600}, {1500, 1500}});
      r.play({middle, beside(middle, {400, 450}, 100, 400), beside(middle, {-400, 100}, 100, 400)}, 500);
      EXPECT(r.pointerReports == 0 && r.cover.gestures.back().swipe == Swipe::down);
      if (mt) EXPECT(r.starts == 3 && r.ends == 1 && r.twoFrames == 0);
    }
    {   // two fingers scroll beside a thumb: two fingers
      Run r(mt);
      const Path upper = along(300, 700, {{1500, 1200}, {1500, 300}});
      r.play({lying(0, 900, {900, 1900}, 0.5), upper, beside(upper, {400, 100}, 300, 700)}, 690);
      if (mt) EXPECT(r.starts == 2 && r.threeFrames == 0 && r.twoFrames > 40);
      else EXPECT(r.wheel != 0);
      EXPECT(r.cover.gestures.size() <= 1);
    }
    {   // a thumb left alone goes up as a finger: it is one, and scrolls with the next
      Run r(mt);
      const Path low = along(0, 1500, {{1600, 1900}, {1600, 1200}, {1600, 300}}, 700);
      r.play({low, along(200, 500, {{1400, 900}, {1900, 900}}), beside(low, {-400, 0}, 1100, 1500)}, 1600);
      if (mt) EXPECT(r.starts == 2 && r.ends == 1 && r.mtTravelMm > 5);
      else EXPECT(r.wheel != 0);
      EXPECT(r.pointerX > 400);
    }
    {   // the touch after a scroll is an ordinary one
      Run r(mt);
      const Path upper = along(100, 400, {{1500, 1300}, {1500, 300}});
      r.play({upper, beside(upper, {300, 550}, 100, 400)}, 500);
      EXPECT(r.pointerReports == 0);
      r.play({along(0, 200, {{1000, 1000}, {1500, 1000}})}, 300);
      EXPECT(std::abs(r.pointerX - 500) <= 3);
    }
  }
}

// W-618: a tap, and the same finger down again within 0.3 s, as in the report (137 to 266 ms from the click to the next movement).
static void testDragAfterTap()
{
  const P at{1500, 900};
  using Clicks = std::vector<uint8_t>;
  const auto held = [](const Run &r) { return r.cover.pointer.size() && r.cover.pointer.back()[0] == 1; };
  for (const bool mt : {true, false}) {
    for (const int gap : {64, 130, 250}) {
      const int down = 160 + gap;
      const Path drag = along(down, down + 600, {at, {2300, 900}});
      for (const int until : {down + 560, down + 700}) {
        Run r(mt);
        r.play({lying(100, 160, at), drag}, until);
        EXPECT((r.clicks == Clicks{1, 1}));                 // the tap's click, then the drag's press
        EXPECT(held(r) == (until < down + 600));            // held until the finger lifts
        EXPECT(r.starts == 0 && r.wheel == 0 && r.pan == 0);
        unsigned loose = 0;                                 // the pointer does not leave the place before the button is down
        for (const PointerReport &p : r.cover.pointer) loose += !p[0] && (le16(p.data() + 1) || le16(p.data() + 3));
        EXPECT(loose == 0);
        if (until > down + 600) {
          EXPECT(r.pointerX > 800 - 6 * kMmX && r.pointerX <= 800);
          EXPECT(r.cover.gestures.back().dragged && !r.cover.gestures.back().tap);
        }
      }
      {   // it lies still after the tap: the button is down all the same, as in a press
        Run r(mt);
        r.play({lying(100, 160, at), lying(down, down + 600, at)}, down + 560);
        EXPECT((r.clicks == Clicks{1, 1}) && held(r) && r.pointerReports == 0);
      }
      {   // a second tap: two clicks; and the next touch drags what the two have selected
        Run r(mt);
        r.play({lying(100, 160, at), lying(down, down + 60, at)}, down + 300);
        EXPECT((r.clicks == Clicks{1, 1}) && !held(r) && !r.cover.gestures.back().dragged);
        Run s(mt);
        s.play({lying(100, 160, at), lying(down, down + 60, at), along(down + 200, down + 600, {at, {2000, 900}})}, down + 560);
        EXPECT((s.clicks == Clicks{1, 1, 1}) && held(s));
      }
      for (const int late : {0, 8, 48}) {   // two fingers: a scroll, whichever comes first
        Run r(mt);
        const Path upper = along(down, down + 400, {{1500, 1300}, {1500, 300}}, 64);
        r.play({lying(100, 160, {1500, 1300}), upper, beside(upper, {300, 550}, down + late, down + 400)}, down + 500);
        EXPECT((r.clicks == Clicks{1}) && r.pointerReports == 0);
        EXPECT(mt ? r.starts == 2 && r.ends == 1 : r.wheel != 0);
      }
      {   // the thumb lies there all the time
        Run r(mt);
        r.play({lying(0, 1500, {1600, 1900}), lying(100, 160, at), drag}, down + 560);
        EXPECT((r.clicks == Clicks{1, 1}) && held(r) && r.pointerX > 500 && r.starts == 0);
      }
    }
    const auto free = [&](const std::vector<Path> &paths, int ms, const Clicks &clicks) {   // the pointer moves without a button
      Run r(mt);
      r.play(paths, ms);
      EXPECT(r.clicks == clicks && !held(r) && r.pointerReports > 10);
    };
    free({lying(100, 160, at), along(480, 900, {at, {2300, 900}})}, 860, {1});                     // later
    free({lying(100, 160, at), along(290, 700, {{2100, 900}, {2900, 900}})}, 660, {1});            // elsewhere
    free({lying(100, 400, at), along(530, 900, {at, {2300, 900}})}, 860, {});                      // after no tap
    free({lying(100, 160, at), along(290, 600, {at, {1900, 900}}), along(700, 1000, {at, {1900, 900}})}, 960, {1, 1});   // after a drag
    {   // the pad pressed during it is the press, and its end
      Run r(mt);
      r.play({lying(100, 160, at), along(290, 900, {at, {2300, 900}}, 200)}, 860, [](int t) { return t >= 320 && t < 700; });
      EXPECT((r.clicks == Clicks{1, 1}) && !held(r) && !r.cover.gestures.back().dragged);
    }
  }
}

// W-618, GitHub #49: about when the second finger of a scroll lands, the pad sends one report without a contact. The first finger had been
// down for `ms`, still; the next report came `gap` ms after the empty one. `to`: where the scroll's log line begins, which is the mean of
// both fingers, the second finger alone (the first one lies in the bottom fifth), or the first one, back before the second.
enum class Begins { mean, second, first };
struct Dropped { int ms, gap; P at, to; Begins begins; };
static const Dropped kDropped[] = {
  {89, 5, {1156, 1760}, {1433, 1368}, Begins::second}, {28, 9, {1644, 123}, {1373, 613}, Begins::mean},
  {102, 5, {898, 2135}, {1267, 1261}, Begins::second}, {107, 10, {2044, 974}, {1850, 1148}, Begins::mean},
  {66, 6, {2035, 989}, {1807, 1231}, Begins::mean},    {57, 11, {1993, 1049}, {1994, 1039}, Begins::first},
  {29, 10, {1584, 1561}, {1815, 1173}, Begins::mean},  {144, 5, {1352, 1933}, {1828, 1051}, Begins::second},
  {91, 5, {1880, 1114}, {1878, 1074}, Begins::first},  {42, 10, {1805, 366}, {1620, 852}, Begins::mean},
  {28, 9, {577, 987}, {823, 1269}, Begins::mean},      // ours, 2026-11-12
  {57, 4, {2035, 989}, {1807, 1231}, Begins::mean},
  {36, 4, {957, 1813}, {1081, 827}, Begins::second},   // a second user on v1.3.11, before the wait (W-661)
  {47, 5, {925, 1198}, {922, 1031}, Begins::mean},     {29, 4, {1117, 1258}, {1096, 1186}, Begins::mean},
  {43, 5, {1580, 2135}, {1931, 1288}, Begins::second},  // the lower finger on the very edge, left out as a thumb at first (GitHub #49)
};
// What the empty report may say; the logs so far do not tell: nothing at all, no contact but the flags left, one contact that lifted.
static const TouchReport kEmpty[] = {kLift, contacts(0, 0, {{1, 1500, 900}}), contacts(0, 1, {{1, 1500, 900, 4}})};

struct Hand {   // reports at the times the test says, and the driver's wait between them
  Run r;
  uint64_t ms = 2000;
  explicit Hand(bool mt) : r(mt) {}
  void at(uint64_t t, const TouchReport &report)
  {
    wait(t);
    CHECK(r.cover.i2cRead(packet({report}), t));
    r.take(int(t));
  }
  void wait(uint64_t until)
  {
    for (; ms < until; ++ms) r.cover.tick(ms);
    r.take(int(until));
  }
};
static Finger finger(int id, P p) { return {uint8_t(id), uint16_t(std::lround(p.x)), uint16_t(std::lround(p.y))}; }

static void testSecondFingerLands()
{
  for (const bool mt : {true, false})
    for (const Dropped &d : kDropped)
      for (const TouchReport &empty : kEmpty)
        for (const bool renumbered : {false, true}) {
          Hand h(mt);
          const int a = renumbered ? 3 : 1, b = 2;
          const P second = d.begins == Begins::mean ? P{2 * d.to.x - d.at.x, 2 * d.to.y - d.at.y}
                           : d.begins == Begins::second ? d.to : P{d.at.x + 400, d.at.y - 200};
          const uint64_t start = h.ms, gone = start + uint64_t(d.ms), back = gone + uint64_t(d.gap);
          h.at(start, contacts(0, 1, {finger(1, d.at)}));
          h.at(start + uint64_t(d.ms) / 2, contacts(0, 1, {finger(1, d.at)}));
          h.at(gone, empty);
          EXPECT(h.r.cover.pointer.empty());
          uint64_t t = back;
          if (d.begins == Begins::first) {
            h.at(t, contacts(0, 1, {finger(a, d.to)}));
            t += 8;
          }
          const P first = d.begins == Begins::first ? d.to : d.at;
          for (int i = 0; i < 50; ++i, t += 8) {   // 10 mm up or down, and it lifts
            const double way = (first.y > 900 ? -1 : 1) * std::max(0, i - 2) * 10 * kMmY / 47;
            h.at(t, contacts(0, 2, {finger(a, {first.x, first.y + way}), finger(b, {second.x, second.y + way})}));
          }
          h.at(t, kLift);
          h.wait(t + 100);
          EXPECT(h.r.clicks.empty());
          // Landing 0.1 s after the first, a finger beside one in the bottom fifth points for up to 1.5 mm, as before (W-582).
          EXPECT(d.begins == Begins::second ? std::abs(h.r.pointerY) * 1.5 / kMmY <= 1.9 : h.r.pointerReports == 0);
          if (mt) EXPECT(h.r.starts == 2 && h.r.lifts == 2 && h.r.ends == 1 && h.r.mtTravelMm > 8);
          else EXPECT(h.r.wheel != 0);
          EXPECT(h.r.cover.gestures.size() == 1);   // one touch, from the first finger on
          const Gesture &g = h.r.cover.gestures.back();
          EXPECT(g.most == 2 && !g.tap && g.gaps == 1 && g.gapMs == uint32_t(d.gap) && g.ms == uint32_t(t - start));
          EXPECT(g.gapCount == empty.back() && g.gapFlags[0] == empty[2]);
        }
}

static void testTapsWithTheWait()
{
  const P at{1500, 900};
  using Clicks = std::vector<uint8_t>;
  const auto one = [](P p, int id = 1) { return contacts(0, 1, {finger(id, p)}); };
  const auto two = [](P p, int id = 1) { return contacts(0, 2, {finger(id, p), finger(id + 1, {p.x + 500, p.y - 100})}); };
  for (const bool mt : {true, false}) {
    for (const int ms : {29, 57, 66, 89, 102, 107, 144, 200, 220}) {   // an ordinary tap: one click, two scans after the lift
      Hand h(mt);
      h.at(2000, one(at));
      h.at(2000 + uint64_t(ms), kLift);
      h.wait(2000 + uint64_t(ms) + kLiftWaitMs);
      EXPECT(h.r.clicks.empty());
      h.wait(2000 + uint64_t(ms) + kLiftWaitMs + 1);
      EXPECT((h.r.clicks == Clicks{1}) && h.r.cover.pointer.size() == 2 && h.r.cover.pointer.back()[0] == 0);
      const Gesture &g = h.r.cover.gestures.back();
      EXPECT(g.tap == 1 && g.ms == uint32_t(ms) && !g.gaps);
    }
    for (const int gap : {16, 24, 50, 130, 250}) {   // a double tap: two clicks
      Hand h(mt);
      h.at(2000, one(at));
      h.at(2060, kLift);
      h.at(2060 + uint64_t(gap), one({1510, 905}));
      h.at(2120 + uint64_t(gap), kLift);
      h.wait(2400 + uint64_t(gap));
      EXPECT((h.r.clicks == Clicks{1, 1}) && h.r.pointerReports == 0 && h.r.cover.gestures.size() == 2);
    }
    for (const int id : {1, 2})   // two fingers in turn, the second one down within the wait: both tapped, and the pointer stays
      for (const int gap : {4, 11, 15}) {
        Hand h(mt);
        h.at(2000, one(at));
        h.at(2060, kLift);
        h.at(2060 + uint64_t(gap), one({2000, 900}, id));
        h.at(2068 + uint64_t(gap), one({2000, 900}, id));
        h.at(2120 + uint64_t(gap), kLift);
        h.wait(2400);
        EXPECT((h.r.clicks == Clicks{1, 1}) && h.r.pointerReports == 0 && h.r.cover.gestures.size() == 2);
        EXPECT(h.r.cover.gestures[0].tap == 1 && h.r.cover.gestures[0].ms == 60);
      }
    {   // a real quick tap 30 ms before a scroll: the click, and the scroll
      Hand h(mt);
      h.at(2000, one(at));
      h.at(2050, kLift);
      for (int i = 0; i < 40; ++i) h.at(2080 + 8 * uint64_t(i), two({1500, 900 + 12.0 * i}));
      h.at(2400, kLift);
      h.wait(2500);
      EXPECT((h.r.clicks == Clicks{1}) && h.r.pointerReports == 0 && h.r.cover.gestures.size() == 2);
      EXPECT(h.r.cover.gestures[0].tap == 1 && !h.r.cover.gestures[1].gaps);
      EXPECT(mt ? h.r.starts == 2 && h.r.ends == 1 : h.r.wheel != 0);
    }
    for (const int id : {1, 3}) {   // a two-finger tap that lands in turn: the right click, once
      Hand h(mt);
      h.at(2000, one(at));
      h.at(2040, kLift);
      h.at(2048, two(at, id));
      h.at(2120, kLift);
      h.wait(2200);
      if (mt) EXPECT(h.r.clicks.empty() && h.r.starts == 2 && h.r.ends == 1 && h.r.cover.mt.back().frames[0].button == 1);
      else EXPECT((h.r.clicks == Clicks{2}));
      EXPECT(h.r.cover.gestures.size() == 1 && h.r.cover.gestures[0].tap == 2 && h.r.cover.gestures[0].ms == 120);
    }
    {   // the empty report when the third finger lands: one touch of three, no right click
      Hand h(mt);
      h.at(2000, two(at));
      h.at(2060, kLift);
      for (int i = 0; i < 40; ++i) {
        const P p{1500, 1300 - 15.0 * i};
        h.at(2068 + 8 * uint64_t(i), contacts(0, 3, {finger(1, p), finger(2, {p.x + 500, p.y - 100}), finger(3, {p.x - 500, p.y})}));
      }
      h.at(2400, kLift);
      h.wait(2500);
      EXPECT(h.r.clicks.empty() && h.r.pointerReports == 0 && h.r.cover.gestures.size() == 1);
      EXPECT(h.r.cover.gestures[0].most == 3 && h.r.cover.gestures[0].swipe == Swipe::up);
      if (mt) EXPECT(h.r.starts == 3 && h.r.ends == 1);
    }
    for (const int id : {1, 2}) {   // in the touch after a tap: still a drag when it stays one finger, a scroll when it becomes two
      Hand h(mt), s(mt);
      for (Hand *x : {&h, &s}) {
        x->at(2000, one(at));
        x->at(2060, kLift);
        x->at(2200, one(at));
        x->at(2230, kLift);
        x->at(2238, x == &h ? one(at, id) : two(at, id));
        for (int i = 1; i < 60; ++i) {
          const P p{1500, 900 + 10.0 * i};
          x->at(2238 + 8 * uint64_t(i), x == &h ? one(p, id) : two(p, id));
        }
      }
      EXPECT((h.r.clicks == Clicks{1, 1}) && h.r.cover.pointer.back()[0] == 1 && h.r.pointerY > 200);
      EXPECT((s.r.clicks == Clicks{1}) && s.r.pointerReports == 0);
      h.at(2800, kLift);
      EXPECT(h.r.cover.pointer.back()[0] == 0);
    }
  }
}

int main(int argc, char **argv)
{
  gVerbose = argc > 1 && std::string_view(argv[1]) == "-v";
  const auto run = [](std::string_view name, void (*test)()) {
    const unsigned failed = gFailed, checks = gChecks;
    gCase = name;
    test();
    std::printf("%s %.*s: %u of %u checks\n", gFailed == failed ? "ok  " : "FAIL", int(name.size()), name.data(),
                gChecks - checks - (gFailed - failed), gChecks - checks);
  };
  run("the report's gestures", testReportedGestures);
  run("scrolls into and out of the bottom fifth", testScrollsAndTheZone);
  run("pointing beside a thumb", testPointingBesideThumb);
  run("presses and taps", testPressesAndTaps);
  run("three fingers, and what comes later", testThreeFingersAndLater);
  run("a drag after a tap", testDragAfterTap);
  run("the second finger lands: a report without a contact", testSecondFingerLands);
  run("taps, and the wait for their lift", testTapsWithTheWait);
  std::printf("cover_rest_host: %u failure(s)\n", gFailed);
  return gFailed != 0;
}
