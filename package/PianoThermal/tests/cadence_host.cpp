// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of what decides when the thermal thread wakes: Cadence.h (the sweep clock, the guard's load reason, the wait) and the
// deadlines the other parts give it (a burst's end, a pending DDR vote drop, readings of the battery at uneven intervals). The whole
// thread runs in thermal_events.cpp.
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. cadence_host.cpp -o /tmp/cadence_host && /tmp/cadence_host
#include "Cadence.h"
#include "Perf.h"
#include "../PianoPower/CpuIcc.h"
#include <cstdio>
#include <memory>
#include <random>

using namespace pianothermal;

static unsigned checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

constexpr uint64_t ms = 1000000ull;

static SweepClock clockAt(uint64_t now, const SweepNeed &need = {})
{
  SweepClock c;
  c.configure(5, 5000);
  c.swept(now);
  c.settle(now, need);
  return c;
}

[[gnu::noinline]] static void testReasons()
{
  SweepClock c;
  c.configure(5, 5000);
  CHECK(c.due(10 * ms, true, true, true) == Sweep::start);
  c = clockAt(1000 * ms);
  CHECK(c.next() == 6000 * ms && c.periodMs() == 5000);
  for (const uint64_t at : {1000ull, 1005ull, 1100ull, 3000ull, 5999ull}) {
    CHECK(c.due(at * ms, false, false, true) == Sweep::none);   // whoever woke the thread
    CHECK(c.due(at * ms, false, true, false) == Sweep::irq);
  }
  CHECK(c.due(6000 * ms, false, false, false) == Sweep::rest);
  CHECK(c.due(999 * ms, false, false, false) == Sweep::start);   // the clock went back: read
  // a polled trip: 5 ms, from sweep to sweep
  c = clockAt(1000 * ms, {.trip = true, .guard = true, .warm = true});
  CHECK(c.periodMs() == 5 && c.next() == 1005 * ms);
  CHECK(c.due(1004 * ms, false, false, true) == Sweep::none && c.due(1005 * ms, false, false, false) == Sweep::trip);
  for (unsigned i = 0; i < kSweeps; ++i) CHECK(sweepName(Sweep(i))[0] != '?');
}

[[gnu::noinline]] static void testGuard()
{
  // Load appears at rest: the first guard 50 ms later, and only if there is still load then.
  SweepClock c = clockAt(1000 * ms);
  c.settle(2000 * ms, {.guard = true});
  CHECK(c.next() == 2050 * ms && c.periodMs() == 100);
  CHECK(c.due(2049 * ms, false, false, true) == Sweep::none);
  SweepClock gone = c;
  CHECK(gone.due(2050 * ms, false, false, false) == Sweep::none);
  gone.settle(2050 * ms, {});
  CHECK(gone.next() == 6000 * ms && gone.periodMs() == 5000);
  CHECK(c.due(2050 * ms, false, false, true) == Sweep::guard);
  c.swept(2050 * ms);
  c.settle(2050 * ms, {.guard = true});
  CHECK(c.next() == 2150 * ms);                                   // then every 100 ms, from its own last sweep
  c.settle(2100 * ms, {.guard = true});                           // other passes in between do not move it
  c.settle(2149 * ms, {.guard = true});
  CHECK(c.next() == 2150 * ms && c.due(2150 * ms, false, false, true) == Sweep::guard);
  // An interrupt's sweep counts as the guard's: the next is 100 ms after it.
  c.swept(2120 * ms);
  c.settle(2120 * ms, {.guard = true});
  CHECK(c.next() == 2220 * ms);
  // A trip is reached: 50 ms from the last sweep, whatever the load does.
  c.swept(3000 * ms);
  c.settle(3000 * ms, {.guard = true, .warm = true});
  CHECK(c.next() == 3050 * ms && c.periodMs() == 50 && c.due(3050 * ms, false, false, false) == Sweep::guard);
  // The trip is left while the load goes on: 100 ms again.
  c.swept(3050 * ms);
  c.settle(3050 * ms, {.guard = true});
  CHECK(c.next() == 3150 * ms);
  // The reason gone at the end of a pass: no guard at all.
  c.settle(3060 * ms, {});
  CHECK(c.next() == 8050 * ms);
}

