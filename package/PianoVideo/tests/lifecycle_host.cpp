// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// VideoLifecycle.h's state machine alone: every operation in every state, all sequences of a bounded length against the rules
// written out here, and the interrupt gate (VideoIrq.h) with a real handler thread.
#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>
#include "VideoIrq.h"
#include "VideoLifecycle.h"
using namespace pianovideo;

static unsigned failures;
#define CHECK(...) do { if (!(__VA_ARGS__)) { std::printf("FAIL line %d: %s\n", __LINE__, #__VA_ARGS__); ++failures; } } while (0)

namespace {
enum Op { Start, Output, Fail, Proven, Hold, ColdFail, Release, kOps };
struct Rules {   // the diagram, once more, by hand
  CoreState state = CoreState::SafelyOff;
  uint32_t generation = 1, failures = 0;
  int first = 0;
  bool afterFailure = false, output = false;
  void fail(int cause) { ++failures; if (!first) first = cause; }
  void apply(Op op, int cause)
  {
    using enum CoreState;
    switch (op) {
      case Start: if (state == SafelyOff) { state = Active; output = false; } break;
      case Output: if (state == Active) output = true; break;
      case Fail: if (state == Active) { fail(cause); state = Draining; } break;
      case Proven:
        if (state == Draining) {
          state = afterFailure && !output ? Quarantined : SafelyOff;
          ++generation;
          afterFailure = true;
        }
        break;
      case Hold: if (state == Draining) state = Quarantined; break;
      case ColdFail: if (state == SafelyOff) { fail(cause); state = Quarantined; } break;
      case Release: if (state == SafelyOff || state == Active) { state = SafelyOff; ++generation; } break;
      default: break;
    }
  }
};
unsigned long sequences;
void check(const CoreLifecycle &life, const Rules &rules)
{
  CHECK(life.state == rules.state && life.generation == rules.generation && life.failures == rules.failures);
  CHECK(life.firstCause == rules.first && life.mayStart() == (rules.state == CoreState::SafelyOff));
  for (uint32_t g = 0; g < rules.generation + 2; ++g) {
    const bool serves = g == rules.generation && rules.state != CoreState::Draining && rules.state != CoreState::Quarantined;
    CHECK(life.serves(g) == serves && life.provenOff(g) == (g && g < rules.generation));
    CHECK(!(life.serves(g) && life.provenOff(g)));
  }
}
void walk(CoreLifecycle life, Rules rules, int depth)
{
  check(life, rules);
  if (!depth) { ++sequences; return; }
  for (int op = 0; op < kOps; ++op) {
    // As the kext reaches them: Hold belongs to a stop, ColdFail to a start, and a held core may be told either again.
    const bool held = life.state == CoreState::Quarantined;
    if ((op == Hold && !held && life.state != CoreState::Draining) || (op == ColdFail && !held && !life.mayStart())) continue;
    CoreLifecycle next = life;
    Rules want = rules;
    const int cause = -10 - depth;
    switch (op) {
      case Start: next.started(); break;
      case Output: next.output(); break;
      case Fail: CHECK(next.beginStop(cause) == (life.state == CoreState::Active)); break;
      case Proven: next.stopped(); break;
      case Hold: next.hold(CoreStep::Pas, cause); break;
      case ColdFail: next.hold(CoreStep::ColdStart, cause); break;
      case Release: next.released(); break;
    }
    want.apply(Op(op), cause);
    if (life.state == CoreState::Quarantined) CHECK(!std::memcmp(&next, &life, sizeof life));   // nothing leaves it
    walk(next, want, depth - 1);
  }
}
void counters()
{
  CoreLifecycle life;
  life.started();
  life.output();
  CHECK(!life.restarts && !life.restartOutputs);
  for (unsigned i = 1; i <= 3; ++i) {
    CHECK(life.beginStop(-int(i)) && life.pasRc == 1 && life.pixelRc == 1 && life.primaryRc == 1 && life.offRc == 1);
    life.stopped();
    life.started();
    life.output();
    life.output();
    CHECK(life.stops == i && life.restarts == i && life.restartOutputs == i && life.firstCause == -1 && life.lastCause == -int(i));
  }
  CHECK(life.beginStop(-9));
  life.stopped();
  life.started();
  CHECK(life.beginStop(-8));
  life.stopped();   // no output since the restart
  CHECK(life.state == CoreState::Quarantined && life.holdStep == CoreStep::RestartLimit && life.holdRc == -8);
  CHECK(life.failures == 5 && life.stops == 5 && life.holds == 1 && life.provenOff(5) && !life.serves(life.generation));
  for (unsigned s = 0; s <= unsigned(CoreStep::RestartLimit); ++s) CHECK(coreStepName(CoreStep(s))[0] != '?');
  CHECK(coreStepName(CoreStep(99))[0] == '?' && !std::strcmp(coreStateName(CoreState::Draining), "draining"));
}
// The handler reads registers that go away right after drain() returned true.
void gateThreads()
{
  struct Hw { void sleepMs(unsigned) { std::this_thread::yield(); } } hw;
  vidirq::Gate gate;
  std::atomic<bool> powered{true}, end{false};
  std::atomic<unsigned> bad{0}, served{0};
  std::vector<std::thread> cpus;
  for (int i = 0; i < 2; ++i)
    cpus.emplace_back([&] {
      while (!end) {
        if (!gate.enter()) { std::this_thread::yield(); continue; }
        if (!powered) ++bad;
        std::this_thread::yield();
        if (!powered) ++bad;
        ++served;
        gate.leave();
      }
    });
  unsigned stops = 0;
  for (int i = 0; i < 2000; ++i) {
    gate.close();
    while (!gate.drain(hw, 100)) {}
    powered = false;
    ++stops;
    std::this_thread::yield();
    powered = true;
    gate.open();
    const unsigned before = served;
    for (int spin = 0; spin < 100000 && served == before; ++spin) std::this_thread::yield();
  }
  end = true;
  for (auto &t : cpus) t.join();
  CHECK(!bad && stops == 2000 && served);
}
}   // namespace

int main()
{
  walk({}, {}, 8);
  counters();
  gateThreads();
  if (failures) return 1;
  std::printf("lifecycle host PASS: %lu sequences, restart limit, interrupt gate\n", sequences);
  return 0;
}
