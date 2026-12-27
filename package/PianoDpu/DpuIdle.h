// SPDX-License-Identifier: GPL-2.0-or-later
// The slices worker owns the display-off rate and its verified return to
// 120 Hz. While lit, DpuStill.h owns the porch on every compatible timing.
// No elapsed-time decision here can race its frame-start interrupt.
#pragma once
#include <stdint.h>
#include <string.h>
#include "DpuModes.h"
#include "penrate/PenDemand.h"
#include "DpuStill.h"

namespace pianodpu {
namespace idle {

// Accept the old mask on the dark-control interface. Bits 1..3 no longer
// select a lit policy. Activity goes to the panel IRQ gate unconditionally.
constexpr unsigned kBitDark = 1u, kBitsAll = 15u;
// Source layout for the shared argument and sysctl readers until the
// companion patch removes their lit controls. No lit decision uses them.
constexpr unsigned kBitStatic = 2u;
constexpr uint32_t kMaxDeepMs = 600000;
constexpr unsigned kHighHz = modes::kInheritedModeHz;   // published rate of the dark worker's 120 Hz profile
constexpr unsigned kBurstFrames = 2;
constexpr uint32_t kBurstWindowMs = 250;
// Keep the existing one-second swap count for diagnostics only.
constexpr uint32_t kContentWindowMs = 1000;
constexpr unsigned kContentRing = 66;
constexpr uint32_t kMinIdleMs = 100, kMaxIdleMs = 600000;
constexpr unsigned kDarkIdleHz = 10;          // piano-dark-idle's dark rate: the 120 Hz VFP family's floor (modes::vfpRate)
constexpr uint32_t kDisplayOnWaitMs = 150;   // the synchronous display-on call waits at least this long for 120 Hz ...
// ... and longer from a slow rate: the up-switch's worst case is the window and the latch at the old rate (two of its frames), two
// edges at 120 Hz and the colour replay (one old frame): measured on the model 34 ms from 60 Hz, 68 from 30, 201 from 10.
constexpr uint32_t displayOnWaitMs(unsigned hz)
{
  const uint32_t worst = (3u * modes::frameBudgetUs(hz ? hz : kHighHz) + 2u * modes::frameBudgetUs(kHighHz)) / 1000 + 10;
  return worst > kDisplayOnWaitMs ? worst : kDisplayOnWaitMs;
}

struct Settings {
  unsigned bits = 0;
  unsigned idleHz = kStillHz;
  uint32_t deepMs = 0;
  unsigned darkHz = 30;      // the display-off target (stock's lowest listed rate)
  uint32_t idleMs = 1100;    // existing wake-key hold while dark (Android debug.sf.set_idle_timer_ms)
  bool darkIdleUsesConfiguredRate = false;   // the built-in presentation pair uses darkHz in the coordinated dark state
};
constexpr bool validRate(unsigned hz) { return modes::vfpRate(hz); }
constexpr bool validIdleMs(uint32_t ms) { return ms >= kMinIdleMs && ms <= kMaxIdleMs; }
constexpr bool valid(const Settings &s)
{
  return s.bits <= kBitsAll && validRate(s.darkHz) && validIdleMs(s.idleMs);
}

enum class Reason : uint8_t { none, off, dark, frame, input, displayOn, mode };
inline const char *reasonName(Reason r)
{
  switch (r) {
    case Reason::off: return "off";
    case Reason::dark: return "display-off";
    case Reason::frame: return "frame";
    case Reason::input: return "input";
    case Reason::displayOn: return "display-on";
    case Reason::mode: return "mode-call";
    case Reason::none: break;
  }
  return "none";
}

// The decision engine. Times in ms of a monotonic clock. Not thread safe: the kernel holds the slices' lock around every call.
class Controller {
 public:
  PenDemand pen;
  struct Decision {
    unsigned hz = kHighHz;   // the rate wanted now
    uint64_t nextMs = 0;     // decide again then (0: only at the next event)
    Reason why = Reason::none;
  };

  // A new configuration (validated by the caller). A change of bits or targets is not activity; the next decide() applies it.
  void configure(const Settings &s) { s_ = s; }
  // piano-dark-idle bit 0: the display-off mode holds (on) or not. Not activity; the next decide() applies it.
  void setDarkIdle(bool on) { darkIdle_ = on; }
  bool darkIdle() const { return darkIdle_; }
  // The bits and the dark rate in force (the user's, with the display-off mode's on top while it holds).
  unsigned bits() const { return s_.bits | (darkIdle_ ? kBitDark : 0u); }
  unsigned darkHz() const { return darkIdle_ && !s_.darkIdleUsesConfiguredRate ? kDarkIdleHz : s_.darkHz; }
  const Settings &settings() const { return s_; }

