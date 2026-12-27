// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// PianoWifi's held log and the helper that prints it, on a virtual clock: the driver's own functions (log_worker_sources.py takes
// their text out of PianoWifi.cpp) in two threads of which one runs at a time, so every run is the same. The console is a model
// that can hold its caller.
//   python3 log_worker_sources.py $T/log_worker.inc && c++ -std=c++20 -Wall -Wextra -Werror -I$T log_worker_host.cpp
#include <algorithm>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

static int failures, scenarioFailures;
#define CHECK(x) do { if (!(x)) { std::printf("    line %d: %s\n", __LINE__, #x); ++scenarioFailures; } } while (0)

// ------------------------------------------------------------------------------------------- two threads and one clock
struct Task {
  std::condition_variable turn;
  uint64_t due = 0;
  const uint32_t *word = nullptr;   // also woken when this moves away from `seen`
  uint32_t seen = 0;
  bool done = true;
};
using thread_t = Task *;
using wait_result_t = int;
static Task ladder, helper;
static Task *running = &ladder;
static std::mutex baton;
static std::thread helperThread;
static uint64_t clockMs;
static unsigned helperWakes;

static uint64_t readyAt(const Task &t)
{
  return t.done ? UINT64_MAX : t.word && *t.word != t.seen ? clockMs : t.due;
}
// The thread that is due first runs; the ladder's before the helper's when both are.
static void handOver(std::unique_lock<std::mutex> &held, Task &self)
{
  Task &next = readyAt(ladder) <= readyAt(helper) ? ladder : helper;
  if (readyAt(next) == UINT64_MAX) {
    std::printf("FAIL both threads sleep for ever\n");
    std::exit(1);
  }
  clockMs = std::max(clockMs, readyAt(next));
  running = &next;
  next.turn.notify_one();
  if (!self.done) self.turn.wait(held, [&] { return running == &self; });
}
static void sleepUntil(uint64_t due, const uint32_t *word = nullptr, uint32_t seen = 0)
{
  std::unique_lock held(baton);
  Task &self = *running;
  self.due = due;
  self.word = word;
  self.seen = seen;
  handOver(held, self);
  if (&self == &helper && word) ++helperWakes;
}
static thread_t current_thread() { return running; }
constexpr int KERN_SUCCESS = 0;
static int kernel_thread_start(void (*entry)(void *, wait_result_t), void *arg, thread_t *out)
{
  helper.done = false;
  helper.due = clockMs;
  helper.word = nullptr;
  helperThread = std::thread([=] {
    std::unique_lock held(baton);
    helper.turn.wait(held, [] { return running == &helper; });
    held.unlock();
    entry(arg, 0);
    held.lock();
    helper.done = true;
    handOver(held, helper);
  });
  *out = &helper;
  return KERN_SUCCESS;
}
static void thread_deallocate(thread_t) {}
static uint64_t nowMs() { return clockMs; }
static void IOSleep(unsigned ms) { sleepUntil(clockMs + ms); }
namespace pianoirq {
struct Waiter {
  uint32_t gen = 0;
  uint32_t now() const { return gen; }
  void kick() { ++gen; }
  void wait(uint32_t seen) { if (gen == seen) sleepUntil(UINT64_MAX, &gen, seen); }
  bool wait(uint32_t seen, uint32_t ms, bool = true)
  {
    if (gen == seen) sleepUntil(clockMs + ms, &gen, seen);
    return gen != seen;
  }
};
}

// ----------------------------------------------------------------------------------------------------------- the console
struct Line { std::string text; uint64_t at; bool byHelper; };
static std::vector<Line> console;
static uint64_t holds;   // how long a line keeps the helper
__attribute__((format(printf, 1, 2))) static void IOLog(const char *f, ...)
{
  char line[600];
  va_list a;
  va_start(a, f);
  vsnprintf(line, sizeof line, f, a);
  va_end(a);
  console.push_back({line, clockMs, running == &helper});
  if (running == &helper && holds) IOSleep(unsigned(holds));
}
static const Line *printed(const std::string &what, unsigned *count = nullptr)
{
  const Line *found = nullptr;
  unsigned n = 0;
  for (const Line &l : console)
    if (l.text.find("PianoWifi: " + what + " [+") != std::string::npos && ++n) found = &l;
  if (count) *count = n;
  return found;
}
static bool onceAtMs(const std::string &what, uint64_t when)
{
  unsigned n = 0;
  const Line *l = printed(what, &n);
  return n == 1 && l->at == when;
}

static struct { uint32_t defer = 1; } gArgs;
static int piano_wifi_stage;
static thread_t gLadderThread;
static unsigned long gStackStart, gStackLeast;
static int gStackLeastAt;
constexpr unsigned long kStackBytes = 16384;
static void stackMark() {}
static unsigned buffers;
static void *IOMallocData(size_t n) { return ++buffers, malloc(n); }
static void IOFreeData(void *p, size_t) { --buffers, free(p); }

#include "log_worker.inc"

