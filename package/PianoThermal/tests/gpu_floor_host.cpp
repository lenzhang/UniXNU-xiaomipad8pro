// SPDX-License-Identifier: GPL-2.0-or-later
// c++ -std=c++20 -O2 -Wall -Wextra -Werror gpu_floor_host.cpp -o /tmp/gpu_floor_host && /tmp/gpu_floor_host
// The GPU-active CPU floor policy (GpuActiveFloor.h) and its interaction with the Governor's ceiling (Governor.h):
// engage after the 100 ms window mean reaches the 40 % threshold, not on a 50 ms burst; release after 500 ms below; no
// flapping on a 45/35 % square wave; no AC hold - on strong AC with an idle GPU the floor stays released (S48 measured the
// idle ac-strong hold at +1559 mW drain); strong AC + GPU busy still engages; Low Power never engages; a thermal cap below
// the floor wins. Each tick is 10 ms and carries its own busy time (45 % duty = 4.5 ms busy per tick), so the window mean is
// the duty: a sample's busyNs is the busy time inside the tick, and mean() divides by the fixed 100 ms window.
#include "../GpuActiveFloor.h"
#include "../Governor.h"
#include <cstdint>
#include <cstdio>
#include <memory>

using namespace pianothermal;
using namespace pianothermal::perf;

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #cond); return 1; } } while (0)

