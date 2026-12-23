// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of Trips.h (each sensor's trips and its threshold window) and TsensIrq.h (the TSENS upper/lower threshold interrupts,
// piano-thermal-irq) against the model of the controllers and their level lines in TsensModel.h:
//   - the encoders and the handler's decision (service): what is masked and cleared, strays;
//   - the windows: every reached set and window against a model written after Linux's thermal core (a threshold per trip that moves
//     between the trip and its release), over random readings and several sets of limits; every trip is an existing limit;
//   - the start: the quiet masks, the TM_INT_EN fix-up, the proof on every controller, the arming;
//   - crossings: one interrupt each, the window moves with the reached trips, none inside the hysteresis, a reading that dithers at a
//     trip does not storm; a word is written only when it changes; a change of the limits;
//   - an interrupt that is lost, late, repeated or spurious, a controller that was reset, a dead line (readings and heartbeats),
//     the end of the path: everything back as found;
//   - suspend: lower masked with the upper armed, a crossing while masked is seen at the unmask, a heartbeat after the wake;
//   - the synthetic test (piano-thermal-irq-test); a record that arrives inside a step; the write allowlist; random faults.
//   uplow_host         run the tests
//   uplow_host --threads   the handler, the thread and the temperatures as real threads (built with -fsanitize=thread)
//   uplow_host --map   print the controllers' TM addresses and SPIs for tooling/k27/check-tsens-irq.py
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. uplow_host.cpp -o /tmp/uplow_host && /tmp/uplow_host
#include "TsensModel.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <random>
#include <thread>

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static unsigned notesWith(const char *what)
{
  unsigned n = 0;
  for (const std::string &s : gModel->notes)
    if (s.find(what) != std::string::npos) ++n;
  return n;
}

// The limits as shipped: Policy's, the 95 C junction with the full table's 87 C release, the gate 80 / 90, no boost.
static trips::Limits shipped()
{
  const PolicyConfig pc;
  trips::Limits in;
  in.warmDeci = pc.warmDeci;
  in.warmHystDeci = pc.warmHystDeci;
  in.criticalMarginDeci = 0;
  in.criticalHystDeci = pc.criticalHystDeci;
  in.junction = cpuJunctionTrips({}, 95, true, 870);
  in.gateOpenDeci = 800;
  in.gateEndDeci = 900;
  return in;
}

// One scene: the model, a Monitor and the machine, stepped like PianoThermal.cpp's passSweep.
struct Scene {
  Model model;
  Monitor m;
  Machine mc;
  Config cfg;
  trips::Table table;
  Scene()
  {
    gModel = &model;
    model.latchMode = gLatch;
    trips::build(table, shipped());
  }
  bool start()
  {
    mc.configure(cfg);
    m.poll(kIo);
    return mc.start(kEnv, m, table, model.nowMs);
  }
  void poll(uint64_t afterMs = 0)
  {
    if (afterMs) model.advance(afterMs);
    m.poll(kIo);
    mc.step(kEnv, m, table, model.nowMs);
  }
  void limits(const trips::Limits &in)
  {
    trips::build(table, in);
    mc.retrip(kEnv, m, table);
  }
  uint64_t handled() const
  {
    uint64_t n = 0;
    for (const Model::Ctl &k : model.ctl) n += k.handled;
    return n;
  }
  trips::Window armed(unsigned c, unsigned s) const
  {
    const Thresholds th = decodeThresholds(model.ctl[c].word[s], 0);
    return {th.lowerDeci, th.upperDeci};
  }
  // interrupts since `before` that were not a heartbeat's
  uint64_t since(uint64_t before, uint64_t beats) const { return handled() - before - (mc.beats() - beats); }
};
static bool is(trips::Window w, int32_t low, int32_t high) { return w.low == low && w.high == high; }
constexpr int32_t kNoLow = trips::kMinDeci, kNoHigh = trips::kMaxDeci;

// ------------------------------------------------------------------------------------------------------------- tests
[[gnu::noinline]] static void testEncoders()
{
  CHECK(thresholdWord(0xab000000u | 0x123456u, 700, 850) == (0xab000000u | (850u << 12) | 700u));
  const Thresholds wide = decodeThresholds(thresholdWord(0, -5000, 5000), 0);
  CHECK(wide.lowerDeci == -2040 && wide.upperDeci == 2040);   // Linux tsens-v2.c trip_min_temp / trip_max_temp
  CHECK(decodeThresholds(thresholdWord(0, -50, 1250), 0).upperDeci == 1250);   // the critical trip is not clamped away
  CHECK(decodeThresholds(thresholdWord(0, -50, 470), 0).lowerDeci == -50);
  CHECK(ourBits(15) == 0x7fff7fffu && ourBits(16) == 0xffffffffu && ourBits(7) == 0x007f007fu);
  CHECK(violatedBits(kStatusUpper | kStatusValid | 0x352, 3) == upperBit(3));
  CHECK(violatedBits(kStatusLower | kStatusMin, 2) == lowerBit(2));
  CHECK(violatedBits(kStatusCritical | kStatusMax | kStatusValid, 5) == 0);   // critical/max are not the up/low interrupt's
  CHECK(kSpiUplow[0] == 0x303 && kSpiUplow[3] == 0x306 && kSpiCritical[0] == 0x1e4 && kSpiCritical[3] == 0x1e7);
  // service(): an unmasked violated upper is masked and its clear pulsed; a masked one is left; a latched masked one is cleared
  auto modelStorage = std::make_unique<Model>();
  auto &model = *modelStorage;
  gModel = &model;
  Model::Ctl &k = model.ctl[0];
  k.word[4] = thresholdWord(0, 700, 850);
  k.temp[4] = 900;
  k.mask = ourBits(15) & ~upperBit(4);
  model.settle();
  Serviced sv = service(kRegs, 0, 15);
  CHECK(sv.bits == upperBit(4) && k.mask == ourBits(15) && k.clear == 0 && !(k.latch & upperBit(4)));
  sv = service(kRegs, 0, 15);
  CHECK(sv.bits == 0);                                          // masked now: a stray
  k.latch = lowerBit(2);                                        // a latched status of a masked interrupt
  sv = service(kRegs, 0, 15);
  CHECK(sv.bits == 0 && sv.cleared == lowerBit(2) && !k.latch);
  CHECK(!model.badWrite);
}

// The specification, written after Linux drivers/thermal/thermal_core.c (thermal_zone_handle_trips, handle_thermal_trip): every trip
// has a threshold; crossed on the way up at the threshold, which then falls by the hysteresis; crossed on the way down under it,
// which puts it back. The window: one unit under the highest crossed threshold, the lowest threshold not crossed.
struct LinuxZone {
  struct T { int32_t temperature, hysteresis, threshold; bool crossed; };
  std::vector<T> trips;
  int32_t low = -1000000, high = 1000000;
  void add(int32_t temperature, int32_t release) { trips.push_back({temperature, temperature - release, temperature, false}); }
  void update(int32_t temperature)
  {
    for (T &t : trips) {
      if (!t.crossed && temperature >= t.threshold) {
        t.crossed = true;
        t.threshold = t.temperature - t.hysteresis;
      } else if (t.crossed && temperature < t.threshold) {
        t.crossed = false;
        t.threshold = t.temperature;
      }
    }
    low = -1000000;
    high = 1000000;
    for (const T &t : trips) {
      if (t.crossed && t.threshold - 1 > low) low = t.threshold - 1;
      if (!t.crossed && t.threshold < high) high = t.threshold;
    }
    if (low < -2040) low = -2040;    // tsens_v2_feat, tsens_set_trips
    if (high > 2040) high = 2040;
  }
};

static std::unique_ptr<std::mt19937> gRng;   // 2.5 KB: not on a stack

