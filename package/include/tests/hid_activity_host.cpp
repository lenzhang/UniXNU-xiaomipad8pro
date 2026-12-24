// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Host test of package/include/PianoHidActivity.h: the user-activity tickle a device gives IOHIDSystem after a report macOS took is
// at most one per device per 100 ms, whatever the report rate and whichever threads deliver.
// Built with hid_delivery_host.cpp by run-hid-activity-host.sh (ASan/UBSan); not standalone (scripts/ci/self-tests.skip).
#include <algorithm>
#include <initializer_list>
#include <atomic>
#include <mutex>
#include <stdint.h>
#include <stdio.h>
#include <thread>
#include <utility>
#include <vector>
#include "PianoHidActivity.h"

static int failures;
#define CHECK(c) do { if (!(c)) { ++failures; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

// The model's clock and IOHIDSystem: every tickle with its type and its sender, in the order they were made.
static uint64_t gNowNs = 3600000000000ull;   // an hour up: a fresh limiter's zero is never the time
static std::vector<std::pair<int32_t, void *>> gTickles;
static std::mutex gTickleLock;

static uint64_t clockNs() { return gNowNs; }
static void countTickle(int32_t type, void *sender)
{
  std::lock_guard<std::mutex> hold(gTickleLock);
  gTickles.emplace_back(type, sender);
}

static const uint64_t kMs = 1000000ull, kGap = pianohid::UserActivity::kMinGapNs;

static void taken()
{
  CHECK(kGap == 100ull * kMs);
  CHECK(pianohid::UserActivity::kNullEvent == 0);   // NX_NULLEVENT
  int a, b;
  pianohid::UserActivity touch(countTickle, clockNs);
  // the first report tickles, with what it was given
  touch.tickle(&a);
  CHECK(gTickles.size() == 1 && touch.sent() == 1);
  CHECK(gTickles[0].first == 0 && gTickles[0].second == static_cast<void *>(&a));
  // 99,999,999 ns later: nothing
  gNowNs += kGap - 1;
  touch.tickle(&a);
  CHECK(gTickles.size() == 1 && touch.sent() == 1);
  // at 100 ms: the second, with its own sender, and its gap runs from it
  gNowNs += 1;
  touch.tickle(&b);
  CHECK(gTickles.size() == 2 && touch.sent() == 2);
  CHECK(gTickles[1].first == 0 && gTickles[1].second == static_cast<void *>(&b));
  gNowNs += kGap - 1;
  touch.tickle(&a);
  CHECK(gTickles.size() == 2);
  gNowNs += 1;
  touch.tickle(&a);
  CHECK(gTickles.size() == 3);
  // a long quiet stretch, then two reports: one tickle, never a catch-up
  gNowNs += 3600ull * 1000 * kMs;
  touch.tickle(&a);
  touch.tickle(&a);
  CHECK(gTickles.size() == 4 && touch.sent() == 4);
}

static void fresh()
{
  // a device whose first report lands at the clock's start is not "inside a gap": it tickles, and the next 100 ms are its gap
  gTickles.clear();
  gNowNs = 0;
  pianohid::UserActivity touch(countTickle, clockNs);
  touch.tickle(nullptr);
  touch.tickle(nullptr);
  CHECK(gTickles.size() == 1 && touch.sent() == 1);
  gNowNs = pianohid::UserActivity::kMinGapNs - 1;
  touch.tickle(nullptr);
  CHECK(gTickles.size() == 1);
  gNowNs += 1;
  touch.tickle(nullptr);
  CHECK(gTickles.size() == 2);
}

static void perDevice()
{
  gTickles.clear();
  gNowNs = 3600000000000ull;
  pianohid::UserActivity keys(countTickle, clockNs), pad(countTickle, clockNs);
  int k, p;
  // two devices in the same instant: each ticks for itself, once
  keys.tickle(&k);
  pad.tickle(&p);
  keys.tickle(&k);
  pad.tickle(&p);
  CHECK(gTickles.size() == 2 && keys.sent() == 1 && pad.sent() == 1);
  CHECK(gTickles[0].second == static_cast<void *>(&k) && gTickles[1].second == static_cast<void *>(&p));
  // one device's gap never holds the other's
  gNowNs += 50 * kMs;
  pad.tickle(&p);
  CHECK(gTickles.size() == 2);
  gNowNs += 50 * kMs;
  keys.tickle(&k);
  CHECK(gTickles.size() == 3 && keys.sent() == 2 && pad.sent() == 1);
  pad.tickle(&p);
  CHECK(gTickles.size() == 4 && pad.sent() == 2);
  gNowNs += kGap - 1;
  pad.tickle(&p);
  keys.tickle(&k);
  CHECK(gTickles.size() == 4);
  gNowNs += 1;
  pad.tickle(&p);
  keys.tickle(&k);
  CHECK(gTickles.size() == 6 && keys.sent() == 3 && pad.sent() == 3);
}

