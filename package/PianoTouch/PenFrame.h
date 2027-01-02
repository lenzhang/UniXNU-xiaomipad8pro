// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos commit 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
// drivers/board/erhai/touch/PenFrame.h (its own origin: lenzhang/UniXNU-xiaomipad8pro 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb).
// Adapted for piano: the NT36532E gives no finished pen block, so PenSolver.h stands where decodePen stood, the tip's force and the
// side buttons come from the pen's Bluetooth reports (PenForce, after xiaomipad-8pro-mainline a43f79c27444, device/piano-thp/src/pen.cpp
// and nvt_stylus_core.cpp report5), and the scan is off or for one of the pens' models (PenKind.h).
#ifndef PIANO_TOUCH_PEN_FRAME_H
#define PIANO_TOUCH_PEN_FRAME_H
#include <stddef.h>
#include <stdint.h>
#include "PenKind.h"
#include "PenSolver.h"

namespace pianotouch::stylus {

template <class T> constexpr T clamp(T x, T lo, T hi) { return x < lo ? lo : x > hi ? hi : x; }

constexpr uint8_t kTip = 1u << 0, kBarrel = 1u << 1, kUpperBarrel = 1u << 2;
constexpr int32_t kXMax = kPenPixels60 * 100 - 1, kYMax = kPenPixels40 * 100 - 1;   // the landscape panel in 1/100 pixel
constexpr int32_t kPressureMax = 8191, kTiltMax = 60;
constexpr int32_t kTabletTiltFull = 90;   // degrees at a tablet event's full scale, not the pen's 60: IOHIDEventService.cpp's (apple-oss IOHIDFamily)

struct PenAxes {
  uint8_t flags = 0;
  int32_t pressure = 0, tiltX = 0, tiltY = 0;
};

struct PanelPoint { int32_t x = 0, y = 0; };

struct PenSample {
  PanelPoint point;
  PenAxes axes;
};

// How the electrodes lie on the panel: the fingers' own orientation (TouchMatrix.h chooseOrientation), for both use the same ones.
struct PenPanel {
  bool flipX = false, flipY = false;
};

// The solver's portrait point and lean on the landscape panel.
inline PenSample mapPen(const PenPosition &pen, PenPanel panel)
{
  PenSample s;
  const int32_t x = clamp(pen.y, int32_t{0}, kXMax), y = clamp(pen.x, int32_t{0}, kYMax);
  s.point = {panel.flipX ? kXMax - x : x, panel.flipY ? kYMax - y : y};
  s.axes.tiltX = clamp(panel.flipX ? -pen.leanY : pen.leanY, -kTiltMax, kTiltMax);
  s.axes.tiltY = clamp(panel.flipY ? -pen.leanX : pen.leanX, -kTiltMax, kTiltMax);
  return s;
}

// WindowServer turns the position of a pen with the display (SkyLight, WSHIDUpdateCursorLocationToDeviceScaledPoint) and passes the
// tilt on as it is, so the position stays in the panel's axes and only the tilt turns here, clockwise.
inline void turnTilt(PenAxes &a, uint32_t degrees)
{
  const int32_t tx = a.tiltX, ty = a.tiltY;
  switch (degrees) {
  case 90:  a.tiltX = -ty; a.tiltY = tx; break;
  case 180: a.tiltX = -tx; a.tiltY = -ty; break;
  case 270: a.tiltX = ty; a.tiltY = -tx; break;
  }
}

// Without a frame for this long the pen is gone: the frame of its leaving was lost. Linux gives a tablet that never reports the
// leaving the same time (drivers/hid/hid-uclogic-core.c, inrange_timer).
constexpr uint32_t kPenGoneMs = 100;

struct PenRange {
  bool near = false;
  uint64_t lastMs = 0;
  uint32_t longestGapMs = 0, lost = 0;

