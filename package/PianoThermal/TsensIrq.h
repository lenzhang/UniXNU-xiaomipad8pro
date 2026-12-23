// SPDX-License-Identifier: GPL-2.0-or-later
// PianoThermal: the TSENS upper/lower threshold ("uplow") interrupts behind piano-thermal-irq=1. Portable (no IOKit): the kernel side
// (PianoThermalIrq.cpp) and tests/uplow_host.cpp (against a model of the controller and a level-triggered line) include it.
// docs/drivers/thermal.md section 13.
//
// Sources: the piano boot DT (out/inputs/piano-boot.dtb): every thermal-sensor@c22x000 has interrupts = <0 0x303..0x306 4> "uplow"
// and <0 0x1e4..0x1e7 4> "critical", inheriting the root's interrupt-parent, the GICv3 (tooling/k27/check-tsens-irq.py checks the
// table below at every build). Linux drivers/thermal/qcom/tsens.c and tsens-v2.c read as the specification only (GPL: no code taken):
// on v2 an interrupt is enabled by clearing its mask bit and disabled by setting it, then writing its clear bit 1 and then 0
// (tsens_set_interrupt_v2); a threshold is violated while TM_Sn_STATUS's UPPER_STATUS (bit 18) / LOWER_STATUS (bit 17) is set
// (tsens_threshold_violated: the status word, not TM_UPPER_LOWER_INT_STATUS); thresholds are clamped to -204..204 C (tsens_v2_feat
// trip_min_temp / trip_max_temp) and written in deci-degrees; TM_INT_EN [2:0] holds v2's separate critical, upper and lower enables
// (which bit is which is not stated: Linux writes 7); set_trips writes the window's thresholds before it unmasks; Linux's piano
// kernel (08e750858038) masks every lower interrupt before system suspend and keeps the upper ones armed.
//
// Design:
//   - every sensor has the window of its own trips (Trips.h: Linux's set_trips), both interrupts armed. A crossing masks its bit in
//     the handler and wakes the thread; the thread reads the sensors, moves the reached trips and the window, and unmasks. The
//     comparison is live and the line is a level, so a crossing that happened while masked interrupts at the unmask.
//   - an interrupt whose reading has already fallen back inside the trip's hysteresis still counts as the crossing. Linux arms the
//     same window again there; a reading that dithers by 0.1 C at the edge would then interrupt at every conversion.
//   - before it relies on a line, the start proves it: one sensor's upper threshold 5 C under its reading, then its lower one 5 C
//     above, each must interrupt within 250 ms. Any failure: the path is off for the boot.
//   - the stall detector. A reading past the window with no interrupt is acted on at once by the consumers (they work from the
//     readings); the window waits 50 ms for the interrupt, then, 2 C past, it is a miss and the controller is not trusted. The
//     registers are compared with what was written (a controller that lost its setup is set up again in the same pass). Every 5 s
//     one controller, and every one not trusted, must answer a heartbeat: a cool sensor's upper threshold 5 C under its reading.
//     A sensor that cools below that meanwhile is asked again from where it is.
//     An answer restores the trust; while any is missing trusted() is false and the caller sweeps on its guard timer (Cadence.h).
//   - three misses in a row, more than 40 late or spurious interrupts in 10 s, or the line's storm guard turn the path off for the
//     boot: logged once, every uplow interrupt masked, thresholds and TM_INT_EN as found, the lines disabled at the GIC.
//   - the critical thresholds, the critical interrupts (0x14/0x18/0x1c) and SROT are never written (nor does Linux: the thresholds
//     stay at the reset value, 204.7 C on this SoC, so that line protects nothing).
#ifndef PIANO_THERMAL_TSENS_IRQ_H
#define PIANO_THERMAL_TSENS_IRQ_H
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif
#include "../common/PianoIrq.h"
#include "Cluster.h"
#include "Trips.h"
#include "Tsens.h"

