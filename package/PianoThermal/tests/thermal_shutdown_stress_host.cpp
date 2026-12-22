// SPDX-License-Identifier: GPL-2.0-or-later
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined,float-cast-overflow -fno-sanitize-recover=all -I../../include thermal_shutdown_stress_host.cpp -o /tmp/thermal_shutdown_stress_host && /tmp/thermal_shutdown_stress_host
// Virtual clock only. The production TSENS, ADC snapshot, governor and policy code run against
// synthetic inputs. The shutdown sink records a halt request so cooldown can still be tested.

#include "../BoardTemps.h"
#include "../Cluster.h"
#include "../Policy.h"
#include "../Trips.h"
#include "../../PianoPolicy/Policy.h"

#include <memory>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <iterator>
#include <limits>

using namespace pianothermal;

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
  std::fprintf(stderr, "%s:%d: %s: %s\n", __FILE__, __LINE__, __func__, #__VA_ARGS__); \
  std::exit(1); \
} } while (0)

using Pair = std::array<uint32_t, 2>;
constexpr uint32_t kTickMs = 5, kRiseMs = 100, kAdcPeriodMs = 5000;
constexpr int32_t kHotDeci = 950, kReleaseDeci = 870;
constexpr Pair kBase{2400000, 2438400}, kTop{3532800, 4320000}, kSaver{1785600, 1958400};
constexpr Pair kFloor{384000, 1017600}, kSkinFault{748800, 1017600};
constexpr uint32_t kLevels[2][16] = {
    {384000, 556800, 748800, 960000, 1152000, 1363200, 1555200, 1785600, 1996800, 2227200, 2400000, 2745600,
     2918400, 3072000, 3321600, 3532800},
    {1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600, 2841600, 3072000, 3283200,
     3513600, 3801600, 4089600, 4204800, 4320000},
};
constexpr unsigned kTopLevel = std::size(kLevels[0]) - 1;

struct DieFeed {
  struct Sample {
    uint32_t status = kStatusValid | 300u;
    uint64_t atMs = 0;
  };

  Sample sensor[kControllers][kMaxSensors];
  uint64_t nowMs = 0;

  void publish(int32_t deci, uint64_t atMs)
  {
    for (auto &controller : sensor)
      for (auto &sample : controller) sample = {kStatusValid | encodeThreshold(deci), atMs};
  }

  TsensIo io(uint64_t now)
  {
    nowMs = now;
    return {
        this,
        [](void *ctx, unsigned c, uint32_t off) {
          const auto &feed = *static_cast<DieFeed *>(ctx);
          const Sample &sample = feed.sensor[c][(off - kTmStatus) / 4];
          // A capture timestamp is host metadata. A missing or replayed capture supplies no VALID word.
          return sample.atMs == feed.nowMs ? sample.status : 0u;
        },
        [](void *, unsigned) { return true; },
    };
  }
};

struct Modes {
  unsigned energy = 2;  // Automatic, Low Power, High Power
  bool lpm = false;     // independent notification, including overlap with High Power
  bool ac = true;
};

struct Reading {
  PolicyEvent protection;
  perf::Skin skin;
  Pair limits{}, caps{};
  int32_t junctionTripDeci = 0;
  Profile profile = Profile::bySource;
  unsigned profileWrites = 0;
  bool skinBoostAllowed = false;
};

struct Bench {
  uint64_t nowMs = 20000;
  unsigned ticks = 0, halts = 0;
  DieFeed die;
  Monitor monitor;
  Policy policy;
  adc::Snapshot board;
  Governor cpu[2];
  PerfMaxLease lease;
  uint32_t hotC = 95;
  perf::SceneCaps skinBand[2];
  pianopolicy::Engine route;
  Profile profile = Profile::bySource;

  explicit Bench(bool baseCaps = false, bool lpmOnly = false)
      : route(pianopolicy::Config{.act = true, .lpmOnly = lpmOnly})
  {
    for (unsigned d = 0; d < 2; ++d) {
      GovernorConfig config;
      config.capKhz = baseCaps ? capKhz(d ? 2438 : 2400) : 0;
      config.batteryKhz = capKhz(d ? 1958 : 1785);
      config.externalKhz = capKhz(d ? 4320 : 3532);
      config.stepMs = kTickMs;
      config.riseMs = kRiseMs;
      cpu[d].init(CpuMode::govern, config, kLevels[d], std::size(kLevels[d]), d ? 13 : 15, kTopLevel);
    }
    lease.permit(PerfMaxLease::awake, true);
    publishBoard(30000);
  }

  uint64_t nowUs() const { return nowMs * 1000; }

  void publishBoard(int32_t milliC)
  {
    board.state = PIANO_BOARD_TEMPS_RUNNING;
    board.periodMs = kAdcPeriodMs;
    ++board.rounds;
    board.validMask = (1u << adc::kChannelCount) - 1;
    for (unsigned i = 0; i < adc::kChannelCount; ++i) {
      board.milliC[i] = milliC;
      board.atUs[i] = nowUs();
    }
  }

