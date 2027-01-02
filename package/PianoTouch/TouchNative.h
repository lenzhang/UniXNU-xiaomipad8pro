// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoTouch's native touch path (piano-touch=2; private host-checks 20261122-touch NATIVE-TOUCH.md): every followed finger
// (TouchTrack.h; palms never) goes to PianoTouchScreen (TouchScreenHid.h) as a touch of its own, and macOS makes of it what a
// touch-screen Mac makes of a finger (direct touches; for views that take none, AppKit's click, scroll, magnify, rotation and long-press
// right click). It is the panel's only path to macOS: no pointer device, no trackpad; a joining finger never cancels another.
// - A finger keeps one of the ten slots from its first frame to its lift; the slot's Contact Identifier is slot + 1 (IOHIDEventDriver's
//   transducer index, BackBoard's path index, which it keeps in a 30-bit mask). Contacts above capacity are counted.
// - Every frame with a finger down is one report (all slots); a lift is one report with the slot's tip and range cleared (its last
//   position), after which the slot is empty (contact 0, no bits) and free from the next frame on. Nothing is sent at rest.
// - A palm never takes a slot; a followed finger that turns palm (TouchTrack.h makes palms sticky) cancels every touch: one report with
//   tip and Untouch on each touching slot (IOHIDEventDriver's cancel), then one releasing them; then nothing until every contact is up.
//   A palm fainter than a touch (kTouchPeak) does not count there: what is left of a hand, or a place where the glass stands off its
//   reference (W-656: three such, 4.5 minutes, no touch in all that time). piano-thp's palm blocks every finger too, but what calls it
//   one is a peak of 500, or 44 nodes, and it is over 50 frames after that was last seen.
// - nativeCancel (frames lost, a stalled contact, the display off, a system sleep): the same cancel and release for whatever is touching.
// - nativeFrame routes a frame only while touch is accepted; a frame arriving when it is not (the system off, the display off, the
//   panel parked) cancels whatever is live and opens nothing. nativeSourceEnd (the end of an injected script) lifts every contact.
// - The counters are per contact: every touch that went down ends exactly once, lifting (ups) or cancelled (cancels), so
//   downs = ups + cancels + the slots touching now (nativeBalanced) after every frame and every cancel (W-181).
// - Positions: the contacts as touches() gives them (the rotated desktop, pixels) scaled over the desktop's size, or (axes = panel)
//   the panel's own pixels over kPanelW x kPanelH: a runtime choice until the run shows which frame BackBoard maps (NATIVE-TOUCH.md
//   gate 17).
// Integer only, no allocation, header-only: tests/touch_native_host.cpp runs it against a model of IOHIDEventDriver's rules.
#ifndef PIANO_TOUCH_NATIVE_H
#define PIANO_TOUCH_NATIVE_H
#include <stdint.h>
#include "TouchScreenHid.h"
#include "TouchTrack.h"
#include "../PianoAuto/TouchRotation.h"
#include "../include/PianoContactBoost.h"

