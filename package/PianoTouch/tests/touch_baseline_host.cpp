// SPDX-License-Identifier: BSD-2-Clause-Patent
// Where a touch is when the glass does not rest at its reference (W-646): a patch beside the finger that warmed or cooled while the
// controller idled, a reference learned under a resting hand, an offset of lines or of the whole glass, noise. How far from the
// finger the touch is (mm), how much it trembles, and when that is over, through the whole decoder (TouchMatrix.h, on packets) and the
// tracker (TouchTrack.h). The finger and the disturbances are models: no whole frame of a real finger has been recorded.
// The line in front of each row, before W-646: 26 mm to the left, 23 mm, jumps of 148 mm, for as long as it lasted.
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. touch_baseline_host.cpp -o /tmp/touch_baseline_host && /tmp/touch_baseline_host
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <random>
#include <vector>
#include "StoodOffGlass.h"
#include "TouchMatrix.h"
#include "TouchNative.h"
#include "TouchTrack.h"
#include "TouchTrackpad.h"

using namespace pianotouch;

static unsigned gChecks = 0, gFailed = 0;
#define CHECK(x) do { ++gChecks; if (!(x)) { ++gFailed; std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

namespace {
constexpr double kMmPerNode = 3200.0 / 60 * 0.074, kMmPerPx = 0.074;
using Field = std::function<double(int row, int column)>;   // what the glass adds to its resting values
struct Finger {
  double x, y, peak, spread;   // nodes; 0 is the centre of node 0
};
const Field kRest = [](int, int) { return 0.0; };
// A flat patch round (x, y), its edge one node wide.
Field patch(double x, double y, double radius, double height)
{
  return [=](int r, int c) { return height / (1 + std::exp(2 * (std::hypot(r - y, c - x) - radius))); };
}
Field both(Field a, Field b) { return [=](int r, int c) { return a(r, c) + b(r, c); }; }
Field node(int row, int column, double height) { return [=](int r, int c) { return r == row && c == column ? height : 0.0; }; }

void put16(uint8_t *p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }

struct Glass {
  std::unique_ptr<Matrix> m = std::make_unique<Matrix>();
  Tracker tr;
  std::mt19937 rng{5};
  std::normal_distribution<double> noise{0, 1};
  double sd;
  uint16_t counter = 0;
  uint64_t ms = 1000;
  explicit Glass(const Field &learned, double noiseSd = 3) : sd(0)
  {
    matrixReset(*m, MatrixConfig());
    trackerReset(tr, TrackConfig());
    for (unsigned i = 0; i < kProbeFrames + kRefFrames; ++i) feed({}, learned);
    sd = noiseSd;
  }
  void feed(const std::vector<Finger> &fingers, const Field &field)
  {
    static uint8_t p[5192];
    std::memset(p, 0, sizeof p);
    put16(p + 2, counter);
    put16(p + 28, counter++);
    p[48] = 60;
    p[49] = 40;
    p[56] = 1;
    for (int r = 0; r < 40; ++r)
      for (int c = 0; c < 60; ++c) {
        double v = 1000 + field(r, c) + sd * noise(rng);
        for (const Finger &f : fingers)
          v += f.peak * std::exp(-((c - f.x) * (c - f.x) + (r - f.y) * (r - f.y)) / (2 * f.spread * f.spread));
        put16(p + 64 + (r * 60 + c) * 2, uint32_t(std::lround(v)));
      }
    const uint32_t words = (sizeof p - 20) / 4;
    uint32_t sum = 0;
    for (uint32_t i = 0; i < words * 2; ++i) sum += uint32_t(p[20 + i * 2] | p[21 + i * 2] << 8);
    const uint16_t check = uint16_t(~sum + 1);
    put16(p + 4, check);
    put32(p + 8, words);
    put16(p + 12, uint16_t(~check));
    put32(p + 16, ~words);
    if (matrixFeed(*m, p, sizeof p) == Feed::decoded) trackerUpdate(tr, m->points, m->pointCount, ms += 8);
  }
  void rest(unsigned frames, const Field &field) { while (frames--) feed({}, field); }
  const MatrixPoint *point() const { return m->pointCount && m->points[0].strong ? &m->points[0] : nullptr; }
};

struct Result {
  double left = 0, off = 0, shake = 0;   // mm: the mean to the left, the farthest from the finger, the longest step of one frame
  unsigned missed = 0;
};
// `touches` touches of a quarter of a second, `idle` frames without a finger before each.
Result touch(Glass &g, const Field &field, double peak, double spread, unsigned idle, unsigned touches, double x0 = 30, double y0 = 20)
{
  Result out;
  unsigned n = 0;
  std::mt19937 rng(9);
  std::uniform_real_distribution<double> place(-0.5, 0.5);
  for (unsigned t = 0; t < touches; ++t) {
    g.rest(idle, field);
    const double x = x0 + place(rng), y = y0 + place(rng);
    double lx = 0, ly = 0;
    bool have = false;
    for (unsigned i = 0; i < 30; ++i) {
      g.feed({{x, y, peak, spread}}, field);
      const MatrixPoint *p = g.point();
      if (!p) { ++out.missed; continue; }
      const double px = p->x * kMmPerPx, py = p->y * kMmPerPx, dx = px - (x + 0.5) * kMmPerNode, dy = py - (y + 0.5) * kMmPerNode;
      out.left -= dx;
      ++n;
      out.off = std::max(out.off, std::hypot(dx, dy));
      if (have) out.shake = std::max(out.shake, std::hypot(px - lx, py - ly));
      lx = px;
      ly = py;
      have = true;
    }
  }
  if (n) out.left /= n;
  return out;
}
void show(const char *name, double peak, const Result &r)
{
  std::printf("    %-52s finger %4.0f: left %6.2f  off %6.2f  one frame %6.2f  missed %u\n", name, peak, r.left, r.off, r.shake, r.missed);
}

struct Case {
  const char *name;
  Field learned, now;
};
const Case kCases[] = {
  {"at rest", kRest, kRest},
  {"the whole glass +150", kRest, [](int, int) { return 150.0; }},
  {"a slope, 180 at the left", kRest, [](int, int c) { return 180.0 * (59 - c) / 59; }},
  {"lines +90 and -90 by turns", kRest, [](int r, int) { return r & 1 ? 90.0 : -90.0; }},
  {"a patch of +95 left of it", kRest, patch(25, 20, 5, 95)},
  {"a patch of +130 left of it", kRest, patch(25, 20, 5, 130)},
  {"a patch of +180 left of it", kRest, patch(23, 20, 8, 180)},
  {"a patch of +70 and one node of 110 far away", kRest, both(patch(23, 20, 8, 70), node(5, 50, 110))},
  {"learned under a small hand", patch(25, 20, 5, 300), kRest},
  {"learned under a hand over half the rows", patch(24, 20, 10, 400), kRest},
  {"learned under a forearm", [](int r, int c) { return c < 20 && r > 12 ? 350.0 : 0.0; }, kRest},
};

// After a sixth of a second without a finger: right, whatever the glass rested at.
void testAfterRest()
{
  std::printf("  20 frames without a finger before each of 12 touches, mm:\n");
  for (const double peak : {600.0, 260.0})
    for (const Case &c : kCases) {
      Glass g(c.learned);
      const Result r = touch(g, c.now, peak, peak > 300 ? 0.8 : 0.75, 20, 12);
      show(c.name, peak, r);
      CHECK(r.off <= 0.35 && r.shake <= 0.35);
      CHECK(peak < 300 || !r.missed);
    }
}

// The first touch after a pause, before any frame without a finger: the patch is there, and the touch stays at the finger.
void testFirstTouch()
{
  std::printf("  the first touch, no frame without a finger before it, mm:\n");
  for (const double radius : {5.0, 8.0})
    for (const double height : {30.0, 50.0, 70.0, 95.0}) {
      Glass g(kRest);
      const Field f = patch(30 - radius, 20, radius, height);
      const Result r = touch(g, f, 600, 0.8, 0, 1);
      char name[64];
      std::snprintf(name, sizeof name, "a patch of +%.0f, %.0f mm wide, left of it", height, 2 * radius * kMmPerNode);
      show(name, 600, r);
      CHECK(r.off <= 0.9 * kMmPerNode && r.shake <= 1.2);
      CHECK(height < 50 || g.m->raised);
    }
  Glass g(kRest);
  touch(g, kRest, 240, 0.9, 0, 4);    // a light one, a firm one (a user's log: 21 nodes), a thumb (40 nodes): none raises the glass
  touch(g, kRest, 745, 1.29, 20, 4);
  touch(g, kRest, 1000, 1.7, 20, 4);
  CHECK(!g.m->raised && g.m->signal[0] >= 60 && g.m->signal[2] == 240 && !g.m->renewed);
}

// A finger that lifts beside a raised patch: as it fades, the patch must not take the touch away with it (the jump at letting go).
void testLift()
{
  Glass g(kRest);
  const Field f = patch(25, 20, 5, 60);
  double first = 0, farthest = 0;
  for (int i = 0; i < 20; ++i) {
    g.feed({{30, 20, i < 12 ? 600.0 : 600.0 - 70 * (i - 11), 0.8}}, f);
    if (!g.m->pointCount) break;
    const double x = g.m->points[0].x * kMmPerPx;
    if (i == 11) first = x;
    if (i > 11) farthest = std::max(farthest, std::fabs(x - first));
  }
  std::printf("  a finger fades beside a patch of +60: the touch moves %.2f mm\n", farthest);
  CHECK(farthest <= 2.5);
}

// What a new reference must not take for the glass: a finger.
void testKeepsFingers()
{
  // Steady at the threshold and above: as long as it is there.
  for (const double peak : {240.0, 600.0}) {
    Glass g(kRest);
    for (int i = 0; i < 2000; ++i) g.feed({{30, 20, peak, 0.8}}, kRest);
    CHECK(g.point() && !g.m->renewed && g.tr.downs == 1);
  }
  // One that goes on fainter than the threshold, as a dry finger does as it slides: for most of a second, and again after it pressed.
  Glass g(kRest);
  for (int k = 0; k < 5; ++k) {
    for (int i = 0; i < 20; ++i) g.feed({{30, 20, 300, 0.8}}, kRest);
    for (int i = 0; i < 100; ++i) g.feed({{30, 20, 160, 0.8}}, kRest);
  }
  CHECK(g.tr.downs == 1 && trackerLive(g.tr) == 1 && !g.m->renewed);
  // The whole glass 250 lower under it (the display's rate changes): the finger's own nodes are not a reference.
  Glass h(kRest);
  const Field lower = [](int, int) { return -250.0; };
  for (int i = 0; i < 20; ++i) h.feed({{30, 20, 400, 0.8}}, kRest);
  for (int i = 0; i < 300; ++i) h.feed({{30, 20, 400, 0.8}}, lower);
  CHECK(h.tr.downs == 1 && h.point() && !h.m->renewed);
  // A thumb at the edge of the threshold, 20 nodes: a faint finger, not a patch.
  Glass t(kRest);
  for (int i = 0; i < 20; ++i) t.feed({{30, 20, 300, 2.2}}, kRest);
  for (int i = 0; i < 100; ++i) t.feed({{30, 20, 190, 2.2}}, kRest);
  CHECK(t.tr.downs == 1 && !t.m->renewed);
}

// How soon it is over, and that the glass's own patch never holds a contact that nobody makes.
void testRecovery()
{
  const auto frames = [](const Field &learned, const Field &now, unsigned most) {
    Glass g(learned);
    unsigned n = 0;
    while (!g.m->renewed && n < most) { g.feed({}, now); ++n; }
    g.rest(20, now);
    CHECK(g.m->renewed == 1 && g.m->maxDelta < 30 && !g.m->pointCount && !trackerLive(g.tr));
    return n;
  };
  const unsigned wide = frames(kRest, patch(25, 20, 5, 150), 400), hand = frames(patch(24, 20, 10, 400), kRest, 400);
  const unsigned spot = frames(kRest, node(20, 20, 150), 400);
  std::printf("  over after %u frames (a patch), %u (learned under a hand), %u (one node)\n", wide, hand, spot);
  CHECK(wide <= kRenewFrames + 1 && hand <= kRenewFrames && spot <= kRenewFaintFrames);
  // A finger lifts beside a patch that could carry its contact on below the threshold.
  Glass g(kRest);
  const Field f = node(20, 32, 160);
  for (int i = 0; i < 30; ++i) g.feed({{30, 20, 600, 0.8}}, f);
  g.rest(kRenewFaintFrames + 20, f);
  CHECK(!trackerLive(g.tr) && !g.m->pointCount && g.m->renewed == 1);
}

// The glass of W-656: the recorded nodes where they were, rows 32..39 over again where there is no recording, the rest of the high
// place (rows 20..22) made up to its recorded peaks (two; up to 17 nodes), and all of it 75 lower, which makes the deepest node as deep as recorded.
double stoodOff(int r, int c)
{
  constexpr int kTop[3][4] = {{90, 120, 130, 110}, {110, 200, 259, 130}, {110, 140, 180, 120}};
  if (r >= 20 && r < 23 && c >= 28 && c < 32) return kTop[r - 20][c - 28] - 75;
  const int i = r - kStoodOffRow, j = c - kStoodOffColumn;
  if (i >= 0 && i < kStoodOffRows && j >= 0 && j < kStoodOffColumns && kStoodOff[i][j] != kUnseen) return kStoodOff[i][j] - 75;
  return kStoodOff[9 + r % 8][c % 20] - 75;
}

// It is over a second after the last finger, whatever the fingers did before, and nobody's contact outlives it.
void testStoodOff()
{
  Glass g(kRest);
  g.feed({}, stoodOff);
  std::printf("  the recorded glass: %d high, %d deep, %u contacts, place of %u nodes, before the medians %d high\n", g.m->maxDelta, g.m->low,
              g.m->pointCount, g.m->points[0].area, g.m->high);
  CHECK(g.m->maxDelta >= 228 && g.m->maxDelta <= 277 && g.m->low <= -147 && g.m->low >= -196 && g.m->points[0].area >= 12 && g.m->pointCount == 2);
  unsigned n = 1;
  while (!g.m->renewed && n < 4000) { g.feed({}, stoodOff); ++n; }
  g.rest(20, stoodOff);
  std::printf("  over after %u frames\n", n);
  CHECK(n <= kRenewFaintFrames && g.m->renewed == 1 && g.m->maxDelta < 30 && !trackerLive(g.tr));
  // And the same when the glass goes back: what was learned is now wrong the other way round.
  g.rest(kRenewFaintFrames + 20, kRest);
  CHECK(g.m->maxDelta < 30 && !trackerLive(g.tr));
}

// A finger that lifts on that glass is gone: its contact does not go on at a place that is 100 to 200 high elsewhere.
void testNoJump()
{
  unsigned ended = 0, touches = 0;
  int leap = 0;
  for (double x = 4; x < 58; x += 5)
    for (double y = 4; y < 38; y += 4) {
      Glass g(kRest);
      for (int i = 0; i < 26; ++i) {
        const double peak = i < 20 ? 900 : 900 - 220 * (i - 19);
        g.feed(peak > 0 ? std::vector<Finger>{{x + 0.15 * i, y, peak, 0.8}} : std::vector<Finger>{}, stoodOff);
        for (const Track &k : g.tr.t)
          if (k.maxPeak > 600) leap = std::max<int>(leap, k.leap);
      }
      ++touches;
      unsigned left = 0;
      for (const Track &k : g.tr.t) left += k.maxPeak > 600;
      ended += !left;
    }
  std::printf("  %u fingers lift on it: %u contacts end with them, the longest step of one is %d px\n", touches, ended, leap);
  CHECK(leap <= 400);
  CHECK(ended * 100 >= touches * 90);
  // The recorded end of one (positions moved as a whole): it fades, one frame has no point, then there is one 592 px away, 121 high.
  struct Step {
    int x, y, peak;
  };
  const Step steps[] = {{1254, 294, 1168}, {1272, 294, 983}, {1294, 299, 743}, {1310, 307, 306}, {1359, 348, 172}, {0, 0, 0},
                        {1671, 852, 121}, {1768, 717, 121}, {1769, 717, 123}};
  const auto play = [](const Step *step, unsigned count, Tracker &tr) {
    trackerReset(tr, TrackConfig());
    int longest = 0;
    for (unsigned i = 0; i < count; ++i) {
      MatrixPoint p{};
      p.x = step[i].x;
      p.y = step[i].y;
      p.peak = step[i].peak;
      p.load = 4 * p.peak;
      p.area = p.blobPeaks = 1;
      p.strong = p.peak >= 200;
      trackerUpdate(tr, &p, step[i].peak ? 1 : 0, 1000 + 8 * i);
      for (const Track &k : tr.t) longest = std::max<int>(longest, k.leap);
    }
    return longest;
  };
  Tracker tr;
  const int longest = play(steps, 9, tr);
  std::printf("  the recorded lift: the longest step is %d px\n", longest);
  CHECK(longest < 100 && !trackerLive(tr) && tr.downs == 1);
  // Another finger that lands 600 px away in the second frame after one has lifted is another one.
  const Step two[] = {{1000, 900, 900}, {1000, 900, 900}, {1000, 900, 900}, {0, 0, 0}, {1600, 900, 900}, {1600, 900, 900}};
  CHECK(play(two, 6, tr) < 100 && tr.downs == 2);
  // And one that goes on faster than any other (300 px a frame) through two frames without a point is the same one.
  const Step fast[] = {{400, 900, 900}, {700, 900, 900}, {1000, 900, 900}, {0, 0, 0}, {0, 0, 0}, {1900, 900, 900}, {2200, 900, 900}};
  CHECK(play(fast, 7, tr) > 0 && tr.downs == 1);
}

// What it did to touch: a hand, then a finger that turned palm beside the place. Fingers after it are touches again, whether or not
// there was a second without one.
void testNotBlocked()
{
  Glass g(kRest);
  NativeRouter native;
  nativeReset(native, true);
  auto pad = std::make_unique<VirtualTrackpad>();
  TrackpadOut padOut;
  NativeOut out;
  const auto feed = [&](const std::vector<Finger> &fingers) {
    g.feed(fingers, stoodOff);
    nativeFrame(native, g.tr, 0, true, out);
    pad->frame(g.tr, 0, g.ms, true, padOut);
  };
  for (int i = 0; i < 30; ++i) feed({{29, 21.5, 900, 3.5}});   // the hand
  for (int i = 0; i < 10; ++i) feed({});                       // gone; the place stays, a palm's
  CHECK(trackerLive(g.tr));
  native.blocked = true;                                        // as after the finger that turned palm
  for (int i = 0; i < 10; ++i) feed({});
  for (int t = 0; t < 4; ++t) {
    for (int i = 0; i < 12; ++i) feed({{10, 32, 900, 0.8}});
    for (int i = 0; i < 40; ++i) feed({});
  }
  std::printf("  4 taps on it, a third of a second apart: %u touches, %u lifted\n", native.downs, native.ups);
  CHECK(!g.m->renewed && native.downs == 4 && native.ups == 4 && !native.blocked && pad->idle());
  // A hand that is there keeps every finger away until it has gone.
  Glass h(kRest);
  nativeReset(native, true);
  native.blocked = true;
  for (int i = 0; i < 200; ++i) { h.feed({{29, 21.5, 900, 3.5}, {10, 32, 900, 0.8}}, kRest); nativeFrame(native, h.tr, 0, true, out); }
  CHECK(native.blocked && !native.downs);
}

// Real fingers, a minute of each: none is learned, on a good glass or on that one.
void testMinute()
{
  for (const Field &field : {kRest, Field(stoodOff)})
    for (const double peak : {600.0, 1100.0}) {
      Glass g(kRest);
      for (int i = 0; i < 7200; ++i) g.feed({{10, 32, peak, 0.8}}, field);
      CHECK(!g.m->renewed && g.point() && g.tr.downs <= 4);
      g.rest(kRenewFaintFrames + 20, field);
      CHECK(!trackerLive(g.tr) && g.m->maxDelta < 30);
    }
  // A light one that rests, one that draws slowly (4 mm a second), a hand that rests.
  Glass light(kRest), slow(kRest), slowOff(kRest), hand(kRest);
  for (int i = 0; i < 7200; ++i) {
    light.feed({{30, 20, 250, 0.8}}, kRest);
    hand.feed({{30, 20, 900, 3.5}}, kRest);
  }
  for (int i = 0; i < 2400; ++i) {
    slow.feed({{20 + i / 120.0, 20, 250, 0.8}}, kRest);
    slowOff.feed({{5 + i / 120.0, 35, 320, 0.8}}, stoodOff);
  }
  CHECK(light.point() && !light.m->renewed && light.tr.downs == 1);
  CHECK(slow.point() && !slow.m->renewed && slow.tr.downs == 1);
  CHECK(slowOff.point() && !slowOff.m->renewed);
  CHECK(hand.point() && !hand.m->renewed);
}
}  // namespace

int main()
{
  testAfterRest();
  testFirstTouch();
  testLift();
  testKeepsFingers();
  testRecovery();
  testStoodOff();
  testNoJump();
  testNotBlocked();
  testMinute();
  std::printf("touch_baseline_host: %u checks, %u failed\n", gChecks, gFailed);
  return gFailed ? 1 : 0;
}