  [[gnu::noinline]] unsigned applyMode(Modes modes)
  {
    unsigned writes = 0;
    const pianopolicy::Inputs inputs{
        .power = modes.ac ? pianopolicy::Power::external : pianopolicy::Power::battery,
        .lpm = modes.energy == 1 || modes.lpm, .hpm = modes.energy == 2, .thermalProfiles = kProfileMax,
    };
    const auto actions = route.step(inputs, nowMs);
    for (unsigned i = 0; i < actions.n; ++i) {
      const auto &action = actions.a[i];
      if (action.kind != pianopolicy::Kind::thermalProfile) continue;
      CHECK(profileValid(action.value));
      profile = Profile(action.value);
      route.profileDone(action.value, pianopolicy::Result::taken);
      ++writes;
    }
    return writes;
  }

  [[gnu::noinline]] perf::Skin readSkin() const
  {
    piano_skin_temps reading{};
    reading.version = PIANO_SKIN_TEMPS_VERSION;
    CHECK(adc::fillSkinTemps(board, nowUs(), &reading, adc::kFreshPeriods));
    return {reading.virtual_valid != 0, reading.virtual_milli_c, reading.virtual_used};
  }

  Reading tick(Modes modes = {})
  {
    monitor.poll(die.io(nowMs));
    Reading r{.protection = policy.update(monitor, nowMs), .skin = {}};

    r.profileWrites = applyMode(modes);
    r.profile = profile;
    r.skin = readSkin();

    // The steady-demand full-OPP path, with the scene and thermal cap applied to both domains.
    const auto power = profilePower(modes.ac ? PowerSource::external : PowerSource::battery, profile);
    const auto nextScene = perf::sceneFor(profile == Profile::performance);
    const auto table = perf::sceneTable(nextScene);
    r.skinBoostAllowed = r.skin.valid && r.skin.milliC < table.boostLimitMilli;
    const auto trips = cpuJunctionTrips({}, hotC, true, 0);
    r.junctionTripDeci = trips.hotDeci;
    const bool critical = r.protection.after == State::critical;
    const ThermalInput die[2] = {clusterThermal(monitor, 0, trips, critical), clusterThermal(monitor, 1, trips, critical)};
    lease.updateGuard(true, critical, false, die[0], die[1]);
    for (unsigned d = 0; d < 2; ++d) {
      auto &g = cpu[d];
      g.thermal(die[d], nowMs);
      skinBand[d].update(d, {r.skin.valid != 0, r.skin.milliC, r.skin.used});
      const uint32_t skinCap = skinBand[d].khz(nextScene);
      r.skinBoostAllowed &= skinBand[d].allowsBoost(nextScene);
      g.setRuntimeCaps(false, 0, skinCap ? skinCap : capKhz(d ? 4320 : 3532), true);
      if (!r.skin.valid) g.setRuntimeCaps(false, 0, perf::fullCapKhz(g.perfKhz(), perf::skinFaultCap(d)));
      r.limits[d] = g.limit();
      r.caps[d] = g.khz(g.ceiling(power));
      const unsigned level = lease.active(nowMs) ? g.enforce(power, true) : g.tick({1000, power, UINT32_MAX});
      CHECK(g.khz(level) == r.caps[d]);
    }
    if (r.protection.after == State::critical && !halts) {
      CHECK(r.caps == kFloor);
      ++halts;
    }
    ++ticks;
    nowMs += kTickMs;
    return r;
  }

  [[gnu::noinline]] Reading step(int32_t deci, Modes modes = {})
  {
    die.publish(deci, nowMs);
    return tick(modes);
  }
};

[[gnu::noinline]] static bool polledTrip(const Monitor &m)
{
  trips::Limits in;
  in.warmDeci = 850;
  in.warmHystDeci = in.criticalHystDeci = 50;
  in.junction = {kHotDeci, kReleaseDeci};
  const auto table = std::make_unique<trips::Table>();
  trips::build(*table, in);
  trips::State state;
  state.update(*table, m);
  return state.polled();
}

[[gnu::noinline]] static void rampAndCooldown()
{
  auto bStorage = std::make_unique<Bench>();
  auto &b = *bStorage;
  for (int32_t t = 300; t < kHotDeci; ++t) {
    const auto r = b.step(t);
    CHECK(r.caps == kTop && r.limits == Pair{kTopLevel, kTopLevel});
    CHECK(r.protection.after == (t >= 850 ? State::warm : State::normal) && !b.halts);
  }
  for (int32_t t = kHotDeci; t <= 1050; ++t) {
    const auto r = b.step(t);
    const unsigned limit = kTopLevel - std::min(kTopLevel, 1 + unsigned(t - kHotDeci));
    CHECK(r.limits == Pair{limit, limit} && r.caps == Pair{kLevels[0][limit], kLevels[1][limit]});
    CHECK(r.protection.after == (t == 1050 ? State::passive : State::warm) && !b.halts);
    CHECK(polledTrip(b.monitor));                              // the ladder steps on every sweep: 5 ms while its trip is reached
  }
  for (unsigned i = 0; i < 120; ++i) {
    const auto r = b.step(1050);
    CHECK(r.limits == Pair{0u, 0u} && r.protection.gpuLimited() && !r.protection.criticalPending && !b.halts);
  }
  for (int32_t t = 1049; t >= kReleaseDeci; --t) {
    const auto r = b.step(t);
    // >= trip + 5 C (1000 dC): backstop holds at 0; falling 999..950 holds 0 (no lift at/over the trip); falling in the band
    // rises one level per poll to top, tripped stays set.
    const unsigned limit = t >= kHotDeci ? 0u : std::min(kTopLevel, unsigned(kHotDeci - t));
    CHECK(r.limits == Pair{limit, limit} && r.caps == Pair{kLevels[0][limit], kLevels[1][limit]});
    CHECK(b.cpu[0].ladderTripped() && b.cpu[1].ladderTripped());
    CHECK(r.protection.gpuLimited() == (t >= 1000));
  }
  // Falling under the release point clears tripped (row 8); equality at 870 above left tripped set.
  CHECK(b.step(869).caps == kTop && !b.cpu[0].ladderTripped() && !b.cpu[1].ladderTripped());
  CHECK(b.step(870).caps == kTop && !b.cpu[0].ladderTripped() && !b.cpu[1].ladderTripped());
  for (int32_t t = kReleaseDeci - 1; t >= 400; --t) {
    const auto r = b.step(t);
    CHECK(r.limits == Pair{kTopLevel, kTopLevel} && r.caps == kTop);
    CHECK(r.protection.after == (t >= 800 ? State::warm : State::normal));
  }
  CHECK(b.ticks >= 1000 && !b.halts);
}

