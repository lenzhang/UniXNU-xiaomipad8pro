// SPDX-License-Identifier: BSD-2-Clause-Patent
// A resting finger that presses harder (W-551): how far its contact moves, in mm, through the whole decoder (TouchMatrix.h
// matrixFeed, on packets) and the tracker (TouchTrack.h). The finger is a model; its two ends are a user's log: one contact whose
// peak went 402 -> 745 and whose area 9 -> 21 nodes while the finger rested. Every place between the nodes is tried. What is
// printed is what the change is judged by; the checks are its bounds. tooling/k27/build-native-piano-touch.sh runs it.
// RestingFinger.h is not a model: a person's finger that holds a place (W-598), its decoded positions through the tracker.
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. touch_press_host.cpp -o /tmp/touch_press_host && /tmp/touch_press_host
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <random>
#include <vector>
#include "TouchMatrix.h"
#include "TouchTrack.h"
#include "TouchTrackpad.h"
#include "TouchTrace.h"
#include "TouchInject.h"
#include "RestingFinger.h"

using namespace pianotouch;

static unsigned gChecks = 0, gFailed = 0;
#define CHECK(x) do { ++gChecks; if (!(x)) { ++gFailed; std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

namespace {
constexpr double kPitch = 3200.0 / 60, kMmPerPx = 0.074, kMmPerNode = kPitch * kMmPerPx;

// A finger: its centre (nodes; 0 is the centre of node 0), its peak, its spread along and across it (nodes), its turn; flat > 0: a
// plateau of that radius instead of a bell.
struct Finger {
  double x, y, peak, along, across, turn = 0, flat = 0;
};
double signal(const Finger &f, double x, double y)
{
  const double dx = x - f.x, dy = y - f.y, c = std::cos(f.turn), s = std::sin(f.turn);
  const double u = (dx * c + dy * s) / f.along, v = (dy * c - dx * s) / f.across;
  if (f.flat > 0) return f.peak * (1 + std::exp(-4 * f.flat)) / (1 + std::exp(4 * (std::hypot(u, v) - f.flat)));
  return f.peak * std::exp(-(u * u + v * v) / 2);
}
// The spread of a round bell of this peak that has `area` nodes at 100 (TouchMatrix.h's blob level).
double spread(double peak, double area) { return std::sqrt(area / M_PI / (2 * std::log(peak / 100))); }

void put16(uint8_t *p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }

struct Panel {
  std::unique_ptr<Matrix> m = std::make_unique<Matrix>();
  std::mt19937 rng{1};
  std::normal_distribution<double> noise{0, 1};
  double sd;
  uint16_t counter = 0;
  explicit Panel(double noiseSd) : sd(noiseSd)
  {
    matrixReset(*m, MatrixConfig());
    const double keep = sd;
    sd = 0;
    for (unsigned i = 0; i < kProbeFrames + kRefFrames; ++i) feed({});
    sd = keep;
  }
  // One frame of these fingers. The biggest point, or null.
  const MatrixPoint *feed(const std::vector<Finger> &fingers)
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
        double v = 1000 + (sd > 0 ? sd * noise(rng) : 0);
        for (const Finger &f : fingers) v += signal(f, c, r);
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
    (void)matrixFeed(*m, p, sizeof p);
    return m->pointCount ? &m->points[0] : nullptr;
  }
};
double mmX(const MatrixPoint &p) { return p.x * kMmPerPx; }
double mmY(const MatrixPoint &p) { return p.y * kMmPerPx; }
double placeMm(double node) { return (node + 0.5) * kMmPerNode; }

struct Press {
  const char *name;
  Finger light, hard;
};
Finger between(const Press &p, double t, double x, double y)
{
  auto mix = [t](double a, double b) { return a + (b - a) * t; };
  return Finger{x, y, mix(p.light.peak, p.hard.peak), mix(p.light.along, p.hard.along), mix(p.light.across, p.hard.across), p.light.turn,
                mix(p.light.flat, p.hard.flat)};
}
struct Moved {
  double most = 0, mean = 0, step = 0, off = 0;   // mm: the press's movement, the worst and mean place; one frame's; from the truth
  unsigned split = 0;                             // frames with more than one contact
};
Moved press(const Press &p, double sd, double x0, double y0, int nx, int ny, unsigned frames = 30)
{
  Panel panel(sd);
  Moved m;
  for (int iy = 0; iy < ny; ++iy)
    for (int ix = 0; ix < nx; ++ix) {
      const double x = x0 + double(ix) / nx, y = y0 + double(iy) / ny;
      double lx = 1e9, hx = -1e9, ly = 1e9, hy = -1e9, px = 0, py = 0;
      for (unsigned k = 0; k <= frames; ++k) {
        const MatrixPoint *q = panel.feed({between(p, double(k) / frames, x, y)});
        CHECK(q);
        if (!q) return m;
        m.split += panel.m->pointCount > 1;
        const double ax = mmX(*q), ay = mmY(*q);
        lx = std::min(lx, ax); hx = std::max(hx, ax); ly = std::min(ly, ay); hy = std::max(hy, ay);
        if (k) m.step = std::max(m.step, std::hypot(ax - px, ay - py));
        m.off = std::max(m.off, std::hypot(ax - placeMm(x), ay - placeMm(y)));
        px = ax;
        py = ay;
      }
      const double d = std::hypot(hx - lx, hy - ly);
      m.most = std::max(m.most, d);
      m.mean += d / (nx * ny);
    }
  return m;
}

