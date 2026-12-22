// SPDX-License-Identifier: GPL-2.0-or-later
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fsanitize=float-cast-overflow -fno-sanitize-recover=all -I../../include -I../../PianoA830/adreno830/platform/sm8750 thermal_cpu_lpm_model_host.cpp -o /tmp/thermal_cpu_lpm_model_host && /tmp/thermal_cpu_lpm_model_host
// Offline B13 coverage of Energy Mode, skin envelopes and CPU sensor faults.
// Hardware qualification of any unverified high-OPP thermal profile remains HOLD.

#include "../BoardTemps.h"
#include "../Cluster.h"
#include "../../PianoA830/adreno830/A830R3bThermal.h"
#include "../../PianoPolicy/Policy.h"
#include "../../include/PianoDarkIdle.h"

#include <memory>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <limits>

using namespace pianothermal;

#define CHECK(...) do { if (!(__VA_ARGS__)) { \
  std::fprintf(stderr, "%s:%d: %s: %s\n", __FILE__, __LINE__, __func__, #__VA_ARGS__); \
  std::exit(1); \
} } while (0)

using Frequencies = std::array<uint32_t, 2>;
using DieReadings = std::array<ThermalInput, 2>;
constexpr Frequencies kNext{2745600, 2649600};
constexpr Frequencies kSaver{1785600, 1958400}, kSkinFault{748800, 1017600}, kMinimum{384000, 1017600};
constexpr uint32_t kLevels[2][16] = {
    {384000, 556800, 748800, 960000, 1152000, 1363200, 1555200, 1785600, 1996800, 2227200, 2400000, 2745600,
     2918400, 3072000, 3321600, 3532800},
    {1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600, 2841600, 3072000, 3283200,
     3513600, 3801600, 4089600, 4204800, 4320000},
};
constexpr unsigned kSustained[] = {15, 13};
constexpr PowerSource kAc = PowerSource::external;
constexpr ClusterTrips kTrips{900, 850};
constexpr uint64_t kBoardAtUs = 1000000;

struct EnergyRoute {
  pianopolicy::Config config = {.act = true, .lpmOnly = true};
  pianopolicy::Engine engine{config};
  pianopolicy::Inputs inputs = {.power = pianopolicy::Power::external, .thermalProfiles = kProfileMax};
  Profile profile = Profile::bySource;
  unsigned changes = 0;

  void notifications(bool lpm, bool hpm)
  {
    inputs.lpm = lpm;
    inputs.hpm = hpm;
    const auto actions = engine.step(inputs, changes);
    for (unsigned i = 0; i < actions.n; ++i) {
      const auto &action = actions.a[i];
      if (action.kind != pianopolicy::Kind::thermalProfile) continue;
      CHECK(profileValid(action.value));
      profile = Profile(action.value);
      engine.profileDone(action.value, pianopolicy::Result::taken);
      ++changes;
    }
  }

  void powermode(unsigned value) { notifications(value == 1, value == 2); }
};

// TSENS is integer on the wire. Reject invalid synthetic input before converting to its register format.
static bool inRange(double value, int32_t min, int32_t max)
{
  return value >= min && value <= max;
}

struct DieRegisters {
  Monitor monitor;
  uint32_t words[kControllers][kMaxSensors]{};
  bool mapped[kControllers] = {true, true, true, true};
  uint64_t captureId[2]{};

  DieRegisters() { all(600); }

  static uint32_t word(int32_t deci) { return kStatusValid | encodeThreshold(deci); }

  void all(int32_t deci)
  {
    for (auto &controller : words)
      for (auto &status : controller) status = word(deci);
  }

  // The host feed can identify replay by capture ID. Equal temperatures with new IDs are normal.
  void capture(unsigned domain, double deci, uint64_t id)
  {
    const bool fresh = id > captureId[domain] && inRange(deci, kPlausibleMinDeci, kPlausibleMaxDeci);
    words[domain][kMap[domain].cpuFirst] = fresh ? word(int32_t(deci)) : 0;
    captureId[domain] = id;
  }

