// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bare-screen Virtual Trackpad mode, integer 1-Euro pointer stabilization, and 4-finger double-tap mode switch for PianoTouch.
//
// Reuses MtHid.h's Apple Multitouch Trackpad family 0x81 model (0x05AC / 0x0281, version 0x0804) on a dedicated built-in
// LocationID ('PTM' = 0x50544d00, distinct from PianoKeyboardMT's 'PKM' = 0x504b4d00) so System Settings -> Trackpad
// exposes all 11 multi-finger gestures even when no physical keyboard cover is attached.
//
// Default mode at boot is Direct Touch (kTouchModeDirect = 0). A 4-finger double-tap on the glass (FourFingerDoubleTap
// below: sized for a hand whose fingers land and lift one after another, with 4-finger swipes and pinches excluded) OR writing
// sysctl machdep.piano_touch_mode (0 = Direct Touch, 1 = Virtual Trackpad) atomically finishes active contacts and
// hot-switches between Direct Touch and Virtual Trackpad. Piano Monitor shows each change (W-646). While the screen is locked the glass
// is a touch screen, and no tap changes that (PianoTouch::lockChanged).
//
// The driver clicks itself (W-444): glass cannot be pressed, and "Tap to click" is the user's preference for every trackpad (macOS writes
// it over a personality's defaults), off by default. See VirtualTrackpad.
//
// Integer-only (-mgeneral-regs-only safe), no heap allocation, header-only. A TrackpadOut is about 1.6 KiB with the router's scratch
// arrays: PianoTouch keeps one (TrackpadBuffers), so that none of it is on the 16 KiB kernel stack that IOHIDFamily and the multitouch
// driver need too.
#ifndef PIANO_TOUCH_TRACKPAD_H
#define PIANO_TOUCH_TRACKPAD_H
#include <stdint.h>
#include "MtHid.h"
#include "TouchNative.h"
#include "TouchTrack.h"

namespace pianotouch {

constexpr uint32_t kTouchModeDirect = 0, kTouchModeTrackpad = 1;
constexpr uint32_t kMtTouchLocationId = 0x50544d00;   // 'PTM' (distinct from cover 'PKM' = 0x504b4d00)
// Isotropic square surface matching the panel's long side (3200 * 74 um = 236.80 mm = 23680 in 0.01 mm),
// so 1 mm of horizontal or vertical finger motion equals 1 mm on the virtual trackpad in all 4 display rotations.
constexpr uint32_t kMtTouchSide01Mm = 23680;
constexpr MtSurface kMtTouchSurface = {kMtTouchSide01Mm, kMtTouchSide01Mm};
constexpr const char *kTouchModeProperty = "piano-touch-mode";
constexpr const char *kTouchModeSysctl = "machdep.piano_touch_mode";

// Integer Q10 sub-pixel 1-Euro low-pass filter (1024 units = 1 panel pixel, ~0.072 um).
// Eliminates 1-3 px stationary THP electrode jitter (f_c,min = 1.5 Hz) while opening smoothly at speed
// (beta ~ 0.04 Hz / (px/s)) with an isotropic scalar cutoff so diagonal cursor movements never curve.
struct OneEuro2D {
  static constexpr int32_t kShift = 10;
  static constexpr int64_t kTauDerivativeMs = 159;     // 1 / (2 * pi * 1.0 Hz) in ms
  static constexpr int64_t kOmegaMinMrad = 9425;       // 2 * pi * 1.5 Hz in mrad/s
  static constexpr int64_t kBetaMradPerPxSec = 250;    // 2 * pi * 0.0398 Hz / (px/s) in mrad/s

  int32_t xQ10 = 0, yQ10 = 0;
  int32_t vx = 0, vy = 0;   // smoothed velocity in panel px/s
  int32_t offX = 0, offY = 0;   // panel pixels: the slide of a finger that seemed to lift and did not (stay), never given
  uint64_t lastMs = 0;
  bool primed = false;

  // A finger slower than this (37 mm/s) that loses its load is taken to lift where it is. A faster one is a stroke that ends in a
  // flick: its last frames carry the speed macOS makes momentum from.
  static constexpr int32_t kSlowPxPerSec = 500;

  void reset() { *this = {}; }
  bool slow() const { return vx * int64_t(vx) + vy * int64_t(vy) < int64_t(kSlowPxPerSec) * kSlowPxPerSec; }

