// SPDX-License-Identifier: GPL-2.0-or-later
// The USB thread's wait between passes. The core's interrupt (SPI 133) and the producers' kicks (console and pipe writers, the
// network queues, sleep, the hand-off, the USB-C port) end it; a timer runs only for a deadline somebody set, and as the backstop
// while a host is on the link; with no host, or a host asleep, only a look once a minute. Portable (tests/usb_idle_host.cpp).
// needsBackstop, linkAsleep and kBackstopMs: https://github.com/yzddmr6/onepluspad-2pro-macos,
// a5be2fe9ae5f8631f6e310b462d865e67bbb52b4, drivers/soc/usb/Sm8750Dwc3/UsbIdle.h (BSD-2-Clause-Patent).
#pragma once
#include "Dwc3Regs.h"
#include "../common/UsbCompletionIrq.h"

namespace pianousb {

// A lost interrupt, or a log line printed where the kernel may not wake a thread, waits at most this long while a host is there:
// a host gives a standard request 5 s (USB 2.0 section 9.2.6.4; Linux USB_CTRL_GET_TIMEOUT).
constexpr uint32_t kBackstopMs = 1000;

// High/full-speed link states (DSTS.USBLNKST): 3 suspend (L2), 4 disconnected, 5 early suspend. No host traffic until a resume or a
// reset, and those arrive as events.
constexpr bool linkAsleep(uint32_t state) { return state == dwc3::kLinkDisconnected || dwc3::linkSuspended(state); }

// hostThere: a bus reset or a connection since the last disconnect. lineLive: the interrupt reaches the driver (attached, no storm).
constexpr bool needsBackstop(bool hostThere, uint32_t linkState, bool lineLive)
{
  return !lineLive || (hostThere && !linkAsleep(linkState));
}

// With no deadline the thread still looks once a minute.
constexpr uint32_t kLongestWaitMs = 60000;

// The first of the deadlines somebody set, in ms; 0: none.
struct Earliest {
  uint64_t at = 0;
  void add(uint64_t t) { if (t && (!at || t < at)) at = t; }
  uint32_t waitMs(uint64_t now) const { return at && at <= now ? 1 : at && at - now < kLongestWaitMs ? uint32_t(at - now) : kLongestWaitMs; }
};

// False: a deadline came.
template <class Wake, class Arm>
bool waitForDeviceWork(Wake &wake, uint32_t seen, Earliest due, uint64_t now, Arm arm)
{
  if (wake.now() != seen) return true;
  arm(seen);
  const uint32_t ms = due.waitMs(now);
  return wake.wait(seen, ms, ms >= kBackstopMs);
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
