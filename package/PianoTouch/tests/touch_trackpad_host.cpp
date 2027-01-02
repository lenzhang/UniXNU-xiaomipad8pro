// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for TouchTrackpad.h (W-403 U4):
//   - MtHid 0xD9 isotropic square surface (23680 x 23680, LocationID 'PTM' != 'PKM')
//   - Integer Q10 sub-pixel 1-Euro pointer stabilization (stationary jitter suppression vs fast motion tracking, diagonal isotropy)
//   - Rotation-aware coordinate mapping across all 4 orientations (0, 90, 180, 270 CW: screen-right -> +mtX, screen-up -> +mtY)
//   - VirtualTrackpad 1..10 finger lifecycle (Start -> Touching -> 3-frame Lift/Gone/Empty, partial lifts, palm cancellation, retry delivery)
//   - Taps (W-444): the click's reports as macOS's driver reads them, one and two fingers, nothing sent before it, what is no tap, a drag
//     after a tap, a refused release, and no click left over from a cancel
//   - FourFingerDoubleTap detector (valid 4-finger double-tap toggle, rejection of 4-finger swipe, symmetric 4-finger pinch/spread,
//     3-finger / 5-finger taps, long holds, long gaps, and intervening touches), and a hand's double-tap: fingers landing and lifting one
//     after another, ring and little finger rolling, against staggered swipes, pinches and rotations.
//   - The pointer stays when a finger lifts (W-615): recorded lifts (LiftingFinger.h), a flick, a finger that lightens and goes on.
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. touch_trackpad_host.cpp -o /tmp/touch_trackpad_host && /tmp/touch_trackpad_host
#include "TouchTrackpad.h"
#include "LiftingFinger.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <vector>

using namespace pianotouch;
static int failures = 0, checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static void initTracker(Tracker &tr)
{
  TrackConfig cfg{};
  cfg.confirm = 1;
  cfg.fastPeak = 200;
  cfg.palmNodes = 48;
  cfg.palmPeaks = 3;
  trackerReset(tr, cfg);
}

static void stepTracker(Tracker &tr, std::initializer_list<MatrixPoint> pts, uint64_t nowMs)
{
  std::vector<MatrixPoint> v(pts);
  trackerUpdate(tr, v.empty() ? nullptr : v.data(), unsigned(v.size()), nowMs);
}

static MatrixPoint pt(int32_t x, int32_t y, uint16_t area = 6, int32_t peak = 800, uint8_t peaks = 1)
{
  MatrixPoint p{};
  p.x = x;
  p.y = y;
  p.peak = peak;
  p.area = area;
  p.blobPeaks = peaks;
  p.strong = true;
  p.row = uint16_t(y * 40 / kPanelH);
  p.col = uint16_t(x * 60 / kPanelW);
  p.r0 = p.r1 = uint8_t(p.row);
  p.c0 = p.c1 = uint8_t(p.col);
  return p;
}

static void testIdentityAndSurface()
{
  CHECK(kTouchModeDirect == 0 && kTouchModeTrackpad == 1);
  CHECK(kMtTouchLocationId == 0x50544d00u && kMtTouchLocationId != 0x504b4d00u);
  uint8_t d9[32] = {};
  const unsigned n = mtFeature(0xd9, 0, kMtTouchSurface, d9, sizeof d9);
  CHECK(n == 17 && d9[0] == 0xd9);
  const uint32_t w = uint32_t(d9[1]) | (uint32_t(d9[2]) << 8) | (uint32_t(d9[3]) << 16) | (uint32_t(d9[4]) << 24);
  const uint32_t h = uint32_t(d9[5]) | (uint32_t(d9[6]) << 8) | (uint32_t(d9[7]) << 16) | (uint32_t(d9[8]) << 24);
  CHECK(w == 23680 && h == 23680);
}

static void testOneEuroFilter()
{
  // Stationary contact with +-2 px 120 Hz THP electrode jitter must be damped to < 0.6 px RMS.
  OneEuro2D f;
  f.start(1600, 1068, 1000);
  int32_t maxDevPx = 0;
  for (unsigned i = 1; i <= 40; ++i) {
    const int32_t jx = (i & 1) ? 2 : -2;
    const int32_t jy = (i & 2) ? 2 : -2;
    f.step(1600 + jx, 1068 + jy, 1000 + i * 8);
    const int32_t dxPx = std::abs((f.xQ10 >> OneEuro2D::kShift) - 1600);
    const int32_t dyPx = std::abs((f.yQ10 >> OneEuro2D::kShift) - 1068);
    if (dxPx > maxDevPx) maxDevPx = dxPx;
    if (dyPx > maxDevPx) maxDevPx = dyPx;
  }
  CHECK(maxDevPx <= 1);

  // Fast diagonal swipe (40 px per 8 ms = 5000 px/s = 370 mm/s) must track closely and preserve exact 1:1 diagonal slope.
  OneEuro2D fast;
  fast.start(400, 400, 2000);
  for (unsigned i = 1; i <= 20; ++i) {
    fast.step(400 + int32_t(i * 40), 400 + int32_t(i * 40), 2000 + i * 8);
  }
  // Exact isotropic scalar alpha means xQ10 == yQ10 on every single diagonal step!
  CHECK(fast.xQ10 == fast.yQ10);
  const int32_t finalPx = fast.xQ10 >> OneEuro2D::kShift;
  CHECK(finalPx >= 400 + 20 * 40 - 16 && finalPx <= 400 + 20 * 40);
}

