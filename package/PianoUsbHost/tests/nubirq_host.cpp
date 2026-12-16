// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of the nub's interrupt gate (NubIrqGate.h): Apple's register -> unregister -> register -> enable sequence during
// AppleUSBXHCI::start() must leave interrupts flowing (the 11-27 U3 run: 0 polls because unregister latched `quiescing`), while
// appleDown()'s teardown drain still latches and refuses a late enable until appleUp() reopens.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. nubirq_host.cpp -o /tmp/nubirq_host && /tmp/nubirq_host
#include "NubIrqGate.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

using namespace pianousbhost;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// The nub as PianoUsbHost.cpp wires it: the gate plus the registered handler and the 1 ms poll's delivery.
struct Nub {
  NubIrqGate gate{};
  void (*action)(Nub *) = nullptr;
  int masks = 0, unmasks = 0, polls = 0, enables = 0;

  bool registerIrq(void (*h)(Nub *))
  {
    if (action) return false;   // kIOReturnNoResources
    action = h;
    gate.registered();
    return true;
  }
  bool unregisterIrq(bool *busy = nullptr)
  {
    const bool ok = gate.unregisterDrain([&] { ++masks; }, now, nap, 50);
    if (busy) *busy = !ok;
    if (!ok) return false;
    action = nullptr;
    return true;
  }
  bool enableIrq() { ++enables; return gate.enable([&] { ++unmasks; }); }
  void disableIrq() { gate.disable([&] { ++masks; }); }
  bool teardown() { return gate.teardownDrain([&] { ++masks; }, now, nap, 50); }
  bool poll()   // nubPoll: skip while disabled, else deliver inside the in-flight bracket
  {
    if (!gate.enabled() || !action) return false;
    if (gate.enter() && action) { action(this); ++polls; }
    gate.leave();
    return true;
  }
  static uint64_t now() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
  static void nap() { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
};
static int handled;
static void handler(Nub *) { ++handled; }

int main()
{
  // Apple's start sequence: a source is built and freed, then built again and enabled.
  {
    Nub n;
    CHECK(n.registerIrq(handler));
    CHECK(!n.registerIrq(handler));          // a second register without unregister is refused
    CHECK(n.unregisterIrq());
    CHECK(!n.gate.quiescing());
    CHECK(n.action == nullptr);
    CHECK(!n.enableIrq());
    CHECK(n.registerIrq(handler));
    CHECK(n.enableIrq());                    // was NotReady
    CHECK(n.gate.enabled());
    CHECK(n.unmasks == 1);
    handled = 0;
    for (int i = 0; i < 5; ++i) n.poll();
    CHECK(n.polls == 5 && handled == 5);
    // repeated recovery cycles keep working
    for (int cycle = 0; cycle < 3; ++cycle) {
      CHECK(n.unregisterIrq());
      CHECK(!n.poll());                      // disabled and no handler: skipped
      CHECK(n.registerIrq(handler));
      CHECK(n.enableIrq());
      CHECK(n.poll());
    }
    CHECK(n.polls == 8);
    // appleDown: latch, drain, then a late enable is refused and nothing is delivered
    CHECK(n.teardown());
    CHECK(n.gate.quiescing() && !n.gate.enabled());
    const int before = handled;
    CHECK(!n.enableIrq());
    CHECK(!n.gate.enabled());
    CHECK(!n.poll());
    CHECK(handled == before);
    // an unregister during teardown does not clear the latch
    CHECK(n.unregisterIrq());
    CHECK(n.gate.quiescing());
    CHECK(n.registerIrq(handler));
    CHECK(!n.enableIrq());
    // appleUp reopens
    n.gate.reopen();
    CHECK(n.enableIrq());
    CHECK(n.poll());
  }
  // a handler call in flight: unregister waits for it and reports Busy if it never ends; nothing new starts afterwards.
  // The drain is proven by retrying the bounded unregister within a generous deadline: one 50 ms attempt graded the
  // host's sleep granularity, not the gate (at load ~40 the release thread's 10 ms sleep plus the handler's 1 ms poll
  // step stretched past the bound). Release is now set BEFORE the draining unregister, so the bound only has to cover
  // the handler noticing it, and the attempts are counted and printed. A handler that never ends, or an unregister
  // that never drains or never clears the action, still fails on its own assertion - the retries cannot pass one.
  {
    static std::atomic<bool> inside{false}, release{false};
    static std::atomic<int> calls{0};
    struct Slow { static void run(Nub *) { calls++; inside = true; while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1)); } };
    Nub n;
    CHECK(n.registerIrq(Slow::run));
    CHECK(n.enableIrq());
    std::thread t([&] { n.poll(); });
    const uint64_t start_end = Nub::now() + 10000;   // the handler call starts under any load: bounded, never a spin
    while (!inside && Nub::now() < start_end) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(inside);
    bool busy = false;
    CHECK(!n.unregisterIrq(&busy) && busy);  // times out (50 ms), handler still there
    CHECK(n.action == Slow::run);
    CHECK(!n.gate.quiescing() && !n.gate.enabled());
    CHECK(!n.enableIrq() && !n.poll());
    release = true;   // before the draining unregister: the handler only has to notice it
    const uint64_t drain_end = Nub::now() + 10000;
    int attempts = 0;
    bool drained = false;
    while (Nub::now() < drain_end) {
      ++attempts;
      drained = n.unregisterIrq(&busy);
      if (drained) break;
    }
    CHECK(drained && !busy);  // now it drains
    t.join();
    CHECK(n.action == nullptr);
    const int c = calls;
    CHECK(!n.poll());
    CHECK(calls == c);
    std::printf("nubirq in-flight: the draining unregister took %d attempt(s) of 50 ms\n", attempts);
  }
  std::printf(failures ? "nubirq_host: %d FAILED\n" : "nubirq_host: PASS\n", failures);
  return failures != 0;
}
