// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of the nub's interrupt gate (NubIrqGate.h): Apple's register -> unregister -> register -> enable sequence during
// AppleUSBXHCI::start() must leave interrupts flowing (the 11-27 U3 run: 0 polls because unregister latched `quiescing`), while
// appleDown()'s teardown drain still latches and refuses a late enable until appleUp() reopens.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoDwc3 nubirq_host.cpp -o /tmp/nubirq_host && /tmp/nubirq_host
#include <cstdint>
#include <functional>
#include <utility>

// Inject transitions after enable loads the state and before it commits the CAS.
static std::function<void()> beforeGateCas;
static bool gateCompareExchange(uint32_t *state, uint32_t *expected, uint32_t desired, bool weak, int success, int failure)
{
  if (auto hook = std::exchange(beforeGateCas, {})) hook();
  return __atomic_compare_exchange_n(state, expected, desired, weak, success, failure);
}
#define __atomic_compare_exchange_n gateCompareExchange
#include "NubIrqGate.h"
#undef __atomic_compare_exchange_n
#include "UsbHostHw.h"
#include "../../common/UsbCompletionIrq.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

using namespace pianousbhost;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// The nub as PianoUsbHost.cpp wires it: the gate plus the registered primary action.
struct Nub {
  NubIrqGate gate{};
  void (*action)(Nub *) = nullptr;
  int masks = 0, unmasks = 0, deliveries = 0, enables = 0;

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
  bool interrupt()   // deliver inside the in-flight bracket while enabled
  {
    if (!gate.enabled() || !action) return false;
    if (gate.enter() && action) { action(this); ++deliveries; }
    gate.leave();
    return true;
  }
  static uint64_t now() { return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
  static void nap() { std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
};
static int handled;
static void handler(Nub *) { ++handled; }

// The router lock serializes these operations, but a selected callback runs
// unlocked. Interleave close, an arriving level, and the next owner's enable
// at the same boundaries used by the two drivers.
static void sharedCompletion()
{
  using namespace pianousb;
  CompletionHandler gadget = [] {};
  CompletionHandler host = [] {};
  CompletionIrqRoute route;
  Nub nub;
  CHECK(nub.registerIrq(handler));
  CHECK(route.bind(gadget) && route.arm(gadget, true));
  CHECK(route.select() == gadget);
  CHECK(route.close(gadget) && !route.bind(host));
  CHECK(!route.select());   // the host's level arrives during the drain
  route.complete();
  CHECK(route.bind(host) && !route.select());   // still masked until Apple enables the source
  CHECK(nub.gate.enable([&] { CHECK(route.arm(host, true)); }));
  auto pending = route.select();
  CHECK(pending == host);
  handled = 0;
  if (pending == host && nub.gate.enter()) {
    nub.action(&nub);
    nub.gate.leave();
  }
  CHECK(handled == 1 && nub.deliveries == 0);   // interrupt completes before the watchdog
  CHECK(nub.gate.teardownDrained([&] { CHECK(route.arm(host, false)); }));
  CHECK(route.close(host) && !route.bind(gadget));   // the outer SPI dispatch still has to leave
  CHECK(!nub.enableIrq() && !route.select());
  route.complete();
  CHECK(route.bind(gadget) && route.arm(gadget, true) && route.select() == gadget);
  route.complete();
  CHECK(route.close(gadget) && route.idle());
}

static void completionWatchdog()
{
  using namespace pianousb;
  constexpr uint32_t cmd = kUsbCmdInte, status = kUsbStsEint, iman = kImanIp | kImanIe;
  CHECK(xhciCompletionPending(cmd, status, iman));
  CHECK(!xhciCompletionPending(0, status, iman));
  CHECK(!xhciCompletionPending(cmd, 0, iman));
  CHECK(!xhciCompletionPending(cmd, status, kImanIp));
  CHECK(!xhciCompletionPending(cmd, status, kImanIe));
  CHECK(!xhciCompletionPending(UINT32_MAX, status, iman));
  CHECK(!xhciCompletionPending(cmd, UINT32_MAX, iman));
  CHECK(!xhciCompletionPending(cmd, status, UINT32_MAX));

  CompletionStall miss;
  CHECK(!miss.sample(xhciCompletionPending(cmd, status, iman)));
  CHECK(!miss.sample(false));   // normal moderation, then an IRQ or a masked source
  CHECK(!miss.sample(true) && !miss.sample(true));
  CHECK(!miss.sample(false));   // start/reset stopped requesting delivery
  CHECK(!miss.sample(true) && !miss.sample(true) && miss.sample(true));
  CHECK(!miss.sample(true));    // the next rescue needs fresh evidence

  const CompletionHandler host = +[] {};
  CompletionIrqRoute route;
  uint32_t parked = 0;
  const auto recover = [&] { return route.recover(host, 0, [] { return false; }, parked); };
  Nub nub;
  CHECK(nub.registerIrq(handler) && nub.enableIrq());
  CHECK(route.bind(host) && route.arm(host, true) && route.select() == host);
  CHECK(route.trip(host) && !route.quiesce(host) && !recover());
  CHECK(!route.select());
  route.complete();
  CHECK(route.quiesce(host));
  const int oldHandled = handled;
  CHECK(nub.interrupt() && handled == oldHandled + 1);   // one call into the registered filter while masked
  CHECK(recover() && !parked && route.arm(host, nub.gate.enabled()) && route.select() == host);
  route.complete();
  CHECK(route.close(host) && route.idle());

  // An unavailable route allows one watchdog delivery and a fresh bind.
  miss.sample(false);
  CHECK(!miss.sample(true) && !miss.sample(true) && !route.select());
  CHECK(miss.sample(true) && nub.interrupt() && handled == oldHandled + 2);
  CHECK(route.bind(host) && route.arm(host, nub.gate.enabled()) && route.select() == host);
  route.complete();
}

static void primaryClockLossAndSleep()
{
  using namespace pianousb;
  const CompletionHandler host = +[] {};
  CompletionIrqRoute route;
  uint32_t parked = 0;
  const auto recover = [&] { return route.recover(host, 0, [] { return false; }, parked); };
  Nub nub;
  unsigned trips = 0, coreReads = 0;
  const auto trip = [&] { ++trips; CHECK(route.trip(host)); };
  CHECK(nub.registerIrq(handler) && nub.enableIrq());
  CHECK(route.bind(host) && route.arm(host, true) && route.select() == host);
  if (xhciPrimaryClocked(false, trip)) ++coreReads;
  CHECK(trips == 1 && coreReads == 0 && !route.select());
  CHECK(!recover());
  route.complete();
  CHECK(recover() && !parked);
  const auto sync = [&] { CHECK(route.arm(host, nub.gate.enabled())); };
  sync();
  CHECK(route.select() == host && nub.gate.enter());
  if (xhciPrimaryClocked(true, trip)) ++coreReads;
  CHECK(trips == 1 && coreReads == 1);

  nub.gate.suspend(sync);
  CHECK(!route.armed && !route.select() && !route.quiesce(host) && !nub.gate.drained());
  CHECK(nub.gate.enable(sync) && !nub.gate.enabled() && !route.armed);
  nub.gate.leave();
  route.complete();
  CHECK(route.quiesce(host) && nub.gate.drained() && !route.armed);
  nub.gate.resume(sync);
  CHECK(nub.gate.enabled() && route.armed && route.select() == host);
  route.complete();
  CHECK(nub.gate.teardownDrained(sync) && route.close(host) && route.idle());
}

static void persistentCompletionStorm()
{
  using namespace pianousb;
  CompletionIrqRoute route;
  for (const CompletionHandler handler : {+[] {}, +[] {}}) {
    unsigned quietChecks = 0, rescues = 0, parkLogs = 0;
    bool levelHigh = true;
    CompletionStall stall;
    const auto recover = [&](uint64_t ms) {
      uint32_t parked = 0;
      const bool recovered = route.recover(handler, ms, [&] { ++quietChecks; return !levelHigh; }, parked);
      if (parked) {
        CHECK(parked == 1);
        ++parkLogs;
      }
      return recovered;
    };
    CHECK(route.bind(handler) && route.arm(handler, true) && route.select() == handler);
    CHECK(route.tripStorm(handler, 0) && !recover(1000) && quietChecks == 0);
    route.complete();
    for (uint64_t ms = 20; ms <= 60000; ms += CompletionStall::kPeriodMs) {
      if (stall.sample(true)) {
        ++rescues;
        CHECK(route.trip(handler) && route.quiesce(handler));
      }
      CHECK(!recover(ms) && route.arm(handler, true) && !route.select());
      if (ms == 980) CHECK(!quietChecks);
      if (ms == 5980) CHECK(quietChecks == 1 && !parkLogs);
      if (ms == 6000) CHECK(quietChecks == 2 && parkLogs == 1);
    }
    CHECK(rescues == 1000 && parkLogs == 1);
    levelHigh = false;
    CHECK(recover(60020) && route.arm(handler, true) && route.select() == handler);
    route.complete();
    CHECK(route.close(handler));
  }
}

static void enableInterleavings()
{
  NubIrqGate gate;
  bool lineArmed = false;
  const auto sync = [&] { lineArmed = gate.enabled(); };
  gate.registered();

  beforeGateCas = [&] { gate.suspend(sync); };
  CHECK(gate.enable(sync) && !gate.enabled() && !lineArmed);
  gate.resume(sync);
  CHECK(gate.enabled() && lineArmed);

  gate.disable(sync);
  gate.suspend(sync);
  beforeGateCas = [&] { gate.resume(sync); };
  CHECK(gate.enable(sync) && gate.enabled() && lineArmed);

  beforeGateCas = [&] { gate.disable(sync); };
  CHECK(gate.enable(sync) && gate.enabled() && lineArmed);

  gate.disable(sync);
  beforeGateCas = [&] {
    CHECK(gate.unregisterDrain(sync, [] { return 0; }, [] {}));
    gate.registered();
  };
  CHECK(!gate.enable(sync) && !gate.enabled() && !lineArmed);
  CHECK(gate.enable(sync) && lineArmed);

  gate.disable(sync);
  beforeGateCas = [&] {
    CHECK(gate.teardownDrained(sync));
    gate.reopen();
  };
  CHECK(!gate.enable(sync) && !gate.enabled() && !lineArmed);
  CHECK(gate.enable(sync) && lineArmed);
}

static void stallLogRate()
{
  XhciStallLog log;
  volatile uint64_t stalls = 0;
  uint64_t loggedAt = 0;
  unsigned messages = 0;
  constexpr uint64_t stallPeriod = pianousb::CompletionStall::kPeriodMs * pianousb::CompletionStall::kPeriods;
  for (uint64_t ms = 0; ms < 10000; ms += stallPeriod) {
    const auto total = log.record(ms, stalls);
    CHECK(stalls == ms / stallPeriod + 1);
    if (total) {
      CHECK(total == stalls && (!messages || ms - loggedAt >= 1000));
      loggedAt = ms;
      ++messages;
    }
  }
  CHECK(messages == 10);
  CHECK(log.record(loggedAt + 999, stalls) == 0);
  const auto total = log.record(loggedAt + 1000, stalls);
  CHECK(total && total == stalls);
}

int main()
{
  sharedCompletion();
  completionWatchdog();
  primaryClockLossAndSleep();
  persistentCompletionStorm();
  enableInterleavings();
  stallLogRate();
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
    for (int i = 0; i < 5; ++i) n.interrupt();
    CHECK(n.deliveries == 5 && handled == 5);
    // repeated recovery cycles keep working
    for (int cycle = 0; cycle < 3; ++cycle) {
      CHECK(n.unregisterIrq());
      CHECK(!n.interrupt());                      // disabled and no handler: skipped
      CHECK(n.registerIrq(handler));
      CHECK(n.enableIrq());
      CHECK(n.interrupt());
    }
    CHECK(n.deliveries == 8);
    // appleDown: latch, drain, then a late enable is refused and nothing is delivered
    CHECK(n.teardown());
    CHECK(n.gate.quiescing() && !n.gate.enabled());
    const int before = handled;
    CHECK(!n.enableIrq());
    CHECK(!n.gate.enabled());
    CHECK(!n.interrupt());
    CHECK(handled == before);
    // an unregister during teardown does not clear the latch
    CHECK(n.unregisterIrq());
    CHECK(n.gate.quiescing());
    CHECK(n.registerIrq(handler));
    CHECK(!n.enableIrq());
    // appleUp reopens
    n.gate.reopen();
    CHECK(n.enableIrq());
    CHECK(n.interrupt());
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
    std::thread t([&] { n.interrupt(); });
    const uint64_t start_end = Nub::now() + 10000;   // the handler call starts under any load: bounded, never a spin
    while (!inside && Nub::now() < start_end) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    CHECK(inside);
    bool busy = false;
    CHECK(!n.unregisterIrq(&busy) && busy);  // times out (50 ms), handler still there
    CHECK(n.action == Slow::run);
    CHECK(!n.gate.quiescing() && !n.gate.enabled());
    CHECK(!n.enableIrq() && !n.interrupt());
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
    CHECK(!n.interrupt());
    CHECK(calls == c);
    std::printf("nubirq in-flight: the draining unregister took %d attempt(s) of 50 ms\n", attempts);
  }
  std::printf(failures ? "nubirq_host: %d FAILED\n" : "nubirq_host: PASS\n", failures);
  return failures != 0;
}