static void testRotationsAndIsotropy()
{
  // In every orientation (0, 90, 180, 270 CW), moving 200 px RIGHT in viewer desktop coordinates must increase mtX,
  // moving 200 px UP in viewer desktop coordinates must increase mtY, and physical mm displacement must match!
  struct RotCase {
    uint32_t deg;
    int32_t cx, cy;       // panel center
    int32_t rx, ry;       // +200 px viewer-right in panel coords
    int32_t ux, uy;       // +200 px viewer-up in panel coords
  };
  constexpr RotCase kCases[] = {
    {0,   1600, 1068, 1800, 1068, 1600,  868},
    {90,  1600, 1068, 1600,  868, 1400, 1068},
    {180, 1600, 1068, 1400, 1068, 1600, 1268},
    {270, 1600, 1068, 1600, 1268, 1800, 1068},
  };
  for (const RotCase &rc : kCases) {
    int32_t x0 = 0, y0 = 0, xr = 0, yr = 0, xu = 0, yu = 0;
    panelQ10ToMt(rc.cx << 10, rc.cy << 10, rc.deg, x0, y0);
    panelQ10ToMt(rc.rx << 10, rc.ry << 10, rc.deg, xr, yr);
    panelQ10ToMt(rc.ux << 10, rc.uy << 10, rc.deg, xu, yu);
    CHECK(std::abs(x0) <= 2 && std::abs(y0) <= 2);
    CHECK(xr - x0 > 240 && std::abs(yr - y0) <= 2);
    CHECK(yu - y0 > 150 && std::abs(xu - x0) <= 2);
    // Physical mm check: (xr - x0) / 4067 * 118.4 mm == (yu - y0) / 2603 * 118.4 mm (~14.8 mm for 200 px).
    const double mmRight = double(xr - x0) / double(kMtMaxX) * 118.4;
    const double mmUp = double(yu - y0) / double(kMtMaxY) * 118.4;
    CHECK(std::abs(mmRight - 14.8) < 0.25 && std::abs(mmUp - 14.8) < 0.25);
  }
}