namespace pianothermal::uplow {

// ------------------------------------------------------------------------------------------------------------- facts
constexpr uint32_t kSpiUplow[kControllers] = {771, 772, 773, 774};      // DT "uplow" <0 0x303..0x306 4>: level high, GIC
constexpr uint32_t kSpiCritical[kControllers] = {484, 485, 486, 487};   // DT "critical" <0 0x1e4..0x1e7 4>: not used
constexpr uint32_t kThresholdField = 0xffffffu;                       // lower [11:0], upper [23:12]; [31:24] kept as found
constexpr uint32_t kIntEnEnables = kTmIntEnAll;                       // TM_INT_EN [2:0]: v2's three enables (Linux: 7)
constexpr uint32_t kCheckMs = 250;                                    // the start's proof: an interrupt within this
constexpr int32_t kCheckOffsetDeci = 50;                              // the proof's threshold: 5 C past the reading
constexpr uint32_t kBeatMs = 10;                                      // a heartbeat's limit (the proof: 0-1 ms on the tablets)

inline int32_t clampTrip(int32_t d) { return d < trips::kMinDeci ? trips::kMinDeci : d > trips::kMaxDeci ? trips::kMaxDeci : d; }
// TM_Sn_UPPER_LOWER_THRESHOLD with the window [lower, upper] (clamped), the bits above the two fields as found.
inline uint32_t thresholdWord(uint32_t found, int32_t lowerDeci, int32_t upperDeci)
{
  return (found & ~kThresholdField) | encodeUpperLower(clampTrip(lowerDeci), clampTrip(upperDeci));
}
inline uint32_t lowerBit(unsigned s) { return 1u << s; }
inline uint32_t upperBit(unsigned s) { return 1u << (16 + s); }
inline uint32_t ourBits(unsigned sensors) { return lowerIntBits(sensors) | upperIntBits(sensors); }
// Sensor s's violated thresholds from its TM_Sn_STATUS word, as bits of the up/low mask's layout.
inline uint32_t violatedBits(uint32_t status, unsigned s)
{
  return ((status & kStatusLower) ? lowerBit(s) : 0u) | ((status & kStatusUpper) ? upperBit(s) : 0u);
}
inline uint16_t sensorMask(unsigned sensors) { return uint16_t(lowerIntBits(sensors)); }

// The TM ranges of the four controllers (byte offsets, 32-bit).
struct Regs {
  void *context;
  uint32_t (*read)(void *context, unsigned controller, uint32_t offset);
  void (*write)(void *context, unsigned controller, uint32_t offset, uint32_t value);
};

// ------------------------------------------------------------------------------------------------------------- the handler
// The uplow line's handler for controller c (primary interrupt context; the kernel holds the mask lock around it): every interrupt
// that is up and unmasked (its threshold violated in TM_Sn_STATUS, or latched in TM_UPPER_LOWER_INT_STATUS) is masked and its clear
// pulsed 1 then 0, which drops the level line; a latched status of an interrupt already masked is cleared too. bits = what was
// masked (0: nothing of ours was up: a stray for the storm guard).
struct Serviced {
  uint32_t bits, cleared, latched;
};
inline Serviced service(const Regs &r, unsigned c, unsigned sensors)
{
  const uint32_t ours = ourBits(sensors);
  const uint32_t mask = r.read(r.context, c, kTmUpLowIntMask);
  const uint32_t latched = r.read(r.context, c, kTmUpLowIntStatus) & ours;
  uint32_t violated = latched;
  for (unsigned s = 0; s < sensors; ++s) violated |= violatedBits(r.read(r.context, c, kTmStatus + 4 * s), s);
  const uint32_t pending = violated & ~mask & ours;
  const uint32_t clear = pending | (latched & mask);
  if (pending) r.write(r.context, c, kTmUpLowIntMask, mask | pending);
  if (clear) {
    r.write(r.context, c, kTmUpLowIntClear, clear);
    r.write(r.context, c, kTmUpLowIntClear, 0);
  }
  return {pending, clear, latched};
}

// ------------------------------------------------------------------------------------------------------------- the machine
enum class Phase : uint8_t { off, starting, live, failed };
inline const char *phaseName(Phase p)
{
  return p == Phase::live ? "live" : p == Phase::starting ? "starting" : p == Phase::failed ? "off (fell back to polling)" : "off";
}

struct Config {
  uint32_t graceMs = 50;          // a reading past the window becomes a miss after this without its interrupt
  int32_t missMarginDeci = 20;    // ... and this far past it
  uint32_t missLimit = 3;         // misses in a row: off
  uint32_t stormWindowMs = 10000, stormLimit = 40;   // late or spurious interrupts per window
  uint32_t beatMs = 5000;         // between heartbeats
  uint32_t testDeci = 0;          // piano-thermal-irq-test: one sensor per controller, its upper threshold this far above its reading
  uint32_t testMs = 120000;
  uint32_t logEvents = 16;        // events logged one by one, then every 100th
};

// What the machine needs from the kernel (or the host model).
struct Env {
  void *context;
  Regs regs;
  bool (*mapped)(void *context, unsigned controller);
  uintptr_t (*lock)(void *context);                   // the mask lock (the handler takes it too), interrupts off
  void (*unlock)(void *context, uintptr_t token);
  uint32_t (*take)(void *context, unsigned controller);   // the handler's record of masked bits, exchanged for 0
  uint32_t (*peek)(void *context, unsigned controller);   // ... read, and left where it is
  // Waits up to ms for any of `bits` in the controller's record (the proof, a heartbeat) and takes those; the record's other bits stay
  // in it for the step. True: they came.
  bool (*wait)(void *context, unsigned controller, uint32_t bits, uint32_t ms);
  bool (*attach)(void *context, unsigned controller);    // the controller's SPI (logs its own line)
  bool (*lineLive)(void *context, unsigned controller);  // false once its storm guard disabled it
  void (*disable)(void *context, unsigned controller);   // at the GIC, for good
  uint64_t (*count)(void *context, unsigned controller); // the line's handled interrupts
  uint64_t (*nowMs)(void *context);
  void (*note)(void *context, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
};

struct Deci1 {
  char s[16];
  explicit Deci1(int32_t d) { deciText(d, s, sizeof s); }
};

class Machine {
 public:
  void configure(const Config &config)
  {
    cfg_ = config;
    phase_ = Phase::starting;
    miss_ = pianoirq::missGuard(cfg_.missLimit);
    storm_ = pianoirq::stormGuard(cfg_.stormWindowMs, cfg_.stormLimit);
  }
  Phase phase() const { return phase_; }
  bool live() const { return phase_ == Phase::live; }
  // Every sensor is armed and nothing says that an interrupt of one of them could fail to come.
  bool trusted() const
  {
    if (phase_ != Phase::live || distrusted_) return false;
    for (unsigned c = 0; c < kControllers; ++c)
      if (!ctl_[c].attached || ctl_[c].armed != sensorMask(kMap[c].count)) return false;
    return true;
  }
  // A sensor read above its window and its interrupt has not come yet: read on.
  bool unexplained() const { return phase_ == Phase::live && rising_; }
  // The next pass must sweep at once: a record of the handler that no step has processed yet, whether still in its word or already
  // taken by apply() into the inbox (its bits stay masked until the next step), or a line its storm guard has disabled.
  bool pending(const Env &env) const
  {
    if (phase_ != Phase::live) return false;
    for (unsigned c = 0; c < kControllers; ++c)
      if (ctl_[c].attached && (ctl_[c].inbox || env.peek(env.context, c) || !env.lineLive(env.context, c))) return true;
    return false;
  }
  // The trips as the windows see them. An interrupt counts as its crossing even if the reading is just under the trip, so these can
  // hold a trip that the readings alone do not; its consumer must be polled all the same, the window waits at the next one.
  bool crossed() const { return phase_ == Phase::live && crossed_; }
  bool polled() const { return phase_ == Phase::live && polled_; }
  // Live, trusted and no trip reached.
  bool rest() const { return trusted() && !crossed_ && !rising_; }
  const char *why() const { return why_; }
  const Config &config() const { return cfg_; }