  void start(int32_t rawX, int32_t rawY, uint64_t nowMs)
  {
    xQ10 = rawX << kShift;
    yQ10 = rawY << kShift;
    vx = vy = 0;
    offX = offY = 0;
    lastMs = nowMs;
    primed = true;
  }

  // The finger is at (rawX, rawY) and counts as where it was. If it goes on, it goes on from there: a trackpad gives movement, not places.
  void stay(int32_t rawX, int32_t rawY, uint64_t nowMs)
  {
    offX = (xQ10 >> kShift) - rawX;
    offY = (yQ10 >> kShift) - rawY;
    lastMs = nowMs;
  }

  void step(int32_t rawX, int32_t rawY, uint64_t nowMs)
  {
    if (!primed) {
      start(rawX, rawY, nowMs);
      return;
    }
    const uint64_t delta = nowMs > lastMs ? nowMs - lastMs : 1;
    const int64_t dtMs = delta > 100 ? 100 : (delta ? int64_t(delta) : 1);
    lastMs = nowMs;

    const int32_t targetX = (rawX + offX) * (1 << kShift), targetY = (rawY + offY) * (1 << kShift);
    const int32_t rawVx = int32_t((int64_t(targetX - xQ10) * 1000) / (dtMs << kShift));
    const int32_t rawVy = int32_t((int64_t(targetY - yQ10) * 1000) / (dtMs << kShift));
    vx += int32_t((int64_t(rawVx - vx) * dtMs) / (dtMs + kTauDerivativeMs));
    vy += int32_t((int64_t(rawVy - vy) * dtMs) / (dtMs + kTauDerivativeMs));

    const int32_t ax = vx < 0 ? -vx : vx, ay = vy < 0 ? -vy : vy;
    const int64_t speed = ax > ay ? int64_t(ax) + (ay >> 1) : int64_t(ay) + (ax >> 1);
    const int64_t num = dtMs * (kOmegaMinMrad + kBetaMradPerPxSec * speed);
    const int64_t alphaQ16 = (num << 16) / (num + 1000000);

    xQ10 += int32_t((alphaQ16 * int64_t(targetX - xQ10)) >> 16);
    yQ10 += int32_t((alphaQ16 * int64_t(targetY - yQ10)) >> 16);
  }
};

// Map Q10 panel coordinates (0..kPanelW<<10, 0..kPanelH<<10, Y down) through display rotation (0/90/180/270 CW)
// onto MtHid's isotropic square surface (-4067..4067 X right, -2603..2603 Y up).
inline void panelQ10ToMt(int32_t xQ10, int32_t yQ10, uint32_t rotation, int32_t &mtX, int32_t &mtY)
{
  constexpr int32_t kW10 = kPanelW << OneEuro2D::kShift;
  constexpr int32_t kH10 = kPanelH << OneEuro2D::kShift;
  const int32_t cx = xQ10 < 0 ? 0 : xQ10 >= kW10 ? kW10 - 1 : xQ10;
  const int32_t cy = yQ10 < 0 ? 0 : yQ10 >= kH10 ? kH10 - 1 : yQ10;
  int32_t dx = cx, dy = cy, dw = kW10, dh = kH10;
  switch (rotation) {
  case 90:
    dx = kH10 - 1 - cy;
    dy = cx;
    dw = kH10;
    dh = kW10;
    break;
  case 180:
    dx = kW10 - 1 - cx;
    dy = kH10 - 1 - cy;
    break;
  case 270:
    dx = cy;
    dy = kW10 - 1 - cx;
    dw = kH10;
    dh = kW10;
    break;
  default:
    break;
  }
  const int64_t offX = int64_t(2) * dx - (dw - 1);
  const int64_t offY = int64_t(2) * dy - (dh - 1);   // positive = down on screen; negate for MtHid Y-up
  const int32_t sx = int32_t((offX * kMtMaxX) / kW10);
  const int32_t sy = int32_t((-offY * kMtMaxY) / kW10);
  mtX = sx < kMtMinX ? kMtMinX : sx > kMtMaxX ? kMtMaxX : sx;
  mtY = sy < kMtMinY ? kMtMinY : sy > kMtMaxY ? kMtMaxY : sy;
}

// Monotonic 21-bit millisecond timestamp clock for MtHid frames (6 ms minimum scan spacing on coalesced bursts,
// >= 1 ms step across multi-frame lift/gone/empty release sequences).
struct TrackpadClock {
  static constexpr uint64_t kMinScanMs = 6;
  bool started = false;
  uint64_t epochMs = 0, lastMs = 0;
  int64_t aheadTenths = 0;

