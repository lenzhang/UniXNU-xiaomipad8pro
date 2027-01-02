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
void highPowerDemand(bool battery, bool partial = false)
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
  // 70% invariant work / 0.8 = 87.5% of peak, rounded up to delivered OPPs.
  const uint32_t wanted[] = {partial ? 3321600u : 3532800u, partial ? 3801600u : battery ? 4089600u : 4320000u};
  for (unsigned d = 0; d < 2; ++d) {
    auto &ds = sched.domains[d];
    auto &core = sched.cores[d ? 6 : 0];
    core.running = true;
    core.stamp = core.runStart = w.now;
    core.fi = schedutil::kUtilOne * (partial ? 7 : 8) / 10 + 1;
    const auto request = gT->cpuPlanDomain(d, p, {});
    EXPECT(kMhz[d][request.ceiling], d ? (battery ? 4089600 : 4320000) : 3532800);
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

// Drive the comfort table explicitly. The daily skin envelope uses a
// different temperature and has no step at 15 C.
void sceneLimits()
{
  using namespace perf;
  gT->cpuPauseScheduler(w.now);
  auto &p = gT->cpuPolicy_;
  p.profile = Profile::balanced;
  p.highNow = p.envOn = false;
  p.scene = sceneFor(false);
  p.pstate = PowerState::acStrong;
  p.power = gT->power_ = PowerSource::external;
  p.bk = BoostKind::none;
  p.launchNs = p.now = w.now;
  gT->skin_ = {true, 15000, kSkinMask};
  for (unsigned d = 0; d < 2; ++d) {
    gT->skinCaps_[d].update(d, gT->skin_);
    auto &g = gT->governor_[d];
    const auto ceiling = [&] {
      gT->cpuConfigureDomain(d, p);
      return g.khz(g.ceiling(p.power));
    };
    const unsigned normal = d ? 3072000 : 2745600, launch = d ? 4089600 : 2745600;
    EXPECT(ceiling(), normal);
    for (const auto ms : {gArgs.burstMs, gArgs.launchMs}) {
      const auto end = p.launchNs + ms * kMs;
      p.bk = boostAt(end - 1, p.launchNs, ms, 0, 0);
      EXPECT(ceiling(), launch);
      EXPECT(g.khz(g.floorLevel()), launch);
      p.bk = boostAt(end, p.launchNs, ms, 0, 0);
      EXPECT(ceiling(), normal);
      EXPECT(g.khz(g.floorLevel()) < launch, true);
    }
    p.profile = Profile::saver;
    p.pstate = PowerState::lowPower;
    p.power = profilePower(gT->power_, Profile::saver);
    EXPECT(ceiling(), d ? 2246400 : 2400000);
    p.profile = Profile::balanced;
    p.power = PowerSource::external;
    p.pstate = PowerState::acStrong;
    p.envOn = true;
    gT->envCaps_[d].update(d, true, 36000);
    EXPECT(ceiling(), d ? 4320000 : 3532800);
    gT->envCaps_[d].update(d, false, 0);
    EXPECT(ceiling(), d ? 1017600 : 748800);
    gT->envCaps_[d].update(d, true, 36000);
    p.envOn = false;
  }
}

void protection()
{
  perf::WaltCore core;
  EXPECT(core.push(perf::workKhz(800, 3072000)), 2457600);
  EXPECT(core.push(0), 1228800);
  EXPECT(core.push(0, true), 0);
  for (bool proportional : {false, true}) {
    Governor g;
    g.init(CpuMode::govern, {}, kMhz[1].data(), kMhz[1].size(), 13, 0);
    g.setRuntimeCaps(false, 0, 4320000, true);
    g.setProportionalJunction(proportional);
    g.setJunctionStages(clusterJunctionStages(1, cpuJunctionTrips({}, 95, true, 0)));
    g.thermal({true, -100, -20, false, 850}, 1000);
    EXPECT(g.khz(g.tick({800, PowerSource::external, 2457600})), 3072000);
    g.thermal({false, 0, 0, false}, 1005);
    EXPECT(g.khz(g.tick({1000, PowerSource::external, 4320000})), 1017600);
  }
  // A different bin cannot acquire a missing top row.
  Governor shorter;
  shorter.init(CpuMode::govern, {}, kMhz[1].data(), 14, 13, 0);
  shorter.setRuntimeCaps(false, 0, 4320000, true);
  EXPECT(shorter.khz(shorter.tick({1000, PowerSource::external, 4320000})), 4089600);
}

void refusal()
{
  auto &p = gT->cpuPolicy_;
  p.highNow = true;
  p.profile = Profile::performance;
  p.scene = perf::sceneFor(true);
  auto &g = gT->governor_[1];
  const auto top = gT->cpuPlanDomain(1, p, {}).ceiling;
  EXPECT(g.khz(top), 4320000);
  // A 4320 request with two settled 4089.6 samples leads to one mailbox
  // reassertion. A denial must hold when callbacks resume in *this* pass.
  w.strict = true;
  gT->cpuApply(1, top, w.now - 3 * kSec, top);
  EXPECT(w.fcNext[1], top);
  w.run(w.now + 10 * kMs);
  w.level[1] = 13;
  w.firmware();
  auto &ch = gT->channel_;
  auto ring = ch.io.ring;
  ch.io.ring = [](void *) {
    const auto msg = scmi::decodeHeader(w.shm()[scmi::kHeader / 4]).message;
    if (msg == scmi::kLevelGet) w.reply(0, {w.level[1]});
    else {
      EXPECT(msg, scmi::kLevelSet);
      EXPECT(w.shm()[scmi::kPayload / 4 + 1], 15);
      w.reply(-3, {});
    }
    w.shm()[scmi::kChanStatus / 4] = scmi::kStatusFree;
  };
  gT->fwAtNs_[1] = 0;
  EXPECT(gT->cpuReadback(1, w.now - 2 * kSec, p.power, top), false);
  EXPECT(gAboveRefused[1], false);
  EXPECT(gPd[1].fwKhz, 4089600);
  EXPECT(gT->cpuReadback(1, w.now, p.power, top), false);
  ch.io.ring = ring;
  EXPECT(gAboveRefused[1], true);
  EXPECT(gT->readback_[1].requested(), top);
  EXPECT(gT->retry_[1].uncertain(), false);
  gT->cpuResumeScheduler(false, false);
  const auto &policy = gT->sched_.domains[1].policy;
  EXPECT(policy.enabled, true);
  EXPECT(g.khz(policy.ceiling), 4089600);
  EXPECT(gPd[1].ceilKhz, 4089600);
  gT->cpuPauseScheduler(w.now);
  gT->cpuConfigureDomain(1, p);
  EXPECT(g.khz(g.ceiling(p.power)), 4089600);
}

void invalidRange()
{
  scmi::FastChannelDesc desc{};
  desc.valid = true;
  desc.chanSize = 4;
  unsigned maps = 0;
  for (auto addr : {scmi::kMboxRx, scmi::kSramBase + scmi::kSramBytes - 2, UINT64_MAX - 1}) {
    desc.chanAddr = addr;
    uint64_t refused = 0;
    const auto fc = scmi::mapFastChannel(desc, [&](uint64_t, uint32_t) { ++maps; return uintptr_t(0); },
                                        [](uint64_t) {}, refused);
    EXPECT(!fc.ready() && refused == addr, true);
  }
  EXPECT(maps, 0);
}

// W-245. Lose the reply to an emergency downvote. The FastChannel word
// must be issued in that pass without treating the write as confirmation.
void missedDeadline()
{
  auto &ch = gT->channel_;
  const uint64_t start = w.now;
  const auto lowerings = gFcLowered;
  const auto lost = ch.unanswered;
  EXPECT(w.level[1], 13);
  w.lateNs = kSec;
  gT->cpuApply(1, 0, start, 0);
  EXPECT(ch.lastError == scmi::kErrTimeout, true);
  EXPECT(ch.unanswered - lost, 1);
  EXPECT(w.now - start >= ch.replyWaitUs * kUs && w.now - start < (ch.replyWaitUs + 1000) * kUs, true);
  EXPECT(gFcLowered - lowerings, 1);
  EXPECT(w.fcNext[1], 0);
  EXPECT(gT->retry_[1].uncertain(), true);
  EXPECT(gT->retry_[1].exceedsCeiling(0, 0), true);
  w.run(w.now + 10 * kMs);
  EXPECT(w.level[1], 0);
  EXPECT(w.replyAt > w.now, true);
  gT->cpuApply(1, 13, w.now, 13);
  EXPECT(gT->readback_[1].requested(), 0);
  EXPECT(gT->retry_[1].uncertain(), true);
}

void dramHoldSysctl()
{
  auto it = hostSysctls.find("piano_dram_hold_ms");
  EXPECT(it != hostSysctls.end(), true);
  if (it == hostSysctls.end()) return;
  sysctl_oid *oid = it->second;
  EXPECT((unsigned(oid->oid_kind) & CTLFLAG_ANYBODY) != 0, true);
  EXPECT((unsigned(oid->oid_kind) & CTLFLAG_RW) == CTLFLAG_RW, true);

  auto readHold = [&]() {
    int out = -1;
    sysctl_req r{&out, sizeof out, 0, nullptr, 0};
    EXPECT(oid->oid_handler(oid, nullptr, 0, &r), 0);
    return out;
  };
  auto writeHold = [&](int in) {
    int out = -1;
    sysctl_req r{&out, sizeof out, 0, &in, sizeof in};
    return oid->oid_handler(oid, nullptr, 0, &r);
  };

  // Throttled cluster levels (e.g. level 3 -> 960 / 1689.6 MHz) sit well below Sm8750BandwidthHighestPeak.
  gPd[0].set = 3;
  gPd[1].set = 3;
  EXPECT(readHold(), 0);
  EXPECT(cpuMemoryKbps(0) < Sm8750BandwidthHighestPeak, true);
  EXPECT(cpuMemoryKbps(1) < Sm8750BandwidthHighestPeak, true);

  // Out-of-range writes return EINVAL.
  EXPECT(writeHold(-1), EINVAL);
  EXPECT(writeHold(10001), EINVAL);
  EXPECT(readHold(), 0);

  // Active lease lifts both clusters' memory peak to Sm8750BandwidthHighestPeak, arms delayed call, and reports dram_hold_ms.
  EXPECT(writeHold(4000), 0);
  EXPECT(readHold(), 4000);
  EXPECT(cpuMemoryKbps(0), Sm8750BandwidthHighestPeak);
  EXPECT(cpuMemoryKbps(1), Sm8750BandwidthHighestPeak);
  EXPECT(hostDelayedCalls.count(gDramHoldCall), 1u);
  EXPECT(writeHold(10001), EINVAL);
  EXPECT(readHold(), 4000);

  char stateBuf[512] = {};
  perfStateCpuBus(stateBuf, sizeof stateBuf, 0);
  EXPECT(std::strstr(stateBuf, "dram_hold_ms=4000") != nullptr, true);

  // Expiry callback drops peak override without any cluster clock change.
  w.now += 4000 * kMs;
  gDramHoldCall->func(nullptr, nullptr);
  EXPECT(readHold(), 0);
  EXPECT(gDramHold.expiries(), 1u);
  EXPECT(cpuMemoryKbps(0) < Sm8750BandwidthHighestPeak, true);

  // System sleep (park) clears an active lease and cancels the delayed expiry call.
  EXPECT(writeHold(5000), 0);
  EXPECT(cpuMemoryKbps(0), Sm8750BandwidthHighestPeak);
  gT->setPowerState(pianopower::kOff, nullptr);
  EXPECT(readHold(), 0);
  EXPECT(hostDelayedCalls.count(gDramHoldCall), 0u);
  EXPECT(cpuMemoryKbps(0) < Sm8750BandwidthHighestPeak, true);
  gT->setPowerState(pianopower::kOn, nullptr);
}

// W-642. The CPU clock lease: what a program sees that computes for 10 ms after the NPU's 60 ms, with both clusters idle meanwhile.
void cpuHoldSysctl()
{
  const auto node = [](const char *name) {
    auto it = hostSysctls.find(name);
    EXPECT(it != hostSysctls.end(), true);
    return it == hostSysctls.end() ? nullptr : it->second;
  };
  sysctl_oid *hold = node("piano_cpufreq_hold_ms"), *level = node("piano_cpufreq_hold_mhz");
  if (!hold || !level) return;
  EXPECT((unsigned(hold->oid_kind) & CTLFLAG_ANYBODY) != 0, true);
  EXPECT((unsigned(hold->oid_kind) & CTLFLAG_RW) == CTLFLAG_RW, true);
  EXPECT((unsigned(level->oid_kind) & CTLFLAG_ANYBODY) != 0, false);
  const auto read = [](sysctl_oid *oid) {
    int out = -1;
    sysctl_req r{&out, sizeof out, 0, nullptr, 0};
    EXPECT(oid->oid_handler(oid, nullptr, 0, &r), 0);
    return out;
  };
  const auto write = [](sysctl_oid *oid, int in) {
    int out = -1;
    sysctl_req r{&out, sizeof out, 0, &in, sizeof in};
    return oid->oid_handler(oid, nullptr, 0, &r);
  };
  // A cool pass on the charger; both clusters idle, the callbacks have the clocks.
  auto &sched = gT->sched_;
  auto &p = gT->cpuPolicy_;
  const auto pass = [&](bool callbacks = true) {
    gT->cpuPauseScheduler(w.now);
    p.now = w.now;
    p.bk = perf::BoostKind::none;
    p.power = gT->power_ = PowerSource::external;
    p.pstate = perf::PowerState::acWeak;
    p.acFloorMhz = 0;
    p.envOn = p.highNow = false;
    p.schedutil = callbacks;
    for (unsigned d = 0; d < 2; ++d) {
      gT->retry_[d].observed();
      gT->governor_[d].setProportionalJunction(false);
      gT->cpuPlanDomain(d, p, {});
    }
    gT->cpuResumeScheduler(false, false);
  };
  for (auto &core : sched.cores) core = {};
  w.ctx = Ctx::setup;
  __atomic_store_n(&gInputNs, 0ull, __ATOMIC_RELEASE);
  gVideoFloor.request(false);
  gStorageFloor.request(false);
  pass();
  w.now += 20 * kMs;
  cpuHoldApply();
  const auto mhz = [&](unsigned d) { return sched.domains[d].currentKhz() / 1000; };
  const auto both = [&](unsigned c0, unsigned c1, int line) {
    expect(mhz(0), c0, line);
    expect(mhz(1), c1, line);
    for (unsigned d = 0; d < 2; ++d) expect(w.fcNext[d], sched.domains[d].current, line);
  };
#define BOTH(c0, c1) both((c0), (c1), __LINE__)
  BOTH(384, 1017);

  // Refused values start nothing; the program's own word starts it, at once and in idle.
  EXPECT(read(hold), 0);
  EXPECT(read(level), 3072);
  for (int bad : {-1, 10001, INT32_MIN, INT32_MAX}) EXPECT(write(hold, bad), EINVAL);
  BOTH(384, 1017);
  const unsigned taken = gCpuHold.taken();
  EXPECT(write(hold, 200), 0);
  BOTH(3072, 3072);
  EXPECT(read(hold), 200);
  EXPECT(write(hold, 10001), EINVAL);
  EXPECT(read(hold), 200);
  // 60 ms idle, with idle switches and a pass in them: the clock is still there when the work comes. The pass keeps no floor of its own.
  for (unsigned i = 0; i < 6; ++i) {
    w.now += 10 * kMs;
    if (i == 3) pass();
    for (unsigned cpu : {0u, 5u, 6u, 7u}) schedulerEvent(FastRequest::Demand, cpu, w.now, nullptr, nullptr, 0, false);
    BOTH(3072, 3072);
  }
  EXPECT(sched.domains[0].policy.floor || sched.domains[1].policy.floor, false);
  // A renewal is the same lease. The writer dies: 200 ms later the clocks fall, without a switch or a pass.
  EXPECT(write(hold, 200), 0);
  EXPECT(gCpuHold.taken() - taken, 1);
  EXPECT(hostDelayedCalls[gCpuHoldCall] == gCpuHold.until(), true);
  w.now += 200 * kMs;
  gCpuHoldCall->func(nullptr, nullptr);
  BOTH(384, 1017);
  EXPECT(read(hold), 0);
  EXPECT(unsigned(gCpuHold.held(w.now) / kMs), 260);
  char text[256] = {};
  perfStateCpuHold(text, sizeof text, 0);
  EXPECT(std::strstr(text, "cpufreq_hold_ms=0 cpufreq_hold_mhz=3072 cpufreq_holds=1 cpufreq_held_ms=260") != nullptr, true);

  // Given back within the firmware's limit between two writes: the second try takes it down, and asks for no pass.
  w.now += 20 * kMs;
  EXPECT(write(hold, 5000), 0);
  w.now += kMs;
  EXPECT(write(hold, 0), 0);
  BOTH(3072, 3072);
  const auto kicks = gActivityKicks;
  EXPECT(hostDelayedCalls.count(gCpuHoldCall), 1u);
  w.now = hostDelayedCalls[gCpuHoldCall];
  hostDelayedCalls.erase(gCpuHoldCall);
  gCpuHoldCall->func(nullptr, nullptr);
  BOTH(384, 1017);
  EXPECT(gActivityKicks, kicks);
  EXPECT(hostDelayedCalls.count(gCpuHoldCall), 0u);

  // Every ceiling stays above it, and it is back when the ceiling lifts.
  w.now += 20 * kMs;
  EXPECT(write(hold, 10000), 0);
  for (unsigned d = 0; d < 2; ++d) {
    auto &ds = sched.domains[d];
    const unsigned top = ds.policy.ceiling;
    ds.policy.ceiling = 2;
    EXPECT(schedTarget(sched, ds, ds.policy, w.now), 2);
    ds.policy.ceiling = top;
    auto &g = gT->governor_[d];
    g.bindZones(nullptr);   // the readings given here, not the last sweep's
    for (bool callbacks : {true, false}) {
      const auto plan = [&] {
        g.setLevel(0);   // from the bottom, so that the lease is what lifts it
        return gT->cpuPlanDomain(d, p, {});
      };
      gT->cpuPauseScheduler(w.now);
      p.schedutil = callbacks;
      p.pstate = perf::PowerState::lowPower;
      p.lpmCapMhz = 1958;
      auto request = plan();
      EXPECT(request.target == request.ceiling && g.khz(request.target) < 3072000, true);   // Low Power Mode
      p.pstate = perf::PowerState::acWeak;
      p.battHeat = perf::BatteryHeat::critical;
      request = plan();
      EXPECT(request.target == request.ceiling && g.khz(request.target) < 3072000, true);   // a hot battery
      p.battHeat = perf::BatteryHeat::normal;
      g.thermal({true, 200, 200, true, 1150}, w.now / kMs);
      EXPECT(plan().target, 0u);                                       // a cut
      for (unsigned i = 0; i < 40; ++i) g.thermal({true, -400, -300, false, 500 - int(i)}, w.now / kMs + i);
      EXPECT(g.khz(plan().target), 3072000);
    }
  }
  // Without the callbacks a pass sets it, and is asked for once.
  pass(false);
  const auto before = gActivityKicks;
  EXPECT(write(hold, 1000), 0);
  w.now += 6 * kMs;
  gCpuHoldCall->func(nullptr, nullptr);
  EXPECT(gActivityKicks - before, 1);
  EXPECT(hostDelayedCalls[gCpuHoldCall] == gCpuHold.until(), true);
  pass();

  // The level: the fastest at or under the word, all of the table, also in a running lease.
  w.now += 20 * kMs;
  const struct { int mhz; unsigned c0, c1; } levels[] = {{2745, 2745, 2649}, {2400, 2400, 2246}, {300, 384, 1017}, {0, 384, 1017}, {5000, 3532, 0}, {3072, 3072, 3072}};
  for (const auto &l : levels) {
    EXPECT(write(level, l.mhz), 0);
    w.now += 6 * kMs;
    cpuHoldApply();
    BOTH(l.c0, l.c1 ? l.c1 : sched.domains[1].table->levels[sched.domains[1].policy.ceiling].khz / 1000);
  }
  for (int bad : {-1, 5001}) EXPECT(write(level, bad), EINVAL);
  EXPECT(read(level), 3072);

  // The tablet's sleep: parked clusters stay where they are, so the clocks are down before; nothing starts until it is awake.
  w.now += 20 * kMs;
  EXPECT(write(hold, 10000), 0);
  BOTH(3072, 3072);
  gT->setPowerState(pianopower::kOff, nullptr);
  BOTH(384, 1017);
  EXPECT(read(hold), 0);
  EXPECT(hostDelayedCalls.count(gCpuHoldCall), 0u);
  EXPECT(write(hold, 1000), EBUSY);
  EXPECT(read(hold), 0);
  gT->setPowerState(pianopower::kOn, nullptr);
  EXPECT(read(hold), 0);
  EXPECT(write(hold, 1000), 0);
  EXPECT(read(hold), 1000);
  EXPECT(write(hold, 0), 0);
}
}  // namespace

int main()
{
  Result result{};
  gResult = &result;
  boot();
  loop(w.now + 1500 * kMs);
  highPowerDemand(false);
  highPowerDemand(true);
  highPowerDemand(true, true);
  sceneLimits();
  protection();
  invalidRange();
  refusal();
  missedDeadline();
  dramHoldSysctl();
  cpuHoldSysctl();
  if (result.failed[0]) std::printf("model failure: %s\n", result.failed);
  EXPECT(result.failed[0], 0);
  std::printf("scene: %u checks, %u failures\n", sceneChecks, failures);
  return failures != 0;
}
