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
// What counts (W-186): what the user does, never what a driver does or what merely lasts.
//   - A report a driver made (a cancel, a release: PianoKeyboard's Origin::driver, PianoTouch's NativeOrigin::driver) never tickles.
//   - The touch screen and the cover's multitouch device report every contact in every frame, so a taken report says nothing by itself:
//     ContactActivity below counts a new contact, a lift, and a contact that moved. A finger that rests counts once, when it lands.
//     Until 2026-12-24 every such frame tickled (one per kMinGapNs), and a tickle between a sleep request and the display-off cancel
//     (37 to 75 ms) puts the kernel back to full wake: the power button with a finger on the glass did not sleep
//     (host-checks/20261217-display/rea-1222/REA-touch-sleep-no-sleep-1224.md).
//   - A key, a button and a pointer movement are reported when they happen, so a report of theirs is the user's doing as it is.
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
  // the device's threads claims the gap tickles, the others inside it do nothing. True: this call told IOHIDSystem.
  bool tickle(void *sender)
  {
    const uint64_t now = clock_();
    uint64_t next = __atomic_load_n(&nextNs_, __ATOMIC_RELAXED);
    while (now >= next) {
      if (__atomic_compare_exchange_n(&nextNs_, &next, now + kMinGapNs, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        __atomic_add_fetch(&sent_, 1, __ATOMIC_RELAXED);
        tickle_(kNullEvent, sender);
        return true;
      }
    }
    return false;
  }
  uint32_t sent() const { return __atomic_load_n(&sent_, __ATOMIC_RELAXED); }

 private:
  TickleFn tickle_;
  ClockFn clock_;
  uint64_t nextNs_ = 0;   // the earliest time of the next tickle
  uint32_t sent_ = 0;
};

// Which reports of a device that sends all its contacts in every frame are the user's doing. It holds the contacts macOS has (those of
// the last report it took), each with the position at which it last counted: where it landed, or where it was at the last tickle its
// own movement gave. So a slow drag counts each time it has gone the distance, however little it moves per frame, and the wobble of a
// resting finger never adds up. A landing or a lift inside the limiter's gap is covered by the tickle at most kMinGapNs before it; a
// movement inside it stays owed, wherever the contact goes meanwhile, and a later report gives it. The caller serialises the calls (one
// device, one delivery thread or lock).
struct ActivityContact {
  uint8_t id;      // the device's own contact identifier
  int32_t x, y;    // the report's units
  bool start = false;   // the report says it begins here: a landing, whatever was held under its identifier
};
template <unsigned Contacts>
class ContactActivity {
 public:
  // A report of the user's that macOS took: c[0..n) are the contacts down in it. A contact counts as moved once either axis is moveX or
  // moveY (the report's units) away from where it last counted. tickle: UserActivity's, true when it told IOHIDSystem.
  template <class Tickle>
  void user(const ActivityContact *c, unsigned n, int32_t moveX, int32_t moveY, const Tickle &tickle)
  {
    bool acted = false;
    for (Held &h : held_) {
      if (!h.down) continue;
      const ActivityContact *now = find(c, n, h.at.id);
      if (!now || now->start) {
        h.down = false;
        acted = true;
        continue;
      }
      h.owed |= far(now->x, h.at.x, moveX) || far(now->y, h.at.y, moveY);
      acted |= h.owed;
    }
    for (unsigned k = 0; k < n; ++k) acted |= land(c[k]);
    if (!acted || !tickle()) return;
    for (Held &h : held_)
      if (h.down && h.owed) h = Held{true, false, *find(c, n, h.at.id)};
  }
  // A report of the user's that macOS did not take: nothing counts, and a contact that is not down in it is over. (Kept, it would make
  // the next one with its identifier at its place look like a finger that rests.)
  void refused(const ActivityContact *c, unsigned n)
  {
    for (Held &h : held_) {
      const ActivityContact *now = h.down ? find(c, n, h.at.id) : nullptr;
      h.down = now && !now->start;
    }
  }
  // A report the driver made (a cancel, a release): it ends every contact, taken or not, and nobody did anything.
  void driver()
  {
    for (Held &h : held_) h.down = false;
  }

 private:
  struct Held {
    bool down = false, owed = false;   // owed: it moved, and the limiter has let no tickle through since
    ActivityContact at = {};
  } held_[Contacts];

  static bool far(int32_t a, int32_t b, int32_t move) { return a - b >= move || b - a >= move; }
  static const ActivityContact *find(const ActivityContact *c, unsigned n, uint8_t id)
  {
    for (unsigned k = 0; k < n; ++k)
      if (c[k].id == id) return &c[k];
    return nullptr;
  }
  // True: a contact macOS did not have.
  bool land(const ActivityContact &c)
  {
    Held *free = nullptr;
    for (Held &h : held_) {
      if (h.down && h.at.id == c.id) return false;
      if (!h.down && !free) free = &h;
    }
    if (free) *free = Held{true, false, c};
    return free != nullptr;
  }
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