  // The first poll: the proof on every controller, then the arming. False: off for the boot (logged; everything as found).
  [[gnu::noinline]] bool start(const Env &env, const Monitor &m, const trips::Table &table, uint64_t nowMs)
  {
    if (phase_ != Phase::starting) return false;
    unsigned controllers = 0, sensors = 0;
    for (unsigned c = 0; c < kControllers; ++c) {
      Ctl &k = ctl_[c];
      const unsigned n = kMap[c].count;
      const uint32_t ours = ourBits(n);
      if (!env.mapped(env.context, c)) {
        env.note(env.context, "uplow: tsens%u %s: not mapped: no interrupt", c, kMap[c].name);
        continue;
      }
      const uint16_t usable = uint16_t(m.usableMask(c) & sensorMask(n));
      int32_t d = 0;
      unsigned s = 0;
      if (!usable || !m.hottest(c, d, s)) {
        env.note(env.context, "uplow: tsens%u %s: no usable sensor: not armed (polled)", c, kMap[c].name);
        continue;
      }
      k.foundMask = rd(env, c, kTmUpLowIntMask);
      k.foundIntEn = rd(env, c, kTmIntEn);
      for (unsigned i = 0; i < n; ++i) k.foundWord[i] = rd(env, c, kTmUpLowThreshold + 4 * i);
      k.used = true;
      // quiet: every up/low interrupt of the controller masked and cleared, before the line is attached
      uintptr_t t = env.lock(env.context);
      wr(env, c, kTmUpLowIntMask, k.foundMask | ours);
      pulseClear(env, c, ours);
      env.unlock(env.context, t);
      if (!env.attach(env.context, c)) return fail(env, nowMs, "tsens%u: SPI %u not attached", c, kSpiUplow[c]);
      k.attached = true;
      if (!env.lineLive(env.context, c))
        return fail(env, nowMs, "storm: SPI %u stayed up at its attach with nothing to mask; disabled at the GIC", kSpiUplow[c]);
      if ((k.foundIntEn & kIntEnEnables) != kIntEnEnables) {
        wr(env, c, kTmIntEn, k.foundIntEn | kIntEnEnables);
        k.intEnWritten = true;
      }
      if (!prove(env, c, s, d, nowMs)) return false;
      // the arming: every usable sensor's window, from its reading
      for (unsigned i = 0; i < n; ++i)
        if (usable & (1u << i)) arm(env, c, i, table.list[c][i], m.deci(c, i));
      // statuses latched under the old or the proof's thresholds go before anything is unmasked
      t = env.lock(env.context);
      pulseClear(env, c, ours);
      env.unlock(env.context, t);
      ++controllers;
      sensors += popcount(usable);
    }
    if (!controllers) return fail(env, nowMs, "no controller could be armed");
    phase_ = Phase::live;
    summarize(table);
    apply(env, true);
    logStart(env, controllers, sensors);
    beatAt_ = nowMs + beatGapMs();
    verifiedMs_ = nowMs;
    if (cfg_.testDeci) startTest(env, m, nowMs);
    return true;
  }

  // After every later sweep: the handler's records, the reached trips and the windows, the stall detector, the masks.
  [[gnu::noinline]] void step(const Env &env, const Monitor &m, const trips::Table &table, uint64_t nowMs)
  {
    if (phase_ != Phase::live) return;
    uintptr_t t = env.lock(env.context);
    uint32_t ev[kControllers];
    for (unsigned c = 0; c < kControllers; ++c) {
      Ctl &k = ctl_[c];
      if (k.attached) k.inbox |= env.take(env.context, c);
      ev[c] = k.inbox;
      k.inbox = 0;
    }
    env.unlock(env.context, t);
    if (nowMs - verifiedMs_ >= cfg_.graceMs) verify(env, nowMs);
    for (unsigned c = 0; c < kControllers; ++c)
      if (ctl_[c].attached) track(env, c, ev[c], m, table, nowMs);
    summarize(table);
    if (testsRunning_) checkTests(env, m, nowMs);
    // Not while a trip is reached: the guard sweeps run then, and a line that does not answer must not hold up a polled trip.
    if (!suspended_ && !crossed_ && !rising_ && (beatAll_ || nowMs >= beatAt_)) beat(env, m, nowMs);
    if (miss_.dead) {
      fail(env, nowMs, "%u missed interrupts in a row", cfg_.missLimit);
      return;
    }
    if (storm_.tripped) {
      fail(env, nowMs, "stormy: more than %u late or spurious threshold interrupts in %u s", cfg_.stormLimit, cfg_.stormWindowMs / 1000);
      return;
    }
    for (unsigned c = 0; c < kControllers; ++c)
      if (ctl_[c].attached && !env.lineLive(env.context, c)) {
        fail(env, nowMs, "storm: SPI %u stayed up with nothing to mask; disabled at the GIC", kSpiUplow[c]);
        return;
      }
    apply(env, false);
  }

  // The limits changed: the windows of the new lists, from the last readings. A reading that is out of date does no harm: a sensor
  // already past its new window interrupts as soon as the word is written.
  [[gnu::noinline]] void retrip(const Env &env, const Monitor &m, const trips::Table &table)
  {
    if (phase_ != Phase::live) return;
    for (unsigned c = 0; c < kControllers; ++c) {
      Ctl &k = ctl_[c];
      for (unsigned s = 0; s < kMap[c].count; ++s) {
        if (!(k.armed & (1u << s))) continue;
        const trips::List &l = table.list[c][s];
        if (m.usable(c, s)) k.reached[s] = trips::reach(l, k.reached[s], m.deci(c, s));
        program(env, c, s, trips::window(l, k.reached[s]));
      }
    }
    summarize(table);
    apply(env, false);
  }

  // After a system wake: every controller answers a heartbeat at the next step.
  void woke() { beatAll_ = true; }