// Whatever happens between sweeps, in random order: while a reason holds, two sweeps are never further apart than its period (plus the
// first guard's 50 ms), at rest never further than 5 s; and nothing but the listed reasons makes one due.
[[gnu::noinline]] static void testGaps()
{
  auto rngStorage = std::make_unique<std::mt19937>(86);
  auto &rng = *rngStorage;
  SweepClock c = clockAt(0);
  SweepNeed need;
  uint64_t now = 0, last = 0, since = 0;   // since: the present need holds
  unsigned sweeps[kSweeps] = {}, early = 0, late = 0;
  for (unsigned i = 0; i < 200000; ++i) {
    // the thread sleeps to the clock's own time, or something else wakes it before
    const uint64_t next = c.next() > now ? c.next() : now;
    now = rng() % 3 ? next : now + (next - now) * (rng() % 1000) / 1000;
    const bool irq = rng() % 50 == 0;
    const Sweep why = c.due(now, false, irq, need.guard);
    ++sweeps[unsigned(why)];
    if (why != Sweep::none) {
      const uint64_t gap = now - last, held = now - since;
      if (!irq && why == Sweep::rest && gap < 5000 * ms) ++early;
      if (!irq && why == Sweep::guard && gap < (need.warm ? 50 : 50) * ms) ++early;
      const uint64_t most = need.trip ? 5 : need.warm ? 50 : need.guard ? 100 : 5000;
      if (gap > most * ms && held > most * ms) ++late;
      c.swept(now);
      last = now;
    }
    if (rng() % 4 == 0) {
      const SweepNeed was = need;
      need.warm = rng() % 3 == 0;
      need.trip = need.warm && rng() % 2;
      need.guard = rng() % 2;
      if (was.warm != need.warm || was.trip != need.trip || was.guard != need.guard) since = now;
    }
    c.settle(now, need);
  }
  CHECK(!early && !late);
  CHECK(sweeps[unsigned(Sweep::guard)] > 1000 && sweeps[unsigned(Sweep::trip)] > 1000 && sweeps[unsigned(Sweep::rest)] > 1000 &&
        sweeps[unsigned(Sweep::irq)] > 1000 && sweeps[unsigned(Sweep::none)] > 1000 && !sweeps[unsigned(Sweep::start)]);
}

[[gnu::noinline]] static void testAtWork()
{
  AtWork w;
  CHECK(!w.on() && !w.update(199) && w.update(200) && w.update(150) && w.on() && !w.update(149) && !w.update(199) && w.update(1000));
}

[[gnu::noinline]] static void testWait()
{
  Wake w(1000 * ms);
  w.at(0);                                             // no deadline
  CHECK(w.ms(1000 * ms) == 3600000);
  w.at(6000 * ms);
  CHECK(w.ms(1000 * ms) == 5000 && w.ms(1000 * ms + 1) == 5000 && w.ms(1001 * ms) == 4999);
  w.in(100 * ms);
  CHECK(w.ms(1000 * ms) == 100 && w.ms(1099 * ms + 1) == 1 && w.ms(1100 * ms) == 1 && w.ms(2000 * ms) == 1);
  w.at(1200 * ms);
  CHECK(w.ms(1000 * ms) == 100);                       // the earliest stays
  CHECK(w.coalesce(1000 * ms) && w.nap(1000 * ms).ms == 100 && w.nap(1000 * ms).coalesce);
  // an exact deadline: no leeway for a wait that would pass it, and none needed for one that ends well before it
  Wake e(0);
  e.at(1000 * ms, true);
  CHECK(e.ms(0) == 1000 && !e.coalesce(0) && e.coalesce(999 * ms + 1));   // 1 ms waits take no leeway
  e.at(900 * ms);                                      // a sweep 100 ms before it: 900 + 112 ms would pass it
  CHECK(e.ms(0) == 900 && !e.coalesce(0));
  Wake f(0);
  f.at(1000 * ms, true);
  f.at(800 * ms);                                      // 800 + 100 ms ends before it
  CHECK(f.ms(0) == 800 && f.coalesce(0));
  Wake g(0);
  g.at(0, true);                                       // no deadline
  CHECK(g.coalesce(0));
  // PianoPower's reading: due at the first pass, then a second after the last (5 ms early with a pass that is there anyway)
  CHECK(BatteryRead::due(5 * ms, 0, false));           // none yet
  CHECK(!BatteryRead::due(1994 * ms, 1000 * ms, false) && BatteryRead::due(1995 * ms, 1000 * ms, false) && BatteryRead::next(1000 * ms) == 2000 * ms);
  CHECK(BatteryRead::due(999 * ms, 1000 * ms, false));  // a clock that went back
  CHECK(BatteryRead::due(1001 * ms, 1000 * ms, true));  // with a sweep
  CHECK(BatteryRead::withSweep(Sweep::rest) && BatteryRead::withSweep(Sweep::guard) && BatteryRead::withSweep(Sweep::irq) &&
        BatteryRead::withSweep(Sweep::start) && !BatteryRead::withSweep(Sweep::trip) && !BatteryRead::withSweep(Sweep::none));
}

