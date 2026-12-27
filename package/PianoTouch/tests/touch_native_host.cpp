// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoTouch's native touch screen (the panel's only device at piano-touch=2), no hardware:
//   - TouchScreenHid.h: the usage constants against the SDK's IOHIDUsageTables.h (when the host has it); the descriptor parsed by an
//     independent item parser written from the HID 1.11 specification: one application collection Digitizer / Touch Screen, report 1
//     of 61 bytes, ten Finger logical collections each with Tip Switch, In Range, Touch Valid, Untouch (1 bit), padding, Contact
//     Identifier (8 bits, 0..255), X and Y (16 bits, logical 0..32767, physical 0.1 mm, absolute), nothing global leaking from one item
//     into the next (the bits logical 0..1, unit none); the packer's bytes read back through the parsed field offsets;
//   - a model of IOHIDEventDriver's digitizer rules (Apple's public IOHIDFamily-2238 IOHIDEventDriver.cpp, read for the behaviour only:
//     transducers per innermost Digitizer collection, collection dispatch because of an Untouch element, Finger only with Touch Valid,
//     the transducer index from the Contact Identifier, untouched out-of-range slots dropped unless they were touching, the touch /
//     range / position mask, tip + Untouch = cancel, the transducer-state limit) fed with TouchNative.h's reports;
//   - TouchNative.h through the tracker (TouchTrack.h) and the injection's points (TouchInject.h), as PianoTouch's frame thread runs it:
//     a tap (one down, one up, path index 1, the position over the desktop), a drag, two fingers (distinct path indices, a lift of one
//     while the other moves), ten plus one fingers, a palm resting (never a touch), a finger turning palm (a cancel of every touch,
//     then nothing until every contact is up), frames lost (nativeCancel), all four corners at every rotation in both axis modes, idle
//     (no report at rest), path indices under BackBoard's 30;
//   - touches()'s route and lock (one acquire, one release a frame); every active finger a screen slot, nothing cancelled when a
//     second finger joins (the 12-24 boot's mix: 45 two-finger gestures, 67 one-finger touches: downs = ups, cancels 0); ten
//     contacts, the eleventh counted; lift before reuse; sleep, display off and a closed cover cancel the live touches
//     (powerEndsTouches); TouchInject.h's scripts parsed (errors at the right character), interpolation, palm areas;
//   - W-181: every touch that went down ends exactly once (a lift or a cancel) at every transition, with 2, 3, 5 and 10 fingers down
//     (system sleep, display off, panel park), in the middle of a multi-contact change, twice in a row, with frames arriving after it
//     (nothing opens), through an injected script interrupted by a transition and one that ends with its contacts held: asserted on
//     the HID stream (the model's per-transducer touch and range state) and on the counters (downs = ups + cancels + down now).
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. touch_native_host.cpp -o /tmp/touch_native_host && /tmp/touch_native_host
#include "TouchNative.h"
#include "PenFixture.h"
#include "TouchScreenHid.h"
#include "TouchInject.h"
#include "TouchTrack.h"
#include "TouchPower.h"
#include "../PianoAuto/TouchRotation.h"
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#if defined(__APPLE__) && __has_include(<IOKit/hid/IOHIDUsageTables.h>)
#include <IOKit/hid/IOHIDUsageTables.h>
#define HAVE_SDK_USAGES 1
#endif

using namespace pianotouch;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

#ifdef HAVE_SDK_USAGES
static_assert(kPageDigitizer == kHIDPage_Digitizer && kPageGenericDesktop == kHIDPage_GenericDesktop, "pages");
static_assert(kUsageTouchScreen == kHIDUsage_Dig_TouchScreen && kUsageFinger == kHIDUsage_Dig_Finger, "collections");
static_assert(kUsageTipSwitch == kHIDUsage_Dig_TipSwitch && kUsageInRange == kHIDUsage_Dig_InRange, "tip, range");
static_assert(kUsageTouchValid == kHIDUsage_Dig_TouchValid && kUsageUntouch == kHIDUsage_Dig_Untouch, "valid, untouch");
static_assert(kUsageContactId == kHIDUsage_Dig_ContactIdentifier && kUsageX == kHIDUsage_GD_X && kUsageY == kHIDUsage_GD_Y, "id, x, y");
#endif

// ------------------------------------------------------------------------------------------------------ an independent item parser
struct Coll {
  unsigned page, usage, type;   // type: 0 physical, 1 application, 2 logical
};
struct Field {
  unsigned report, bitOffset, bits, page, usage;
  int32_t lmin, lmax, pmin, pmax;
  unsigned unit;
  int unitExp;
  bool constant, relative;
  std::vector<Coll> path;
};
struct Parsed {
  std::vector<Field> fields;
  std::vector<Coll> apps;
  std::map<unsigned, unsigned> reportBits;
  bool ok = true;
  unsigned depthEnd = 0;
};
static int32_t sx(uint32_t v, unsigned len)
{
  if (len == 1) return int8_t(v);
  if (len == 2) return int16_t(v);
  return int32_t(v);
}
static Parsed parse(const uint8_t *d, unsigned n)
{
  Parsed p;
  unsigned page = 0, size = 0, count = 0, id = 0, unit = 0;
  int32_t lmin = 0, lmax = 0, pmin = 0, pmax = 0;
  int unitExp = 0;
  std::vector<unsigned> usages;
  std::vector<Coll> stack;
  for (unsigned i = 0; i < n;) {
    const uint8_t b = d[i++];
    unsigned len = b & 3;
    if (len == 3) len = 4;
    if (i + len > n) { p.ok = false; break; }
    uint32_t v = 0;
    for (unsigned k = 0; k < len; ++k) v |= uint32_t(d[i + k]) << (8 * k);
    i += len;
    switch (b & 0xfc) {
    case 0x04: page = v; break;
    case 0x14: lmin = sx(v, len); break;
    case 0x24: lmax = sx(v, len); break;
    case 0x34: pmin = sx(v, len); break;
    case 0x44: pmax = sx(v, len); break;
    case 0x54: unitExp = (v & 8) ? int(v & 0xf) - 16 : int(v & 0xf); break;
    case 0x64: unit = v; break;
    case 0x74: size = v; break;
    case 0x84: id = v; break;
    case 0x94: count = v; break;
    case 0x08: usages.push_back(page << 16 | v); break;
    case 0xa0: {
      const unsigned u = usages.empty() ? 0 : usages.front();
      Coll c{u >> 16, u & 0xffff, v == 1 ? 1u : v == 2 ? 2u : 0u};
      if (stack.empty() && c.type == 1) p.apps.push_back(c);
      stack.push_back(c);
      usages.clear();
      break;
    }
    case 0xc0:
      if (stack.empty()) p.ok = false;
      else stack.pop_back();
      break;
    case 0x80:
      for (unsigned k = 0; k < count; ++k) {
        Field f{};
        f.report = id;
        f.bitOffset = p.reportBits[id];
        f.bits = size;
        const bool cst = (v & 1) != 0;
        const unsigned u = cst || usages.empty() ? 0 : usages[k < usages.size() ? k : usages.size() - 1];
        f.page = u >> 16;
        f.usage = u & 0xffff;
        f.lmin = lmin; f.lmax = lmax; f.pmin = pmin; f.pmax = pmax; f.unit = unit; f.unitExp = unitExp;
        f.constant = cst;
        f.relative = (v & 4) != 0;
        f.path = stack;
        p.fields.push_back(f);
        p.reportBits[id] += size;
      }
      usages.clear();
      break;
    default: p.ok = false; break;
    }
  }
  if (!stack.empty()) p.ok = false;
  return p;
}
static uint32_t getBits(const uint8_t *r, unsigned off, unsigned bits)
{
  uint32_t v = 0;
  for (unsigned k = 0; k < bits; ++k) v |= uint32_t((r[(off + k) / 8] >> ((off + k) % 8)) & 1) << k;
  return v;
}

