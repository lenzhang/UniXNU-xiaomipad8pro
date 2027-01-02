// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoTouch's multi-contact tracker: TouchMatrix.h's points of each decoded frame to contacts with stable IDs, for the native
// touch screen (TouchNative.h). New code for piano (UniXNU-piano), integer only, no allocation, no I/O: tests/touch_host.cpp runs it on
// synthetic frames. ShengNovatekTouch's and piano-thp's trackers (UPSTREAM) are not used; the rules here are:
//   - matching: each frame, the pairs (contact, point) within gatePx of where the contact was heading (its last position plus its
//     last per-frame motion, so two fingers that pass each other keep their IDs), nearest first, each contact and point once; a
//     missed frame does not widen the gate, and a point below the threshold is followed within faintGatePx only: it continues the
//     contact it lies at, never one elsewhere (W-656: a finger that lifted went on 592 px away, on a place of the glass 121 high);
//   - hysteresis: only a point at the threshold (strong) starts a contact, which counts after `confirm` frames in a row (or at once
//     when its first peak reaches fastPeak: the first report one frame sooner); a contact it already follows continues on a weaker
//     point (TouchMatrix.h lowPercent), and ends after `hold` frames in a row without one (a dropout shorter than that keeps it, ID
//     and position), or at the first frame without one once it was last seen liftMs ago (frames that come slowly: the lift is not
//     held back by `hold` slow frames); its position trails the finger's by jitterPx on each axis (a resting finger sends nothing, and
//     one whose noise is wider moves by what is past that, not by all of it: W-598);
//   - a still finger (steady): the centre of a fingertip that flattens moves too. A contact that stayed within stillPx for stillMs is
//     held where it is until the finger moved more than holdPx, or more than that while it presses harder or lighter (its load
//     changed: pressPx for all of it). Then it moves at once by what is past that, and the rest is made up over twice its distance:
//     no jump. A finger that has not rested is never held: its position is the decoder's, in the same frame;
//   - palm rejection: a point whose blob has palmNodes nodes or more, or palmPeaks peaks or more, is a palm. A palm never starts a
//     contact; a contact whose point turns into one is a palm until it lifts (sticky), and so is a new contact inside a recent palm's
//     bounding box (palm zones, palmLingerMs after the palm was last seen there): a palm that lifts shrinks to a fingertip-sized
//     remnant before it goes, and that remnant must not click.
// IDs run 1..255 (0 is none), never two alike at once. Notes per update (a contact down, up, turned palm) are for the log.
#ifndef PIANO_TOUCH_TRACK_H
#define PIANO_TOUCH_TRACK_H
#include <stdint.h>
#include "TouchMatrix.h"

