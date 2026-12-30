// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoInput's portable parts: SpmiObserver.h on an SPMI arbiter v7 model (APID map, owner table, observer
// channels), Buttons.h's decoding and debounce, PowerKey.h (the power key held back for PianoPolicy, through the debounce at the
// 10 ms rate, and its reset after a wake), and HidReports.h's buttons descriptor (parsed item by item: the bits it declares are
// the bits the driver sends).
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. buttons_host.cpp -o /tmp/buttons_host && /tmp/buttons_host
#include "SpmiObserver.h"
#include "Buttons.h"
#include "HidReports.h"
#include "KeyCombo.h"
#include "PowerKey.h"
#include "KeySim.h"
#include "VolumeOrientation.h"
#include <cstdio>
#include <map>
#include <vector>

using namespace pianoinput;
static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// The arbiter: PON (PPID 0x013) twice, at APID 4 owned by EE 3 and at APID 9 owned by EE 0; GPIO6 (PPID 0x18d) at APID 200.
struct Arb {
  std::map<uint32_t, uint32_t> core, cnfg, obsv;
  std::map<uint32_t, uint8_t> regs;   // PPID << 8 | register
  std::map<uint32_t, uint32_t> apidPpid;
  uint32_t failStatus = 0;            // the status a read completes with (0: success)
  bool hang = false;                  // a read never completes
  unsigned commands = 0, delays = 0, otherWrites = 0;
  Arb()
  {
    core[0] = 0x70010000;
    core[4] = 0x80000000u | 300;      // count in bits 10:0
    place(4, 0x013, 3);
    place(9, 0x013, 0);
    place(200, 0x18d, 0);
  }
  void place(uint32_t apid, uint32_t ppid, uint32_t owner)
  {
    core[kSpmiApidMap + 4 * apid] = 1u << 31 | ppid << 8;
    cnfg[4 * apid] = owner;
    apidPpid[apid] = ppid;
  }
  static uint32_t rd(void *c, Window w, uint32_t o)
  {
    Arb &a = *static_cast<Arb *>(c);
    return (w == Window::core ? a.core : w == Window::cnfg ? a.cnfg : a.obsv)[o];
  }
  static void wr(void *c, Window w, uint32_t o, uint32_t v)
  {
    Arb &a = *static_cast<Arb *>(c);
    if (w != Window::obsv || o % kObsvStride != kObsvCmd) { ++a.otherWrites; return; }
    ++a.commands;
    const uint32_t apid = o / kObsvStride, opcode = v >> 27, reg = (v >> 4) & 0xff, count = (v & 7) + 1;
    CHECK(opcode == kOpExtReadL && count == 1);
    if (a.hang) { a.obsv[o + kObsvStatus] = 0; return; }
    a.obsv[o + kObsvStatus] = kStatusDone | a.failStatus;
    a.obsv[o + kObsvData] = a.regs[a.apidPpid[apid] << 8 | reg];
  }
  static void delay(void *c, unsigned) { ++static_cast<Arb *>(c)->delays; }
  Io io() { return {this, rd, wr, delay}; }
};

static void testSpmi()
{
  Arb m;
  const Io io = m.io();
  const Arbiter a = spmiArbiter(io);
  CHECK(a.v7 && a.count == 300 && a.version == 0x70010000);
  const Apid pon = spmiFindApid(io, a, kPonPpid), gpio = spmiFindApid(io, a, kVolUpGpioPpid), none = spmiFindApid(io, a, 0x071);
  CHECK(pon.apid == 9 && pon.owner == 0);   // EE 0's entry over EE 3's
  CHECK(gpio.apid == 200 && gpio.owner == 0);
  CHECK(none.apid < 0);

  m.regs[0x013 << 8 | kRegRtStatus] = 0xc0;
  m.regs[0x18d << 8 | kRegRtStatus] = 0x01;
  uint8_t v = 0;
  uint32_t st = 0;
  CHECK(spmiRead8(io, pon.apid, kRegRtStatus, &v, &st) == ReadResult::ok && v == 0xc0 && st == kStatusDone);
  CHECK(spmiRead8(io, gpio.apid, kRegRtStatus, &v) == ReadResult::ok && v == 0x01);
  CHECK(m.otherWrites == 0);   // the only stores are observer commands

  m.failStatus = 1u << 2;   // denied
  v = 0x5a;
  CHECK(spmiRead8(io, pon.apid, kRegRtStatus, &v, &st) == ReadResult::error && v == 0x5a && st == (kStatusDone | 4));
  m.failStatus = 0;
  m.hang = true;
  const unsigned before = m.delays;
  // 1000 polls of 1 us, then (PianoSpmi.h) up to 5000 us more inside the hold for the command in flight to finish
  CHECK(spmiRead8(io, pon.apid, kRegRtStatus, &v) == ReadResult::timeout && m.delays - before == 1000 + 5000);

  Arb old;
  old.core[0] = 0x50000000;   // v5: not read
  CHECK(!spmiArbiter(old.io()).v7);
}

static void testDecode()
{
  CHECK(decodeKeys(0x00, 0x01) == 0);
  CHECK(decodeKeys(0x80, 0x01) == kKeyPower);
  CHECK(decodeKeys(0x40, 0x01) == kKeyVolumeDown);
  CHECK(decodeKeys(0x00, 0x00) == kKeyVolumeUp);
  CHECK(decodeKeys(0xff, 0xfe) == kKeysAll);
  CHECK(decodeKeys(0x3f, 0xff) == 0);   // other PON bits are not keys
}

