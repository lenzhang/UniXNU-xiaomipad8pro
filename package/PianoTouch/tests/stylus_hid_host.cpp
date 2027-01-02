// SPDX-License-Identifier: BSD-2-Clause-Patent
// The pen's parts, each alone: the type-29 packet (StylusFrame.h), the M80p's Bluetooth reports, the pen's place and tilt in the panel's
// axes, its range and scan state (PenFrame.h), and the events of a stroke (PenEvents.h; those tests are tests/pen-events.cpp of
// https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, without the eraser the M80p has not).
// The whole path through the driver: pen_delivery_host.cpp.
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. stylus_hid_host.cpp -o /tmp/stylus_hid_host && /tmp/stylus_hid_host
#include "PenMaps.h"
#include "PenEvents.h"
#include "PenFixture.h"
#include "../PianoAuto/TouchRotation.h"
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

using namespace penfixture;
using pensynthetic::Planes;

static unsigned checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

// ------------------------------------------------------------------------------------------------------------------ the packet
static StylusReject rejected(const PacketBytes &p, size_t bytes = payloadBytes)
{
  StylusFrameInfo info;
  CHECK(parseStylusFrame(p.data(), bytes, info) == info.valid());
  return info.reject;
}
template <class Change> static StylusReject changed(Change change, bool seal = true)
{
  PacketBytes p = stylusPacket();
  change(p);
  if (seal) putChecksum(p.data(), 0, payloadBytes);
  return rejected(p);
}

static void testPacket()
{
  StylusFrameInfo info;
  PacketBytes p = stylusPacket();
  CHECK(parseStylusFrame(p.data(), p.size(), info) && info.rate == 240 && !info.hover);
  static constexpr uint16_t kHz[] = {120, 180, 240, 360, 60, 480, 144};
  for (uint8_t mode = 0; mode < 7; ++mode) {
    p = stylusPacket(nullptr, mode, uint8_t(1 + mode % 4));
    CHECK(parseStylusFrame(p.data(), p.size(), info) && info.rate == kHz[mode]);
  }
  CHECK(changed([](auto &q) { q[61] = 7; }) == StylusReject::rate);
  CHECK(changed([](auto &q) { q[0] = 0x5a; }) == StylusReject::marker);
  CHECK(changed([](auto &q) { q[56] = 17; }) == StylusReject::type);
  for (unsigned at : {48u, 49u, 71u, 72u, 73u, 74u}) CHECK(changed([at](auto &q) { ++q[at]; }) == StylusReject::geometry);
  CHECK(changed([](auto &q) { q[75] = 0; }) == StylusReject::quarter && changed([](auto &q) { q[75] = 5; }) == StylusReject::quarter);
  CHECK(changed([](auto &q) { ++q[76]; }) == StylusReject::quarter);
  CHECK(changed([](auto &q) { q[200] ^= 1; }, false) == StylusReject::outerChecksum);
  CHECK(changed([](auto &q) { q[200] ^= 1; }) == StylusReject::trailerChecksum);
  CHECK(rejected(stylusPacket(), payloadBytes - 1) == StylusReject::length);
  CHECK(!parseStylusFrame(nullptr, payloadBytes, info) && info.reject == StylusReject::length);
}

static void testPlanes()
{
  Planes planes;
  for (int i = 0; i < 480; ++i) {
    planes.tip40[i] = int16_t(-32768 + i);
    planes.tip60[i] = int16_t(32767 - i);
    planes.ring40[i] = int16_t(1000 + i);
    planes.ring60[i] = int16_t(-1000 - i);
  }
  planes.special = true;
  const PacketBytes p = stylusPacket(&planes);
  auto read = std::make_unique<StylusPlanes>();
  read->read(p.data());
  CHECK(!memcmp(read->tip40, planes.tip40, 960) && !memcmp(read->tip60, planes.tip60, 960) && !memcmp(read->ring40, planes.ring40, 960) &&
        !memcmp(read->ring60, planes.ring60, 960));
  StylusFrameInfo info;
  CHECK(parseStylusFrame(p.data(), p.size(), info) && info.hover);
}

