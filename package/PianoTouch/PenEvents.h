// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos commit 8ba1bacd308cd8c9f370867ffa0f331450a854c4,
// drivers/board/erhai/touch/PenEvents.h. Adapted for piano: the panel's size, the M80p's second side button and no eraser (the pen has
// none), and PenInput, which holds what the donor's driver class held.
// What the desktop gets of the pen: one frame in, the tablet and mouse events of it out. Kernel independent, so that
// tests/stylus_hid_host.cpp runs it on the host; PianoPenService packs and dispatches the events.
#ifndef PIANO_TOUCH_PEN_EVENTS_H
#define PIANO_TOUCH_PEN_EVENTS_H
#include "PenFrame.h"
#include "StylusFrame.h"

namespace pianotouch::stylus {

// How far a tap wanders, and the next of a double-click lands beside it: 8 dp of 1/160 inch (Android ViewConfiguration.java,
// TOUCH_SLOP), 1.27 mm, in 1/100 of the panel's 74 um pixels (TouchScreenHid.h kScreenPhysW).
constexpr int32_t kTapSlop = 1716;

struct PenEvent {
  enum Kind : uint8_t { Enter, Leave, Move, Down, Drag, Up } kind;
  bool right;
  uint16_t press;     // the number a down shares with its drags and its up
  int32_t clicks;     // 0 once the press wandered: a stroke, not a click
  PenSample sample;   // in the panel's axes
};

class PenTracker {
  PenSample last{};
  PanelPoint tap{};
  uint64_t tapMs = 0;
  int32_t clicks = 0;
  uint16_t press = 0;
  bool near = false, down = false, right = false;

  PenEvent event(PenEvent::Kind kind) const { return {kind, right, press, clicks, last}; }
  bool beside() const
  {
    const int32_t dx = last.point.x - tap.x, dy = last.point.y - tap.y;
    return dx <= kTapSlop && dx >= -kTapSlop && dy <= kTapSlop && dy >= -kTapSlop;
  }

public:
  template <class Emit> void frame(const PenSample &sample, uint64_t nowMs, uint32_t clickMs, Emit emit)
  {
    const bool tip = sample.axes.flags & kTip, barrel = sample.axes.flags & kBarrel;
    last = sample;
    if (!near) {
      near = true;
      emit(event(PenEvent::Enter));
    }
    if (down) {
      down = tip;
      if (!beside()) clicks = 0;
      emit(event(tip ? PenEvent::Drag : PenEvent::Up));
    } else if (tip) {
      clicks = clicks && barrel == right && nowMs - tapMs < clickMs && beside() ? clicks + 1 : 1;
      down = true;
      right = barrel;
      press = press % INT16_MAX + 1;
      tap = last.point;
      tapMs = nowMs;
      emit(event(PenEvent::Down));
    } else {
      emit(event(PenEvent::Move));
    }
  }

  // False when the pen was not near.
  template <class Emit> bool leave(Emit emit)
  {
    if (!near) return false;
    last.axes.flags = 0;
    last.axes.pressure = 0;
    if (down) emit(event(PenEvent::Up));
    emit(event(PenEvent::Leave));
    near = down = false;
    return true;
  }
};

// The bits of the float value/max, 0..1: the kernel is built without floating point.
constexpr uint32_t unitFloat(uint32_t value, uint32_t max)
{
  if (!value) return 0;
  if (value >= max) return 0x3f800000;
  unsigned shift = 23;
  while (((uint64_t(value) << shift) / max) >> 23 == 0) ++shift;
  return ((150 - shift) << 23) | (uint32_t((uint64_t(value) << shift) / max) & 0x7fffff);
}

// The pen on the frame thread: a type-29 packet in, its events out.
class PenInput {
public:
  explicit constexpr PenInput(const PenCalibration &calibration) : solver(calibration) {}
  bool near() const { return range.near; }

  // force and buttons: PenForce's at this frame. degrees: the display's rotation, latched while the pen is near.
  template <class Emit> void frame(const uint8_t *packet, const StylusFrameInfo &info, int32_t force, uint8_t buttons, uint64_t nowMs,
                                   PenPanel panel, uint32_t degrees, uint32_t clickMs, Emit emit)
  {
    planes.read(packet);
    PenPosition pen;
    if (!solver.process({planes.tip40, planes.tip60, planes.ring40, planes.ring60, info.rate, info.special}, pen)) return;
    if (!pen.active) {   // a frame without the pen's signal: it left
      releases += leave(emit);
      return;
    }
    if (!range.near) leanX = leanY = 0;
    if (pen.tilt) {
      leanX = pen.leanX;
      leanY = pen.leanY;
    } else {   // the ring's signal is lost before the tip's: the pen leans as it did
      pen.leanX = leanX;
      pen.leanY = leanY;
    }
    PenSample sample = mapPen(pen, panel);
    sample.axes.pressure = force;
    sample.axes.flags = uint8_t((force ? kTip : 0) | buttons);
    place(sample, nowMs, degrees, clickMs, emit);
  }
  // A pen at a place of the panel: a frame's, or a script's (TouchInject.h).
  template <class Emit> void place(PenSample sample, uint64_t nowMs, uint32_t degrees, uint32_t clickMs, Emit emit)
  {
    if (!range.near) angle = degrees;
    turnTilt(sample.axes, angle);
    range.frame(nowMs);
    ++frames;
    tracker.frame(sample, nowMs, clickMs, emit);
  }
  template <class Emit> bool expire(uint64_t nowMs, Emit emit) { return range.expire(nowMs) && tracker.leave(emit); }
  template <class Emit> bool leave(Emit emit)
  {
    range.near = false;
    return tracker.leave(emit);
  }
  // The frames before and after are not of one stream: a sleep, the controller's restart, another connection.
  void restart() { solver.reset(); }
  void recalibrate(const PenCalibration &calibration) { solver.recalibrate(calibration); }

  PenRange range;
  uint32_t frames = 0, releases = 0;

private:
  PenSolver solver;
  PenTracker tracker;
  StylusPlanes planes{};
  uint32_t angle = 0;
  int32_t leanX = 0, leanY = 0;
};

}  // namespace pianotouch::stylus
#endif