static void testDebounce()
{
  {   // a press after kDebounceMs of stable samples, a release likewise; a 20 ms bounce changes nothing
    Debounce d;
    uint64_t t = 0;
    for (; t < 100; t += kPollMs) CHECK(d.update(true, 0, t) == 0);
    CHECK(d.update(true, kKeyVolumeUp, t) == 0);
    t += kPollMs;
    CHECK(d.update(true, kKeyVolumeUp, t) == 0);
    t += kPollMs;
    CHECK(d.update(true, kKeyVolumeUp, t) == 0);
    t += kPollMs;
    CHECK(d.update(true, kKeyVolumeUp, t) == 0);   // 30 ms
    t += kPollMs;
    CHECK(d.update(true, kKeyVolumeUp, t) == kKeyVolumeUp);   // 40 ms
    t += kPollMs;
    CHECK(d.update(true, 0, t) == kKeyVolumeUp);   // a 20 ms bounce
    t += kPollMs;
    CHECK(d.update(true, 0, t) == kKeyVolumeUp);
    t += kPollMs;
    CHECK(d.update(true, kKeyVolumeUp, t) == kKeyVolumeUp);
    for (unsigned i = 0; i < 4; ++i) CHECK(d.update(true, 0, t += kPollMs) == kKeyVolumeUp);   // up for 0-30 ms
    CHECK(d.update(true, 0, t += kPollMs) == 0);   // released after 40 ms up
  }
  {   // a key down from the start is reported only after it has been up once
    Debounce d;
    uint64_t t = 1000;
    for (unsigned i = 0; i < 20; ++i, t += kPollMs) CHECK(d.update(true, kKeyPower, t) == 0);
    for (unsigned i = 0; i < 6; ++i, t += kPollMs) CHECK(d.update(true, 0, t) == 0);
    uint8_t got = 0;
    for (unsigned i = 0; i < 6; ++i, t += kPollMs) got = d.update(true, kKeyPower, t);
    CHECK(got == kKeyPower);
  }
  {   // read errors: shorter than the debounce keep the key, longer release it
    Debounce d;
    uint64_t t = 0;
    for (unsigned i = 0; i < 10; ++i, t += kPollMs) d.update(true, 0, t);
    for (unsigned i = 0; i < 6; ++i, t += kPollMs) d.update(true, kKeyVolumeDown, t);
    CHECK(d.update(true, kKeyVolumeDown, t) == kKeyVolumeDown);
    t += kPollMs;
    CHECK(d.update(false, 0, t) == kKeyVolumeDown);
    t += kPollMs;
    CHECK(d.update(true, kKeyVolumeDown, t) == kKeyVolumeDown);
    uint8_t got = kKeyVolumeDown;
    for (unsigned i = 0; i < 6; ++i) got = d.update(false, kKeyVolumeDown, t += kPollMs);
    CHECK(got == 0);
  }
}

static void testIndependentDebounce()
{
  Debounce d;
  CHECK(d.update(true, 0, 0) == 0 && d.update(true, 0, kDebounceMs) == 0);
  // The power line keeps bouncing while volume-up is pressed, then released.
  for (uint64_t t = 40; t < 136; t += 8) {
    const uint8_t noisyPower = t & 8 ? kKeyPower : 0;
    const uint8_t volUp = t < 88 ? kKeyVolumeUp : 0;
    CHECK(d.update(true, uint8_t(noisyPower | volUp), t) == (t >= 72 && t < 120 ? kKeyVolumeUp : 0));
  }
  CHECK(d.update(true, kKeyVolumeDown, 136) == 0);
  CHECK(d.update(true, kKeyVolumeDown, 167) == 0);
  CHECK(d.update(true, kKeyVolumeDown, 168) == kKeyVolumeDown);
  CHECK(d.update(false, kKeysAll, 176) == kKeyVolumeDown);
  CHECK(d.update(false, kKeysAll, 207) == kKeyVolumeDown);
  CHECK(d.update(false, kKeysAll, 208) == 0);
}

static void testVolumeReadRecovery()
{
  constexpr uint64_t d = kDebounceMs;
  for (const uint8_t key : {kKeyVolumeUp, kKeyVolumeDown}) {
    const uint8_t readable = key == kKeyVolumeUp ? kKeyPower | kKeyVolumeDown : 0;
    for (const bool resumed : {false, true}) {
      Debounce filter;
      if (resumed) filter.resetAfterSleep();
      CHECK(filter.updateKeys(readable, 0, 0) == 0);
      CHECK(filter.updateKeys(readable, 0, d) == 0);
      CHECK(filter.update(true, key, 2 * d) == 0);
      CHECK(filter.update(true, key, 3 * d) == 0);   // Held through startup or wake; no valid up yet.
      CHECK(filter.update(true, 0, 4 * d) == 0);
      CHECK(filter.update(true, 0, 5 * d) == 0);
      CHECK(filter.update(true, key, 6 * d) == 0);
      CHECK(filter.update(true, key, 7 * d) == key);
      CHECK(filter.updateKeys(readable, key, 8 * d) == key);
      CHECK(filter.updateKeys(readable, key, 9 * d - 1) == key);
      CHECK(filter.updateKeys(readable, key, 9 * d) == 0);   // Release HID after a sustained outage.
      CHECK(filter.update(true, key, 10 * d) == 0);
      CHECK(filter.update(true, key, 11 * d) == 0);          // The same physical press cannot restart.
      CHECK(filter.update(true, 0, 12 * d) == 0);
      CHECK(filter.update(true, 0, 13 * d) == 0);
      CHECK(filter.updateKeys(readable, 0, 14 * d) == 0);
      CHECK(filter.updateKeys(readable, 0, 15 * d) == 0);
      CHECK(filter.update(true, key, 16 * d) == 0);
      CHECK(filter.update(true, key, 17 * d) == key);        // A previously released key stays armed.
    }
  }
}