// A pen's frame beside the fingers': counted, never fed to the decoder, and a bad one says so.
static void testStream()
{
  auto m = std::make_unique<Matrix>();
  matrixReset(*m, {});
  StylusStream stream;
  auto p = stylusPacket();
  CHECK(stream.feed(*m, p.data(), payloadBytes) == Feed::otherType && stream.info.valid() && stream.packets == 1 && stream.valid == 1);
  p[200] ^= 1;
  putChecksum(p.data(), 0, payloadBytes);
  CHECK(stream.feed(*m, p.data(), payloadBytes) == Feed::otherType && !stream.info.valid() && stream.bad == 1);
  CHECK(stream.feed(*m, nullptr, payloadBytes) == Feed::skipped && !stream.info.valid());
  CHECK(!m->probeCount && !m->pointCount);
}

// --------------------------------------------------------------------------------------------------- the pen in the panel's axes
static void testMap()
{
  PenPosition pen;
  pen.x = 53400;    // portrait: a quarter across
  pen.y = 240000;   // three quarters down
  pen.leanX = 20;
  pen.leanY = -35;
  PenSample s = mapPen(pen, {});
  CHECK(s.point.x == 240000 && s.point.y == 53400 && s.axes.tiltX == -35 && s.axes.tiltY == 20);
  s = mapPen(pen, {true, false});
  CHECK(s.point.x == kXMax - 240000 && s.point.y == 53400 && s.axes.tiltX == 35 && s.axes.tiltY == 20);
  s = mapPen(pen, {false, true});
  CHECK(s.point.x == 240000 && s.point.y == kYMax - 53400 && s.axes.tiltX == -35 && s.axes.tiltY == -20);
  pen.x = -5;
  pen.y = 320001;
  pen.leanX = 70;
  s = mapPen(pen, {});
  CHECK(s.point.x == kXMax && s.point.y == 0 && s.axes.tiltY == 60);
}

// Hand calculation: a pen leaning to the panel's right (+x). On a desktop turned clockwise by 90 degrees the panel's right is down.
static void testTurn()
{
  struct { uint32_t degrees; int x, y; } want[] = {{0, 30, -10}, {90, 10, 30}, {180, -30, 10}, {270, -10, -30}};
  for (auto w : want) {
    PenAxes a;
    a.tiltX = 30;
    a.tiltY = -10;
    turnTilt(a, w.degrees);
    CHECK(a.tiltX == w.x && a.tiltY == w.y);
    // the same turn as the contacts': the desktop place of a point beside another says the direction
    const PatPoint o = pat_rotate(w.degrees, 1000, 1000, 3200, 2136), q = pat_rotate(w.degrees, 1030, 990, 3200, 2136);
    CHECK(q.x - o.x == a.tiltX && q.y - o.y == a.tiltY);
  }
}

// ----------------------------------------------------------------------------------------------------------- the Bluetooth reports
static void testForce()
{
  PenForce f;
  auto force = [&](int v, uint64_t ms) {
    uint8_t r[15] = {5, uint8_t(v), uint8_t(v >> 8)};
    return f.report(r, sizeof r, ms);
  };
  CHECK(!f.newest.force && force(100, 1000) && force(200, 1004) && f.newest.force == 200 && f.newest.ms == 1004);   // the newest, no queue
  CHECK(!force(8192, 1005) && f.newest.force == 200 && force(8191, 1008) && f.newest.force == 8191);
  f.reset();
  CHECK(!f.newest.force && !f.newest.ms);
  const uint8_t lower[] = {2, 0x4e}, upper[] = {2, 0x4b}, none[] = {2, 0}, other[] = {3, 0x4e};
  CHECK(f.report(lower, 2, 0) && f.buttons == kBarrel && f.report(upper, 2, 0) && f.buttons == kUpperBarrel);
  CHECK(!f.report(other, 2, 0) && !f.report(lower, 1, 0) && !f.report(lower, 0, 0) && f.buttons == kUpperBarrel);
  CHECK(f.report(none, 2, 0) && !f.buttons);
  CHECK(f.counts.byId[5] == 4 && f.counts.refused == 1 && f.counts.hardest == 8191 && f.counts.byId[2] == 4 && f.counts.byId[3] == 1);
}

