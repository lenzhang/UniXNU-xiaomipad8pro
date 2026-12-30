// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bare-screen Virtual Trackpad mode, integer 1-Euro pointer stabilization, and 4-finger double-tap mode switch for PianoTouch.
//
// Reuses MtHid.h's Apple Multitouch Trackpad family 0x81 model (0x05AC / 0x0281, version 0x0804) on a dedicated built-in
// LocationID ('PTM' = 0x50544d00, distinct from PianoKeyboardMT's 'PKM' = 0x504b4d00) so System Settings -> Trackpad
// exposes all 11 multi-finger gestures even when no physical keyboard cover is attached.
//
// Default mode at boot is Direct Touch (kTouchModeDirect = 0). A 4-finger double-tap on the glass (each tap <= 250 ms,
// <= 350 ms inter-tap gap, <= 64 px per-finger travel so 4-finger swipes and pinches never false-trigger) OR writing
// sysctl machdep.piano_touch_mode (0 = Direct Touch, 1 = Virtual Trackpad) atomically finishes active contacts and
// hot-switches between Direct Touch and Virtual Trackpad.
//
// Integer-only (-mgeneral-regs-only safe), no heap allocation, header-only.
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
  uint64_t lastMs = 0;
  bool primed = false;

  void reset() { *this = {}; }

  void start(int32_t rawX, int32_t rawY, uint64_t nowMs)
  {
    xQ10 = rawX << kShift;
    yQ10 = rawY << kShift;
    vx = vy = 0;
    lastMs = nowMs;
    primed = true;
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

    const int32_t targetX = rawX << kShift, targetY = rawY << kShift;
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

struct TrackpadFrame {
  MtFinger f[kMtMaxFingers] = {};
  unsigned n = 0;
  uint8_t button = 0;
  uint32_t dtMs = 0;
};

struct TrackpadOut {
  NativeOrigin origin = NativeOrigin::driver;
  unsigned frameCount = 0;
  TrackpadFrame frames[kTrackpadMaxFrames] = {};
};

// Virtual Trackpad router: maps 1..10 followed non-palm fingers through OneEuro2D + rotation onto MtHid frames.
class VirtualTrackpad {
 public:
  void reset() { *this = {}; }

  bool idle() const { return count_ == 0 && !blocked_; }
  unsigned open() const { return count_; }
  uint32_t framesSent() const { return framesSent_; }
  uint32_t cancels() const { return cancels_; }
  uint32_t palms() const { return palms_; }

  static void makeEndSequence(const MtFinger *set, unsigned n, NativeOrigin origin, TrackpadOut &out)
  {
    out = {};
    out.origin = origin;
    if (!n) return;
    if (n > kMtMaxFingers) n = kMtMaxFingers;
    {
      TrackpadFrame &lift = out.frames[out.frameCount++];
      for (unsigned i = 0; i < n; ++i) {
        MtFinger f = set[i];
        f.state = kMtStateLift;
        f.major = f.minor = f.size = f.pressure = 0;
        lift.f[lift.n++] = f;
      }
    }
    {
      TrackpadFrame &gone = out.frames[out.frameCount++];
      gone.dtMs = 10;
      for (unsigned i = 0; i < n; ++i) {
        MtFinger f = set[i];
        f.state = kMtStateGone;
        f.type = kMtTypeUndefined;
        f.major = f.minor = f.size = f.pressure = 0;
        gone.f[gone.n++] = f;
      }
    }
    out.frames[out.frameCount++].dtMs = 20;   // empty frame terminates the gesture
  }

  void cancel(TrackpadOut &out)
  {
    out = {};
    blocked_ = false;
    if (!count_) return;
    cancels_ += count_;
    makeEndSequence(fingers_, count_, NativeOrigin::driver, out);
    framesSent_ += out.frameCount;
    clearSlots();
  }

  void frame(const Tracker &tr, uint32_t rotation, uint64_t nowMs, bool accepting, TrackpadOut &out)
  {
    out = {};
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
      ++activeTotal;
      if (t.palm) palmOnGlass = true;
      else if (activeNonPalm < kMaxTracks) active[activeNonPalm++] = &t;
    }
    if (blocked_) {
      if (activeTotal == 0) blocked_ = false;
      return;
    }
    if (palmOnGlass) {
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

    // Identify previously tracked contacts that lifted in this frame.
    MtFinger lifted[kMtMaxFingers] = {};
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

    // All fingers lifted: emit the 3-frame Lift -> Gone -> Empty sequence immediately so Tap-to-Click and gestures complete.
    if (activeNonPalm == 0) {
      if (count_ > 0) {
        makeEndSequence(fingers_, count_, NativeOrigin::finger, out);
        framesSent_ += out.frameCount;
        clearSlots();
      }
      return;
    }

    // Update surviving contacts and allocate sticky MT finger IDs / types for newly landed contacts.
    uint8_t nextIds[kMtMaxFingers] = {};
    MtFinger nextFingers[kMtMaxFingers] = {};
    OneEuro2D nextFilters[kMtMaxFingers] = {};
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
        nextFilters[nextCount].step(t.rawX, t.rawY, nowMs);
        nextFingers[nextCount] = fingers_[existing];
        nextFingers[nextCount].state = kMtStateTouching;
      } else {
        nextFilters[nextCount].start(t.rawX, t.rawY, nowMs);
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
    framesSent_ += out.frameCount;
  }

 private:
  void clearSlots()
  {
    count_ = 0;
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
  uint32_t framesSent_ = 0, cancels_ = 0, palms_ = 0;
};

// Retryable delivery wrapper for VirtualTrackpad reports: if handleReport fails while contacts were delivered down,
// latches `retry = true` and flushes the 3-frame Lift -> Gone -> Empty release before accepting subsequent reports.
struct VirtualTrackpadDelivery {
  MtFinger delivered[kMtMaxFingers] = {};
  unsigned deliveredCount = 0;
  bool retry = false;

  void reset() { *this = {}; }

  template <class Send>
  void flush(uint64_t nowMs, Send &&send)
  {
    if (!retry) return;
    if (!deliveredCount) {
      retry = false;
      return;
    }
    TrackpadOut rel;
    VirtualTrackpad::makeEndSequence(delivered, deliveredCount, NativeOrigin::driver, rel);
    for (unsigned i = 0; i < rel.frameCount; ++i) {
      if (!send(rel.frames[i], nowMs, NativeOrigin::driver)) return;
    }
    deliveredCount = 0;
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
        retry = deliveredCount > 0;
        return;
      }
      deliveredCount = 0;
      for (unsigned j = 0; j < fr.n; ++j) {
        if (fr.f[j].state == kMtStateStart || fr.f[j].state == kMtStateTouching)
          delivered[deliveredCount++] = fr.f[j];
      }
    }
  }
};