static void testVirtualTrackpadLifecycleAndRetry()
{
  Tracker tr{};
  initTracker(tr);
  stepTracker(tr, {}, 100);
  VirtualTrackpad tp;
  TrackpadOut out;

  // 1-finger land and leave a tap's travel -> Start(3), move -> Touching(4), lift -> 3-frame Lift(7)/Gone(0)/Empty
  stepTracker(tr, {pt(1500, 1168)}, 100);
  tp.frame(tr, 0, 100, true, out);
  CHECK(!tp.idle() && tp.open() == 0 && out.frameCount == 0);
  stepTracker(tr, {pt(1600, 1068)}, 108);
  tp.frame(tr, 0, 108, true, out);
  CHECK(!tp.idle() && tp.open() == 1 && out.frameCount == 1 && out.origin == NativeOrigin::finger);
  CHECK(out.frames[0].n == 1 && out.frames[0].f[0].state == kMtStateStart && out.frames[0].f[0].id == 1);

  stepTracker(tr, {pt(1700, 968)}, 116);
  tp.frame(tr, 0, 116, true, out);
  CHECK(out.frameCount == 1 && out.frames[0].n == 1 && out.frames[0].f[0].state == kMtStateTouching);
  CHECK(out.frames[0].f[0].x > 0 && out.frames[0].f[0].y > 0);

  // tracker holds missed frames for hold=3 (or liftMs=40): advance past liftMs
  for (int i = 1; i <= 5; ++i) stepTracker(tr, {}, 116 + i * 10);
  tp.frame(tr, 0, 166, true, out);
  CHECK(tp.idle() && tp.open() == 0 && out.frameCount == 3 && out.origin == NativeOrigin::finger);
  CHECK(out.frames[0].n == 1 && out.frames[0].f[0].state == kMtStateLift && out.frames[0].f[0].pressure == 0);
  CHECK(out.frames[1].n == 1 && out.frames[1].f[0].state == kMtStateGone && out.frames[1].dtMs == 10);
  CHECK(out.frames[2].n == 0 && out.frames[2].dtMs == 20);

  // 2-finger gesture where second followed finger expands into a palm -> 3-frame driver cancel and blocked until clear glass.
  stepTracker(tr, {pt(1100, 1000), pt(1400, 1000)}, 292);
  tp.frame(tr, 0, 292, true, out);
  stepTracker(tr, {pt(1200, 1000), pt(1500, 1000)}, 300);
  tp.frame(tr, 0, 300, true, out);
  CHECK(tp.open() == 2 && out.frameCount == 1 && out.frames[0].n == 2);

  stepTracker(tr, {pt(1200, 1000), pt(1510, 1005, 60, 1200, 4)}, 308);
  tp.frame(tr, 0, 308, true, out);
  CHECK(tp.palms() == 1 && tp.cancels() == 2 && out.origin == NativeOrigin::driver && out.frameCount == 3);
  CHECK(!tp.idle());   // blocked until all contacts leave glass
  for (int i = 1; i <= 5; ++i) stepTracker(tr, {}, 308 + i * 10);
  tp.frame(tr, 0, 358, true, out);
  CHECK(tp.idle() && out.frameCount == 0);

  // Retryable delivery when handleReport fails mid-gesture.
  VirtualTrackpadDelivery del;
  TrackpadClock clk;
  std::vector<unsigned> wireLengths;
  bool accept = true;
  auto send = [&](const TrackpadFrame &fr, uint64_t now, NativeOrigin) {
    if (!accept) return false;
    uint8_t buf[kMtMaxReport] = {};
    const unsigned len = trackpadReport(fr, clk.next(now, fr.dtMs), buf);
    wireLengths.push_back(len);
    return true;
  };
  stepTracker(tr, {pt(400, 400)}, 700);
  tp.frame(tr, 0, 700, true, out);
  stepTracker(tr, {pt(400, 400)}, 1000);   // held longer than a tap
  tp.frame(tr, 0, 1000, true, out);
  clk.beginFrame(1000);
  del.submit(out, 1000, send);
  CHECK(del.deliveredCount == 1 && !del.retry && wireLengths.size() == 1);

  accept = false;
  tp.cancel(out);
  del.submit(out, 1010, send);
  CHECK(del.retry && del.deliveredCount == 1);

  accept = true;
  del.flush(1020, send);
  CHECK(!del.retry && del.deliveredCount == 0 && wireLengths.size() == 4);

  // A release refused after its lift was taken: the whole release goes out again, so the gone and the empty frame are never lost.
  stepTracker(tr, {}, 1100);
  stepTracker(tr, {pt(300, 400)}, 1192);
  tp.frame(tr, 0, 1192, true, out);
  stepTracker(tr, {pt(400, 400)}, 1200);
  tp.frame(tr, 0, 1200, true, out);
  del.submit(out, 1200, send);
  CHECK(del.deliveredCount == 1 && wireLengths.size() == 5);
  unsigned sends = 0;
  auto refuseSecond = [&](const TrackpadFrame &fr, uint64_t now, NativeOrigin o) { return ++sends != 2 && send(fr, now, o); };
  tp.cancel(out);
  del.submit(out, 1210, refuseSecond);
  CHECK(del.retry && del.deliveredCount == 1 && wireLengths.size() == 6);   // the lift only
  del.flush(1220, send);
  CHECK(!del.retry && del.deliveredCount == 0 && wireLengths.size() == 9 && wireLengths.back() == kMtHeaderBytes);
}

// macOS's side of the reports, from AppleMultitouchTrackpadHIDEventDriver::handleInterruptReport (27.3): the header's buttons count only
// while bit 1 of byte 7 is clear, and the first report that has it set again lets them go.
struct MacTrackpad {
  bool ignored = true, refuse = false;
  uint8_t held = 0;
  std::vector<uint8_t> presses;     // each change of the held buttons, 0 = up
  std::vector<unsigned> contacts;   // the contacts of each report
  void report(const uint8_t *b, unsigned length)
  {
    const bool ignore = b[7] & 2;
    if (!ignore) set(b[1]);
    else if (!ignored) set(0);
    ignored = ignore;
    contacts.push_back((length - kMtHeaderBytes) / kMtFingerBytes);
  }
  void set(uint8_t buttons)
  {
    if (buttons != held) presses.push_back(buttons);
    held = buttons;
  }
};

struct TapRig {
  Tracker tr{};
  VirtualTrackpad tp;
  VirtualTrackpadDelivery del;
  TrackpadClock clk;
  TrackpadOut out;
  MacTrackpad mac;
  uint64_t now = 1000;
  TapRig()
  {
    trackerReset(tr, TrackConfig{});   // as the driver configures it: 2 frames to confirm, a lift seen up to 40 ms late
    step({});
  }
  void send(uint64_t at)
  {
    if (!out.frameCount) return;
    clk.beginFrame(at);
    del.submit(out, at, [&](const TrackpadFrame &fr, uint64_t t, NativeOrigin) { return take(fr, t); });
  }
  bool take(const TrackpadFrame &fr, uint64_t t)
  {
    if (mac.refuse && !fr.button) return false;
    uint8_t b[kMtMaxReport];
    mac.report(b, trackpadReport(fr, clk.next(t, fr.dtMs), b));
    return true;
  }
  void step(std::initializer_list<MatrixPoint> pts, bool accepting = true)
  {
    now += 8;
    stepTracker(tr, pts, now);
    tp.frame(tr, 0, now, accepting, out);
    send(now);
  }
  void hold(std::initializer_list<MatrixPoint> pts, unsigned ms)
  {
    for (unsigned t = 0; t < ms; t += 8) step(pts);
  }
  void lift(unsigned ms = 80) { hold({}, ms); }
  bool sentFinger() const
  {
    return std::any_of(mac.contacts.begin(), mac.contacts.end(), [](unsigned n) { return n != 0; });
  }
};
using Presses = std::vector<uint8_t>;

