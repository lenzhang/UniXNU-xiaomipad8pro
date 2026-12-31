// SPDX-License-Identifier: BSD-2-Clause-Patent
// GPIO162 raw status is the only frame cue. Quiet, contact stall and CPU hold
// deadlines perform housekeeping without reading the controller (touch.md §13).
#ifndef PIANO_TOUCH_PACE_H
#define PIANO_TOUCH_PACE_H
#include <stdint.h>

namespace pianotouch {

constexpr uint32_t kHoldMs = 1500, kStallMs = 250;
// The controller quiet: no edge for kQuietMs (active it announces a frame every ~12.6 ms, or one scan after each read at the rest
// pace); active again after kActiveEdges edges (an idling one announces a single frame every ~1.5 s).
constexpr uint32_t kQuietMs = 400, kActiveEdges = 3;
struct Quiet {
  bool quiet = false;
  uint32_t edges = 0, quiets = 0;
  uint64_t lastEdgeMs = 0;
  // An edge taken: true when it makes the controller active again (kActiveEdges edges, each within kQuietMs of the one before).
  bool edge(uint64_t nowMs)
  {
    const bool close = nowMs >= lastEdgeMs && nowMs - lastEdgeMs < kQuietMs;
    lastEdgeMs = nowMs;
    if (!quiet) return false;
    edges = close ? edges + 1 : 1;
    if (edges < kActiveEdges) return false;
    quiet = false;
    return true;
  }
  // Each pass: true when the controller has just gone quiet.
  bool step(uint64_t nowMs)
  {
    if (quiet || nowMs < lastEdgeMs || nowMs - lastEdgeMs < kQuietMs) return false;
    quiet = true;
    edges = 0;
    ++quiets;
    return true;
  }
  // A download and start: active until it goes quiet.
  void started(uint64_t nowMs)
  {
    quiet = false;
    edges = 0;
    lastEdgeMs = nowMs;
  }
};
// A contact or a gesture that got no frame for kStallMs: released (frames lost).
inline bool stalled(bool live, uint64_t nowMs, uint64_t lastReadMs) { return live && nowMs >= lastReadMs && nowMs - lastReadMs >= kStallMs; }

enum class StallAction : uint8_t { none, lift, cancel };
struct ContactStall {
  uint64_t lastDecodedMs = 0;
  bool clear = false;

  // Only fresh decoded contact data can change the deadline or confirm a lift.
  void decoded(uint64_t nowMs, unsigned points)
  {
    lastDecodedMs = nowMs;
    clear = points == 0;
  }
  StallAction action(bool live, uint64_t nowMs) const
  {
    if (!stalled(live, nowMs, lastDecodedMs)) return StallAction::none;
    return clear ? StallAction::lift : StallAction::cancel;
  }
};

// Nt36536Protocol.h NT36536_WATCHDOG_REPORTS. Piano has the same six-byte
// FD/FE signature after the leading dummy. Retry only a failed restoration
// (TouchWake.h, Linux NVT_TOUCH_ESD_CHECK_PERIOD).
constexpr uint32_t kWatchdogRun = 4, kWatchdogRetryMs = 1500;
// A corrupt/missing transfer breaks the watchdog signature run, but still counts toward the SPI fault limit.
enum class FrameResult : uint8_t { usable, duplicate, handshake, watchdog, invalid };
// Stale observations must be close enough to fall within successive idle checks. Start with a checked full
// frame. The eighth observation uses a full read again to drain the event buffer, and can also deliver fresh input.
struct StaleIrq {
  static constexpr unsigned kDrainAt = 8;
  static constexpr unsigned kBackoffAt = 16, kLongBackoffAt = 32;
  static constexpr uint32_t kMaxGapMs = kQuietMs, kDozeIdleMs = 3000;
  unsigned run = 0;
  uint64_t lastMs = 0;
  bool reDozed = false;

  void reset() { *this = {}; }
  void expire(uint64_t now) { if (run && (now < lastMs || now - lastMs > kMaxGapMs)) reset(); }
  bool drainNext() const { return run == kDrainAt - 1; }
  bool probeNext() const { return run && !drainNext(); }
  uint32_t backoffMs() const { return run >= kLongBackoffAt ? 32 : run >= kBackoffAt ? 16 : 0; }
  bool reDozeDue(uint64_t now, uint64_t lastInteraction) const
  {
    return run >= kBackoffAt && !reDozed && now >= lastInteraction && now - lastInteraction >= kDozeIdleMs;
  }

  void observed(FrameResult result, uint64_t now)
  {
    if (result != FrameResult::duplicate) {
      reset();
      return;
    }
    if (run < kLongBackoffAt) ++run;
    lastMs = now;
  }
};

// Observe the command acknowledgement on the frame thread without blocking touch input on a command poll.
struct StormDoze {
  enum class Ack : uint8_t { wait, done, failed };
  uint64_t pollMs = 0, deadlineMs = 0;