  // The macOS contract is established (the first verified mode call): before it nothing is lowered.
  void arm(uint64_t) { armed_ = true; }
  bool armed() const { return armed_; }
  void holdFixed(unsigned hz) { armed_ = false; hz_ = hz; }

  // Swaps also supply the GPU's lit burst signal. Cursor-only presents
  // count separately and never enter the GPU's composition history.
  bool frame(uint64_t nowMs, bool *litBurst = nullptr)
  {
    ++frames_;
    cring_[chead_] = nowMs;
    chead_ = (chead_ + 1) % kContentRing;
    ring_[head_] = nowMs;
    head_ = (head_ + 1) % kBurstFrames;
    if (count_ < kBurstFrames) ++count_;
    const bool burst = count_ >= kBurstFrames && nowMs - ring_[head_] <= kBurstWindowMs;   // ring_[head_]: the oldest of the last N
    if (litBurst) *litBurst = displayOn_ && burst && ring_[head_] > displayMs_;
    lastWhy_ = Reason::frame;
    return armed_ && displayOn_ && hz_ != kHighHz;
  }
  bool cursor(uint64_t)
  {
    ++cursors_;
    lastWhy_ = Reason::frame;
    return armed_ && displayOn_ && hz_ != kHighHz;
  }
  bool input(uint64_t nowMs)
  {
    ++inputs_;
    lastInput_ = nowMs;
    lastWhy_ = Reason::input;
    return armed_ && hz_ != kHighHz;
  }
  // The display power (true: on). On restores any outstanding dark transaction.
  bool display(bool on, uint64_t nowMs)
  {
    if (on == displayOn_) return on && hz_ != kHighHz;
    displayOn_ = on;
    displayMs_ = nowMs;
    if (on) lastWhy_ = Reason::displayOn;
    return on ? hz_ != kHighHz : (bits() & kBitDark) != 0;
  }
  bool displayOn() const { return displayOn_; }

  Decision decide(uint64_t nowMs) const
  {
    if (!armed_) return {hz_, 0, Reason::off};
    if (broken_ || !bits()) return {kHighHz, 0, Reason::off};
    if (!displayOn_ && (bits() & kBitDark)) {
      // Input while dark (a key that will wake the display) holds 120 Hz for idleMs; frames while dark do not. Not in the display-off
      // mode: there only the display coming on raises the rate (after the GPU's DDR vote is back up).
      if (!darkIdle_ && lastInput_ >= displayMs_ && lastInput_ && nowMs < lastInput_ + s_.idleMs)
        return {kHighHz, lastInput_ + s_.idleMs, Reason::input};
      return {darkHz(), 0, Reason::dark};
    }
    return {kHighHz, 0, lastWhy_};
  }

  // Frames (swaps) in the last kContentWindowMs, capped at kContentRing (the state line's content_frames).
  unsigned contentFrames(uint64_t nowMs) const
  {
    unsigned n = 0;
    for (unsigned k = 1; k <= kContentRing && k <= frames_; ++k) {
      if (nowMs - cring_[(chead_ + kContentRing - k) % kContentRing] >= kContentWindowMs) break;
      ++n;
    }
    return n;
  }

  // The rate the panel runs at now (after a committed or rolled-back switch).
  void applied(unsigned hz) { hz_ = hz; }
  unsigned hz() const { return hz_; }
  void disable() { broken_ = true; }
  void rearm() { broken_ = false; }   // after a failure, on a root write of the bits
  bool broken() const { return broken_; }
  uint64_t frames() const { return frames_; }
  uint64_t cursors() const { return cursors_; }
  uint64_t inputs() const { return inputs_; }
  Reason lastActivityReason() const { return lastWhy_; }

 private:
  Settings s_;
  bool armed_ = false, broken_ = false, displayOn_ = true, darkIdle_ = false;
  uint64_t displayMs_ = 0, lastInput_ = 0;
  Reason lastWhy_ = Reason::none;
  uint64_t ring_[kBurstFrames] = {};
  unsigned head_ = 0, count_ = 0;
  uint64_t cring_[kContentRing] = {};
  unsigned chead_ = 0;
  uint64_t frames_ = 0, cursors_ = 0, inputs_ = 0;
  unsigned hz_ = kHighHz;
};

// Time at each rate (the state sysctl's "time at each rate"), up to kRates distinct rates plus the rest.
class RateClock {
 public:
  static constexpr unsigned kRates = 8;
  void start(unsigned hz, uint64_t nowMs)
  {
    hz_ = hz;
    sinceMs_ = nowMs;
  }
  void change(unsigned hz, uint64_t nowMs)
  {
    add(hz_, nowMs - sinceMs_);
    hz_ = hz;
    sinceMs_ = nowMs;
  }
  // ms at hz including the running interval.
  uint64_t ms(unsigned hz, uint64_t nowMs) const
  {
    uint64_t t = hz == hz_ ? nowMs - sinceMs_ : 0;
    for (unsigned i = 0; i < used_; ++i)
      if (hz_s_[i] == hz) t += ms_[i];
    return t;
  }
  unsigned used() const { return used_; }
  unsigned rateAt(unsigned i) const { return i < used_ ? hz_s_[i] : 0; }
  uint64_t otherMs() const { return otherMs_; }
  unsigned current() const { return hz_; }