// 4-finger double-tap detector on the bare glass:
//   - Each tap: exactly 4 distinct non-palm contacts seen simultaneously, duration <= 250 ms, per-finger travel <= 64 px (4.7 mm).
//   - Per-finger travel (not centroid travel!) guarantees symmetric 4-finger pinches/spreads as well as 4-finger swipes never trigger.
//   - Second 4-finger tap starts within 350 ms of the first tap's full release and within 280 px centroid distance.
class FourFingerDoubleTap {
 public:
  static constexpr uint64_t kMaxTapDownMs = 250;
  static constexpr uint64_t kMaxInterTapGapMs = 350;
  static constexpr int32_t kMaxFingerTravelPx = 64;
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
          slots_[trackedCount_++] = {t.id, t.rawX, t.rawY};
        }
      } else {
        const int64_t dx = int64_t(t.rawX) - slots_[found].x0;
        const int64_t dy = int64_t(t.rawY) - slots_[found].y0;
        if (dx * dx + dy * dy > int64_t(kMaxFingerTravelPx) * kMaxFingerTravelPx)
          disqualified_ = true;
      }
      if (activeFingers == 4 && !disqualified_) {
        sumX_ += t.rawX;
        sumY_ += t.rawY;
        ++samples_;
      }
    }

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
  };
  FingerOrigin slots_[4] = {};
  unsigned trackedCount_ = 0;
  bool inEpisode_ = false, disqualified_ = false, sawFour_ = false, tap1Armed_ = false;
  uint64_t downMs_ = 0, tap1UpMs_ = 0;
  int64_t sumX_ = 0, sumY_ = 0;
  uint32_t samples_ = 0, lastPalms_ = 0, lastPalmPoints_ = 0, toggles_ = 0;
  int32_t tap1Cx_ = 0, tap1Cy_ = 0;
};

}  // namespace pianotouch
#endif