// W-539: macOS ends a three-finger drag (the button stays down for 625 ms after the lift) at the first movement of one finger it sees on the
// same trackpad. Here every finger goes that way: the touch is kept back while it may be a tap, and then lands and moves on this device.
static void testOneFingerAfterThreeFingerDrag()
{
  Tracker tr{};
  initTracker(tr);
  stepTracker(tr, {}, 100);
  VirtualTrackpad tp;
  TrackpadOut out;
  for (int i = 0; i < 10; ++i) {
    stepTracker(tr, {pt(1000 + 40 * i, 1000), pt(1400 + 40 * i, 1000), pt(1800 + 40 * i, 1000)}, 100 + 8 * i);
    tp.frame(tr, 0, 100 + 8 * i, true, out);
  }
  CHECK(tp.open() == 3 && out.frameCount == 1 && out.frames[0].n == 3);
  for (int i = 1; i <= 6; ++i) {
    stepTracker(tr, {}, 172 + 10 * i);
    tp.frame(tr, 0, 172 + 10 * i, true, out);
    if (!tp.open()) break;
  }
  CHECK(tp.open() == 0 && out.frameCount == 3 && out.frames[0].n == 3 && out.frames[2].n == 0);
  for (unsigned i = 0; i < 3; ++i) CHECK(out.frames[0].f[i].state == kMtStateLift && out.frames[1].f[i].state == kMtStateGone);

  unsigned starts = 0, moves = 0, buttons = 0;
  int32_t x = 0;
  for (int i = 0; i < 30; ++i) {
    stepTracker(tr, {pt(1200 + 20 * i, 1400)}, 300 + 8 * i);
    tp.frame(tr, 0, 300 + 8 * i, true, out);
    for (unsigned k = 0; k < out.frameCount; ++k) {
      buttons += out.frames[k].button != 0;
      CHECK(out.frames[k].n == 1);
      if (out.frames[k].f[0].state == kMtStateStart) ++starts;
      else if (out.frames[k].f[0].state == kMtStateTouching && out.frames[k].f[0].x > x) ++moves;
      x = out.frames[k].f[0].x;
    }
  }
  CHECK(starts == 1 && moves > 20 && buttons == 0);
}