  // System suspend while live: every lower interrupt masked (and its clear pulsed), the upper ones kept as they are (armed for the low
  // sensors: overheating still interrupts), no lower interrupt unmasked until finish. The number of controllers, -1 when not live.
  // While still starting, the caller masks with its own path (-1) and the arming, should it come meanwhile, keeps every lower
  // interrupt masked until suspendFinish.
  int suspendPrepare(const Env &env)
  {
    if (prepared_ || external_) return -1;
    if (phase_ == Phase::starting) {
      const uintptr_t t = env.lock(env.context);
      suspended_ = external_ = true;
      env.unlock(env.context, t);
      return -1;
    }
    if (phase_ != Phase::live) return -1;
    int done = 0;
    char line[200];
    int at = 0;
    line[0] = 0;
    const uintptr_t t = env.lock(env.context);
    suspended_ = true;
    prepared_ = true;
    for (unsigned c = 0; c < kControllers; ++c) {
      Ctl &k = ctl_[c];
      if (!k.attached) continue;
      const unsigned n = kMap[c].count;
      const uint32_t found = rd(env, c, kTmUpLowIntMask), want = found | lowerIntBits(n);
      wr(env, c, kTmUpLowIntMask, want);
      pulseClear(env, c, lowerIntBits(n));
      k.lastMask = want & ourBits(n);
      ++done;
      at = cat(line, sizeof line, at, " tsens%u %#x->%#x", c, found, want);
    }
    env.unlock(env.context, t);
    env.note(env.context, "suspend prepare: lower threshold interrupts masked on %d controllers, the upper ones kept armed (the uplow "
             "interrupt is serviced):%s", done, line);
    return done;
  }
  // True when the masks are this path's (the caller then restores nothing): its own prepare, or a caller's suspend during which the
  // path went live (the masks the caller saved predate the arming: restoring them would unmask every lower interrupt).
  bool suspendFinish(const Env &env)
  {
    if (external_) {
      const uintptr_t t = env.lock(env.context);
      suspended_ = external_ = false;
      env.unlock(env.context, t);
      if (phase_ != Phase::live) return false;
      apply(env, true);
      woke();
      env.note(env.context, "suspend finish: the uplow interrupt went live during this suspend: its masks, not the ones found before");
      return true;
    }
    if (!prepared_) return false;
    const uintptr_t t = env.lock(env.context);
    suspended_ = false;
    prepared_ = false;
    env.unlock(env.context, t);
    if (phase_ == Phase::live) {
      apply(env, true);
      woke();
      env.note(env.context, "suspend finish: the uplow interrupt masks are back (both sides of every window armed)");
    } else {
      env.note(env.context, "suspend finish: the uplow path fell back meanwhile: every up/low interrupt stays masked");
    }
    return true;
  }
  bool suspended() const { return suspended_; }

  // Counters and per-sensor state, for the logs and the host test.
  uint64_t events() const { return events_; }
  uint64_t upperEvents() const { return upper_; }
  uint64_t lowerEvents() const { return lower_; }
  uint64_t spurious() const { return spurious_; }
  uint32_t misses() const { return miss_.total; }
  uint16_t armed(unsigned c) const { return ctl_[c].armed; }
  uint8_t reached(unsigned c, unsigned s) const { return ctl_[c].reached[s]; }
  trips::Window armedWindow(unsigned c, unsigned s) const { return ctl_[c].window[s]; }
  uint32_t distrusted() const { return distrusted_; }   // bit per controller
  uint64_t beats() const { return beats_; }
  uint64_t windowWrites() const { return writes_; }
  uint32_t resets() const { return resets_; }
  uint32_t lastMask(unsigned c) const { return ctl_[c].lastMask; }
  bool attached(unsigned c) const { return ctl_[c].attached; }
  bool testRunning() const { return testsRunning_ != 0; }
  unsigned testsPassed() const { return testPassed_; }
  unsigned testsMissed() const { return testMissed_; }
  unsigned testsQuiet() const { return testQuiet_; }
  bool testOn(unsigned c) const { return ctl_[c].test; }
  unsigned testSensor(unsigned c) const { return ctl_[c].testSensor; }
  int32_t testThreshold(unsigned c) const { return ctl_[c].testDeci; }

 private:
  struct Ctl {
    bool used, attached, intEnWritten, test;
    uint16_t armed, written, rising;   // rising: the suspect is above its window
    uint32_t foundMask, foundIntEn, lastMask, inbox;
    uint32_t foundWord[kMaxSensors], word[kMaxSensors];   // word: as last written
    trips::Window window[kMaxSensors];
    uint8_t reached[kMaxSensors];
    uint64_t suspectMs[kMaxSensors];   // 0: none
    uint8_t testSensor;
    bool testEnded;            // its interrupt came in this step
    int32_t testDeci, testStartDeci, testMaxDeci;
    trips::Window testBack;    // the window it stands in for
    uint64_t testStartMs;
  };

  static uint32_t rd(const Env &env, unsigned c, uint32_t off) { return env.regs.read(env.regs.context, c, off); }
  static void wr(const Env &env, unsigned c, uint32_t off, uint32_t v) { env.regs.write(env.regs.context, c, off, v); }
  static void pulseClear(const Env &env, unsigned c, uint32_t bits)
  {
    wr(env, c, kTmUpLowIntClear, bits);
    wr(env, c, kTmUpLowIntClear, 0);
  }
  static int cat(char *line, size_t size, int at, const char *fmt, ...) __attribute__((format(printf, 4, 5)))
  {
    if (at < 0 || size_t(at) + 1 >= size) return at;
    va_list ap;
    va_start(ap, fmt);
    const int wanted = vsnprintf(line + at, size - size_t(at), fmt, ap);
    va_end(ap);
    if (wanted < 0) return at;
    return size_t(at) + size_t(wanted) >= size ? int(size - 1) : at + wanted;
  }

  uint32_t beatGapMs() const { return cfg_.beatMs - cfg_.beatMs / 8; }   // a rest sweep a little early still beats

  // Both sides of every armed window; no lower interrupt across a system suspend.
  uint32_t desired(unsigned c) const
  {
    const uint32_t armed = ctl_[c].armed;
    return ourBits(kMap[c].count) & ~((armed << 16) | (suspended_ ? 0u : armed));
  }