  [[gnu::noinline]] DieReadings poll()
  {
    monitor.poll({
        this,
        [](void *ctx, unsigned c, uint32_t reg) { return static_cast<DieRegisters *>(ctx)->words[c][(reg - kTmStatus) / 4]; },
        [](void *ctx, unsigned c) { return static_cast<DieRegisters *>(ctx)->mapped[c]; },
    });
    return {clusterThermal(monitor, 0, kTrips, false), clusterThermal(monitor, 1, kTrips, false)};
  }
};

[[gnu::noinline]] static adc::Snapshot boardSnapshot(int32_t milliC = 30000)
{
  adc::Snapshot snapshot;
  snapshot.state = PIANO_BOARD_TEMPS_RUNNING;
  snapshot.rounds = 1;
  snapshot.periodMs = 5000;
  for (unsigned i = 0; i < adc::kChannelCount; ++i) {
    snapshot.milliC[i] = milliC;
    snapshot.atUs[i] = kBoardAtUs;
    snapshot.validMask |= 1u << i;
  }
  return snapshot;
}

[[gnu::noinline]] static piano_skin_temps boardSkin(const adc::Snapshot &snapshot, uint64_t nowUs = kBoardAtUs,
                                 uint32_t freshPeriods = adc::kFreshPeriods)
{
  piano_skin_temps skin{};
  skin.version = PIANO_SKIN_TEMPS_VERSION;
  CHECK(adc::fillSkinTemps(snapshot, nowUs, &skin, freshPeriods));
  return skin;
}

struct CpuLadder {
  Governor governor[2];
  perf::SkinCap skinCap[2];
  perf::Scene scene = perf::Scene::normal;
  Frequencies skinKhz{};

  CpuLadder()
  {
    for (unsigned d = 0; d < 2; ++d) {
      GovernorConfig config;
      config.batteryKhz = capKhz(d ? 1958 : 1785);
      config.externalKhz = capKhz(d ? 4320 : 3532);
      governor[d].init(CpuMode::govern, config, kLevels[d], std::size(kLevels[d]), kSustained[d], 0);
    }
  }

  // Full-OPP skin scenes without simulated load bursts.
  [[gnu::noinline]] void skin(Profile profile, const piano_skin_temps &sample)
  {
    const auto nextScene = perf::sceneFor(profile == Profile::performance);
    const auto table = perf::sceneTable(nextScene);
    for (unsigned d = 0; d < 2; ++d) {
      if (scene != nextScene) skinCap[d].reset();
      skinKhz[d] = skinCap[d].update(table.steps[d], table.count[d], sample.virtual_valid, sample.virtual_milli_c);
      const uint32_t cap = skinKhz[d] ? skinKhz[d] : kLevels[d][15];
      governor[d].setRuntimeCaps(false, 0, cap, true);
    }
    scene = nextScene;
  }

  [[gnu::noinline]] void thermal(const DieReadings &die, uint64_t now)
  {
    for (unsigned d = 0; d < 2; ++d) governor[d].thermal(die[d], now);
  }

  Frequencies ceilings(PowerSource power) const
  {
    return {governor[0].khz(governor[0].ceiling(power)), governor[1].khz(governor[1].ceiling(power))};
  }
};