  void reset() { *this = {}; }

  void beginFrame(uint64_t nowMs)
  {
    if (!started) epochMs = nowMs;
    const uint64_t rel = nowMs > epochMs ? nowMs - epochMs : 0;
    const uint64_t earliest = lastMs + kMinScanMs;
    aheadTenths = started && earliest > rel ? int64_t(10 * (earliest - rel)) : 0;
  }

  uint32_t next(uint64_t nowMs, uint32_t dtMs = 0)
  {
    if (!started) epochMs = nowMs;
    const uint64_t rel = (nowMs > epochMs ? nowMs - epochMs : 0) + dtMs;
    const uint64_t ms = uint64_t(int64_t(10 * rel) + aheadTenths) / 10;
    lastMs = started && ms <= lastMs ? lastMs + 1 : ms;
    started = true;
    return uint32_t(lastMs);
  }
};

constexpr unsigned kTrackpadMaxFrames = 4;

constexpr uint8_t kTrackpadPrimary = 1, kTrackpadSecondary = 2;

struct TrackpadFrame {
  MtFinger f[kMtMaxFingers] = {};
  unsigned n = 0;
  uint8_t button = 0;   // held in this frame (kTrackpadPrimary, kTrackpadSecondary)
  uint32_t dtMs = 0;
};

// The frame's report. AppleMultitouchTrackpadHIDEventDriver (27.3) takes the buttons, header byte 1, only while bit 1 of header byte 7 is
// clear, and releases them itself at the next report that has it set. mtFrame always sets it: the cover's buttons go another way.
inline unsigned trackpadReport(const TrackpadFrame &fr, uint32_t ms, uint8_t out[kMtMaxReport])
{
  const unsigned length = mtFrame(fr.f, fr.n, 0, ms, out);
  if (fr.button) {
    out[1] = fr.button;
    out[7] &= uint8_t(~2u);
  }
  return length;
}

struct TrackpadOut {
  NativeOrigin origin = NativeOrigin::driver;
  unsigned frameCount = 0;
  bool landed = false;   // a touch began that may be a tap: nothing to send yet, but the GPU can wake
  TrackpadFrame frames[kTrackpadMaxFrames] = {};
  // VirtualTrackpad::frame()'s scratch, nothing to send.
  MtFinger lifted[kMtMaxFingers] = {}, next[kMtMaxFingers] = {};
  OneEuro2D nextFilters[kMtMaxFingers] = {};

  // Empty, in place (`= {}` may build a temporary on the stack); fingers past a frame's n are never read.
  void clear()
  {
    origin = NativeOrigin::driver;
    frameCount = 0;
    landed = false;
    for (TrackpadFrame &fr : frames) {
      fr.n = 0;
      fr.button = 0;
      fr.dtMs = 0;
    }
  }
};

// PianoTouch's own, one zeroed allocation (its class is close to the 16 KiB a typed kernel allocation may have): the frames on their way
// to macOS, and the touch screen's cancel at a mode switch.
struct TrackpadBuffers {
  TrackpadOut out;
  NativeOut cancel;
};

// Virtual Trackpad router: maps 1..10 followed non-palm fingers through OneEuro2D + rotation onto MtHid frames.
//
// Taps: a touch of one or two fingers is kept back while it may still be a tap. If it is one, macOS gets the click alone (one finger the
// primary button, two the secondary): the pointer cannot move before it, and macOS's own tap to click, when the user has it on, sees no
// tap to click a second time. Otherwise the fingers land for macOS where they are by then. A finger that lands where and soon after a
// one-finger tap was, and stays or moves, holds the primary button until the glass is clear: a drag.
class VirtualTrackpad {
 public:
  // 64 px (4.7 mm): on this glass taps ended 6 to 70 px from where they landed (docs/drivers/touch.md, 2026-11-12). The times are the
  // cover's 220 ms, and 500 ms for two fingers (taps of 517 to 526 ms were seen), with the 40 ms the tracker may see a lift late.
  static constexpr int32_t kTapTravelPx = 64;
  static constexpr uint64_t kTapMs = 260, kTwoFingerTapMs = 540;
  static constexpr uint64_t kDragGapMs = 300;
  void reset()
  {
    clearSlots();
    forgetTaps();
    blocked_ = false;
    framesSent_ = cancels_ = palms_ = 0;
  }

