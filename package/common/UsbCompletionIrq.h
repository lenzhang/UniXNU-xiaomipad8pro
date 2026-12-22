// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "PianoIrq.h"

namespace pianousb {

constexpr bool completionIrqReadback(uint32_t bits)
{
  // ArmCpu returns Group 1, enabled and edge in bits 0..2.
  return (bits & 7u) == 3u;
}

// Count consecutive full watchdog periods without delivery. After one
// service attempt the next must prove its own stall.
struct CompletionStall {
  static constexpr uint32_t kPeriodMs = 20;
  static constexpr unsigned kPeriods = 3;
  unsigned periods = 0;
  bool sample(bool pendingWithoutDelivery)
  {
    if (!pendingWithoutDelivery) periods = 0;
    else if (++periods == kPeriods) {
      periods = 0;
      return true;
    }
    return false;
  }
};

using CompletionHandler = void (*)();

// Check a masked level after backoff before reopening it. Keep the longer
// delay if the level storms again soon after a quiet sample.
class CompletionStorm {
 public:
  void trip(uint64_t now)
  {
    if (masked_) return;
    if (now >= deadline_) stage_ = Stage::first;
    ++trips_;
    masked_ = true;
    deadline_ = now + (stage_ == Stage::first ? 1000 : kRetryMs);
  }

  template <class Quiet> bool recover(uint64_t now, Quiet quiet, uint32_t &parked)
  {
    if (!masked_) return true;
    if (now < deadline_) return false;
    if (quiet()) {
      if (stage_ == Stage::first) stage_ = Stage::second;
      deadline_ = now + kRetryMs;
      masked_ = false;
      return true;
    }
    if (stage_ == Stage::first) {
      stage_ = Stage::second;
      deadline_ = now + kRetryMs;
    } else {
      if (stage_ == Stage::second) parked = trips_;
      stage_ = Stage::parked;
      deadline_ = now + CompletionStall::kPeriodMs;
    }
    return false;
  }

 private:
  enum class Stage : uint8_t { first, second, parked };
  static constexpr uint32_t kRetryMs = 5000;
  uint64_t deadline_ = 0;
  uint32_t trips_ = 0;
  Stage stage_ = Stage::first;
  bool masked_ = false;
};

// All operations run under the line's interrupt-safe lock. The selected
// handler calls out unlocked, so it can mask its own interrupt.
struct CompletionIrqRoute {
  CompletionHandler owner = nullptr;
  unsigned inFlight = 0;
  bool armed = false, tripped = false;
  CompletionStorm storm;

  bool idle() const { return !owner && !inFlight; }
  bool bind(CompletionHandler handler)
  {
    if (!handler || !idle()) return false;
    owner = handler;
    tripped = false;
    storm = {};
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
    if (!handler || owner != handler) return false;
    armed = enable && !tripped;
    return true;
  }
  bool trip(CompletionHandler handler)
  {
    if (!arm(handler, false)) return false;
    tripped = true;
    return true;
  }
  bool tripStorm(CompletionHandler handler, uint64_t now)
  {
    if (!trip(handler)) return false;
    storm.trip(now);
    return true;
  }
  bool close(CompletionHandler handler)
  {
    if (!arm(handler, false)) return false;
    owner = nullptr;
    return true;
  }
  bool quiesce(CompletionHandler handler)
  {
    return idle() || (arm(handler, false) && !inFlight);
  }
  template <class Quiet> bool recover(CompletionHandler handler, uint64_t now, Quiet quiet, uint32_t &parked)
  {
    if (!handler || owner != handler || inFlight || !tripped || !storm.recover(now, quiet, parked)) return false;
    tripped = false;
    return true;
  }
};

template <class Quiesce, class Now, class Sleep>
bool waitForCompletionDrain(Quiesce quiesce, Now now, Sleep sleep, uint32_t timeoutMs)
{
  const uint64_t deadline = now() + timeoutMs;
  while (!quiesce()) {
    if (now() >= deadline) return false;
    sleep();
  }
  return true;
}

#ifdef KERNEL
inline constexpr char kUsbCompletionIrqFunction[] = "PianoUsbCompletionIrq";

// ArmCpu does not detach SPIs. Attach once, then mask and drain before
// changing the callback. A pending level is preserved across GIC masking.
class UsbCompletionLine {
 public:
  bool attach()
  {
    // The owning worker serializes attachment. PM and status readers may
    // run during a retry, so publish the lock before exposing the route.
    if (registered_) return ready_;
    if (result_ == kIOReturnExclusiveAccess) return false;   // ArmCpu has no detach
    auto *lock = routeLock();
    if (!lock) {
      lock = IOSimpleLockAlloc();
      if (!lock) return false;
      __atomic_store_n(&lock_, lock, __ATOMIC_RELEASE);
    }
    if (!gicd_) gicd_ = pianoirq::mapDevice(pianoirq::kGicd, pianoirq::kGicdBytes);
    if (!gicd_) return false;
    uint64_t router = 0;
    result_ = armcpu_spi_attach(kIntid, false, dispatch, this, &readback_, &router);
    if (result_ != kIOReturnSuccess) return false;   // do not mask another driver's line
    Held held(lock);
    registered_ = true;
    setEnabled(false);
    ready_ = completionIrqReadback(readback_);
    return ready_;
  }

