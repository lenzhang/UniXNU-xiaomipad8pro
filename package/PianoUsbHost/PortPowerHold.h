// SPDX-License-Identifier: GPL-2.0-or-later
// PianoUsbHost: why a USB port of Apple's host stack suspends under the device it has just reset on this platform, and the hold
// that stops it. Portable, no I/O (host tests in tests/port_power_hold_host.cpp); the kernel side is PianoUsbHost.cpp's
// PianoUsbPortHold.
//
// The mechanism (binary analysis of this collection's IOUSBHostFamily, our own notes; IOKit's power management is public XNU,
// iokit/Kernel/IOServicePM.cpp and IOPlatformExpert.cpp):
//   - AppleUSBHostPort resets its port and creates the IOUSBHostDevice with its power override on, then lifts the override and
//     lowers its own request to its idle state (Suspended unless the controller is RTD3-capable). By design the new device has
//     joined the power plane as a CHILD of the port (port->joinPMtree(device)) and asks for On, and a child's request counts once
//     the override is off: the port stays On for as long as the device wants it.
//   - joinPMtree is the platform expert's PMRegisterDevice(nub, device). Apple's ARM expert walks up from the nub to the first
//     service in the power plane and makes the device its child. This platform's expert has the base IOPlatformExpert behaviour:
//     every device becomes a child of the ROOT domain, whatever the nub (read on the tablet: `ioreg -p IOPower` shows every driver,
//     Apple's IOBlockStorageDriver included, directly below IOPMrootDomain).
//   - So the port has no power child, its request falls to Suspended a moment after the reset, its setPowerState writes U3 to
//     PORTSC, and the device (On, below the root) sends GET_DESCRIPTOR to a suspended port. Nothing ever asks the port for On
//     again, so it is never resumed. The dock capture of 2026-12-13 shows exactly this: both root ports CCS|PED with PLS 3 one
//     second after the start (PORTSC 0e000e63 / 0e001263), the descriptor read timing out for 5 s, a Stop Endpoint without an
//     event - and the same port back in U0 (0e001203) once its device object was destroyed (a port suspends only with a device).
//
// The hold: for every AppleUSBHostPort below our controller (root ports and hub ports alike) one small power-managed service is
// made a power child of the port and asks for its On state, whose input requirement is the one IOUSBHostDevice's On has
// (kIOPMPowerOn). It stands in for the missing device -> port edge: the port stays On while the override is off, exactly as with a
// device child on Apple's hardware. It lives from the port's publication to the end of the host loan (dropped before the nub is
// terminated, so a stopping port lowers freely).
#pragma once
#include <stdint.h>

namespace pianousbhost {

// IOKit power flags (IOPM.h) and one row of an IOPMPowerState: capabilityFlags, outputPowerCharacter, inputPowerRequirement.
constexpr uint32_t kPmPowerOn = 0x2;
struct PmRow {
  uint32_t capability, output, input;
};

// AppleUSBHostPort's default power states in this collection (read from its state table): Off, Sleep, Suspended, On; the idle state
// a port falls to after an enumeration (2, or 1 when the controller publishes UsbRTD3Supported), and the port's On.
constexpr PmRow kApplePortStates[4] = {{0x100, 0, 0}, {0x4, 0x1, 0x1}, {0x10000, 0x10000, 0x10000}, {0x8000, 0x2, 0x2}};
constexpr unsigned kApplePortIdle = 2, kApplePortOn = 3;
// IOUSBHostDevice's On and the hold's On (pianopower::powerStates()[kOn]) need the same input from their power parent.
constexpr uint32_t kUsbDeviceOnInput = kPmPowerOn, kHoldOnInput = kPmPowerOn;

// IOService::requestPowerDomainState: the lowest state of the parent whose output covers the child's input requirement, within
// the flags the parent can output at all. COUNT when no state does (IOKit then leaves the child's request at state 0).
inline unsigned parentStateForChild(const PmRow *states, unsigned count, uint32_t childInput)
{
  uint32_t merged = 0;
  for (unsigned i = 0; i != count; ++i) merged |= states[i].output;
  for (unsigned i = 0; i != count; ++i)
    if ((states[i].output & childInput) == (merged & childInput)) return i;
  return count;
}

// IOService::computeDesiredState: the highest request of the power clients. With the device override on (powerOverrideOnPriv),
// the driver's and the children's requests are ignored: only the service's own (changePowerStateToPriv) counts.
inline unsigned desiredPowerState(unsigned own, unsigned driver, unsigned children, bool override)
{
  if (override) return own;
  unsigned s = own;
  if (driver > s) s = driver;
  if (children > s) s = children;
  return s;
}

// The port's state once its reset block has lifted the override and lowered its own request to idle. childInput: the input
// requirement of the port's power child (the device where the expert builds the tree, our hold here), 0 without one.
inline unsigned portStateAfterEnumeration(uint32_t childInput, unsigned idle = kApplePortIdle)
{
  const unsigned child = childInput ? parentStateForChild(kApplePortStates, 4, childInput) : 0;
  return desiredPowerState(idle, 0, child < 4 ? child : 0, false);
}

// xHCI PORTSC (xHCI 1.2 §5.4.8): connected, enabled, the link state.
constexpr uint32_t kHoldPortCcs = 1u << 0, kHoldPortPed = 1u << 1, kHoldPortPlsMask = 0xfu << 5, kHoldPortPlsU3 = 3u << 5;
// The signature of the fault: a connected, enabled port whose link is in U3 while its device is being enumerated.
inline bool portSuspendedUnderDevice(uint32_t portsc)
{
  return (portsc & (kHoldPortCcs | kHoldPortPed)) == (kHoldPortCcs | kHoldPortPed) && (portsc & kHoldPortPlsMask) == kHoldPortPlsU3;
}

// The holds of one loan: which ports have one. PORT and HOLD are opaque handles (IOService pointers in the kernel). Bounded: two
// root ports plus the ports of the hubs behind them; a port beyond the table is left without a hold and counted.
template <class Port, class Hold, unsigned N = 64>
struct PortHoldTable {
  struct Slot {
    Port port{};
    Hold hold{};
  };
  Slot slots[N];
  unsigned held = 0, total = 0, refused = 0;

  bool has(Port port) const
  {
    for (const Slot &s : slots)
      if (s.hold && s.port == port) return true;
    return false;
  }
  // The free slot for PORT, nullptr when it is held already or the table is full (counted).
  Slot *reserve(Port port)
  {
    if (has(port)) return nullptr;
    for (Slot &s : slots)
      if (!s.hold) return &s;
    ++refused;
    return nullptr;
  }
  void commit(Slot *slot, Port port, Hold hold)
  {
    slot->port = port;
    slot->hold = hold;
    ++held;
    ++total;
  }
  // Every hold for which GONE says its port is gone (reap), or every hold (the end of the loan), is handed to DROP and freed.
  template <class Gone, class Drop> unsigned release(Gone gone, Drop drop)
  {
    unsigned n = 0;
    for (Slot &s : slots) {
      if (!s.hold || !gone(s.port, s.hold)) continue;
      drop(s.port, s.hold);
      s = Slot{};
      --held;
      ++n;
    }
    return n;
  }
};

}  // namespace pianousbhost