  void writeWord(const Env &env, unsigned c, unsigned s, uint32_t word)
  {
    Ctl &k = ctl_[c];
    wr(env, c, kTmUpLowThreshold + 4 * s, word);
    k.word[s] = word;
    k.written |= uint16_t(1u << s);
    ++writes_;
  }
  // Linux skips set_trips when the window has not moved (thermal_trip.c); so does this.
  void program(const Env &env, unsigned c, unsigned s, trips::Window w)
  {
    Ctl &k = ctl_[c];
    if (k.test && k.testSensor == s) w = {trips::kMinDeci, k.testDeci};
    k.window[s] = w;
    const uint32_t word = thresholdWord(k.foundWord[s], w.low, w.high);
    if (word != k.word[s] || !(k.written & (1u << s))) writeWord(env, c, s, word);
  }
  void arm(const Env &env, unsigned c, unsigned s, const trips::List &l, int32_t d)
  {
    Ctl &k = ctl_[c];
    k.reached[s] = trips::reach(l, 0, d);
    program(env, c, s, trips::window(l, k.reached[s]));
    k.armed |= uint16_t(1u << s);
  }
  void summarize(const trips::Table &table)
  {
    crossed_ = polled_ = rising_ = false;
    for (unsigned c = 0; c < kControllers; ++c) {
      rising_ |= ctl_[c].rising != 0;
      for (unsigned s = 0; s < kMap[c].count; ++s) {
        const uint8_t r = ctl_[c].reached[s];
        if (!r) continue;
        crossed_ = true;
        const trips::List &l = table.list[c][s];
        for (unsigned i = 0; i < l.count; ++i) polled_ |= l.trip[i].polled && (r & l.trip[i].bit());
      }
    }
  }
  // The masks the states want, against the register (the handler masks bits on its own), with every interrupt still waiting in a
  // record kept masked (it is processed next step). A bit about to be unmasked has its clear pulsed first: a status latched while it
  // was masked is stale (the live TM_Sn_STATUS comparison raises the line again if the threshold is still violated).
  void apply(const Env &env, bool force)
  {
    const uintptr_t t = env.lock(env.context);
    for (unsigned c = 0; c < kControllers; ++c) {
      Ctl &k = ctl_[c];
      if (!k.attached) continue;
      k.inbox |= env.take(env.context, c);
      const uint32_t ours = ourBits(kMap[c].count), want = desired(c) | (k.inbox & ours);
      const uint32_t cur = rd(env, c, kTmUpLowIntMask);
      k.lastMask = want;
      if (!force && (cur & ours) == want) continue;
      const uint32_t unmasking = cur & ours & ~want;
      if (unmasking) pulseClear(env, c, unmasking);
      wr(env, c, kTmUpLowIntMask, (cur & ~ours) | want);
    }
    env.unlock(env.context, t);
  }

  [[gnu::noinline]] bool prove(const Env &env, unsigned c, unsigned s, int32_t d, uint64_t nowMs)
  {
    auto &k = ctl_[c];
    // the proof: the upper threshold under the reading, then the lower one above it
    uint32_t ms[2] = {};
    for (unsigned step = 0; step < 2; ++step) {
      const bool upper = step == 0;
      const int32_t thr = upper ? d - kCheckOffsetDeci : d + kCheckOffsetDeci;
      writeWord(env, c, s, thresholdWord(k.foundWord[s], upper ? trips::kMinDeci : thr, upper ? thr : trips::kMaxDeci));
      const uint32_t bit = upper ? upperBit(s) : lowerBit(s);
      const uintptr_t t = env.lock(env.context);
      wr(env, c, kTmUpLowIntMask, rd(env, c, kTmUpLowIntMask) & ~bit);
      env.unlock(env.context, t);
      const uint64_t t0 = env.nowMs(env.context);
      const bool came = env.wait(env.context, c, bit, kCheckMs);
      ms[step] = uint32_t(env.nowMs(env.context) - t0);
      if (!env.lineLive(env.context, c))
        return fail(env, nowMs, "storm: SPI %u stayed up during the proof with nothing to mask; disabled at the GIC", kSpiUplow[c]);
      if (!came) {
        // the registers as the interrupt did not come (bit 18/17: the hardware saw the crossing); fail() masks everything
        const uint32_t st = rd(env, c, kTmStatus + 4 * s), is = rd(env, c, kTmUpLowIntStatus), mk = rd(env, c, kTmUpLowIntMask);
        return fail(env, nowMs, "proof: tsens%u s%u %s at %s C: %s threshold %s C and no interrupt in %u ms (status %#x, int status %#x, "
                    "mask %#x, SPI %u count %llu)", c, s, kMap[c].sensors[s].name, Deci1(d).s, upper ? "upper" : "lower",
                    Deci1(clampTrip(thr)).s, kCheckMs, st, is, mk, kSpiUplow[c], (unsigned long long)env.count(env.context, c));
      }
    }
    logProof(env, c, s, d, ms[0], ms[1]);
    return true;
  }

  [[gnu::noinline]] void logProof(const Env &env, unsigned c, unsigned s, int32_t d, uint32_t upMs, uint32_t downMs)
  {
    const Ctl &k = ctl_[c];
    env.note(env.context, "uplow: tsens%u %s: proof on s%u %s at %s C: upper %s C -> interrupt in %u ms, lower %s C -> interrupt in %u ms "
             "(found: mask %#x, int-en %#x%s)", c, kMap[c].name, s, kMap[c].sensors[s].name, Deci1(d).s, Deci1(clampTrip(d - kCheckOffsetDeci)).s,
             upMs, Deci1(clampTrip(d + kCheckOffsetDeci)).s, downMs, k.foundMask, k.foundIntEn, k.intEnWritten ? ", int-en set to 7" : "");
  }

  [[gnu::noinline]] void logStart(const Env &env, unsigned controllers, unsigned sensors)
  {
    char line[96];
    int at = 0;
    line[0] = 0;
    for (unsigned c = 0; c < kControllers; ++c)
      if (ctl_[c].attached) at = cat(line, sizeof line, at, " tsens%u %#x", c, ctl_[c].lastMask);
    env.note(env.context, "uplow: live: %u sensors armed on %u controllers, each at the next trip of its own consumers (tsens0 s1: %s..%s C); "
             "masks%s; a heartbeat every %u ms", sensors, controllers, Deci1(ctl_[0].window[1].low).s, Deci1(ctl_[0].window[1].high).s, line,
             cfg_.beatMs);
  }