  uint32_t readback() const { return readback_; }
  IOReturn result() const { return result_; }

  template <class Eligible> bool bind(CompletionHandler handler, Eligible eligible)
  {
    auto *lock = routeLock();
    if (!lock) return false;
    Held held(lock);
    return ready_ && eligible() && route_.bind(handler);
  }

  template <class Enabled> bool update(CompletionHandler handler, Enabled enabled)
  {
    Held held(routeLock());
    const bool before = route_.armed;
    if (!route_.arm(handler, enabled())) return false;
    if (before != route_.armed) setEnabled(route_.armed);
    return route_.armed;
  }

  void trip(CompletionHandler handler)
  {
    Held held(routeLock());
    if (route_.trip(handler)) setEnabled(false);
  }
  void tripStorm(CompletionHandler handler, uint64_t now)
  {
    Held held(routeLock());
    if (route_.tripStorm(handler, now)) setEnabled(false);
  }
  template <class Enabled, class Reset> uint32_t recover(CompletionHandler handler, uint64_t now, Enabled enabled, Reset reset)
  {
    auto *lock = routeLock();
    if (!lock) return 0;
    Held held(lock);
    const auto quiet = [&] {
      // GICD_ISPENDR reflects the pending level even while delivery is masked.
      return !(pianoirq::rd32(gicd_ + 0x200 + 4 * (kIntid / 32)) & pianoirq::gicdBit(kIntid));
    };
    uint32_t parked = 0;
    if (!route_.recover(handler, now, quiet, parked)) return parked;
    reset();
    if (enabled()) {
      route_.arm(handler, true);
      setEnabled(true);
    }
    return 0;
  }
  // Keep a short primary-context MMIO sequence inside the mask boundary.
  // Quiesce can rule out device accesses even if the callback has yet to return.
  template <class Action> bool whileArmed(CompletionHandler handler, Action action)
  {
    Held held(routeLock());
    if (route_.owner != handler || !route_.armed) return false;
    action();
    return true;
  }
  bool live(CompletionHandler handler)
  {
    auto *lock = routeLock();
    if (!lock) return false;
    Held held(lock);
    return route_.owner == handler && !route_.tripped;
  }
  bool drain(CompletionHandler handler)
  {
    auto *lock = routeLock();
    if (!lock) return true;
    Held held(lock);
    if (route_.close(handler)) setEnabled(false);
    return route_.idle();
  }
  bool quiesce(CompletionHandler handler)
  {
    auto *lock = routeLock();
    if (!lock) return true;
    Held held(lock);
    const bool before = route_.armed;
    const bool drained = route_.quiesce(handler);
    if (before && !route_.armed) setEnabled(false);
    return drained;
  }
  bool idle()
  {
    auto *lock = routeLock();
    if (!lock) return true;
    Held held(lock);
    return route_.idle();
  }

 private:
  IOSimpleLock *routeLock() const { return __atomic_load_n(&lock_, __ATOMIC_ACQUIRE); }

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
      Held held(line.routeLock());
      handler = line.route_.select();
      if (!handler) line.setEnabled(false);
    }
    if (!handler) return;
    handler();
    Held held(line.routeLock());
    line.route_.complete();
  }

  void setEnabled(bool enable)
  {
    const uint32_t reg = enable ? 0x100 + 4 * (kIntid / 32) : pianoirq::gicdIcenabler(kIntid);
    pianoirq::wr32(gicd_ + reg, pianoirq::gicdBit(kIntid));
    pianoirq::dsb();
  }

  static constexpr uint32_t kIntid = pianoirq::intid(pianoirq::kSpiDwc3);
  IOSimpleLock *lock_ = nullptr;
  uintptr_t gicd_ = 0;
  uint32_t readback_ = 0;
  IOReturn result_ = kIOReturnNoMemory;
  CompletionIrqRoute route_{};
  bool registered_ = false, ready_ = false;
};
#endif
} // namespace pianousb
