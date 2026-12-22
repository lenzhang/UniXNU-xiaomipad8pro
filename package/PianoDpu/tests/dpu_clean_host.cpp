// SPDX-License-Identifier: GPL-2.0-or-later
// c++ -std=c++20 -Wall -Wextra -Werror -pthread -I .. dpu_clean_host.cpp -o /tmp/dpu_clean_host && /tmp/dpu_clean_host
// The epoch of one window (DpuClean.h) over a model of the pages' attributes, the CPU caches and the kernel's generation of the
// attributes (k27 0174). The kernel's own half is tested by tooling/k27/test-piano-wimg-generation.py, with this same epoch on top.
#include "DpuClean.h"
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

using namespace pianodpu::flip;
using Action = CleanEpoch::Action;

#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); std::exit(1); } } while (0)

static void testEligibility()
{
  constexpr unsigned mask = 7, wc = 3;
  std::array<unsigned, 3> attrs{wc, wc | 8, wc};
  const auto inspect = [&](unsigned count) {
    return cachePages(count, [](unsigned i) { return i; },
                      [&](unsigned i, unsigned &attr) { attr = attrs[i]; return attr != 0; }, mask, wc);
  };
  CHECK(inspect(3).wc == 3 && inspect(3).allWriteCombined() && !inspect(0).allWriteCombined());
  attrs.back() = 1;
  CHECK(inspect(3).other == 1 && !inspect(3).allWriteCombined());
  attrs.back() = 0;
  CHECK(inspect(3).unknown == 1 && !inspect(3).allWriteCombined());

  CHECK(cleanEligibility(true, kSurfaceWriteCombined, 1) == CleanReason::eligible);
  CHECK(cleanEligibility(true, kSurfaceWriteCombined, UINT64_MAX) == CleanReason::eligible);
  CHECK(cleanEligibility(true, kSurfaceWriteCombined, 0) == CleanReason::generation);
  CHECK(cleanEligibility(false, kSurfaceWriteCombined, 1) == CleanReason::handoff);
  CHECK(cleanEligibility(true, 0, 1) == CleanReason::unknownMode);
  for (auto mode : {0x100u, 0x300u, 0x700u, 0x401u, UINT32_MAX}) CHECK(cleanEligibility(true, mode, 1) == CleanReason::mode);
}

enum Event { walked, whole, range, barrier };

struct Rig {
  CleanEpoch epoch;
  std::vector<Event> events;
  uint64_t generation = 7;
  bool wc = true, failWhole = false, failRange = false;

  CleanEpoch::Result flip(CleanReason reason = CleanReason::eligible)
  {
    events.clear();
    return epoch.prepare(reason, generation, [&] { events.push_back(walked); return wc; },
                         [&](bool all) { events.push_back(all ? whole : range); return all ? !failWhole : !failRange; },
                         [&] { events.push_back(barrier); });
  }
};
using Events = std::vector<Event>;

static void testEpoch()
{
  Rig r;
  CHECK(r.flip().action == Action::initialized && r.epoch.known() && r.events == (Events{walked, whole}));
  for (int i = 0; i < 100; ++i) CHECK(r.flip().action == Action::skipped && r.events == Events{barrier});

  // Another generation, the same pages: read once, cleaned once, then nothing again. A lower value is another one too.
  for (uint64_t next : {uint64_t(8), uint64_t(3), UINT64_MAX}) {
    r.generation = next;
    CHECK(r.flip().action == Action::initialized && r.events == (Events{walked, whole}));
    CHECK(r.flip().action == Action::skipped && r.events == Events{barrier});
  }

  // Pages that are not write-combined: read and cleaned as a whole once for the generation, then each flip cleans its range.
  r.wc = false;
  r.generation = 20;
  CHECK(r.flip().action == Action::initialized && r.events == (Events{walked, whole}));
  for (int i = 0; i < 3; ++i) {
    const auto result = r.flip();
    CHECK(result.action == Action::fallback && result.reason == CleanReason::attributes && r.events == Events{range});
  }
  r.wc = true;   // without a new generation nobody looks: the kernel says when
  CHECK(r.flip().reason == CleanReason::attributes);
  r.generation = 21;
  CHECK(r.flip().action == Action::initialized && r.flip().action == Action::skipped);

  // Whatever the epoch cannot answer cleans the range and forgets the epoch.
  for (auto reason : {CleanReason::handoff, CleanReason::unknownMode, CleanReason::mode, CleanReason::generation}) {
    const auto result = r.flip(reason);
    CHECK(result.action == Action::fallback && result.reason == reason && !r.epoch.known() && r.events == Events{range});
    CHECK(r.flip().action == Action::initialized && r.events == (Events{walked, whole}));
  }

  // The whole-backing clean fails: this flip's range, and the next flip tries again. Both fail: refused.
  r.generation = 22;
  r.failWhole = true;
  auto result = r.flip();
  CHECK(result.action == Action::fallback && result.reason == CleanReason::initialClean && !r.epoch.known());
  CHECK(r.events == (Events{walked, whole, range}));
  r.failRange = true;
  CHECK(r.flip().action == Action::refused && !r.epoch.known());
  CHECK(r.flip(CleanReason::handoff).action == Action::refused && r.events == Events{range});
  r.failWhole = r.failRange = false;
  CHECK(r.flip().action == Action::initialized && r.flip().action == Action::skipped);

  r.epoch = {};   // the window was given to another surface
  CHECK(r.flip().action == Action::initialized);
}