[[gnu::noinline]] static void hot105LeaseCut()
{
  auto b = std::make_unique<Bench>();
  const auto before = b->step(949);
  CHECK(before.caps == kTop && before.junctionTripDeci == 950);
  b->hotC = 105;
  const auto after = b->step(1015);
  CHECK(after.caps == kTop && after.junctionTripDeci == 1050);
  CHECK(b->lease.set(1, b->nowMs));
  for (unsigned tick = 0; tick < 500; ++tick) {
    const auto r = b->step(tick < 250 ? 1015 : 988);
    CHECK(r.caps == kTop && b->lease.active(b->nowMs));
  }
  const auto passive = b->step(1050);
  CHECK(passive.limits == Pair{kTopLevel - 1, kTopLevel - 1} && b->lease.active(b->nowMs));
  const auto cut = b->step(1150);
  // The ladder cut (Cluster.h: 125 - marginC) floors both clusters; the halt needs the stock 125.0 C (margin 0).
  CHECK(cut.caps == kFloor && !cut.protection.criticalPending && cut.protection.after == State::passive && !b->lease.active(b->nowMs));
  CHECK(!b->lease.set(1, b->nowMs));
  CHECK(b->board.rounds == 1);
}

[[gnu::noinline]] static void shutdownAndHysteresis()
{
  auto bStorage = std::make_unique<Bench>();
  auto &b = *bStorage;
  // One non-CPU zone decides shutdown and, once critical, forces both CPU domains to their floors.
  const auto gpu = [&](int32_t deci) {
    b.die.publish(400, b.nowMs);
    b.die.sensor[2][8].status = kStatusValid | encodeThreshold(deci);
    return b.tick();
  };
  CHECK(gpu(1249).protection.after == State::warm && !b.halts);
  const auto holdShortOfTrip = [&] {
    for (unsigned i = 0; i < 1000 / kTickMs; ++i) {
      const auto r = gpu(1250);
      CHECK(r.protection.criticalPending && r.protection.after == State::warm && r.caps == kTop && !b.halts);
    }
  };
  holdShortOfTrip();
  CHECK(!gpu(1249).protection.criticalPending && !b.halts);
  holdShortOfTrip();
  b.die.publish(400, b.nowMs);
  b.die.sensor[2][8].status = 0;
  const auto missing = b.tick();
  CHECK(missing.protection.incomplete && !missing.protection.criticalPending && missing.protection.after == State::warm);
  CHECK(!b.halts);
  holdShortOfTrip();
  const auto trip = gpu(1250);
  CHECK(trip.protection.after == State::critical && !trip.protection.criticalPending && trip.caps == kFloor && b.halts == 1);
  CHECK(trip.protection.controller == 2 && trip.protection.sensor == 8 && trip.protection.deci == 1250);
  for (int32_t t = 1249; t >= 1200; --t) {
    const auto r = gpu(t);
    CHECK(r.protection.after == State::critical && r.protection.gpuLimited() && r.caps == kFloor && b.halts == 1);
  }
  const auto blind = b.tick();  // Every TSENS capture is now stale.
  CHECK(blind.protection.incomplete && blind.protection.after == State::critical && blind.caps == kFloor);
  CHECK(gpu(1199).protection.after == State::warm && b.halts == 1);
  CHECK(!gpu(1000).protection.gpuLimited());
  const auto cool = gpu(999);
  CHECK(!cool.protection.gpuLimited() && cool.caps == kFloor && b.halts == 1);
}