static void testTaps()
{
  {   // one finger, drifting as fingers do on this glass: a primary click and nothing else, so the pointer stays where it was
    TapRig r;
    r.hold({pt(1000, 1000)}, 60);
    r.hold({pt(1030, 1040)}, 40);
    CHECK(r.mac.contacts.empty() && !r.tp.idle());
    r.lift();
    CHECK((r.mac.presses == Presses{1, 0}) && !r.sentFinger() && r.tp.idle());
    r.hold({pt(1010, 1000)}, 60);   // again: the second click of a double click
    r.lift();
    CHECK((r.mac.presses == Presses{1, 0, 1, 0}) && !r.sentFinger());
  }
  {   // two fingers that land and lift one after another: a secondary click
    TapRig r;
    r.hold({pt(1000, 1000)}, 40);
    r.hold({pt(1000, 1000), pt(1300, 980)}, 80);
    r.hold({pt(1300, 980)}, 48);
    r.lift();
    CHECK((r.mac.presses == Presses{2, 0}) && !r.sentFinger() && r.tp.idle());
  }
  {   // no taps: a move, a long rest, a scroll, three fingers; each reaches macOS as fingers and presses nothing
    TapRig r;
    for (int i = 0; i < 15; ++i) r.step({pt(1000 + 20 * i, 1000)});
    r.lift();
    CHECK(r.mac.presses.empty() && r.sentFinger() && r.tp.idle());
    r = TapRig();
    r.hold({pt(1000, 1000)}, 320);
    CHECK(r.sentFinger());
    r.lift();
    CHECK(r.mac.presses.empty());
    r = TapRig();
    for (int i = 0; i < 15; ++i) r.step({pt(1000, 1000 + 20 * i), pt(1300, 1000 + 20 * i)});
    CHECK(r.mac.contacts.back() == 2);
    r.lift();
    CHECK(r.mac.presses.empty());
    r = TapRig();
    r.hold({pt(1000, 1000), pt(1300, 980), pt(1600, 1000)}, 60);
    CHECK(r.mac.contacts.back() == 3);
    r.lift();
    CHECK(r.mac.presses.empty() && r.tp.idle());
  }
  {   // a tap, then the finger down again and moving: the button is held from before the first movement to the lift
    TapRig r;
    r.hold({pt(1000, 1000)}, 60);
    r.lift();
    const size_t before = r.mac.contacts.size();
    r.hold({pt(1020, 1000)}, 40);
    CHECK(r.mac.contacts.size() == before);
    for (int i = 1; i < 30; ++i) r.step({pt(1020 + 20 * i, 1000)});
    CHECK((r.mac.presses == Presses{1, 0, 1}) && r.mac.held == 1 && r.sentFinger());
    r.lift();
    CHECK((r.mac.presses == Presses{1, 0, 1, 0}) && r.tp.idle());
    // The drag is over: the next stroke moves the pointer only. So does one long after a tap, or far from it.
    for (int i = 0; i < 15; ++i) r.step({pt(1000 + 20 * i, 1000)});
    r.lift();
    CHECK(r.mac.held == 0 && r.mac.presses.size() == 4);
    r = TapRig();
    r.hold({pt(1000, 1000)}, 60);
    r.lift(400);
    for (int i = 0; i < 15; ++i) r.step({pt(1000 + 20 * i, 1000)});
    r.lift();
    CHECK((r.mac.presses == Presses{1, 0}));
    r.hold({pt(1000, 1000)}, 60);
    r.lift();
    for (int i = 0; i < 15; ++i) r.step({pt(1500 + 20 * i, 1000)});
    CHECK((r.mac.presses == Presses{1, 0, 1, 0}));
  }
  {   // the click's release refused: sent again, the button never stays down
    TapRig r;
    r.hold({pt(1000, 1000)}, 60);
    r.mac.refuse = true;
    r.lift();
    CHECK(r.mac.held == 1 && r.del.retry);
    r.mac.refuse = false;
    r.del.flush(r.now, [&](const TrackpadFrame &fr, uint64_t t, NativeOrigin) { return r.take(fr, t); });
    CHECK((r.mac.presses == Presses{1, 0}) && !r.del.retry);
  }
  {   // a mode switch, a palm or a touch that is no longer accepted during a tap or a drag: no click, and the button is up
    TapRig r;
    r.hold({pt(1000, 1000)}, 60);
    r.tp.cancel(r.out);
    r.send(r.now);
    CHECK(r.tp.idle() && r.out.frameCount == 0);
    r = TapRig();
    r.hold({pt(1000, 1000)}, 40);
    r.hold({pt(1000, 1000, 60, 1200, 4)}, 40);
    r.lift();
    CHECK(r.mac.presses.empty() && r.tp.idle());
    r = TapRig();
    r.hold({pt(1000, 1000)}, 100);
    for (int i = 0; i < 40; ++i) r.step({pt(1000, 1000)}, false);
    r.hold({pt(1000, 1000)}, 40);   // accepted again under a finger that was down all along
    r.lift();
    CHECK(r.mac.presses.empty() && r.tp.idle());
    r = TapRig();
    r.hold({pt(1000, 1000)}, 60);
    r.lift();
    r.hold({pt(1000, 1000)}, 320);
    CHECK(r.mac.held == 1);
    r.tp.cancel(r.out);
    r.send(r.now);
    CHECK(r.mac.held == 0 && r.tp.idle());
  }
}

// A hand: four fingers (index to little) that land and lift each at their own time, sampled every 8 ms by the tracker as the driver
// configures it. Each finger's displacement grows over the whole tap, so a finger that lands late or lifts early shows less of it.
struct Hand {
  uint64_t land[4] = {}, lift[4] = {};   // ms from the tap's start
  int32_t dx[4] = {}, dy[4] = {};        // the finger's displacement over the whole tap
};

static Hand hand(uint64_t spread, uint64_t contact)   // landing index first, lifting little finger first, over `spread` ms each
{
  Hand h;
  for (unsigned i = 0; i < 4; ++i) {
    h.land[i] = spread * i / 3;
    h.lift[i] = spread + contact + spread * (3 - i) / 3;
  }
  return h;
}

static unsigned handDoubleTap(const Hand &h, uint64_t gapMs)
{
  static Tracker tr;
  trackerReset(tr, TrackConfig{});
  FourFingerDoubleTap det;
  unsigned toggles = 0;
  uint64_t t = 1000;
  const uint64_t total = *std::max_element(h.lift, h.lift + 4);
  auto feed = [&](const std::vector<MatrixPoint> &pts) {
    trackerUpdate(tr, pts.empty() ? nullptr : pts.data(), unsigned(pts.size()), t);
    toggles += det.step(tr, t);
    t += 8;
  };
  for (unsigned tap = 0; tap < 2; ++tap) {
    const uint64_t start = t;
    while (t - start < total) {
      const uint64_t at = t - start;
      std::vector<MatrixPoint> pts;
      static constexpr int32_t kX[4] = {1200, 1450, 1700, 1930}, kY[4] = {1080, 1000, 1010, 1130};
      for (unsigned i = 0; i < 4; ++i)
        if (at >= h.land[i] && at < h.lift[i])
          pts.push_back(pt(kX[i] + int32_t(h.dx[i] * int64_t(at) / int64_t(total)), kY[i] + int32_t(h.dy[i] * int64_t(at) / int64_t(total))));
      feed(pts);
    }
    const uint64_t next = t + (tap ? 80 : gapMs);
    while (t < next) feed({});
  }
  return toggles;
}