// The key thread's waits (nextSampleMs + Debounce) over a press of `length` ms starting at `start`: whether it was reported, when (ms
// after the press began), and the samples in the ten quiet seconds before it. With interrupts the thread wakes at both edges.
struct PressRun {
  bool reported = false, released = false;
  uint64_t reportedAfter = 0;
  unsigned quietSamples = 0;
};
static PressRun runPress(bool interrupt, uint64_t start, uint64_t length, uint8_t key = kKeyVolumeUp)
{
  Debounce d;
  PressRun r;
  const uint64_t end = start + length + 3000;
  for (uint64_t t = 0; t < end;) {
    const uint8_t down = d.update(true, t >= start && t < start + length ? key : 0, t);
    if (t >= start - 10000 && t < start) ++r.quietSamples;
    if ((down & key) && !r.reported) {
      r.reported = true;
      r.reportedAfter = t - start;
    }
    if (r.reported && !(down & key)) r.released = true;
    const auto ms = d.nextSample(t, nextSampleMs(d.busy(), false, interrupt));
    uint64_t next = ms ? t + ms : end;
    if (interrupt)
      for (uint64_t edge : {start, start + length})
        if (t < edge && edge < next) next = edge;
    t = next;
  }
  return r;
}

static void testWaits()
{
  // Interrupts: nothing at all while the keys are quiet, and a press is reported one debounce after it began, whatever its length
  // above that and wherever it falls.
  for (uint64_t phase = 0; phase < 40; phase += 3)
    for (uint64_t length : {45ull, 82ull, 400ull, 2000ull}) {
      const PressRun r = runPress(true, 20000 + phase, length, kKeyPower);
      CHECK(r.reported && r.released && r.quietSamples == 0);
      CHECK(r.reportedAfter <= kDebounceMs + kPollMs);
    }
  CHECK(!runPress(true, 20000, 30).reported);   // below the debounce
  // Without a working interrupt: every deliberate press still arrives.
  for (uint64_t phase = 0; phase < 40; ++phase) {
    const PressRun r = runPress(false, 20000 + phase, 100);
    CHECK(r.reported && r.released && r.reportedAfter <= kIdlePollMs + kDebounceMs + kPollMs);
  }
  // A failed read or report is tried again soon, whatever the keys say.
  CHECK(nextSampleMs(false, true, true) == kPollMs && nextSampleMs(true, false, true) == kPollMs);
  // A key held at start (never up yet) is sampled until it is released, and never reported.
  Debounce d;
  for (uint64_t t = 0; t < 2000; t += kPollMs) {
    CHECK(d.update(true, kKeyPower, t) == 0);
    CHECK(nextSampleMs(d.busy(), false, true) == kPollMs);
  }
}

// The poll loop's power-key path as PianoInput.cpp runs it: raw samples every 10 ms through Debounce, PowerKey on its output, the
// report to macOS per sample, PianoPolicy's answer. Records every report change and every question to PianoPolicy.
struct KeyRun {
  struct Ask { uint64_t at; uint32_t heldMs; };
  std::vector<std::pair<uint64_t, uint8_t>> reports;   // (ms, report) at each change, a pulse as two entries
  std::vector<Ask> asks;
  std::vector<uint64_t> screenshots;
  Debounce d;
  KeyCombo c;
  PowerKey k;
  VolumeOrientation orient{90};
  int rotation = 90;
  uint8_t sent = 0;
  bool policyThere = true, policyTakes = true, lit = true;
  uint8_t mask = kKeysAll;
  void sample(uint8_t raw, uint64_t t, uint8_t valid = kKeysAll)
  {
    const uint8_t down = d.updateKeys(valid, raw, t);
    const bool ponValid = (valid & kKeyPower) != 0;
    const bool chordEnabled = (mask & kScreenshotKeys) == kScreenshotKeys && lit && policyThere;
    const ComboStep combo = c.update(down, chordEnabled, t, ponValid);
    if (combo.screenshot) {
      k.reset();
      screenshots.push_back(t);
    }
    const bool power = combo.keys & kKeyPower;
    const bool hold = k.starts(power) && (mask & kKeyPower) && policyThere;
    uint32_t held = 0;
    const PowerStep step = k.update(power, hold, t, &held, ponValid);
    uint8_t mappedNear = kKeyNearVolume;
    const uint8_t mappedKeys = orient.mapReportKeys(down, combo.keys, combo.pulseNear, rotation, kKeyNearVolume, &mappedNear);
    const uint8_t report = k.report(mappedKeys, mask);
    if (combo.pulseNear) reports.push_back({t, sent = uint8_t(report | (mappedNear & mask))});
    if (step == PowerStep::ask) {
      asks.push_back({t, held});
      if (!policyTakes) {
        reports.push_back({t, uint8_t(report | kKeyPower)});
        reports.push_back({t, report});
        sent = report;
      }
    }
    if (report != sent) {
      reports.push_back({t, report});
      sent = report;
    }
  }
  // raw: the power key down from `from` for `length` ms (plus `other` held throughout), sampled every 10 ms until `until`
  void press(uint64_t from, uint64_t length, uint64_t until, uint8_t other = 0, uint64_t start = 0)
  {
    for (uint64_t t = start; t < until; t += kPollMs) sample(uint8_t(other | (t >= from && t < from + length ? kKeyPower : 0)), t);
  }
};