const double kLight = spread(402, 9), kHard = spread(745, 21);
const Press kPresses[] = {
  {"the log's ends, round", {0, 0, 402, kLight, kLight}, {0, 0, 745, kHard, kHard}},
  {"the log's ends, oval 1.5 : 1 at 30 deg", {0, 0, 402, kLight * 1.22, kLight / 1.22, 0.52}, {0, 0, 745, kHard * 1.22, kHard / 1.22, 0.52}},
  {"the log's ends, flat", {0, 0, 402, 1, 1, 0, 1.41}, {0, 0, 745, 1, 1, 0, 2.14}},
  {"a light touch to the same", {0, 0, 220, 0.8, 0.8}, {0, 0, 745, kHard, kHard}},
  {"a fingertip, 690 / 4 to 1554 / 11", {0, 0, 690, spread(690, 4), spread(690, 4)}, {0, 0, 1554, spread(1554, 11), spread(1554, 11)}},
  {"a thumb, 21 to 40 nodes", {0, 0, 745, kHard, kHard}, {0, 0, 900, spread(900, 40), spread(900, 40)}},
};

void testPress()
{
  std::printf("  a press at every place between the nodes, mm:        moves (worst, mean)  one frame  from the truth\n");
  for (const Press &p : kPresses)
    for (const double sd : {0.0, 4.0}) {
      const Moved m = press(p, sd, 30, 20, 8, 5);
      std::printf("    %-40s noise %.0f   %.2f  %.2f   %.2f   %.2f%s\n", p.name, sd, m.most, m.mean, m.step, m.off, m.split ? "  (split)" : "");
      CHECK(m.most <= (sd > 0 ? 0.60 : 0.30) && m.step <= 0.45 && m.off <= 0.45);
    }
  for (const double row : {0.0, 0.5, 1.0, 1.5, 2.0}) {
    const Moved m = press(kPresses[0], 0, 30, row, 4, 1);
    std::printf("    the log's ends, %.1f mm from the glass's edge        %.2f  %.2f   %.2f   %.2f\n", placeMm(row), m.most, m.mean, m.step, m.off);
  }
}

// The load tells pressing from moving: threefold over the log's press, within a tenth wherever the finger is between the nodes.
void testLoad()
{
  Panel panel(0);
  const double light = panel.feed({between(kPresses[0], 0, 30, 20)})->load, hard = panel.feed({between(kPresses[0], 1, 30, 20)})->load;
  double lo = 1e9, hi = 0;
  for (int i = 0; i <= 20; ++i) {
    const double v = panel.feed({{30 + i / 20.0, 20 + i / 31.0, 600, 0.8, 0.8}})->load;
    lo = std::min(lo, v);
    hi = std::max(hi, v);
  }
  std::printf("    the load: %.1f times as much at the press's end; a light finger between the nodes %.2f to 1\n", hard / light, lo / hi);
  CHECK(hard > 2.5 * light && lo > 0.9 * hi);
}

// Another finger that lands beside a resting one: the resting one's movement.
void testNeighbour()
{
  for (const double gap : {3.0, 3.5, 4.0, 5.0}) {
    Panel panel(0);
    double worst = 0, both = 0;
    for (int i = 0; i < 8; ++i) {
      const double x = 30 + i / 8.0;
      for (int a = 0; a <= 600; a += 50) {
        panel.feed({{x, 20.2, 600, 0.8, 0.8}, {x + gap, 20.2, double(a), 0.8, 0.8}});
        double d = 1e9;
        for (uint32_t k = 0; k < panel.m->pointCount; ++k) d = std::min(d, std::fabs(mmX(panel.m->points[k]) - placeMm(x)));
        worst = std::max(worst, d);
        if (a == 600) both = std::max(both, d);
      }
    }
    std::printf("    another finger lands %.0f mm beside: moved by %.2f mm at worst, %.2f with both down\n", gap * kMmPerNode, worst, both);
    CHECK(both <= 0.45 && (gap < 3.5 || worst <= 0.65));
  }
}