[[gnu::noinline]] static void energyModes()
{
  auto routeStorage = std::make_unique<EnergyRoute>();
  auto &route = *routeStorage;
  auto cpuStorage = std::make_unique<CpuLadder>();
  auto &cpu = *cpuStorage;
  auto dieStorage = std::make_unique<DieRegisters>();
  auto &die = *dieStorage;
  const auto skinStorage = std::unique_ptr<piano_skin_temps>(new piano_skin_temps(boardSkin(boardSnapshot(40000))));
  const auto &skin = *skinStorage;  // virtual skin 39.32 C
  const auto mode = [&](unsigned value) {
    route.powermode(value);
    cpu.skin(route.profile, skin);
    return cpu.ceilings(profilePower(kAc, route.profile));
  };
  CHECK(mode(0) == Frequencies{1996800, 1958400} && route.profile == Profile::balanced && !route.inputs.lpm);
  CHECK(mode(1) == kSaver && route.profile == Profile::saver && route.inputs.lpm);
  CHECK(mode(2) == Frequencies{3532800, 4320000} && route.profile == Profile::performance && !route.inputs.lpm);
  CHECK(cpu.scene == perf::Scene::nolimits && route.changes == 3);
  const auto darkLoadTick = [&] { return pianodark::cpuTickMs(5, true, !responsiveCpuLoad(route.profile, false)); };
  CHECK(darkLoadTick() == 5);

  for (auto &g : cpu.governor) g.setBoostFloor(4320000);
  die.all(900);
  cpu.thermal(die.poll(), 100);
  CHECK(cpu.ceilings(kAc) == Frequencies{3321600, 4204800});
  CHECK(cpu.governor[1].khz(cpu.governor[1].enforce(kAc)) == 4204800);
  CHECK(mode(2) == Frequencies{3321600, 4204800} && route.changes == 3);

  route.notifications(true, true);  // powerd notification overlap during a mode change
  cpu.skin(route.profile, skin);
  CHECK(route.profile == Profile::saver && cpu.scene == perf::Scene::normal);
  CHECK(darkLoadTick() == 250);
  CHECK(cpu.ceilings(profilePower(kAc, route.profile)) == kSaver);
  CHECK(mode(0) == Frequencies{1996800, 1958400} && !route.inputs.lpm);
  CHECK(mode(2) == Frequencies{3321600, 4204800});  // routing never resets the thermal limit
  die.all(1150);
  cpu.thermal(die.poll(), 110);
  CHECK(cpu.ceilings(kAc) == kMinimum);
}

[[gnu::noinline]] static void skinBands()
{
  const auto gpuStorage = std::unique_ptr<A830R3bThermal>(new A830R3bThermal{});
  auto &gpu = *gpuStorage;
  const auto skinStorage = std::unique_ptr<piano_skin_temps>(new piano_skin_temps(boardSkin(boardSnapshot())));
  auto &skin = *skinStorage;
  // Drive the real GPU guard with precise boundaries at its virtual-skin input.
  const auto capAt = [&](int32_t milliC) {
    skin.virtual_milli_c = milliC;
    gpu.skinTick(&skin);
    CHECK(gpu.skinValid);
    return gpu.skinCap;
  };
  // The full-OPP top is 14 before a valid skin rung binds.
  gpu.skinTable = 1;
  CHECK(capAt(34999) == 14 && capAt(35000) == 13 && capAt(44999) == 13 && capAt(45000) == 12);
  CHECK(capAt(43000) == 12 && capAt(44999) == 12 && capAt(42999) == 13 && capAt(44999) == 13);
  CHECK(capAt(33000) == 13 && capAt(32999) == 14);
  gpu.skinTable = 0;
  CHECK(capAt(24999) == 13 && capAt(22999) == 14);  // the mobile latch tracks samples while docked
  CHECK(capAt(24999) == 14 && capAt(25000) == 13 && capAt(45000) == 9);
  CHECK(capAt(42000) == 9 && capAt(44999) == 9 && capAt(41999) == 13);
  CHECK(capAt(23000) == 13 && capAt(22999) == 14);
  gpu.skinTable = 1;
  CHECK(capAt(55000) == 6);
  gpu.skinTick(nullptr);
  gpu.skinTable = 0;
  gpu.skinTick(nullptr);
  CHECK(!gpu.skinValid && gpu.skinCap == 6);
  CHECK(capAt(30000) == 13);

  auto cpuStorage = std::make_unique<CpuLadder>();
  auto &cpu = *cpuStorage;
  const auto cpuCaps = [&](Profile profile, int32_t milliC) {
    skin.virtual_milli_c = milliC;
    cpu.skin(profile, skin);
    return cpu.ceilings(profilePower(kAc, profile));
  };
  constexpr auto normal = Profile::balanced, high = Profile::performance;
  CHECK(cpuCaps(normal, 36999) == kNext);
  CHECK(cpuCaps(normal, 37000) == Frequencies{2400000, 1958400});
  CHECK(cpuCaps(normal, 35000) == Frequencies{2400000, 1958400});
  CHECK(cpuCaps(normal, 34999) == kNext && cpuCaps(normal, 36999) == kNext);
  CHECK(cpuCaps(high, 51000) == kSkinFault && cpuCaps(high, 50000) == kSkinFault);
  CHECK(cpuCaps(high, 49999) == Frequencies{3532800, 4320000});
}

