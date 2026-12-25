// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of UsbIdle.h: the USB thread's tier and period for every state of the link, and the wake-ups a second each gives.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=undefined -I.. usb_idle_host.cpp -o /tmp/usb_idle_host && /tmp/usb_idle_host
#include "UsbIdle.h"
#include <cstdio>
#include <initializer_list>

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

static void completionDeadlines()
{
  DeviceCompletionWatchdog watch;
  CHECK(watch.waitMs(0, 250, true) == 250);
  // Kicks make the session busy, but do not extend the absolute sample deadline.
  for (uint64_t now = 1; now < 21; ++now) {
    CHECK(!watch.due(now));
    CHECK(watch.waitMs(now, 10, true) <= 10);
  }
  CHECK(watch.due(21) && !watch.observe(true));
  CHECK(watch.waitMs(21, 10, true) == 10);
  CHECK(!watch.due(40));
  CHECK(watch.due(41) && !watch.observe(true));
  watch.delivered();   // an interrupt between the pending sample and the next wait
  CHECK(watch.waitMs(41, 10, true) == 10 && !watch.due(42));

  for (const bool live : {false, true}) {
    uint64_t now = 100;
    watch.delivered();
    for (unsigned missed = 1; missed <= CompletionStall::kPeriods; ++missed) {
      CHECK(watch.waitMs(now, 20, live) == 20);
      CHECK(!watch.due(now + 19) && watch.due(now + 20));
      CHECK(watch.observe(true) == (missed == CompletionStall::kPeriods));
      now += 20;
    }
    CHECK(watch.waitMs(now, 20, live) == 20 && watch.due(now + 20));
    CHECK(!watch.observe(false));   // one drain cleared the work
  }
}

static void completionWait()
{
  struct Wake {
    uint32_t gen = 0, waits = 0;
    uint32_t now() const { return gen; }
    bool wait(uint32_t seen, uint32_t, bool) { ++waits; return gen != seen; }
  } wake;
  unsigned armed = 0;
  const auto arm = [&](uint32_t) { ++armed; };
  const uint32_t beforePendingSample = wake.now();
  ++wake.gen;   // a producer or the primary IRQ woke it after that snapshot
  CHECK(waitForDeviceWork(wake, beforePendingSample, 20, false, arm) && !wake.waits && !armed);
  const uint32_t next = wake.now();
  CHECK(waitForDeviceWork(wake, next, 20, false, [&](uint32_t seen) {
    CHECK(seen == next);
    arm(seen);
    ++wake.gen;    // the level asserted immediately on unmask
  }));
  CHECK(wake.waits == 1 && armed == 1);
  CHECK(!waitForDeviceWork(wake, wake.now(), 20, false, arm));   // actual timeout
}

static void completionsWhileKicksSkipArm()
{
  struct Wake {
    uint32_t gen = 0;
    uint32_t now() const { return gen; }
    bool wait(uint32_t seen, uint32_t, bool) { return gen != seen; }
  } wake;
  DeviceCompletionWatchdog watch;
  const auto pending = [] { return true; };
  const auto wait = [&](uint64_t now, bool kicked, bool live) {
    const uint32_t seen = wake.now();
    const uint32_t period = watch.waitMs(now, 20, live);
    if (kicked) ++wake.gen;
    watch.armed(false);
    CHECK(waitForDeviceWork(wake, seen, period, false, [&](uint32_t) { watch.armed(live); }) == kicked);
  };
  wait(0, false, true);
  CHECK(!watch.pollUnarmed(true, pending));
  CHECK(watch.due(20) && !watch.observe(true));
  for (uint64_t now = 20; now < 200; now += 20) {
    wait(now, true, true);
    CHECK(watch.due(now + 20));
    CHECK(watch.pollUnarmed(true, pending) && !watch.due(now + 20));
  }
  // Once genuinely armed again, a silent line still needs three fresh periods.
  for (uint64_t now = 200; now < 260; now += 20) {
    wait(now, false, true);
    CHECK(!watch.pollUnarmed(true, pending));
    CHECK(watch.due(now + 20) && watch.observe(true) == (now == 240));
  }
  wait(260, true, false);
  CHECK(!watch.pollUnarmed(false, pending) && watch.due(280));
}