  void frame(uint64_t nowMs)
  {
    if (near && nowMs - lastMs > longestGapMs) longestGapMs = uint32_t(nowMs - lastMs);
    near = true;
    lastMs = nowMs;
  }
  // True once, when the frames stopped.
  bool expire(uint64_t nowMs)
  {
    if (!near || nowMs - lastMs < kPenGoneMs) return false;
    near = false;
    ++lost;
    return true;
  }
};

// A pen's reports as macOS's Bluetooth stack hands them on, the report ID first: 5, the tip's force after the ID (15 bytes in all); 2, two
// bytes, the side button held (0 none). Which usage is which button, and how hard the hardest press is, is the pen's kind (PenKind.h).
constexpr size_t kForceReportLeast = 3, kButtonReportBytes = 2, kReportHead = 15;   // the last: how much of a report the driver reads

// What came from the pen since the start of macOS, for a report of a problem.
struct PenCounts {
  static constexpr unsigned kSteps = 6;
  static constexpr uint32_t kStepMs[kSteps - 1] = {5, 10, 14, 19, 36};   // between the radio link's 7.5, 11.25, 15 and 30 ms
  static constexpr uint32_t kRateSpanMs = 500;
  uint32_t byId[8] = {}, other = 0, refused = 0;   // refused: a force past the pen's range
  int32_t hardest = 0;                             // as the pen sent it
  // Between two forces with the tip down: the longest pause, how many of which length, and the forces a second over the last half
  // second of them, now and at its lowest.
  uint32_t longestGapMs = 0, steps[kSteps] = {}, hz = 0, lowestHz = 0, span = 0, spanSteps = 0;
  uint64_t lastMs = 0;
  bool down = false;

  void step(uint32_t ms)
  {
    if (ms > longestGapMs) longestGapMs = ms;
    unsigned k = 0;
    while (k < kSteps - 1 && ms >= kStepMs[k]) ++k;
    ++steps[k];
    span += ms;
    ++spanSteps;
    if (span < kRateSpanMs) return;
    hz = (spanSteps * 1000 + span / 2) / span;
    if (!lowestHz || hz < lowestHz) lowestHz = hz;
    span = spanSteps = 0;
  }
};

// The newest of the pen's forces. Filled by the Bluetooth side, read by the frame thread: the caller holds a lock. It says how hard the tip
// presses and never whether: the radio link may bring it late (GitHub #60), and the panel says that in the frame itself (StylusFrame.h hover).
struct PenForce {
  struct Entry {
    uint64_t ms = 0;
    int32_t force = 0;
    uint64_t noneMs = 0;   // the first of the zeros that go on until now; 0 while it presses
  };
  Entry newest;
  uint8_t buttons = 0;
  const PenKind *kind = penKindAt(0);
  PenCounts counts;

  // DATA has the report's first kReportHead bytes, BYTES is its whole length.
  bool report(const uint8_t *data, size_t bytes, uint64_t nowMs)
  {
    if (!bytes) return false;
    ++(data[0] < 8 ? counts.byId[data[0]] : counts.other);
    if (bytes == kButtonReportBytes && data[0] == kPenButtonReport) {
      const uint8_t usage = data[1];
      buttons = !usage ? 0 : usage == kind->lower[0] || usage == kind->lower[1] ? kBarrel :
                usage == kind->upper[0] || usage == kind->upper[1] ? kUpperBarrel : 0;
      return true;
    }
    if (bytes < kForceReportLeast || data[0] != kPenForceReport) return false;
    const int32_t raw = data[1] | data[2] << 8;
    if (raw > kind->forceMost) return ++counts.refused, false;
    if (raw > counts.hardest) counts.hardest = raw;
    if (counts.down && raw) counts.step(uint32_t(nowMs - counts.lastMs));
    counts.down = raw;
    counts.lastMs = nowMs;
    newest = {nowMs, (raw * kPressureMax + kind->forceMost - 1) / kind->forceMost,   // the lightest touch stays one
              raw ? 0 : newest.noneMs ? newest.noneMs : nowMs};
    return true;
  }
  // What is not of the stream of frames stays: whose reports they are, and the counts.
  void reset()
  {
    newest = {};
    buttons = counts.down = 0;
  }
};

// Which model of pen the controller scans for (0: none), against which it should. A command it did not take is not sent again until
// something changes: the fingers go on without the pen.
struct PenScan {
  bool known = false, failed = false;
  uint8_t applied = 0, tried = 0;

  bool due(uint8_t want)
  {
    if (known && applied == want) return failed = false;   // the pen went: its return is a change
    return !(failed && tried == want);
  }
  void done(uint8_t want, bool ok)
  {
    tried = want;
    failed = !ok;
    if (!ok) return;
    known = true;
    applied = want;
  }
  // The controller came back: from a download its start sequence turned the scan off (taken) or not; one that kept its state may
  // have lost the scan with the panel.
  void restarted(bool downloaded, bool offTaken)
  {
    failed = false;
    if (downloaded) {
      known = offTaken;
      applied = 0;
    } else if (applied) {
      known = false;
    }
  }
};

}  // namespace pianotouch::stylus
#endif
