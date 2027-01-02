// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace pianowifi {

// The radio's scan lock serializes these fields. Only the radio worker calls
// due/started/finished and owns the firmware command and the scan list.
struct WifiScanRefresh {
  static constexpr uint64_t kCooldownMs = 8000;
  static constexpr uint64_t kWaitMs = 4500;
  static constexpr uint64_t kPollMs = 100;
  static constexpr uint64_t kCacheReplyMs = 2000;
  // A scan for names (WifiNameScan.h) may first wait for a running scan to end, then runs its two active legs: the front end
  // waits this long for its end (the framework itself waits up to 20 s for SCAN_DONE once CARD_CAPABILITIES has bit 46).
  static constexpr uint64_t kNameWaitMs = 12000;

  uint64_t epoch = 1, settled = 0, published = 0;

  uint64_t request(uint64_t now, bool usable) {
    if (!usable) return 0;
    if (active_) {
      notify_ = true;
      return active_;
    }
    expire(now);
    if (now < next_) return 0;
    if (!pending_) {
      pending_ = ++serial_;
      deadline_ = now + kWaitMs;
    }
    return pending_;
  }

  // A live scan that names networks the list does not name (the owner keeps the names, under the same lock): it goes on the
  // air even inside the cooldown, since only probes that carry the names can find a network that hides its name. One that
  // comes while a scan runs does not ride it (that scan carries no names): it waits as the next pending scan. Another named
  // ask before that one started pools into it (the same ticket). 0 while the radio is not usable.
  // `fresh`: no named scan was pending (the owner's pool of names starts anew).
  uint64_t requestNamed(uint64_t now, bool usable, bool *fresh = nullptr) {
    if (!usable) return 0;
    expire(now);
    if (fresh) *fresh = !named_;
    if (!pending_) pending_ = ++serial_;
    deadline_ = now + kNameWaitMs;
    named_ = true;
    return pending_;
  }

  bool due(uint64_t now, bool safe, bool periodic) {
    expire(now);
    return safe && !active_ && (now >= next_ || named_) && (recovery_ || pending_ || periodic);
  }

  bool started() {
    notify_ = recovery_ || pending_;
    active_ = pending_ ? pending_ : ++serial_;
    activeNamed_ = named_;
    pending_ = 0;
    named_ = false;
    recovery_ = false;
    return notify_;
  }

  // The pending scan names networks (its names wait in the owner's pool); the running one is such a scan.
  bool namedPending() const { return named_; }
  bool activeNamed() const { return activeNamed_; }

  void finished(uint64_t now, bool committed, bool foundCandidate = false) {
    next_ = now + kCooldownMs;
    if (!active_) return;
    if (committed && (notify_ || foundCandidate)) published = active_;
    settled = active_;
    active_ = 0;
    activeNamed_ = false;
  }

  // A scan that was cut off, by something other than a join: the station left or lost its access point, or the radio stops.
  // It did not hear the channels, so it is no answer (W-645): no cooldown follows it, and the next ask goes on the air.
  // `again` (the station left, the radio stays on): who waited for it waits for one more, on the idle radio, under the same
  // ticket; that scan's end, or its own wait, settles them. A scan for names gave its names up: it ends here.
  void cut(uint64_t now, bool again) {
    if (!active_) return;
    if (again && notify_ && !activeNamed_ && !pending_) {
      pending_ = active_;
      deadline_ = now + kWaitMs;
    } else {
      settled = active_;
    }
    active_ = 0;
    activeNamed_ = false;
  }

  // Level 6 scanned on the new radio before handing it over to the station.
  void initialScan(uint64_t now, bool committed) {
    if (committed) published = ++serial_;
    next_ = now + kCooldownMs;
  }

  void invalidate(bool recover = false) {
    ++epoch;
    settled = serial_;
    published = active_ = pending_ = 0;
    named_ = activeNamed_ = false;
    recovery_ = recover;
  }

  void recover() { recovery_ = true; }
  bool isPublication(uint64_t pass, uint64_t ticket) const { return epoch == pass && published == ticket && ticket; }

 private:
  uint64_t serial_ = 0, active_ = 0, pending_ = 0, deadline_ = 0, next_ = 0;
  bool recovery_ = false, notify_ = false, named_ = false, activeNamed_ = false;

  void expire(uint64_t now) {
    if (pending_ && now >= deadline_) {
      settled = pending_;
      pending_ = 0;
      named_ = false;
    }
  }
};

// A stop command only requests cancellation. Keep firmware ownership until
// the matching terminal event, even after the Apple80211 request times out.
struct WifiScanFlight {
  static constexpr uint64_t kStopWaitMs = 500;
  uint64_t deadline = 0, stopBy = 0;
  bool started = false, done = false, completed = false, stopSent = false;

  void begin(uint64_t limit) { *this = {}; deadline = limit; }
  void cancel(uint64_t now) { if (!stopBy) stopBy = now + kStopWaitMs; }
  bool needsCancel(uint64_t now, bool safe) const { return !safe || stopBy || (!done && now >= deadline); }
  bool collecting() const { return started && !done && !stopBy; }
  bool shouldStop(uint64_t now) const { return stopBy && !done && !stopSent && now < stopBy; }
  bool unconfirmed(uint64_t now) const { return stopBy && !done && now >= stopBy; }
  bool needsRestart(uint64_t now, bool powered) const { return powered && unconfirmed(now); }
  bool succeeded() const { return done && completed && !stopBy; }
};

// An unresponsive scan engine needs a reset before it can share the vdev
// again. A fresh pass's initial scan does not prove that refreshes work.
struct WifiScanRecovery {
  bool spent = false;

  bool takeRestart(bool powered) {
    if (!powered || spent) return false;
    spent = true;
    return true;
  }
  void reset() { spent = false; }
};
}