[[gnu::noinline]] static void testSensorWindows(const trips::Limits &in, const trips::Table &table, unsigned c, unsigned s)
{
  const trips::List &l = table.list[c][s];
  const Sensor &sn = kMap[c].sensors[s];
  LinuxZone zone;
  unsigned roles = 0;
  for (unsigned i = 0; i < l.count; ++i) {
    CHECK(l.trip[i].release < l.trip[i].deci && !(roles & l.trip[i].bit()));
    roles |= l.trip[i].bit();
    zone.add(l.trip[i].deci, l.trip[i].release);
  }
  // the consumers' own numbers: nothing here is a new temperature
  const auto at = [&](trips::Role r) -> const trips::Trip * {
    for (unsigned i = 0; i < l.count; ++i)
      if (l.trip[i].role == r) return &l.trip[i];
    return nullptr;
  };
  CHECK(at(trips::Role::warm) && at(trips::Role::warm)->deci == 850 && at(trips::Role::warm)->release == 800);
  CHECK(at(trips::Role::critical) && at(trips::Role::critical)->deci == 1250 && at(trips::Role::critical)->release == 1200 &&
        at(trips::Role::critical)->polled);
  const trips::Trip *limit = at(trips::Role::limit);
  CHECK(limit && limit->polled);
  if (trips::isCpuZone(c, s)) {
    CHECK(limit->deci == sensorHot(sn, in.junction) && limit->release == sensorRelease(sn, in.junction));
    CHECK(at(trips::Role::cut) && at(trips::Role::cut)->deci == 1150 && at(trips::Role::cut)->polled);
    CHECK(at(trips::Role::gate) && at(trips::Role::gate)->deci == 900 && at(trips::Role::gate)->release == 800);
    CHECK(!at(trips::Role::boostStep) == !in.boostStepDeci && !at(trips::Role::second) == !in.proportional);
  } else if (trips::isGpuDie(c, s)) {
    CHECK(limit->deci == 950 && limit->release == 900 && at(trips::Role::second)->deci == 1050);
  } else {
    CHECK(limit->deci == (passiveOf(sn) < 1200 ? passiveOf(sn) : 1200));
  }
  int32_t d = 300;
  uint8_t reached = 0;
  bool same = true;
  for (unsigned step = 0; step < 4000; ++step) {
    const unsigned kind = (*gRng)() % 16;
    if (kind == 0) d = int32_t((*gRng)() % 1500) - 100;
    else d += int32_t((*gRng)() % 61) - 30;
    if (kind == 1 && l.count) d = l.trip[(*gRng)() % l.count].deci - int32_t((*gRng)() % 2);      // right at a trip
    if (kind == 2 && l.count) d = l.trip[(*gRng)() % l.count].release - int32_t((*gRng)() % 2);   // ... at a release
    zone.update(d);
    reached = trips::reach(l, reached, d);
    const trips::Window w = trips::window(l, reached);
    same = same && w.low == zone.low && w.high == zone.high && d > w.low && d < w.high;
    for (unsigned i = 0; i < l.count; ++i) same = same && zone.trips[i].crossed == bool(reached & l.trip[i].bit());
  }
  CHECK(same);
}

[[gnu::noinline]] static void testLimitsWindows(const trips::Limits &in)
{
  auto table = std::make_unique<trips::Table>();
  trips::build(*table, in);
  for (unsigned c = 0; c < kControllers; ++c)
    for (unsigned s = 0; s < kMap[c].count; ++s) testSensorWindows(in, *table, c, s);
}

[[gnu::noinline]] static void testWindows()
{
  gRng = std::make_unique<std::mt19937>(1223);
  const auto sets = std::make_unique<trips::Limits[]>(6);   // as shipped, 105 C, the boot boost, the junction loop, 85 C, no rung
  for (unsigned i = 0; i < 6; ++i) sets[i] = shipped();
  sets[1].junction = cpuJunctionTrips({}, 105, true, 0);
  sets[2].boostStepDeci = 880;
  sets[2].boostEndDeci = 900;
  sets[3].proportional = true;
  sets[4].junction = cpuJunctionTrips({}, 85, true, 870);
  sets[5].junction = {};
  for (unsigned i = 0; i < 6; ++i) testLimitsWindows(sets[i]);
  // the boot boost's trips go when it is over, and a limit that moves keeps what is reached under it
  auto t = std::make_unique<trips::Table>();
  trips::build(*t, sets[2]);
  const unsigned zone = kMap[0].cpuFirst;
  uint8_t r = trips::reach(t->list[0][zone], 0, 905);
  CHECK(is(trips::window(t->list[0][zone], r), 849, 950));   // boost end 90 / 85, junction 95 next
  trips::build(*t, shipped());
  r = trips::reach(t->list[0][zone], r, 905);
  CHECK(is(trips::window(t->list[0][zone], r), 799, 950));
  CHECK(shipped() == shipped() && !(shipped() == sets[1]) && !(shipped() == sets[2]) && !(shipped() == sets[3]));
}

[[gnu::noinline]] static void testStart()
{
  auto scStorage = std::make_unique<Scene>();
  auto &sc = *scStorage;
  sc.model.ctl[0].intEn = 0;                       // the boot stages left the enables off on tsens0
  sc.model.ctl[1].temp[2] = 910;                   // hot at the start: past warm and the gate
  sc.model.ctl[3].valid[5] = false;                // never VALID: not armed
  CHECK(sc.start());
  CHECK(sc.mc.live());
  CHECK(!sc.model.runaway && !sc.model.badWrite);
  for (unsigned c = 0; c < kControllers; ++c) {
    CHECK(sc.model.ctl[c].attached && !sc.model.ctl[c].gicOff);
    CHECK(sc.model.ctl[c].handled == 2);           // the proof: one upper, one lower interrupt
    CHECK(sc.model.ctl[c].intEn == 7);
    CHECK((sc.model.ctl[c].mask & ourBits(kMap[c].count)) == (c == 3 ? (upperBit(5) | lowerBit(5)) : 0u));   // both sides armed
  }
  CHECK(sc.model.ctl[0].word[1] == (0x5a000000u | encodeUpperLower(-2040, 850)));   // bits above the fields kept
  CHECK(sc.model.ctl[3].word[5] == (0x5a000000u | encodeUpperLower(kFoundLower, kFoundUpper)));  // not armed: as found
  CHECK(is(sc.armed(1, 2), 799, 950));
  CHECK(sc.mc.armed(3) == (0x1ff & ~(1u << 5)) && sc.mc.armed(0) == 0x7fff && sc.mc.armed(2) == 0xffff);
  CHECK(notesWith("proof on s") == 4 && notesWith("uplow: live: 46 sensors armed on 4 controllers") == 1);
  CHECK(notesWith("int-en set to 7") == 1);
  CHECK(!sc.mc.rest() && sc.mc.crossed() && !sc.mc.polled());
  CHECK(!sc.mc.trusted());                         // a sensor without an interrupt
  for (unsigned c = 0; c < kControllers; ++c) CHECK(!sc.model.asserted(c));
  // a second start is refused
  CHECK(!sc.mc.start(kEnv, sc.m, sc.table, sc.model.nowMs) && sc.mc.live());
  // the late sensor is armed by the first sweep that reads it
  sc.model.ctl[3].valid[5] = true;
  sc.model.set(3, 5, 870);
  sc.poll(100);
  CHECK(sc.mc.armed(3) == 0x1ff && is(sc.armed(3, 5), 799, 1050) && sc.mc.trusted());
}