static void testDescriptor()
{
  const Parsed p = parse(kScreenDescriptor.bytes, kScreenDescriptor.length);
  CHECK(p.ok);
  CHECK(p.apps.size() == 1 && p.apps[0].page == kPageDigitizer && p.apps[0].usage == kUsageTouchScreen);
  CHECK(p.reportBits.size() == 1 && p.reportBits.count(kScreenReportId) == 1);
  CHECK(p.reportBits.at(kScreenReportId) == 8 * (kScreenReportBytes - 1));
  unsigned slots = 0;
  for (unsigned s = 0; s < kScreenSlots; ++s) {
    unsigned tip = 0, range = 0, valid = 0, untouch = 0, id = 0, x = 0, y = 0;
    for (const Field &f : p.fields) {
      if (f.constant) continue;
      // every data field sits in the application collection and one Finger logical collection
      CHECK(f.path.size() == 2 && f.path[0].type == 1 && f.path[1].type == 2 && f.path[1].page == kPageDigitizer && f.path[1].usage == kUsageFinger);
      if (f.bitOffset / 48 != s) continue;
      const unsigned rel = f.bitOffset - 48 * s;
      CHECK(!f.relative);
      if (f.page == kPageDigitizer && f.usage == kUsageTipSwitch) { ++tip; CHECK(rel == 0 && f.bits == 1 && f.lmin == 0 && f.lmax == 1 && f.unit == 0); }
      if (f.page == kPageDigitizer && f.usage == kUsageInRange) { ++range; CHECK(rel == 1 && f.bits == 1 && f.lmax == 1); }
      if (f.page == kPageDigitizer && f.usage == kUsageTouchValid) { ++valid; CHECK(rel == 2 && f.bits == 1 && f.lmax == 1); }
      if (f.page == kPageDigitizer && f.usage == kUsageUntouch) { ++untouch; CHECK(rel == 3 && f.bits == 1 && f.lmax == 1); }
      if (f.page == kPageDigitizer && f.usage == kUsageContactId) { ++id; CHECK(rel == 8 && f.bits == 8 && f.lmin == 0 && f.lmax == 255 && f.unit == 0); }
      if (f.page == kPageGenericDesktop && f.usage == kUsageX) {
        ++x; CHECK(rel == 16 && f.bits == 16 && f.lmin == 0 && f.lmax == kScreenMax && f.pmin == 0 && f.pmax == kScreenPhysW);
        CHECK(f.unit == 0x11 && f.unitExp == -2);
      }
      if (f.page == kPageGenericDesktop && f.usage == kUsageY) {
        ++y; CHECK(rel == 32 && f.bits == 16 && f.lmax == kScreenMax && f.pmax == kScreenPhysH && f.unit == 0x11 && f.unitExp == -2);
      }
    }
    CHECK(tip == 1 && range == 1 && valid == 1 && untouch == 1 && id == 1 && x == 1 && y == 1);
    slots += tip == 1 && x == 1;
  }
  CHECK(slots == kScreenSlots);
  // the physical size: 236.8 mm x 158.1 mm = the panel's 3200 x 2136 pixels of 74 um
  CHECK(std::fabs(kScreenPhysW / 10.0 - 3200 * 0.074) < 0.1 && std::fabs(kScreenPhysH / 10.0 - 2136 * 0.074) < 0.1);
  // the packer against the parsed offsets, at the extremes
  ScreenSlot sl[kScreenSlots] = {};
  sl[0] = ScreenSlot{uint8_t(kSlotTip | kSlotInRange | kSlotValid), 1, 0, uint16_t(kScreenMax)};
  sl[7] = ScreenSlot{uint8_t(kSlotTip | kSlotUntouch | kSlotValid), 8, uint16_t(kScreenMax), 12345};
  uint8_t r[kScreenReportBytes];
  CHECK(screenReport(sl, r) == kScreenReportBytes && r[0] == kScreenReportId);
  for (const Field &f : p.fields) {
    if (f.constant) { CHECK(getBits(r + 1, f.bitOffset, f.bits) == 0); continue; }
    const unsigned s = f.bitOffset / 48;
    const uint32_t v = getBits(r + 1, f.bitOffset, f.bits);
    if (f.usage == kUsageTipSwitch && f.page == kPageDigitizer) CHECK(v == ((sl[s].flags & kSlotTip) ? 1u : 0u));
    if (f.usage == kUsageInRange && f.page == kPageDigitizer) CHECK(v == ((sl[s].flags & kSlotInRange) ? 1u : 0u));
    if (f.usage == kUsageTouchValid && f.page == kPageDigitizer) CHECK(v == ((sl[s].flags & kSlotValid) ? 1u : 0u));
    if (f.usage == kUsageUntouch && f.page == kPageDigitizer) CHECK(v == ((sl[s].flags & kSlotUntouch) ? 1u : 0u));
    if (f.usage == kUsageContactId && f.page == kPageDigitizer) CHECK(v == sl[s].contact);
    if (f.usage == kUsageX && f.page == kPageGenericDesktop) CHECK(v == sl[s].x);
    if (f.usage == kUsageY && f.page == kPageGenericDesktop) CHECK(v == sl[s].y);
  }
  CHECK(screenScale(0, 3200) == 0 && screenScale(3199, 3200) == kScreenMax && screenScale(-5, 3200) == 0 && screenScale(9999, 3200) == kScreenMax);
  CHECK(screenScale(1600, 3201) == kScreenMax / 2);
}

// ------------------------------------------------------------------------------------- a model of IOHIDEventDriver's digitizer rules
enum : uint32_t { kMaskRange = 1, kMaskTouch = 2, kMaskPosition = 4, kMaskCancel = 0x80 };
struct Child {
  uint32_t index;       // the transducer index (Contact Identifier): BackBoard's path index
  bool finger, touch, range;
  uint32_t mask;
  double x, y;          // 0..1
};
struct Collection {
  std::vector<Child> children;
  bool touch = false, range = false;
};
struct DriverModel {
  struct Transducer {
    std::vector<const Field *> el;
  };
  struct State {
    bool byId;
    uint32_t index;
    bool touch = false, range = false;
    double x = 0, y = 0;
  };
  Parsed p;
  std::vector<Transducer> tr;
  std::vector<State> states;
  bool collectionDispatch = false;
  unsigned overloads = 0;
  DriverModel() : p(parse(kScreenDescriptor.bytes, kScreenDescriptor.length))
  {
    // transducers keyed by their collection: its depth and which Finger collection (the parser's fields carry no collection
    // identity, and each Finger collection spans its own 48 bits)
    std::map<std::pair<unsigned, unsigned>, unsigned> byColl;
    for (const Field &f : p.fields) {
      if (f.constant || f.usage == 0) continue;
      if (f.page == kPageDigitizer && f.usage == kUsageUntouch) collectionDispatch = true;
      // the innermost Digitizer collection: logical / physical of usage Stylus..Gesture Character, or the application
      int parent = -1;
      for (int k = int(f.path.size()) - 1; k >= 0; --k) {
        const Coll &c = f.path[k];
        if (c.page != kPageDigitizer) continue;
        if (c.type == 1 ? (c.usage >= 0x01 && c.usage <= 0x0e) : (c.usage >= 0x20 && c.usage <= 0x24)) { parent = k; break; }
      }
      if (parent < 0) continue;
      const auto key = std::make_pair(unsigned(parent), f.bitOffset / 48);
      if (!byColl.count(key)) { byColl[key] = unsigned(tr.size()); tr.push_back({}); }
      tr[byColl[key]].el.push_back(&f);
    }
  }
  // one input report: the collection event (or none), as handleDigitizerCollectionReport makes it
  bool report(const uint8_t *r, Collection &out)
  {
    out = Collection{};
    bool any = false;
    for (const Transducer &t : tr) {
      bool touch = false, untouch = false, range = true, hasRange = false, valid = false, hasId = false;
      uint32_t id = 0;
      double x = 0, y = 0;
      for (const Field *f : t.el) {
        const uint32_t v = getBits(r + 1, f->bitOffset, f->bits);
        if (f->page == kPageGenericDesktop && f->usage == kUsageX) x = double(int32_t(v) - f->lmin) / (f->lmax - f->lmin);
        if (f->page == kPageGenericDesktop && f->usage == kUsageY) y = double(int32_t(v) - f->lmin) / (f->lmax - f->lmin);
        if (f->page != kPageDigitizer) continue;
        if (f->usage == kUsageContactId) { id = v; hasId = true; }
        if (f->usage == kUsageUntouch) untouch = v != 0;
        if (f->usage == kUsageTipSwitch) touch = v != 0;
        if (f->usage == kUsageInRange) { range = v != 0; hasRange = true; }
        if (f->usage == kUsageTouchValid) valid = v == 1;
      }
      if (!hasRange && (untouch || !touch)) range = false;
      State *st = nullptr, *backup = nullptr;
      for (State &s : states) {
        if (s.byId == hasId && s.index == id) { st = &s; break; }
        if (!s.touch) backup = &s;
      }
      if (!st) {
        if (backup) { st = backup; st->byId = hasId; st->index = id; st->range = false; st->x = st->y = 0; }
        else if (states.size() < tr.size()) { states.push_back(State{hasId, id}); st = &states.back(); }
      }
      if (!st) { ++overloads; continue; }
      uint32_t mask = 0;
      if (touch != st->touch) mask |= kMaskTouch;
      if (touch && untouch) mask |= kMaskCancel;
      if (range && (st->x != x || st->y != y)) mask |= kMaskPosition;
      if (range != st->range) mask |= kMaskRange;
      const bool drop = st->touch == touch && !touch && !range;
      if (range) { st->x = x; st->y = y; }
      st->touch = touch;
      st->range = range;
      if (drop) continue;
      out.children.push_back(Child{id, valid, touch, range, mask, x, y});
      out.touch = out.touch || touch;
      out.range = out.range || range;
      any = true;
    }
    return any;
  }
};