[[gnu::noinline]] static void pollCpu(CpuLadder &cpu, DieRegisters &die, uint64_t now)
{
  cpu.thermal(die.poll(), now);
}

[[gnu::noinline]] static void dieFaults(const piano_skin_temps &initial)
{
  enum class Fault { invalid, sentinel, belowRange, aboveRange, unmapped, nan, replay };
  for (unsigned d = 0; d < 2; ++d) {
    for (auto fault : {Fault::invalid, Fault::sentinel, Fault::belowRange, Fault::aboveRange,
                       Fault::unmapped, Fault::nan, Fault::replay}) {
      auto dieStorage = std::make_unique<DieRegisters>();
      auto &die = *dieStorage;
      auto cpuStorage = std::make_unique<CpuLadder>();
      auto &cpu = *cpuStorage;
      cpu.skin(Profile::performance, initial);
      die.capture(d, 600, 1);
      pollCpu(cpu, die, 10);
      CHECK(cpu.ceilings(kAc) == Frequencies{3532800, 4320000});
      auto &reg = die.words[d][kMap[d].cpuFirst];
      switch (fault) {
        case Fault::invalid: reg &= ~kStatusValid; break;
        case Fault::sentinel: reg = DieRegisters::word(-2048); break;  // signed register sentinel
        case Fault::belowRange: reg = DieRegisters::word(-401); break;
        case Fault::aboveRange: reg = DieRegisters::word(1501); break;
        case Fault::unmapped: die.mapped[d] = false; break;
        case Fault::nan: die.capture(d, std::numeric_limits<double>::quiet_NaN(), 2); break;
        case Fault::replay: die.capture(d, 600, 1); break;  // replayed cool sample
      }
      const auto evidence = die.poll();
      CHECK(!evidence[d].valid && !evidence[d].cut && evidence[1 - d].valid);
      CHECK(die.monitor.usable(d, kMap[d].cpuFirst) == die.mapped[d]);  // cache is diagnostic only
      cpu.thermal(evidence, 20);
      CHECK(cpu.ceilings(kAc)[d] == kMinimum[d] && cpu.governor[1 - d].limit() == 15);
      for (unsigned i = 0; i < kStalePolls; ++i) pollCpu(cpu, die, 30 + i * 10);
      CHECK(!die.monitor.usable(d, kMap[d].cpuFirst) && cpu.ceilings(kAc)[d] == kMinimum[d]);

      die.mapped[d] = true;
      die.all(850);
      pollCpu(cpu, die, 2000);  // first valid reading after fault (unknown trend) and equality at release hold at 0
      CHECK(cpu.governor[d].limit() == 0 && cpu.governor[d].ladderTripped());
      die.capture(d, 850, 3);
      pollCpu(cpu, die, 2500);  // stable at release holds at 0
      CHECK(die.monitor.fresh(d, kMap[d].cpuFirst) && cpu.governor[d].limit() == 0);
      die.all(849);
      die.capture(d, 849, 4);
      pollCpu(cpu, die, 3000);  // falling under release clears immediately (row 8)
      CHECK(cpu.governor[d].limit() == 15 && !cpu.governor[d].ladderTripped() && cpu.ceilings(kAc)[d] == kLevels[d][15]);
    }
  }
}

