// SPDX-License-Identifier: GPL-2.0-or-later
// The real driver, its virtual clock and CPUCP. Pressure expectations adapted
// from envelope_governor.cpp (BSD-2-Clause-Patent, see NOTICE-full-pressure-1227.md).
#define main stallMain
#include "thermal_stall.cpp"
#undef main
#include "../../PianoPolicy/Policy.h"
#include "gpu/board/PianoGpuCeiling.h"

namespace {
unsigned pressureChecks, pressureFailures;
#define COUNT(x) do { ++pressureChecks; if (!(x)) { ++pressureFailures; std::printf("%d: %s\n", __LINE__, #x); } } while (0)

void events(std::initializer_list<int> expected)
{
  ++pressureChecks;
  if (pressureEvents != std::vector<int>(expected)) {
    ++pressureFailures;
    std::printf("sample %u/%d skin %d: got", pressureController, pressureDeci, pressureQuiet);
    for (auto v : pressureEvents) std::printf(" %d", v);
    std::printf(" expected");
    for (auto v : expected) std::printf(" %d", v);
    std::puts("");
  }
  pressureEvents.clear();
}

void onePass()
{
  unsigned visits = 0;
  w.passTop = [&] { if (++visits == 2) w.until = w.now; };
  loop(0);
  w.passTop = nullptr;
}

void sweep(unsigned controller, int32_t die, int32_t skin = 36000)
{
  pressureController = controller;
  pressureDeci = die;
  pressureQuiet = skin - perf::kExteriorSkinBiasMilli;
  w.show();
  w.upper();
  onePass();  // one pass, through the next sleep
}

void ramps()
{
  static_assert(pressure::iopmThermalWarningLevel(pressure::Stage::Nominal) == 0u &&
                pressure::iopmThermalWarningLevel(pressure::Stage::Fair) == 0u &&
                pressure::iopmThermalWarningLevel(pressure::Stage::Serious) == 0u &&
                pressure::iopmThermalWarningLevel(pressure::Stage::Critical) == 0u);
  sweep(0, 450);
  events({1000, 2100, 3008, 4100, 0});
  COUNT(pressureProperties["skin-mC"] == 36000);
  COUNT(pressureProperties["thermal-warning-level"] == 0);
  sweep(0, 949);
  events({});
  COUNT(pressureProperties["hottest-cpu-deci-c"] == 949);
  sweep(0, 950);
  events({2094, 3008, 4100, 1});
  COUNT(pressureProperties["thermal-warning-level"] == 0);
  sweep(0, 951);
  events({2087, 3008, 4100});
  sweep(0, 870);
  events({2094, 3008, 4100});
  sweep(0, 869);
  events({2100, 3008, 4100, 0});
  sweep(2, 949);
  events({});
  sweep(2, 950);
  COUNT(pressureProperties["gpu-temp-deci-c"] == 950);
  events({2100, 3008, 4100, 1});
  COUNT(pressureProperties["thermal-warning-level"] == 0);
  refuseLimits = true;
  sweep(2, 1050);
  events({2});
  refuseLimits = false;
  sweep(2, 1000);
  events({2100, 3008, 4100});
  sweep(2, 999);
  events({2100, 3008, 4100, 1});
  sweep(2, 900);
  events({});
  sweep(2, 899);
  events({2100, 3008, 4100, 0});
  sweep(3, 1050);
  events({2100, 3008, 4100, 2});
  COUNT(piano_thermal_state == int(State::passive));
  COUNT(pressureProperties["thermal-warning-level"] == 0);
  sweep(3, 450);
  events({2100, 3008, 4100, 0});
  sweep(0, 450, 41999);
  events({});
  sweep(0, 450, 42000);
  events({2071, 3008, 4100, 1});
  sweep(0, 450, 45000);
  events({2021, 3008, 4100, 2});
  sweep(0, 450, 44000);
  events({});
  sweep(0, 450, 43999);
  events({2039, 3008, 4100, 1});
  sweep(0, 450, 41000);
  events({2071, 3008, 4100});
  sweep(0, 450, 40999);
  events({2100, 3008, 4100, 0});
  w.unreadable = true;
  sweep(0, 450);
  events({-1});
  COUNT(!pressureProperties.count("thermal-state"));
  COUNT(!pressureProperties.count("hottest-cpu-deci-c") && !pressureProperties.count("gpu-temp-deci-c"));
  sweep(0, 450);
  events({});
  w.unreadable = false;
  // The safety ladder remains at the slowest levels until a falling sample, without false Fair thermal-state below passive.
  sweep(0, 450);
  events({2011, 3008, 4100, 0});
  pressureBackground = 440;
  sweep(0, 440);
  events({2100, 3008, 4100});

  // A transient g.limit() < count - 1 below the passive release point (e.g. cool 33 C die) never chatters Nominal <-> Fair.
  pressureBackground = 330;
  sweep(0, 330);
  events({});
  gT->governor_[0].thermal({false, 0, 0, false}, w.now / kMs);
  COUNT(gT->governor_[0].limit() == 0);
  gT->publishPressure();
  events({2011, 3008, 4100});
  COUNT(pressureProperties["thermal-state"] == 0 && pressureProperties["thermal-warning-level"] == 0);
  sweep(0, 330);   // first valid poll after fault seeds zoneLast_ and holds limit 0 without leaving Nominal
  events({});
  COUNT(pressureProperties["thermal-state"] == 0);
  pressureBackground = 329;
  sweep(0, 329);   // falling sample clears the safety ladder back to top speed while staying Nominal
  events({2100, 3008, 4100});
  COUNT(pressureProperties["thermal-state"] == 0 && gT->governor_[0].limit() == gT->governor_[0].count() - 1);
  pressureBackground = 450;
  sweep(0, 450);
  events({});
}

void modes()
{
  pianopolicy::Config config;
  config.act = config.lpmOnly = true;
  pianopolicy::Engine policy(config);
  pianopolicy::Inputs in;
  in.power = pianopolicy::Power::external;
  in.thermalProfiles = kProfileMax;
  in.gpuClients = pianogpu::kCeilingClients;
  pianogpu::CeilingSlots slots;
  OSSymbol key;
  key.s = "piano-thermal-profile";
  IOService gpu;
  IOService::all()["PianoA830"] = &gpu;
  w.setLoad(Load::eight);
  loop(w.now + 100 * kMs);
  pressureEvents.clear();
  auto change = [&](unsigned flags, bool guarded) {
    const bool low = flags & 1;
    in.setEnergyFlags(flags);
    const auto a = policy.step(in, w.now / kMs);
    bool accepted = true;
    for (unsigned i = 0; i < a.n; ++i) {
      const auto &x = a.a[i];
      if (x.kind == pianopolicy::Kind::thermalProfile) {
        accepted &= gT->callPlatformFunction(&key, false, (void *)uintptr_t(x.value), nullptr, nullptr, nullptr) == kIOReturnSuccess;
        policy.profileDone(x.value, pianopolicy::Result::taken);
      } else if (x.kind == pianopolicy::Kind::gpuCeiling) {
        accepted &= slots.set(x.client, x.value, nullptr);
        policy.gpuDone(x.value, pianopolicy::Result::taken, in.thermal, x.client);
      }
    }
    onePass();
    COUNT(accepted);
    COUNT(pressureProperties.count("low-power-mode") && pressureProperties["low-power-mode"] == low);
    COUNT(slots.khz[pianogpu::kCeilingPolicy] == (low ? 607000u : 0u));
    // Use the state delivered by gpuPowerStateReport through the same
    // decoding and independent slot as PianoA830::powerPolicyApply.
    const auto state = pianogpu::powerStateEffective(gpuReported);
    const auto mhz = pianogpu::powerCapMhz(state, pianogpu::kLowCapDefaultMhz);
    COUNT(pianogpu::powerStateValid(gpuReported) && mhz == (low ? 607u : 0u) &&
          slots.set(pianogpu::kCeilingLowPower, mhz * 1000u, nullptr));
    COUNT(slots.effective == (guarded ? 160000u : low ? 607000u : 0u));
    COUNT(gT->profile_ == (low ? 1u : flags == 2 ? 3u : 2u));
    for (unsigned d = 0; d < 2; ++d) {
      const auto &ds = gT->sched_.domains[d];
      const auto want = guarded ? (d ? 1017600u : 748800u) : low ? (d ? 2246400u : 2400000u) : kMhz[d].back();
      COUNT(kMhz[d][ds.policy.ceiling] == want);
      COUNT(kMhz[d][schedTarget(gT->sched_, gT->sched_.domains[d], ds.policy, w.now)] == want);
    }
    events({});
  };
  for (unsigned flags : {2, 3, 1, 0, 1, 2}) change(flags, false);
  // Removing the paired Energy Mode votes cannot undo an independent cap.
  sweep(0, 440, 45000);
  events({2021, 3008, 4100, 2});
  COUNT(slots.set(pianogpu::kCeilingThermal, 160000, nullptr));
  change(1, true);
  change(2, true);
  COUNT(slots.set(pianogpu::kCeilingThermal, 0, nullptr) && !slots.effective);
  sweep(0, 440);
  events({2100, 3008, 4100, 0});
  change(2, false);
  w.setLoad(Load::none);
  IOService::all().erase("PianoA830");
}

void guardCaps()
{
  gT->cpuPauseScheduler(w.now);
  auto &config = gT->cpuPolicy_;
  for (unsigned d = 0; d < 2; ++d) {
    auto &g = gT->governor_[d];
    const auto ceiling = [&] {
      gT->cpuConfigureDomain(d, config);
      return g.khz(g.ceiling(config.power));
    };
    config.battHeat = perf::BatteryHeat::normal;
    config.pstate = perf::PowerState::batteryLow;
    COUNT(ceiling() == (d ? 1958400u : 1555200u));
    config.pstate = perf::PowerState::acWeak;
    config.battHeat = perf::BatteryHeat::hot;
    COUNT(ceiling() == (d ? 1958400u : 1555200u));
    config.battHeat = perf::BatteryHeat::critical;
    COUNT(ceiling() == kMhz[d].front());
    config.battHeat = perf::BatteryHeat::normal;
    COUNT(ceiling() == kMhz[d].back());
  }
  gT->cpuResumeScheduler(false, false);
}

void critical()
{
  sweep(0, 1150);
  events({2011, 3008, 4100, 2});
  sweep(0, 1250);
  COUNT(!w.halted && pressureProperties["thermal-state"] == 2);
  loop(w.now + 1100 * kMs);
  events({2011, 3008, 4100, 3});
  COUNT(pressureProperties["thermal-warning-level"] == 0);
  COUNT(w.halted && w.parked);
}
}

int main()
{
  Result r{};
  gResult = &r;
  pressureRecord = true;
  boot();
  ramps();
  modes();
  guardCaps();
  critical();
  COUNT(!r.failed[0]);
  if (r.failed[0]) std::puts(r.failed);
  std::printf("pressure: %u checks, %u failures\n", pressureChecks, pressureFailures);
  return pressureFailures != 0;
}