static void testPowerHandoff()
{
  constexpr uint8_t ponKeys = kKeyPower | kKeyVolumeDown;
  KeyRun r;
  r.d.resetAfterSleep();
  // A failed startup sample says nothing about the wake press.
  r.sample(0, 0, 0);
  r.sample(0, 10, ponKeys);
  // The next distinct press starts before a normal 32 ms startup rearm.
  for (unsigned t = 20; t <= 80; t += 10) r.sample(kKeyPower, t, ponKeys);
  CHECK(r.k.holding());
  for (unsigned t = 90; t <= 130; t += 10) r.sample(0, t, ponKeys);
  CHECK(r.asks.size() == 1 && r.reports.empty());

  for (unsigned t = 140; t <= 180; t += 10) r.sample(kKeyPower, t);
  CHECK(r.k.holding());
  // Losing PON can release HID state. The inferred release cannot request
  // sleep, and the same held key cannot become a new press when reads return.
  for (unsigned t = 190; t <= 250; t += 10) r.sample(0, t, kKeyVolumeUp);
  for (unsigned t = 260; t <= 320; t += 10) r.sample(kKeyPower, t);
  CHECK(!r.k.holding() && r.asks.size() == 1);
  for (unsigned t = 330; t <= 370; t += 10) r.sample(0, t);
  r.press(380, 100, 540, 0, 380);
  CHECK(r.asks.size() == 2 && r.reports.empty());

  KeyRun longKey;
  longKey.press(100, 2000, 1750);
  CHECK(longKey.k.reported() && longKey.k.longPresses() == 1);
  for (unsigned t = 1750; t <= 1800; t += 10) longKey.sample(0, t, 0);
  CHECK(!longKey.k.reported() && longKey.asks.empty() && longKey.reports.size() == 2 && longKey.reports.back().second == 0);
}

static void testKeyCombo()
{
  using Reports = std::vector<std::pair<uint64_t, uint8_t>>;
  constexpr uint8_t kFar = uint8_t(kKeysAll & ~kScreenshotKeys);
  constexpr uint64_t kLate = kDebounceMs + kPollMs - kDebounceMs % kPollMs;   // from an edge to its debounced sample
  struct Span { uint64_t from, to; };
  auto run = [](Span power, Span near, Span far = {0, 0}, void (*set)(KeyRun &) = nullptr) {
    KeyRun r;
    if (set) set(r);
    for (uint64_t t = 0; t < 4000; t += kPollMs)
      r.sample(uint8_t((t >= power.from && t < power.to ? kKeyPower : 0) | (t >= near.from && t < near.to ? kKeyNearVolume : 0) |
                       (t >= far.from && t < far.to ? kFar : 0)), t);
    return r;
  };
  // Either key first, up to the delay apart: one screenshot at the first release, and neither key's own work.
  for (int delta : {-150, -60, 0, 60, 150}) {
    const uint64_t near = uint64_t(1000 + delta);
    for (uint64_t release : {1240, 1300, 1360}) {
      const KeyRun r = run({1000, 1300}, {near, release});
      CHECK(r.screenshots == std::vector<uint64_t>{(release < 1300 ? release : 1300) + kLate} && r.reports.empty() && r.asks.empty());
    }
  }
  // Further apart each key does its own work. The near one is late by the delay only when it is the first.
  KeyRun r = run({1160, 1360}, {1000, 1360});
  CHECK(r.screenshots.empty() && r.asks.size() == 1);
  CHECK((r.reports == Reports{{1000 + kLate + kCombineKeyDelayMs, kKeyNearVolume}, {1360 + kLate, 0}}));
  r = run({1000, 1360}, {1160, 1360});
  CHECK(r.screenshots.empty() && r.asks.size() == 1 && (r.reports == Reports{{1160 + kLate, kKeyNearVolume}, {1360 + kLate, 0}}));
  // The near key alone, short and long; and short before a press of power.
  r = run({0, 0}, {1000, 1090});
  CHECK((r.reports == Reports{{1090 + kLate, kKeyNearVolume}, {1090 + kLate, 0}}));
  r = run({0, 0}, {1000, 1800});
  CHECK((r.reports == Reports{{1000 + kLate + kCombineKeyDelayMs, kKeyNearVolume}, {1800 + kLate, 0}}));
  r = run({1140, 1320}, {1000, 1080});
  CHECK(r.screenshots.empty() && r.asks.size() == 1 && (r.reports == Reports{{1080 + kLate, kKeyNearVolume}, {1080 + kLate, 0}}));
  // The far key is never late, is no part of a chord, and ends one.
  r = run({0, 0}, {0, 0}, {1000, 1090});
  CHECK((r.reports == Reports{{1000 + kLate, kFar}, {1090 + kLate, 0}}));
  r = run({1000, 1220}, {0, 0}, {1020, 1220});
  CHECK(r.screenshots.empty() && r.asks.size() == 1 && r.reports.front() == (std::pair<uint64_t, uint8_t>{1020 + kLate, kFar}));
  for (Span near : {Span{1000, 1400}, Span{1030, 1400}, Span{1060, 1400}})
    for (Span far : {Span{1000, 1400}, Span{1040, 1400}, Span{1200, 1400}}) CHECK(run({1030, 1400}, near, far).screenshots.empty());
  // Held on, the chord is the power key's long press.
  r = run({1000, 3200}, {1060, 3200});
  CHECK(r.screenshots.empty() && r.asks.empty() && r.k.longPresses() == 1);
  CHECK((r.reports == Reports{{1000 + kLate + kLongPressMs, kKeyPower}, {3200 + kLate, 0}}));
  // One for each time both were up.
  r = KeyRun();
  for (uint64_t t = 0; t < 4000; t += kPollMs) {
    const bool power = (t >= 500 && t < 1500) || (t >= 2000 && t < 2250);
    const bool near = (t >= 520 && t < 750) || (t >= 950 && t < 1200) || (t >= 2020 && t < 2250);
    r.sample(uint8_t((power ? kKeyPower : 0) | (near ? kKeyNearVolume : 0)), t);
  }
  CHECK(r.screenshots.size() == 2 && r.reports.empty() && r.asks.empty());
  // In the dark the power key is the power key.
  r = run({1060, 1260}, {1000, 1260}, {0, 0}, [](KeyRun &k) { k.lit = false; });
  CHECK(r.screenshots.empty() && r.asks.size() == 1 && (r.reports == Reports{{1000 + kLate, kKeyNearVolume}, {1260 + kLate, 0}}));
  // Without PianoPolicy both go to macOS as they are.
  r = run({1060, 1260}, {1000, 1260}, {0, 0}, [](KeyRun &k) { k.policyThere = false; });
  CHECK(r.screenshots.empty() && (r.reports == Reports{{1000 + kLate, kKeyNearVolume}, {1060 + kLate, kScreenshotKeys}, {1260 + kLate, 0}}));
  // A system sleep forgets a chord, and a key that waits for one.
  for (uint8_t keys : {kScreenshotKeys, kKeyNearVolume}) {
    r = KeyRun();
    for (uint64_t t = 0; t < 2000; t += kPollMs) {
      if (t == 1100) r.d = Debounce(), r.c.reset(), r.k.reset();
      r.sample(t >= 1000 && t < 1100 ? keys : 0, t);
    }
    CHECK(r.screenshots.empty() && r.reports.empty() && r.asks.empty());
  }
  // A sustained PON bus fault during a chord or a nearFirst hold never fires a spurious screenshot or volume pulse.
  for (uint8_t keys : {kScreenshotKeys, kKeyNearVolume}) {
    r = KeyRun();
    for (uint64_t t = 0; t < 2000; t += kPollMs) {
      const uint8_t valid = (t >= 1080 && t < 1160) ? kKeyVolumeUp : kKeysAll;
      r.sample(t >= 1000 && t < 1200 ? keys : 0, t, valid);
    }
    CHECK(r.screenshots.empty() && r.reports.empty() && r.asks.empty());
  }
}