[[gnu::noinline]] static void skinFaults()
{
  const auto initial = std::unique_ptr<piano_skin_temps>(new piano_skin_temps(boardSkin(boardSnapshot())));
  constexpr unsigned quiet = adc::channelIndex("quiet");
  enum class Fault { missing, minSentinel, maxSentinel, belowRange, aboveRange, nan, frozen };
  for (auto fault : {Fault::missing, Fault::minSentinel, Fault::maxSentinel, Fault::belowRange,
                     Fault::aboveRange, Fault::nan, Fault::frozen}) {
    const auto snapshotStorage = std::unique_ptr<adc::Snapshot>(new adc::Snapshot(boardSnapshot()));
    auto &snapshot = *snapshotStorage;
    uint64_t now = kBoardAtUs;
    switch (fault) {
      case Fault::missing: snapshot.validMask &= ~(1u << quiet); break;
      case Fault::minSentinel: snapshot.milliC[quiet] = INT32_MIN; break;
      case Fault::maxSentinel: snapshot.milliC[quiet] = INT32_MAX; break;
      case Fault::belowRange: snapshot.milliC[quiet] = adc::kMinMilliC - 1; break;
      case Fault::aboveRange: snapshot.milliC[quiet] = adc::kMaxMilliC + 1; break;
      case Fault::nan: {  // There is no NaN representation in the ADC snapshot ABI.
        const double value = std::numeric_limits<double>::quiet_NaN();
        if (inRange(value, adc::kMinMilliC, adc::kMaxMilliC)) snapshot.milliC[quiet] = int32_t(value);
        else snapshot.validMask &= ~(1u << quiet);
        break;
      }
      case Fault::frozen:  // All channels except quiet have a new timestamp. Quiet's frozen value ages out.
        now += (uint64_t(snapshot.periodMs) * adc::kFreshPeriods + 1) * 1000;
        for (unsigned i = 0; i < adc::kChannelCount; ++i)
          if (i != quiet) snapshot.atUs[i] = now;
        CHECK(boardSkin(snapshot, now - 1000).virtual_valid == 0);  // future-dated peers are unusable
        snapshot.atUs[quiet] += 1000;
        CHECK(boardSkin(snapshot, now).virtual_valid);
        snapshot.atUs[quiet] -= 1000;
        break;
    }
    const auto faultSkinStorage = std::unique_ptr<piano_skin_temps>(new piano_skin_temps(boardSkin(snapshot, now)));
    const auto &faultSkin = *faultSkinStorage;
    CHECK(!faultSkin.virtual_valid);
    const auto gpuStorage = std::unique_ptr<A830R3bThermal>(new A830R3bThermal{});
    auto &gpu = *gpuStorage;
    gpu.skinTable = 1;
    const auto gpuFaultStorage = std::unique_ptr<piano_skin_temps>(new piano_skin_temps(boardSkin(snapshot, now, 2)));
    const auto &gpuFault = *gpuFaultStorage;
    gpu.skinTick(&gpuFault);
    CHECK(!gpu.skinValid && gpu.skinCap == 9);
    snapshot = boardSnapshot();
    for (auto &at : snapshot.atUs) at = now;
    const auto recoveredStorage = std::unique_ptr<piano_skin_temps>(new piano_skin_temps(boardSkin(snapshot, now)));
    const auto &recovered = *recoveredStorage;
    for (const Profile p : {Profile::saver, Profile::balanced, Profile::performance}) {
      auto cpuStorage = std::make_unique<CpuLadder>();
      auto &cpu = *cpuStorage;
      const auto power = profilePower(kAc, p);
      cpu.skin(p, *initial);
      CHECK(cpu.ceilings(power) != kSkinFault);
      cpu.skin(p, faultSkin);
      CHECK(cpu.ceilings(power) == kSkinFault);
      perf::Burst burst;
      CHECK(!burst.tick({.khz = kNext[0]}, 10, true, true, faultSkin.virtual_valid, faultSkin.virtual_milli_c));
      cpu.skin(p, recovered);
      CHECK(cpu.ceilings(power) != kSkinFault);
    }
    gpu.skinTick(&recovered);
    CHECK(gpu.skinValid && gpu.skinCap == 14);
  }
  // Exercise the signed weighted sum at the valid edges as well as rejecting INT32 extremes above.
  const auto coldStorage = std::unique_ptr<piano_skin_temps>(new piano_skin_temps(boardSkin(boardSnapshot(adc::kMinMilliC))));
  const auto &cold = *coldStorage;
  const auto hotStorage = std::unique_ptr<piano_skin_temps>(new piano_skin_temps(boardSkin(boardSnapshot(adc::kMaxMilliC))));
  const auto &hot = *hotStorage;
  CHECK(cold.virtual_valid && cold.virtual_milli_c == -36120);
  CHECK(hot.virtual_valid && hot.virtual_milli_c == 119475);
}

// A two-domain SCMI endpoint. Keys deliberately differ from sorted ladder offsets.
int main()
{
  energyModes();
  skinBands();
  dieFaults(boardSkin(boardSnapshot()));
  skinFaults();
  std::puts("thermal_cpu_lpm_model_host: all passed (unverified high-OPP profiles HOLD)");
}
