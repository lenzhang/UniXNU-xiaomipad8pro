// SPDX-License-Identifier: BSD-2-Clause-Patent
// Build with decay_host.py. Replay the registered callbacks, one tick per us.
// Keep the thread's own history separate from anything busy on its next CPU.
#include "fixture.h"

namespace {
unsigned expectations, failures;
void expect(bool ok, unsigned line = __builtin_LINE())
{
  ++expectations;
  if (!ok) {
    std::fprintf(stderr, "failed expectation at line %u\n", line);
    ++failures;
  }
}

constexpr uint32_t high = kUtilOne, low = high / 4;
constexpr uint64_t frame = 8333;
uint64_t at = 1000;

void replay(const char *name, unsigned cpu, uint64_t gap, uint64_t wait, bool slept)
{
  ThreadLoad t{};
  t.stamp = at;
  t.util = t.fiUtil = low;
  t.fiEst = high;
  perfcontrol_thread_data user{7, &t};
  // Outgoing latency belongs to an earlier dispatch. It must not decide this gap.
  user.scheduling_latency_at_same_basepri = wait ? 0 : gap;
  switchAt(0, at, user, idle);
  const auto out = t.fiEst;
  user.scheduling_latency_at_same_basepri = wait;
  at += gap;
  switchAt(cpu, at, idle, user);
  const uint32_t raw = uint32_t(std::lround(low * std::exp2(-double(gap) / halfLife)));
  expect(out == high);
  expect(t.stamp == at && t.util == t.fiUtil && std::abs(int(t.util) - int(raw)) <= 4);
  const auto expected = slept ? high - (high - low) / 4 : high;
  expect(t.fiEst == expected);
  std::printf("%-15s cpu=0->%u gap=%llu wait=%llu util=%u fi=%u out=%u est=%u\n", name, cpu,
              (unsigned long long)gap, (unsigned long long)wait, t.util, t.fiUtil, out, t.fiEst);
  quantum(cpu, at + 100, user);
  expect(t.stamp == at && t.fiUtil == t.util && t.fiEst == expected);
  switchAt(cpu, at + 200, user, idle);
  at += 40 * halfLife;  // independent core histories
}

// Several short preemptions before migration. The remaining 120 Hz frame
// budget is evaluated at the first request, without assuming any later boost.
void interrupted()
{
  ThreadLoad t{}, other{};
  t.stamp = at;
  t.util = t.fiUtil = low;
  t.fiEst = high;
  perfcontrol_thread_data user{7, &t}, worker{2, &other};
  const auto start = at;
  switchAt(0, at, idle, user);
  for (unsigned i = 0; i < 4; ++i) {
    switchAt(0, at += 100, user, worker);
    user.scheduling_latency_at_same_basepri = 300;
    switchAt(0, at += 300, worker, user);
    expect(t.fiEst == high);
  }
  switchAt(0, at += 100, user, idle);
  at += 300;
  switchAt(6, at, idle, user);
  const auto khz = request(6, at, 1017600, 4320000);
  // 3,072 MHz x one frame of remaining work (first Weather window).
  const bool late = uint64_t(khz) * (frame - (at - start)) < 3072000 * frame;
  std::printf("interrupted     util=%u fi=%u est=%u request_khz=%u budget_us=%llu late=%u/1\n",
              t.util, t.fiUtil, t.fiEst, khz, (unsigned long long)(frame - (at - start)), unsigned(late));
  expect(t.fiEst == high && khz == 4320000 && !late);
  const auto resumed = at;
  quantum(6, at += halfLife, user);
  expect(t.stamp == resumed);
  switchAt(6, at += 39 * halfLife, user, idle);
  expect(t.fiUtil == high && t.util == high && t.fiEst == high);
  std::printf("sustained       util=%u fi=%u est=%u\n", t.util, t.fiUtil, t.fiEst);
}

void clockAndRounding()
{
  // Cross 32 bits between dispatches. Delay callback delivery independently
  // of the event stamps, like a busy interrupt path. Neither delay is work.
  at = (uint64_t(1) << 32) - halfLife;
  ThreadLoad t{};
  t.stamp = at;
  t.util = high / 2;
  t.fiUtil = low;
  perfcontrol_thread_data user{7, &t};
  switchAt(0, at, idle, user);
  at += halfLife;
  nowUs = at + 700;
  installed->csw(CONTEXT_SWITCH, 0, at, 0, &user, nullptr, nullptr, nullptr);
  expect(t.stamp == at && t.util == 3 * high / 4 && t.fiUtil == 5 * high / 8);
  expect(t.fiEst == t.fiUtil);  // immediate rise
  at += halfLife;
  user.scheduling_latency_at_same_basepri = halfLife;
  nowUs = at + 1300;
  installed->csw(CONTEXT_SWITCH, 6, at, 0, nullptr, &user, nullptr, nullptr);
  expect(t.stamp == at && t.util == 3 * high / 8 && t.fiUtil == 5 * high / 16);
  expect(t.fiEst == 5 * high / 8);
  switchAt(6, at, user, idle);

  for (unsigned lead : {high / 100 - 1, high / 100}) {
    t.fiEst = t.fiUtil + lead;
    const auto before = t.fiEst;
    // One tick outside the reported wait. Take the step before raw decay.
    user.scheduling_latency_at_same_basepri = halfLife - 1;
    switchAt(6, at += halfLife, idle, user);
    expect(t.fiEst == before - (lead < high / 100 ? 0 : lead / 4));
    switchAt(6, at, user, idle);
  }
}
}  // namespace

int main()
{
  prepare();
  replay("equal", 0, 0, 0, false);
  replay("runnable", 0, 4000, 4000, false);
  replay("migration", 6, 4000, 4000, false);
  replay("sleep", 0, 4000, 0, true);
  replay("sleep+queue", 6, 4000, 500, true);
  replay("overlap", 6, 4000, 4100, false);
  replay("long wait", 0, 40 * halfLife, 40 * halfLife, false);
  replay("long sleep", 0, 40 * halfLife, 0, true);
  interrupted();
  clockAndRounding();
  std::printf("decay_host: %u failed of %u expectations, %u harness checks passed\n", failures, expectations, checks);
  return failures != 0;
}