static void testHumanDoubleTap()
{
  static constexpr double kPi = 3.14159265358979;
  // Every natural double-tap toggles once: landing and lifting over 0 to 80 ms, 60 to 150 ms of contact, gaps of 80 to 450 ms, the ring and
  // little finger rolling up to 120 px any way while the other two settle by 30 px.
  unsigned missed = 0, taps = 0;
  for (uint64_t spread : {0, 40, 80})
    for (uint64_t contact : {60, 100, 150})
      for (uint64_t gap : {80, 250, 450})
        for (int32_t roll : {0, 100, 120})
          for (unsigned dir = 0; dir < 8; ++dir) {
            Hand h = hand(spread, contact);
            const double a = dir * kPi / 4;
            const double px[4] = {-30, 30, roll * 0.85, double(roll)};
            for (unsigned i = 0; i < 4; ++i) {
              h.dx[i] = int32_t(px[i] * std::cos(a));
              h.dy[i] = int32_t(px[i] * std::sin(a));
            }
            ++taps;
            missed += handDoubleTap(h, gap) != 1;
          }
  CHECK(taps == 648 && missed == 0);

  // No gesture made twice toggles: swipes of 220 px and more in eight directions, pinches and spreads, rotations, at once and staggered.
  unsigned wrong = 0, gestures = 0;
  static constexpr int32_t kFromCentre[4][2] = {{-370, 25}, {-120, -55}, {130, -45}, {360, 75}};
  for (uint64_t spread : {0, 30, 60})
    for (uint64_t contact : {60, 120, 200})
      for (uint64_t gap : {80, 250, 450}) {
        for (int32_t travel : {220, 300, 600})
          for (unsigned dir = 0; dir < 8; ++dir) {
            Hand h = hand(spread, contact);
            for (unsigned i = 0; i < 4; ++i) {
              h.dx[i] = int32_t(travel * std::cos(dir * kPi / 4));
              h.dy[i] = int32_t(travel * std::sin(dir * kPi / 4));
            }
            ++gestures;
            wrong += handDoubleTap(h, gap) != 0;
          }
        for (double scale : {-0.7, -0.5, 0.5, 0.8}) {   // of the hand's width: 185 px and more at its outer fingers
          Hand pinch = hand(spread, contact), turn = pinch;
          for (unsigned i = 0; i < 4; ++i) {
            pinch.dx[i] = int32_t(kFromCentre[i][0] * scale);
            pinch.dy[i] = int32_t(kFromCentre[i][1] * scale);
            turn.dx[i] = int32_t(-kFromCentre[i][1] * scale);
            turn.dy[i] = int32_t(kFromCentre[i][0] * scale);
          }
          gestures += 2;
          wrong += handDoubleTap(pinch, gap) != 0;
          wrong += handDoubleTap(turn, gap) != 0;
        }
      }
  CHECK(gestures == 864 && wrong == 0);

  // One finger alone slides 11.9 mm while the others stay: neither a swipe nor a pinch by the four, and no tap either.
  Hand slide = hand(0, 100);
  slide.dx[3] = 175;
  CHECK(handDoubleTap(slide, 200) == 0);
  // A hold is no tap, and two taps too far apart are two single ones, with the same fingers.
  CHECK(handDoubleTap(hand(80, 300), 200) == 0);
  CHECK(handDoubleTap(hand(80, 100), 560) == 0);
}