  [[gnu::noinline]] void logEvent(const Env &env, unsigned c, unsigned s, uint64_t nowMs, bool up, int32_t d, bool moved, trips::Window was)
  {
    const trips::Window w = ctl_[c].window[s];
    env.note(env.context, "[%llus] uplow: tsens%u s%u %s %s interrupt at %s C (threshold %s C, event %llu)%s: window %s..%s C",
             (unsigned long long)(nowMs / 1000), c, s, kMap[c].sensors[s].name, up ? "upper" : "lower", Deci1(d).s,
             Deci1(up ? was.high : was.low).s, (unsigned long long)events_, moved ? "" : ": spurious", Deci1(w.low).s, Deci1(w.high).s);
  }

  [[gnu::noinline]] void logMiss(const Env &env, unsigned c, unsigned s, uint64_t nowMs, bool test, int32_t d, bool rise, int32_t side,
                                 uint32_t status)
  {
    env.note(env.context, "[%llus] uplow: %sMISSED: tsens%u s%u %s at %s C %s %s C and no interrupt within %u ms (status %#x, mask %#x, "
             "SPI %u count %llu; miss %u of %u in a row): moved by the sweep, the guard sweeps go on",
             (unsigned long long)(nowMs / 1000), test ? "test: " : "", c, s, kMap[c].sensors[s].name, Deci1(d).s, rise ? ">=" : "<=",
             Deci1(side).s, cfg_.graceMs, status, ctl_[c].lastMask, kSpiUplow[c], (unsigned long long)env.count(env.context, c),
             miss_.run, cfg_.missLimit);
  }

  // One controller after a sweep: per sensor the interrupt and the reading give the reached trips, and those the window.
  [[gnu::noinline]] void track(const Env &env, unsigned c, uint32_t ev, const Monitor &m, const trips::Table &table, uint64_t nowMs)
  {
    Ctl &k = ctl_[c];
    for (unsigned s = 0; s < kMap[c].count; ++s) {
      const uint16_t b = uint16_t(1u << s);
      const trips::List &l = table.list[c][s];
      const bool up = ev & upperBit(s), down = ev & lowerBit(s), usable = m.usable(c, s);
      const int32_t d = usable ? m.deci(c, s) : 0;
      if (up || down) delivered(env, c, s, nowMs, up, down, d, usable);
      if (!usable) {   // the window stays; a crossing interrupts again once unmasked
        k.suspectMs[s] = 0;
        k.rising &= uint16_t(~b);
        continue;
      }
      if (!(k.armed & b)) {   // it had no reading at the start
        arm(env, c, s, l, d);
        continue;
      }
      const uint8_t was = k.reached[s];
      const trips::Window w = k.window[s];
      uint8_t next = trips::reach(l, was, d);
      if (up || down) {
        const bool tested = k.testEnded;   // it was the test's threshold, not a trip's
        k.testEnded = false;
        for (unsigned i = 0; i < l.count && !tested; ++i) {
          const trips::Trip &trip = l.trip[i];
          if (up && trip.deci == w.high && d >= trip.release) next |= trip.bit();
          if (down && trip.release - 1 == w.low && d < trip.deci) next &= uint8_t(~trip.bit());
        }
        const bool moved = next != was || tested;
        if (!moved) {   // late (the sweep before has moved the window), or gone again
          ++spurious_;
          storm_.stray(nowMs);
        }
        k.reached[s] = next;
        program(env, c, s, trips::window(l, next));
        if (logged_ < cfg_.logEvents || events_ % 100 == 0) {
          ++logged_;
          logEvent(env, c, s, nowMs, up, d, moved, w);
        }
        continue;
      }
      const bool rise = d >= w.high, fall = d <= w.low;
      if (!rise && !fall) {
        k.suspectMs[s] = 0;
        k.rising &= uint16_t(~b);
        continue;
      }
      const bool test = k.test && k.testSensor == s;
      if (rise || !suspended_) {   // the lower interrupts are masked across suspend: the sweep moves those windows, no miss
        if (!k.suspectMs[s]) {
          k.suspectMs[s] = nowMs ? nowMs : 1;
          if (rise) k.rising |= b;
          continue;
        }
        if (nowMs - k.suspectMs[s] < cfg_.graceMs || (rise ? d < w.high + cfg_.missMarginDeci : d > w.low - cfg_.missMarginDeci)) continue;
        miss_.miss();
        distrusted_ |= uint8_t(1u << c);
        logMiss(env, c, s, nowMs, test, d, rise, rise ? w.high : w.low, m.raw(c, s));
        if (test) endTest(env, c, nowMs, 2, d);
      }
      k.suspectMs[s] = 0;
      k.rising &= uint16_t(~b);
      k.reached[s] = next;
      program(env, c, s, trips::window(l, next));
    }
  }

  // An interrupt reached the thread: the controller's line works.
  void delivered(const Env &env, unsigned c, unsigned s, uint64_t nowMs, bool up, bool down, int32_t d, bool usable)
  {
    Ctl &k = ctl_[c];
    events_ += unsigned(up) + unsigned(down);
    upper_ += up;
    lower_ += down;
    k.suspectMs[s] = 0;
    k.rising &= uint16_t(~(1u << s));
    miss_.delivered();
    trust(env, c, nowMs, "an interrupt came");
    if (up && k.test && k.testSensor == s) {
      endTest(env, c, nowMs, usable ? 1 : 3, d);
      k.testEnded = usable;
    }
  }

  void trust(const Env &env, unsigned c, uint64_t nowMs, const char *how)
  {
    if (!(distrusted_ & (1u << c))) return;
    distrusted_ &= uint8_t(~(1u << c));
    env.note(env.context, "[%llus] uplow: tsens%u works again (%s)", (unsigned long long)(nowMs / 1000), c, how);
  }