static void testDriverModel()
{
  DriverModel m;
  CHECK(m.collectionDispatch);          // the Untouch elements
  CHECK(m.tr.size() == kScreenSlots);   // a finger transducer per Finger collection, none for the application collection
  for (auto &t : m.tr) CHECK(t.el.size() == 7);
  // an empty report: no event
  ScreenSlot sl[kScreenSlots] = {};
  uint8_t r[kScreenReportBytes];
  Collection c;
  screenReport(sl, r);
  CHECK(!m.report(r, c));
  // a touch in slot 2 (contact 3): one finger child, touch + range masks
  sl[2] = ScreenSlot{uint8_t(kSlotTip | kSlotInRange | kSlotValid), 3, 16384, 8192};
  screenReport(sl, r);
  CHECK(m.report(r, c) && c.children.size() == 1);
  CHECK(c.children[0].index == 3 && c.children[0].finger && c.children[0].touch && (c.children[0].mask & kMaskTouch) && (c.children[0].mask & kMaskRange));
  CHECK(std::fabs(c.children[0].x - 0.5) < 0.001 && std::fabs(c.children[0].y - 0.25) < 0.001);
  // cancel: tip + Untouch
  sl[2].flags = uint8_t(kSlotTip | kSlotInRange | kSlotValid | kSlotUntouch);
  screenReport(sl, r);
  CHECK(m.report(r, c) && c.children.size() == 1 && (c.children[0].mask & kMaskCancel));
  // without Touch Valid the same touch would be a Hand
  sl[2].flags = uint8_t(kSlotTip | kSlotInRange);
  screenReport(sl, r);
  CHECK(m.report(r, c) && c.children.size() == 1 && !c.children[0].finger);
}

// ------------------------------------------------------------------------------------------------- the router through the tracker
struct Rig {
  Tracker tr;
  NativeRouter r;
  DriverModel m;
  uint32_t degrees = 0;
  uint64_t now = 1000;
  std::vector<std::vector<uint8_t>> reports;
  std::vector<Collection> events;
  std::vector<NativeNote> notes;
  Rig(bool panelAxes = false)
  {
    trackerReset(tr, TrackConfig());
    nativeReset(r, panelAxes);
  }
  void take(const NativeOut &o)
  {
    for (unsigned i = 0; i < o.count; ++i) {
      reports.emplace_back(o.report[i], o.report[i] + kScreenReportBytes);
      Collection c;
      if (m.report(o.report[i], c)) events.push_back(c);
    }
    for (unsigned i = 0; i < o.noteCount; ++i) notes.push_back(o.notes[i]);
  }
  void frame(std::vector<InjectContact> pts)
  {
    MatrixPoint p[kMaxPoints] = {};
    InjectScript sc;
    sc.count = 1;
    sc.s[0].ms = 0;
    sc.s[0].n = uint8_t(pts.size());
    for (unsigned i = 0; i < pts.size(); ++i) sc.s[0].c[i] = pts[i];
    InjectPen pen;
    const unsigned n = injectAt(sc, 0, 200, p, pen);
    trackerUpdate(tr, p, n, now);
    NativeContact c[kMaxTracks];
    unsigned k = 0;
    for (const Track &t : tr.t) {
      if (t.state != TrackState::active) continue;
      const PatPoint q = pat_rotate(degrees, t.x, t.y, kPanelW, kPanelH);
      c[k++] = NativeContact{t.id, t.palm, q.x, q.y, t.x, t.y};
    }
    const PatPoint desk = pat_rotate(degrees, 0, 0, kPanelW, kPanelH);
    NativeOut o;
    nativeUpdate(r, c, k, desk.width, desk.height, kPanelW, kPanelH, o);
    take(o);
    now += 8;
  }
  void lift(unsigned n = 6) { for (unsigned i = 0; i < n; ++i) frame({}); }
  unsigned count(NativeNoteKind k) const { unsigned n = 0; for (auto &x : notes) n += x.kind == k; return n; }
  // touch transitions in the model's events: (index, down?)
  std::vector<std::pair<uint32_t, bool>> transitions() const
  {
    std::vector<std::pair<uint32_t, bool>> t;
    for (auto &e : events)
      for (auto &ch : e.children)
        if (ch.mask & kMaskTouch) t.push_back({ch.index, ch.touch});
    return t;
  }
};

static void testTap()
{
  Rig rig;
  for (int i = 0; i < 6; ++i) rig.frame({{1600, 1068, kFingerNodes}});
  rig.lift();
  CHECK(rig.r.downs == 1 && rig.r.ups == 1 && rig.r.cancels == 0);
  const auto t = rig.transitions();
  CHECK(t.size() == 2 && t[0] == std::make_pair(1u, true) && t[1] == std::make_pair(1u, false));
  // the lift is the last report (the tracker holds a contact a few frames after it is gone): nothing at rest after it
  CHECK(!rig.events.empty() && rig.events.back().children.size() == 1 && !rig.events.back().children[0].touch);
  CHECK(rig.reports.size() == rig.events.size());
  const size_t afterLift = rig.reports.size();
  rig.lift();
  CHECK(rig.reports.size() == afterLift && nativeIdle(rig.r));
  // the position: the panel's middle = the desktop's middle (0..1)
  const Child &first = rig.events.front().children.front();
  CHECK(first.finger && std::fabs(first.x - 1600.0 / 3199) < 0.002 && std::fabs(first.y - 1068.0 / 2135) < 0.002);
  for (auto &e : rig.events) CHECK(e.children.size() == 1);
  // after the lift no event; a second tap takes path index 1 again
  for (int i = 0; i < 4; ++i) rig.frame({{800, 500, kFingerNodes}});
  rig.lift();
  const auto t2 = rig.transitions();
  CHECK(t2.size() == 4 && t2[2] == std::make_pair(1u, true) && t2[3] == std::make_pair(1u, false));
  CHECK(rig.m.overloads == 0);
}

static void testDrag()
{
  Rig rig;
  for (int i = 0; i <= 40; ++i) rig.frame({{800 + 25 * i, 600, kFingerNodes}});
  rig.lift();
  unsigned moves = 0;
  double lastX = -1;
  bool monotonic = true;
  for (auto &e : rig.events)
    for (auto &ch : e.children) {
      if (ch.touch && (ch.mask & kMaskPosition) && !(ch.mask & kMaskTouch)) ++moves;
      if (ch.touch) { monotonic = monotonic && ch.x >= lastX; lastX = ch.x; }
    }
  CHECK(moves >= 30 && monotonic);
  CHECK(std::fabs(lastX - 1800.0 / 3199) < 0.01);
  CHECK(rig.transitions().size() == 2);
}

static void testTwoFingers()
{
  Rig rig;
  for (int i = 0; i <= 20; ++i) rig.frame({{1400 - 10 * i, 1068, kFingerNodes}, {1800 + 10 * i, 1068, kFingerNodes}});
  CHECK(rig.r.downs == 2 && rig.r.maxFingers == 2);
  const Collection &mid = rig.events.back();
  CHECK(mid.children.size() == 2 && mid.children[0].index != mid.children[1].index);
  for (auto &ch : mid.children) CHECK(ch.index >= 1 && ch.index <= 2 && ch.touch && ch.finger);
  // one finger lifts, the other goes on moving
  for (int i = 0; i < 10; ++i) rig.frame({{1200 - 10 * i, 1068, kFingerNodes}});
  rig.lift();
  const auto t = rig.transitions();
  CHECK(t.size() == 4);
  CHECK(rig.r.ups == 2 && nativeIdle(rig.r) && rig.m.overloads == 0);
  // the remaining finger kept its path index: after the right finger's lift every touching child is the left one's
  uint32_t leftIndex = 0, rightIndex = 0;
  for (auto &ch : rig.events.front().children) (ch.x < 0.5 ? leftIndex : rightIndex) = ch.index;
  size_t rightUp = 0;
  for (size_t i = 0; i < rig.events.size() && !rightUp; ++i)
    for (auto &ch : rig.events[i].children) if (ch.index == rightIndex && !ch.touch && (ch.mask & kMaskTouch)) rightUp = i;
  bool kept = rightUp > 0;
  unsigned after = 0;
  for (size_t i = rightUp + 1; i < rig.events.size(); ++i)
    for (auto &ch : rig.events[i].children) if (ch.touch) { kept = kept && ch.index == leftIndex; ++after; }
  CHECK(leftIndex != 0 && rightIndex != 0 && leftIndex != rightIndex && kept && after >= 5);
}