// The production halt config (start(): margin 0): every controller halts at its stock critical (125.0 C) while the CPU ladder's
// cut stays 125 - marginC (Cluster.h; marginC 10 -> 115.0 C). The halt request fires exactly once, at the stock critical.
[[gnu::noinline]] static void productionCriticalMargin()
{
  auto bStorage = std::make_unique<Bench>();
  auto &b = *bStorage;
  PolicyConfig pc;
  pc.criticalMarginDeci = 0;
  b.policy = Policy(pc);
  // One CPU sensor of each controller halts at the stock critical; the GPU die keeps its stock value (the C2c exemption unchanged).
  CHECK(b.policy.criticalDeci(0, 1) == 1250 && b.policy.criticalDeci(1, 1) == 1250 && b.policy.criticalDeci(3, 0) == 1250);
  for (unsigned s = 1; s <= 8; ++s) CHECK(b.policy.criticalDeci(2, s) == 1250);
  // One CPU sensor per cluster at 124.9 C for the full streak window (1 s at the 5 ms tick): no critical, no pending, no halt.
  for (unsigned i = 0; i < 1000 / kTickMs; ++i) {
    b.die.publish(400, b.nowMs);
    b.die.sensor[0][1].status = kStatusValid | encodeThreshold(1249);
    b.die.sensor[1][1].status = kStatusValid | encodeThreshold(1249);
    const auto r = b.tick();
    CHECK(!r.protection.criticalPending && r.protection.after != State::critical && !b.halts);
  }
  // The ladder cut is still critical - marginC: 115.0 C floors both clusters, the halt does not follow.
  b.die.publish(400, b.nowMs);
  b.die.sensor[0][1].status = kStatusValid | encodeThreshold(1150);
  b.die.sensor[1][1].status = kStatusValid | encodeThreshold(1150);
  const auto cut = b.tick();
  // cpu-* zones are skipped at the passive level (the GPU ceiling never answers a CPU trip): the state stays warm while the
  // CPU ladder's own cut floors both clusters.
  CHECK(cut.caps == kFloor && !cut.protection.criticalPending && cut.protection.after == State::warm && !b.halts);
  // 125.0 C: critical after the streak/pending rule; the halt request fires exactly once.
  for (unsigned i = 0; i < 1000 / kTickMs; ++i) {
    const auto r = b.step(1250);
    CHECK(r.protection.criticalPending && r.protection.after != State::critical && !b.halts);
  }
  const auto trip = b.step(1250);
  CHECK(trip.protection.after == State::critical && trip.protection.controller == 0 && trip.protection.sensor == 0 &&
        trip.protection.deci == 1250 && b.halts == 1);
  // Hysteresis holds critical below the stock critical; no second halt request.
  for (int32_t t = 1249; t >= 1200; --t) {
    const auto r = b.step(t);
    CHECK(r.protection.after == State::critical && b.halts == 1);
  }
}

[[gnu::noinline]] static void dieFaults()
{
  enum class Fault { nan, busSentinel, temperatureSentinel, stuckCapture, futureCapture };
  for (unsigned c = 0; c <= kControllers; ++c) {
    const bool all = c == kControllers;
    for (unsigned s = 0; s < (all ? 1u : kMap[c].count); ++s) {
      for (const auto fault : {Fault::nan, Fault::busSentinel, Fault::temperatureSentinel, Fault::stuckCapture, Fault::futureCapture}) {
        auto bStorage = std::make_unique<Bench>();
        auto &b = *bStorage;
        CHECK(b.step(1050).protection.after == State::passive);
        const auto inject = [&](DieFeed::Sample &sample, unsigned i) {
          switch (fault) {
            case Fault::nan: {
              const double value = std::numeric_limits<double>::quiet_NaN();
              // A nonfinite host input maps to a cleared VALID bit at the integer sensor boundary.
              sample.status = value >= -400 && value <= 1500 ? kStatusValid | encodeThreshold(int32_t(value)) : 0u;
              break;
            }
            case Fault::busSentinel: sample.status = UINT32_MAX; break;
            case Fault::temperatureSentinel: sample.status = kStatusValid | encodeThreshold(-2048); break;
            case Fault::stuckCapture:
              sample = {kStatusValid | 1050u, sample.atMs - uint64_t(i + 1) * kTickMs};
              break;
            case Fault::futureCapture: sample.atMs += kTickMs; break;
          }
        };
        for (unsigned i = 0; i <= kStalePolls; ++i) {
          b.die.publish(400, b.nowMs);
          if (all) {
            for (auto &controller : b.die.sensor)
              for (auto &sample : controller) inject(sample, i);
          } else {
            inject(b.die.sensor[c][s], i);
          }
          const auto r = b.tick();
          CHECK(r.protection.incomplete && r.protection.gpuLimited() && r.protection.after == State::passive);
          CHECK(!r.protection.criticalPending && !b.halts);
          for (unsigned d = 0; d < 2; ++d) {
            const bool affected = all || (c == d && s >= kMap[d].cpuFirst && s <= kMap[d].cpuLast);
            // Unaffected cluster sees a valid falling 105 -> 40 C reading under release and clears to top immediately.
            CHECK(r.caps[d] == (affected ? kFloor[d] : kTop[d]));
          }
        }
        CHECK(!b.monitor.usable(all ? 0 : c, s));
        const auto recovered = b.step(400);
        CHECK(!recovered.protection.incomplete && !recovered.protection.gpuLimited());
        for (unsigned d = 0; d < 2; ++d) {
          const bool affected = all || (c == d && s >= kMap[d].cpuFirst && s <= kMap[d].cpuLast);
          if (affected) CHECK(recovered.caps[d] == kFloor[d]);
        }
      }
    }
  }
  auto bStorage = std::make_unique<Bench>();
  auto &b = *bStorage;
  CHECK(b.step(-1).protection.deci == -1 && b.monitor.allFresh());  // -0.1 C is a legitimate reading.
  CHECK(!b.step(400).protection.gpuLimited());
  b.die.publish(400, b.nowMs);
  b.die.sensor[1][kMap[1].cpuFirst].status = UINT32_MAX;
  const auto coldFault = b.tick();
  CHECK(coldFault.protection.after == State::normal && coldFault.protection.gpuLimited());
  CHECK(coldFault.caps == Pair{kTop[0], kFloor[1]});
}