[[gnu::noinline]] static void testCrossings()
{
  auto scStorage = std::make_unique<Scene>();
  auto &sc = *scStorage;
  CHECK(sc.start());
  sc.poll(1000);
  CHECK(sc.mc.rest() && sc.mc.trusted() && is(sc.armed(0, 7), kNoLow, 850));
  // up to 84.9 C: no interrupt
  uint64_t before = sc.handled(), beats = sc.mc.beats();
  sc.model.set(0, 7, 849);
  CHECK(sc.since(before, beats) == 0);
  // each trip on the way up: one interrupt, the next window
  struct Row { int32_t deci, low, high; bool polled; };
  for (const Row &r : {Row{850, 799, 900, false}, Row{905, 799, 950, false}, Row{950, 869, 1150, true}, Row{1150, 1099, 1250, true},
                       Row{1250, 1199, kNoHigh, true}}) {
    before = sc.handled();
    sc.model.set(0, 7, r.deci);
    CHECK(sc.handled() == before + 1);
    sc.poll(1);
    CHECK(is(sc.armed(0, 7), r.low, r.high) && sc.mc.polled() == r.polled && sc.mc.crossed() && !sc.mc.rest());
    sc.model.set(0, 7, r.deci + 5);          // inside the window: nothing
    sc.poll(1);
    CHECK(sc.handled() == before + 1);
  }
  // and down: at each release
  for (const Row &r : {Row{1199, 1099, 1250, true}, Row{1099, 869, 1150, true}, Row{869, 799, 950, false}, Row{799, kNoLow, 850, false}}) {
    before = sc.handled();
    sc.model.set(0, 7, r.deci + 1);          // still held
    CHECK(sc.handled() == before);
    sc.model.set(0, 7, r.deci);
    CHECK(sc.handled() == before + 1);
    sc.poll(1);
    CHECK(is(sc.armed(0, 7), r.low, r.high) && sc.mc.polled() == r.polled);
  }
  CHECK(sc.mc.rest() && sc.mc.upperEvents() == 5 && sc.mc.lowerEvents() == 4);
  CHECK(sc.mc.misses() == 0 && sc.mc.spurious() == 0);
  CHECK(notesWith("tsens0 s7 cpu-0-3-0 upper interrupt at 85.0 C (threshold 85.0 C, event 1): window 79.9..90.0 C") == 1);
  // a GPU die sensor and one with neither consumer
  sc.model.set(2, 3, 960);
  sc.model.set(3, 2, 1060);
  sc.poll(1);
  CHECK(is(sc.armed(2, 3), 899, 1050) && sc.mc.polled());
  CHECK(is(sc.armed(3, 2), 999, 1250));
  CHECK(!sc.model.runaway && !sc.model.badWrite);
}

// A reading that dithers by 0.1 C around a trip: an interrupt already counts as the crossing, so there is one and not one per
// conversion; and nothing is written while nothing changes.
[[gnu::noinline]] static void testDither()
{
  auto scStorage = std::make_unique<Scene>();
  auto &sc = *scStorage;
  CHECK(sc.start());
  sc.poll(1000);
  const uint64_t before = sc.handled(), writes = sc.mc.windowWrites();
  for (unsigned i = 0; i < 200; ++i) {
    sc.model.set(0, 7, 850);
    sc.model.set(0, 7, 849);                 // gone again before the thread reads it
    sc.poll(2);
  }
  CHECK(sc.handled() == before + 1 && sc.mc.live() && sc.mc.spurious() == 0 && is(sc.armed(0, 7), 799, 900));
  CHECK(sc.mc.windowWrites() == writes + 1);
  // the way down the same: at the release and back
  for (unsigned i = 0; i < 200; ++i) {
    sc.model.set(0, 7, 799);
    sc.model.set(0, 7, 800);
    sc.poll(2);
  }
  CHECK(sc.handled() == before + 2 && sc.mc.spurious() == 0 && is(sc.armed(0, 7), kNoLow, 850));
  CHECK(sc.mc.windowWrites() == writes + 2);
  // steady: no register write but the heartbeat's own two words and masks
  const unsigned all = sc.model.writes;
  for (unsigned i = 0; i < 10; ++i) sc.poll(100);
  CHECK(sc.model.writes == all);
}

// The limits move (the hot row, a skin rung): only the changed windows are written, and a sensor already past its new trip
// interrupts at the write.
[[gnu::noinline]] static void testRetrip()
{
  auto scStorage = std::make_unique<Scene>();
  auto &sc = *scStorage;
  CHECK(sc.start());
  sc.poll(1000);
  sc.model.set(0, 7, 860);
  sc.poll(1);
  CHECK(is(sc.armed(0, 7), 799, 900));
  uint64_t writes = sc.mc.windowWrites();
  sc.limits(shipped());                      // the same limits: nothing
  CHECK(sc.mc.windowWrites() == writes);
  trips::Limits in = shipped();
  in.junction = cpuJunctionTrips({}, 85, false, 0);   // the deepest skin rung: 85 / 77
  const uint64_t before = sc.handled();
  sc.limits(in);
  CHECK(sc.mc.polled() && is(sc.armed(0, 7), 799, 900));   // 86 C: warm and the junction are reached
  CHECK(sc.mc.windowWrites() == writes && sc.handled() == before);
  // the reading the lists were rebuilt from is old: the die has passed the new trip since
  sc.limits(shipped());
  writes = sc.mc.windowWrites();
  sc.model.ctl[1].temp[2] = 845;
  sc.model.settle();
  in.junction = cpuJunctionTrips({}, 84, false, 0);
  sc.limits(in);
  CHECK(sc.handled() == before + 1);         // at the write of the new word
  sc.poll(1);
  CHECK(sc.mc.polled() && is(sc.armed(1, 2), 759, 850) && sc.mc.misses() == 0 && sc.mc.spurious() == 0);
  CHECK(!sc.model.runaway && !sc.model.badWrite);
}

[[gnu::noinline]] static void testMisses()
{
  auto scStorage = std::make_unique<Scene>();
  auto &sc = *scStorage;
  sc.cfg.beatMs = 1000000;                  // readings only: the heartbeat has its own test
  CHECK(sc.start());
  sc.poll(1000);
  sc.model.ctl[2].deliver = false;          // the hypervisor stops delivering SPI 773
  sc.model.set(2, 3, 860);                  // past the window, no interrupt: read on at once, not yet a miss
  sc.poll(100);
  CHECK(sc.mc.unexplained() && !sc.mc.rest() && sc.mc.misses() == 0 && sc.mc.trusted());
  sc.poll(60);                              // 1 C past only: the interrupt may still be on its way
  CHECK(sc.mc.misses() == 0 && sc.mc.unexplained());
  sc.model.set(2, 3, 880);
  sc.poll(5);
  CHECK(sc.mc.misses() == 1 && !sc.mc.trusted() && sc.mc.distrusted() == 1u << 2 && !sc.mc.unexplained());
  CHECK(is(sc.armed(2, 3), 799, 950) && notesWith("uplow: MISSED: tsens2 s3 gpuss2 at 88.0 C >= 85.0 C") == 1);
  // the same, first seen well past: 50 ms
  sc.model.set(2, 4, 880);
  sc.poll(10);
  CHECK(sc.mc.misses() == 1 && sc.mc.unexplained());
  sc.poll(49);
  CHECK(sc.mc.misses() == 1);
  sc.poll(1);
  CHECK(sc.mc.misses() == 2);
  // an interrupt of another controller resets the run, but not this one's trust; one of its own does
  sc.model.set(0, 1, 870);
  sc.poll(1);
  CHECK(sc.mc.live() && sc.mc.distrusted() == 1u << 2);
  sc.model.ctl[2].deliver = true;
  sc.model.set(2, 5, 880);
  sc.poll(1);
  CHECK(sc.mc.trusted() && notesWith("tsens2 works again (an interrupt came)") == 1);
  sc.model.ctl[2].deliver = false;
  for (unsigned s : {6u, 7u, 8u}) {         // the third in a row: off
    CHECK(sc.mc.live());
    sc.model.set(2, s, 880);
    sc.poll(10);
    sc.poll(60);
  }
  CHECK(sc.mc.phase() == Phase::failed && sc.mc.misses() == 5);
  CHECK(notesWith("uplow: OFF (3 missed interrupts in a row)") == 1);
  for (unsigned c = 0; c < kControllers; ++c) {
    const Model::Ctl &k = sc.model.ctl[c];
    CHECK((k.mask & ourBits(kMap[c].count)) == ourBits(kMap[c].count) && k.gicOff);
    for (unsigned s = 0; s < kMap[c].count; ++s) CHECK(k.word[s] == (0x5a000000u | encodeUpperLower(kFoundLower, kFoundUpper)));
  }
  // never trusted again (the guard sweeps run), and nothing more is logged
  const size_t notes = sc.model.notes.size();
  sc.model.set(2, 8, 900);
  sc.poll(1000);
  sc.poll(1000);
  CHECK(sc.model.notes.size() == notes && !sc.mc.trusted() && !sc.mc.crossed() && !sc.mc.polled() && !sc.mc.unexplained());
  CHECK(sc.mc.suspendPrepare(kEnv) == -1 && !sc.mc.suspendFinish(kEnv));
  CHECK(!sc.model.runaway && !sc.model.badWrite);
}