// The Pro's range is twice the M80p's and its usages are others: the same force and buttons come out.
static void testKinds()
{
  CHECK(penMapTaken(kProMap, sizeof kProMap) && !penMapTaken(kKeyboardMap, sizeof kKeyboardMap) && !penMapTaken(nullptr, 9));
  for (size_t n = 0; n < sizeof kProMap - 20; ++n) CHECK(!penMapTaken(kProMap, n));   // up to the force's own field
  for (size_t at = 0; at < sizeof kProMap; ++at)      // any byte anything: no read past the end (ASan)
    for (unsigned v = 0; v < 256; ++v) {
      std::vector<uint8_t> m(kProMap, kProMap + sizeof kProMap);
      m[at] = uint8_t(v);
      (void)penMapTaken(m.data(), m.size());
    }
  CHECK(penAccepted(0x22, 0x5081, kProMap, sizeof kProMap) && penAccepted(0x22, 0x4d80, nullptr, 0) && penAccepted(0x22, 0x1234, kProMap, sizeof kProMap));
  CHECK(!penAccepted(0x22, 0x1234, kKeyboardMap, sizeof kKeyboardMap) && !penAccepted(0x5ac, 0x5081, kProMap, sizeof kProMap));
  CHECK(penKindAt(penKindIndex(0x4d80))->model == 1 && penKindAt(penKindIndex(0x5081))->model == 3);
  PenForce f;
  f.kind = penKindAt(penKindIndex(0x5081));
  auto force = [&](int v) {
    uint8_t r[15] = {5, uint8_t(v), uint8_t(v >> 8)};
    f.reset();
    return f.report(r, sizeof r, 1000) ? f.newest.force : -1;
  };
  CHECK(force(0) == 0 && force(1) == 1 && force(8192) == 4096 && force(16383) == 8191 && force(16384) == -1);
  auto button = [&](int usage) {
    const uint8_t r[] = {2, uint8_t(usage)};
    return f.report(r, 2, 0) ? f.buttons : 0xff;
  };
  CHECK(button(0x6e) == kBarrel && button(0) == 0 && button(0x58) == kUpperBarrel && button(0x61) == 0 && button(0x4e) == 0);
  f.kind = penKindAt(0);
  CHECK(button(0x6e) == 0 && button(0x4e) == kBarrel);
  // The longest pause between two forces of one stroke; a lifted tip is no pause.
  PenForce g;
  for (const auto &[v, ms] : std::vector<std::pair<int, uint64_t>>{{5, 1000}, {5, 1090}, {0, 1100}, {5, 9000}, {5, 9020}}) {
    uint8_t r[15] = {5, uint8_t(v)};
    g.report(r, sizeof r, ms);
  }
  CHECK(g.counts.longestGapMs == 90 && g.counts.steps[5] == 1 && g.counts.steps[4] == 1);
}

// The forces a second, over strokes: what tells a link at 15 ms from one at 7.5 (GitHub #60).
static void testForceRate()
{
  PenForce f;
  uint64_t ms = 1000;
  auto strokes = [&](unsigned count, unsigned stepMs) {
    for (unsigned s = 0; s < count; ++s, ms += 300)
      for (unsigned i = 0; i <= 20; ++i) {
        const uint8_t r[15] = {5, uint8_t(i < 20 ? 90 : 0)};
        f.report(r, sizeof r, ms += stepMs);
      }
  };
  strokes(4, 9);
  CHECK(f.counts.hz == 111 && f.counts.lowestHz == 111 && f.counts.steps[1] == 76);
  strokes(4, 15);
  CHECK(f.counts.hz == 67 && f.counts.lowestHz == 67 && f.counts.steps[3] == 76);
  strokes(8, 9);
  CHECK(f.counts.hz == 111 && f.counts.lowestHz == 67);
}