  bool idle() const { return count_ == 0 && tapFingers_ == 0 && !blocked_; }
  unsigned open() const { return count_; }
  uint32_t framesSent() const { return framesSent_; }
  uint32_t cancels() const { return cancels_; }
  uint32_t palms() const { return palms_; }

  // The end of a gesture, frame `step` of kEndFrames: every finger lifts, 10 ms later is gone, 10 ms later an empty frame ends it.
  static constexpr unsigned kEndFrames = 3;
  static void endFrame(const MtFinger *set, unsigned n, unsigned step, TrackpadFrame &fr)
  {
    fr.n = 0;
    fr.button = 0;
    fr.dtMs = 10 * step;
    if (step >= 2) return;
    for (unsigned i = 0; i < n && i < kMtMaxFingers; ++i) {
      MtFinger &f = fr.f[fr.n++];
      f = set[i];
      f.state = step ? kMtStateGone : kMtStateLift;
      if (step) f.type = kMtTypeUndefined;
      f.major = f.minor = f.size = f.pressure = 0;
    }
  }

  static void makeEndSequence(const MtFinger *set, unsigned n, NativeOrigin origin, TrackpadOut &out)
  {
    out.clear();
    out.origin = origin;
    if (!n) return;
    while (out.frameCount < kEndFrames) {
      endFrame(set, n, out.frameCount, out.frames[out.frameCount]);
      ++out.frameCount;
    }
  }

  void cancel(TrackpadOut &out)
  {
    out.clear();
    blocked_ = false;
    forgetTaps();
    if (!count_) return;
    cancels_ += count_;
    makeEndSequence(fingers_, count_, NativeOrigin::driver, out);
    framesSent_ += out.frameCount;
    clearSlots();
  }