static void testPowerKey()
{
  {   // no PianoPolicy: reported as it happens (as before), nobody asked
    KeyRun r;
    r.policyThere = false;
    r.press(1000, 300, 3000);
    CHECK(r.asks.empty());
    CHECK(r.reports.size() == 2 && r.reports[0].second == kKeyPower && r.reports[1].second == 0);
    CHECK(r.reports[0].first >= 1000 + kDebounceMs && r.reports[0].first <= 1000 + kDebounceMs + kPollMs);
    CHECK(r.reports[1].first >= 1300 + kDebounceMs && r.reports[1].first <= 1300 + kDebounceMs + kPollMs);
  }
  {   // PianoPolicy takes a short press: nothing reaches macOS; asked once, on the release, with the press's length
    KeyRun r;
    r.press(1000, 300, 3000);
    CHECK(r.reports.empty());
    CHECK(r.asks.size() == 1 && r.asks[0].heldMs >= 290 && r.asks[0].heldMs <= 310);
    CHECK(r.asks[0].at >= 1300 + kDebounceMs && r.asks[0].at <= 1300 + kDebounceMs + kPollMs);
    CHECK(r.k.shortPresses() == 1 && r.k.longPresses() == 0 && !r.k.reported());
  }
  {   // PianoPolicy does not take it (level 1, no system sleep, powerkey=0): the Power usage down and up at the release
    KeyRun r;
    r.policyTakes = false;
    r.press(1000, 200, 3000);
    CHECK(r.asks.size() == 1);
    CHECK(r.reports.size() == 2 && r.reports[0].second == kKeyPower && r.reports[1].second == 0 && r.reports[0].first == r.asks[0].at &&
          r.reports[1].first == r.asks[0].at);
  }
  {   // a long press: down at 1.5 s, up at the release; PianoPolicy is not asked
    KeyRun r;
    r.press(1000, 2500, 5000);
    CHECK(r.asks.empty());
    CHECK(r.reports.size() == 2 && r.reports[0].second == kKeyPower && r.reports[1].second == 0);
    const uint64_t pressed = r.reports[0].first - kLongPressMs;   // the debounced press
    CHECK(pressed >= 1000 + kDebounceMs && pressed <= 1000 + kDebounceMs + kPollMs);
    CHECK(r.reports[1].first >= 3500 + kDebounceMs && r.reports[1].first <= 3500 + kDebounceMs + kPollMs);
    CHECK(r.k.longPresses() == 1 && r.k.shortPresses() == 0);
  }
  {   // the threshold: 1490 ms debounced is short; a press seen down 1500 ms after its debounced start is long
    KeyRun s;
    s.press(1000, 1490, 4000);
    CHECK(s.asks.size() == 1 && s.asks[0].heldMs == 1490 && s.reports.empty());
    KeyRun l;
    l.press(1000, 1510, 4000);
    CHECK(l.asks.empty() && l.reports.size() == 2);
  }
  {   // the other keys pass while the power key is held back; a volume key held with it stays reported
    KeyRun r;
    for (uint64_t t = 0; t < 4000; t += kPollMs)
      r.sample(uint8_t((t >= 500 && t < 3000 ? kKeyVolumeUp : 0) | (t >= 1000 && t < 1400 ? kKeyPower : 0)), t);
    CHECK(r.asks.size() == 1);
    CHECK(r.reports.size() == 2 && r.reports[0].second == kKeyVolumeUp && r.reports[1].second == 0);
  }
  {   // the power key masked (piano-input-mask): never held back, never reported, never asked
    KeyRun r;
    r.mask = kKeyVolumeUp | kKeyVolumeDown;
    r.press(1000, 300, 3000);
    CHECK(r.asks.empty() && r.reports.empty());
  }
  {   // PianoPolicy appears during a press that started reported: it stays reported until its release
    KeyRun r;
    r.policyThere = false;
    for (uint64_t t = 0; t < 3000; t += kPollMs) {
      if (t == 1100) r.policyThere = true;
      r.sample(t >= 1000 && t < 1500 ? kKeyPower : 0, t);
    }
    CHECK(r.asks.empty() && r.reports.size() == 2);
    r.press(3500, 200, 5000, 0, 3000);   // the next press is held back
    CHECK(r.asks.size() == 1 && r.reports.size() == 2);
  }
  {   // a system sleep during a long press (reported down): after the wake the filter and the key are reset; the key read up
      // gives the release at once; a key still down after the wake is reported only after it has been up once
    KeyRun r;
    r.press(1000, 3000, 2800);   // long press reported at ~2540 ms, still down at 2800
    CHECK(r.reports.size() == 1 && r.reports[0].second == kKeyPower);
    r.d = Debounce();
    r.k.reset();
    r.press(0, 0, 3200, 0, 2800);   // after the wake: up
    CHECK(r.reports.size() == 2 && r.reports[1].second == 0 && r.reports[1].first == 2800);
    KeyRun h;
    h.press(1000, 3000, 2800);
    h.d = Debounce();
    h.k.reset();
    for (uint64_t t = 2800; t < 5000; t += kPollMs) h.sample(kKeyPower, t);   // held through the wake: not reported, not asked
    CHECK(h.asks.empty() && h.reports.size() == 2 && h.reports[1].second == 0);
    for (uint64_t t = 5000; t < 6000; t += kPollMs) h.sample(0, t);
    CHECK(h.asks.empty() && h.reports.size() == 2);
    h.press(6000, 200, 7000, 0, 6000);   // the next real press goes to PianoPolicy
    CHECK(h.asks.size() == 1);
  }
}