static void testFourFingerDoubleTap()
{
  auto runDoubleTap = [](int32_t swipeDx, int32_t pinchDelta, uint64_t tapHoldMs, uint64_t gapMs, unsigned fingers = 4) {
    Tracker tr{};
    initTracker(tr);
    stepTracker(tr, {}, 100);
    FourFingerDoubleTap det;
    unsigned toggles = 0;
    uint64_t t = 200;

    auto tapOnce = [&](int32_t dx, int32_t pinch) {
      for (uint64_t elapsed = 0; elapsed <= tapHoldMs; elapsed += 10) {
        const int32_t fracDx = int32_t((int64_t(dx) * int64_t(elapsed)) / int64_t(tapHoldMs ? tapHoldMs : 1));
        const int32_t fracPinch = int32_t((int64_t(pinch) * int64_t(elapsed)) / int64_t(tapHoldMs ? tapHoldMs : 1));
        std::vector<MatrixPoint> pts;
        const int32_t xs[5] = {1100 - fracPinch, 1350 - fracPinch / 2, 1650 + fracPinch / 2, 1900 + fracPinch, 2150};
        const int32_t ys[5] = {1050 - fracPinch, 1000, 1000, 1050 + fracPinch, 1100};
        for (unsigned i = 0; i < fingers; ++i) pts.push_back(pt(xs[i] + fracDx, ys[i]));
        trackerUpdate(tr, pts.data(), unsigned(pts.size()), t + elapsed);
        toggles += det.step(tr, t + elapsed);
      }
      t += tapHoldMs;
      // Lift cleanly (tracker hold=3 -> lifts on 3rd empty frame)
      for (unsigned k = 1; k <= 4; ++k) {
        t += 10;
        trackerUpdate(tr, nullptr, 0, t);
        toggles += det.step(tr, t);
      }
    };

    tapOnce(swipeDx, pinchDelta);
    t += gapMs;
    tapOnce(swipeDx, pinchDelta);
    return toggles;
  };

  // 1. Clean 4-finger double-tap (80 ms hold, 120 ms gap, 15 px pad roll) -> TOGGLES ONCE!
  CHECK(runDoubleTap(15, 0, 80, 120, 4) == 1);

  // 2. 4-finger swipe (120 px, all four the same way: > 90 px common) -> MUST NOT TOGGLE!
  CHECK(runDoubleTap(120, 0, 80, 120, 4) == 0);

  // 3. Symmetric 4-finger pinch/spread (centroid stays still, outer fingers 254 px against each other > 170 px) -> MUST NOT TOGGLE!
  CHECK(runDoubleTap(0, 90, 80, 120, 4) == 0);

  // 4. Too slow inter-tap gap (540 ms > 500 ms) -> MUST NOT TOGGLE!
  CHECK(runDoubleTap(10, 0, 80, 540, 4) == 0);

  // 5. Long 4-finger hold (420 ms > 400 ms) -> MUST NOT TOGGLE!
  CHECK(runDoubleTap(10, 0, 420, 120, 4) == 0);

  // 6. 3-finger double-tap and 5-finger double-tap -> MUST NOT TOGGLE!
  CHECK(runDoubleTap(5, 0, 80, 120, 3) == 0);
  CHECK(runDoubleTap(5, 0, 80, 120, 5) == 0);

  // 7. Intervening 1-finger tap between two 4-finger taps cancels armed Tap 1 -> MUST NOT TOGGLE!
  {
    Tracker tr{};
    initTracker(tr);
    stepTracker(tr, {}, 100);
    FourFingerDoubleTap det;
    uint64_t t = 200;
    auto feed = [&](std::initializer_list<MatrixPoint> pts) {
      t += 10;
      stepTracker(tr, pts, t);
      return det.step(tr, t);
    };
    for (int i = 0; i < 4; ++i) CHECK(!feed({pt(1000, 1000), pt(1250, 1000), pt(1500, 1000), pt(1750, 1000)}));
    for (int i = 0; i < 4; ++i) CHECK(!feed({}));
    CHECK(det.armed());
    for (int i = 0; i < 3; ++i) CHECK(!feed({pt(1400, 1000)}));
    for (int i = 0; i < 4; ++i) CHECK(!feed({}));
    CHECK(!det.armed());
    for (int i = 0; i < 4; ++i) CHECK(!feed({pt(1000, 1000), pt(1250, 1000), pt(1500, 1000), pt(1750, 1000)}));
    for (int i = 0; i < 4; ++i) CHECK(!feed({}));
    CHECK(det.toggles() == 0 && det.armed());
  }
}

// The pointer stays when a finger lifts (W-615). A finger that had held a place slides 1 to 3 mm in its last frames, and macOS cannot tell:
// our fingers have one size and one pressure. Recorded fingers, through the tracker and the trackpad, as macOS gets them (mm on the glass).
struct LiftRig {
  Tracker tr{};
  VirtualTrackpad tp;
  TrackpadOut out;
  double at = 1000;
  double x = 0, y = 0;   // the finger macOS has
  LiftRig() { trackerReset(tr, TrackConfig{}); }
  void frame(const LiftingFrame &f, int32_t dx = 0)
  {
    MatrixPoint p = pt(1600 + f.x + dx, 1000 + f.y, 9);
    p.peak = f.peak;
    p.load = f.load;
    p.strong = f.peak >= 200;
    at += 1000.0 / 120;
    trackerUpdate(tr, &p, 1, uint64_t(at));
    tp.frame(tr, 0, uint64_t(at), true, out);
    if (!out.frameCount || !out.frames[0].n) return;
    x = out.frames[0].f[0].x * 236.8 / (kMtMaxX - kMtMinX + 1);
    y = -out.frames[0].f[0].y * 236.8 / (kMtMaxY - kMtMinY + 1);
  }
};
template <unsigned N>
static double liftSlide(const LiftingFrame (&f)[N])
{
  LiftRig r;
  for (unsigned i = 0; i < N - 12; ++i) r.frame(f[i]);
  CHECK(r.tp.open() == 1);   // past a tap's time: macOS has the finger
  const double x = r.x, y = r.y;
  double most = 0;
  for (unsigned i = N - 12; i < N; ++i) {
    r.frame(f[i]);
    most = std::max(most, std::hypot(r.x - x, r.y - y));
  }
  for (int i = 0; i < 4; ++i) {
    r.at += 1000.0 / 120;
    trackerUpdate(r.tr, nullptr, 0, uint64_t(r.at));
    r.tp.frame(r.tr, 0, uint64_t(r.at), true, r.out);
  }
  CHECK(r.tp.idle());
  const double finger = std::hypot(f[N - 1].x - f[N - 13].x, f[N - 1].y - f[N - 13].y) * 0.074;
  std::printf("  a finger at rest lifts: it slides %.2f mm in its last 100 ms, the trackpad's moves %.2f\n", finger, most);
  return most;
}
static void testLift()
{
  // What is left is the slide before the load falls. Seven recorded lifts, each from every third frame on (the hold of a resting finger may be
  // on or off when it lifts): 0.93 mm in the median and 1.96 at worst before W-615, 0.18 and 0.48 now.
  CHECK(liftSlide(kLiftA) < 0.6);
  CHECK(liftSlide(kLiftB) < 0.6);
  CHECK(liftSlide(kLiftC) < 0.6);

  // A flick keeps its last frames: macOS makes the momentum of them.
  {
    LiftRig r;
    double last = 0, x = 0, y = 0;
    for (const LiftingFrame &f : kFlick) {
      x = r.x;
      y = r.y;
      r.frame(f);
      last = std::hypot(r.x - x, r.y - y);
    }
    std::printf("  a flick: the trackpad's finger goes %.2f mm in its last frame\n", last);
    CHECK(last > 3.5);
  }
  // A finger that only lightens its touch, its centre sliding 1.5 mm, and goes on: no jump back, and the movement is the finger's.
  {
    LiftRig r;
    for (int i = 0; i < 60; ++i) r.frame({0, 0, 1400, 14000});
    const double x = r.x;
    double most = 0;
    for (int i = 1; i <= 4; ++i) r.frame({int16_t(5 * i), 0, 1200, int16_t(14000 - 1750 * i)});
    for (int i = 0; i < 60; ++i) {
      r.frame({20, 0, 1200, 7000});
      most = std::max(most, std::fabs(r.x - x));
    }
    CHECK(most < 0.25);
    const double from = r.x;
    double step = 0;
    for (int i = 1; i <= 120; ++i) {
      const double before = r.x;
      r.frame({int16_t(20 + 5 * i), 0, 1200, 7000});
      step = std::max(step, r.x - before);
    }
    std::printf("  a finger lightens and goes on for %.1f mm: the trackpad's %.1f, %.2f at most in a frame (the finger %.2f)\n", 600 * 0.074, r.x - from,
                step, 5 * 0.074);
    CHECK(std::fabs(r.x - from - 600 * 0.074) < 1.0 && step < 2 * 5 * 0.074);
  }
}