  void frame(const Tracker &tr, uint32_t rotation, uint64_t nowMs, bool accepting, TrackpadOut &out)
  {
    out.clear();
    if (!accepting) {
      cancel(out);
      return;
    }
    unsigned activeTotal = 0;
    bool palmOnGlass = false;
    const Track *active[kMaxTracks] = {};
    unsigned activeNonPalm = 0;
    for (const Track &t : tr.t) {
      if (t.state != TrackState::active) continue;
      bool sent = false;
      for (unsigned i = 0; i < count_; ++i) sent = sent || trackIds_[i] == t.id;
      if (faintPalm(t) && !sent) continue;
      ++activeTotal;
      if (t.palm) palmOnGlass = true;
      else if (activeNonPalm < kMaxTracks) active[activeNonPalm++] = &t;
    }
    if (blocked_) {
      if (activeTotal == 0) blocked_ = false;
      return;
    }
    if (palmOnGlass) {
      forgetTaps();
      if (count_ > 0) {
        ++palms_;
        cancels_ += count_;
        makeEndSequence(fingers_, count_, NativeOrigin::driver, out);
        framesSent_ += out.frameCount;
        clearSlots();
      }
      blocked_ = activeTotal > 0;
      return;
    }

    if (count_ == 0) {
      if (activeNonPalm == 0) {
        if (tapFingers_) click(nowMs, out);
        return;
      }
      if (mayBeTap(active, activeNonPalm, nowMs, out)) return;
      drag_ = nextDrags_ && tapFingers_ == 1 && activeNonPalm == 1;
      forgetTaps();
    }

    // Identify previously tracked contacts that lifted in this frame.
    MtFinger *const lifted = out.lifted;
    unsigned liftedCount = 0;
    bool stillHere[kMtMaxFingers] = {};
    for (unsigned i = 0; i < count_; ++i) {
      for (unsigned j = 0; j < activeNonPalm; ++j) {
        if (active[j]->id == trackIds_[i]) {
          stillHere[i] = true;
          break;
        }
      }
      if (!stillHere[i]) lifted[liftedCount++] = fingers_[i];
    }

    // All fingers lifted: emit the 3-frame Lift -> Gone -> Empty sequence immediately so gestures complete (and a drag's button is up).
    if (activeNonPalm == 0) {
      makeEndSequence(fingers_, count_, NativeOrigin::finger, out);
      framesSent_ += out.frameCount;
      clearSlots();
      return;
    }

    // Update surviving contacts and allocate sticky MT finger IDs / types for newly landed contacts.
    uint8_t nextIds[kMtMaxFingers] = {};
    MtFinger *const nextFingers = out.next;
    OneEuro2D *const nextFilters = out.nextFilters;
    unsigned nextCount = 0;

    for (unsigned j = 0; j < activeNonPalm && nextCount < kMtMaxFingers; ++j) {
      const Track &t = *active[j];
      int existing = -1;
      for (unsigned i = 0; i < count_; ++i) {
        if (stillHere[i] && trackIds_[i] == t.id) {
          existing = int(i);
          break;
        }
      }
      if (existing >= 0) {
        nextFilters[nextCount] = filters_[existing];
        OneEuro2D &filter = nextFilters[nextCount];
        if (t.leaving && filter.slow()) filter.stay(t.steadyX, t.steadyY, nowMs);
        else filter.step(t.steadyX, t.steadyY, nowMs);
        nextFingers[nextCount] = fingers_[existing];
        nextFingers[nextCount].state = kMtStateTouching;
      } else {
        nextFilters[nextCount].start(t.steadyX, t.steadyY, nowMs);
        nextFingers[nextCount] = allocFinger(nextFingers, nextCount);
      }
      panelQ10ToMt(nextFilters[nextCount].xQ10, nextFilters[nextCount].yQ10, rotation,
                   nextFingers[nextCount].x, nextFingers[nextCount].y);
      nextIds[nextCount] = t.id;
      ++nextCount;
    }

    count_ = nextCount;
    for (unsigned i = 0; i < nextCount; ++i) {
      trackIds_[i] = nextIds[i];
      fingers_[i] = nextFingers[i];
      filters_[i] = nextFilters[i];
    }

    out.origin = NativeOrigin::finger;
    if (liftedCount > 0 && liftedCount + nextCount > kMtMaxFingers) {
      // Split lifts into frame 0 so no newly started finger is truncated off its kMtStateStart frame.
      TrackpadFrame &lf = out.frames[out.frameCount++];
      for (unsigned i = 0; i < liftedCount; ++i) {
        MtFinger f = lifted[i];
        f.state = kMtStateLift;
        f.major = f.minor = f.size = f.pressure = 0;
        lf.f[lf.n++] = f;
      }
      TrackpadFrame &af = out.frames[out.frameCount++];
      af.dtMs = 1;
      for (unsigned i = 0; i < nextCount; ++i) af.f[af.n++] = fingers_[i];
    } else {
      TrackpadFrame &fr = out.frames[out.frameCount++];
      for (unsigned i = 0; i < liftedCount; ++i) {
        MtFinger f = lifted[i];
        f.state = kMtStateLift;
        f.major = f.minor = f.size = f.pressure = 0;
        fr.f[fr.n++] = f;
      }
      for (unsigned i = 0; i < nextCount; ++i) fr.f[fr.n++] = fingers_[i];
    }
    if (drag_)
      for (unsigned i = 0; i < out.frameCount; ++i) out.frames[i].button = kTrackpadPrimary;
    framesSent_ += out.frameCount;
  }

 private:
  struct Landing {
    uint8_t id = 0;
    int32_t x = 0, y = 0;
  };
  static bool within(int32_t dx, int32_t dy, int32_t limit)
  {
    return int64_t(dx) * dx + int64_t(dy) * dy <= int64_t(limit) * limit;
  }
  bool inTapTime(uint64_t nowMs) const { return nowMs <= tapDownMs_ + (tapFingers_ == 1 ? kTapMs : kTwoFingerTapMs); }

  // The fingers down, none of them sent yet: still a tap?
  bool mayBeTap(const Track *const *active, unsigned n, uint64_t nowMs, TrackpadOut &out)
  {
    if (!tapFingers_) {
      const Track &first = *active[0];
      tapDownMs_ = first.downMs;   // not nowMs: a finger that was down before the mode or the display let it count is no tap
      nextDrags_ = clicked_ && first.downMs <= clickMs_ + kDragGapMs &&
                   within(first.rawX - tap_[0].x, first.rawY - tap_[0].y, 2 * kTapTravelPx);
      clicked_ = false;
      out.landed = true;
    }
    for (unsigned j = 0; j < n; ++j) {
      const Track &t = *active[j];
      unsigned i = 0;
      while (i < tapFingers_ && tap_[i].id != t.id) ++i;
      if (i < tapFingers_) {
        if (!within(t.rawX - tap_[i].x, t.rawY - tap_[i].y, kTapTravelPx)) return false;
      } else {
        if (tapFingers_ == 2) return false;
        tap_[tapFingers_++] = {t.id, t.rawX, t.rawY};
        if (t.downMs < tapDownMs_) tapDownMs_ = t.downMs;
      }
    }
    return inTapTime(nowMs);
  }

