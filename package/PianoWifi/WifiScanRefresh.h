// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace pianowifi {

// A set of the channels a scan can visit, one bit each: 2.4 GHz channels 1-14, then 5 GHz 36-64, 100-144 and 149-177.
using ScanChannels = uint64_t;
constexpr uint32_t kScanChannelBits = 42;
constexpr ScanChannels kScanEveryChannel = (ScanChannels(1) << kScanChannelBits) - 1;

// The bit of a 20 MHz channel; 0: none of them (a 6 GHz channel, or no channel).
constexpr ScanChannels scanChannelOfFreq(uint32_t freq)
{
  if (freq == 2484) return ScanChannels(1) << 13;
  if (freq >= 2412 && freq <= 2472 && (freq - 2412) % 5 == 0) return ScanChannels(1) << (freq - 2412) / 5;
  if (freq >= 5180 && freq <= 5320 && freq % 20 == 0) return ScanChannels(1) << (14 + (freq - 5180) / 20);
  if (freq >= 5500 && freq <= 5720 && freq % 20 == 0) return ScanChannels(1) << (22 + (freq - 5500) / 20);
  if (freq >= 5745 && freq <= 5885 && (freq - 5745) % 20 == 0) return ScanChannels(1) << (34 + (freq - 5745) / 20);
  return 0;
}

// The radio's scan lock serializes these fields. Only the radio worker calls
// due/started/finished and owns the firmware command and the scan list.
// An ask names its channels. It runs as parts, one firmware scan each (WifiScanPart.h); the list is published after each part, and
// the part that completes the answer settles the ticket. Channels a part left for later follow by themselves.
struct WifiScanRefresh {
  static constexpr uint64_t kCooldownMs = 8000;
  static constexpr uint64_t kWaitMs = 4500;
  static constexpr uint64_t kPollMs = 100;
  static constexpr uint64_t kCacheReplyMs = 2000;
  // A scan for names (WifiNameScan.h) may first wait for a running scan to end, then runs its two active legs: the front end
  // waits this long for its end (the framework itself waits up to 20 s for SCAN_DONE once CARD_CAPABILITIES has bit 46).
  static constexpr uint64_t kNameWaitMs = 12000;

  uint64_t epoch = 1, settled = 0, published = 0;

  // 0: the list answers, every channel asked for was visited within the cooldown or is already on its way.
  uint64_t request(uint64_t now, bool usable, ScanChannels want = kScanEveryChannel) {
    if (!usable) return 0;
    expire(now);
    want = stale(want, now);
    if (!want && !activeNamed_) return 0;
    if (active_ && !(want & ~(channels_ | later_))) {
      notify_ = true;
      return active_;
    }
    if (!pending_) {
      pending_ = ++serial_;
      deadline_ = now + kWaitMs;
    }
    pendingChannels_ |= want;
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
    if (!safe && !active_) drop();   // what was left for later does not wait for a join, a leave or the radio's return
    if (!active_ && pending_ && !named_ && !(pendingChannels_ & ~fresh(now))) settlePending();   // visited meanwhile
    return safe && !active_ && (named_ || parts(now) || ((recovery_ || periodic) && now >= next_));
  }

  // The channels the next scan is for, when somebody asked for them or an earlier part left them; 0: a scan of everything (the
  // timer's, a recovery's). Not read while a scan for names waits, which goes first.
  ScanChannels parts(uint64_t now) const {
    return later_ | owed_ | (pending_ ? pendingChannels_ & ~fresh(now) : 0);
  }

  // A scan of every channel went out (or one for names).
  bool started() {
    notify_ = recovery_ || pending_;
    begin(kScanEveryChannel, 0, 0);
    activeNamed_ = named_;
    named_ = false;
    recovery_ = false;
    return notify_;
  }

  // A part went out: it visits `now`. `later` belongs to the same answer, `owed` follows after the answer.
  bool startedPart(ScanChannels now, ScanChannels later, ScanChannels owed) {
    notify_ = true;
    answer_ = pending_ || later_;   // else only owed channels are left: nobody waits
    begin(now, later, owed);
    return notify_;
  }

  // None of the channels asked for is one of the radio's: the list is the answer.
  void nothingToScan() {
    drop();
    if (pending_) settlePending();
  }