static void testScan()
{
  PenScan s;
  CHECK(s.due(true) && s.due(false));
  s.restarted(true, true);   // the start sequence turned it off
  CHECK(!s.due(false) && s.due(true));
  s.done(true, true);
  CHECK(s.applied && !s.due(true) && s.due(false) && s.due(3));   // another pen's model is another scan
  s.restarted(false, false);   // a sleep the controller kept its state through
  CHECK(s.applied && s.due(true));
  s.done(true, false);
  CHECK(!s.due(true) && s.due(false));   // not taken: not sent again until something changes
  s.restarted(true, true);
  CHECK(!s.applied && s.due(true));
  s.done(true, false);
  CHECK(!s.due(true) && !s.due(false) && s.due(true));   // the pen went and is back
  s.restarted(true, false);
  CHECK(s.due(false) && s.due(true));
}

// ------------------------------------------------------------------------------------------------- the events (the donor's tests)
struct Events {
  PenTracker tracker;
  std::vector<PenEvent> events;
  uint64_t now = 100000;

  void frame(int32_t x, int32_t y, int32_t pressure, uint8_t buttons = 0, uint32_t clickMs = 500)
  {
    now += 4;
    const uint8_t flags = uint8_t((pressure ? kTip : 0) | buttons);
    tracker.frame({{x, y}, {flags, pressure, 10, -20}}, now, clickMs, [this](const PenEvent &e) { events.push_back(e); });
  }
  bool leave() { return tracker.leave([this](const PenEvent &e) { events.push_back(e); }); }
  void tap(int32_t x, int32_t y, uint8_t buttons = 0)
  {
    frame(x, y, 3000, buttons);
    frame(x, y, 0, buttons);
  }
  // The kinds since the last call, a letter each: E L m d g u, capitals D G U for the right button.
  std::string kinds()
  {
    std::string out;
    for (const PenEvent &e : events) out += (e.right ? "ELmDGU" : "ELmdgu")[e.kind];
    events.clear();
    return out;
  }
};

static void testEvents()
{
  // A stroke: near, down, drawn, up, away.
  {
    Events r;
    r.frame(1000, 2000, 0);
    r.frame(1010, 2010, 1);
    r.frame(2800, 2100, 4096);
    r.frame(2810, 2110, 0);
    const std::vector<PenEvent> e = r.events;
    CHECK(r.kinds() == "Emdgu" && r.leave() && r.kinds() == "L" && !r.leave());
    CHECK(e[1].sample.point.x == 1000 && !e[1].sample.axes.pressure && e[1].sample.axes.tiltY == -20);
    CHECK(e[2].sample.axes.pressure == 1 && e[2].clicks == 1);
    CHECK(e[3].sample.axes.pressure == 4096 && e[3].press == e[2].press);
    CHECK(e[4].press == e[2].press && !e[4].clicks && !e[4].sample.axes.pressure);
    CHECK(e[4].sample.point.x == 2800 && e[4].sample.point.y == 2100);   // the lift is where the pen last touched
  }
  // Two taps make a double-click, also when the pen left between them; time, distance, a stroke and the other button end it.
  {
    Events r;
    r.tap(5000, 5000);
    r.leave();
    r.tap(5000 + kTapSlop, 5000 - kTapSlop);
    CHECK(r.events[1].clicks == 1 && r.events[2].clicks == 1);
    CHECK(r.events[5].clicks == 2 && r.events[6].clicks == 2 && r.events[5].press != r.events[1].press);
    r.kinds();
    r.tap(5000 + 2 * kTapSlop + 1, 5000 - kTapSlop);
    CHECK(r.events[0].clicks == 1);
    r.now += 500;
    r.kinds();
    r.tap(5000 + 2 * kTapSlop + 1, 5000 - kTapSlop);
    CHECK(r.events[0].clicks == 1);
    r.kinds();
    r.frame(9000, 9000, 100);
    r.frame(9001 + kTapSlop, 9000, 100);
    r.frame(9000, 9000, 0);
    r.tap(9000, 9000);
    CHECK(r.events[2].clicks == 0 && r.events[3].clicks == 1);
    r.kinds();
    r.tap(9000, 9000, kBarrel);
    CHECK(r.events[0].clicks == 1 && r.kinds() == "DU");
    // The double-click speed is the user's.
    Events slow;
    slow.frame(1, 1, 1, 0, 4);
    slow.frame(1, 1, 0, 0, 4);
    slow.frame(1, 1, 1, 0, 4);
    CHECK(slow.events[3].kind == PenEvent::Down && slow.events[3].clicks == 1);
  }
  // The side button alone is only reported; held at the down it makes the press a right one, to its end.
  {
    Events r;
    r.frame(100, 100, 0, kBarrel);
    CHECK((r.events[1].sample.axes.flags & kBarrel) && r.kinds() == "Em");
    r.frame(100, 100, 50, kBarrel);
    r.frame(200, 100, 50);
    r.frame(200, 100, 0);
    CHECK(r.kinds() == "DGU");
    r.frame(200, 100, 50);
    r.frame(300, 100, 50, kBarrel);
    r.frame(300, 100, 0, kBarrel);
    CHECK(r.kinds() == "dgu");
  }
  // Leaving while pressed, or frames that stop, which ends in the same call: the press ends where the pen was last seen.
  {
    Events r;
    PenRange range;
    r.frame(100, 100, 50, kBarrel);
    range.frame(r.now);
    r.frame(700, 800, 60, kBarrel);
    range.frame(r.now);
    r.kinds();
    CHECK(!range.expire(r.now + kPenGoneMs - 1) && range.expire(r.now + kPenGoneMs) && r.leave());
    CHECK(r.events[0].sample.point.x == 700 && !r.events[0].sample.axes.pressure && !r.events[0].sample.axes.flags);
    CHECK(r.kinds() == "UL" && !r.leave() && range.lost == 1 && range.longestGapMs == 4 && !range.expire(r.now + 1000));
    r.frame(100, 100, 0);
    CHECK(r.kinds() == "Em");
  }
  // A press number is never 0 and fits the event's signed 16 bits.
  {
    Events r;
    bool fits = true;
    for (unsigned i = 0; i < 32769; ++i) {
      r.events.clear();
      r.frame(int32_t(i % 2 * 1000), 0, 1);
      fits &= r.events.back().kind == PenEvent::Down && r.events.back().press > 0 && r.events.back().press <= INT16_MAX;
      r.frame(int32_t(i % 2 * 1000), 0, 0);
    }
    CHECK(fits);
  }
}