namespace pianotouch {

// One contact as the router gets it: TouchTrack.h's ID, palm flag and position (desktop pixels), and the panel position for axes = panel.
struct NativeContact {
  uint8_t id;
  bool palm;
  int32_t x, y;        // the rotated desktop
  int32_t px, py;      // the panel
  bool faint = false;  // a palm fainter than a touch (TouchTrack.h faintPalm)
};

enum class NativeSlotState : uint8_t { free, touching, lifting };
struct NativeSlotRec {
  NativeSlotState state = NativeSlotState::free;
  uint8_t track = 0;   // TouchTrack.h's ID of the finger in it
  uint16_t x = 0, y = 0;
};

enum class NativeNoteKind : uint8_t { down, up, cancel, palm, full };
struct NativeNote {
  NativeNoteKind kind;
  uint8_t slot, track;
  uint16_t x, y;
};

struct NativeRouter {
  NativeSlotRec slot[kScreenSlots];
  bool blocked = false;        // after a cancel: nothing until every contact is up
  bool panelAxes = false;
  // downs, ups, cancels: touches (contacts), not reports or events; palms: palm cancels (events); full: contacts with no slot
  uint32_t reports = 0, downs = 0, ups = 0, cancels = 0, palms = 0, full = 0, maxFingers = 0;
};

// Whose doing a report is, for the user-activity tickle (PianoHidActivity.h; W-186). driver: a cancel, or the lift NativeDelivery sends
// after a refused report: delivered, never activity. finger: a frame of the glass. moveX, moveY: kActivityMovePx in the report's units,
// the distance a contact goes before its movement counts.
// 64 px is 4.7 mm. The sensor's own noise is far below it (a finger at rest stays within 3 px in the matrix model, touch_host.cpp, and
// TouchTrack.h holds changes up to 2 px back). What sets it is the finger: holds of 700 to 1050 ms on the tablet ended 20 to 52 px from
// where they landed (attend1, docs/drivers/touch.md), on electrodes 53 px apart.
enum class NativeOrigin : uint8_t { driver, finger };
constexpr int32_t kActivityMovePx = 64;
struct NativeSource {
  NativeOrigin origin = NativeOrigin::driver;
  int32_t moveX = 0, moveY = 0;
};

constexpr unsigned kNativeMaxReports = 2, kNativeMaxNotes = 3 * kScreenSlots;
struct NativeOut {
  NativeSource source;         // of every report in it
  unsigned count = 0;          // reports to send, in order
  uint8_t report[kNativeMaxReports][kScreenReportBytes];
  unsigned noteCount = 0;
  NativeNote notes[kNativeMaxNotes];
};

inline void nativeReset(NativeRouter &r, bool panelAxes)
{
  r = NativeRouter{};
  r.panelAxes = panelAxes;
}

// No finger in a slot and no cancel waiting for every contact to go: the mode may be switched, the rotation latched. (A slot whose
// lift was sent is idle: it only stays out of use for the rest of that frame.)
inline bool nativeIdle(const NativeRouter &r)
{
  if (r.blocked) return false;
  for (const NativeSlotRec &s : r.slot)
    if (s.state == NativeSlotState::touching) return false;
  return true;
}

// The touches down now (each will end once: a lift or a cancel).
inline unsigned nativeOpen(const NativeRouter &r)
{
  unsigned n = 0;
  for (const NativeSlotRec &s : r.slot) n += s.state == NativeSlotState::touching;
  return n;
}

// Every touch that went down has ended exactly once or is down now.
inline bool nativeBalanced(const NativeRouter &r)
{
  return r.downs == r.ups + r.cancels + nativeOpen(r);
}

namespace detail {
inline void note(NativeOut &o, NativeNoteKind k, unsigned slot, const NativeSlotRec &s)
{
  if (o.noteCount < kNativeMaxNotes) o.notes[o.noteCount++] = NativeNote{k, uint8_t(slot), s.track, s.x, s.y};
}
inline void emit(NativeRouter &r, NativeOut &o, const ScreenSlot slots[kScreenSlots])
{
  if (o.count >= kNativeMaxReports) return;
  screenReport(slots, o.report[o.count++]);
  ++r.reports;
}
// The two reports of a cancel: tip + Untouch on every touching slot, then all of them released; every slot free afterwards. Each
// touching slot is one cancel (until 2026-12-24 one cancel was counted per call, so two fingers cancelled together read as one: W-181).
inline void cancelAll(NativeRouter &r, NativeOut &o)
{
  ScreenSlot a[kScreenSlots] = {}, b[kScreenSlots] = {};
  unsigned touching = 0;
  for (unsigned s = 0; s < kScreenSlots; ++s) {
    NativeSlotRec &k = r.slot[s];
    if (k.state != NativeSlotState::touching) continue;
    ++touching;
    a[s] = ScreenSlot{uint8_t(kSlotTip | kSlotInRange | kSlotValid | kSlotUntouch), uint8_t(s + 1), k.x, k.y};
    b[s] = ScreenSlot{uint8_t(kSlotValid), uint8_t(s + 1), k.x, k.y};
    note(o, NativeNoteKind::cancel, s, k);
  }
  for (NativeSlotRec &k : r.slot) k = NativeSlotRec{};
  if (!touching) return;
  r.cancels += touching;
  emit(r, o, a);
  emit(r, o, b);
}
}  // namespace detail

inline void nativeCancel(NativeRouter &r, NativeOut &o)
{
  o = NativeOut{};
  detail::cancelAll(r, o);
  r.blocked = false;
}

// One frame: c[0..n) the active contacts (TouchTrack.h active tracks, palms included and flagged), w x h the rotated desktop.
inline void nativeUpdate(NativeRouter &r, const NativeContact *c, unsigned n, int32_t w, int32_t h, int32_t panelW, int32_t panelH,
                         NativeOut &o)
{
  o = NativeOut{};
  // Slots a lift emptied last frame are free from this one on.
  for (NativeSlotRec &k : r.slot)
    if (k.state == NativeSlotState::lifting) k = NativeSlotRec{};
  if (r.blocked) {
    bool held = false;
    for (unsigned i = 0; i < n; ++i) held = held || !c[i].faint;
    r.blocked = held;
    return;
  }
  // A followed finger that turned palm: every touch is cancelled, then nothing until every contact is up.
  for (unsigned i = 0; i < n; ++i) {
    if (!c[i].palm) continue;
    for (const NativeSlotRec &k : r.slot)
      if (k.state == NativeSlotState::touching && k.track == c[i].id) {
        ++r.palms;
        NativeSlotRec tmp = k;
        detail::note(o, NativeNoteKind::palm, unsigned(&k - r.slot), tmp);
        detail::cancelAll(r, o);
        r.blocked = n > 0;
        return;
      }
  }
  auto pos = [&](const NativeContact &k, uint16_t &x, uint16_t &y) {
    if (r.panelAxes) { x = screenScale(k.px, panelW); y = screenScale(k.py, panelH); }
    else { x = screenScale(k.x, w); y = screenScale(k.y, h); }
  };
  ScreenSlot out[kScreenSlots] = {};
  bool send = false;
  // The fingers in slots: moved, or lifted (not in this frame any more).
  for (unsigned s = 0; s < kScreenSlots; ++s) {
    NativeSlotRec &k = r.slot[s];
    if (k.state != NativeSlotState::touching) continue;
    const NativeContact *found = nullptr;
    for (unsigned i = 0; i < n && !found; ++i)
      if (!c[i].palm && c[i].id == k.track) found = &c[i];
    send = true;
    if (found) {
      pos(*found, k.x, k.y);
      out[s] = ScreenSlot{uint8_t(kSlotTip | kSlotInRange | kSlotValid), uint8_t(s + 1), k.x, k.y};
    } else {
      out[s] = ScreenSlot{uint8_t(kSlotValid), uint8_t(s + 1), k.x, k.y};
      k.state = NativeSlotState::lifting;
      ++r.ups;
      detail::note(o, NativeNoteKind::up, s, k);
    }
  }
  // New fingers: the lowest free slot (one a lift is releasing in this report is not free yet).
  for (unsigned i = 0; i < n; ++i) {
    if (c[i].palm) continue;
    bool known = false;
    for (const NativeSlotRec &k : r.slot) known = known || (k.state != NativeSlotState::free && k.track == c[i].id);
    if (known) continue;
    unsigned s = 0;
    while (s < kScreenSlots && r.slot[s].state != NativeSlotState::free) ++s;
    if (s == kScreenSlots) {
      ++r.full;
      if (o.noteCount < kNativeMaxNotes) o.notes[o.noteCount++] = NativeNote{NativeNoteKind::full, 0xff, c[i].id, 0, 0};
      continue;
    }
    NativeSlotRec &k = r.slot[s];
    k.state = NativeSlotState::touching;
    k.track = c[i].id;
    pos(c[i], k.x, k.y);
    out[s] = ScreenSlot{uint8_t(kSlotTip | kSlotInRange | kSlotValid), uint8_t(s + 1), k.x, k.y};
    send = true;
    ++r.downs;
    detail::note(o, NativeNoteKind::down, s, k);
  }
  unsigned touching = 0;
  for (const NativeSlotRec &k : r.slot) touching += k.state == NativeSlotState::touching;
  if (touching > r.maxFingers) r.maxFingers = touching;
  o.source = {NativeOrigin::finger, screenScale(kActivityMovePx, r.panelAxes ? panelW : w),
              screenScale(kActivityMovePx, r.panelAxes ? panelH : h)};
  if (send) detail::emit(r, o, out);
}

inline void nativeTrackFrame(NativeRouter &r, const Tracker &tr, uint32_t rotation, NativeOut &o);

// A frame for the touch screen (PianoTouch.cpp touches()): routed while touch is accepted; otherwise (the system off, the display off,
// the panel parked: what lost() already ended) whatever is live is cancelled and nothing opens, whatever contacts the frame holds.
inline void nativeFrame(NativeRouter &r, const Tracker &tr, uint32_t rotation, bool accepting, NativeOut &o)
{
  if (!accepting) {
    nativeCancel(r, o);
    return;
  }
  nativeTrackFrame(r, tr, rotation, o);
}

// The frames' source ends (an injected script played out): every contact lifts and every live touch is sent lifting once.
inline void nativeSourceEnd(NativeRouter &r, Tracker &tr, uint32_t rotation, NativeOut &o)
{
  trackerLift(tr);
  nativeTrackFrame(r, tr, rotation, o);
}

inline void nativeTrackFrame(NativeRouter &r, const Tracker &tr, uint32_t rotation, NativeOut &o)
{
  NativeContact c[kMaxTracks];
  unsigned n = 0;
  for (const Track &t : tr.t) {
    if (t.state != TrackState::active) continue;
    const PatPoint p = pat_rotate(rotation, t.x, t.y, kPanelW, kPanelH);
    c[n++] = NativeContact{t.id, t.palm, p.x, p.y, t.x, t.y, faintPalm(t)};
  }
  const PatPoint desktop = pat_rotate(rotation, 0, 0, kPanelW, kPanelH);
  nativeUpdate(r, c, n, desktop.width, desktop.height, kPanelW, kPanelH, o);
}

// Which frames ask for the GPU's touch floor (PianoContactBoost.h). 4 px is 0.3 mm: past what a resting finger does (within 3 px, above).
constexpr int32_t kGpuMovePx = 4;
struct NativeGpuBoost {
  pianogpuboost::ContactBoost<kScreenSlots> contacts;
  bool frame(const NativeOut &o, uint64_t nowMs)
  {
    if (o.source.origin != NativeOrigin::finger) {   // a cancel, or nothing until every contact is up
      contacts.ended();
      return false;
    }
    pianohid::ActivityContact down[kScreenSlots];
    const unsigned n = o.count ? screenContacts(o.report[0], down) : 0;
    return contacts.frame(down, n, o.source.moveX * kGpuMovePx / kActivityMovePx, o.source.moveY * kGpuMovePx / kActivityMovePx, nowMs);
  }
};

// If a submission fails, the receiver may still have its previous contacts. Send an explicit lift for the union of those slots
// and the attempted slots before submitting another frame. This also covers failure of the final lift during sleep or at idle.
// Send: bool(const uint8_t *report, const NativeSource &source), true when macOS took it.
struct NativeDelivery {
  ScreenSlot slots[kScreenSlots] = {};
  bool retry = false;

  template <typename Send> bool flush(const Send &send)
  {
    if (!retry) return true;
    uint8_t bytes[kScreenReportBytes];
    screenReport(slots, bytes);
    if (!send(bytes, NativeSource{})) return false;
    retry = false;
    for (ScreenSlot &slot : slots) slot = {};
    return true;
  }

  template <typename Send> void submit(const NativeOut &out, const Send &send)
  {
    if (!flush(send)) return;
    for (unsigned i = 0; i < out.count; ++i) {
      const uint8_t *bytes = out.report[i];
      const bool accepted = send(bytes, out.source);
      for (unsigned s = 0; s < kScreenSlots; ++s) {
        const uint8_t *p = bytes + 1 + s * kScreenSlotBytes;
        if (accepted && !(p[0] & kSlotTip)) slots[s] = {};
        else if (p[1]) slots[s] = ScreenSlot{kSlotValid, p[1], le16(p + 2), le16(p + 4)};
      }
      if (!accepted) {
        retry = true;
        flush(send);
        return;
      }
    }
  }
};

}  // namespace pianotouch
#endif