  void click(uint64_t nowMs, TrackpadOut &out)
  {
    if (inTapTime(nowMs)) {
      out.origin = NativeOrigin::finger;
      out.frameCount = 2;   // pressed, then an empty frame: up
      out.frames[0].button = tapFingers_ == 1 ? kTrackpadPrimary : kTrackpadSecondary;
      out.frames[1].dtMs = 10;
      framesSent_ += out.frameCount;
      clicked_ = tapFingers_ == 1;
      clickMs_ = nowMs;
    }
    tapFingers_ = 0;
  }

  void forgetTaps()
  {
    tapFingers_ = 0;
    clicked_ = nextDrags_ = false;
  }

  void clearSlots()
  {
    count_ = 0;
    drag_ = false;
    for (unsigned i = 0; i < kMtMaxFingers; ++i) {
      trackIds_[i] = 0;
      fingers_[i] = {};
      filters_[i].reset();
    }
  }

  MtFinger allocFinger(const MtFinger *assigned, unsigned assignedN) const
  {
    MtFinger f = {};
    for (uint8_t id = 1; id <= 15; ++id) {
      bool used = false;
      for (unsigned i = 0; i < count_; ++i) used = used || fingers_[i].id == id;
      for (unsigned i = 0; i < assignedN; ++i) used = used || assigned[i].id == id;
      if (!used) { f.id = id; break; }
    }
    static constexpr uint8_t kTypes[5] = {kMtTypeIndex, kMtTypeMiddle, kMtTypeRing, kMtTypeLittle, kMtTypeThumb};
    f.type = kMtTypeThumb;
    for (uint8_t tp : kTypes) {
      bool used = false;
      for (unsigned i = 0; i < count_; ++i) used = used || fingers_[i].type == tp;
      for (unsigned i = 0; i < assignedN; ++i) used = used || assigned[i].type == tp;
      if (!used) { f.type = tp; break; }
    }
    f.state = kMtStateStart;
    f.major = kMtMajor;
    f.minor = kMtMinor;
    f.size = kMtSize;
    f.pressure = kMtPressure;
    return f;
  }

  uint8_t trackIds_[kMtMaxFingers] = {};
  MtFinger fingers_[kMtMaxFingers] = {};
  OneEuro2D filters_[kMtMaxFingers] = {};
  unsigned count_ = 0;
  bool blocked_ = false;
  Landing tap_[2] = {};        // a touch not sent yet: its fingers' landings; after a click, where it was
  unsigned tapFingers_ = 0;    // how many it has had
  uint64_t tapDownMs_ = 0, clickMs_ = 0;
  bool clicked_ = false;       // the last touch was a one-finger tap, at clickMs_
  bool nextDrags_ = false;     // this touch follows one: it drags if it is no tap
  bool drag_ = false;
  uint32_t framesSent_ = 0, cancels_ = 0, palms_ = 0;
};

// Retryable delivery wrapper for VirtualTrackpad reports: if handleReport fails while contacts were delivered down,
// latches `retry = true` and flushes the 3-frame Lift -> Gone -> Empty release before accepting subsequent reports.
// The contacts count as delivered until the empty frame was taken: a release refused after its lift is sent again whole. So does a button.
struct VirtualTrackpadDelivery {
  MtFinger delivered[kMtMaxFingers] = {};
  unsigned deliveredCount = 0;
  bool pressed = false;
  bool retry = false;

  void reset()
  {
    deliveredCount = 0;
    pressed = false;
    retry = false;
  }

  template <class Send>
  void flush(uint64_t nowMs, Send &&send)
  {
    if (!retry) return;
    if (!deliveredCount && !pressed) {
      retry = false;
      return;
    }
    TrackpadFrame fr;
    for (unsigned i = 0; i < VirtualTrackpad::kEndFrames; ++i) {
      VirtualTrackpad::endFrame(delivered, deliveredCount, i, fr);
      if (!send(fr, nowMs, NativeOrigin::driver)) return;
    }
    deliveredCount = 0;
    pressed = false;
    retry = false;
  }

