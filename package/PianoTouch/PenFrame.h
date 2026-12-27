// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos commit 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
// drivers/board/erhai/touch/PenFrame.h (its own origin: lenzhang/UniXNU-xiaomipad8pro 751a0a12a6169c1af1d1d9f3e2b7ae2a8bd004cb).
// Adapted for piano: the NT36532E gives no finished pen block, so PenSolver.h stands where decodePen stood, the tip's force and the
// side buttons come from the pen's Bluetooth reports (PenForce, after xiaomipad-8pro-mainline a43f79c27444, device/piano-thp/src/pen.cpp
// and nvt_stylus_core.cpp report5), and the scan is on or off for one pen, the M80p.
#ifndef PIANO_TOUCH_PEN_FRAME_H
#define PIANO_TOUCH_PEN_FRAME_H
#include <stddef.h>
#include <stdint.h>
#include "PenSolver.h"

namespace pianotouch::stylus {

template <class T> constexpr T clamp(T x, T lo, T hi) { return x < lo ? lo : x > hi ? hi : x; }

constexpr uint8_t kTip = 1u << 0, kBarrel = 1u << 1, kUpperBarrel = 1u << 2;
constexpr int32_t kXMax = kPenPixels60 * 100 - 1, kYMax = kPenPixels40 * 100 - 1;   // the landscape panel in 1/100 pixel
constexpr int32_t kPressureMax = 8191, kTiltMax = 60;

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
// leaving the same time (drivers/hid/hid-uclogic-core.c, inrange_timer), and the reference drops a pressure as old as this.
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

// The M80p's reports as macOS's Bluetooth stack hands them on, the report ID first: 5, 15 bytes, the tip's force after the ID; 2, two
// bytes, the side button held (0 none). The usages are a keyboard's Page Down and Page Up.
constexpr uint16_t kPenVendorId = 0x0022, kPenProductId = 0x4d80;
constexpr uint8_t kForceReport = 5, kButtonReport = 2;
constexpr size_t kForceReportBytes = 15, kButtonReportBytes = 2;
constexpr uint8_t kLowerButtonUsage = 0x4e, kUpperButtonUsage = 0x4b;

// Filled by the Bluetooth side, taken by the frame thread, one force a frame: the caller holds a lock.
struct PenForce {
  static constexpr unsigned kQueue = 10;   // the original's, whose oldest goes
  struct Entry {
    uint64_t ms = 0;
    int32_t force = 0;
  };
  Entry queue[kQueue], last;
  unsigned count = 0;
  bool have = false;
  uint8_t buttons = 0;

  bool report(const uint8_t *data, size_t bytes, uint64_t nowMs)
  {
    if (bytes == kButtonReportBytes && data[0] == kButtonReport) {
      buttons = data[1] == kLowerButtonUsage ? kBarrel : data[1] == kUpperButtonUsage ? kUpperBarrel : 0;
      return true;
    }
    if (bytes != kForceReportBytes || data[0] != kForceReport) return false;
    const int32_t force = data[1] | data[2] << 8;
    if (force > kPressureMax) return false;
    if (count == kQueue) drop();
    queue[count++] = {nowMs, force};
    return true;
  }
  // The force at a frame of nowMs. A force that stopped coming is none: the tip lifts, it does not stay down.
  int32_t take(uint64_t nowMs)
  {
    if (count && queue[0].ms <= nowMs) {
      last = queue[0];
      have = true;
      drop();
    }
    return have && last.ms <= nowMs && nowMs - last.ms <= kPenGoneMs ? last.force : 0;
  }
  void reset() { *this = {}; }

private:
  void drop()
  {
    --count;
    for (unsigned n = 0; n < count; ++n) queue[n] = queue[n + 1];
  }
};

// Whether the controller scans for a pen, against whether it should. A command it did not take is not sent again until something
// changes: the fingers go on without the pen.
struct PenScan {
  bool known = false, applied = false, failed = false, tried = false;

  bool due(bool want)
  {
    if (known && applied == want) return failed = false;   // the pen went: its return is a change
    return !(failed && tried == want);
  }
  void done(bool want, bool ok)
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
      applied = false;
    } else if (applied) {
      known = false;
    }
  }
};

}  // namespace pianotouch::stylus
#endif
