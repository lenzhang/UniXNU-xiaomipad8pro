// SPDX-License-Identifier: GPL-2.0-or-later
// Virtual-clock check of the idle thermal sampling budget. The 1 s case is a
// proposal, modeled with and without delivery of the upper-threshold event.
// The threshold stages model detection only. The production governor and the
// sustained critical shutdown decision are exercised by thermal_shutdown_stress_host.
#include "Cluster.h"
#include <array>
#include <cassert>
#include <cstdio>
#include <cstdint>

using namespace pianothermal;
constexpr unsigned minute = 60000;
constexpr unsigned maximumRampDeciPerMs = 2;

struct Ramp {
  unsigned firstFast;
  std::array<unsigned, 3> action;
};

static Ramp fromIdle(unsigned idleMs, bool delivered)
{
  constexpr int earlyDeci = 850;
  constexpr std::array<int, 3> trip = {950, 1150, 1250};
  Ramp result{};
  const unsigned upper = 1 + (earlyDeci - 350) / maximumRampDeciPerMs;
  unsigned poll = idleMs;
  bool pending = delivered;
  while (!result.action.back()) {
    if (pending && upper <= poll) {
      poll = upper;
      pending = false;
    }
    const int temp = 350 + int((poll - 1) * maximumRampDeciPerMs);
    const Poll tier = temp >= earlyDeci ? Poll::fast : Poll::base;
    if (tier == Poll::fast && !result.firstFast) result.firstFast = poll;
    for (size_t i = 0; i < trip.size(); ++i)
      if (temp >= trip[i] && !result.action[i]) result.action[i] = poll;
    poll += tier == Poll::fast ? governorSensorPeriodMs(tier, 5, 250, 5, 100) : idleMs;
  }
  return result;
}

static void show(const char *name, const Ramp &r)
{
  std::printf("%s: fast %u, first %u, CPU cut %u, halt detection %u ms\n",
              name, r.firstFast, r.action[0], r.action[1], r.action[2]);
}

int main()
{
  const unsigned base = governorSensorPeriodMs(Poll::base, 5, 250, 5, 100);
  const unsigned watched = sensorSweepPeriodMs(base, true, Poll::base, Poll::base, true, true, true);
  assert(base == 100 && watched == 250);
  const Ramp oldFallback = fromIdle(base, false);
  const Ramp oldCovered = fromIdle(watched, false);
  const Ramp candidate = fromIdle(1000, true);
  const Ramp lost = fromIdle(1000, false);
  show("100 ms baseline, lost IRQ", oldFallback);
  show("250 ms existing coverage watchdog, lost IRQ", oldCovered);
  show("1 s candidate, delivered IRQ", candidate);
  show("1 s candidate, lost IRQ", lost);
  assert((oldFallback.firstFast == 300 && oldFallback.action == std::array<unsigned, 3>{305, 405, 455}));
  assert((oldCovered.firstFast == 500 && oldCovered.action == std::array<unsigned, 3>{500, 500, 500}));
  assert((candidate.firstFast == 251 && candidate.action == std::array<unsigned, 3>{301, 401, 451}));
  assert((lost.firstFast == 1000 && lost.action == std::array<unsigned, 3>{1000, 1000, 1000}));
  std::printf("sensor-only timer wakes per minute: %u unchanged (%u if existing coverage relaxation applies); rejected 1 s candidate %u\n",
              minute / base, minute / watched, minute / 1000);
}