  template <class Send>
  void submit(const TrackpadOut &out, uint64_t nowMs, Send &&send)
  {
    if (retry) {
      flush(nowMs, send);
      if (retry) return;
    }
    for (unsigned i = 0; i < out.frameCount; ++i) {
      const TrackpadFrame &fr = out.frames[i];
      if (!send(fr, nowMs, out.origin)) {
        retry = deliveredCount > 0 || pressed;
        return;
      }
      pressed = fr.button != 0;
      unsigned down = 0;
      for (unsigned j = 0; j < fr.n; ++j) {
        if (fr.f[j].state == kMtStateStart || fr.f[j].state == kMtStateTouching)
          delivered[down++] = fr.f[j];
      }
      if (down || !fr.n) deliveredCount = down;   // a lift or gone frame alone: still to be ended by the empty one
    }
  }
};

// 4-finger double-tap detector on the bare glass. The limits are a hand's, on this panel (3200 px over 236.8 mm: 13.5 px a mm):
//   - A tap runs from the first finger's landing to the last one's lift, as the tracker sees them. Fingers land one after another over
//     40 to 80 ms and lift the same way, and the tracker lets go of a lifted finger up to 40 ms late (TouchTrack.h hold, liftMs): with
//     100 to 150 ms of contact a tap takes up to about 350 ms. All four must be down together at some moment; a fifth contact, a palm or
//     a contact after the fourth ends it.
//   - The next tap's first landing comes within 500 ms of the last lift, its centre within 280 px (21 mm).
//   - Travel, three limits: ring and little finger roll 100 to 120 px (8 to 9 mm) while the others stay, so one finger may go 140 px.
//     What the four do together tells a gesture: the mean of their displacements (a swipe: all go one way) stays within 90 px, and no
//     two fingers move more than 170 px against each other (a pinch, a spread, a rotation, whose mean is zero).
class FourFingerDoubleTap {
 public:
  static constexpr uint64_t kMaxTapDownMs = 400;
  static constexpr uint64_t kMaxInterTapGapMs = 500;
  static constexpr int32_t kMaxFingerTravelPx = 140;
  static constexpr int32_t kMaxCommonTravelPx = 90;
  static constexpr int32_t kMaxRelativeTravelPx = 170;
  static constexpr int32_t kMaxCentroidShiftPx = 280;

  void reset()
  {
    inEpisode_ = false;
    disqualified_ = false;
    sawFour_ = false;
    tap1Armed_ = false;
    trackedCount_ = 0;
  }

  bool step(const Tracker &tr, uint64_t nowMs)
  {
    unsigned activeFingers = 0;
    bool palmNow = tr.palms != lastPalms_ || tr.palmPoints != lastPalmPoints_;
    lastPalms_ = tr.palms;
    lastPalmPoints_ = tr.palmPoints;
    for (const Track &t : tr.t) {
      if (t.state != TrackState::active) continue;
      if (t.palm) palmNow = true;
      else ++activeFingers;
    }

    if (!inEpisode_) {
      if (palmNow) {
        tap1Armed_ = false;
        return false;
      }
      if (activeFingers == 0) return false;
      inEpisode_ = true;
      downMs_ = nowMs;
      disqualified_ = false;
      sawFour_ = false;
      trackedCount_ = 0;
      sumX_ = sumY_ = 0;
      samples_ = 0;
    }

    if (palmNow || activeFingers > 4 || (nowMs > downMs_ && nowMs - downMs_ > kMaxTapDownMs))
      disqualified_ = true;
    if (activeFingers == 4) sawFour_ = true;

    for (const Track &t : tr.t) {
      if (t.state != TrackState::active || t.palm) continue;
      int found = -1;
      for (unsigned i = 0; i < trackedCount_; ++i) {
        if (slots_[i].id == t.id) {
          found = int(i);
          break;
        }
      }
      if (found < 0) {
        if (trackedCount_ >= 4) {
          disqualified_ = true;
        } else {
          slots_[trackedCount_++] = {t.id, t.rawX, t.rawY, 0, 0};
        }
      } else {
        FingerOrigin &s = slots_[found];
        s.dx = t.rawX - s.x0;
        s.dy = t.rawY - s.y0;
        if (beyond(s.dx, s.dy, kMaxFingerTravelPx)) disqualified_ = true;
      }
      if (activeFingers == 4 && !disqualified_) {
        sumX_ += t.rawX;
        sumY_ += t.rawY;
        ++samples_;
      }
    }

    if (trackedCount_ == 4 && !disqualified_ && gesture()) disqualified_ = true;

    if (activeFingers > 0 || palmNow) return false;

    // Episode ended (all contacts lifted).
    inEpisode_ = false;
    const bool validFourTap = !disqualified_ && sawFour_ && trackedCount_ == 4 &&
                              nowMs >= downMs_ && (nowMs - downMs_) <= kMaxTapDownMs;
    if (!validFourTap) {
      tap1Armed_ = false;
      return false;
    }

    const int32_t cx = samples_ ? int32_t(sumX_ / int64_t(samples_)) : 0;
    const int32_t cy = samples_ ? int32_t(sumY_ / int64_t(samples_)) : 0;
    if (tap1Armed_ && downMs_ >= tap1UpMs_ && (downMs_ - tap1UpMs_) <= kMaxInterTapGapMs) {
      const int64_t cdx = int64_t(cx) - tap1Cx_;
      const int64_t cdy = int64_t(cy) - tap1Cy_;
      if (cdx * cdx + cdy * cdy <= int64_t(kMaxCentroidShiftPx) * kMaxCentroidShiftPx) {
        tap1Armed_ = false;
        ++toggles_;
        return true;
      }
    }
    tap1Armed_ = true;
    tap1UpMs_ = nowMs;
    tap1Cx_ = cx;
    tap1Cy_ = cy;
    return false;
  }