// A change that lands inside a flip: at the walk, or between the walk and the clean. This flip keeps the generation it loaded first, so
// the next one looks again, whatever this one saw.
static void testChangeInsideFlip()
{
  for (bool atWalk : {true, false}) {
    CleanEpoch epoch;
    uint64_t generation = 5;
    bool pagesWc = true;
    unsigned walks = 0, wholes = 0, ranges = 0;
    bool change = true;
    const auto writer = [&] {
      if (!change) return;
      change = false;
      pagesWc = false;
      generation = 6;
    };
    const auto flip = [&] {
      return epoch.prepare(CleanReason::eligible, generation,
                           [&] {
                             ++walks;
                             const bool seen = pagesWc;
                             if (atWalk) writer();
                             return seen;
                           },
                           [&](bool all) {
                             if (!atWalk) writer();
                             ++(all ? wholes : ranges);
                             return true;
                           },
                           [] {});
    };
    CHECK(flip().action == Action::initialized && walks == 1 && wholes == 1);
    CHECK(flip().action == Action::initialized && walks == 2 && wholes == 2);
    CHECK(flip().reason == CleanReason::attributes && walks == 2 && wholes == 2 && ranges == 1);
  }
}

// Flips on one thread, attribute changes on another, as the kernel publishes them (0 before the first page, a new value after the
// last). Model of the hazard: `dirty` is a line a CPU writer left in the cache through a mapping that was cacheable during a change; the DPU
// must not be shown memory behind it. A skip is only right when no such line was made before the flip began.
static void testConcurrent()
{
  constexpr unsigned kPages = 64;
  std::array<std::atomic<bool>, kPages> cacheable{};
  std::atomic<uint64_t> generation{1}, dirtied{0};
  std::atomic<uint64_t> cleaned{0}, flips{0};
  std::atomic<bool> stop{false};

  std::thread writer([&] {
    uint64_t next = 1;
    for (unsigned round = 0; round < 4000; ++round) {
      const bool toCacheable = !(round & 1);
#ifndef MUTATE_NO_BEGIN   // the kernel's begin: without it a skip can miss the writer below, which this test must see
      generation.store(0, std::memory_order_relaxed);
      std::atomic_thread_fence(std::memory_order_release);
#endif
      for (auto &page : cacheable) page.store(toCacheable, std::memory_order_relaxed);
      dirtied.fetch_add(1, std::memory_order_release);   // a CPU writer used the mapping while the pages were changing
      generation.store(++next, std::memory_order_release);
      for (const uint64_t from = flips; flips < from + round % 4;) std::this_thread::yield();   // 0 to 3 flips see this value
    }
    stop = true;
  });

  CleanEpoch epoch;
  uint64_t skips = 0, inits = 0, fallbacks = 0;
  const auto flip = [&] {
    const uint64_t before = dirtied.load(std::memory_order_acquire);   // what was written before this flip was asked for
    const uint64_t now = generation.load(std::memory_order_acquire);
    const auto result = epoch.prepare(cleanEligibility(true, kSurfaceWriteCombined, now), now,
                                      [&] {
                                        bool all = true;
                                        for (auto &page : cacheable) all = !page.load(std::memory_order_relaxed) && all;
                                        return all;
                                      },
                                      [&](bool) {
                                        cleaned = dirtied.load(std::memory_order_acquire);
                                        return true;
                                      },
                                      [] {});
    CHECK(cleaned.load() >= before);   // nothing written before the flip is still only in a cache
    if (result.action == Action::skipped) ++skips;
    else if (result.action == Action::initialized) ++inits;
    else ++fallbacks;
    ++flips;
  };
  while (!stop) flip();
  writer.join();
  flip();
  flip();
  CHECK(epoch.known() && epoch.generation == generation && epoch.writeCombined);
  CHECK(skips && inits);
  std::printf("concurrent: %llu skipped, %llu initialized, %llu fell back\n", static_cast<unsigned long long>(skips),
              static_cast<unsigned long long>(inits), static_cast<unsigned long long>(fallbacks));
}

int main()
{
  testEligibility();
  testEpoch();
  testChangeInsideFlip();
  testConcurrent();
  std::puts("PianoDpu clean epoch host tests: all passed");
}
