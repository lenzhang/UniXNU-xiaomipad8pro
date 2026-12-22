// SPDX-License-Identifier: GPL-2.0-or-later
// The USB thread's bookkeeping deadlines and completion watchdog. SPI 133 and producer kicks wake the thread between deadlines.
// Portable (tests/usb_idle_host.cpp).
#pragma once
#include "Dwc3Regs.h"
#include "../common/UsbCompletionIrq.h"

namespace pianousb {

enum class UsbTier : uint8_t { busy, open, attached, idle };
constexpr const char *tierName(UsbTier t)
{
  return t == UsbTier::busy ? "busy" : t == UsbTier::open ? "open" : t == UsbTier::attached ? "attached" : "idle";
}

// One pass's view of the link.
struct UsbActivity {
  bool configured;            // SET_CONFIGURATION 1
  bool portOpen;              // a port's DTR set (console, pipe, input port)
  bool netUp;                 // the NCM data interface selected
  bool ep0Active;             // a control transfer in its data or status stage
  bool txPending;             // bytes waiting for an open port whose IN endpoint is free
  uint32_t linkState;         // DSTS.USBLNKST
  uint64_t sinceActivityMs;   // since the last pass that saw an event, moved log bytes or was kicked
  uint64_t sinceEventMs;      // since the last pass that saw an event (or the thread's start)
};

constexpr uint32_t kBusyHoldMs = 200, kQuietMs = 3000;

constexpr UsbTier usbTier(const UsbActivity &a)
{
  // Pending EP0/IN work cannot make progress until the host resumes.
  if (dwc3::linkSuspended(a.linkState)) return UsbTier::idle;
  if (a.ep0Active || a.txPending || a.sinceActivityMs < kBusyHoldMs) return UsbTier::busy;
  if (a.linkState == dwc3::kLinkDisconnected || (!a.configured && a.sinceEventMs >= kQuietMs)) return UsbTier::idle;
  if (a.configured && (a.portOpen || a.netUp)) return UsbTier::open;
  return UsbTier::attached;
}

constexpr uint32_t usbPeriodMs(UsbTier tier, bool logNotifies)
{
  return tier == UsbTier::busy ? 10 : tier == UsbTier::open ? (logNotifies ? 250 : 20) : tier == UsbTier::attached ? 200 : 1000;
}

// A kick can shorten the wait or change its tier. It cannot restart an
// observation interval or be counted as another period of pending events.
class DeviceCompletionWatchdog {
 public:
  void delivered() { *this = {}; }
  void armed(bool value) { armed_ = value; }
  template <class Pending> bool pollUnarmed(bool live, Pending pending)
  {
    if (armed_ || !live) return false;
    // Producer kicks can keep the masks closed. Pending work on a live
    // route in that case belongs to this pass, without charging a stall.
    delivered();
    return pending();
  }
  bool due(uint64_t now) const { return deadline_ && now >= deadline_; }
  bool observe(bool pending)
  {
    deadline_ = 0;
    return stall_.sample(pending);
  }
  uint32_t waitMs(uint64_t now, uint32_t bookkeepingMs, bool live)
  {
    uint32_t period = CompletionStall::kPeriodMs;
    if (live && !stall_.periods && bookkeepingMs > period) period = bookkeepingMs;
    const uint64_t deadline = now + period;
    if (!deadline_ || deadline < deadline_) deadline_ = deadline;
    const uint64_t remaining = deadline_ > now ? deadline_ - now : 1;
    return remaining < bookkeepingMs ? uint32_t(remaining) : bookkeepingMs;
  }

 private:
  CompletionStall stall_;
  uint64_t deadline_ = 0;
  bool armed_ = false;
};

template <class Wake, class Arm>
bool waitForDeviceWork(Wake &wake, uint32_t seen, uint32_t period, bool coalesce, Arm arm)
{
  if (wake.now() != seen) return true;
  arm(seen);
  return wake.wait(seen, period, coalesce);
}

// Once the reset budget is spent, a new session rearms it after an observed
// disconnect and reconnect, or when the worker parks for system sleep.
class UsbRecovery {
 public:
  static constexpr unsigned kTries = 3;
  static constexpr uint32_t kRetryMs = 1000;

  void clear() { *this = {}; }
  unsigned attempts() const { return attempts_; }
  bool exhausted() const { return attempts_ >= kTries; }

  void attempted(uint64_t nowMs, bool ok)
  {
    ++attempts_;
    retryAtMs_ = ok ? 0 : nowMs + kRetryMs;
  }

  void observeLink(uint32_t state)
  {
    if (!exhausted()) return;
    if (state == dwc3::kLinkDisconnected) detached_ = true;
    if (detached_ && state == 0) clear();
  }

  uint32_t waitMs(uint64_t nowMs, bool clocked) const
  {
    if (!clocked || exhausted()) return kRetryMs;
    return nowMs < retryAtMs_ ? uint32_t(retryAtMs_ - nowMs) : 0;
  }

 private:
  uint64_t retryAtMs_ = 0;
  unsigned attempts_ = 0;
  bool detached_ = false;
};

// The core interrupt's primary handler: events pending (GEVNTCOUNT) with the interrupt unmasked -> mask it
// (GEVNTSIZ bit 31: the level line drops) and wake the thread, which unmasks after it has taken the events; anything else is an
// entry with nothing to deassert, for the storm guard.
enum class IrqAction : uint8_t { mask, stray };
constexpr IrqAction dwc3IrqAction(uint32_t gevntcount, uint32_t gevntsiz)
{
  return (gevntcount & 0xffffu) && !(gevntsiz & (1u << 31)) ? IrqAction::mask : IrqAction::stray;
}

}  // namespace pianousb