static void testSlotOverflow()
{
  NativeRouter r;
  NativeContact c[kScreenSlots + 1];
  for (unsigned i = 0; i <= kScreenSlots; ++i) c[i] = NativeContact{uint8_t(10 + i), false, int32_t(200 + 250 * i), 1000, 0, 0};
  NativeOut o;
  nativeUpdate(r, c, kScreenSlots + 1, kPanelW, kPanelH, kPanelW, kPanelH, o);
  CHECK(o.count == 1 && r.downs == kScreenSlots && r.full == 1);
  for (unsigned s = 0; s < kScreenSlots; ++s) CHECK(o.report[0][1 + kScreenSlotBytes * s + 1] == s + 1);
  nativeUpdate(r, c + 1, kScreenSlots, kPanelW, kPanelH, kPanelW, kPanelH, o);
  CHECK(o.count == 1 && r.ups == 1 && r.full == 2 && r.downs == kScreenSlots);
  CHECK(o.report[0][1] == kSlotValid && o.report[0][2] == 1);
  nativeUpdate(r, c + 1, kScreenSlots, kPanelW, kPanelH, kPanelW, kPanelH, o);
  CHECK(o.count == 1 && r.downs == kScreenSlots + 1 && r.slot[0].track == c[kScreenSlots].id);
  CHECK((o.report[0][1] & kSlotTip) && o.report[0][2] == 1);
  nativeUpdate(r, nullptr, 0, kPanelW, kPanelH, kPanelW, kPanelH, o);
  CHECK(o.count == 1 && r.ups == kScreenSlots + 1);
  for (unsigned s = 0; s < kScreenSlots; ++s) CHECK((o.report[0][1 + kScreenSlotBytes * s] & kSlotTip) == 0);
  nativeUpdate(r, nullptr, 0, kPanelW, kPanelH, kPanelW, kPanelH, o);
  CHECK(o.count == 0 && nativeIdle(r));
}

static void testPenBesideFingers()
{
  using namespace pianotouch::stylus;
  Rig rig(true);
  rig.degrees = 90;
  const auto fingersAndPalm = [&](int delta) {
    rig.frame({{400 + delta, 1800, kFingerNodes}, {1200, 650, kFingerNodes}, {2500, 900, 90}});
  };
  for (int i = 0; i < 4; ++i) fingersAndPalm(0);
  CHECK(nativeOpen(rig.r) == 2 && rig.tr.palmPoints >= 4);
  const auto first = rig.transitions();
  const PenBinding binding{9, {17, kPressureReportId, kInputReport}, {18, kButtonsReportId, kInputReport}};
  PenFusion pen(binding, 100, rig.degrees);
  const auto f = penfixture::stylusFrame(1);
  const PenSolution solved{1, {400, 1800}, -21, 15, Tool::nib, true, true};
  const auto entry = pen.panelFrame(rig.now, {9, rig.now}, f.data(), f.size(), &solved);
  CHECK(entry.count == 2 && entry.changes[0].phase == Phase::arrive && entry.changes[1].phase == Phase::hover);
  PenSample hover{};
  CHECK(decodePenReport(entry.changes[1].report, kPenReportBytes, hover));
  // Model the display mapping once, independently of the tilt transform.
  CHECK(hover.point.x == 400 && hover.point.y == 1800 && hover.axes.tiltX == -15 && hover.axes.tiltY == -21);
  const auto display = pat_rotate(rig.degrees, hover.point.x, hover.point.y, kPanelW, kPanelH);
  CHECK(display.x == 335 && display.y == 400 && display.width == 2136 && display.height == 3200);
  for (int i = 1; i <= 5; ++i) fingersAndPalm(i * 10);
  CHECK(rig.transitions() == first && nativeOpen(rig.r) == 2 && nativeBalanced(rig.r));
  const auto end = pen.disconnect();
  CHECK(end.count == 1 && end.changes[0].phase == Phase::depart);
  fingersAndPalm(70);
  CHECK(rig.transitions() == first && rig.r.cancels == 0);
  rig.lift();
  CHECK(rig.r.downs == 2 && rig.r.ups == 2 && nativeIdle(rig.r) && nativeBalanced(rig.r));
  for (int i = 0; i < 4; ++i) rig.frame({{500, 500, kFingerNodes}});
  rig.lift();
  CHECK(rig.r.downs == 3 && rig.r.ups == 3 && !rig.r.cancels && rig.transitions().size() == 6);
}

static void testPalms()
{
  {  // a palm resting while a finger drags: the palm never becomes a touch
    Rig rig;
    for (int i = 0; i <= 12; ++i) rig.frame({{1000 + 10 * i, 1000, kFingerNodes}, {2400, 1800, 80}});
    rig.lift();
    for (auto &e : rig.events) CHECK(e.children.size() <= 1);
    CHECK(rig.r.downs == 1 && rig.r.cancels == 0 && rig.tr.palmPoints >= 12);
  }
  {  // a palm-sized contact alone: no report at all
    Rig rig;
    for (int i = 0; i < 10; ++i) rig.frame({{1600, 1068, 90}});
    rig.lift();
    CHECK(rig.reports.empty() && rig.r.downs == 0);
  }
  {  // a finger that grows into a palm while another touches: every touch cancelled, then nothing until every contact is up
    Rig rig;
    for (int i = 0; i < 6; ++i) rig.frame({{1000, 1000, kFingerNodes}, {1300, 1000, kFingerNodes}});
    CHECK(rig.r.downs == 2);
    rig.frame({{1000, 1000, kFingerNodes}, {1300, 1000, 120}});
    CHECK(rig.r.palms == 1 && rig.r.cancels == 2 && rig.count(NativeNoteKind::cancel) == 2 && nativeBalanced(rig.r));
    const size_t n = rig.reports.size();
    // the cancel: both children with the cancel mask, then both released
    const Collection &cancel = rig.events[rig.events.size() - 2], &release = rig.events.back();
    CHECK(cancel.children.size() == 2);
    for (auto &ch : cancel.children) CHECK((ch.mask & kMaskCancel) != 0);
    CHECK(release.children.size() == 2);
    for (auto &ch : release.children) CHECK(!ch.touch && (ch.mask & kMaskTouch));
    for (int i = 0; i < 4; ++i) rig.frame({{1050, 1000, kFingerNodes}, {1300, 1000, 120}});
    CHECK(rig.reports.size() == n && !nativeIdle(rig.r));   // nothing more while any contact stays
    rig.lift();
    CHECK(nativeIdle(rig.r));
    for (int i = 0; i < 4; ++i) rig.frame({{2800, 300, kFingerNodes}});   // a new touch away from the palm's zone works again
    rig.lift();
    CHECK(rig.r.downs == 3 && rig.m.overloads == 0);
  }
}

static void testLost()
{
  Rig rig;
  TouchPower power;
  PanelPark park;
  for (int i = 0; i < 6; ++i) rig.frame({{1000, 1000, kFingerNodes}, {1300, 1000, kFingerNodes}});
  park.request();
  CHECK(power.step(false, 1, true) == PowerStep::mute);
  trackerCancel(rig.tr);
  NativeOut o;
  nativeCancel(rig.r, o);
  rig.take(o);
  CHECK(park.acknowledge() && !power.reporting());
  CHECK(o.count == 2 && rig.r.cancels == 2 && nativeIdle(rig.r) && trackerLive(rig.tr) == 0 && nativeBalanced(rig.r));
  CHECK(o.source.origin == NativeOrigin::driver);   // nobody lifted: no user activity (W-186)
  for (const auto &ch : rig.events.back().children) CHECK(!ch.touch);
  nativeCancel(rig.r, o);   // nothing touching: nothing sent
  CHECK(o.count == 0);
  park.release();
  CHECK(power.step(false, 1) == PowerStep::unmute && power.reporting());
  const size_t before = rig.events.size();
  for (int i = 0; i < 4; ++i) rig.frame({{2000, 800, kFingerNodes}});
  CHECK(rig.events.size() > before && rig.r.downs == 3);
  if (rig.events.size() > before) {
    CHECK(rig.events[before].children.size() == 1);
    for (const auto &ch : rig.events[before].children) CHECK(ch.touch && ch.index == 1);
  }
  rig.lift();
  CHECK(nativeIdle(rig.r) && rig.m.overloads == 0);
}