  uint32_t toggles() const { return toggles_; }
  bool armed() const { return tap1Armed_; }

 private:
  struct FingerOrigin {
    uint8_t id = 0;
    int32_t x0 = 0, y0 = 0;
    int32_t dx = 0, dy = 0;   // from there to where it was last seen (a lifted finger keeps it)
  };
  static bool beyond(int64_t dx, int64_t dy, int64_t limit) { return dx * dx + dy * dy > limit * limit; }
  // The four move together (a swipe) or against each other (a pinch, a rotation).
  bool gesture() const
  {
    int64_t sumDx = 0, sumDy = 0;
    for (unsigned i = 0; i < 4; ++i) {
      sumDx += slots_[i].dx;
      sumDy += slots_[i].dy;
      for (unsigned j = 0; j < i; ++j)
        if (beyond(int64_t(slots_[i].dx) - slots_[j].dx, int64_t(slots_[i].dy) - slots_[j].dy, kMaxRelativeTravelPx)) return true;
    }
    return beyond(sumDx, sumDy, 4 * kMaxCommonTravelPx);
  }
  FingerOrigin slots_[4] = {};
  unsigned trackedCount_ = 0;
  bool inEpisode_ = false, disqualified_ = false, sawFour_ = false, tap1Armed_ = false;
  uint64_t downMs_ = 0, tap1UpMs_ = 0;
  int64_t sumX_ = 0, sumY_ = 0;
  uint32_t samples_ = 0, lastPalms_ = 0, lastPalmPoints_ = 0, toggles_ = 0;
  int32_t tap1Cx_ = 0, tap1Cy_ = 0;
};

// Virtual Trackpad GPU floor renewal (PianoContactBoost.h): onset wakes slumbering GX and asks for 607 MHz for 120 ms before HID
// delivery; 0.3 mm motion (kGpuMovePx = 4 panel px) or lift renews at most once per 64 ms; resting fingers and driver cancels do not.
inline bool trackpadGpuBoost(pianogpuboost::ContactBoost<kScreenSlots> &contacts, const TrackpadOut &o, uint64_t nowMs)
{
  static_assert(kScreenSlots == kMtMaxFingers, "shared ContactBoost slot capacity");
  if (o.landed) return true;
  if (o.origin != NativeOrigin::finger) {
    contacts.ended();
    return false;
  }
  if (!o.frameCount) return false;
  pianohid::ActivityContact down[kMtMaxFingers];
  unsigned n = 0;
  const TrackpadFrame &fr = o.frames[o.frameCount - 1];
  for (unsigned i = 0; i < fr.n && n < kMtMaxFingers; ++i) {
    if (fr.f[i].state == kMtStateStart || fr.f[i].state == kMtStateTouching)
      down[n++] = {fr.f[i].id, fr.f[i].x, fr.f[i].y};
  }
  constexpr int32_t kMoveX = int32_t((int64_t(kGpuMovePx) * 2 * kMtMaxX) / kPanelW);
  constexpr int32_t kMoveY = int32_t((int64_t(kGpuMovePx) * 2 * kMtMaxY) / kPanelW);
  return contacts.frame(down, n, kMoveX, kMoveY, nowMs);
}

}  // namespace pianotouch
#endif
