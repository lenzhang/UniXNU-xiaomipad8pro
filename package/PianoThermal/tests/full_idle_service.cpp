// SPDX-License-Identifier: GPL-2.0-or-later
// Run with full_idle_service.py against the whole driver and W-245 host kernel.
#define main stallMain
#include "thermal_stall.cpp"
#undef main

int main()
{
  unsigned checks = 0, failures = 0;
#define EXPECT(test) do { ++checks; if (!(test)) { ++failures; std::fprintf(stderr, "%d: %s\n", __LINE__, #test); } } while (0)
  Result result{};
  gResult = &result;
  boot();
  loop(w.now + 1500 * kMs);
  auto &sched = gT->sched_;
  EXPECT(hostSched == &sched.callbacks && sched.registered && gSchedutil);
  EXPECT(!sched.inherited);
  EXPECT(gArgs.inputMhz[0] == 2400 && gArgs.inputMhz[1] == 2438 && gArgs.inputMs == 200);
  // A cool AC pass permits the same OPPs for storage and HID.
  auto &policy = gT->cpuPolicy_;
  gT->cpuPauseScheduler(w.now);
  policy.now = w.now;
  policy.power = PowerSource::external;
  policy.bk = perf::BoostKind::none;
  policy.acFloorMhz = 0;
  policy.envOn = true;
  for (unsigned d = 0; d < 2; ++d) {
    gT->envCaps_[d].update(d, true, 36000);
    gT->cpuPlanDomain(d, policy, {});
  }
  gT->cpuResumeScheduler(false, false);
  gStorageFloor.permit(true);
  for (auto &core : sched.cores) core = {};
  for (auto &ds : sched.domains) {
    EXPECT(ds.policy.enabled);
    ds.policy.floor = 0;
    ds.current = 0;
  }
  w.ctx = Ctx::setup;
  w.now += kMs;
  OSSymbol event;
  event.s = "piano-perf-input";
  const auto input = [&] {
    EXPECT(gT->callPlatformFunction(&event, false, nullptr, nullptr, nullptr, nullptr) == kIOReturnSuccess);
  };
  input();
  for (unsigned d = 0; d < 2; ++d) {
    auto &ds = sched.domains[d];
    const unsigned level = d ? 6 : 10;
    EXPECT(ds.current == level && w.fcNext[d] == level);
    EXPECT(ds.currentKhz() == (d ? 2438400 : 2400000));
    EXPECT(schedTarget(sched, ds, ds.policy, w.now + 199 * kMs) == level);
    EXPECT(schedTarget(sched, ds, ds.policy, w.now + 200 * kMs) == 0);
  }
  // A poll during the window must not latch the temporary floor.
  gT->cpuPauseScheduler(w.now);
  policy.bk = perf::BoostKind::input;
  for (unsigned d = 0; d < 2; ++d) gT->cpuPlanDomain(d, policy, {});
  gT->cpuResumeScheduler(false, false);
  for (auto &domain : sched.domains) {
    EXPECT(domain.policy.enabled && !domain.policy.floor);
    EXPECT(!schedTarget(sched, domain, domain.policy, w.now + 200 * kMs));
  }
  w.now += 100 * kMs;
  input();
  auto &ds = sched.domains[0];
  EXPECT(schedTarget(sched, ds, ds.policy, w.now + 199 * kMs) == 10);
  ds.policy.ceiling = 2;
  EXPECT(schedTarget(sched, ds, ds.policy, w.now) == 2);
  gStorageFloor.permit(false);
  EXPECT(!schedTarget(sched, ds, ds.policy, w.now));
  // A delayed protective write must charge the old level right through
  // the write, even if the initiating callback ran before that level began.
  w.now += 100 * kMs;
  ds.current = ds.accounted = 2;
  ds.since = w.now - kMs;
  const auto start = ds.since, charged = ds.levelTime[2];
  EXPECT(stallHold(ds, 0, start - kMs) == Held::yes);
  EXPECT(ds.current == 0 && ds.since > start && ds.levelTime[2] - charged == ds.since - start);
  EXPECT(ds.set->lastWriteUs == ds.since / kUs);
  unregisterPerfcontrol(sched);
  const uint64_t before = gFcChanges;
  input();
  EXPECT(!hostSched && !gScheduler && gGate.drained() && gFcChanges == before);
  EXPECT(!result.failed[0]);
  std::printf("full idle service: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}
