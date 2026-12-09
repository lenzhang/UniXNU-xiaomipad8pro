// SPDX-License-Identifier: GPL-2.0-or-later
// User activity for IOHIDSystem (2026-12-09, ledger 25; the private analysis is host-checks/20261207-known/REA-ledger25-touch-idle.md).
//
// HIDIdleTime, the clock the display sleeps by, is stamped only where something calls IOHIDFamily's export
// IOHIDSystemActivityTickle(SInt32 nxEventType, IOService *sender). In the 27.3 IOHIDFamily three places call it: IOHIDDevice::message
// (a wake signal), IOHIDEventSystemUserClient::tickle (a user process's route) and IOHIDDevice::handleReportWithTime, whose per-report
// tickle needs a changed tickle-flagged element (GenericDesktop-page collections only: a Digitizer-page touch screen never has one)
// and a device no IOHIDEventService has opened. Nothing in the event path from a report to an app calls it. So a report of ours is
// delivered and need not be counted: on pad1 r5u9x a debug-HID pointer move left HIDIdleTime counting (82.9 s to 84.7 s across a
// move) with the display asleep, where a key press is counted, by a route the analysis could not pin. Touch and the cover trackpad
// were not measured; the call here lands on the same function whichever gate applies.
//
// So each delivery point of the three real input paths calls the device's tickle right after IOHIDDevice::handleReport returned
// kIOReturnSuccess: PianoTouch.cpp sendNative (the native touch screen), PianoKeyboard.cpp send (the cover's keys and its trackpad's
// pointer reports), PianoKeyboard.cpp sendMt (the cover trackpad's multitouch frames: under the default piano-keyboard-mt=1 a touch
// of two or more fingers leaves by them, through the multitouch device) and PianoDwc3.cpp hidSend (the debug-HID pointer). At most
// one tickle per device per kMinGapNs: a touch stream runs at 120-240 Hz. The cover trackpad is two devices, a pointer device and a
// multitouch one, each with its own gap: nothing is shared between send and sendMt.
// Every taken report tickles, whatever it carries: the release reports of releaseAll (a blank, a detach, a closed cover, a system
// sleep) included.
// Not reached by this: the level-2 panel devices (PianoTouch.cpp sendBytes and sendMt).
// The report forms do not change. Host tests: package/include/tests/hid_activity_host.cpp (this class) and hid_delivery_host.cpp
// (the four delivery points, each compiled out of its kext's own source).
#ifndef PIANO_HID_ACTIVITY_H
#define PIANO_HID_ACTIVITY_H

#include <stdint.h>

namespace pianohid {

using TickleFn = void (*)(int32_t eventType, void *sender);   // IOHIDSystemActivityTickle's shape
using ClockFn = uint64_t (*)();                               // monotonic nanoseconds

class UserActivity {
 public:
  static constexpr uint64_t kMinGapNs = 100000000ull;   // 100 ms
  static constexpr int32_t kNullEvent = 0;              // NX_NULLEVENT: the type IOHIDDevice's own per-report tickle passes

  UserActivity(TickleFn tickle, ClockFn clock) : tickle_(tickle), clock_(clock) {}

  // After handleReport returned kIOReturnSuccess. The first report of a device always tickles, then one per kMinGapNs: whichever of
  // the device's threads claims the gap tickles, the others inside it do nothing.
  void tickle(void *sender)
  {
    const uint64_t now = clock_();
    uint64_t next = __atomic_load_n(&nextNs_, __ATOMIC_RELAXED);
    while (now >= next) {
      if (__atomic_compare_exchange_n(&nextNs_, &next, now + kMinGapNs, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        __atomic_add_fetch(&sent_, 1, __ATOMIC_RELAXED);
        tickle_(kNullEvent, sender);
        return;
      }
    }
  }
  uint32_t sent() const { return __atomic_load_n(&sent_, __ATOMIC_RELAXED); }

 private:
  TickleFn tickle_;
  ClockFn clock_;
  uint64_t nextNs_ = 0;   // the earliest time of the next tickle
  uint32_t sent_ = 0;
};

}  // namespace pianohid

#ifdef KERNEL
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <mach/mach_time.h>

namespace pianohid {

// IOHIDFamily's export, with the types of its declaration (IOHIDFamily's own IOHIDFamilyPrivate.h: void
// IOHIDSystemActivityTickle(SInt32 nxEventType, IOService *sender)). No installed header carries it, so it is declared here. The k27
// kernel collection resolves it from the kept IOHIDFamily kext (com.apple.iokit.IOHIDFamily, a library of the three kexts'
// descriptors), as it resolves IOHIDDevice's.
extern "C" void IOHIDSystemActivityTickle(int32_t nxEventType, IOService *sender);

inline void systemTickle(int32_t eventType, void *sender) { IOHIDSystemActivityTickle(eventType, static_cast<IOService *>(sender)); }
inline uint64_t monotonicNs()
{
  uint64_t ns;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns;
}

// What a device holds: the kernel's tickle and clock.
class SystemUserActivity : public UserActivity {
 public:
  SystemUserActivity() : UserActivity(systemTickle, monotonicNs) {}
};

}  // namespace pianohid
#endif  // KERNEL

#endif  // PIANO_HID_ACTIVITY_H