// --------------------------------------------------------------------------------------------------- the still finger (TouchTrack.h)
// The tracker on positions in mm: a point of this load, a frame every 120th of a second, with the decoder's own noise (px).
struct Hand {
  Tracker tr;
  VirtualTrackpad pad;
  TrackpadOut out;
  std::mt19937 rng{7};
  std::normal_distribution<double> noise{0, 1};
  double sd, at = 0;
  explicit Hand(uint32_t stillMs = TrackConfig().stillMs, double noisePx = 0.7) : sd(noisePx)
  {
    TrackConfig c;
    c.stillMs = stillMs;
    trackerReset(tr, c);
    pad.reset();
  }
  const Track &put(double x, double y, double load = 3000)
  {
    MatrixPoint p{};
    p.x = int32_t(std::lround(x / kMmPerPx + sd * noise(rng)));
    p.y = int32_t(std::lround(y / kMmPerPx + sd * noise(rng)));
    p.peak = 600;
    p.load = int32_t(load);
    p.area = 9;
    p.blobPeaks = 1;
    p.strong = true;
    at += 1000.0 / 120;
    trackerUpdate(tr, &p, 1, uint64_t(1000 + at));
    pad.frame(tr, 0, uint64_t(1000 + at), true, out);
    return tr.t[0];
  }
  // where the virtual trackpad's finger is now (mm)
  double padX() const { return out.frameCount ? out.frames[0].f[0].x * (236.8 / (kMtMaxX - kMtMinX + 1)) : 0; }
};

// A finger that rests, then presses three times as hard, its centre rolling 1 mm towards the palm, and lets go of it again.
void testStill()
{
  for (const double roll : {0.0, 0.5, 1.0}) {
    double moved[2] = {}, trackpad[2] = {};
    for (const int on : {0, 1}) {
      Hand h(on ? TrackConfig().stillMs : 0);
      for (int i = 0; i < 120; ++i) h.put(100, 60);
      double lo[3] = {1e9, 1e9, 1e9}, hi[3] = {-1e9, -1e9, -1e9};
      for (int k = 0; k < 600; ++k) {
        const double press = (1 - std::cos(k * 2 * M_PI / 200)) / 2;   // three presses of 1.7 s
        const Track &t = h.put(100 + 0.6 * roll * press, 60 + 0.8 * roll * press, 2600 + 5200 * press);
        const double v[3] = {t.x * kMmPerPx, t.y * kMmPerPx, h.padX()};
        for (int i = 0; i < 3; ++i) { lo[i] = std::min(lo[i], v[i]); hi[i] = std::max(hi[i], v[i]); }
      }
      moved[on] = std::hypot(hi[0] - lo[0], hi[1] - lo[1]);
      trackpad[on] = hi[2] - lo[2];
    }
    std::printf("    a still finger presses, its centre rolls %.1f mm: the touch moves %.2f mm (%.2f without the hold), the trackpad's x %.2f (%.2f)\n",
                roll, moved[1], moved[0], trackpad[1], trackpad[0]);
    CHECK(moved[1] == 0 && trackpad[1] < 0.06 && (roll == 0 || moved[0] > 0.8 * roll));
  }
  // It presses and stays pressed: then a small movement is one again (holdPx), and the press's own movement never shows.
  Hand h;
  for (int i = 0; i < 120; ++i) h.put(100, 60);
  const int32_t x0 = h.tr.t[0].x, y0 = h.tr.t[0].y;
  for (int i = 0; i < 120; ++i) h.put(100, 60 + std::min(1.0, i / 30.0), 2600 + 5200 * std::min(1.0, i / 30.0));
  CHECK(h.tr.t[0].x == x0 && h.tr.t[0].y == y0 && h.tr.hold[0].still);
  int frames = 0;
  while (h.tr.t[0].x == x0 && frames < 120) h.put(100 + 0.05 * ++frames, 61, 7800);
  CHECK(frames * 0.05 < 0.8);
}