// The debug shell with an interrupt that never comes: the USB thread's own deadlines still serve every host transfer. The loop is
// PianoDwc3's: sample when due, then wait for the shorter of the tier's period and the watchdog's deadline.
static uint64_t worstShellLatency(bool live)
{
  uint64_t worst = 0;
  for (uint64_t arrival = 1000; arrival < 1600; ++arrival) {
    DeviceCompletionWatchdog watch;
    uint64_t now = 0, served = 0, lastActivity = 0;
    while (!served && now < arrival + 5000) {
      const auto pending = [&] { return now >= arrival; };
      bool service = watch.pollUnarmed(live, pending);
      if (watch.due(now)) service |= watch.observe(pending());
      if (service && pending()) {
        served = now;
        break;
      }
      const UsbActivity open{true, true, false, false, false, 0, now - lastActivity, now};
      const uint32_t period = watch.waitMs(now, usbPeriodMs(usbTier(open)), live);
      watch.armed(live);
      now += period;
    }
    CHECK(served >= arrival);
    if (served - arrival > worst) worst = served - arrival;
  }
  return worst;
}

static void shellWithoutInterrupt()
{
  const uint64_t silent = worstShellLatency(true), closed = worstShellLatency(false);
  std::printf("debug shell without its interrupt: served within %llu ms (silent line), %llu ms (line not live)\n",
              (unsigned long long)silent, (unsigned long long)closed);
  CHECK(silent <= 250 + 2 * CompletionStall::kPeriodMs);
  CHECK(closed <= CompletionStall::kPeriods * CompletionStall::kPeriodMs);
}

int main()
{
  shellWithoutInterrupt();
  recoveryWaits();
  completionDeadlines();
  completionWait();
  completionsWhileKicksSkipArm();
  const UsbActivity quiet{false, false, false, false, false, 0, 60000, 60000};
  // With no cable, normal housekeeping is once a second.
  CHECK(usbTier(quiet) == UsbTier::idle);
  CHECK(usbPeriodMs(usbTier(quiet)) == 1000);
  {   // enumeration: events within the last 3 s, not configured yet
    UsbActivity a = quiet;
    a.sinceEventMs = 500;
    CHECK(usbTier(a) == UsbTier::attached);
    a.sinceActivityMs = 150;
    CHECK(usbTier(a) == UsbTier::busy && usbPeriodMs(UsbTier::busy) == 10);
    a.sinceActivityMs = 200;
    CHECK(usbTier(a) == UsbTier::attached);
    a.sinceEventMs = 3000;
    CHECK(usbTier(a) == UsbTier::idle);
  }
  {   // configured
    UsbActivity a = quiet;
    a.configured = true;
    CHECK(usbTier(a) == UsbTier::attached && usbPeriodMs(UsbTier::attached) == 200);
    a.portOpen = true;
    CHECK(usbTier(a) == UsbTier::open);
    CHECK(usbPeriodMs(UsbTier::open) == 250);
    a.portOpen = false;
    a.netUp = true;
    CHECK(usbTier(a) == UsbTier::open);
    a.linkState = 3;   // the Mac asleep: suspend
    CHECK(usbTier(a) == UsbTier::idle);
    a.linkState = 0;
    a.ep0Active = true;
    CHECK(usbTier(a) == UsbTier::busy);
    a.ep0Active = false;
    a.txPending = true;
    CHECK(usbTier(a) == UsbTier::busy);
    a.txPending = false;
    a.sinceActivityMs = 0;
    CHECK(usbTier(a) == UsbTier::busy);
  }
  for (const uint32_t state : {3u, 5u}) {
    UsbActivity a{true, true, true, true, true, state, 1, 1};
    CHECK(usbTier(a) == UsbTier::idle);
    a.linkState = 15;   // the host resumes while work is queued
    CHECK(usbTier(a) == UsbTier::busy);
  }
  UsbActivity detached = quiet;
  detached.linkState = 4;
  CHECK(usbTier(detached) == UsbTier::idle);
  detached.sinceActivityMs = 1;
  CHECK(usbTier(detached) == UsbTier::busy);
  CHECK(tierName(UsbTier::idle)[0] == 'i' && tierName(UsbTier::busy)[0] == 'b');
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
