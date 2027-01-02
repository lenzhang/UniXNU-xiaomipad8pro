// SPDX-License-Identifier: BSD-2-Clause-Patent
// A keyboard, a mouse or a trackpad on USB or Bluetooth as a reason to light the display (docs/policy.md section 15). WindowServer
// lights it for a key of any keyboard, but the activity filter of 27 passes over a pointer that moves while the display is off, and
// nothing in the kernel counts a report of a device that is not a driver of ours (include/PianoHidActivity.h). So PianoPolicy is one
// more client of each such device's IOHIDEventService and asks for the display itself. Portable: the rules; ExternalInput.cpp: the
// services. Host test: tests/policy_host.cpp.
#pragma once
#include <stdint.h>

namespace pianopolicy {

// IOHIDEventTypes.h: the type of an event, and a field as type << 16 | index.
constexpr uint32_t kHidButton = 2, kHidKeyboard = 3, kHidScroll = 6, kHidPointer = 17;
constexpr uint32_t hidField(uint32_t type, uint32_t index) { return type << 16 | index; }

inline bool externalTransport(const char *t)
{
  const auto starts = [t](const char *with) {
    const char *at = t;
    while (*with && *at == *with) ++at, ++with;
    return !*with;
  };
  return t && (starts("USB") || starts("Bluetooth"));
}

// What the user does: a press, a click, a turn of the wheel, a movement. A release or a report without a movement (some mice send
// one when they wake or rest) is nobody's doing. field(f): the event's integer value of field f.
template <class Field>
bool externalUserInput(uint32_t type, const Field &field)
{
  switch (type) {
  case kHidButton: return field(hidField(type, 0)) != 0;       // the button mask
  case kHidKeyboard: return field(hidField(type, 2)) != 0;     // down
  case kHidScroll:
  case kHidPointer:
    return field(hidField(type, 0)) != 0 || field(hidField(type, 1)) != 0 || (type == kHidPointer && field(hidField(type, 3)) != 0);
  default: return false;
  }
}

// Between a device's reports (up to 1000 a second) and the worker: nothing while the display is lit, then one turn per kGapMs.
class ExternalGate {
 public:
  static constexpr uint64_t kGapMs = 200;
  void dark(bool dark) { __atomic_store_n(&dark_, dark, __ATOMIC_RELEASE); }
  bool dark() const { return __atomic_load_n(&dark_, __ATOMIC_ACQUIRE); }
  bool pass(uint64_t nowMs)
  {
    uint64_t next = __atomic_load_n(&next_, __ATOMIC_RELAXED);
    return dark() && nowMs >= next &&
           __atomic_compare_exchange_n(&next_, &next, nowMs + kGapMs, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
  }

 private:
  bool dark_ = false;
  uint64_t next_ = 0;
};

}  // namespace pianopolicy

#ifdef KERNEL
class IOService;
// Opens every IOHIDEventService of a USB or Bluetooth device, now and later, and calls moved(owner) for the user's input that passes
// the gate. moved runs on the device's own delivery thread.
bool externalInputWatch(IOService *owner, pianopolicy::ExternalGate *gate, void (*moved)(IOService *owner));
#endif
