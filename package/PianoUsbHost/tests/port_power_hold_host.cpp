// SPDX-License-Identifier: GPL-2.0-or-later
// PortPowerHold.h: the port power state after an enumeration with and without a power child, on the real state table of this
// collection's AppleUSBHostPort and the PORTSC values of the dock capture of 2026-12-13.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. port_power_hold_host.cpp -o /tmp/port_power_hold_host && /tmp/port_power_hold_host
#include "PortPowerHold.h"
#include "../../include/tests/PianoUsbcDockCapture.h"
#include <cassert>
#include <cstdio>

using namespace pianousbhost;
using namespace pianodock20261213;

int main()
{
  // The child -> parent mapping on Apple's port table: an On device (input kIOPMPowerOn) needs the port's On, nothing lower.
  assert(parentStateForChild(kApplePortStates, 4, kUsbDeviceOnInput) == kApplePortOn);
  assert(parentStateForChild(kApplePortStates, 4, 0x10000) == 2);   // a suspended child is content with Suspended
  assert(parentStateForChild(kApplePortStates, 4, 0x1) == 1);
  assert(parentStateForChild(kApplePortStates, 4, 0) == 0);         // no requirement: Off suffices
  assert(parentStateForChild(kApplePortStates, 4, 0x4) == 0);       // a flag the port never outputs constrains nothing

  // The override decides whether a child counts.
  assert(desiredPowerState(3, 0, 0, true) == 3);                    // during the reset: the port's own On
  assert(desiredPowerState(2, 0, 3, true) == 2);
  assert(desiredPowerState(2, 0, 3, false) == 3);
  assert(desiredPowerState(2, 3, 0, false) == 3);

  // Apple's design (the device is the port's power child): the port stays On after the reset.
  assert(portStateAfterEnumeration(kUsbDeviceOnInput) == kApplePortOn);
  // This platform (the device is a child of the root domain, the port has none): the port falls to Suspended -> suspend() -> U3.
  assert(portStateAfterEnumeration(0) == kApplePortIdle && kApplePortIdle == 2);
  assert(portStateAfterEnumeration(0, 1) == 1);                     // an RTD3 controller's idle is Sleep: still a suspend
  // With the hold as the port's power child: On again, whatever the idle state.
  assert(portStateAfterEnumeration(kHoldOnInput) == kApplePortOn);
  assert(portStateAfterEnumeration(kHoldOnInput, 1) == kApplePortOn);
  assert(kHoldOnInput == kUsbDeviceOnInput);

  // The capture: both root ports enabled and in U3 one second into the session; before the reset and after the device object is
  // gone the same ports are not (a port is suspended only under a device).
  assert(portSuspendedUnderDevice(kPortscHsSuspended));
  assert(portSuspendedUnderDevice(kPortscSsSuspended));
  assert(!portSuspendedUnderDevice(kPortscHsBeforeReset));
  assert(!portSuspendedUnderDevice(kPortscSsAfterFailure));
  assert((kPortscSsAfterFailure & (kHoldPortCcs | kHoldPortPed)) == (kHoldPortCcs | kHoldPortPed) &&
         (kPortscSsAfterFailure & kHoldPortPlsMask) == 0);          // U0, enabled
  assert(!portSuspendedUnderDevice(0x000002a0));                    // empty port (RxDetect)
  assert(!portSuspendedUnderDevice(0x00000e61));                    // U3 but disabled: not this fault

  // The table of one loan: one hold per port, a reap of the ports that went away, everything at the end.
  PortHoldTable<int, int, 4> t;
  auto *a = t.reserve(100);
  assert(a);
  t.commit(a, 100, 1);
  assert(t.has(100) && !t.reserve(100) && t.held == 1);            // the same port twice (a second publication): one hold
  for (int port = 101; port != 104; ++port) {
    auto *s = t.reserve(port);
    assert(s);
    t.commit(s, port, port - 99);
  }
  assert(t.held == 4 && !t.reserve(200) && t.refused == 1);        // full: counted, not held
  int dropped = 0;
  assert(t.release([](int port, int) { return port == 101 || port == 103; }, [&](int, int hold) { dropped += hold; }) == 2);
  assert(dropped == 2 + 4 && t.held == 2 && !t.has(101) && t.has(102));
  auto *again = t.reserve(200);
  assert(again);
  t.commit(again, 200, 9);
  assert(t.release([](int, int) { return true; }, [&](int, int) { ++dropped; }) == 3 && t.held == 0 && t.total == 5);
  assert(!t.has(100) && !t.has(200));
  std::puts("port_power_hold_host: PASS (Apple port table: no child -> Suspended; device or hold child -> On; capture PORTSC decoded)");
}