  // The registers against what was written: a controller that was reset has lost its thresholds and enables. Set up again at once;
  // the masks follow in this step's apply().
  [[gnu::noinline]] void verify(const Env &env, uint64_t nowMs)
  {
    verifiedMs_ = nowMs;
    for (unsigned c = 0; c < kControllers; ++c) {
      Ctl &k = ctl_[c];
      if (!k.attached) continue;
      const uint32_t en = rd(env, c, kTmIntEn);
      unsigned lost = 0;
      for (unsigned s = 0; s < kMap[c].count; ++s) {
        if (!(k.armed & (1u << s))) continue;
        if ((rd(env, c, kTmUpLowThreshold + 4 * s) ^ k.word[s]) & kThresholdField) {
          ++lost;
          writeWord(env, c, s, k.word[s]);
        }
      }
      if ((en & kIntEnEnables) != kIntEnEnables) wr(env, c, kTmIntEn, en | kIntEnEnables);
      else if (!lost) continue;
      ++resets_;
      if (resets_ <= 8 || resets_ % 100 == 0)
        env.note(env.context, "[%llus] uplow: tsens%u lost its setup (int-en %#x, %u thresholds changed): written again (%u so far)",
                 (unsigned long long)(nowMs / 1000), c, en, lost, resets_);
    }
  }

  // A heartbeat of controller c: a cool sensor's upper threshold under its reading, which must interrupt at once. False: it did not
  // answer. The sensor's own window is back before the return; the comparison is live, so nothing that happened meanwhile is lost.
  [[gnu::noinline]] bool pulse(const Env &env, unsigned c, const Monitor &m, uint64_t nowMs)
  {
    Ctl &k = ctl_[c];
    unsigned s = 0;
    const unsigned n = kMap[c].count;
    while (s < n && (!(k.armed & (1u << s)) || k.reached[s] || k.suspectMs[s] || (k.test && k.testSensor == s) || !m.usable(c, s))) ++s;
    if (s == n) return true;   // every sensor is past a trip: its own interrupts will tell
    const uint32_t word = k.word[s], bit = upperBit(s);
    int32_t thr = m.deci(c, s) - kCheckOffsetDeci;
    uintptr_t t = env.lock(env.context);
    const uint32_t mask = rd(env, c, kTmUpLowIntMask);
    if (mask & bit) {
      pulseClear(env, c, bit);
      wr(env, c, kTmUpLowIntMask, mask & ~bit);
    }
    env.unlock(env.context, t);
    bool came = false;
    uint32_t ms = 0, st = 0;
    for (unsigned tries = 0; tries < 3; ++tries) {
      const uint64_t t0 = env.nowMs(env.context);
      writeWord(env, c, s, thresholdWord(k.foundWord[s], trips::kMinDeci, thr));   // unmasked first: one interrupt, not two
      came = env.wait(env.context, c, bit, kBeatMs);
      ms = uint32_t(env.nowMs(env.context) - t0);
      if (came) break;
      // a sensor that has cooled below the threshold since the sweep has nothing to answer: once more, from where it is now
      int32_t d;
      st = rd(env, c, kTmStatus + 4 * s);
      if (!decodeStatus(st, d) || d >= thr) break;
      thr = d - kCheckOffsetDeci;
    }
    const uint32_t mk = came ? 0 : rd(env, c, kTmUpLowIntMask);
    writeWord(env, c, s, word);
    if (came) {
      ++beats_;
      if (ms > beatMaxMs_) beatMaxMs_ = ms;
      miss_.delivered();
      trust(env, c, nowMs, "it answered a heartbeat");
      return true;
    }
    t = env.lock(env.context);
    pulseClear(env, c, bit);   // a status latched under the heartbeat's threshold must not come later as a crossing
    env.unlock(env.context, t);
    miss_.miss();
    distrusted_ |= uint8_t(1u << c);
    env.note(env.context, "[%llus] uplow: NO HEARTBEAT: tsens%u s%u: upper threshold %s C under its reading and no interrupt in %u ms (status %#x, "
             "mask %#x, SPI %u count %llu; miss %u of %u in a row): the guard sweeps go on", (unsigned long long)(nowMs / 1000), c, s,
             Deci1(thr).s, kBeatMs, st, mk, kSpiUplow[c], (unsigned long long)env.count(env.context, c), miss_.run, cfg_.missLimit);
    return false;
  }
  [[gnu::noinline]] void beat(const Env &env, const Monitor &m, uint64_t nowMs)
  {
    const bool all = beatAll_;
    beatAll_ = false;
    beatAt_ = nowMs + beatGapMs();
    beatNext_ = (beatNext_ + 1) % kControllers;
    unsigned answered = 0, asked = 0;
    for (unsigned c = 0; c < kControllers && !miss_.dead; ++c) {
      if (!ctl_[c].attached || !(all || c == beatNext_ || (distrusted_ & (1u << c)))) continue;
      ++asked;
      answered += pulse(env, c, m, nowMs);
    }
    if (all) env.note(env.context, "[%llus] uplow: after the wake %u of %u controllers answered a heartbeat (at most %u ms so far)",
                      (unsigned long long)(nowMs / 1000), answered, asked, beatMaxMs_);
  }