// --------------------------------------------------------------------------------------------------------- the scenarios
static void begin()
{
  clockMs = 1000;
  helperWakes = 0;
  holds = 0;
  console.clear();
  gDeferPhase = 0;
  gLevelDeadline = 0;
  deferStart();
  stage(400, "level 4");
  IOSleep(9000);   // its lines are out and the helper sleeps
}
static void end()
{
  holds = 0;
  deferFlush();
  while (!helper.done) IOSleep(1000);
  helperThread.join();
}

static void quietNight()
{
  levelBegin(5, 60000);
  note("a step");
  deferPhase();
  IOSleep(10);
  levelEnd();
  CHECK(printed("a step"));
  IOSleep(2000);
  const unsigned before = helperWakes;
  IOSleep(8 * 3600000u);                 // the radio off, or on with nothing to say
  CHECK(helperWakes == before);
  note("the first word after it");
  const uint64_t said = clockMs;
  IOSleep(5000);
  CHECK(onceAtMs("the first word after it", said + kDeferAgeMs));
  CHECK(helperWakes <= before + 3);
}
static void phaseWithNothingHeld()
{
  // A phase that changed while nothing was held is over: the next lines go out together at their own phase's change.
  deferPhase();
  IOSleep(5000);
  const unsigned before = unsigned(console.size());
  note("first of the new phase");
  IOSleep(10);
  note("second of the new phase");
  IOSleep(10);
  CHECK(console.size() == before);
  deferPhase();
  const uint64_t changed = clockMs;
  IOSleep(3000);
  CHECK(onceAtMs("first of the new phase", changed) && onceAtMs("second of the new phase", changed));
}
static void blockedReader()
{
  // The console holds the helper for 2 s a line, as at boot 4a. The ladder writes on without waiting; every line comes once, in order.
  holds = 2000;
  const uint64_t from = clockMs;
  for (int i = 0; i < 100; ++i) {
    note("line %d of the burst", i);
    if (i % 10 == 9) deferPhase();
    IOSleep(1);
  }
  CHECK(clockMs - from == 100);
  IOSleep(250000);
  uint64_t last = 0;
  for (int i = 0; i < 100; ++i) {
    unsigned n = 0;
    const Line *l = printed("line " + std::to_string(i) + " of the burst", &n);
    CHECK(n == 1 && l->byHelper && l->at >= last);
    if (l) last = l->at;
  }
  CHECK(last <= from + 100 * 2000 + kDeferAgeMs);
  const unsigned idle = helperWakes;
  IOSleep(3600000);
  CHECK(helperWakes == idle);
}
static void blockedReaderOverrun()
{
  // More than the ring holds: the rest is counted, no line that waits is written over.
  holds = 60000;
  for (int i = 0; i < 700; ++i) note("burst %d", i);
  const unsigned dropped = gDeferDropped;
  CHECK(dropped > 0 && dropped < 700);
  holds = 0;
  IOSleep(200000);
  unsigned out = 0;
  for (int i = 0; i < 700; ++i) {
    unsigned n = 0;
    printed("burst " + std::to_string(i), &n);
    CHECK(n == (unsigned(i) < 700 - dropped));
    out += n;
  }
  CHECK(out + dropped == 700);
}
static void flushWhileHeld()
{
  holds = 10000;
  note("held by the console");
  deferPhase();
  IOSleep(1);
  note("not claimed yet");
  const uint64_t from = clockMs;
  const unsigned had = buffers;
  deferFlush();
  CHECK(clockMs - from <= 3000 + kDeferTickMs && buffers == had);   // the buffer stays with the helper
  unsigned n = 0;
  const Line *l = printed("not claimed yet", &n);
  CHECK(n == 1 && !l->byHelper);
  printed("held by the console", &n);
  CHECK(n == 1);
}
static void levelHangs()
{
  const uint64_t from = clockMs;
  levelBegin(5, 10000);
  const unsigned before = helperWakes;
  IOSleep(100000);
  std::vector<uint64_t> said;
  for (const Line &l : console)
    if (l.text.find("watchdog: level 5") != std::string::npos) said.push_back(l.at - from);
  CHECK((said == std::vector<uint64_t>{12001, 42001, 72001}));
  CHECK(helperWakes - before <= 4);
  levelEnd();
  IOSleep(10);
  const unsigned idle = helperWakes;
  IOSleep(3600000);
  CHECK(helperWakes == idle);
}

int main()
{
  static const struct { const char *name; void (*run)(); } scenarios[] = {
    {"nothing to say for eight hours: no wake, then the first line", quietNight},
    {"a phase that changed with nothing held", phaseWithNothingHeld},
    {"a console that holds the helper", blockedReader},
    {"a console that holds it past the ring", blockedReaderOverrun},
    {"the flush while the console holds the helper", flushWhileHeld},
    {"a level past its deadline", levelHangs},
  };
  ladder.done = false;
  for (const auto &s : scenarios) {
    scenarioFailures = 0;
    begin();
    s.run();
    end();
    std::printf("%s %s\n", scenarioFailures ? "FAIL" : "ok  ", s.name);
    failures += scenarioFailures != 0;
  }
  std::printf("log_worker_host: %zu scenarios, %d failed\n", sizeof scenarios / sizeof scenarios[0], failures);
  return failures != 0;
}