// A record and wake-up lost between the handler and the thread: the bit is masked at the controller and nobody knows. The next
// sweep, whatever brought it, finds the mask different from what it wants and unmasks; the level interrupts again.
[[gnu::noinline]] static void testLostRecord()
{
  for (int32_t to : {851, 905}) {
    auto scStorage = std::make_unique<Scene>();
    auto &sc = *scStorage;
    CHECK(sc.start());
    sc.poll(1000);
    sc.model.ctl[0].dropRecords = 1;
    sc.model.set(0, 7, to);
    CHECK((sc.model.ctl[0].mask & upperBit(7)) && !sc.model.ctl[0].events);
    sc.poll(100);                            // a guard sweep
    CHECK(sc.mc.unexplained() && !(sc.model.ctl[0].mask & upperBit(7)) == false);   // the record of the second interrupt waits
    CHECK(sc.model.ctl[0].events == upperBit(7));
    sc.poll(1);
    CHECK(!sc.mc.unexplained() && sc.mc.misses() == 0 && sc.mc.trusted() && sc.mc.crossed());
    CHECK(is(sc.armed(0, 7), 799, to >= 900 ? 950 : 900));
  }
}

// Late and repeated: the sweep has moved the window before the interrupt's record is processed.
[[gnu::noinline]] static void testLateAndRepeated()
{
  auto scStorage = std::make_unique<Scene>();
  auto &sc = *scStorage;
  CHECK(sc.start());
  sc.poll(1000);
  sc.model.set(0, 7, 870);
  sc.poll(1);
  CHECK(is(sc.armed(0, 7), 799, 900));
  // the same crossing again, inside the hysteresis of the next trip (gate 90 / 80): taken for that trip's. It costs guard sweeps,
  // no trip is polled for it and the next one (the junction) interrupts.
  sc.model.ctl[0].events = upperBit(7);
  sc.poll(1);
  CHECK(sc.mc.spurious() == 0 && is(sc.armed(0, 7), 799, 950) && sc.mc.crossed() && !sc.mc.polled());
  // again at 86 C, under the junction's release (87 C): nobody's crossing
  sc.model.set(0, 7, 860);
  sc.model.ctl[0].events = upperBit(7);
  sc.poll(1);
  CHECK(sc.mc.spurious() == 1 && is(sc.armed(0, 7), 799, 950) && !(sc.model.ctl[0].mask & upperBit(7)));
  // a lower one that no reading explains, over both trips' threshold
  sc.model.set(0, 7, 905);
  sc.model.ctl[0].events = lowerBit(7);
  sc.poll(1);
  CHECK(sc.mc.spurious() == 2 && is(sc.armed(0, 7), 799, 950));
  sc.model.set(0, 7, 860);
  // more than 40 in 10 s end the path
  for (unsigned i = 0; i < 38; ++i) {
    sc.model.ctl[0].events = upperBit(7);
    sc.poll(100);
  }
  CHECK(sc.mc.live() && sc.mc.spurious() == 40 && sc.mc.trusted());
  sc.model.ctl[0].events = upperBit(7);
  sc.poll(100);
  CHECK(sc.mc.phase() == Phase::failed);
  CHECK(notesWith("uplow: OFF (stormy: more than 40 late or spurious threshold interrupts in 10 s)") == 1);
}

// A controller that lost its setup: found by the readback of the next sweep, set up again in the same step.
[[gnu::noinline]] static void testReset()
{
  auto scStorage = std::make_unique<Scene>();
  auto &sc = *scStorage;
  CHECK(sc.start());
  sc.poll(1000);
  sc.model.reset(1);
  sc.model.set(1, 2, 880);                   // and the die heats meanwhile: no interrupt
  CHECK(sc.model.ctl[1].events == 0);
  const uint64_t before = sc.handled();
  sc.poll(5000);
  CHECK(sc.mc.resets() == 1 && notesWith("tsens1 lost its setup (int-en 0, 7 thresholds changed)") == 1);
  CHECK(sc.model.ctl[1].intEn == 7 && is(sc.armed(1, 1), kNoLow, 850));
  CHECK(sc.mc.unexplained() && sc.handled() > before);   // the level raised the line once the word was back
  sc.poll(5);
  CHECK(is(sc.armed(1, 2), 799, 900) && sc.mc.misses() == 0 && sc.mc.trusted());
  // only the enables, only one word
  sc.model.ctl[2].intEn = 0;
  sc.poll(100);
  CHECK(sc.model.ctl[2].intEn == 7 && sc.mc.resets() == 2);
  sc.model.ctl[3].word[4] = 0x5a000000u | encodeUpperLower(kFoundLower, kFoundUpper);
  sc.poll(100);
  CHECK(is(sc.armed(3, 4), kNoLow, 850) && sc.mc.resets() == 3);
  // not twice within 50 ms: the readback costs 47 loads
  sc.model.ctl[3].word[4] = 0x5a000000u | encodeUpperLower(kFoundLower, kFoundUpper);
  sc.poll(5);
  CHECK(sc.mc.resets() == 3);
  sc.poll(50);
  CHECK(sc.mc.resets() == 4 && sc.mc.live());
  CHECK(!sc.model.runaway && !sc.model.badWrite);
}

// The heartbeat: round robin at rest; a dead line is found although nothing heats, and found working again.
[[gnu::noinline]] static void testHeartbeat()
{
  auto scStorage = std::make_unique<Scene>();
  auto &sc = *scStorage;
  CHECK(sc.start());
  uint64_t handled[kControllers];
  for (unsigned c = 0; c < kControllers; ++c) handled[c] = sc.model.ctl[c].handled;
  for (unsigned i = 0; i < 8; ++i) sc.poll(5000);
  CHECK(sc.mc.beats() == 8 && sc.mc.trusted() && sc.mc.events() == 0 && sc.mc.spurious() == 0);
  for (unsigned c = 0; c < kControllers; ++c) CHECK(sc.model.ctl[c].handled == handled[c] + 2);
  CHECK(is(sc.armed(0, 0), kNoLow, 850) && is(sc.armed(3, 0), kNoLow, 850));   // the window is back
  // one that dies: at most one round later
  sc.model.ctl[1].deliver = false;
  unsigned rounds = 0;
  while (sc.mc.trusted() && rounds < 10) {
    sc.poll(5000);
    ++rounds;
  }
  CHECK(rounds <= kControllers && sc.mc.distrusted() == 1u << 1 && sc.mc.misses() == 1);
  CHECK(notesWith("NO HEARTBEAT: tsens1") == 1);
  sc.model.ctl[1].deliver = true;            // asked again every time, and trusted once it answers
  sc.poll(5000);
  CHECK(sc.mc.trusted() && notesWith("tsens1 works again (it answered a heartbeat)") == 1);
  // a sensor that cools between the sweep and the heartbeat is asked again from where it is; a dead line is not excused by it
  for (const bool dead : {false, true}) {
    const uint64_t answered = sc.mc.beats();
    const uint32_t before = sc.mc.misses();
    sc.model.nowMs += 5000;
    sc.m.poll(kIo);
    sc.model.all(320);                       // 8 C down: under the threshold 5 C below the reading
    for (auto &k : sc.model.ctl) k.deliver = !dead;
    const uint64_t t = sc.model.nowMs;
    sc.mc.step(kEnv, sc.m, sc.table, t);
    CHECK(sc.mc.beats() == answered + !dead && sc.mc.misses() == before + dead && sc.mc.trusted() == !dead);
    CHECK(sc.model.nowMs - t <= 2 * (kBeatMs + 1));
    for (auto &k : sc.model.ctl) k.deliver = true;
    sc.model.all(400);
    sc.poll(5000);
    CHECK(sc.mc.trusted() && is(sc.armed(0, 0), kNoLow, 850));
  }
  // no heartbeat while a trip is reached: a line that does not answer must not hold up a polled consumer
  sc.model.set(0, 7, 960);
  sc.poll(1);
  const uint64_t beats = sc.mc.beats(), t0 = sc.model.nowMs;
  for (unsigned i = 0; i < 4000; ++i) sc.poll(5);
  CHECK(sc.mc.beats() == beats && sc.model.nowMs == t0 + 20000);
  // after a wake: every controller, in one step
  sc.model.set(0, 7, 400);
  sc.poll(1);
  const uint64_t cool = sc.mc.beats();
  sc.mc.woke();
  sc.poll(1);
  CHECK(sc.mc.beats() == cool + kControllers && notesWith("after the wake 4 of 4 controllers answered a heartbeat") == 1);
  // a line that stays dead ends the path: three without an answer in a row
  sc.model.ctl[3].deliver = false;
  for (unsigned i = 0; i < 40 && sc.mc.live(); ++i) {
    for (unsigned c = 0; c < 3; ++c) sc.model.ctl[c].deliver = false;
    sc.poll(5000);
  }
  CHECK(sc.mc.phase() == Phase::failed);
  CHECK(!sc.model.runaway && !sc.model.badWrite);
}