// A stream at hz for one second: every tickle is a full gap after the one before, and about ten a second get through.
static void stream(unsigned hz)
{
  gTickles.clear();
  const uint64_t start = 3600000000000ull;
  gNowNs = start;
  pianohid::UserActivity touch(countTickle, clockNs);
  const uint64_t period = 1000000000ull / hz;
  uint64_t lastAt = 0;
  size_t seen = 0;
  unsigned n = 0;
  for (gNowNs = start; n < hz; gNowNs += period, ++n) {
    touch.tickle(&n);
    if (gTickles.size() != seen) {
      if (seen) CHECK(gNowNs - lastAt >= kGap);
      seen = gTickles.size();
      lastAt = gNowNs;
    }
  }
  CHECK(n == hz);
  CHECK(touch.sent() == gTickles.size());
  CHECK(gTickles.size() >= 9 && gTickles.size() <= 11);
  // the stream over: the gap from the last tickle still rules; a nanosecond past it two reports are one tickle
  const size_t inStream = gTickles.size();
  gNowNs = lastAt + kGap - 1;
  touch.tickle(&n);
  CHECK(gTickles.size() == inStream);
  gNowNs += 1;
  touch.tickle(&n);
  touch.tickle(&n);
  CHECK(gTickles.size() == inStream + 1 && touch.sent() == gTickles.size());
}

// Eight threads of one device; every clock read, from whichever thread, is a millisecond after the one before it. Each tickle
// records the time its own thread read (thread_local), so the times are the claims' own: sorted, no two are closer than the gap.
static std::atomic<uint64_t> gSharedMs;
static thread_local uint64_t tReadNs;
static std::vector<uint64_t> gTimes;   // the claim time of every tickle, threads() below
static uint64_t sharedClock()
{
  tReadNs = gSharedMs.fetch_add(1) * kMs;
  return tReadNs;
}
static void countTimedTickle(int32_t type, void *sender)
{
  std::lock_guard<std::mutex> hold(gTickleLock);
  gTimes.push_back(tReadNs);
  gTickles.emplace_back(type, sender);
}

static void threads()
{
  gTickles.clear();
  gTimes.clear();
  gSharedMs = 3600000;
  pianohid::UserActivity touch(countTimedTickle, sharedClock);
  std::vector<std::thread> workers;
  for (unsigned t = 0; t < 8; ++t)
    workers.emplace_back([&] { for (unsigned i = 0; i < 20000; ++i) touch.tickle(&t); });
  for (std::thread &w : workers) w.join();
  // one tickle per claim, one claim per tickle
  CHECK(touch.sent() == gTickles.size() && gTimes.size() == gTickles.size());
  std::sort(gTimes.begin(), gTimes.end());
  for (size_t i = 1; i < gTimes.size(); ++i) CHECK(gTimes[i] - gTimes[i - 1] >= kGap);
  // 160,000 ms of clock: the limiter neither starves (1600 is the ideal) nor floods (160,000 would be no limiter)
  CHECK(gTimes.size() >= 1400 && gTimes.size() <= 1600);
}

// ContactActivity alone (hid_delivery_host.cpp has it behind the two devices that use it).
static void contacts()
{
  using C = pianohid::ActivityContact;
  pianohid::ContactActivity<2> a;
  unsigned asked = 0;
  bool open = true;   // what the limiter answers
  const auto report = [&](std::initializer_list<C> c) {
    const unsigned before = asked;
    a.user(c.begin(), unsigned(c.size()), 10, 20, [&] { ++asked; return open; });
    return asked - before;
  };
  CHECK(report({}) == 0);
  CHECK(report({{7, 100, 100}}) == 1);
  // each axis has its own distance, measured from where the contact last counted, not from the last report
  CHECK(report({{7, 109, 119}}) == 0 && report({{7, 91, 81}}) == 0 && report({{7, 110, 100}}) == 1);
  CHECK(report({{7, 101, 100}}) == 0 && report({{7, 101, 120}}) == 1);
  // refused by the limiter: the way stays owed until a tickle goes out, also when the finger has stopped
  open = false;
  CHECK(report({{7, 200, 120}}) == 1 && report({{7, 200, 120}}) == 1);
  open = true;
  CHECK(report({{7, 200, 120}}) == 1 && report({{7, 200, 120}}) == 0);
  // owed also when it has come back meanwhile; counted, it rests where it is
  open = false;
  CHECK(report({{7, 240, 120}}) == 1 && report({{7, 200, 120}}) == 1);
  open = true;
  CHECK(report({{7, 200, 120}}) == 1 && report({{7, 200, 120}}) == 0);
  // one that moves takes nothing from one that creeps: each has its own position
  CHECK(report({{7, 200, 120}, {8, 0, 0}}) == 1);
  CHECK(report({{7, 206, 120}, {8, 50, 0}}) == 1 && report({{7, 210, 120}, {8, 50, 0}}) == 1);
  // the order of the contacts does not matter; one lift is one, and so is a lift with a landing in the same report
  CHECK(report({{8, 50, 0}, {7, 210, 120}}) == 0);
  CHECK(report({{8, 50, 0}}) == 1 && report({{8, 50, 0}}) == 0 && report({{9, 50, 0}}) == 1);
  // more contacts than it holds: the rest are not counted, and nothing repeats
  CHECK(report({{9, 50, 0}, {1, 0, 0}, {2, 0, 0}}) == 1 && report({{9, 50, 0}, {1, 0, 0}, {2, 0, 0}}) == 0);
  // the driver's release ends them unasked, and the next report's contacts are new
  const unsigned before = asked;
  a.driver();
  CHECK(asked == before && report({}) == 0 && report({{9, 50, 0}}) == 1);
}

int main()
{
  taken();
  fresh();
  perDevice();
  stream(120);
  stream(240);
  stream(90);   // a cover trackpad's report rate
  threads();
  contacts();
  if (failures) {
    fprintf(stderr, "hid_activity_host: %d failure(s)\n", failures);
    return 1;
  }
  puts("hid_activity_host: ok");
  return 0;
}