static void testKeyBurstsAndResume()
{
  KeyRun r;
  r.policyThere = false;
  r.sample(0, 0);
  r.sample(0, kDebounceMs);
  uint64_t now = 40;
  for (unsigned i = 0; i < 12; ++i) {
    const uint8_t key = i % 3 == 0 ? kKeyPower : i % 3 == 1 ? kKeyVolumeUp : kKeyVolumeDown;
    r.sample(key, now);
    r.sample(key, now + kDebounceMs);
    r.sample(0, now + 40);
    r.sample(0, now + 40 + kDebounceMs);
    now += 80;
    CHECK(r.reports.size() == 2 * (i + 1) && r.reports.back().second == 0);
    CHECK(r.reports.size() >= 2 && r.reports[r.reports.size() - 2].second == key);
  }
  r.sample(kKeysAll, now);
  r.sample(kKeysAll, now + kDebounceMs);
  CHECK(r.sent == kKeysAll);
  r.d = Debounce();
  r.k.reset();
  now += 1000;
  r.sample(kKeysAll, now);
  CHECK(r.sent == 0 && r.reports.back().first == now);
  r.sample(kKeysAll, now + 40);
  r.sample(kKeyPower, now + 80);
  r.sample(kKeyPower, now + 80 + kDebounceMs);
  r.sample(kKeysAll, now + 120);
  r.sample(kKeysAll, now + 120 + kDebounceMs);
  CHECK(r.sent == (kKeyVolumeUp | kKeyVolumeDown) && r.asks.empty());
}

// A HID 1.11 short-item walk of the buttons descriptor: the input bits in order with their (page, usage).
static void testDescriptor()
{
  struct Field { uint32_t page, usage; bool constant; };
  std::vector<Field> bits;
  std::vector<uint32_t> usages;
  uint32_t page = 0, size = 0, count = 0, depth = 0, appPage = 0, appUsage = 0;
  const uint8_t *p = kButtonsDescriptor, *end = p + sizeof kButtonsDescriptor;
  while (p < end) {
    const uint8_t prefix = *p++;
    const unsigned n = (prefix & 3) == 3 ? 4 : prefix & 3;
    CHECK(p + n <= end);
    uint32_t value = 0;
    for (unsigned i = 0; i < n; ++i) value |= uint32_t(p[i]) << (8 * i);
    p += n;
    switch (prefix & 0xfc) {
    case 0x04: page = value; break;
    case 0x74: size = value; break;
    case 0x94: count = value; break;
    case 0x08: usages.push_back(value); break;
    case 0xa0:
      if (!depth) { appPage = page; appUsage = usages.empty() ? 0 : usages[0]; CHECK(value == 1); }
      ++depth;
      usages.clear();
      break;
    case 0xc0: CHECK(depth > 0); --depth; break;
    case 0x80:
      for (uint32_t i = 0; i < size * count; ++i)
        bits.push_back({page, (value & 1) || usages.empty() ? 0 : usages[i < usages.size() ? i : usages.size() - 1], (value & 1) != 0});
      usages.clear();
      break;
    case 0x14: case 0x24: break;   // logical minimum/maximum
    default: std::printf("FAIL: unexpected item %02x\n", prefix); ++failures;
    }
  }
  CHECK(depth == 0);
  CHECK(appPage == deviceInfo(Kind::buttons).usagePage && appUsage == deviceInfo(Kind::buttons).usage);
  CHECK(bits.size() == 8 * kButtonsReportBytes);
  auto bitOf = [&](uint8_t key) { unsigned i = 0; while (!((key >> i) & 1)) ++i; return bits[i]; };
  CHECK(!bitOf(kKeyPower).constant && bitOf(kKeyPower).page == 0x0c && bitOf(kKeyPower).usage == 0x30);
  CHECK(!bitOf(kKeyVolumeUp).constant && bitOf(kKeyVolumeUp).usage == 0xe9);
  CHECK(!bitOf(kKeyVolumeDown).constant && bitOf(kKeyVolumeDown).usage == 0xea);
  for (unsigned i = 3; i < bits.size(); ++i) CHECK(bits[i].constant);
  CHECK(deviceInfo(Kind::buttons).descriptor == kButtonsDescriptor && deviceInfo(Kind::buttons).descriptorBytes == sizeof kButtonsDescriptor);
}