[[gnu::noinline]] static void adcFaults()
{
  enum class Fault { nan, minSentinel, maxSentinel, frozen, zeroStamp, futureStamp, missing };
  uint32_t skinChannels = 0;
  for (const char *name : perf::kSkinChannel) skinChannels |= 1u << adc::channelIndex(name);
  for (unsigned input = 0; input <= adc::kChannelCount; ++input) {
    const bool all = input == adc::kChannelCount;
    const bool affectsSkin = all || (skinChannels & (1u << input));
    for (const auto fault : {Fault::nan, Fault::minSentinel, Fault::maxSentinel, Fault::frozen,
                             Fault::zeroStamp, Fault::futureStamp, Fault::missing}) {
      auto bStorage = std::make_unique<Bench>();
      auto &b = *bStorage;
      const Modes automatic{0, false, true};
      b.publishBoard(45000);  // 44.035 C virtual skin: 1555.2 / 1017.6 MHz bands
      CHECK(b.step(400, automatic).caps == Pair{1555200, 1017600});
      const uint64_t lastGoodUs = b.nowUs() - 15000000;  // Three 5 s periods before the first read.
      for (unsigned i = 0; i < 16; ++i) {
        for (unsigned ch = 0; ch < adc::kChannelCount; ++ch) {
          if (!all && ch != input) continue;
          const uint32_t bit = 1u << ch;
          switch (fault) {
            case Fault::nan: {
              const double value = std::numeric_limits<double>::quiet_NaN();
              if (value >= adc::kMinMilliC && value <= adc::kMaxMilliC) b.board.milliC[ch] = int32_t(value);
              else b.board.validMask &= ~bit;
              break;
            }
            case Fault::minSentinel: b.board.milliC[ch] = INT32_MIN; break;
            case Fault::maxSentinel: b.board.milliC[ch] = INT32_MAX; break;
            case Fault::frozen: b.board.atUs[ch] = lastGoodUs; break;
            case Fault::zeroStamp: b.board.atUs[ch] = 0; break;
            case Fault::futureStamp: b.board.atUs[ch] = b.nowUs() + 1; break;
            case Fault::missing: b.board.validMask &= ~bit; break;
          }
        }
        const auto r = b.step(400, automatic);
        const bool valid = !affectsSkin || (fault == Fault::frozen && i == 0);
        CHECK(bool(r.skin.valid) == valid && r.caps == (valid ? Pair{1555200, 1017600} : kSkinFault));
        CHECK(b.skinBand[0].step(perf::Scene::normal) == 6 && b.skinBand[1].step(perf::Scene::normal) == 6);
      }
      b.publishBoard(43000);  // 42.149 C: below the trigger, still inside cluster 1's hold band
      CHECK(b.step(400, automatic).caps == Pair{1555200, 1017600});
      b.publishBoard(42800);  // 41.960 C: below the 42 C clear point
      CHECK(b.step(400, automatic).caps == Pair{1555200, 1401600});
    }
  }
}

static Modes packet(unsigned id)
{
  return {id % 3u, bool(id / 3 % 2), bool(id / 6)};
}

[[gnu::noinline]] static void energyAndPowerTransitions()
{
  for (const bool base : {false, true}) {
    for (const bool lpmOnly : {false, true}) {
      auto bStorage = std::make_unique<Bench>(base, lpmOnly);
      auto &b = *bStorage;
      auto reversedStorage = std::make_unique<Bench>(base, lpmOnly);
      auto &reversed = *reversedStorage;
      const auto verify = [&](Bench &model, unsigned id, int32_t deci, unsigned limit, bool fault) {
        const Modes modes = packet(id);
        const bool low = modes.energy == 1 || modes.lpm;
        const bool high = modes.energy == 2 && !low;
        const Profile expected = low ? Profile::saver : high ? Profile::performance : lpmOnly ? Profile::balanced : Profile::bySource;
        const auto before = model.profile;
        if (model.ticks % (kAdcPeriodMs / kTickMs) == 0) model.publishBoard(30000);
        if (fault) model.board.validMask = 0;
        const auto r = model.step(deci, modes);
        CHECK(r.profile == expected && r.profileWrites == unsigned(before != expected));
        const Pair profileCaps = low || (!high && !modes.ac && !lpmOnly) ? kSaver : high ? kTop : Pair{2745600, 3072000};
        CHECK(r.limits == Pair{limit, limit} && bool(r.skin.valid) == !fault);
        for (unsigned d = 0; d < 2; ++d) {
          const uint32_t cap = std::min({profileCaps[d], base ? kBase[d] : kTop[d], kLevels[d][limit],
                                         fault ? kSkinFault[d] : kTop[d]});
          CHECK(r.caps[d] == cap);
        }
        return r.caps;
      };
      for (unsigned i = 0; i < 2400; ++i) {
        const unsigned id = (i * 5 + i / 12) % 12;  // Each block visits all combinations of Energy Mode, LPM and source.
        const bool hot = i >= 1200;
        const unsigned step = hot ? std::min(1u + (i - 1200u), kTopLevel) : 0u;
        const int32_t deci = hot ? 950 + int32_t(step - 1) : 400;  // rising 95.0..96.4 C steps down to 0, then holds at 96.4 C
        const unsigned limit = kTopLevel - step;
        verify(b, id, deci, limit, false);
        verify(reversed, 11 - id, deci, limit, false);
      }
      for (unsigned i = 0; i < 12; ++i) verify(b, i, 964, 0, true);
      b.publishBoard(30000);
      // Falling through the band steps up one level per poll across every intermediate limit; falling under release clears.
      for (unsigned step = 1; step <= kTopLevel; ++step) {
        const int32_t deci = 949 - int32_t(step);
        const auto cap = verify(b, 8, deci, step, false);
        CHECK(cap == verify(reversed, 8, deci, step, false));
      }
      for (unsigned i = 0; i < 12; ++i) CHECK(verify(b, i, 400, kTopLevel, false) == verify(reversed, i, 400, kTopLevel, false));
      for (unsigned i = 0; i < 12; ++i) verify(b, i, 400, kTopLevel, true);
      const auto blind = b.tick();  // Leave both feeds in fault on the next tick.
      CHECK(blind.protection.incomplete && !blind.skin.valid && blind.caps == kFloor);
    }
  }
}