  // Every rate seen (the running one included), in first-seen order: n entries at most.
  unsigned rates(unsigned *out, unsigned n) const
  {
    unsigned k = 0;
    for (unsigned i = 0; i < used_ && k < n; ++i) out[k++] = hz_s_[i];
    bool seen = false;
    for (unsigned i = 0; i < used_; ++i) seen |= hz_s_[i] == hz_;
    if (!seen && hz_ && k < n) out[k++] = hz_;
    return k;
  }

 private:
  void add(unsigned hz, uint64_t t)
  {
    if (!hz) return;
    for (unsigned i = 0; i < used_; ++i)
      if (hz_s_[i] == hz) {
        ms_[i] += t;
        return;
      }
    if (used_ < kRates) {
      hz_s_[used_] = hz;
      ms_[used_++] = t;
    } else {
      otherMs_ += t;
    }
  }
  unsigned hz_s_[kRates] = {};
  uint64_t ms_[kRates] = {};
  unsigned used_ = 0, hz_ = 0;
  uint64_t sinceMs_ = 0, otherMs_ = 0;
};

// How a failed attempt ended (the state sysctl's fail_outcome).
enum class Outcome : uint8_t { none, refused, storeFree, rolledBack, unverified };
inline const char *outcomeName(Outcome o)
{
  switch (o) {
    case Outcome::refused: return "refused";
    case Outcome::storeFree: return "store-free";
    case Outcome::rolledBack: return "rolled-back";
    case Outcome::unverified: return "UNVERIFIED";
    case Outcome::none: break;
  }
  return "none";
}

// The last failure, kept for the boot (the kernel log ring can lose it): what failed, how it ended, and the measurement it saw.
struct Failure {
  const char *why = "";          // the transaction's or the refusal's reason (a static string; register names for read-backs)
  const char *restoreWhy = "";   // the rollback's own failure, if any
  Outcome outcome = Outcome::none;
  Reason reason = Reason::none;  // the decision that asked for the switch
  unsigned from = 0, to = 0;
  uint64_t milliHz = 0;          // the cadence measured (0: none)
  uint32_t frames[2] = {0, 0}, periodUs = 0, us = 0;
  uint32_t lockstep = 0;         // the measure's lockstep verdict (0: the bonded DSI halves' frame-start estimates disagreed;
                                 // the rate fields alone cannot show it — 2026-12-12 pad1 Boot 2 refused on this clause)
  uint32_t underruns = 0, pendingFlush = 0;
  uint64_t atMs = 0;
};

// The transaction statistics the state sysctl prints.
struct Stats {
  uint32_t transitions = 0, downs = 0, ups = 0, failures = 0, retries = 0;
  uint32_t lastUs = 0, lastUpUs = 0, maxUpUs = 0, lastDownUs = 0;
  uint32_t displayOnWaits = 0, displayOnTimeouts = 0, lastDisplayOnWaitUs = 0;
  uint32_t rearms = 0;
  Reason lastReason = Reason::none;
  const char *lastWhy = "";   // the last refusal or failure (a static string)
  Failure fail;               // the last failure (store-free retries are not failures)
  // A counter per distinct failure reason (refusals, rollbacks, unverified), the first kReasons of them; the rest in otherFailures.
  static constexpr unsigned kReasons = 8;
  struct Count {
    const char *why;
    uint32_t n;
  } counts[kReasons] = {};
  unsigned countsUsed = 0;
  uint32_t otherFailures = 0;
  void count(const char *why)
  {
    if (!why) why = "";
    for (unsigned i = 0; i < countsUsed; ++i)
      if (counts[i].why == why || !strcmp(counts[i].why, why)) {
        ++counts[i].n;
        return;
      }
    if (countsUsed < kReasons) counts[countsUsed++] = {why, 1};
    else ++otherFailures;
  }
  void failed(const Failure &f)
  {
    fail = f;
    ++failures;
    lastWhy = f.why;
    count(f.why);
  }
};

}  // namespace idle
}  // namespace pianodpu