[[gnu::noinline]] static void testProofFails()
{
  auto scStorage = std::make_unique<Scene>();
  auto &sc = *scStorage;
  sc.model.ctl[0].intEn = 0;
  sc.model.ctl[1].deliver = false;          // tsens1's line never arrives
  CHECK(!sc.start());
  CHECK(sc.mc.phase() == Phase::failed && !sc.mc.trusted());
  CHECK(notesWith("uplow: OFF (proof: tsens1 s") == 1 && notesWith("at the start") == 1);
  CHECK(notesWith("no interrupt in 250 ms") == 1);
  // tsens0 was already armed: back as found, its line disabled; tsens2/3 were never touched
  CHECK(sc.model.ctl[0].intEn == 0 && sc.model.ctl[0].gicOff && sc.model.ctl[1].gicOff);
  CHECK(sc.model.ctl[0].word[3] == (0x5a000000u | encodeUpperLower(kFoundLower, kFoundUpper)));
  CHECK(!sc.model.ctl[2].attached && sc.model.ctl[2].mask == 0 && sc.model.ctl[3].mask == 0);
  // an attach refused (no ArmCpu slot)
  auto aStorage = std::make_unique<Scene>();
  auto &a = *aStorage;
  a.model.ctl[2].attachFails = true;
  CHECK(!a.start() && notesWith("tsens2: SPI 773 not attached") == 1);
  CHECK(a.model.ctl[0].gicOff && a.model.ctl[1].gicOff);   // attached before it: disabled again
  // nothing mapped
  auto nStorage = std::make_unique<Scene>();
  auto &n = *nStorage;
  for (Model::Ctl &k : n.model.ctl) k.mapped = false;
  CHECK(!n.start() && notesWith("no controller could be armed") == 1 && n.model.writes == 0);
}

// 22 zones up and down three times within 7.2 s (the daily tablet's light bursts): crossings, not a storm.
[[gnu::noinline]] static void testCrossingBurst()
{
  auto scStorage = std::make_unique<Scene>();
  auto &sc = *scStorage;
  CHECK(sc.start());
  const uint64_t start = sc.model.nowMs;
  const unsigned cycles = 3, zones = kMap[0].count + kMap[1].count;
  for (unsigned cycle = 0; cycle < cycles; ++cycle)
    for (int32_t deci : {860, 690}) {
      for (unsigned c = 0; c < 2; ++c)
        for (unsigned s = 0; s < kMap[c].count; ++s) sc.model.set(c, s, deci);
      sc.poll(1200);
    }
  CHECK(sc.mc.live() && sc.model.nowMs - start < sc.mc.config().stormWindowMs);
  CHECK(sc.mc.upperEvents() == cycles * zones && sc.mc.lowerEvents() == cycles * zones);
  CHECK(sc.mc.spurious() == 0 && sc.mc.misses() == 0);
  sc.poll(1000);
  CHECK(sc.mc.rest() && notesWith("uplow: OFF") == 0);
  CHECK(!sc.model.runaway && !sc.model.badWrite);
}

[[gnu::noinline]] static void testStorms()
{
  // a line that stays up whatever is masked: the handler's storm guard disables it, the path ends
  auto scStorage = std::make_unique<Scene>();
  auto &sc = *scStorage;
  CHECK(sc.start());
  sc.poll(1000);
  sc.model.ctl[3].maskIgnored = true;
  sc.model.settle();
  CHECK(!sc.model.runaway && sc.model.ctl[3].gicOff && sc.model.ctl[3].strays > 2000);
  sc.poll(10);
  CHECK(sc.mc.phase() == Phase::failed && notesWith("uplow: OFF (storm: SPI 774 stayed up with nothing to mask") == 1);
  // stuck up already during the proof
  auto pStorage = std::make_unique<Scene>();
  auto &p = *pStorage;
  p.model.ctl[1].maskIgnored = true;
  CHECK(!p.start() && notesWith("uplow: OFF (storm: SPI 772 stayed up at its attach") == 1 && !p.model.runaway);
  // a status stuck at "upper" on a cool sensor: spurious interrupts, re-armed each time, until the rate guard trips
  auto stStorage = std::make_unique<Scene>();
  auto &st = *stStorage;
  CHECK(st.start());
  st.poll(1000);
  st.model.ctl[0].stuckUpper[1] = true;
  st.model.settle();
  for (unsigned i = 0; i < 60 && st.mc.live(); ++i) st.poll(100);
  CHECK(st.mc.phase() == Phase::failed && st.mc.spurious() >= 40);
  CHECK(notesWith("uplow: OFF (stormy: more than 40 late or spurious threshold interrupts in 10 s)") == 1);
  CHECK(notesWith(": spurious: window") == st.mc.config().logEvents);   // logged one by one up to the limit
  CHECK(!st.model.runaway && !st.model.badWrite);
}