[[gnu::noinline]] static void energyAcrossSkinBands()
{
  constexpr unsigned automatic = 0, low = 1, high = 2;
  constexpr Profile profiles[] = {Profile::balanced, Profile::saver, Profile::performance};
  constexpr unsigned transitions[] = {automatic, low, high, automatic, high, low, automatic};
  for (const bool ac : {false, true}) {
    auto bStorage = std::make_unique<Bench>(false, true);
    auto &b = *bStorage;  // Daily profile rule, on both power sources.
    const auto check = [&](unsigned mode, Pair caps, bool fresh = true) __attribute__((noinline)) {
      const auto r = b.step(400, {mode, false, ac});
      CHECK(r.profile == profiles[mode] && r.caps == caps);
      CHECK(bool(r.skin.valid) == fresh && r.limits == Pair{kTopLevel, kTopLevel});
      return r.skin.milliC;
    };
    const auto publishSkin = [&](int32_t milliC) {
      // Equal thermistor values give floor(943 * reading / 1000) + 1600 mC.
      b.publishBoard(((milliC - 1600) * 1000 + 942) / 943);
    };
    const auto cycle = [&](const Pair (&caps)[3], int32_t milliC) __attribute__((noinline)) {
      publishSkin(milliC);
      for (const unsigned mode : transitions) CHECK(check(mode, caps[mode]) == milliC);
    };
    const auto checkBands = [&]() __attribute__((noinline)) {
      static constexpr Pair coolCaps[] = {{2745600, 3072000}, kSaver, kTop};
      cycle(coolCaps, 32000);
      static constexpr Pair warmCaps[] = {{2400000, 1958400}, kSaver, kTop};
      cycle(warmCaps, 37000);
      publishSkin(35000);
      check(low, kSaver);
      CHECK(check(automatic, {2400000, 1958400}) == 35000);  // Same scene retains the 37 C step.
      publishSkin(34999);
      CHECK(check(automatic, {2745600, 2649600}) == 34999);

      static constexpr Pair faultCaps[] = {kSkinFault, kSkinFault, kSkinFault};
      cycle(faultCaps, 51000);
      check(high, kSkinFault);
      publishSkin(50000);
      CHECK(check(high, kSkinFault) == 50000);  // Equality at the High Power clear point still holds.
      publishSkin(49999);
      CHECK(check(high, kTop) == 49999);
      publishSkin(51000);
      check(high, kSkinFault);
      publishSkin(50000);
      check(automatic, kSkinFault);
      CHECK(check(high, kSkinFault) == 50000);  // Re-entering the scene keeps its clear point.
      CHECK(!b.step(400, {high, false, ac}).skinBoostAllowed);
      publishSkin(49999);
      CHECK(b.step(400, {high, false, ac}).skinBoostAllowed);

    };
    checkBands();
    publishSkin(32000);
    b.nowMs += 3 * kAdcPeriodMs;
    CHECK(check(high, kTop) == 32000);  // The final fresh millisecond.
    for (const unsigned mode : transitions) check(mode, kSkinFault, false);
    publishSkin(32000);
    CHECK(check(high, kTop) == 32000);
  }
}

