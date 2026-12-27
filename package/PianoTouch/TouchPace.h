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
// Whether the loop reads at the busy pace (every announced frame at once): a contact or a gesture, the decoder learning, watchdog
// frames, and (with gpio162's latch) the controller still active, until it has announced no frame for kQuietMs, as Ubuntu's IRQ
// thread reads every frame the controller announces. The w49-r5u6 runs of 2026-12-06 (both pads): after a lift and kHoldMs the
// controller went on scanning at ~100 Hz without waiting for reads; the rest pace's late reads landed mid-rewrite (~47 % bad
// checksums), every bad frame dropped the forming contact, and the controller never went quiet again: touch dead.
inline bool paceBusy(bool contact, bool learning, bool watchdog, bool latch, const Quiet &q)
{
  return contact || learning || watchdog || (latch && !q.quiet);
}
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

// A duplicate cannot advance the tracker or its stall deadline. A stream of duplicates still counts toward transport recovery.
inline bool interruptsContact(FrameResult result) { return result != FrameResult::usable && result != FrameResult::duplicate; }
constexpr unsigned kFrameFaultRun = 50;
struct FrameRecovery {
  unsigned faults = 0, watchdog = 0;
  bool pending = false;
  uint64_t retryAt = 0;

  void observed(FrameResult result)
  {
    if (result == FrameResult::usable) {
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