// A finger that moves and has not rested: the same positions in the same frames as without the hold, at every speed down to 2 mm/s.
void testMoving()
{
  for (const double speed : {2.0, 5.0, 20.0, 100.0, 500.0}) {
    Hand with, without(0);
    unsigned other = 0;
    for (int i = 0; i < 240; ++i) {
      const double d = speed * i / 120, a = 20 + std::fmod(d, 180), load = 3000 + 400 * std::sin(i * 0.4);
      const Track &p = with.put(a, 60, load), &q = without.put(a, 60, load);
      other += p.x != q.x || p.y != q.y || p.steadyX != q.rawX || with.tr.hold[0].still;
    }
    std::printf("    moving at %3.0f mm/s: %u of 240 frames differ from the tracker without the hold\n", speed, other);
    CHECK(other == 0);
  }
  // From a rest into a movement: how much later the touch moves, how far it is behind, and no step longer than the finger's.
  for (const double speed : {2.0, 10.0, 50.0, 200.0}) {
    Hand with(TrackConfig().stillMs, 0), without(0, 0);
    for (int i = 0; i < 120; ++i) { with.put(50, 60); without.put(50, 60); }
    CHECK(with.tr.hold[0].still);
    int first[2] = {-1, -1};
    double behind = 0, gone = 0, longest = 0, last = with.tr.t[0].x;
    for (int i = 1; i <= 360 && speed * i / 120 < 150; ++i) {
      const double x = 50 + speed * i / 120;
      const Track &p = with.put(x, 60), &q = without.put(x, 60);
      if (first[0] < 0 && p.x != int32_t(std::lround(50 / kMmPerPx))) first[0] = i;
      if (first[1] < 0 && q.x != int32_t(std::lround(50 / kMmPerPx))) first[1] = i;
      behind = std::max(behind, (q.rawX - p.steadyX) * kMmPerPx);
      if (with.tr.hold[0].offX || with.tr.hold[0].still) gone = x - 50;
      longest = std::max(longest, (p.x - last) * kMmPerPx - 1.5 * speed / 120);
      last = p.x;
    }
    std::printf("    rested, then %3.0f mm/s: shows in frame %d (%d without), at most %.2f mm behind, level again after %.1f mm\n", speed,
                first[0], first[1], behind, gone);
    CHECK(first[0] > 0 && behind <= 0.45 && gone <= 1.6 + speed / 120 && longest <= 0.35);
  }
}

// The recorded finger through the tracker, somewhere on the glass.
struct Recorded {
  static constexpr int kFrames = int(sizeof kRestingFinger / sizeof kRestingFinger[0]);
  static constexpr double kFrameMs = 1000.0 / 120;
  Tracker tr;
  int count = 0;
  Recorded() { trackerReset(tr, TrackConfig()); }
  // The next recorded frame, moved on by (x, y) mm; past the last one the recording runs back.
  const Track &next(double x = 0, double y = 0)
  {
    const RestingFrame &f = kRestingFinger[count < kFrames ? count : 2 * kFrames - 2 - count];
    MatrixPoint p{};
    p.x = 1600 + f.x + int32_t(std::lround(x / kMmPerPx));
    p.y = 1000 + f.y + int32_t(std::lround(y / kMmPerPx));
    p.peak = 1500;
    p.load = f.load;
    p.area = 20;
    p.blobPeaks = 1;
    p.strong = true;
    trackerUpdate(tr, &p, 1, uint64_t(1000 + count++ * kFrameMs));
    return tr.t[0];
  }
};

// It holds its place for 2.7 s, its decoded position 1 to 2 px to and fro and a few px along: what macOS is given never goes back and
// forth, and a step of 3 px or more is one the finger made in that frame (until W-598 every step was 3 or 4 px).
void testRecordedRest()
{
  Recorded r;
  r.next();
  double longest = 0, decoded = 0;
  int steps = 0, back = 0, large = 0, hops = 0, dx = 0, dy = 0;
  while (r.count < Recorded::kFrames) {
    const int32_t x = r.tr.t[0].x, y = r.tr.t[0].y, rawX = r.tr.t[0].rawX, rawY = r.tr.t[0].rawY;
    const Track &t = r.next();
    const double own = std::hypot(t.rawX - rawX, t.rawY - rawY);
    decoded = std::max(decoded, own * kMmPerPx);
    if (t.x == x && t.y == y) continue;
    ++steps;
    back += (t.x - x) * dx + (t.y - y) * dy < 0;
    dx = t.x - x;
    dy = t.y - y;
    large += std::hypot(dx, dy) >= 3;
    hops += std::hypot(dx, dy) >= 3 && std::hypot(dx, dy) > own;
    longest = std::max(longest, std::hypot(dx, dy) * kMmPerPx);
  }
  std::printf("    a recorded finger holds a place: %d steps, %d of them back, %d of 3 px or more (%d not the finger's), the longest %.2f mm (decoded %.2f)\n",
              steps, back, large, hops, longest, decoded);
  CHECK(back == 0 && hops == 0 && longest <= decoded);
}

