// SPDX-License-Identifier: GPL-2.0-or-later AND BSD-2-Clause-Patent
// The USB-C port as UCSI last confirmed it, for PianoDwc3's device session and PianoUsbHost's host session: one word on IOResources,
// written by PianoUsbHost (the port's owner) for every connector status PianoPower commits, read by PianoDwc3's USB thread, which it
// wakes at each change. No link dependency either way; without PianoUsbHost nothing is published and nothing follows it.
//
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos, 3a7ddf2408b37ff7f88eb4326f3cd632ec3bdf7a, 9a47cd20c9,
// a5be2fe9ae5f8631f6e310b462d865e67bbb52b4 and 239f0fe48d (the override follows the partner), drivers/soc/power/UsbcWake.h
// (UsbcPresence, UsbcSession, UsbcPort) and drivers/soc/usb/Sm8750Dwc3/Dwc3Gadget.h (followPort); BSD-2-Clause-Patent. Here the
// port's owner publishes the word, not the DSP's (its status comes by PianoUsbcContract.h), and the follower keeps the debug channel
// (piano-usb=3, the NCM link en2, usb-console) in three places where theirs does not: the override is on from the boot until UCSI
// first says what the port has, it never goes off while a host drives the bus (configured, link ON), and a port UCSI no longer
// answers for gets it back whatever was on it last.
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
  static constexpr uint32_t kUnknown = 0, kEmpty = 1, kHost = 2, kPeripheral = 3;   // kHost: a computer or a charger
  // UCSI's connector partner type: 2 a UFP, 4 a powered cable and a UFP (a stick, a drive, a hub, a dock).
  static constexpr bool peripheral(unsigned partnerType) { return partnerType == 2 || partnerType == 4; }
  static constexpr uint32_t next(uint32_t word, bool known, bool connected, unsigned partnerType)
  {
    const uint32_t state = !known ? kUnknown : !connected ? kEmpty : peripheral(partnerType) ? kPeripheral : kHost;
    return ((word & ~3u) + (state == kEmpty && (word & 3u) != kEmpty ? 4u : 0u)) | state;
  }
  static constexpr uint32_t state(uint32_t word) { return word & 3u; }
  static constexpr uint32_t detaches(uint32_t word) { return word >> 2; }
  static constexpr const char *stateName(uint32_t word)
  {
    constexpr const char *names[4] = {"unknown", "empty", "computer or charger", "peripheral"};
    return names[state(word)];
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

// The reader's side (PianoDwc3's USB thread, between passes, only while the gadget owns the controller): the override is on for a
// computer or a charger and off for an empty port or a peripheral, written at each takeover and at each change, with RUN_STOP, the
// event buffer and the endpoints left as they are, as Linux's dwc3-qcom does with the role. The D+ pull-up it enables feeds an unpowered
// partner's VBUS past vSafe0V (0.8 V, USB Type-C): the port then never sees the stick as a sink, stays empty and gives no 5 V.
// Not knowing leaves the override as it is, as Linux leaves the role; but one that is off comes on again after kWaitUs of it: there is
// no UCSI then to see the computer that is plugged in, and the debug channel must not need one.
// A detach gives the reconnect watchdog's and the controller recovery's budgets back.
enum class FollowDo : uint8_t { none, clear, set };
inline const char *followName(FollowDo d) { return d == FollowDo::clear ? "clear" : d == FollowDo::set ? "set" : "none"; }

struct UsbcFollow {
  static constexpr uint64_t kWaitUs = 15000000;
  bool enabled = true;          // piano-usb-ucsi-detach (default 1); 0: nothing follows the word, the override stays on
  bool counted = false;         // a published word was seen (its count is the baseline: detaches before it are not acted on)
  uint32_t seen = 0;            // the detaches acted on (or found already over)
  bool want = true;             // the override as the port asks for it; kept across takeovers
  bool on = true;               // as written last
  uint64_t until = 0;           // nothing known with the override off: on at this time (0: not waiting)
  bool deferredLogged = false;  // the live-session deferral was noted
  // counters (the monitor's `usb`)
  uint32_t ended = 0, stale = 0, deferred = 0, rearmed = 0;

  // current: the word is published; word: it. live: a host drives the bus now (Gadget::hostDrives). writable: awake, the glue clocked,
  // the controller the gadget's (not lent, not parked). budgets: set when a detach is over.
  FollowDo step(bool current, uint32_t word, bool live, bool writable, uint64_t nowUs, bool *budgets)
  {
    *budgets = false;
    if (!enabled) return FollowDo::none;
    read(current, word, nowUs);
    if (current && counted && UsbcPresence::detaches(word) != seen && want) {   // seen late: a partner is in again, or nothing is known
      seen = UsbcPresence::detaches(word);
      ++stale;
      *budgets = true;
    }
    if (want == on) {
      deferredLogged = false;
      if (current) baseline(word, budgets);
      return FollowDo::none;
    }
    if (!want && live) {   // the host that drives the bus is not what UCSI reports: wait (the next pass looks again)
      if (!deferredLogged) ++deferred;
      deferredLogged = true;
      return FollowDo::none;
    }
    if (!writable) return FollowDo::none;
    return want ? FollowDo::set : FollowDo::clear;
  }
  // The write step() asked for went through (false: not written, asked again at a later pass).
  void done(FollowDo d, uint32_t word, bool written, bool *budgets)
  {
    *budgets = false;
    if (!written || d == FollowDo::none) return;
    on = d == FollowDo::set;
    deferredLogged = false;
    ++(on ? rearmed : ended);
    baseline(word, budgets);
  }
  // A takeover (boot, wake, reclaim, cold restart) writes the override this returns, whatever the core had.
  bool takeOver(bool current, uint32_t word, uint64_t nowUs)
  {
    if (!enabled) return true;
    read(current, word, nowUs);
    deferredLogged = false;
    return on = want;
  }
  // The override is on: the partner may be a computer (the link watch waits for one).
  bool session() const { return on; }
  // When step() changes its mind by the clock alone (nowUs's time, 0: never).
  uint64_t dueUs() const { return until; }

 private:
  void read(bool current, uint32_t word, uint64_t nowUs)
  {
    const uint32_t state = current ? UsbcPresence::state(word) : UsbcPresence::kUnknown;
    if (state != UsbcPresence::kUnknown) {
      want = state == UsbcPresence::kHost;
      until = 0;
    } else if (on) {
      want = true;
    } else if (!want) {
      if (!until) until = nowUs + kWaitUs;
      if (nowUs >= until) {
        want = true;
        until = 0;
      }
    }
    if (current && !counted) {
      counted = true;
      seen = UsbcPresence::detaches(word);
    }
  }
  void baseline(uint32_t word, bool *budgets)
  {
    if (!counted || UsbcPresence::detaches(word) == seen) return;
    seen = UsbcPresence::detaches(word);
    *budgets = true;
  }
};

}  // namespace pianousb
