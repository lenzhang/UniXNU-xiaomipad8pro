// SPDX-License-Identifier: GPL-2.0-or-later
// The USB-C port as UCSI confirms it, for PianoDwc3's device session (and PianoUsbHost's host session): one word PianoUsbHost's port
// manager publishes on IOResources (kResource) from the committed connector status it already follows, and PianoDwc3 reads without
// linking against PianoUsbHost or PianoPower. Without PianoUsbHost's UCSI path (piano-usbhost < 4, no relay, UCSI never ready) the
// word is absent or reads "unknown", and every follower here does nothing: the VBUS/session override stays the takeover's alone.
//
// Adapted from onepluspad-2pro-macos 3a7ddf2 "end the device session at a UCSI-confirmed detach" and 9a47cd2 (UsbcWake.h
// UsbcPresence, Dwc3Gadget.h followPort; BSD-2-Clause-Patent, see UPSTREAM). Differences, each a guard for the debug channel
// (piano-usb=3, the NCM link en2, the usb-console):
//   - a detach is counted only once an empty port has stood for kConfirmMs on committed status (a bouncing read counts nothing);
//   - the publication carries a validity deadline: a word its writer stopped refreshing reads "unknown" (the override comes back);
//   - the follower clears the override only while the port reads empty NOW (a detach seen late, after a partner came back, only
//     gives the budgets back) and never while a host drives the bus (configured, link ON): a stale detach cannot end a live session.
// Portable, no I/O (tests/usbc_presence_host.cpp, tests/usb_gadget_host.cpp).
#pragma once
#include <stdint.h>

namespace pianousb {

// The word: bits 1:0 the port's state, bits 31:2 the detaches UCSI confirmed since PianoUsbHost started.
struct UsbcPresence {
  static constexpr const char *kResource = "PianoUsbcPresence";
  static constexpr uint32_t kVersion = 1;
  static constexpr uint32_t kUnknown = 0, kEmpty = 1, kPartner = 2;
  static constexpr uint32_t state(uint32_t word) { return word & 3u; }
  static constexpr uint32_t detaches(uint32_t word) { return word >> 2; }
  static constexpr bool empty(uint32_t word) { return state(word) == kEmpty; }
  static constexpr const char *stateName(uint32_t word)
  {
    return state(word) == kEmpty ? "empty" : state(word) == kPartner ? "partner" : "unknown";
  }
};

// The published block (an OSData of exactly this size on IOResources). The writer stores word, then validUntilMs (release); the
// reader loads validUntilMs, then word (acquire). A reader that sees an old deadline treats the word as unknown.
struct UsbcPresenceBlock {
  uint32_t version;
  uint32_t word;
  uint64_t validUntilMs;   // mach_absolute_time in ms (both kexts' nowMs)
};
static_assert(sizeof(UsbcPresenceBlock) == 16, "the published layout");

// The reader's view of one block: the word if the block is current, else unknown (the count is kept: no detach is made up).
inline bool presenceCurrent(const UsbcPresenceBlock &b, uint64_t nowMs)
{
  return b.version == UsbcPresence::kVersion && nowMs <= b.validUntilMs;
}

// The writer's side (PianoUsbHost's port manager, one pass at a time). known: a committed connector status stands (fresh, not the
// prior status PianoPower holds while an indication resolves); connected: its connected bit. A refresh, a repeated status or a
// notification changes nothing; a port read empty after a partner, or after not knowing, is a detach once it stood kConfirmMs.
class UsbcPresenceTracker {
public:
  static constexpr uint64_t kConfirmMs = 500;    // an empty read must stand this long, on every pass, before it is a detach
  static constexpr uint64_t kTtlMs = 5000;       // a publication older than this reads unknown
  static constexpr uint64_t kRefreshMs = 2000;   // the writer publishes at least this often while the port reads empty

  uint32_t word() const { return word_; }
  bool confirming() const { return pending_; }

  // One pass. Returns the word to publish.
  uint32_t step(bool known, bool connected, uint64_t now)
  {
    if (!known) {
      pending_ = false;
      word_ = (word_ & ~3u) | UsbcPresence::kUnknown;
    } else if (connected) {
      pending_ = false;
      word_ = (word_ & ~3u) | UsbcPresence::kPartner;
    } else if (!UsbcPresence::empty(word_)) {
      if (!pending_) {
        pending_ = true;
        emptySince_ = now;
      }
      if (now - emptySince_ >= kConfirmMs) {
        pending_ = false;
        word_ = ((word_ & ~3u) + 4u) | UsbcPresence::kEmpty;
      }
    }
    return word_;
  }
  // When the writer must run again on its own (a confirmation due, the refresh of an empty port); 0 none.
  uint64_t deadline(uint64_t now) const
  {
    if (pending_) return emptySince_ + kConfirmMs;
    return UsbcPresence::empty(word_) ? now + kRefreshMs : 0;
  }

private:
  uint32_t word_ = 0;
  bool pending_ = false;
  uint64_t emptySince_ = 0;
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
  bool counted = false;         // a current word was seen (its count is the baseline: detaches before it are not acted on)
  uint32_t seen = 0;            // the detaches acted on (or found already over)
  bool cleared = false;         // this follower cleared the override, and no takeover set it since
  bool deferredLogged = false;  // the live-session deferral of the current detach was noted
  // counters (the monitor's `usb`)
  uint32_t ended = 0, stale = 0, deferred = 0, rearmed = 0;

  // current: the block is current (presenceCurrent); word: its word. live: a host drives the bus now (Gadget::sessionLive: the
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