// It sets off out of its rest, in eight directions from seven moments: how much later than the finger the touch has gone 0.25 mm. v1.3.8
// (a hold of 5 px, a filter that did not trail) is the measure: less than half a frame later than it at any speed.
void testRecordedStart()
{
  struct Start { double speed, before; };
  for (const Start &s : {Start{5, 76.5}, {10, 40.6}, {20, 22.0}, {50, 11.8}, {100, 5.8}, {200, 7.1}}) {
    double late = 0;
    int n = 0;
    for (int from = 230; from <= 290; from += 10)
      for (int way = 0; way < 8; ++way) {
        const double ux = std::cos(way * M_PI / 4), uy = std::sin(way * M_PI / 4);
        Recorded r;
        while (r.count <= from) r.next();
        CHECK(r.tr.hold[0].still);
        const int32_t x = r.tr.t[0].x, y = r.tr.t[0].y;
        for (int i = 1; i <= 60; ++i) {
          const double d = s.speed * i / 120;
          const Track &t = r.next(d * ux, d * uy);
          if (((t.x - x) * ux + (t.y - y) * uy) * kMmPerPx < 0.25) continue;
          late += i * Recorded::kFrameMs - 250 / s.speed;
          ++n;
          break;
        }
      }
    std::printf("    the recorded finger sets off at %3.0f mm/s: the touch is at 0.25 mm %.1f ms after it (v1.3.8: %.1f)\n", s.speed, late / n, s.before);
    CHECK(n == 7 * 8 && late / n < s.before + Recorded::kFrameMs / 2);
  }
}

// The script of tooling/native/piano-touch-press/README.md: the injected finger rolls 0.95 mm as it presses, and the touch stays.
void testInjected()
{
  const char text[] = "700:1600,1000,9 400:1610,1008,21 900:1610,1008,21 400:1610,1008,9 900:1610,1008,9 80:";
  InjectScript script{};
  CHECK(injectParse(text, sizeof text - 1, script) == 0);
  Tracker tr;
  trackerReset(tr, TrackConfig());
  MatrixPoint pts[kInjectMaxContacts];
  InjectPen pen;
  int32_t farthest = 0, decoded = 0;
  for (uint32_t t = 0; t < 3300; t += 8) {
    trackerUpdate(tr, pts, injectAt(script, t, 200, pts, pen), 1000 + t);
    if (t < 16) continue;
    farthest = std::max({farthest, std::abs(tr.t[0].x - 1600), std::abs(tr.t[0].y - 1000)});
    decoded = std::max(decoded, tr.t[0].rawX - 1600);
  }
  CHECK(farthest == 0 && decoded == 10);
}

// The trace: the first finger's last frames, its nodes as decoded; a frame without a finger adds nothing.
void testTrace()
{
  Panel panel(0);
  auto t = std::make_unique<ContactTrace>();
  Tracker tr;
  trackerReset(tr, TrackConfig());
  TraceEntry e;
  CHECK(!traceRead(*t, 0, e));
  for (unsigned i = 0; i < 40; ++i) {
    panel.feed({{1.0, 20, 700, 0.8, 0.8}, {30, 20, 600, 0.8, 0.8}});
    trackerUpdate(tr, panel.m->points, panel.m->pointCount, 1000 + 8 * i);
    traceFrame(*t, tr, panel.m.get(), 1000 + 8 * i);
  }
  CHECK(traceRead(*t, 0, e) && e.frame == 40 && e.ms == 1312 && e.row == 20 && e.col == 1 && e.load > 2000);
  CHECK(e.node[40] == panel.m->delta[20 * 60 + 1] && e.node[41] == panel.m->delta[20 * 60 + 2] && e.node[36] == 0);   // off the glass
  CHECK(e.x == tr.t[0].x && e.rawX == tr.t[0].rawX && e.still == tr.hold[0].still && e.still);
  CHECK(traceRead(*t, kTraceFrames - 1, e) && e.frame == 9 && !traceRead(*t, kTraceFrames, e));
  panel.feed({});
  trackerUpdate(tr, nullptr, 0, 1320);
  traceFrame(*t, tr, panel.m.get(), 1320);
  CHECK(t->frames == 40);
}
}  // namespace

int main()
{
  testPress();
  testLoad();
  testNeighbour();
  testStill();
  testMoving();
  testRecordedRest();
  testRecordedStart();
  testTrace();
  testInjected();
  std::printf("touch_press_host: %u checks, %u failed\n", gChecks, gFailed);
  return gFailed ? 1 : 0;
}
