// SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent
// The USB-C port as UCSI last confirmed it, for PianoDwc3's device session and PianoUsbHost's host session: one word on IOResources,
// written by PianoUsbHost (the port's owner) for every connector status PianoPower commits, read by PianoDwc3's USB thread, which it
// wakes at each change. No link dependency either way; without PianoUsbHost nothing is published and nothing follows it.
//
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos, 3a7ddf2408b37ff7f88eb4326f3cd632ec3bdf7a, 9a47cd20c9 and
// a5be2fe9ae5f8631f6e310b462d865e67bbb52b4, drivers/soc/power/UsbcWake.h (UsbcPresence, UsbcPort) and drivers/soc/usb/Sm8750Dwc3/
// Dwc3Gadget.h (followPort); BSD-2-Clause-Patent. Here the port's owner publishes the word, not the DSP's (its status comes by
// PianoUsbcContract.h), and the follower keeps one guard of the debug channel (piano-usb=3, the NCM link en2, usb-console): it clears
// the session override only while the port reads empty now, and never while a host drives the bus (configured, link ON).
// Portable (tests/usbc_presence_host.cpp, tests/usb_gadget_host.cpp).
#pragma once
#include <stdint.h>
#ifdef KERNEL
#include <IOKit/IOService.h>
#include <libkern/c++/OSData.h>
#include <kern/sched_prim.h>
#endif

namespace pianousb {

// Bits 1:0 the state, bits 31:2 the detaches, each a port read empty after a partner or after not knowing. Known: a committed connector
// status stands (no failure, link change or change indication since). A refresh or a repeated status changes nothing.
struct UsbcPresence {
  static constexpr const char *kResource = "PianoUsbcPresence";
  static constexpr uint32_t kUnknown = 0, kEmpty = 1, kPartner = 2;
  static constexpr uint32_t next(uint32_t word, bool known, bool connected)
  {
    const uint32_t state = !known ? kUnknown : connected ? kPartner : kEmpty;
    return ((word & ~3u) + (state == kEmpty && (word & 3u) != kEmpty ? 4u : 0u)) | state;
  }
  static constexpr uint32_t state(uint32_t word) { return word & 3u; }
  static constexpr uint32_t detaches(uint32_t word) { return word >> 2; }
  static constexpr bool empty(uint32_t word) { return state(word) == kEmpty; }
  static constexpr const char *stateName(uint32_t word)
  {
    return state(word) == kEmpty ? "empty" : state(word) == kPartner ? "partner" : "unknown";
  }
};

struct UsbcPort {
  volatile uint32_t word;               // UsbcPresence
  volatile uint32_t *volatile waiter;   // PianoDwc3's wake-up word: moved and woken after each change of `word`