  bool pending() const { return pollMs != 0; }
  bool due(uint64_t now) const { return pending() && now >= pollMs; }
  void sent(uint64_t now) { pollMs = now + 10; deadlineMs = now + 110; }
  void cancel() { pollMs = 0; }

  Ack observed(uint64_t now, bool readOk, uint8_t status)
  {
    if (readOk && status && now < deadlineMs) {
      pollMs = now + 10;
      return Ack::wait;
    }
    cancel();
    return readOk && !status ? Ack::done : Ack::failed;
  }
};

// The controller's idle mode is entered by the host, every time. A touch takes the controller out of it, and it then announces every
// frame of its active scan (120 a second) until the mode is asked for again: the stock THP daemon's thp_set_doze_mode_func does that
// after every touch. Android's log of the stock system (80 touches): 245 ms after the last finger is up BF19 = 1 (the idle baseline
// updated, from a clear glass), 250 ms after that BF01 = 2 (the idle mode); a finger that lands in between drops the second one, and
// neither is ever sent with a finger down. The same two commands here (Nt36532.h start), once nothing has been on the glass for
// kDozeIdleMs.
struct IdleDoze {
  enum class Send : uint8_t { none, baseline, mode };
  static constexpr uint32_t kModeAfterMs = 250;   // the stock daemon's, from the baseline command to the mode command
  // A controller that stays active is asked again after 6 s, 12 s, 24 s, 48 s, then once a minute (TouchWake.h kActiveIdleWaitMs):
  // a hand hovering or a short disturbance is over soon, and for one that never goes quiet two commands a minute cost nothing beside
  // the 7200 frames it announces in that minute.
  static constexpr uint32_t kRetryMaxMs = 60000;
  uint64_t clearMs = 0;            // the last time the glass was in use, or the controller idle
  uint64_t retryMs = 0, modeMs = 0;
  unsigned tries = 0;

  // Each pass of the frame thread: what to send now. clear: fresh frames, and in them no contact and no pen, no recovery going on.
  Send step(uint64_t now, bool clear, bool quiet, uint64_t lastInteraction, bool baseline)
  {
    if (!clear || quiet) {
      *this = {};
      clearMs = now;
      return Send::none;
    }
    if (modeMs) {
      if (now < modeMs) return Send::none;
      modeMs = 0;
      return Send::mode;
    }
    const uint64_t since = clearMs > lastInteraction ? clearMs : lastInteraction;
    if (now < since || now - since < StaleIrq::kDozeIdleMs || now < retryMs) return Send::none;
    ++tries;
    const uint32_t pace = tries < 5 ? StaleIrq::kDozeIdleMs << tries : kRetryMaxMs;
    retryMs = now + pace;
    if (!baseline) return Send::mode;
    modeMs = now + kModeAfterMs;
    return Send::baseline;
  }
};

// A duplicate or unreadable frame is one dropped frame: it cannot advance the tracker or its stall deadline, and the tracker
// holds a live contact through it. A stream of them still counts toward transport recovery. A handshake is the controller alive
// with no frame. Only a watchdog block (the controller's frame stream itself failed) interrupts a live contact at once.
inline bool interruptsContact(FrameResult result) { return result == FrameResult::watchdog; }
constexpr unsigned kFrameFaultRun = 50;
struct FrameRecovery {
  unsigned faults = 0, watchdog = 0;
  bool pending = false;
  uint64_t retryAt = 0;

  void observed(FrameResult result)
  {
    if (result == FrameResult::usable || result == FrameResult::handshake) {
      faults = watchdog = 0;
      pending = false;
      return;
    }
    if (faults < kFrameFaultRun) ++faults;
    if (result != FrameResult::watchdog) watchdog = 0;
    else if (watchdog < kWatchdogRun) ++watchdog;
    pending = pending || watchdog >= kWatchdogRun || faults >= kFrameFaultRun;
  }
  bool due(uint64_t now, bool reporting) const { return reporting && pending && now >= retryAt; }
  void finished(uint64_t now, bool recovered)
  {
    faults = watchdog = 0;
    pending = !recovered;
    retryAt = recovered ? 0 : now + kWatchdogRetryMs;
  }
};

// The CPU latency hold of a read burst (piano-touch-cpu-hold; piano_cpuidle_latency_hold, k27 0061, docs/power.md §2): taken at
// the first busy pass, released kHoldMs after the last one, so frames read on every edge while a finger is on the panel are never
// started late by a CPU leaving a deep idle state (Ubuntu: reads 43-51 % slow without its 2000 us hold), and the idle frames
// never hold it.
struct BurstHold {
  uint64_t lastBusyMs = 0;
  bool held = false;
  uint32_t takes = 0;
  // After each pass: 1 take the hold now, -1 release it now, 0 nothing.
  int step(uint64_t nowMs, bool busy)
  {
    if (busy || nowMs < lastBusyMs) lastBusyMs = nowMs;
    const bool want = busy || (held && nowMs - lastBusyMs < kHoldMs);
    if (want == held) return 0;
    held = want;
    if (want) ++takes;
    return want ? 1 : -1;
  }
};

}  // namespace pianotouch
#endif