static void testUnitFloat()
{
  auto asFloat = [](uint32_t bits) { float f; memcpy(&f, &bits, sizeof f); return f; };
  CHECK(unitFloat(0, kXMax) == 0 && asFloat(unitFloat(kXMax, kXMax)) == 1.0f);
  bool near = true;
  for (uint32_t v = 1; v < uint32_t(kXMax); ++v) {
    const double error = asFloat(unitFloat(v, kXMax)) - double(v) / kXMax;
    near &= error <= 0 && error > -1.0 / (1 << 23);
  }
  CHECK(near);
}

// The ring's signal is weaker than the tip's and goes first: the pen leans as it did, and upright at its next coming.
static void testTiltHeld()
{
  auto pen = std::make_unique<PenInput>(pensynthetic::kCalibration);
  pensynthetic::Random random{77};
  PenSample last;
  auto frame = [&](int ring) {
    static uint64_t now = 1000;
    const Planes planes = pensynthetic::pen(1000, 1500, 0, 60, 4000, ring, 0, random);
    const PacketBytes p = stylusPacket(&planes);
    StylusFrameInfo info;
    CHECK(parseStylusFrame(p.data(), p.size(), info));
    pen->frame(p.data(), info, {}, 0, now += 4, {}, 0, 500, [&](const PenEvent &e) { last = e.sample; });
  };
  for (int i = 0; i < 10; ++i) frame(2500);
  const int lean = last.axes.tiltX;
  CHECK(lean > 10);
  frame(0);
  CHECK(last.axes.tiltX == lean && pen->near());
  pen->leave([](const PenEvent &) {});
  pen->restart();
  frame(0);
  CHECK(!last.axes.tiltX && pen->near());
}

int main()
{
  testPacket();
  testPlanes();
  testStream();
  testMap();
  testTurn();
  testForce();
  testForceRate();
  testKinds();
  testScan();
  testEvents();
  testUnitFloat();
  testTiltHeld();
  std::printf("stylus_hid_host: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}