  uint32_t read() const { return __atomic_load_n(&word, __ATOMIC_ACQUIRE); }
  // The reader that sleeps: with its word registered before it reads, no change goes unseen.
  void follow(volatile uint32_t *wake) { __atomic_store_n(&waiter, wake, __ATOMIC_SEQ_CST); }
  template <class Wakeup> void publish(uint32_t next, Wakeup wakeup)
  {
    if (next == word) return;
    __atomic_store_n(&word, next, __ATOMIC_SEQ_CST);
    if (volatile uint32_t *wake = __atomic_load_n(&waiter, __ATOMIC_SEQ_CST)) {
      __atomic_add_fetch(wake, 1, __ATOMIC_RELEASE);
      wakeup(wake);
    }
  }
#ifdef KERNEL
  // Published once PianoUsbHost starts, for the rest of the boot; null until then.
  static UsbcPort *find()
  {
    static UsbcPort *published;
    if (!published)
      if (OSData *d = OSDynamicCast(OSData, IOService::getResourceService()->getProperty(UsbcPresence::kResource)))
        if (d->getLength() == sizeof(UsbcPort)) published = static_cast<UsbcPort *>(const_cast<void *>(d->getBytesNoCopy()));
    return published;
  }
  void publish(uint32_t next)
  {
    publish(next, [](volatile uint32_t *wake) { thread_wakeup((event_t)(uintptr_t)wake); });
  }
#endif
};

// QSCRATCH's VBUS/session override (PianoUsbHw.h): HS_PHY_CTRL UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL and SS_PHY_CTRL
// LANE0_PWR_PRESENT, set or cleared together (the bits and order of Linux's dwc3-qcom vbus override: SS first, then HS).
struct SessionWords {
  uint32_t hs, ss;
};
constexpr uint32_t kSessionHsBits = (1u << 20) | (1u << 28), kSessionSsBits = 1u << 24;
constexpr SessionWords sessionWords(uint32_t hs, uint32_t ss, bool on)
{
  return on ? SessionWords{hs | kSessionHsBits, ss | kSessionSsBits} : SessionWords{hs & ~kSessionHsBits, ss & ~kSessionSsBits};
}
constexpr bool sessionOverrideOn(uint32_t hs, uint32_t ss)
{
  return (hs & kSessionHsBits) == kSessionHsBits && (ss & kSessionSsBits) == kSessionSsBits;
}

// The reader's side (PianoDwc3's USB thread, between passes, only while the gadget owns the controller). A UCSI-confirmed detach
// ends the device session as Linux's dwc3-qcom ends it when the role leaves device: the override cleared, RUN_STOP, the event
// buffer and the endpoints left as they are, so the core sees the session end and the next attach is a new one; the reconnect
// watchdog's and the controller recovery's budgets come back. A partner, or nothing known, sets the override again (every
// takeover sets it too: takenOver()).
enum class FollowDo : uint8_t { none, clear, set };
inline const char *followName(FollowDo d) { return d == FollowDo::clear ? "clear" : d == FollowDo::set ? "set" : "none"; }

struct UsbcFollow {
  bool enabled = true;          // piano-usb-ucsi-detach (default 1); 0: nothing follows the word
  bool counted = false;         // a published word was seen (its count is the baseline: detaches before it are not acted on)
  uint32_t seen = 0;            // the detaches acted on (or found already over)
  bool cleared = false;         // this follower cleared the override, and no takeover set it since
  bool deferredLogged = false;  // the live-session deferral of the current detach was noted
  // counters (the monitor's `usb`)
  uint32_t ended = 0, stale = 0, deferred = 0, rearmed = 0;

  // current: the word is published; word: it. live: a host drives the bus now (Gadget::sessionLive: the
  // device configured, the link ON). writable: awake, the glue clocked, the controller the gadget's (not lent, not parked).
  // budgets: set when a detach is over (the reconnect watchdog's and the recovery's budgets come back, whatever is written).
  FollowDo step(bool current, uint32_t word, bool live, bool writable, bool *budgets)
  {
    *budgets = false;
    if (!enabled) return FollowDo::none;
    const bool empty = current && UsbcPresence::empty(word);
    if (current) {
      const uint32_t n = UsbcPresence::detaches(word);
      if (!counted) {
        counted = true;
        seen = n;
      } else if (n != seen) {
        if (!empty) {   // seen late: a partner is in again (or nothing is known): that detach is over, nothing to end
          seen = n;
          deferredLogged = false;
          ++stale;
          *budgets = true;
        } else if (live) {   // a host drives the bus: this session is not the one that ended; wait (the next pass looks again)
          if (!deferredLogged) ++deferred;
          deferredLogged = true;
          return FollowDo::none;
        } else {
          return writable ? FollowDo::clear : FollowDo::none;
        }
      }
    }
    if (cleared && !empty && writable) return FollowDo::set;
    return FollowDo::none;
  }
  // The write step() asked for went through (false: not written, asked again at a later pass).
  void done(FollowDo d, uint32_t word, bool written, bool *budgets)
  {
    *budgets = false;
    if (!written) return;
    if (d == FollowDo::clear) {
      seen = UsbcPresence::detaches(word);
      cleared = true;
      deferredLogged = false;
      ++ended;
      *budgets = true;
    } else if (d == FollowDo::set) {
      cleared = false;
      ++rearmed;
    }
  }
  // A takeover (boot, reclaim, cold restart) set the override.
  void takenOver() { cleared = false; }
};

}  // namespace pianousb