[[gnu::noinline]] static void testDeadlines()
{
  // a burst ends by its window: the thread is told when
  perf::BurstConfig bc;
  perf::Burst b;
  CHECK(!b.endsAtMs(bc.windowMs));
  bc.khz = 4204800;
  CHECK(b.tick(bc, 1000, true, true, true, 30000) && b.endsAtMs(bc.windowMs) == 1000 + bc.windowMs);
  CHECK(b.tick(bc, 999 + bc.windowMs, true, true, true, 30000) && !b.tick(bc, 1000 + bc.windowMs, true, true, true, 30000));
  CHECK(!b.endsAtMs(bc.windowMs));
  // a DDR vote's drop: pending until its hold is over, taken by an update at that time without a new sample
  cpuicc::Demand d;
  const uint32_t top = d.update(1000 * ms, true, true, 900, 900, false);
  CHECK(!d.dropAt());
  CHECK(d.update(1100 * ms, true, true, 0, 0, false) == top && d.dropAt() > 1100 * ms);
  const uint64_t at = d.dropAt();
  CHECK(d.update(at - 1, true, false, -1, 0, false) == top && d.dropAt() == at);
  CHECK(d.update(at, true, false, -1, 0, false) < top && !d.dropAt());
}

// The battery-balance verdict must not depend on how often the thread passes: the same current read every second, or (at rest) at
// uneven intervals up to 5.6 s, drops the release at the same time, one reading late at most.
[[gnu::noinline]] static void testBalance()
{
  using namespace perf;
  auto rngStorage = std::make_unique<std::mt19937>(1223);
  auto &rng = *rngStorage;
  const BalanceConfig c;
  for (unsigned run = 0; run < 200; ++run) {
    auto even = std::make_unique<BalanceGate>(), uneven = std::make_unique<BalanceGate>();
    // charging, then a drain of a random strength under a random state of charge, then charging
    const int32_t drain = -150 - int32_t(rng() % 1500), soc = 30 + int32_t(rng() % 45);
    const uint64_t from = 40000 + rng() % 100000, to = from + 100000 + rng() % 100000, end = to + 100000;
    const auto current = [&](uint64_t t) { return t < from ? 500 : t < to ? drain : 400; };
    const bool drops = drain < -(soc >= int32_t(c.dropPct) ? c.graceMa : c.deadbandMa);
    uint64_t drop[2] = {}, back[2] = {};
    unsigned which = 0;
    for (BalanceGate *g : {even.get(), uneven.get()}) {
      bool was = true;
      for (uint64_t t = 1000; t < end; t += which ? 100 + rng() % 5500 : 1000) {
        const bool r = g->update(t, true, 27000, soc, true, current(t), c);
        if (was && !r && !drop[which]) drop[which] = t;
        if (!was && r && !back[which]) back[which] = t;
        was = r;
      }
      ++which;
    }
    CHECK(drops == (drop[0] != 0) && drops == (drop[1] != 0));
    if (!drops) continue;
    CHECK(drop[0] >= from + c.windowMs && drop[0] <= from + c.windowMs + 2000);
    CHECK(drop[1] >= from + c.windowMs && drop[1] <= from + c.windowMs + 2 * 5600);
    CHECK(back[0] >= to + c.returnMs && back[1] >= to + c.returnMs && back[1] <= to + c.returnMs + 2 * 5600);
  }
  // one early strong reading does not weigh as much as a long weak one
  auto g = std::make_unique<BalanceGate>();
  g->update(1000, true, 27000, 60, true, -4000, c);
  for (uint64_t t = 1100; t <= 1500; t += 100) g->update(t, true, 27000, 60, true, -4000, c);
  for (uint64_t t = 6500; t <= 61500; t += 5000) g->update(t, true, 27000, 60, true, -200, c);
  int32_t mean = 0;
  CHECK(g->mean(61500, c.windowMs, mean) && mean > -320 && mean < -200);
}

int main()
{
  testReasons();
  testGuard();
  testGaps();
  testAtWork();
  testWait();
  testDeadlines();
  testBalance();
  if (failures) {
    std::printf("cadence_host: %u of %u FAILED\n", failures, checks);
    return 1;
  }
  std::printf("cadence_host: %u checks passed\n", checks);
  return 0;
}
