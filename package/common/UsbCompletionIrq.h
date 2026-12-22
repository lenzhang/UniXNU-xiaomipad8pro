// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "PianoIrq.h"

namespace pianousb {

constexpr bool completionIrqReadback(uint32_t bits)
{
  // ArmCpu returns Group 1, enabled and edge in bits 0..2.
  return (bits & 7u) == 3u;
}

// A level IRQ may arrive just as the watchdog samples the pending bit.
// Confirm that the same condition still holds after a short delivery window.
constexpr uint32_t kCompletionIrqGraceMs = 1;
constexpr bool silentCompletionIrq(uint32_t before, uint32_t after, bool pending)
{
  return pending && before == after;
}

using CompletionHandler = void (*)();

// All operations run under the line's interrupt-safe lock. The selected
// handler calls out unlocked, so it can mask its own interrupt.
struct CompletionIrqRoute {
  CompletionHandler owner = nullptr;
  unsigned inFlight = 0;
  bool armed = false, tripped = false;

  bool idle() const { return !owner && !inFlight; }
  bool bind(CompletionHandler handler)
  {
    if (!handler || !idle()) return false;
    owner = handler;
    tripped = false;
    return true;
  }
  CompletionHandler select()
  {
    if (!armed) return nullptr;
    ++inFlight;
    return owner;
  }
  void complete() { --inFlight; }
  bool arm(CompletionHandler handler, bool enable)
  {
    if (owner != handler) return false;
    armed = enable && !tripped;
    return true;
  }
  bool trip(CompletionHandler handler)
  {
    if (!arm(handler, false)) return false;
    tripped = true;
    return true;
  }
  bool close(CompletionHandler handler)
  {
    if (!arm(handler, false)) return false;
    owner = nullptr;
    return true;
  }
};

#ifdef KERNEL
inline constexpr char kUsbCompletionIrqFunction[] = "PianoUsbCompletionIrq";

// ArmCpu does not detach SPIs. Attach once, then mask and drain before
// changing the callback. A pending level is preserved across GIC masking.
class UsbCompletionLine {
 public:
  bool attach()
  {
    if (attempted_) return ready_;
    attempted_ = true;
    lock_ = IOSimpleLockAlloc();
    if (!lock_) return false;
    const IOReturn result = line_.attach(pianoirq::intid(pianoirq::kSpiDwc3), false, dispatch, this);
    if (result != kIOReturnSuccess) return false;   // do not mask another driver's line
    Held held(lock_);
    setEnabled(false);
    ready_ = completionIrqReadback(line_.readback);
    return ready_;
  }

  uint32_t readback() const { return line_.readback; }
  IOReturn result() const { return lock_ ? line_.result : kIOReturnNoMemory; }

  template <class Eligible> bool bind(CompletionHandler handler, Eligible eligible)
  {
    if (!lock_) return false;
    Held held(lock_);
    return ready_ && eligible() && route_.bind(handler);
  }

  template <class Enabled> void update(CompletionHandler handler, Enabled enabled)
  {
    Held held(lock_);
    if (route_.arm(handler, enabled())) setEnabled(route_.armed);
  }

  void trip(CompletionHandler handler)
  {
    Held held(lock_);
    if (route_.trip(handler)) setEnabled(false);
  }
  bool armed(CompletionHandler handler)
  {
    Held held(lock_);
    return route_.owner == handler && route_.armed;
  }
  bool live(CompletionHandler handler)
  {
    if (!lock_) return false;
    Held held(lock_);
    return route_.owner == handler && !route_.tripped;
  }
  bool drain(CompletionHandler handler)
  {
    if (!lock_) return true;
    Held held(lock_);
    if (route_.close(handler)) setEnabled(false);
    return route_.idle();
  }
  bool idle()
  {
    if (!lock_) return true;
    Held held(lock_);
    return route_.idle();
  }

 private:
  struct Held {
    explicit Held(IOSimpleLock *l) : lock(l), interrupts(IOSimpleLockLockDisableInterrupt(l)) {}
    ~Held() { IOSimpleLockUnlockEnableInterrupt(lock, interrupts); }
    IOSimpleLock *lock;
    boolean_t interrupts;
  };

  static void dispatch(void *context)
  {
    auto &line = *static_cast<UsbCompletionLine *>(context);
    CompletionHandler handler;
    {
      Held held(line.lock_);
      handler = line.route_.select();
      if (!handler) line.setEnabled(false);
    }
    if (!handler) return;
    handler();
    Held held(line.lock_);
    line.route_.complete();
  }

  void setEnabled(bool enable)
  {
    const uint32_t id = line_.id;
    const uint32_t reg = enable ? 0x100 + 4 * (id / 32) : pianoirq::gicdIcenabler(id);
    pianoirq::wr32(line_.gicd + reg, pianoirq::gicdBit(id));
    pianoirq::dsb();
  }

  IOSimpleLock *lock_ = nullptr;
  pianoirq::SpiLine line_{};
  CompletionIrqRoute route_{};
  bool attempted_ = false, ready_ = false;
};
#endif
} // namespace pianousb