// KeySim.h (machdep.piano_input_sim): the value's decoding, the refusals, and a simulated press through the same debounce and
// PowerKey.h path as a PMIC sample (KeyRun), short, long and a volume key; a system sleep ends it.
static void testKeySim()
{
  uint8_t keys = 0;
  uint32_t ms = 0;
  CHECK(decodeSim(300, &keys, &ms) && keys == kKeyPower && ms == 300);
  CHECK(decodeSim((int64_t(kKeyVolumeUp) << 16) | 200, &keys, &ms) && keys == kKeyVolumeUp && ms == 200);
  CHECK(decodeSim((int64_t(kKeyVolumeDown) << 16) | 10000, &keys, &ms) && keys == kKeyVolumeDown && ms == 10000);
  CHECK(!decodeSim(0, &keys, &ms) && !decodeSim(-300, &keys, &ms) && !decodeSim(49, &keys, &ms) && !decodeSim(10001, &keys, &ms));
  CHECK(!decodeSim(int64_t(8) << 16 | 300, &keys, &ms));   // a bit above the three keys
  {
    KeySim k;
    CHECK(k.arm(false, 300, 0) == SimResult::off && k.refused == 1 && !k.active(0));
    CHECK(k.arm(true, 20, 0) == SimResult::invalid && k.refused == 2);
    CHECK(k.arm(true, 300, 1000) == SimResult::ok && k.presses == 1 && k.active(1000));
    CHECK(k.arm(true, 300, 1100) == SimResult::busy && k.refused == 3);
    CHECK(k.held(1299) == kKeyPower && k.held(1300) == 0 && !k.active(1300));
    CHECK(k.arm(true, 300, 1400) == SimResult::ok && k.presses == 2);
    k.reset();
    CHECK(k.held(1500) == 0 && !k.active(1500));
  }
  // the keys settled up first (as after start), the press armed at 1000 ms by "the sysctl", sampled every 10 ms from there
  auto run = [](KeyRun &r, KeySim &k, int64_t value, uint64_t until) {
    for (uint64_t t = 0; t < until; t += kPollMs) {
      if (t == 1000) CHECK(k.arm(true, value, t) == SimResult::ok);
      r.sample(k.held(t), t);
    }
  };
  {   // a short simulated press: PianoPolicy is asked once, on the release, nothing reaches macOS
    KeyRun r;
    KeySim k;
    run(r, k, 300, 3000);
    CHECK(r.reports.empty());
    CHECK(r.asks.size() == 1 && r.asks[0].heldMs >= 290 && r.asks[0].heldMs <= 310);
  }
  {   // a long simulated press (2000 ms): the HID Power usage down at 1.5 s, up at the release; PianoPolicy not asked
    KeyRun r;
    KeySim k;
    run(r, k, 2000, 5000);
    CHECK(r.asks.empty() && r.k.longPresses() == 1);
    CHECK(r.reports.size() == 2 && r.reports[0].second == kKeyPower && r.reports[1].second == 0);
  }
  {   // without PianoPolicy the simulated power key is reported as it happens, like a real one
    KeyRun r;
    r.policyThere = false;
    KeySim k;
    run(r, k, 300, 3000);
    CHECK(r.asks.empty() && r.reports.size() == 2 && r.reports[0].second == kKeyPower);
  }
  {   // vol- (the volume path the physical key would take): the consumer bit down and up
    KeyRun r;
    KeySim k;
    run(r, k, (int64_t(kKeyVolumeDown) << 16) | 150, 3000);
    CHECK(r.asks.empty() && r.reports.size() == 2 && r.reports[0].second == kKeyVolumeDown && r.reports[1].second == 0);
  }
  {   // under the debounce: a 50 ms press still passes the 32 ms debounce at the 10 ms rate
    KeyRun r;
    KeySim k;
    run(r, k, (int64_t(kKeyVolumeUp) << 16) | 50, 2000);
    CHECK(r.reports.size() == 2 && r.reports[0].second == kKeyVolumeUp);
  }
}

static void testKeyArm()
{
  SummaryWindow guard;
  for (int i = 0; i < 8; ++i) CHECK(guard.admit(0));
  CHECK(!guard.admit(9)); // stuck despite apparent key bits
  CHECK(guard.admit(10));
}

static void testInputIrq()
{
  // Only our bits may be acknowledged.
  uint32_t clear = 0;
  CHECK(accEntry(0xc8, kAccKeys[0], &clear) && clear == 0xc0);
  CHECK(!accEntry(0, kAccKeys[0], &clear) && clear == 0);
  CHECK(accEntry(kPonPower, kAccKeys[0], &clear) && clear == kPonPower);              // KPDPWR: kicked
  CHECK(accEntry(0x10, kAccKeys[0], &clear) == false && clear == 0);
  CHECK(accEntry(kGpioLevel, kAccKeys[1], &clear) && clear == kGpioLevel);            // GPIO6, vol+ (active low)
  CHECK(accEntry(kPonPower | kPonVolumeDown, kAccKeys[0], &clear) && clear == (kPonPower | kPonVolumeDown));

}

