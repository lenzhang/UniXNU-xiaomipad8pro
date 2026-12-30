// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Origin: yzddmr6/onepluspad-2pro-macos drivers/soc/thermal/tests/{registered_callbacks.inc,envelope_governor.cpp}
// Use the registered Piano callbacks, each domain's real FastChannel writer and a delayed event clock.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wreturn-type"
#pragma clang diagnostic ignored "-Wunused-function"
#define main schedutilHostMain
#include <tests/schedutil_host.cpp>
#undef main
#pragma clang diagnostic pop

namespace {
#include "StorageVote.inc"
unsigned expectations, failed;
#define EXPECT(x) do { ++expectations; if (!(x)) { ++failed; std::fprintf(stderr, "%d: %s\n", __LINE__, #x); } } while (0)
using namespace schedutil;

void handoff()
{
  ThreadLoad a{1, 0, 0, 0}, b = a, c = a, d = a;
  perfcontrol_thread_data bg{PERFCONTROL_CLASS_BACKGROUND, &a}, util{PERFCONTROL_CLASS_UTILITY, &b};
  perfcontrol_thread_data first{6, &c}, second{7, &d};
  auto &core = scheduler.cores[0];
  auto &ds = scheduler.domains[0];
  ds.policy.floor = 2;
  switchAt(0, 1000, idle, bg);
  EXPECT(ds.current == 2);
  ds.policy.floor = 0;
  switchAt(0, 1200, bg, util);   // down limited: 200 us after the rise (5 ms down limit)
  EXPECT(ds.current == 2 && words[0] == 30);
  switchAt(0, 1400, util, idle); // the idle demand asks 0, still under the down limit
  EXPECT(ds.current == 2);
  switchAt(0, 6500, idle, idle); // 5.5 ms after the rise: the fall lands
  EXPECT(!ds.current && words[0] == 10);
  switchAt(0, 6700, idle, util);
  EXPECT(!core.burst && !core.interactiveFloor(nowUs, halfLife) && !ds.current);
  switchAt(0, 6900, util, first);
  switchAt(0, 7100, first, second);
  EXPECT(core.interactiveFloor(nowUs, halfLife) == kInteractiveFloorKhz && ds.current == 1);
  switchAt(0, 12100, second, bg); // 5 ms after the rise at 7100: the fall lands
  EXPECT(!core.interactiveFloor(nowUs, halfLife) && !ds.current);
  switchAt(0, 12300, bg, idle);
  switchAt(0, 14300, idle, first);
  EXPECT(!core.burst && !core.interactiveFloor(nowUs, halfLife));
  switchAt(0, 14500, first, idle);
  for (unsigned i = 0; i < 12; ++i) {
    const uint64_t t = 20000 + 3000 * i;
    switchAt(i % 6, t, idle, bg);
    switchAt(i % 6, t + 150, bg, util);
    switchAt(i % 6, t + 300, util, idle);
    EXPECT(!scheduler.cores[i % 6].burst && !ds.current);
  }
}

void migration()
{
  ThreadLoad heavy{100000, kUtilOne, kUtilOne, kUtilOne}, a{100000, 0, 0, 0}, b = a;
  perfcontrol_thread_data work{7, &heavy}, first{4, &a}, second{5, &b};
  switchAt(0, 100000, idle, work);
  switchAt(0, 100100, work, idle);
  work.scheduling_latency_at_same_basepri = 500;
  switchAt(6, 100600, idle, work);
  auto &ds = scheduler.domains[1];
  auto &core = scheduler.cores[6];
  EXPECT(heavy.fiEst == kUtilOne && ds.current == 3);
  switchAt(6, 100800, work, first);
  EXPECT(core.wall >= kUtilOne * 9 / 10 && core.fi >= kUtilOne * 9 / 10 && ds.current == 3);
  switchAt(6, 105600, first, second);   // 5 ms after the fall's last write
  EXPECT(core.wall < kUtilOne / 2 && ds.current == 0 && words[1] == 10);
  switchAt(6, 105800, second, idle);
}

void saturation()
{
  // A migrated hot thread can saturate even with no time on this core yet.
  const auto full = kUtilOne;
  ThreadLoad hot{300000, full, full / 4, 0};
  perfcontrol_thread_data task{7, &hot};
  auto &ds = scheduler.domains[1];
  switchAt(7, 300000, idle, task);
  EXPECT(ds.current == 3);
  switchAt(7, 300200, task, idle);
  EXPECT(ds.current == 3 && !scheduler.cores[7].interactiveFloor(nowUs, halfLife));
  EXPECT(schedTarget(scheduler, ds, ds.policy, nowUs + halfLife) < 3);
  switchAt(7, 300200 + 10 * halfLife, idle, idle);
  EXPECT(ds.current == 0);
}

void storageRelease()
{
  auto &ds = scheduler.domains[0];
  gStorageFloor.permit(true);
  gStorageFloor.allow(0, 2);
  switchAt(0, 900000, idle, idle);
  nowUs += 1000;
  storageBoost(true);
  EXPECT(ds.current == 2);
  const auto changes = gFcChanges;
  nowUs += 1000;
  storageBoost(false);
  EXPECT(!gStorageFloor.level(0) && ds.current == 2 && gFcChanges == changes);
  switchAt(0, nowUs + 5000, idle, idle);   // the 5 ms down limit after storageBoost(true)'s write
  EXPECT(ds.current == 0 && gFcChanges == changes + 1);
}

void videoRelease()
{
  auto &ds = scheduler.domains[0];
  gVideoFloor.allow(0, 2);
  EXPECT(gVideoFloor.request(true) && !gVideoFloor.level(0));
  gVideoFloor.permit(true);
  nowUs += 1000;
  raiseToBoost(true);
  EXPECT(ds.current == 2 && !gStorageFloor.level(0));
  switchAt(0, nowUs + 6000, idle, idle);
  EXPECT(ds.current == 2);
  storageBoost(true);
  EXPECT(gVideoFloor.request(false) && !gVideoFloor.level(0) && gStorageFloor.level(0) == 2);
  storageBoost(false);
  switchAt(0, nowUs + 6000, idle, idle);
  EXPECT(ds.current == 0);
}

void accounting()
{
  auto &ds = scheduler.domains[1];
  ds.policy.floor = 3;
  ds.since = 2000000;
  ds.accounted = ds.current;
  for (auto &v : ds.levelTime) v = 0;
  const unsigned start = ds.current;
  const auto moves = ds.moves;
  ThreadLoad warm{1, 0, 0, 0};
  perfcontrol_thread_data work{7, &warm};
  nowUs = 2000700;
  installed->csw(CONTEXT_SWITCH, 7, 2000100, 0, &idle, &work, nullptr, nullptr);
  EXPECT(ds.current == 3 && ds.since == nowUs && ds.levelTime[start] == 700);
  EXPECT(channels[1].lastWriteUs == nowUs && ds.moves == moves + 1);
  ds.policy.floor = 0;
  const auto q = gQuantumUpdates, c = gCswUpdates;
  quantum(7, 2000800, work);
  EXPECT(gQuantumUpdates == q && gCswUpdates == c);
  EXPECT(ds.current == 3 && ds.moves == moves + 1);
  switchAt(7, 2005700, work, idle);   // 5 ms after the rise at 2000700: the down limit allows the fall
  EXPECT(ds.current == 0 && ds.levelTime[3] == 5000 && ds.moves == moves + 2);
  EXPECT(gCswUpdates == c + 1);
  nowUs = 2005600;  // a timestamp older than the most recent completed write (2005700)
  ds.policy.floor = 2;
  installed->csw(CONTEXT_SWITCH, 7, 2005800, 0, &idle, &work, nullptr, nullptr);
  EXPECT(ds.current == 0 && ds.moves == moves + 2);
  EXPECT(gCswUpdates == c + 1);
  switchAt(7, 2006200, work, idle);   // 500 us after the fall: the up limit allows the rise
  EXPECT(ds.current == 2 && ds.moves == moves + 3);
}
}

int main()
{
  setup();
  handoff();
  migration();
  saturation();
  storageRelease();
  videoRelease();
  accounting();
  unregisterPerfcontrol(scheduler);
  std::printf("full idle scheduler: %u expectations, %u failures\n", expectations, failed);
  return failed != 0;
}