[[gnu::noinline]] static void testSuspend()
{
  auto scStorage = std::make_unique<Scene>();
  auto &sc = *scStorage;
  sc.model.ctl[1].temp[2] = 910;
  CHECK(sc.start());
  sc.poll(1000);
  CHECK(sc.mc.suspendPrepare(kEnv) == 4 && sc.mc.suspendPrepare(kEnv) == -1);
  for (unsigned c = 0; c < kControllers; ++c)
    CHECK((sc.model.ctl[c].mask & ourBits(kMap[c].count)) == lowerIntBits(kMap[c].count));   // upper kept armed on every sensor
  CHECK(notesWith("suspend prepare: lower threshold interrupts masked on 4 controllers, the upper ones kept armed") == 1);
  // cooling while suspended: no interrupt (masked), a sweep moves the window without a miss
  const uint64_t before = sc.handled();
  sc.model.set(1, 2, 600);
  CHECK(sc.handled() == before);
  sc.poll(100);
  CHECK(is(sc.armed(1, 2), kNoLow, 850) && sc.mc.misses() == 0);
  // overheating while suspended: the upper interrupt still comes; the lower one stays masked
  sc.model.set(0, 3, 910);
  CHECK(sc.handled() == before + 1);
  sc.poll(1);
  CHECK(is(sc.armed(0, 3), 799, 950) && (sc.model.ctl[0].mask & lowerBit(3)));
  // cooled again before the wake, and no sweep has seen it: the unmask raises the line
  sc.model.set(0, 3, 500);
  CHECK(sc.handled() == before + 1);
  CHECK(sc.mc.suspendFinish(kEnv) && !sc.mc.suspendFinish(kEnv));
  CHECK(sc.handled() == before + 2 && sc.model.ctl[0].events == lowerBit(3));
  CHECK(notesWith("suspend finish: the uplow interrupt masks are back (both sides of every window armed)") == 1);
  const uint64_t beats = sc.mc.beats();
  sc.poll(1);
  CHECK(is(sc.armed(0, 3), kNoLow, 850) && sc.mc.rest() && sc.mc.beats() == beats + kControllers);   // every controller answered
  for (unsigned c = 0; c < kControllers; ++c) CHECK((sc.model.ctl[c].mask & ourBits(kMap[c].count)) == 0);
  // a controller that lost its setup in the sleep, while the die heated: found by the first sweep
  CHECK(sc.mc.suspendPrepare(kEnv) == 4);
  sc.model.reset(2);
  sc.model.set(2, 4, 970);
  CHECK(sc.mc.suspendFinish(kEnv));
  sc.poll(1000);
  CHECK(sc.mc.resets() == 1);
  sc.poll(5);
  CHECK(is(sc.armed(2, 4), 899, 1050) && sc.mc.polled() && sc.mc.misses() == 0);
  // the path ends while suspended: everything stays masked, finish says so
  CHECK(sc.mc.suspendPrepare(kEnv) == 4);
  sc.model.ctl[2].maskIgnored = true;
  sc.model.settle();
  sc.poll(10);
  CHECK(sc.mc.phase() == Phase::failed && sc.mc.suspendFinish(kEnv));
  CHECK(notesWith("suspend finish: the uplow path fell back meanwhile") == 1);
  for (unsigned c = 0; c < kControllers; ++c) CHECK((sc.model.ctl[c].mask & ourBits(kMap[c].count)) == ourBits(kMap[c].count));
  // not live: the caller's own masking runs
  auto offStorage = std::make_unique<Scene>();
  auto &off = *offStorage;
  CHECK(off.mc.suspendPrepare(kEnv) == -1 && !off.mc.suspendFinish(kEnv));
  // a suspend that began while the path was still starting: the caller masks with its own path (PianoThermal.cpp's suspendMask,
  // upper too), the arming in between keeps every lower interrupt masked, and finish writes this path's masks and tells the caller
  // not to restore its (pre-arming) ones
  auto exStorage = std::make_unique<Scene>();
  auto &ex = *exStorage;
  ex.model.ctl[1].temp[2] = 910;
  ex.mc.configure(ex.cfg);
  CHECK(ex.mc.suspendPrepare(kEnv) == -1);
  for (unsigned c = 0; c < kControllers; ++c) {
    const SuspendMask sm = suspendMask(ex.model.ctl[c].mask, kMap[c].count, true);
    ex.model.write(c, kTmUpLowIntMask, sm.mask);
    ex.model.write(c, kTmUpLowIntClear, sm.clear);
    ex.model.write(c, kTmUpLowIntClear, 0);
  }
  ex.m.poll(kIo);
  CHECK(ex.mc.start(kEnv, ex.m, ex.table, ex.model.nowMs));
  CHECK(is(ex.armed(1, 2), 799, 950) && (ex.model.ctl[1].mask & lowerBit(2)));   // its lower kept masked across the suspend
  const uint64_t handledBefore = ex.handled();
  CHECK(ex.mc.suspendFinish(kEnv));                                            // so the caller skips its restore
  CHECK(!(ex.model.ctl[1].mask & lowerBit(2)) && ex.mc.live());
  ex.poll(1000);
  CHECK(ex.handled() == handledBefore && ex.mc.live() && ex.mc.events() == 0);   // no burst of lower interrupts
  CHECK(notesWith("went live during this suspend") == 1);
  // the same while the start fails: the caller restores its own
  auto exfStorage = std::make_unique<Scene>();
  auto &exf = *exfStorage;
  exf.model.ctl[0].deliver = false;
  exf.mc.configure(exf.cfg);
  CHECK(exf.mc.suspendPrepare(kEnv) == -1);
  exf.m.poll(kIo);
  CHECK(!exf.mc.start(kEnv, exf.m, exf.table, exf.model.nowMs) && !exf.mc.suspendFinish(kEnv));
  CHECK(!ex.model.runaway && !ex.model.badWrite && !exf.model.runaway && !exf.model.badWrite);
}

[[gnu::noinline]] static void testSyntheticTest()
{
  auto scStorage = std::make_unique<Scene>();
  auto &sc = *scStorage;
  sc.cfg.testDeci = 20;                     // 2.0 C above the reading
  sc.cfg.testMs = 120000;
  sc.model.ctl[0].temp[7] = 450;
  sc.model.ctl[1].temp[3] = 430;
  sc.model.ctl[2].temp[6] = 440;
  sc.model.ctl[3].temp[2] = 420;
  CHECK(sc.start());
  for (unsigned c = 0; c < kControllers; ++c) CHECK(sc.mc.testOn(c));
  CHECK(sc.mc.testSensor(0) == 7 && sc.mc.testThreshold(0) == 470 && sc.mc.testSensor(2) == 6);
  CHECK(is(sc.armed(0, 7), kNoLow, 470));
  CHECK(notesWith("uplow: test: tsens0 s7 cpu-0-3-0 at 45.0 C: upper threshold 47.0 C (piano-thermal-irq-test=20)") == 1);
  sc.poll(1000);
  // tsens0: a crossing, the interrupt: PASS, the window back, no trip reached
  sc.model.set(0, 7, 475);
  sc.poll(1);
  CHECK(!sc.mc.testOn(0) && !sc.mc.crossed() && sc.mc.spurious() == 0 && sc.mc.testsPassed() == 1);
  CHECK(is(sc.armed(0, 7), kNoLow, 850) && !(sc.model.ctl[0].mask & upperBit(7)));
  CHECK(notesWith("uplow: test: tsens0 s7 cpu-0-3-0: upper interrupt at 47.5 C after 1.0 s (threshold 47.0 C, from 45.0 C") == 1);
  // a change of the limits meanwhile keeps the other tests' thresholds
  trips::Limits in = shipped();
  in.junction = cpuJunctionTrips({}, 105, true, 0);
  sc.limits(in);
  CHECK(sc.mc.testOn(1) && is(sc.armed(1, 3), kNoLow, 450));
  // tsens1: crossing but its line is not delivered: a miss
  sc.model.ctl[1].deliver = false;
  sc.model.set(1, 3, 480);
  sc.poll(100);
  sc.poll(60);
  CHECK(!sc.mc.testOn(1) && sc.mc.testsMissed() == 1 && sc.mc.misses() == 1 && is(sc.armed(1, 3), kNoLow, 850));
  CHECK(notesWith("uplow: test: MISSED: tsens1 s3") == 1 && notesWith("tsens1 s3 cpu-1-1-0: FAILED") == 1);
  sc.model.ctl[1].deliver = true;
  // tsens3: a crossing
  sc.model.set(3, 2, 445);
  sc.poll(1);
  CHECK(sc.mc.testsPassed() == 2);
  // tsens2: never warms: no crossing after the test's time
  sc.poll(60000);
  sc.poll(60000);
  CHECK(!sc.mc.testRunning() && sc.mc.testsQuiet() == 1);
  CHECK(notesWith("uplow: test: tsens2 s6 gpuss5: no crossing in 120 s (highest 44.0 C, threshold 46.0 C)") == 1);
  CHECK(notesWith("uplow: test: done: 2 passed, 1 missed, 1 without a crossing") == 1);
  CHECK(is(sc.armed(2, 6), kNoLow, 850));
  sc.poll(5000);
  CHECK(sc.mc.live() && sc.mc.rest());
  CHECK(!sc.model.runaway && !sc.model.badWrite);
}