static void testVolumeOrientation()
{
  CHECK(validRotationDegrees(0) && validRotationDegrees(90) && validRotationDegrees(180) && validRotationDegrees(270));
  CHECK(!validRotationDegrees(-90) && !validRotationDegrees(45) && !validRotationDegrees(360));
  CHECK(volumeSwappedForRotation(0) && !volumeSwappedForRotation(90) &&
        !volumeSwappedForRotation(180) && volumeSwappedForRotation(270));

  // Upper/right physical volume button in each orientation must always emit kKeyVolumeUp,
  // and lower/left physical volume button must always emit kKeyVolumeDown.
  struct Case {
    int degrees;
    uint8_t upperOrRightRaw;
    uint8_t lowerOrLeftRaw;
  };
  constexpr Case kCases[] = {
    {0, kKeyVolumeDown, kKeyVolumeUp},     // top edge: right is raw Vol-, left is raw Vol+
    {90, kKeyVolumeUp, kKeyVolumeDown},    // right edge: upper is raw Vol+, lower is raw Vol-
    {180, kKeyVolumeUp, kKeyVolumeDown},   // bottom edge: right is raw Vol+, left is raw Vol-
    {270, kKeyVolumeDown, kKeyVolumeUp},   // left edge: upper is raw Vol-, lower is raw Vol+
  };
  for (const Case &tc : kCases) {
    CHECK(remapVolumeKeys(tc.upperOrRightRaw, tc.degrees) == kKeyVolumeUp);
    CHECK(remapVolumeKeys(tc.lowerOrLeftRaw, tc.degrees) == kKeyVolumeDown);
    CHECK(remapVolumeKeys(kKeyPower | tc.upperOrRightRaw, tc.degrees) == (kKeyPower | kKeyVolumeUp));
    CHECK(remapVolumeKeys(kVolumeKeys, tc.degrees) == kVolumeKeys);

    // End-to-end through Debounce + KeyCombo + VolumeOrientation (including <150 ms pulseNear tap!).
    for (uint64_t holdMs : {80ull, 260ull}) {
      KeyRun r;
      r.orient.reset(tc.degrees);
      r.rotation = tc.degrees;
      for (uint64_t t = 0; t < 1800; t += kPollMs)
        r.sample(t >= 500 && t < 500 + holdMs ? tc.upperOrRightRaw : 0, t);
      CHECK(r.screenshots.empty() && r.reports.size() == 2 &&
            r.reports[0].second == kKeyVolumeUp && r.reports[1].second == 0 && r.sent == 0);

      KeyRun r2;
      r2.orient.reset(tc.degrees);
      r2.rotation = tc.degrees;
      for (uint64_t t = 0; t < 1800; t += kPollMs)
        r2.sample(t >= 500 && t < 500 + holdMs ? tc.lowerOrLeftRaw : 0, t);
      CHECK(r2.screenshots.empty() && r2.reports.size() == 2 &&
            r2.reports[0].second == kKeyVolumeDown && r2.reports[1].second == 0 && r2.sent == 0);
    }

    // Hardware Power + physical Vol- screenshot chord never breaks in any orientation.
    KeyRun shot;
    shot.orient.reset(tc.degrees);
    shot.rotation = tc.degrees;
    for (uint64_t t = 0; t < 2000; t += kPollMs)
      shot.sample(t >= 600 && t < 900 ? uint8_t(kKeyPower | kKeyNearVolume) : 0, t);
    CHECK(shot.screenshots.size() == 1 && shot.reports.empty() && shot.asks.empty() && shot.sent == 0);
  }

  // Rotation change while a volume key is held (or held in KeyCombo nearFirst) must NEVER flip direction mid-press
  // or leave a stuck key, and must take effect on the very next press after release.
  {
    KeyRun r;
    r.orient.reset(0);
    r.rotation = 0;
    for (uint64_t t = 0; t < 2600; t += kPollMs) {
      if (t == 700) r.rotation = 90;   // display rotates mid-hold while raw Vol+ is down
      const uint8_t raw = (t >= 500 && t < 900) || (t >= 1400 && t < 1600) ? kKeyVolumeUp : 0;
      r.sample(raw, t);
    }
    // First hold started at 0 deg -> kKeyVolumeDown down & up cleanly; second hold at 90 deg -> kKeyVolumeUp down & up.
    CHECK(r.reports.size() == 4);
    CHECK(r.reports[0].second == kKeyVolumeDown && r.reports[1].second == 0);
    CHECK(r.reports[2].second == kKeyVolumeUp && r.reports[3].second == 0 && r.sent == 0);
  }
  {
    // Short <150 ms tap of raw Vol- (pulseNear) when rotation changes mid-tap at t=560 ms.
    KeyRun r;
    r.orient.reset(0);
    r.rotation = 0;
    for (uint64_t t = 0; t < 2000; t += kPollMs) {
      if (t == 560) r.rotation = 90;
      const uint8_t raw = (t >= 500 && t < 590) || (t >= 1200 && t < 1290) ? kKeyNearVolume : 0;
      r.sample(raw, t);
    }
    CHECK(r.reports.size() == 4);
    CHECK(r.reports[0].second == kKeyVolumeUp && r.reports[1].second == 0);
    CHECK(r.reports[2].second == kKeyVolumeDown && r.reports[3].second == 0 && r.sent == 0);
  }
}

int main()
{
  testWaits();
  testKeyArm();
  testInputIrq();
  testSpmi();
  testDecode();
  testDebounce();
  testIndependentDebounce();
  testVolumeReadRecovery();
  testKeyCombo();
  testPowerKey();
  testPowerHandoff();
  testKeyBurstsAndResume();
  testKeySim();
  testDescriptor();
  testVolumeOrientation();
  if (failures) {
    std::printf("buttons_host: %d checks, %d failure(s)\n", checks, failures);
    return 1;
  }
  std::printf("buttons_host: %d checks passed\n", checks);
  return 0;
}