[[gnu::noinline]] static void modeFaultMatrix()
{
  enum class DieFault { none, cpuTimeout, gpuTimeout, allTimeout, implausible };
  enum class BoardFault { none, timeout, disabled, implausible, stopped };
  constexpr Profile profiles[] = {Profile::balanced, Profile::saver, Profile::performance};
  for (const bool ac : {false, true})
    for (unsigned from = 0; from < 3; ++from)
      for (unsigned to = 0; to < 3; ++to)
        for (const int32_t dieDeci : {400, 850, 950, 1050, 1250})
          for (const int32_t skinMilli : {32000, 37000, 51000})
            for (const auto dieFault : {DieFault::none, DieFault::cpuTimeout, DieFault::gpuTimeout,
                                       DieFault::allTimeout, DieFault::implausible})
              for (const auto boardFault : {BoardFault::none, BoardFault::timeout, BoardFault::disabled,
                                           BoardFault::implausible, BoardFault::stopped}) {
                auto bStorage = std::make_unique<Bench>(false, true);
                auto &b = *bStorage;
                CHECK(b.step(400, {from, false, !ac}).profile == profiles[from]);
                b.publishBoard(((skinMilli - 1600) * 1000 + 942) / 943);
                const unsigned quiet = unsigned(adc::channelIndex("quiet"));
                switch (boardFault) {
                  case BoardFault::none: break;
                  case BoardFault::timeout: b.nowMs += adc::kFreshPeriods * kAdcPeriodMs + 1; break;
                  case BoardFault::disabled: b.board.disabledMask |= 1u << quiet; break;
                  case BoardFault::implausible: b.board.milliC[quiet] = adc::kMaxMilliC + 1; break;
                  case BoardFault::stopped: b.board.state = PIANO_BOARD_TEMPS_STOPPED; break;
                }
                b.die.publish(dieDeci, b.nowMs);
                switch (dieFault) {
                  case DieFault::none: break;
                  case DieFault::cpuTimeout: b.die.sensor[0][1].status = 0; break;
                  case DieFault::gpuTimeout: b.die.sensor[2][1].status = 0; break;
                  case DieFault::allTimeout: b.die.publish(dieDeci, b.nowMs - 1); break;
                  case DieFault::implausible: b.die.sensor[1][1].status = kStatusValid | encodeThreshold(1501); break;
                }
                const auto r = b.tick({to, false, ac});
                CHECK(r.profile == profiles[to] && r.profileWrites == unsigned(from != to));
                CHECK(r.protection.gpuLimited() == (dieDeci >= 1050 || dieFault != DieFault::none));
                CHECK(r.protection.criticalPending == (dieDeci == 1250 && dieFault != DieFault::allTimeout));
                CHECK(!b.halts);
                CHECK(bool(r.skin.valid) == (boardFault == BoardFault::none));
                const Pair skinCap = boardFault != BoardFault::none || skinMilli == 51000 ? kSkinFault
                                   : to == 2 ? kTop : skinMilli == 37000 ? Pair{2400000, 1958400} : Pair{2745600, 3072000};
                for (unsigned d = 0; d < 2; ++d) {
                  const bool clusterFault = dieFault == DieFault::allTimeout || (d == 0 && dieFault == DieFault::cpuTimeout) ||
                                            (d == 1 && dieFault == DieFault::implausible);
                  const unsigned limit = clusterFault || dieDeci == 1250 ? 0 : dieDeci >= 950 ? kTopLevel - 1 : kTopLevel;
                  CHECK(r.limits[d] == limit);
                  CHECK(r.caps[d] == std::min({skinCap[d], kLevels[d][limit], to == 1 ? kSaver[d] : kTop[d]}));
                }
              }
}

[[gnu::noinline]] static void simultaneousTripAndModeChange()
{
  for (const bool ac : {false, true})
    for (const bool stillHot : {false, true}) {
      auto bStorage = std::make_unique<Bench>(false, true);
      auto &b = *bStorage;
      // Expire the last ADC round exactly on the critical confirmation and Energy Mode change.
      for (auto &at : b.board.atUs) at -= uint64_t(adc::kFreshPeriods * kAdcPeriodMs - 1000 + 1) * 1000;
      const auto step = [&](unsigned mode, bool timeout) {
        b.die.publish(400, b.nowMs);
        b.die.sensor[2][1].status = timeout ? 0 : kStatusValid | encodeThreshold(1250);
        b.die.sensor[2][2].status = stillHot ? kStatusValid | encodeThreshold(1250) : kStatusValid | encodeThreshold(400);
        return b.tick({mode, false, ac});
      };
      for (unsigned i = 0; i < 1000 / kTickMs; ++i) {
        const auto pending = step(1, false);
        CHECK(pending.protection.criticalPending && pending.skin.valid && !b.halts);
      }
      const auto trip = step(2, true);
      CHECK(trip.profile == Profile::performance && trip.protection.gpuLimited() && trip.protection.incomplete);
      CHECK(!trip.skin.valid && !trip.skinBoostAllowed);
      CHECK(trip.caps == (stillHot ? kFloor : kSkinFault));
      CHECK(b.halts == unsigned(stillHot));
    }
}

[[gnu::noinline]] static void scalingBoundaries()
{
  for (const uint32_t mhz : {0u, 300u, 1785u, 1958u, 2400u, 2438u, 3532u, 4320u, 5000u}) {
    const uint64_t expected = mhz ? (uint64_t(mhz) + 1) * 1000 - 1 : 0;
    CHECK(capKhz(mhz) == expected);
  }
  for (const auto &table : kLevels)
    for (const uint32_t khz : table)
      for (uint32_t busy = 0; busy <= 1000; ++busy)
        CHECK(perf::workKhz(busy, khz) == uint64_t(khz) * busy / 1000);

  auto bStorage = std::make_unique<Bench>();
  auto &b = *bStorage;
  for (unsigned mask = 0; mask <= perf::kSkinMask; ++mask) {
    b.publishBoard(0);
    int64_t expected = 0;
    constexpr int weights[] = {500, 131, -9, 89, 232};
    for (unsigned i = 0; i < perf::kSkinInputs; ++i) {
      const int32_t milli = mask & (1u << i) ? 125000 : -40000;
      b.board.milliC[adc::channelIndex(perf::kSkinChannel[i])] = milli;
      expected += int64_t(milli) * weights[i];
    }
    const auto r = b.step(mask & 1 ? -400 : 1500);
    CHECK(r.skin.valid && r.skin.milliC == expected / 1000 + 1600);
  }
}