int main()
{
  {  // engage once the trailing 100 ms window's mean reaches the threshold (45 % duty -> engage at t=90)
    auto f = std::make_unique<GpuActiveFloor>();
    CHECK(!f->on());
    for (uint64_t t = 0; t <= 100; t += 10) { f->sample(t, 4500000ull); f->update(t, false, false); }
    CHECK(f->on() && f->gpuEngaged());
    CHECK(f->reason() == GpuFloorReason::gpu);
    CHECK(f->avgPermille(100) == 450);
    CHECK(f->engages() == 1 && f->releases() == 0);
    f->update(110, false, false);
    CHECK(f->on() && f->engages() == 1);  // stays engaged, does not count again
  }
  {  // a 50 ms burst at 50 % duty never reaches the 40 % window mean: no engage
    auto f = std::make_unique<GpuActiveFloor>();
    for (uint64_t t = 0; t <= 200; t += 10) {
      f->sample(t, t < 50 ? 5000000ull : 0);  // 5 ms busy per tick for the first 50 ms, then idle
      f->update(t, false, false);
      CHECK(!f->on());
    }
    CHECK(f->engages() == 0);
  }
  {  // release after 500 ms continuously below the threshold (busy ends at t=100, below since t=170)
    auto f = std::make_unique<GpuActiveFloor>();
    for (uint64_t t = 0; t <= 100; t += 10) f->sample(t, 10000000ull);  // 100 % duty
    f->update(100, false, false);
    CHECK(f->on());
    for (uint64_t t = 110; t <= 670; t += 10) {
      f->sample(t, 0);
      f->update(t, false, false);
      CHECK(t < 670 ? f->on() : !f->on());  // below since 170, release at 170 + 500
    }
    CHECK(!f->gpuEngaged());
    CHECK(f->reason() == GpuFloorReason::idle);
    CHECK(f->engages() == 1 && f->releases() == 1);
  }
  {  // no flapping on a 45/35 % square wave: the mean touches the threshold, belowSince_ never runs 500 ms
    auto f = std::make_unique<GpuActiveFloor>();
    int flaps = 0;
    bool prev = false;
    for (uint64_t t = 0; t <= 5000; t += 10) {
      f->sample(t, (t / 50) % 2 ? 3500000ull : 4500000ull);  // 50 ms at 45 %, 50 ms at 35 %, mean 40 %
      f->update(t, false, false);
      if (f->on() != prev) { ++flaps; prev = f->on(); }
    }
    CHECK(flaps == 1);  // engages once at the threshold, never releases
  }
  {  // no AC hold: strong AC with the GPU idle keeps the floor released (the S48 ac-strong hold cost +1559 mW idle);
    // strong AC with the GPU busy >= 40 % still engages, and a subsequent idle releases after 500 ms
    auto f = std::make_unique<GpuActiveFloor>();
    f->update(1000, true, false);
    CHECK(!f->on());
    CHECK(!f->gpuEngaged());
    CHECK(f->reason() == GpuFloorReason::idle);
    for (uint64_t t = 1000; t <= 3000; t += 10) f->update(t, true, false);
    CHECK(!f->on());  // stays released: strong AC alone never engages the floor
    CHECK(f->engages() == 0);
    for (uint64_t t = 3010; t <= 3100; t += 10) {
      f->sample(t, 4500000ull);  // 45 % duty on strong AC
      f->update(t, true, false);
    }
    CHECK(f->on() && f->gpuEngaged());
    CHECK(f->reason() == GpuFloorReason::gpu);
    uint64_t releasedAt = 0;
    for (uint64_t t = 3110; t <= 3700 && !releasedAt; t += 10) {
      f->sample(t, 0);
      f->update(t, true, false);
      if (!f->on()) releasedAt = t;
    }
    CHECK(releasedAt && releasedAt - 3110 >= 500);  // idle releases after 500 ms below the threshold
    CHECK(f->reason() == GpuFloorReason::idle);
    CHECK(f->engages() == 1 && f->releases() == 1);
  }
  {  // Low Power (blocked) never engages and drops an engaged floor at once
    auto f = std::make_unique<GpuActiveFloor>();
    for (uint64_t t = 0; t <= 100; t += 10) f->sample(t, 10000000ull);
    f->update(100, false, true);
    CHECK(!f->on());
    CHECK(f->engages() == 0);
    f->update(200, false, true);
    for (uint64_t t = 210; t <= 2000; t += 10) f->update(t, true, true);  // ac-strong is also blocked
    CHECK(!f->on());
    CHECK(f->reason() == GpuFloorReason::idle);
  }
  {  // counters move; a timestamp at or before the last fed one is ignored; reset restores
    auto f = std::make_unique<GpuActiveFloor>();
    for (uint64_t t = 0; t <= 100; t += 10) f->sample(t, 10000000ull);  // 100 % duty: engage at t=100
    f->update(100, false, false);
    CHECK(f->engages() == 1);
    f->sample(50, 10000000ull);  // stale: ignored (50 <= 100)
    for (uint64_t t = 110; t <= 700; t += 10) { f->sample(t, 0); f->update(t, false, false); }
    CHECK(!f->on());  // below since 200 (the busy sample at 100 leaves the window), release at 700
    CHECK(f->engages() == 1 && f->releases() == 1);
    f->reset();
    CHECK(!f->on() && f->engages() == 0 && f->releases() == 0);
    for (uint64_t t = 10; t <= 40; t += 10) f->sample(t, 10000000ull);  // 100 % duty: engage at t=40
    f->update(40, false, false);
    CHECK(f->on());  // usable again after reset
  }
  {  // a thermal cap below the floor wins: enforce() clamps to the ceiling, the floor never lifts past it
    static const uint32_t levels[] = {1000000, 2000000, 3000000, 3532000};
    auto g = std::make_unique<Governor>();
    GovernorConfig cfg{};
    g->init(CpuMode::govern, cfg, levels, 4, 3, 0);
    g->setBoostFloor(3532000);
    CHECK(g->boostFloorKhz() == 3532000);
    ThermalInput in{};
    in.valid = true;
    in.cut = true;
    in.hottestDeci = 11000;
    g->thermal(in, 100);
    CHECK(g->limit() == 0);
    CHECK(g->enforce(PowerSource::external) == 0);  // the critical cut beats the 3532 MHz floor
    in.cut = false;
    in.hotExcessDeci = -500;
    in.hottestDeci = 12000;
    g->thermal(in, 200);
    CHECK(g->limit() == 0);  // rising, tripped: hold
    in.hottestDeci = 7500;
    in.releaseExcessDeci = -100;
    g->thermal(in, 300);
    CHECK(g->limit() == 3);  // falling under the release point: back to top
    CHECK(g->enforce(PowerSource::external) == 3);  // the floor's level is reachable once the cap releases
  }
  return 0;
}