namespace pianotouch {

constexpr unsigned kMaxTracks = 10, kMaxPalmZones = 4, kMaxPairs = kMaxTracks * kMaxPoints;
constexpr int32_t kPalmZoneMargin = 2;   // nodes around a palm's blob that are still the palm's

struct TrackConfig {
  unsigned confirm = 2;          // frames in a row a new contact needs
  unsigned hold = 3;             // frames in a row without it before it ends
  uint32_t liftMs = 40;          // or one frame without it once it was last seen this long ago (slow frames: the lift seen at once)
  int32_t fastPeak = 400;        // a first frame this strong counts at once (0: always `confirm` frames)
  int32_t gatePx = 400;          // the farthest a contact is followed from one frame to the next
  int32_t faintGatePx = 107;     // the same on a point below the threshold: two electrodes (53.3 px each)
  int32_t jitterPx = 2;          // its position changes only past this, and by what is past it
  uint32_t stillMs = 250;        // a finger that stayed within stillPx this long is still (0: never)
  int32_t stillPx = 3;           // 0.22 mm in 250 ms: slower than any stroke
  int32_t holdPx = 4;            // a still finger moves past this (piano-thp's axis lock: 4 px), 0.30 mm; jitterPx comes on top
  int32_t pressPx = 20;          // and this much more, by the share its load changed: 1.5 mm
  uint32_t palmNodes = 48;       // a blob this large is a palm (0: no palm by size)
  uint32_t palmPeaks = 3;        // a blob with this many peaks is a palm (0: no palm by peaks)
  uint32_t palmLingerMs = 500;   // a palm zone lasts this long after the palm was last seen in it
};

enum class TrackState : uint8_t { free, pending, active };
struct Track {
  TrackState state = TrackState::free;
  uint8_t id = 0;
  bool palm = false, matched = false;
  bool leaving = false;            // its load falls as only a lifting finger's does (detail::leaving): the trackpad's pointer stays
  uint8_t seen = 0, missed = 0;
  int32_t x = 0, y = 0;            // panel pixels, jitter filtered: what the gestures see
  int32_t steadyX = 0, steadyY = 0;   // the same before the jitter filter: rawX / rawY, or where a still finger is held (the trackpad's)
  int32_t rawX = 0, rawY = 0, vx = 0, vy = 0;
  int32_t peak = 0, maxPeak = 0;
  uint16_t area = 0, maxArea = 0;
  uint8_t blobPeaks = 0;
  uint32_t frames = 0;             // frames it was matched in
  uint64_t downMs = 0;             // when it became active
  uint64_t seenMs = 0;             // when it was last matched
  uint16_t landX = 0, landY = 0;   // where it was first seen, and its longest way from one frame to the next, both as decoded: a finger
  uint16_t leap = 0;               // that is taken for another one, or a noise for a finger, is a leap no finger makes (W-646)
};
// The hold of a still finger (detail::steady), one a slot: beside the track, for every note carries a copy of that.
struct Hold {
  bool still = false;
  int32_t offX = 0, offY = 0;      // steadyX - rawX as last accepted: what a hold left
  int32_t restX = 0, restY = 0;
  int32_t heldLoad = 0, newLoad = 0;
  uint64_t restMs = 0;             // within stillPx of restX / restY since then
  uint64_t loadMs = 0;             // while held: the load within an eighth of newLoad since then
  int32_t recentLoad = 0;          // the load of the last frames: up at once, down by an eighth of the way a frame
};
struct PalmZone {
  bool live = false;
  uint8_t r0 = 0, c0 = 0, r1 = 0, c1 = 0;
  uint64_t lastMs = 0;
};

enum class TrackNoteKind : uint8_t { down, up, palm };
struct TrackNote {
  TrackNoteKind kind;
  uint8_t slot;
  Track track;   // the contact as it was at the note (an ended one is freed)
};

struct Tracker {
  TrackConfig cfg;
  Track t[kMaxTracks];
  Hold hold[kMaxTracks];
  PalmZone zones[kMaxPalmZones];
  uint8_t nextId = 1;
  uint64_t lastMs = 0;
  uint32_t downs = 0, ups = 0, palms = 0, palmPoints = 0, noSlot = 0, frames = 0;
  TrackNote notes[3 * kMaxTracks];
  // The pairs within the gate, nearest first. Kept off the kernel stack, and small: PianoTouch may have 16 KiB.
  struct Pair {
    uint32_t d2;   // px squared: a gate of 400 px a frame
    uint8_t slot, point;
  };
  Pair pairs[kMaxPairs];
  unsigned noteCount = 0;
};

// In place (no Tracker temporary on the kernel stack): every field's default is zero but the configuration and the next ID.
inline void trackerReset(Tracker &tr, const TrackConfig &cfg)
{
  uint8_t *p = reinterpret_cast<uint8_t *>(&tr);
  for (size_t i = 0; i < sizeof tr; ++i) p[i] = 0;
  tr.cfg = cfg;
  tr.nextId = 1;
}

// A palm fainter than a touch: what is left of a hand, or a place where the glass stands off its reference. Nobody's touch, and it keeps
// no other finger away (TouchNative.h, TouchTrackpad.h).
inline bool faintPalm(const Track &k) { return k.palm && k.peak < kTouchPeak; }

// Contacts in use (pending or active), active ones, and the active ones that are not palms.
inline unsigned trackerLive(const Tracker &tr)
{
  unsigned n = 0;
  for (const Track &k : tr.t) n += k.state != TrackState::free;
  return n;
}
inline unsigned trackerActive(const Tracker &tr, bool fingersOnly)
{
  unsigned n = 0;
  for (const Track &k : tr.t) n += k.state == TrackState::active && (!fingersOnly || !k.palm);
  return n;
}

namespace detail {
inline void note(Tracker &tr, TrackNoteKind kind, unsigned slot)
{
  if (tr.noteCount < sizeof tr.notes / sizeof tr.notes[0]) tr.notes[tr.noteCount++] = TrackNote{kind, uint8_t(slot), tr.t[slot]};
}
inline bool palmPoint(const TrackConfig &c, const MatrixPoint &p)
{
  return (c.palmNodes && p.area >= c.palmNodes) || (c.palmPeaks && p.blobPeaks >= c.palmPeaks);
}
inline uint8_t widen(int32_t v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }
inline bool overlaps(const PalmZone &z, uint8_t r0, uint8_t c0, uint8_t r1, uint8_t c1)
{
  return z.live && r0 <= z.r1 && r1 >= z.r0 && c0 <= z.c1 && c1 >= z.c0;
}
// A palm's blob (widened by the margin) joins the zone it overlaps, else takes a free one, else the oldest.
inline void palmZone(Tracker &tr, const MatrixPoint &p, uint64_t now)
{
  const uint8_t r0 = widen(p.r0 - kPalmZoneMargin), c0 = widen(p.c0 - kPalmZoneMargin), r1 = widen(p.r1 + kPalmZoneMargin),
                c1 = widen(p.c1 + kPalmZoneMargin);
  PalmZone *z = nullptr;
  for (PalmZone &k : tr.zones)
    if (overlaps(k, r0, c0, r1, c1)) { z = &k; break; }
  if (z) {
    if (r0 < z->r0) z->r0 = r0;
    if (c0 < z->c0) z->c0 = c0;
    if (r1 > z->r1) z->r1 = r1;
    if (c1 > z->c1) z->c1 = c1;
    z->lastMs = now;
    return;
  }
  for (PalmZone &k : tr.zones)
    if (!k.live || !z || (z->live && k.lastMs < z->lastMs)) z = &k;
  *z = PalmZone{true, r0, c0, r1, c1, now};
}
inline bool inPalmZone(const Tracker &tr, const MatrixPoint &p)
{
  for (const PalmZone &z : tr.zones)
    if (z.live && p.row >= z.r0 && p.row <= z.r1 && p.col >= z.c0 && p.col <= z.c1) return true;
  return false;
}
inline uint8_t newId(Tracker &tr)
{
  for (;;) {
    const uint8_t id = tr.nextId;
    tr.nextId = uint8_t(tr.nextId == 255 ? 1 : tr.nextId + 1);
    bool used = false;
    for (const Track &k : tr.t) used = used || (k.state != TrackState::free && k.id == id);
    if (!used) return id;
  }
}
inline void activate(Tracker &tr, unsigned slot, uint64_t now)
{
  Track &k = tr.t[slot];
  k.state = TrackState::active;
  k.downMs = now;
  ++tr.downs;
  note(tr, TrackNoteKind::down, slot);
}
inline int32_t absolute(int32_t v) { return v < 0 ? -v : v; }
inline int32_t length(int64_t x, int64_t y)
{
  const int64_t v = x * x + y * y;
  int64_t r = 0;
  for (int64_t bit = int64_t(1) << 15; bit; bit >>= 1)   // both axes inside the panel: below 2^16
    if ((r + bit) * (r + bit) <= v) r += bit;
  return int32_t(r);
}
// One axis of a position that follows another at `slack`: only what is past that moves it (piano-thp's moveTowardByExcess).
inline int32_t trail(int32_t at, int32_t to, int32_t slack)
{
  return to > at + slack ? to - slack : to < at - slack ? to + slack : at;
}
// A vector made shorter: `to` of its length `from`.
inline void shorten(int32_t &x, int32_t &y, int32_t to, int32_t from)
{
  x = int32_t(int64_t(x) * to / from);
  y = int32_t(int64_t(y) * to / from);
}
inline void rest(Hold &h, int32_t x, int32_t y, uint64_t now)
{
  h.restX = x;
  h.restY = y;
  h.restMs = now;
}
// A new contact: where it is, not still.
inline void settle(Track &k, Hold &h, int32_t x, int32_t y, uint64_t now)
{
  k.x = k.steadyX = k.rawX = x;
  k.y = k.steadyY = k.rawY = y;
  h = Hold();
  rest(h, x, y, now);
}
// A finger that lifts loses its load within a few frames, and its centre slides 1 to 3 mm meanwhile (W-615). 24 recorded contacts: at rest
// or moving, the load is never below 0.92 of recentLoad (2510 frames); in the last 1 to 4 frames before every lift it is below 0.875.
inline bool leaving(Hold &h, int32_t load)
{
  h.recentLoad = load > h.recentLoad ? load : h.recentLoad - (h.recentLoad - load) / 8;
  return int64_t(load) * 8 < int64_t(h.recentLoad) * 7;
}
// The contact is now at (x, y) with this load: steadyX / steadyY.
inline void steady(Track &k, Hold &h, const TrackConfig &c, int32_t x, int32_t y, int32_t load, uint64_t now)
{
  const int32_t went = length(x - h.restX, y - h.restY);
  const bool rested = c.stillMs && went <= c.stillPx && now - h.restMs >= c.stillMs;
  if (h.still) {
    const int32_t more = load > h.heldLoad ? load : h.heldLoad, change = absolute(load - h.heldLoad);
    const int32_t reach = c.holdPx + (more > 0 ? int32_t(int64_t(c.pressPx) * change / more) : 0);
    int32_t ex = x + h.offX - k.steadyX, ey = y + h.offY - k.steadyY;
    const int32_t e = length(ex, ey);
    if (e <= reach) {
      if (absolute(load - h.newLoad) > more / 8) {
        h.newLoad = load;
        h.loadMs = now;
      }
      // At rest again with another pressure: what the press moved is taken, and only holdPx holds from here.
      if (rested && change > more / 8 && now - h.loadMs >= c.stillMs && length(k.steadyX - x, k.steadyY - y) <= c.holdPx + c.pressPx) {
        h.offX = k.steadyX - x;
        h.offY = k.steadyY - y;
        h.heldLoad = load;
      }
      if (went > c.stillPx) rest(h, x, y, now);
      return;
    }
    h.still = false;
    shorten(ex, ey, reach, e);
    h.offX -= ex;
    h.offY -= ey;
    rest(h, x, y, now);
  } else if (went > c.stillPx) {
    const int32_t off = length(h.offX, h.offY);
    if (off) shorten(h.offX, h.offY, off > went / 2 ? off - went / 2 : 0, off);
    rest(h, x, y, now);
  } else if (rested && length(h.offX, h.offY) <= 2 * c.holdPx) {
    h.still = true;
    h.heldLoad = h.newLoad = load;
    h.loadMs = now;
  }
  k.steadyX = x + h.offX;
  k.steadyY = y + h.offY;
}
}  // namespace detail

// One decoded frame: its points (Matrix::points, pointCount) at nowMs.
inline void trackerUpdate(Tracker &tr, const MatrixPoint *pts, unsigned n, uint64_t now)
{
  using namespace detail;
  tr.noteCount = 0;
  if (now < tr.lastMs) return;
  tr.lastMs = now;
  ++tr.frames;
  if (n > kMaxPoints) n = kMaxPoints;
  for (PalmZone &z : tr.zones)
    if (z.live && now - z.lastMs > tr.cfg.palmLingerMs) z.live = false;
  bool palm[kMaxPoints], used[kMaxPoints];
  for (unsigned j = 0; j < n; ++j) {
    palm[j] = palmPoint(tr.cfg, pts[j]);
    used[j] = false;
    if (palm[j]) {
      ++tr.palmPoints;
      palmZone(tr, pts[j], now);
    }
  }
  // The pairs within the gate, nearest first.
  Tracker::Pair *pairs = tr.pairs;
  unsigned np = 0;
  for (unsigned s = 0; s < kMaxTracks; ++s) {
    Track &k = tr.t[s];
    k.matched = false;
    if (k.state == TrackState::free) continue;
    const int32_t steps = int32_t(k.missed) + 1;
    const int64_t px = k.rawX + int64_t(k.vx) * steps, py = k.rawY + int64_t(k.vy) * steps;
    for (unsigned j = 0; j < n; ++j) {
      if (k.state == TrackState::pending && !pts[j].strong) continue;
      const int64_t dx = pts[j].x - px, dy = pts[j].y - py, d2 = dx * dx + dy * dy;
      const int64_t gate = pts[j].strong ? tr.cfg.gatePx : tr.cfg.faintGatePx;
      if (d2 > gate * gate) continue;
      const uint32_t near = d2 < UINT32_MAX ? uint32_t(d2) : UINT32_MAX;
      unsigned at = np++;
      while (at > 0 && pairs[at - 1].d2 > near) { pairs[at] = pairs[at - 1]; --at; }
      pairs[at] = Tracker::Pair{near, uint8_t(s), uint8_t(j)};
    }
  }
  for (unsigned q = 0; q < np; ++q) {
    Track &k = tr.t[pairs[q].slot];
    const unsigned j = pairs[q].point;
    if (k.matched || used[j]) continue;
    k.matched = used[j] = true;
    const MatrixPoint &p = pts[j];
    const int32_t steps = int32_t(k.missed) + 1;
    k.vx = (p.x - k.rawX) / steps;
    k.vy = (p.y - k.rawY) / steps;
    const int32_t leap = length(p.x - k.rawX, p.y - k.rawY);
    if (leap > k.leap) k.leap = uint16_t(leap);
    k.rawX = p.x;
    k.rawY = p.y;
    steady(k, tr.hold[pairs[q].slot], tr.cfg, p.x, p.y, p.load, now);
    k.leaving = leaving(tr.hold[pairs[q].slot], p.load);
    k.x = trail(k.x, k.steadyX, tr.cfg.jitterPx);
    k.y = trail(k.y, k.steadyY, tr.cfg.jitterPx);
    k.peak = p.peak;
    if (p.peak > k.maxPeak) k.maxPeak = p.peak;
    k.area = p.area;
    if (p.area > k.maxArea) k.maxArea = p.area;
    k.blobPeaks = p.blobPeaks;
    k.missed = 0;
    k.seenMs = now;
    ++k.frames;
    if (palm[j] && !k.palm) {
      k.palm = true;
      ++tr.palms;
      if (k.state == TrackState::active) note(tr, TrackNoteKind::palm, pairs[q].slot);
    }
    if (k.state == TrackState::pending && ++k.seen >= tr.cfg.confirm) activate(tr, pairs[q].slot, now);
  }
  // Contacts without a point: a pending one was noise; an active one coasts at its place for hold - 1 frames, then ends.
  for (unsigned s = 0; s < kMaxTracks; ++s) {
    Track &k = tr.t[s];
    if (k.state == TrackState::free || k.matched) continue;
    if (k.state == TrackState::pending) {
      k = Track();
      continue;
    }
    if (++k.missed < tr.cfg.hold && !(tr.cfg.liftMs && now - k.seenMs >= tr.cfg.liftMs)) continue;
    ++tr.ups;
    note(tr, TrackNoteKind::up, s);
    k = Track();
  }
  // Points without a contact: a strong one starts one, a palm never (it only marks its zone); inside a palm zone it is the palm's.
  for (unsigned j = 0; j < n; ++j) {
    if (used[j] || !pts[j].strong || palm[j]) continue;
    unsigned s = 0;
    while (s < kMaxTracks && tr.t[s].state != TrackState::free) ++s;
    if (s == kMaxTracks) {
      ++tr.noSlot;
      continue;
    }
    Track &k = tr.t[s];
    k = Track();
    k.state = TrackState::pending;
    k.id = newId(tr);
    k.palm = inPalmZone(tr, pts[j]);
    if (k.palm) ++tr.palms;
    k.seen = 1;
    settle(k, tr.hold[s], pts[j].x, pts[j].y, now);
    k.landX = uint16_t(pts[j].x < 0 ? 0 : pts[j].x);
    k.landY = uint16_t(pts[j].y < 0 ? 0 : pts[j].y);
    tr.hold[s].recentLoad = pts[j].load;
    k.peak = k.maxPeak = pts[j].peak;
    k.area = k.maxArea = pts[j].area;
    k.blobPeaks = pts[j].blobPeaks;
    k.frames = 1;
    k.seenMs = now;
    k.matched = true;
    if (tr.cfg.confirm <= 1 || (tr.cfg.fastPeak > 0 && pts[j].peak >= tr.cfg.fastPeak)) activate(tr, s, now);
  }
}

// Clear glass confirmed: finish the contacts still coasting from the last decoded frame.
inline void trackerLift(Tracker &tr)
{
  tr.noteCount = 0;
  for (unsigned s = 0; s < kMaxTracks; ++s) {
    Track &k = tr.t[s];
    if (k.state == TrackState::active) {
      ++tr.ups;
      detail::note(tr, TrackNoteKind::up, s);
    }
    k = Track();
  }
}

// Frames lost (a transport error, a re-download): contacts and palm zones are discarded.
inline void trackerCancel(Tracker &tr)
{
  trackerLift(tr);
  for (PalmZone &z : tr.zones) z.live = false;
}

}  // namespace pianotouch
#endif