[[gnu::noinline]] static void testInbox()
{
  // An interrupt that lands after the step took the records but before it writes the masks stays masked (no second interrupt),
  // and is processed by the next step.
  auto scStorage = std::make_unique<Scene>();
  auto &sc = *scStorage;
  CHECK(sc.start());
  sc.poll(1000);
  sc.model.locked = true;                    // the temperature changes while the "thread" holds the lock: the line waits
  sc.model.ctl[0].temp[5] = 880;
  sc.model.settle();
  const uint64_t before = sc.handled();
  sc.model.locked = false;
  // step(): its first unlock lets the handler run (after the take), so the record is new to apply()
  sc.m.poll(kIo);
  sc.mc.step(kEnv, sc.m, sc.table, sc.model.nowMs);
  CHECK(sc.handled() == before + 1);
  CHECK(is(sc.armed(0, 5), kNoLow, 850) && (sc.model.ctl[0].mask & upperBit(5)));   // kept masked, not yet processed
  CHECK(sc.mc.pending(kEnv) && !sc.model.ctl[0].events);   // in the inbox: the caller's next pass must sweep at once all the same
  sc.poll(1);
  CHECK(is(sc.armed(0, 5), 799, 900) && sc.handled() == before + 1 && !sc.mc.pending(kEnv));
  CHECK(!sc.model.runaway && !sc.model.badWrite);

  // A record that a heartbeat's wait finds beside its own bit stays for the step: one interrupt for the crossing, not a second one.
  auto s2Storage = std::make_unique<Scene>();
  auto &s2 = *s2Storage;
  CHECK(s2.start());
  s2.poll(5000);
  s2.mc.woke();                              // every controller answers a heartbeat in the next step
  s2.model.advance(1);
  s2.m.poll(kIo);                            // the sweep's readings, before the crossing
  s2.model.locked = true;
  s2.model.ctl[0].temp[5] = 880;
  s2.model.settle();
  const uint64_t before2 = s2.handled(), beats2 = s2.mc.beats();
  s2.mc.step(kEnv, s2.m, s2.table, s2.model.nowMs);
  CHECK(s2.mc.beats() == beats2 + kControllers && s2.mc.pending(kEnv));
  s2.poll(1);
  CHECK(is(s2.armed(0, 5), 799, 900) && s2.since(before2, beats2) == 1 && !s2.mc.pending(kEnv));
  CHECK(!s2.model.runaway && !s2.model.badWrite);
}

// Random temperatures and faults. What must hold after every step while the path is live: a reading past its window is either
// known (a record waits, or it is under suspicion) or its line is dead and the controller loses its trust within the grace; the
// windows are the reached trips' own; nothing outside the allowlist is written; the path never ends without a dead line or storm.
[[gnu::noinline]] static void testRandomFaults()
{
  for (unsigned seed = 1; seed <= 40; ++seed) {
    auto rngStorage = std::make_unique<std::mt19937>(seed * 7919);
    auto &rng = *rngStorage;
    auto scStorage = std::make_unique<Scene>();
    auto &sc = *scStorage;
    CHECK(sc.start());
    bool windowsOk = true, seen = true, suspended = false;
    const auto pastSince = std::make_unique<uint64_t[][kMaxSensors]>(kControllers);
    for (unsigned i = 0; i < 3000 && sc.mc.live(); ++i) {
      const unsigned c = rng() % kControllers, s = rng() % kMap[c].count;
      switch (rng() % 40) {
        case 0: sc.model.reset(c); break;
        case 1: sc.model.ctl[c].dropRecords = 1 + rng() % 2; break;
        case 2: sc.model.ctl[c].valid[s] = false; break;
        case 3: suspended ? (void)sc.mc.suspendFinish(kEnv) : (void)sc.mc.suspendPrepare(kEnv); suspended = !suspended; break;
        case 4: {
          trips::Limits in = shipped();
          in.junction = cpuJunctionTrips({}, 85 + rng() % 21, rng() % 2, 870);
          sc.limits(in);
          break;
        }
        case 5: sc.mc.woke(); break;
        default: sc.model.ctl[c].valid[s] = true; sc.model.set(c, s, int32_t(300 + rng() % 1000)); break;
      }
      // the thread's own cadence: at once after an interrupt, 5 ms while something is unexplained or polled, else a guard period
      const bool irq = sc.model.ctl[0].events | sc.model.ctl[1].events | sc.model.ctl[2].events | sc.model.ctl[3].events;
      sc.poll(irq ? 1 : sc.mc.unexplained() || sc.mc.polled() ? 5 : 100);
      for (unsigned k = 0; k < kControllers && sc.mc.live(); ++k)
        for (unsigned z = 0; z < kMap[k].count; ++z) {
          if (!(sc.mc.armed(k) & (1u << z)) || !sc.m.usable(k, z) || !sc.model.ctl[k].valid[z]) {
            pastSince[k][z] = 0;
            continue;
          }
          const trips::Window w = sc.mc.armedWindow(k, z);
          windowsOk = windowsOk && w == trips::window(sc.table.list[k][z], sc.mc.reached(k, z));
          const int32_t d = sc.model.ctl[k].temp[z];
          const bool past = d >= w.high || (d <= w.low && !suspended), waiting = sc.model.ctl[k].events & (upperBit(z) | lowerBit(z));
          if (!past || waiting) pastSince[k][z] = 0;
          else if (!pastSince[k][z]) pastSince[k][z] = sc.model.nowMs;
          else if (sc.model.nowMs - pastSince[k][z] > 300) seen = false;
        }
    }
    CHECK(windowsOk && seen);
    CHECK(sc.mc.live() || notesWith("stormy") == 1 || notesWith("missed interrupts in a row") == 1);
    CHECK(!sc.model.runaway && !sc.model.badWrite);
  }
}

// ------------------------------------------------------------------------------------------------------------- real threads
// uplow_host --threads (ThreadSanitizer): the handler on a thread of its own (the GIC), temperatures that change on another, the
// machine on a third, which sleeps until the handler wakes it. Every register access is atomic on the bus, the mask lock is a real one.
// No crossing may be lost, whatever the interleaving with the arming, a change of the limits, a heartbeat or a suspend.
namespace threads {
using Clock = std::chrono::steady_clock;
std::mutex bus, maskLock, waitLock;
std::condition_variable woken;
uint64_t epoch;                                            // waitLock
std::atomic<uint32_t> events[kControllers], handled[kControllers];
std::atomic<bool> attached[kControllers], stop, lineStop;
std::atomic<uint64_t> lineUs;                              // the machine's clock, see gic()
std::atomic<int> started;                                  // the thread's start: 0 not over, 1 live, -1 failed
std::atomic<int32_t> low[kControllers][kMaxSensors], high[kControllers][kMaxSensors];   // the windows after the last step

uint32_t read(void *, unsigned c, uint32_t off)
{
  std::lock_guard<std::mutex> l(bus);
  return gModel->read(c, off);
}
void write(void *, unsigned c, uint32_t off, uint32_t v)
{
  std::lock_guard<std::mutex> l(bus);
  gModel->write(c, off, v);
}
const Regs regs = {nullptr, read, write};
void kick()
{
  { std::lock_guard<std::mutex> l(waitLock); ++epoch; }
  woken.notify_all();
}
uint64_t now() { std::lock_guard<std::mutex> l(waitLock); return epoch; }
void sleep(uint64_t seen, uint32_t ms)
{
  std::unique_lock<std::mutex> l(waitLock);
  woken.wait_for(l, std::chrono::milliseconds(ms), [&] { return epoch != seen; });
}
uint64_t ms(void *) { return 1 + lineUs / 1000; }
uint32_t take(void *, unsigned c) { return events[c].exchange(0); }
bool wait(void *, unsigned c, uint32_t bits, uint32_t most)
{
  const uint64_t deadline = ms(nullptr) + most;
  for (;;) {
    const uint64_t seen = now(), at = ms(nullptr);         // before the take: what the line's thread found by then is in it
    if (events[c].fetch_and(~bits) & bits) return true;    // the other bits stay for the step
    if (at >= deadline) return false;
    sleep(seen, uint32_t(deadline - at));
  }
}
void quiet(void *, const char *fmt, ...)                    // only what must not happen
{
  if (!strstr(fmt, "MISSED") && !strstr(fmt, "NO HEART")) return;
  va_list ap;
  va_start(ap, fmt);
  std::vprintf(fmt, ap);
  va_end(ap);
  std::printf("\n");
}
const Env env = {nullptr, regs, [](void *, unsigned) { return true; },
                 [](void *) { maskLock.lock(); return uintptr_t(0); }, [](void *, uintptr_t) { maskLock.unlock(); }, take,
                 [](void *, unsigned c) { return events[c].load(); }, wait,
                 [](void *, unsigned c) { attached[c] = true; return true; }, [](void *, unsigned) { return true; }, [](void *, unsigned) {},
                 [](void *, unsigned c) { return uint64_t(handled[c]); }, ms, quiet};
const TsensIo io = {nullptr, read, [](void *, unsigned) { return true; }};

// The lines. An interrupt preempts the thread; a host thread may get no CPU for longer than any limit. So the machine's clock is
// this thread's: a look at every line adds the time since the one before, 1 ms at most. A limit of 50 ms is then 50 looks or more.
void gic()
{
  auto last = Clock::now();
  while (!lineStop) {
    bool ran = false;
    for (unsigned c = 0; c < kControllers; ++c) {
      if (!attached[c]) continue;
      { std::lock_guard<std::mutex> l(bus); if (!gModel->asserted(c)) continue; }
      Serviced sv;
      { std::lock_guard<std::mutex> l(maskLock); sv = service(regs, c, kMap[c].count); }
      if (!sv.bits) continue;                              // the thread was first
      events[c] |= sv.bits;
      ++handled[c];
      kick();
      ran = true;
    }
    const auto at = Clock::now();
    lineUs += std::min<uint64_t>(1000, uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(at - last).count()));
    last = at;
    if (!ran) std::this_thread::sleep_for(std::chrono::microseconds(20));
  }
}

