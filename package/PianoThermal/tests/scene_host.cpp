// SPDX-License-Identifier: GPL-2.0-or-later
// scene_replay.py builds the real policy and callbacks with the W-245 host model.
#define main stallMain
#include "thermal_stall.cpp"
#undef main

namespace {
unsigned sceneChecks, failures;
void expect(unsigned got, unsigned wanted, int line)
{
  ++sceneChecks;
  if (got == wanted) return;
  ++failures;
  std::printf("line %d: got %u, expected %u\n", line, got, wanted);
}
#define EXPECT(got, wanted) expect((got), (wanted), __LINE__)

// A busy task has just migrated. Its frequency-invariant history is high,
// but its current run is too short for any saturation floor.
void highPowerDemand(bool battery)
{
  gT->cpuPauseScheduler(w.now);
  auto &p = gT->cpuPolicy_;
  gT->power_ = battery ? PowerSource::battery : PowerSource::external;
  p.now = w.now;
  p.profile = Profile::performance;
  p.highNow = true;
  p.scene = perf::sceneFor(p.highNow);
  p.power = profilePower(gT->power_, p.profile);
  p.pstate = perf::powerState(!battery, battery, true, false, p.highNow);
  p.loadTick = false;
  EXPECT(p.fullNow && p.schedutil && !p.perfMax, true);
  auto &sched = gT->sched_;
  const uint32_t wanted[] = {3532800, battery ? 4089600u : 4320000u};
  for (unsigned d = 0; d < 2; ++d) {
    auto &ds = sched.domains[d];
    ds.idleSinceUpdate = true;
    auto &core = sched.cores[d ? 6 : 0];
    core.running = true;
    core.stamp = core.runStart = w.now;
    core.fi = schedutil::kUtilOne * 4 / 5 + 1;
    const auto request = gT->cpuPlanDomain(d, p, {});
    EXPECT(kMhz[d][request.ceiling], wanted[d]);
    EXPECT(kMhz[d][request.target], wanted[d]);
  }
  gT->cpuResumeScheduler(false, false);
  for (unsigned d = 0; d < 2; ++d) {
    auto &ds = sched.domains[d];
    EXPECT(ds.policy.enabled, true);
    EXPECT(kMhz[d][schedTarget(sched, ds, ds.policy, w.now)], wanted[d]);
    sched.cores[d ? 6 : 0] = {};
    EXPECT(schedTarget(sched, ds, ds.policy, w.now), ds.policy.floor);
  }
}
}  // namespace

int main()
{
  boot();
  loop(w.now + 1500 * kMs);
  highPowerDemand(false);
  highPowerDemand(true);
  std::printf("scene: %u checks, %u failures\n", sceneChecks, failures);
  return failures != 0;
}