  // More parts follow the one that runs or just ended.
  bool more() const { return later_ || owed_; }

  // The pending scan names networks (its names wait in the owner's pool); the running one is such a scan.
  bool namedPending() const { return named_; }
  bool activeNamed() const { return activeNamed_; }

  void finished(uint64_t now, bool committed, bool foundCandidate = false) {
    rest(now, committed && active_ ? channels_ : kScanEveryChannel);
    if (!committed) later_ = owed_ = 0;   // a join waits, or the radio failed
    if (!active_) return;
    if (committed && (notify_ || foundCandidate)) published = active_;
    if (!later_) settled = active_;
    unsettled_ = later_ ? active_ : 0;
    active_ = 0;
    activeNamed_ = false;
  }

  // A scan that was cut off, by something other than a join: the station left or lost its access point, or the radio stops.
  // It did not hear the channels, so it is no answer (W-645): no cooldown follows it, and the next ask goes on the air.
  // `again` (the station left, the radio stays on): who waited for it waits for one more, on the idle radio, under the same
  // ticket; that scan's end, or its own wait, settles them. A scan for names gave its names up: it ends here.
  void cut(uint64_t now, bool again) {
    if (!active_) return;
    if (again && notify_ && answer_ && !activeNamed_ && !pending_) {
      pending_ = active_;
      pendingChannels_ = channels_ | later_;
      deadline_ = now + kWaitMs;
    } else {
      settled = active_;
    }
    later_ = owed_ = 0;
    active_ = 0;
    activeNamed_ = false;
  }

  // Level 6 scanned on the new radio before handing it over to the station.
  void initialScan(uint64_t now, bool committed) {
    if (committed) published = ++serial_;
    rest(now, kScanEveryChannel);
  }

  void invalidate(bool recover = false) {
    ++epoch;
    settled = serial_;
    published = active_ = pending_ = unsettled_ = 0;
    pendingChannels_ = later_ = owed_ = 0;
    named_ = activeNamed_ = false;
    recovery_ = recover;
  }

  void recover() { recovery_ = true; }
  bool isPublication(uint64_t pass, uint64_t ticket) const { return epoch == pass && published == ticket && ticket; }

 private:
  uint64_t serial_ = 0, active_ = 0, pending_ = 0, deadline_ = 0, next_ = 0;
  uint64_t unsettled_ = 0;   // the last part's ticket, while the channels left for later belong to its answer
  // the running scan's channels, the pending ask's, and those left for later: of the same answer, or owed after it
  ScanChannels channels_ = 0, pendingChannels_ = 0, later_ = 0, owed_ = 0;
  uint64_t rested_[kScanChannelBits] = {};   // each channel: when its cooldown ends
  bool recovery_ = false, notify_ = false, named_ = false, activeNamed_ = false, answer_ = true;

  void begin(ScanChannels now, ScanChannels later, ScanChannels owed) {
    active_ = pending_ ? pending_ : ++serial_;
    pending_ = unsettled_ = 0;
    pendingChannels_ = 0;
    if (now == kScanEveryChannel) answer_ = true;
    channels_ = now;
    later_ = later;
    owed_ = owed;
  }
  void rest(uint64_t now, ScanChannels channels) {
    next_ = now + kCooldownMs;
    for (uint32_t i = 0; i < kScanChannelBits; ++i)
      if (channels >> i & 1) rested_[i] = next_;
  }
  ScanChannels fresh(uint64_t now) const {
    ScanChannels out = 0;
    for (uint32_t i = 0; i < kScanChannelBits; ++i) out |= ScanChannels(now < rested_[i]) << i;
    return out;
  }
  // What an ask still needs: not the channels just visited, nor those that follow an answer by themselves.
  ScanChannels stale(ScanChannels want, uint64_t now) const {
    return want & kScanEveryChannel & ~fresh(now) & ~owed_ & ~(active_ && !answer_ ? channels_ : 0);
  }
  void drop() {
    if (unsettled_ > settled) settled = unsettled_;
    unsettled_ = 0;
    later_ = owed_ = 0;
  }
  void expire(uint64_t now) {
    if (pending_ && now >= deadline_) settlePending();
  }
  void settlePending() {
    settled = pending_;
    pending_ = 0;
    pendingChannels_ = 0;
    named_ = false;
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