static void testRotation()
{
  {  // 90 degrees, desktop axes: the panel's (x, y) is the desktop's (h - 1 - y, x) over 2136 x 3200
    Rig rig;
    rig.degrees = 90;
    for (int i = 0; i < 4; ++i) rig.frame({{400, 1800, kFingerNodes}});
    const Child &ch = rig.events.front().children.front();
    CHECK(std::fabs(ch.x - (2135.0 - 1800) / 2135) < 0.003 && std::fabs(ch.y - 400.0 / 3199) < 0.003);
    rig.lift();
  }
  {  // 90 degrees, panel axes: the panel's own pixels
    Rig rig(true);
    rig.degrees = 90;
    for (int i = 0; i < 4; ++i) rig.frame({{400, 1800, kFingerNodes}});
    const Child &ch = rig.events.front().children.front();
    CHECK(std::fabs(ch.x - 400.0 / 3199) < 0.003 && std::fabs(ch.y - 1800.0 / 2135) < 0.003);
    rig.lift();
  }
  // Physical corner order TL, TR, BL, BR. The HID report uses that same order in panel mode.
  enum { TL, TR, BL, BR };
  const InjectContact corners[] = {
    {0, 0, kFingerNodes}, {kPanelW - 1, 0, kFingerNodes},
    {0, kPanelH - 1, kFingerNodes}, {kPanelW - 1, kPanelH - 1, kFingerNodes},
  };
  const unsigned desktopCorners[][4] = {{TL, TR, BL, BR}, {TR, BR, TL, BL}, {BR, BL, TR, TL}, {BL, TL, BR, TR}};
  const double xy[][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
  for (unsigned turn = 0; turn < 4; ++turn) {
    for (bool panelAxes : {true, false}) {
      for (unsigned corner = 0; corner < 4; ++corner) {
        Rig rig(panelAxes);
        rig.degrees = 90 * turn;
        for (int i = 0; i < 4; ++i) rig.frame({corners[corner]});
        const bool gotTouch = !rig.events.empty() && rig.events.front().children.size() == 1;
        CHECK(gotTouch);
        if (!gotTouch) continue;
        const Child &ch = rig.events.front().children.front();
        const unsigned expected = panelAxes ? corner : desktopCorners[turn][corner];
        CHECK(ch.touch && ch.x == xy[expected][0] && ch.y == xy[expected][1]);
      }
    }
  }
}

static void testInjectedScript()
{
  // a two-finger spread as the tablet test plays it, through injectAt per 8 ms frame
  InjectScript sc;
  const char *text = "80:1400,1068;1800,1068 600:900,1068;2300,1068 80:";
  CHECK(injectParse(text, unsigned(std::strlen(text)), sc) == 0);
  Rig rig;
  for (uint32_t t = 0;; t += 8) {
    if (t > sc.totalMs) t = sc.totalMs;
    MatrixPoint p[kMaxPoints] = {};
    InjectPen pen;
    const unsigned n = injectAt(sc, t, 200, p, pen);
    trackerUpdate(rig.tr, p, n, rig.now);
    NativeContact c[kMaxTracks];
    unsigned k = 0;
    for (const Track &tt : rig.tr.t)
      if (tt.state == TrackState::active) c[k++] = NativeContact{tt.id, tt.palm, tt.x, tt.y, tt.x, tt.y};
    NativeOut o;
    nativeUpdate(rig.r, c, k, kPanelW, kPanelH, kPanelW, kPanelH, o);
    rig.take(o);
    rig.now += 8;
    if (t >= sc.totalMs) break;
  }
  rig.lift(10);
  CHECK(rig.r.downs == 2 && rig.r.ups == 2 && rig.r.cancels == 0 && nativeIdle(rig.r));
  double spread0 = 0, spread1 = 0;
  for (auto &e : rig.events)
    if (e.children.size() == 2 && e.children[0].touch && e.children[1].touch) {
      const double s = std::fabs(e.children[0].x - e.children[1].x);
      if (spread0 == 0) spread0 = s;
      spread1 = s;
    }
  CHECK(spread0 > 0.1 && spread0 < 0.15 && spread1 > 0.42);   // 400 px -> 1400 px of 3200
}

// The frame thread's route (PianoTouch.cpp touches(), 2026-12-24: the native touch screen is the panel's only device): one acquire
// and one release of the non-recursive fScreenLock a frame, the native frame (nativeTrackFrame, the kext's own function) under it.
// The mock flags a recursive acquire, a double unlock and a frame that ends holding the lock. The rotation latch and the axes switch
// run inside the same hold but can neither lock nor return early, so they are not in the mirror.
struct ScreenLock {
  unsigned depth = 0, acquires = 0, releases = 0;
  void lock()
  {
    CHECK(depth == 0);
    ++depth;
    ++acquires;
  }
  void unlock()
  {
    CHECK(depth == 1);
    --depth;
    ++releases;
  }
  bool held() const { return depth != 0; }
  bool balanced() const { return depth == 0 && acquires == releases; }
};

struct TouchesRig {
  Tracker tr;
  NativeRouter nat;
  DriverModel m;
  ScreenLock lock;
  bool haveLock = true;    // fScreenLock != nullptr (piano-touch=2)
  bool screen = true;      // fScreen != nullptr
  bool replacing = false;  // fScreenReplacing
  bool busy = false;       // fScreenInputBusy
  bool accepting = true;   // touchAccepting(): the system on, the display on, the panel not parked
  bool realPath = true;    // frame(): a frame while not accepting is dropped before the tracker (PianoTouch.cpp frame())
  uint32_t degrees = 0;
  uint64_t now = 1000;
  unsigned reports = 0, cancelChildren = 0, unslotted = 0, frames = 0, unbalanced = 0;
  std::vector<Collection> events;
  explicit TouchesRig(TrackConfig tc = TrackConfig())
  {
    trackerReset(tr, tc);
    nativeReset(nat, false);
  }
  void take(const NativeOut &o)
  {
    reports += o.count;
    for (unsigned i = 0; i < o.count; ++i) {
      Collection c;
      if (!m.report(o.report[i], c)) continue;
      for (const Child &ch : c.children) cancelChildren += (ch.mask & kMaskCancel) != 0;
      events.push_back(c);
    }
  }
  // every active finger (palms never) holds a touching slot of the screen after the frame, whatever joined or left
  void checkSlotted()
  {
    for (const Track &t : tr.t) {
      if (t.state != TrackState::active || t.palm) continue;
      bool slotted = false;
      for (const NativeSlotRec &k : nat.slot) slotted = slotted || (k.state == NativeSlotState::touching && k.track == t.id);
      unslotted += !slotted && !nat.blocked && nat.full == 0;
    }
  }
  void frame(std::vector<InjectContact> pts, std::vector<bool> firm = {})
  {
    MatrixPoint p[kMaxPoints] = {};
    InjectScript sc;
    sc.count = 1;
    sc.s[0].ms = 0;
    sc.s[0].n = uint8_t(pts.size());
    for (unsigned i = 0; i < pts.size(); ++i) sc.s[0].c[i] = pts[i];
    InjectPen pen;
    const unsigned n = injectAt(sc, 0, 200, p, pen);
    for (unsigned i = 0; i < n && i < firm.size(); ++i)
      if (firm[i]) p[i].peak = TrackConfig().fastPeak;   // a firm touch: the tracker's one-frame start
    if (!accepting && realPath) {   // frame(): `if (!fPower.reporting() || inputQuiescing()) return` before the tracker
      ++frames;
      now += 8;
      return;
    }
    trackerUpdate(tr, p, n, now);
    ++frames;
    if (haveLock) {   // touches(): the frame's single acquire
      lock.lock();
      busy = trackerLive(tr) != 0;
      if (screen) {
        NativeOut no;
        nativeFrame(nat, tr, degrees, accepting, no);
        CHECK(lock.held());   // the native frame under the lock
        take(no);
        if (accepting) checkSlotted();
        unbalanced += !nativeBalanced(nat);   // nativeCheck("frame")
      } else if (busy && replacing) {
        nat.blocked = true;
      }
      lock.unlock();
    }
    CHECK(!lock.held());
    now += 8;
  }
  void lift(unsigned k = 8) { for (unsigned i = 0; i < k; ++i) frame({}); }
  // lost(): every contact ends, every live touch is cancelled
  void lose()
  {
    trackerCancel(tr);
    if (!haveLock) return;
    lock.lock();
    busy = false;
    NativeOut no;
    nativeCancel(nat, no);
    if (screen) take(no);
    unbalanced += !nativeBalanced(nat);   // nativeCheck("cancel")
    lock.unlock();
  }
  // endInjected(): the script played out; what it left down lifts (or, touch no longer accepted, lost() cancels it)
  void endInjected()
  {
    if (!trackerLive(tr) && nativeIdle(nat)) return;
    if (!haveLock || !accepting) {
      lose();
      return;
    }
    lock.lock();
    NativeOut no;
    nativeSourceEnd(nat, tr, degrees, no);
    if (screen) take(no);
    unbalanced += !nativeBalanced(nat);
    busy = false;
    lock.unlock();
  }
  // the transducers the HID side holds touching or in range (IOHIDEventDriver's states)
  unsigned hidOpen() const
  {
    unsigned n = 0;
    for (const auto &st : m.states) n += st.touch || st.range;
    return n;
  }
};

static void testTouchesLockFlow()
{
  const std::vector<InjectContact> one{{800, 600, kFingerNodes}}, two{{800, 600, kFingerNodes}, {1300, 600, kFingerNodes}};
  {  // the screen published: one acquire and one release a frame, both fingers the screen's, nothing cancelled
    TouchesRig s;
    for (int i = 0; i < 6; ++i) s.frame(one);
    for (int i = 0; i < 6; ++i) s.frame(two);
    s.lift();
    CHECK(s.lock.acquires == 20 && s.lock.releases == 20 && s.lock.balanced());
    CHECK(s.nat.downs == 2 && s.nat.ups == 2 && s.nat.cancels == 0 && s.cancelChildren == 0 && s.unslotted == 0);
  }
  {  // the screen being replaced (root's "uuid="): nothing delivered, the slots paused until clear glass
    TouchesRig s;
    s.screen = false;
    s.replacing = true;
    for (int i = 0; i < 4; ++i) s.frame(one);
    CHECK(s.nat.blocked && s.reports == 0 && s.lock.balanced());
  }
  {  // waiting for the display UUID (no screen, not replacing): nothing delivered, nothing blocked (publishNative resets anyway)
    TouchesRig s;
    s.screen = false;
    for (int i = 0; i < 4; ++i) s.frame(two);
    CHECK(!s.nat.blocked && s.reports == 0 && s.lock.acquires == 4 && s.lock.balanced());
  }
  {  // piano-touch=1 (no lock, nothing published): never locked, nothing sent
    TouchesRig s;
    s.haveLock = false;
    for (int i = 0; i < 5; ++i) s.frame(two);
    CHECK(s.lock.acquires == 0 && s.reports == 0);
  }
}

// The field mix of the 12-24 boot (W-174: 45 two-finger gestures, 67 one-finger touches) on the native design: every finger is a
// touch of its own from its first counted frame to its lift, a second finger never cancels the first (the 43 cancels of the
// multitouch takeover are gone), the counters are downs = ups = every finger, cancels 0; lost() then cancels what is live.
static void testRoutingCounters()
{
  TouchesRig s;
  auto twoFinger = [&](bool together, bool firm) {   // index then middle 500 px to its right, a 120 px scroll down together
    if (!together)
      for (int i = 0; i < 4; ++i) s.frame({{900, 700, kFingerNodes}});
    for (int i = 0; i < 12; ++i)
      s.frame({{900, 700 + 10 * i, kFingerNodes}, {1400, 700 + 10 * i, kFingerNodes}}, {together && firm, firm});
    s.lift();
  };
  for (int i = 0; i < 26; ++i) twoFinger(false, true);    // a firm second finger
  for (int i = 0; i < 17; ++i) twoFinger(false, false);   // a normal second finger
  for (int i = 0; i < 2; ++i) twoFinger(true, false);     // both at once
  for (int i = 0; i < 67; ++i) {                          // single-finger taps and drags
    for (int f = 0; f < 6; ++f) s.frame({{600 + 4 * f * (i % 2), 1200, kFingerNodes}});
    s.lift();
  }
  CHECK(s.nat.downs == 45 * 2 + 67 && s.nat.ups == s.nat.downs && s.nat.cancels == 0 && s.nat.maxFingers == 2);
  CHECK(s.nat.full == 0 && s.nat.palms == 0 && s.cancelChildren == 0 && s.unslotted == 0 && s.m.overloads == 0);
  CHECK(nativeIdle(s.nat) && s.lock.balanced());
  // two distinct path indices in every two-finger report
  unsigned pairs = 0;
  for (const Collection &e : s.events) {
    unsigned touching = 0;
    uint32_t a = 0, b = 0;
    for (const Child &ch : e.children)
      if (ch.touch) (touching++ ? b : a) = ch.index;
    if (touching == 2) { ++pairs; CHECK(a != b && a >= 1 && b >= 1 && a <= 2 && b <= 2); }
  }
  CHECK(pairs >= 45 * 10);
  // lost() mid-gesture (sleep, display off, a closed cover): both touches cancelled once, then released
  for (int i = 0; i < 6; ++i) s.frame({{900, 700 + 10 * i, kFingerNodes}, {1400, 700 + 10 * i, kFingerNodes}});
  const unsigned before = s.cancelChildren;
  s.lose();
  CHECK(s.nat.cancels == 2 && s.cancelChildren == before + 2 && nativeIdle(s.nat) && nativeBalanced(s.nat));
  CHECK(!s.events.empty() && s.events.back().children.size() == 2);
  for (const Child &ch : s.events.back().children) CHECK(!ch.touch);
  s.lift();
  // and under a lone finger: one cancel more
  for (int i = 0; i < 4; ++i) s.frame({{700, 700, kFingerNodes}});
  s.lose();
  CHECK(s.nat.cancels == 3 && s.cancelChildren == before + 3 && s.unbalanced == 0);
  s.lift();
  CHECK(nativeIdle(s.nat) && s.lock.balanced());
}

// Ten fingers through the tracker: ten slots, path indices 1..10 distinct in one report; an eleventh contact is counted, not sent; a
// finger that lifts is sent lifting once and its slot is not given to a finger landing in the same frame (lift before reuse), only
// from the next frame on.
static void testTenContactsAndReuse()
{
  TouchesRig s;
  std::vector<InjectContact> ten;
  for (unsigned i = 0; i < kScreenSlots; ++i) ten.push_back({int32_t(150 + 300 * i), 900, kFingerNodes});
  for (int f = 0; f < 4; ++f) s.frame(ten);
  CHECK(s.nat.downs == kScreenSlots && s.nat.maxFingers == kScreenSlots && s.nat.full == 0 && s.unslotted == 0);
  CHECK(!s.events.empty() && s.events.back().children.size() == kScreenSlots);
  uint32_t seen = 0;
  for (const Child &ch : s.events.back().children) {
    CHECK(ch.touch && ch.finger && ch.index >= 1 && ch.index <= kScreenSlots && !(seen & (1u << ch.index)));
    seen |= 1u << ch.index;
  }
  CHECK(seen == 0x7fe);
  CHECK(s.m.overloads == 0);
  // an eleventh contact: the tracker follows ten (TouchTrack.h kMaxTracks), the eleventh is counted there, never sent
  static_assert(kMaxTracks == kScreenSlots, "every followed finger has a slot");
  std::vector<InjectContact> eleven = ten;
  eleven.push_back({1500, 1800, kFingerNodes});
  for (int f = 0; f < 4; ++f) s.frame(eleven);
  CHECK(s.tr.noSlot >= 1 && s.nat.full == 0 && s.nat.downs == kScreenSlots && s.events.back().children.size() == kScreenSlots);
  CHECK(s.m.overloads == 0);
  s.lift();
  CHECK(s.nat.ups == kScreenSlots && nativeIdle(s.nat));
  // three fingers; the first lifts as a fourth lands in the same frame: the lift is sent in slot 1, the newcomer takes slot 4
  // (slot 1 is not free in the frame its lift goes out); a fifth landing later takes slot 1
  TouchesRig r;
  NativeRouter &n = r.nat;
  NativeContact c[3] = {{1, false, 800, 900, 0, 0}, {2, false, 1300, 900, 0, 0}, {3, false, 1800, 900, 0, 0}};
  NativeOut o;
  nativeUpdate(n, c, 3, kPanelW, kPanelH, kPanelW, kPanelH, o);
  CHECK(o.count == 1 && n.downs == 3 && n.slot[0].track == 1);
  c[0] = NativeContact{4, false, 2300, 900, 0, 0};
  nativeUpdate(n, c, 3, kPanelW, kPanelH, kPanelW, kPanelH, o);
  CHECK(o.count == 1 && n.ups == 1 && n.downs == 4);
  CHECK(o.report[0][1] == kSlotValid && o.report[0][2] == 1);                          // slot 1: the lift (no tip), contact 1
  CHECK((o.report[0][1 + 3 * kScreenSlotBytes] & kSlotTip) && o.report[0][2 + 3 * kScreenSlotBytes] == 4);   // the newcomer: slot 4
  CHECK(n.slot[0].state == NativeSlotState::lifting && n.slot[3].track == 4);
  c[1] = NativeContact{5, false, 2800, 900, 0, 0};                                      // finger 2 lifts, a fifth lands
  nativeUpdate(n, c, 3, kPanelW, kPanelH, kPanelW, kPanelH, o);
  CHECK(n.slot[0].state == NativeSlotState::touching && n.slot[0].track == 5);          // slot 1 again, its lift went out
  CHECK((o.report[0][1] & kSlotTip) && o.report[0][2] == 1 && o.report[0][1 + kScreenSlotBytes] == kSlotValid);
  nativeUpdate(n, nullptr, 0, kPanelW, kPanelH, kPanelW, kPanelH, o);
  nativeUpdate(n, nullptr, 0, kPanelW, kPanelH, kPanelW, kPanelH, o);
  CHECK(nativeIdle(n) && n.cancels == 0);
}

// Sleep, the display off and a closed cover (the display off, or a panel park: a mute) end every contact and cancel every live touch:
// PianoTouch.cpp powerStep runs lost() exactly for powerEndsTouches; the resume and the unmute cancel nothing, and touch works again.
static void testPowerCancels()
{
  CHECK(powerEndsTouches(PowerStep::suspend) && powerEndsTouches(PowerStep::mute));
  CHECK(!powerEndsTouches(PowerStep::none) && !powerEndsTouches(PowerStep::resume) && !powerEndsTouches(PowerStep::unmute));
  struct Case { const char *what; bool systemOff; int display; bool hold; PowerStep want; };
  const Case cases[] = {
    {"system sleep", true, 1, false, PowerStep::suspend},
    {"display off", false, 0, false, PowerStep::mute},
    {"cover closed: panel park", false, 1, true, PowerStep::mute},
  };
  for (const Case &k : cases) {
    TouchesRig s;
    TouchPower power;
    for (int i = 0; i < 6; ++i) s.frame({{1000, 1000, kFingerNodes}, {1400, 1000, kFingerNodes}});
    CHECK(s.nat.downs == 2 && !nativeIdle(s.nat));
    const PowerStep step = power.step(k.systemOff, k.display, k.hold);
    CHECK(step == k.want);
    if (powerEndsTouches(step)) s.lose();
    if (!(s.nat.cancels == 2 && s.cancelChildren == 2 && nativeIdle(s.nat) && trackerLive(s.tr) == 0)) std::printf("  %s\n", k.what);
    CHECK(s.nat.cancels == 2 && s.cancelChildren == 2 && nativeIdle(s.nat) && trackerLive(s.tr) == 0);
    for (const Child &ch : s.events.back().children) CHECK(!ch.touch);
    const PowerStep back = power.step(false, 1);
    CHECK((back == PowerStep::resume || back == PowerStep::unmute) && !powerEndsTouches(back) && power.reporting());
    for (int i = 0; i < 4; ++i) s.frame({{2000, 800, kFingerNodes}});
    s.lift();
    CHECK(s.nat.downs == 3 && s.nat.ups == 1 && s.nat.cancels == 2 && s.m.overloads == 0 && s.lock.balanced() && s.unbalanced == 0);
  }
}

// ------------------------------------------------------------------------- W-181: every touch ends exactly once at every transition
// pad2 12-24 (touch-dark, touch-sleep): two injected fingers held, the display turned off: downs +2, ups +0, cancels +1. The console
// showed both touches cancelled (one cancel report with tip + Untouch on slots 1 and 2, then the release): the counter counted the cancel
// call, not the touches (TouchNative.h cancelAll's ++r.cancels). The invariant now: downs = ups + cancels + down now, after every frame
// and every cancel, and the HID side holds no transducer touching or in range once a transition has ended the touches.
static std::vector<InjectContact> spread(unsigned n, int32_t y = 900)
{
  std::vector<InjectContact> v;
  for (unsigned i = 0; i < n; ++i) v.push_back({int32_t(150 + 300 * i), y, kFingerNodes});
  return v;
}

// The cancel event of a transition: one child per touch that was down, each with the cancel mask, distinct path indices.
static void checkCancelEvent(const TouchesRig &s, size_t from, unsigned n)
{
  unsigned cancels = 0;
  uint32_t seen = 0;
  for (size_t i = from; i < s.events.size(); ++i)
    for (const Child &ch : s.events[i].children)
      if (ch.mask & kMaskCancel) {
        CHECK(ch.index >= 1 && ch.index <= kScreenSlots && !(seen & (1u << ch.index)));
        seen |= 1u << ch.index;
        ++cancels;
      }
  if (cancels != n) std::printf("  cancel children %u, want %u\n", cancels, n);
  CHECK(cancels == n);
}

static void testTransitionsEndEveryContact()
{
  struct Case { const char *what; bool systemOff; int display; bool hold; };
  const Case cases[] = {
    {"system sleep", true, 1, false},
    {"display off", false, 0, false},
    {"cover closed: panel park", false, 1, true},
  };
  for (unsigned n : {2u, 3u, 5u, 10u})
    for (const Case &k : cases) {
      TouchesRig s;
      TouchPower power;
      for (int i = 0; i < 6; ++i) s.frame(spread(n));
      CHECK(s.nat.downs == n && nativeOpen(s.nat) == n && s.hidOpen() == n);
      const size_t mark = s.events.size();
      const PowerStep step = power.step(k.systemOff, k.display, k.hold);
      CHECK(powerEndsTouches(step));
      s.lose();
      s.accepting = power.reporting();
      CHECK(!s.accepting);
      if (s.nat.cancels != n) std::printf("  %s, %u fingers: cancels %u\n", k.what, n, s.nat.cancels);
      CHECK(s.nat.cancels == n && s.nat.ups == 0 && nativeOpen(s.nat) == 0 && nativeBalanced(s.nat));
      CHECK(s.hidOpen() == 0);   // no transducer left touching or in range
      checkCancelEvent(s, mark, n);
      // frames arriving after the transition (the fingers still there): the real path drops them, nothing opens or is sent
      const unsigned reports = s.reports;
      for (int i = 0; i < 4; ++i) s.frame(spread(n));
      CHECK(s.reports == reports && s.nat.downs == n && nativeOpen(s.nat) == 0 && s.hidOpen() == 0 && trackerLive(s.tr) == 0);
      // a frame reaching touches() anyway (a frame racing the transition, the stall path): nativeFrame opens nothing either
      s.realPath = false;
      for (int i = 0; i < 3; ++i) s.frame(spread(n));   // past the tracker's confirmation (2 frames)
      s.realPath = true;
      CHECK(s.reports == reports && s.nat.downs == n && nativeOpen(s.nat) == 0 && s.hidOpen() == 0);
      s.lose();   // the stall path: the tracker holds contacts, so lost()
      // a second transition in a row (the display off, then the system sleep; or the park, then the sleep): nothing more
      const PowerStep again = power.step(true, k.display, k.hold);
      if (powerEndsTouches(again)) s.lose();
      CHECK(s.reports == reports && s.nat.cancels == n && nativeBalanced(s.nat));
      // back: the fingers still on the glass are new touches, and they lift normally
      const PowerStep back = power.step(false, 1);
      CHECK(!powerEndsTouches(back) && power.reporting());
      s.accepting = true;
      for (int i = 0; i < 4; ++i) s.frame(spread(n, 1500));
      s.lift();
      CHECK(s.nat.downs == 2 * n && s.nat.ups == n && s.nat.cancels == n && nativeIdle(s.nat) && s.hidOpen() == 0);
      CHECK(s.unbalanced == 0 && s.m.overloads == 0 && s.lock.balanced());
    }
}

// A transition in the middle of a multi-contact change: three touches, then one frame in which the first lifts and a fourth lands
// (its lift goes out in slot 1, the newcomer takes slot 4), then the transition: the lifted touch ended once (an up), the other three
// once each (cancels), nothing left on the HID side.
static void testTransitionMidChange()
{
  TouchesRig s;
  NativeRouter &n = s.nat;
  NativeContact c[3] = {{1, false, 800, 900, 0, 0}, {2, false, 1300, 900, 0, 0}, {3, false, 1800, 900, 0, 0}};
  NativeOut o;
  nativeUpdate(n, c, 3, kPanelW, kPanelH, kPanelW, kPanelH, o);
  s.take(o);
  c[0] = NativeContact{4, false, 2300, 900, 0, 0};
  nativeUpdate(n, c, 3, kPanelW, kPanelH, kPanelW, kPanelH, o);
  s.take(o);
  CHECK(n.downs == 4 && n.ups == 1 && nativeOpen(n) == 3 && n.slot[0].state == NativeSlotState::lifting && nativeBalanced(n));
  const size_t mark = s.events.size();
  s.lose();
  CHECK(n.downs == 4 && n.ups == 1 && n.cancels == 3 && nativeOpen(n) == 0 && nativeBalanced(n));
  checkCancelEvent(s, mark, 3);
  CHECK(s.hidOpen() == 0 && s.unbalanced == 0);
  // the cancel never names slot 1 (its lift already went out): exactly one end for contact 1
  for (size_t i = mark; i < s.events.size(); ++i)
    for (const Child &ch : s.events[i].children) CHECK(ch.index != 1);
}

// The injection's path (PianoTouch.cpp playInject): an injected hold interrupted by the display off (interrupt(): lost(), then return),
// and a script that ends with its contacts still held by the tracker (endInjected: they lift, once).
static void testInjectedTransition()
{
  for (unsigned fingers : {2u, 3u, 5u}) {
    std::string text = "80:";
    for (unsigned i = 0; i < fingers; ++i) text += (i ? ";" : "") + std::to_string(1000 + 300 * i) + ",1068";
    std::string hold = text.substr(3);
    text += " 8000:" + hold + " 80:";
    InjectScript sc;
    CHECK(injectParse(text.c_str(), unsigned(text.size()), sc) == 0);
    TouchesRig s;
    TouchPower power;
    size_t mark = 0;
    bool interrupted = false;
    for (uint32_t t = 0;; t += 8) {
      if (t > sc.totalMs) t = sc.totalMs;
      if (t == 400) {   // the display goes off with every finger down: interrupt() sees it before the next frame
        CHECK(powerEndsTouches(power.step(false, 0)));
        mark = s.events.size();
      }
      if (!power.reporting()) {   // interrupt(): lost(), the script abandoned
        s.lose();
        s.accepting = false;
        interrupted = true;
        break;
      }
      MatrixPoint p[kMaxPoints] = {};
      InjectPen pen;
      const unsigned k = injectAt(sc, t, 200, p, pen);
      trackerUpdate(s.tr, p, k, s.now);
      s.lock.lock();
      NativeOut no;
      nativeFrame(s.nat, s.tr, 0, s.accepting, no);
      s.take(no);
      s.unbalanced += !nativeBalanced(s.nat);
      s.lock.unlock();
      s.now += 8;
      if (t >= sc.totalMs) break;
    }
    CHECK(interrupted && s.nat.downs == fingers && s.nat.ups == 0 && s.nat.cancels == fingers && nativeBalanced(s.nat));
    checkCancelEvent(s, mark, fingers);
    CHECK(s.hidOpen() == 0 && s.unbalanced == 0 && s.lock.balanced());
  }
  {  // a script whose last segment still holds two fingers, the tracker slower to lift than the ten empty frames (hold 20)
    TrackConfig tc;
    tc.hold = 20;
    tc.liftMs = 0;
    TouchesRig s(tc);
    for (int i = 0; i < 6; ++i) s.frame(spread(2));
    for (int i = 0; i < 10; ++i) s.frame({});   // playInject's empty frames: the tracker still holds both
    CHECK(trackerLive(s.tr) == 2 && nativeOpen(s.nat) == 2);
    s.endInjected();
    CHECK(s.nat.downs == 2 && s.nat.ups == 2 && s.nat.cancels == 0 && nativeIdle(s.nat) && trackerLive(s.tr) == 0);
    CHECK(s.hidOpen() == 0 && s.unbalanced == 0);
    s.endInjected();   // nothing left: nothing sent
    CHECK(s.nat.ups == 2 && s.hidOpen() == 0);
  }
}

static void testInjectParse()
{
  InjectScript s;
  const char *ok = "60:1400,1068;1800,1068 400:1000,1068;2200,1068 60:";
  CHECK(injectParse(ok, unsigned(std::strlen(ok)), s) == 0);
  CHECK(s.count == 3 && s.totalMs == 520 && s.s[0].n == 2 && s.s[1].n == 2 && s.s[2].n == 0);
  CHECK(s.s[1].c[1].x == 2200 && s.s[1].c[1].area == kFingerNodes);
  const char *palm = "100:2400,1800,90";
  CHECK(injectParse(palm, unsigned(std::strlen(palm)), s) == 0 && s.s[0].c[0].area == 90);
  struct Bad { const char *t; unsigned at; };
  const Bad bad[] = {{"", 1}, {"x:", 1}, {"60", 3}, {"60:1,", 6}, {"60:5000,10", 11}, {"60:10,10,0", 11},
                     {"60:1,1;2,2;3,3;4,4;5,5;6,6", 24}, {"20000:1,1", 6}, {"60:1,1x", 7}};
  for (const Bad &b : bad) {
    const unsigned at = injectParse(b.t, unsigned(std::strlen(b.t)), s);
    if (at != b.at) std::printf("  parse %-28s -> %u (want %u)\n", b.t, at, b.at);
    CHECK(at == b.at);
  }
  // interpolation: halfway through the second segment, the middle of the way
  CHECK(injectParse(ok, unsigned(std::strlen(ok)), s) == 0);
  MatrixPoint p[kInjectMaxContacts];
  InjectPen pen;
  CHECK(injectAt(s, 0, 200, p, pen) == 2 && p[0].x == 1400);
  CHECK(injectAt(s, 60 + 200, 200, p, pen) == 2 && p[0].x == 1200 && p[1].x == 2000);
  CHECK(injectAt(s, 470, 200, p, pen) == 0);
  CHECK(injectAt(s, 9999, 200, p, pen) == 0);
  CHECK(p[0].peak == 250 && p[0].strong && p[0].area == kFingerNodes);
  CHECK(!pen.there);
  // the pen beside a finger: its own, not one of the points; without a force it hovers
  const char *draw = "40:p100,200;1400,1068 80:p300,400,8191;1400,1068 40:1400,1068";
  CHECK(injectParse(draw, unsigned(std::strlen(draw)), s) == 0);
  CHECK(injectAt(s, 0, 200, p, pen) == 1 && p[0].x == 1400 && pen.there && pen.x == 100 && !pen.force);
  CHECK(injectAt(s, 80, 200, p, pen) == 1 && pen.x == 200 && pen.y == 300 && pen.force == 8191);
  CHECK(injectAt(s, 130, 200, p, pen) == 1 && !pen.there);
  for (const char *b : {"40:p", "40:p1,1,0", "40:p1,1,8192", "40:pp1,1"}) CHECK(injectParse(b, unsigned(std::strlen(b)), s) != 0);
  // a palm's points are a palm to the tracker (palmNodes 48 by default)
  CHECK(injectParse(palm, unsigned(std::strlen(palm)), s) == 0);
  CHECK(injectAt(s, 0, 200, p, pen) == 1 && p[0].area == 90 && p[0].r1 > p[0].r0 && p[0].c1 > p[0].c0);
  Tracker tr;
  trackerReset(tr, TrackConfig());
  for (int i = 0; i < 4; ++i) trackerUpdate(tr, p, 1, 1000 + 8 * i);
  CHECK(tr.palmPoints >= 4 && trackerActive(tr, true) == 0);
}

static void testUuid()
{
  CHECK(screenUuidValid("01234567-89AB-CDEF-0123-456789abcdef"));
  CHECK(!screenUuidValid(nullptr) && !screenUuidValid("") && !screenUuidValid("<main>"));
  CHECK(!screenUuidValid("01234567-89AB-CDEF-0123-456789abcde"));     // 35 characters
  CHECK(!screenUuidValid("01234567-89AB-CDEF-0123-456789abcdef0"));   // 37
  CHECK(!screenUuidValid("0123456789AB-CDEF-0123-456789abcdef-"));    // dashes misplaced
  CHECK(!screenUuidValid("01234567-89AB-CDEF-0123-456789abcdeg"));    // not hex
}

int main()
{
  testPenBesideFingers();
  testUuid();
  testDescriptor();
  testDriverModel();
  testTap();
  testDrag();
  testTwoFingers();
  testSlotOverflow();
  testPalms();
  testLost();
  testRotation();
  testInjectedScript();
  testTouchesLockFlow();
  testRoutingCounters();
  testTenContactsAndReuse();
  testPowerCancels();
  testTransitionsEndEveryContact();
  testTransitionMidChange();
  testInjectedTransition();
  testInjectParse();
  if (failures) {
    std::printf("touch_native_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("touch_native_host: all passed (descriptor %u bytes, report %u bytes, %u slots%s)\n", kScreenDescriptor.length,
              kScreenReportBytes, kScreenSlots,
#ifdef HAVE_SDK_USAGES
              ", usages checked against the SDK"
#else
              ""
#endif
  );
  return 0;
}