static void testTrackpadGpuBoost()
{
  Tracker tr{};
  initTracker(tr);
  stepTracker(tr, {}, 100);
  VirtualTrackpad tp;
  TrackpadOut out;
  pianogpuboost::ContactBoost<kScreenSlots> boost;

  // First contact asks immediately (pre-wake before HID delivery).
  stepTracker(tr, {pt(1000, 1000)}, 200);
  tp.frame(tr, 0, 200, true, out);
  CHECK(trackpadGpuBoost(boost, out, 200));

  // Stationary finger past 64 ms asks for nothing.
  for (unsigned i = 1; i <= 15; ++i) {
    stepTracker(tr, {pt(1000, 1000)}, 200 + i * 10);
    tp.frame(tr, 0, 200 + i * 10, true, out);
    CHECK(!trackpadGpuBoost(boost, out, 200 + i * 10));
  }

  // Continuous drag / two-finger scroll renews at 64 ms cadence (never every 8 ms frame).
  unsigned renewals = 0;
  for (unsigned i = 1; i <= 80; ++i) {
    const uint64_t t = 360 + i * 8;
    stepTracker(tr, {pt(1000 + int32_t(i * 6), 1000), pt(1300 + int32_t(i * 6), 1000)}, t);
    tp.frame(tr, 0, t, true, out);
    if (trackpadGpuBoost(boost, out, t)) ++renewals;
  }
  CHECK(renewals >= 8 && renewals <= 11);

  // Palm driver cancel asks for nothing and resets ContactBoost so the next contact asks immediately.
  stepTracker(tr, {pt(1480, 1000), pt(1780, 1000, 60, 1200, 4)}, 1010);
  tp.frame(tr, 0, 1010, true, out);
  CHECK(out.origin == NativeOrigin::driver && !trackpadGpuBoost(boost, out, 1010));
  for (int i = 1; i <= 5; ++i) stepTracker(tr, {}, 1010 + i * 10);
  tp.frame(tr, 0, 1060, true, out);
  stepTracker(tr, {pt(1200, 1000)}, 1070);
  tp.frame(tr, 0, 1070, true, out);
  CHECK(trackpadGpuBoost(boost, out, 1070));   // immediate onset even within 64 ms of the palm cancel
}

int main()
{
  testIdentityAndSurface();
  testOneEuroFilter();
  testRotationsAndIsotropy();
  testVirtualTrackpadLifecycleAndRetry();
  testTaps();
  testOneFingerAfterThreeFingerDrag();
  testFourFingerDoubleTap();
  testHumanDoubleTap();
  testLift();
  testTrackpadGpuBoost();
  if (failures) {
    std::printf("touch_trackpad_host: %d checks, %d failure(s)\n", checks, failures);
    return 1;
  }
  std::printf("touch_trackpad_host: %d checks passed\n", checks);
  return 0;
}