// The CPU/GPU split (docs/drivers/thermal.md): cpu-* zones are skipped at the passive level, so a CPU-zone trip steps only its
// cluster's ladder and the state stays below passive; gpuss-* is skipped there too (the GPU guard's own path owns the die).
// Critical still parks on every zone; skin and battery unchanged.
[[gnu::noinline]] static void cpuTripGpuCap()
{
  // 1. cpu-1-1-1 at its 105 C trip with gpuss at 59-80 C and skin at 34 C: the state stays below passive (never PASSIVE),
  //    the GPU is not limited and cluster 1's ladder steps down.
  {
    auto bStorage = std::make_unique<Bench>();
    auto &b = *bStorage;
    b.publishBoard(34000);
    b.die.publish(700, b.nowMs);                                                      // every zone at 70.0 C, inside gpuss's 59-80
    const auto base = b.tick();
    CHECK(base.protection.after == State::normal && !base.protection.gpuLimited());
    CHECK(base.limits == Pair{kTopLevel, kTopLevel});
    b.die.publish(700, b.nowMs);                                                     // resync the capture timestamp to now
    b.die.sensor[1][kMap[1].cpuFirst].status = kStatusValid | encodeThreshold(1050);   // cpu-1-1-1 at its stock passive trip
    const auto r = b.tick();
    CHECK(r.protection.after == State::warm && r.protection.after < State::passive);   // published as warm, never PASSIVE
    CHECK(r.protection.deci == 1050 && !r.protection.gpuLimited());
    CHECK(strcmp(stateName(r.protection.after), "PASSIVE") != 0);
    CHECK(b.cpu[1].limit() < kTopLevel);                           // cluster 1 stepped down
    CHECK(!b.halts);
  }
  // 2. gpuss0 at its passive trip: no ceiling from the policy (gpuss is skipped at the passive level; PianoA830's stepped path
  //    guards the die), and the global state stays warm.
  {
    auto bStorage = std::make_unique<Bench>();
    auto &b = *bStorage;
    b.die.publish(450, b.nowMs);
    b.die.sensor[2][1].status = kStatusValid | encodeThreshold(1050);   // gpuss0 at its stock passive trip
    const auto r = b.tick();
    CHECK(!r.protection.gpuLimited());
    CHECK(r.protection.after == State::warm && !r.protection.criticalPending);
    CHECK(!b.halts);
  }
  // 2b. A non-CPU, non-GPU zone (ddr) at its passive trip: the state is passive and the GPU is limited, as before the split.
  {
    auto bStorage = std::make_unique<Bench>();
    auto &b = *bStorage;
    b.die.publish(450, b.nowMs);
    b.die.sensor[3][8].status = kStatusValid | encodeThreshold(1050);   // ddr at its default 105.0 C trip
    const auto r = b.tick();
    CHECK(r.protection.after == State::passive && r.protection.deci == 1050);
    CHECK(r.protection.gpuLimited());
    CHECK(!b.halts);
  }
  // 3. An incomplete poll (a CPU sensor stops reporting): the fail-safe caps the GPU.
  {
    auto bStorage = std::make_unique<Bench>();
    auto &b = *bStorage;
    b.die.publish(450, b.nowMs);
    b.die.sensor[1][kMap[1].cpuFirst].status = 0;   // no VALID word
    const auto r = b.tick();
    CHECK(r.protection.incomplete && r.protection.gpuLimited());
    CHECK(!b.halts);
  }
  // 4. Skin band and battery limits: unchanged by the split, and independent of gpuLimited() (which stays false here).
  {
    auto bStorage = std::make_unique<Bench>();
    auto &b = *bStorage;
    b.publishBoard(30000);
    const auto ac = b.step(450, {0, false, true});     // Balanced on AC
    const auto battery = b.step(450, {0, false, false});   // Balanced on battery: the strict Power Saver ceiling
    CHECK(ac.caps == Pair{2745600, 3072000});
    CHECK(battery.caps == kSaver);
    CHECK(!ac.protection.gpuLimited() && !battery.protection.gpuLimited());
    b.board.state = PIANO_BOARD_TEMPS_STOPPED;
    const auto fault = b.step(450, {2, false, true});   // a stopped board: the skin-band cap
    CHECK(fault.caps == kSkinFault);
    CHECK(!fault.protection.gpuLimited());
  }
  // 5. A critical trip on a CPU zone keeps every action: the state is critical, both domains go to their floors and the halt fires.
  {
    auto bStorage = std::make_unique<Bench>();
    auto &b = *bStorage;
    Reading last{};
    for (unsigned i = 0; i < 1000 / kTickMs + 5; ++i) {   // hold past criticalHoldMs (re-publish keeps the capture fresh)
      b.die.publish(450, b.nowMs);
      b.die.sensor[1][kMap[1].cpuFirst].status = kStatusValid | encodeThreshold(1250);   // cpu-1 at its stock critical (125.0 C; the halt margin is 0 since 12-16)
      last = b.tick();
    }
    CHECK(last.protection.after == State::critical && !last.protection.criticalPending);
    CHECK(last.caps == kFloor && b.halts == 1);
  }
}

int main()
{
  cpuTripGpuCap();
  rampAndCooldown();
  hot105LeaseCut();
  shutdownAndHysteresis();
  productionCriticalMargin();
  dieFaults();
  adcFaults();
  energyAndPowerTransitions();
  energyAcrossSkinBands();
  modeFaultMatrix();
  simultaneousTripAndModeChange();
  scalingBoundaries();
  std::puts("thermal_shutdown_stress_host: ramp, shutdown, stock-critical halt, sensor faults, Energy Mode and scaling passed");
}