  [[gnu::noinline]] void startTest(const Env &env, const Monitor &m, uint64_t nowMs)
  {
    for (unsigned c = 0; c < kControllers; ++c) {
      Ctl &k = ctl_[c];
      if (!k.attached) continue;
      bool any = false;
      int32_t best = 0;
      unsigned s = 0;
      for (unsigned i = 0; i < kMap[c].count; ++i) {
        const int32_t d = m.deci(c, i);
        if (!(k.armed & (1u << i)) || k.reached[i] || !m.usable(c, i) || d + int32_t(cfg_.testDeci) >= k.window[i].high) continue;
        if (!any || d > best) {
          any = true;
          best = d;
          s = i;
        }
      }
      if (!any) {
        env.note(env.context, "uplow: test: tsens%u %s: no sensor low enough for the test", c, kMap[c].name);
        continue;
      }
      k.test = true;
      k.testSensor = uint8_t(s);
      k.testStartDeci = k.testMaxDeci = best;
      k.testDeci = clampTrip(best + int32_t(cfg_.testDeci));
      k.testStartMs = nowMs;
      ++testsRunning_;
      k.testBack = k.window[s];
      program(env, c, s, k.testBack);
      env.note(env.context, "uplow: test: tsens%u s%u %s at %s C: upper threshold %s C (piano-thermal-irq-test=%u) for up to %u s; warm the SoC "
               "a little (a short CPU load) to cross it", c, s, kMap[c].sensors[s].name, Deci1(best).s, Deci1(k.testDeci).s, cfg_.testDeci,
               cfg_.testMs / 1000);
    }
  }
  void checkTests(const Env &env, const Monitor &m, uint64_t nowMs)
  {
    for (unsigned c = 0; c < kControllers; ++c) {
      Ctl &k = ctl_[c];
      if (!k.test) continue;
      if (m.usable(c, k.testSensor) && m.deci(c, k.testSensor) > k.testMaxDeci) k.testMaxDeci = m.deci(c, k.testSensor);
      if (nowMs - k.testStartMs >= cfg_.testMs) endTest(env, c, nowMs, 0, 0);
    }
  }
  // how: 1 the interrupt came, 3 it came without a reading, 2 missed, 0 no crossing in time. The sensor's own window goes back.
  [[gnu::noinline]] void endTest(const Env &env, unsigned c, uint64_t nowMs, unsigned how, int32_t d)
  {
    Ctl &k = ctl_[c];
    const unsigned s = k.testSensor;
    k.test = false;
    --testsRunning_;
    program(env, c, s, k.testBack);
    char after[16];
    deciText(int32_t((nowMs - k.testStartMs) / 100), after, sizeof after);
    if (how & 1) {
      ++testPassed_;
      char at[16] = "no reading";
      if (how == 1) deciText(d, at, sizeof at);
      env.note(env.context, "[%llus] uplow: test: tsens%u s%u %s: upper interrupt at %s C after %s s (threshold %s C, from %s C; SPI %u count %llu): "
               "PASS; threshold back to %s C", (unsigned long long)(nowMs / 1000), c, s, kMap[c].sensors[s].name, at, after, Deci1(k.testDeci).s,
               Deci1(k.testStartDeci).s, kSpiUplow[c], (unsigned long long)env.count(env.context, c), Deci1(k.testBack.high).s);
    } else if (how == 2) {
      ++testMissed_;
      env.note(env.context, "[%llus] uplow: test: tsens%u s%u %s: FAILED (no interrupt); threshold back to %s C", (unsigned long long)(nowMs / 1000),
               c, s, kMap[c].sensors[s].name, Deci1(k.testBack.high).s);
    } else {
      ++testQuiet_;
      env.note(env.context, "[%llus] uplow: test: tsens%u s%u %s: no crossing in %u s (highest %s C, threshold %s C): threshold back to %s C",
               (unsigned long long)(nowMs / 1000), c, s, kMap[c].sensors[s].name, cfg_.testMs / 1000, Deci1(k.testMaxDeci).s,
               Deci1(k.testDeci).s, Deci1(k.testBack.high).s);
    }
    if (!testsRunning_)
      env.note(env.context, "[%llus] uplow: test: done: %u passed, %u missed, %u without a crossing", (unsigned long long)(nowMs / 1000),
               testPassed_, testMissed_, testQuiet_);
  }

  // Off for the boot: logged once; every up/low interrupt masked, the thresholds and TM_INT_EN written back as found, the lines
  // disabled at the GIC. Always false (for `return fail(...)`).
  [[gnu::noinline]] bool fail(const Env &env, uint64_t nowMs, const char *fmt, ...) __attribute__((format(printf, 4, 5)))
  {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(why_, sizeof why_, fmt, ap);
    va_end(ap);
    const bool wasLive = phase_ == Phase::live;
    phase_ = Phase::failed;
    crossed_ = polled_ = rising_ = beatAll_ = false;
    distrusted_ = 0;
    const uintptr_t t = env.lock(env.context);
    for (unsigned c = 0; c < kControllers; ++c) {
      Ctl &k = ctl_[c];
      if (!k.used) continue;
      const uint32_t ours = ourBits(kMap[c].count);
      wr(env, c, kTmUpLowIntMask, rd(env, c, kTmUpLowIntMask) | ours);
      pulseClear(env, c, ours);
      k.lastMask = ours;
      k.inbox = 0;
    }
    env.unlock(env.context, t);
    unsigned lines = 0;
    for (unsigned c = 0; c < kControllers; ++c) {
      Ctl &k = ctl_[c];
      if (!k.used) continue;
      for (unsigned s = 0; s < kMap[c].count; ++s)
        if (k.written & (1u << s)) wr(env, c, kTmUpLowThreshold + 4 * s, k.foundWord[s]);
      if (k.intEnWritten) wr(env, c, kTmIntEn, k.foundIntEn);
      k.written = 0;
      k.intEnWritten = false;
      k.test = false;
      if (k.attached) {
        env.disable(env.context, c);
        ++lines;
      }
      k.attached = false;
      k.armed = k.rising = 0;
    }
    testsRunning_ = 0;
    env.note(env.context, "[%llus] uplow: OFF (%s)%s: %llu interrupts (%llu upper, %llu lower, %llu spurious), %u misses; every up/low interrupt "
             "masked, thresholds and TM_INT_EN back as found, %u lines disabled at the GIC; the guard sweeps go on for the rest of the boot",
             (unsigned long long)(nowMs / 1000), why_, wasLive ? "" : " at the start", (unsigned long long)events_, (unsigned long long)upper_,
             (unsigned long long)lower_, (unsigned long long)spurious_, miss_.total, lines);
    return false;
  }

  Config cfg_;
  Phase phase_ = Phase::off;
  Ctl ctl_[kControllers] = {};
  bool crossed_ = false, polled_ = false, rising_ = false, beatAll_ = false, suspended_ = false, prepared_ = false, external_ = false;
  uint8_t distrusted_ = 0, beatNext_ = 0;
  uint64_t beatAt_ = 0, verifiedMs_ = 0, beats_ = 0, writes_ = 0;
  uint32_t beatMaxMs_ = 0, resets_ = 0;
  pianoirq::MissGuard miss_ = pianoirq::missGuard(3);
  pianoirq::StormGuard storm_ = pianoirq::stormGuard(10000, 40);
  uint64_t events_ = 0, upper_ = 0, lower_ = 0, spurious_ = 0;
  uint32_t logged_ = 0;
  unsigned testsRunning_ = 0, testPassed_ = 0, testMissed_ = 0, testQuiet_ = 0;
  char why_[160] = {};
};

}  // namespace pianothermal::uplow

#endif
