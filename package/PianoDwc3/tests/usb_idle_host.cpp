// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of UsbIdle.h: when the USB thread's wait has a timer, the controller recovery's waits and the interrupt handler's decision.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined -I.. usb_idle_host.cpp -o /tmp/usb_idle_host && /tmp/usb_idle_host
#include "UsbIdle.h"
#include <cstdio>

using namespace pianousb;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static void recoveryWaits()
{
  UsbRecovery recovery;
  CHECK(!recovery.waitMs(1, true));
  for (unsigned i = 1; i <= 1024; ++i) CHECK(recovery.waitMs(i, false) == UsbRecovery::kRetryMs);
  CHECK(!recovery.attempts());   // clocks off does not spend a reset or schedule a busy pass
  uint64_t now = 1025;
  for (unsigned i = 0; i < UsbRecovery::kTries; ++i) {
    CHECK(!recovery.waitMs(now, true));
    recovery.attempted(now, false);
    CHECK(recovery.waitMs(now, true) == UsbRecovery::kRetryMs);
    if (!recovery.exhausted()) CHECK(recovery.waitMs(now + UsbRecovery::kRetryMs - 1, true) == 1);
    now += UsbRecovery::kRetryMs;
  }
  CHECK(recovery.exhausted() && recovery.waitMs(now, true) == UsbRecovery::kRetryMs);
  recovery.observeLink(0);   // a steady link or a suspend/resume does not rearm a permanent fault
  recovery.observeLink(3);
  recovery.observeLink(0);
  CHECK(recovery.exhausted());
  recovery.observeLink(dwc3::kLinkDisconnected);
  recovery.observeLink(5);
  CHECK(recovery.exhausted());
  recovery.observeLink(0);
  CHECK(!recovery.attempts() && !recovery.waitMs(now, true));
  recovery.attempted(now, false);
  recovery.clear();   // sleep park
  CHECK(!recovery.attempts() && !recovery.waitMs(now, true));
}

static void completionWait()
{
  struct Wake {
    uint32_t gen = 0, waits = 0, lastMs = 0;
    uint32_t now() const { return gen; }
    bool wait(uint32_t seen, uint32_t ms, bool) { ++waits; lastMs = ms; return gen != seen; }
  } wake;
  unsigned armed = 0;
  const auto arm = [&](uint32_t) { ++armed; };
  Earliest backstop, none;
  backstop.add(1000 + kBackstopMs);
  const uint32_t beforePendingSample = wake.now();
  ++wake.gen;   // a producer or the primary IRQ woke it after that snapshot
  CHECK(waitForDeviceWork(wake, beforePendingSample, backstop, 1000, arm) && !wake.waits && !armed);
  const uint32_t next = wake.now();
  CHECK(waitForDeviceWork(wake, next, backstop, 1000, [&](uint32_t seen) {
    CHECK(seen == next);
    arm(seen);
    ++wake.gen;    // the level asserted immediately on unmask
  }));
  CHECK(wake.waits == 1 && wake.lastMs == kBackstopMs && armed == 1);
  CHECK(!waitForDeviceWork(wake, wake.now(), backstop, 1000, arm));   // the deadline came
  CHECK(!waitForDeviceWork(wake, wake.now(), none, 1000, arm) && wake.lastMs == kLongestWaitMs && armed == 3);   // no deadline

  Earliest due;
  due.add(0);   // nobody's deadline
  CHECK(!due.at);
  due.add(500);
  due.add(700);
  due.add(300);
  CHECK(due.at == 300 && due.waitMs(100) == 200 && due.waitMs(300) == 1 && due.waitMs(900) == 1);
}

// From onepluspad-2pro-macos a5be2fe9 (BSD-2-Clause-Patent).
static void backstop()
{
  constexpr uint32_t kOn = 0, kSuspend = 3, kDisconnected = 4, kEarlySuspend = 5, kReset = 14, kResume = 15;
  // No cable, a host that left, a host asleep: no backstop.
  CHECK(!needsBackstop(false, kOn, true) && !needsBackstop(false, kDisconnected, true));
  CHECK(!needsBackstop(true, kSuspend, true) && !needsBackstop(true, kDisconnected, true) && !needsBackstop(true, kEarlySuspend, true));
  // A host on a live link, also while it resets or resumes the port: a lost interrupt must not outlast its request.
  CHECK(needsBackstop(true, kOn, true) && needsBackstop(true, kReset, true) && needsBackstop(true, kResume, true));
  CHECK(kBackstopMs * 2 <= 5000);
  // A line the storm guard turned off delivers nothing: the timer is all there is, whatever the link says.
  CHECK(needsBackstop(false, kDisconnected, false) && needsBackstop(true, kSuspend, false));
}

int main()
{
  recoveryWaits();
  completionWait();
  backstop();
  // The interrupt handler's decision.
  CHECK(dwc3IrqAction(4, 0x1000) == IrqAction::mask);
  CHECK(dwc3IrqAction(4, 0x80001000u) == IrqAction::stray);   // masked and still entered: the mask did not drop the line
  CHECK(dwc3IrqAction(0, 0x1000) == IrqAction::stray);        // nothing pending
  CHECK(dwc3IrqAction(0x10000, 0x1000) == IrqAction::stray);  // only bits 15:0 count
  CHECK(completionIrqReadback(0xa003) && !completionIrqReadback(0xa001) && !completionIrqReadback(0xa007));
  CompletionHandler device = [] {};
  CompletionHandler host = [] {};
  CompletionIrqRoute route;
  CHECK(route.bind(device) && !route.select());
  CHECK(route.arm(device, true) && route.select() == device);
  CHECK(route.close(device) && !route.select() && !route.bind(host));
  route.complete();
  CHECK(route.bind(host) && !route.arm(device, true));   // late device rearm
  CHECK(route.arm(host, true) && route.select() == host);
  CHECK(route.close(host) && !route.select() && !route.bind(device));
  route.complete();
  CHECK(route.bind(device) && !route.arm(host, true));   // late Apple rearm
  CHECK(route.arm(device, true) && route.trip(device));
  CHECK(route.arm(device, true) && !route.select());    // storm remains masked
  if (failures) {
    std::printf("usb_idle_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("usb_idle_host: all passed\n");
  return 0;
}