void show(const Machine &mc)
{
  for (unsigned c = 0; c < kControllers; ++c)
    for (unsigned s = 0; s < kMap[c].count; ++s) low[c][s] = mc.armedWindow(c, s).low, high[c][s] = mc.armedWindow(c, s).high;
}

// The thread: a pass per wake-up; without one it would sleep for a minute (at rest until the next heartbeat: a crossing found then is
// a miss).
void thread(Machine &mc, unsigned seed)
{
  auto rng = std::make_unique<std::mt19937>(seed);
  auto m = std::make_unique<Monitor>();
  auto table = std::make_unique<trips::Table>();
  trips::build(*table, shipped());
  Config cfg;
  cfg.stormLimit = cfg.missLimit = 1000000;                // a host thread may be late
  cfg.beatMs = 30;
  mc.configure(cfg);
  m->poll(io);
  const bool live = mc.start(env, *m, *table, ms(nullptr));
  show(mc);
  started = live ? 1 : -1;
  if (!live) return;
  for (;;) {
    const uint64_t seen = now();                           // before the look at stop: its kick then ends the sleep below
    if (stop) return;
    m->poll(io);
    mc.step(env, *m, *table, ms(nullptr));
    if ((*rng)() % 8 == 0) {
      trips::Limits in = shipped();
      in.junction = cpuJunctionTrips({}, 85 + (*rng)() % 21, (*rng)() % 2, 870);
      trips::build(*table, in);
      mc.retrip(env, *m, *table);
    }
    if ((*rng)() % 32 == 0) {
      mc.suspendPrepare(env);
      std::this_thread::sleep_for(std::chrono::microseconds((*rng)() % 300));
      mc.suspendFinish(env);
      mc.woke();
    }
    show(mc);
    bool waiting = false;
    for (auto &e : events) waiting |= e != 0;
    if (!waiting) sleep(seen, mc.unexplained() ? 5 : mc.rest() ? 35 : 60000);
  }
}

[[gnu::noinline]] void run(Model::Latch latch, unsigned seed)
{
  auto model = std::make_unique<Model>();
  auto machine = std::make_unique<Machine>();
  auto rng = std::make_unique<std::mt19937>(seed + 77);
  gModel = model.get();
  model->latchMode = latch;
  model->locked = true;                                    // the line is the GIC thread's
  stop = lineStop = false;
  started = 0;
  for (unsigned c = 0; c < kControllers; ++c) {
    events[c] = handled[c] = 0;
    attached[c] = false;
    for (auto &h : high[c]) h = 0;
  }
  std::thread worker(thread, std::ref(*machine), seed), line(gic);
  const auto from = Clock::now();
  while (!started) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if (Clock::now() - from < std::chrono::seconds(60)) continue;
    std::printf("FAIL latch %u: the start is not over after 60 s\n", unsigned(latch));
    std::fflush(stdout);
    std::_Exit(1);                                         // its threads cannot be joined
  }
  if (started < 0) std::printf("  latch %u: the start failed: %s\n", unsigned(latch), machine->why());
  // 1.5 s, and on a slow host for as long as 200 rounds take; a rest at least every 400 ms
  const auto begun = Clock::now();
  auto rested = begun;
  unsigned changes = 0, lost = 0;
  const auto going = [&] {
    const auto ran = Clock::now() - begun;
    return started > 0 && !lost && (ran < std::chrono::milliseconds(1500) || (changes < 200 && ran < std::chrono::seconds(30)));
  };
  while (going()) {
    unsigned c[3], s[3];
    int32_t t[3];
    for (unsigned i = 0; i < 3; ++i) {
      c[i] = (*rng)() % kControllers, s[i] = (*rng)() % kMap[c[i]].count, t[i] = 300 + int32_t((*rng)() % 900);
      std::lock_guard<std::mutex> l(bus);
      model->ctl[c[i]].temp[s[i]] = t[i];
      model->settle();
    }
    if (++changes % 256 == 0 || Clock::now() - rested > std::chrono::milliseconds(400)) {   // a rest: heartbeats
      { std::lock_guard<std::mutex> l(bus); model->all(400 + int32_t((*rng)() % 300)); }
      std::this_thread::sleep_for(std::chrono::milliseconds(120));
      rested = Clock::now();
      continue;
    }
    if ((*rng)() % 2) std::this_thread::sleep_for(std::chrono::microseconds((*rng)() % 400));
    else {
      const auto from = Clock::now();
      for (unsigned i = 0; i < 3; ++i) {
        bool again = false;
        for (unsigned k = i + 1; k < 3; ++k) again |= c[k] == c[i] && s[k] == s[i];
        if (again) continue;
        while (t[i] <= low[c[i]][s[i]] || t[i] >= high[c[i]][s[i]]) {
          if (Clock::now() - from > std::chrono::seconds(5)) { ++lost; break; }
          std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
      }
    }
  }
  stop = true;
  kick();
  worker.join();                                           // before the line stops: it may be waiting for an answer
  lineStop = true;
  line.join();
  uint32_t n = 0;
  for (auto &h : handled) n += h;
  std::printf("  latch %u: %u rounds of temperatures, %u interrupts, %llu heartbeats, %u misses, %u lost\n", unsigned(latch), changes, n,
              (unsigned long long)machine->beats(), machine->misses(), lost);
  CHECK(!lost && changes > 100 && n > 100 && machine->beats() && !machine->misses() && machine->live() && !model->badWrite);
}
}  // namespace threads

static void printMap()
{
  for (unsigned c = 0; c < kControllers; ++c)
    std::printf("%llx %u %u\n", (unsigned long long)kMap[c].tm, kSpiUplow[c], kSpiCritical[c]);
}

int main(int argc, char **argv)
{
  if (argc > 1 && !strcmp(argv[1], "--map")) {
    printMap();
    return 0;
  }
  if (argc > 1 && !strcmp(argv[1], "--threads")) {
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    unsigned seed = 1;
    for (Model::Latch latch : {Model::Latch::interrupt, Model::Latch::raw, Model::Latch::none}) threads::run(latch, seed++);
    std::printf(failures ? "uplow_host: threads: %d FAILED\n" : "uplow_host: threads: passed\n", failures);
    return failures ? 1 : 0;
  }
  testEncoders();
  testWindows();
  // every scene under each of the three latch behaviours the hardware may have
  for (Model::Latch latch : {Model::Latch::interrupt, Model::Latch::raw, Model::Latch::none}) {
    gLatch = latch;
    const int before = failures;
    testStart();
    testCrossings();
    testDither();
    testRetrip();
    testMisses();
    testLostRecord();
    testLateAndRepeated();
    testReset();
    testHeartbeat();
    testProofFails();
    testCrossingBurst();
    testStorms();
    testSuspend();
    testSyntheticTest();
    testInbox();
    testRandomFaults();
    if (failures != before) std::printf("  (with the latch model %d)\n", int(latch));
  }
  if (failures) {
    std::printf("uplow_host: %d FAILED\n", failures);
    return 1;
  }
  std::printf("uplow_host: all passed\n");
  return 0;
}
