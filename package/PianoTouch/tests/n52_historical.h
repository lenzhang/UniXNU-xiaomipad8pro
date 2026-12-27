// SPDX-License-Identifier: BSD-2-Clause-Patent
// Archive of the old TouchPace rules for the attend/desk image comparisons
// in touch_host.cpp only. No driver includes this simulation.
// Whether the loop reads at the busy pace (every announced frame at once): a contact or a gesture, the decoder learning, watchdog
// frames, and (with gpio162's latch) the controller still active, until it has announced no frame for kQuietMs, as Ubuntu's IRQ
// thread reads every frame the controller announces. The w49-r5u6 runs of 2026-12-06 (both pads): after a lift and kHoldMs the
// controller went on scanning at ~100 Hz without waiting for reads; the rest pace's late reads landed mid-rewrite (~47 % bad
// checksums), every bad frame dropped the forming contact, and the controller never went quiet again: touch dead.
inline bool paceBusy(bool contact, bool learning, bool watchdog, bool latch, const Quiet &q)
{
  return contact || learning || watchdog || (latch && !q.quiet);
}
constexpr uint32_t kIdleReadMs = 50, kIdleReadMinMs = 20, kIdleReadMaxMs = 200;
constexpr uint32_t kQuietIrqGuardMs = 1000;

inline uint32_t idleIrqGuardMs(uint32_t idleMs, bool blind, bool proven, bool maintenance)
{
  if (blind) return 20;
  return proven && !maintenance ? kQuietIrqGuardMs : idleMs;
}
constexpr uint32_t kNoEdgeBusyMs = 50, kNoEdgeMinMs = 25, kNoEdgeRestMs = 50, kNoEdgeOldMs = 200, kMutedReadMs = 200;
// An announced frame waits at most this long for its read (the idle period is at most kIdleReadMaxMs, the display off kMutedReadMs).
constexpr uint32_t kMaxWaitMs = kIdleReadMaxMs > kMutedReadMs ? kIdleReadMaxMs : kMutedReadMs;
constexpr uint32_t kFrameCycleUs = 12600;   // a read (5.1 ms at 9.6 MHz) and the next frame's scan (~7.5 ms), measured: ~79 a second

struct TouchPace {
  uint32_t idleMs;   // 0: every frame (the old loop)
  uint64_t lastBusyMs;
  uint32_t blindMs = 0;   // piano-touch-noedge: 0 never a read without an announced frame; else the busy delay of the old rules
  static uint32_t clampIdle(uint32_t ms) { return !ms ? 0 : ms < kIdleReadMinMs ? kIdleReadMinMs : ms > kIdleReadMaxMs ? kIdleReadMaxMs : ms; }
  static uint32_t clampBlind(uint32_t ms) { return !ms ? 0 : ms < kNoEdgeMinMs ? kNoEdgeMinMs : ms > kNoEdgeOldMs ? kNoEdgeOldMs : ms; }
  // After each loop pass: whether the loop paces idle frames now (busy: the panel's state after the last decoded frame).
  bool idle(uint64_t nowMs, bool busy)
  {
    if (busy || nowMs < lastBusyMs) lastBusyMs = nowMs;
    return idleMs && nowMs - lastBusyMs >= kHoldMs;
  }
  // At rest: how long to sleep before the latch is looked at (0: the idle period is over: look now).
  uint32_t sleepMs(uint64_t nowMs, uint64_t lastReadMs) const
  {
    const uint64_t due = lastReadMs + idleMs;
    return nowMs < due ? uint32_t(due - nowMs) : 0;
  }
  // The old rules (blindMs): how long after the last read a frame was read without an edge.
  uint32_t noEdgeMs(bool rest) const { return !idleMs ? kNoEdgeOldMs : rest ? idleMs + kNoEdgeRestMs : blindMs; }
};
inline TouchPace touchPace(uint32_t idleMs, uint64_t startMs, uint32_t blindMs = 0)
{
  return TouchPace{TouchPace::clampIdle(idleMs), startMs, TouchPace::clampBlind(blindMs)};
}

// What a frame read starts on (none: not now).
enum class ReadOn : uint8_t { none, edge, level, blind, wakePeek };
struct ReadCue {
  bool edge;          // a latched rising edge not read yet: a frame the controller announced
  bool level;         // no edge, but the line high kNoEdgeMinMs or more after the last read started (its edge was missed)
  bool latch;         // gpio162's latch works; false: nothing announces a frame, every read is blind (every kNoEdgeOldMs)
  bool muted;         // the display off
  bool rest;          // the pace's state after the last pass
  bool grace;         // StartGrace holds: after a start no read without an edge, even under the old rules
  uint64_t sinceMs;   // since the last read started
  uint32_t mutedMs = kMutedReadMs;
};
inline ReadOn readOn(const TouchPace &p, const ReadCue &c)
{
  if (!c.latch) return c.sinceMs >= (c.muted ? c.mutedMs : kNoEdgeOldMs) ? ReadOn::blind : ReadOn::none;
  if (c.sinceMs < (c.muted ? c.mutedMs : c.rest ? p.idleMs : 0)) return ReadOn::none;
  if (c.edge) return ReadOn::edge;
  if (c.level) return ReadOn::level;
  if (!p.blindMs || c.grace) return ReadOn::none;
  return c.sinceMs >= (c.muted ? c.mutedMs : p.noEdgeMs(c.rest)) ? ReadOn::blind : ReadOn::none;
}
inline const char *readOnName(ReadOn r)
{
  return r == ReadOn::edge ? "on an edge" : r == ReadOn::level ? "on the line still high" :
         r == ReadOn::blind ? "without either" : r == ReadOn::wakePeek ? "after a fresh wake peek" : "none";
}

// The watchdog's download again: at once, unless the last one for it was less than kHistoricalRetryMs ago (then at that time).
// Never given up.
constexpr uint32_t kHistoricalWatchdogRun = 11, kHistoricalRetryMs = 10000;
struct WatchdogRecovery {
  uint64_t lastMs = 0;    // the last download for the watchdog
  uint32_t downloads = 0;
  // A run of watchdog frames now: whether to download now (false: wait, the loop asks again with the next watchdog frame).
  bool due(uint64_t nowMs) const { return !downloads || (nowMs >= lastMs && nowMs - lastMs >= kHistoricalRetryMs); }
  void downloaded(uint64_t nowMs)
  {
    lastMs = nowMs;
    ++downloads;
  }
};

// After a download and start (the watchdog's, or the display's return when the controller had lost its state): the first edge after
// it, for the log ("frames: the first edge N ms after start S"), and under the old rules (piano-touch-noedge) no read without an
// edge until then, for at most kStartGraceMs (desk1's fix of 2026-11-12, which did not stop the loop: desk-diag). Under the
// default rules every read needs an announced frame anyway.
constexpr uint32_t kStartGraceMs = 2000;
struct StartGrace {
  bool waiting = false;
  uint64_t sinceMs = 0;
  uint32_t starts = 0, edges = 0, expired = 0;
  void started(uint64_t nowMs)
  {
    waiting = true;
    sinceMs = nowMs;
    ++starts;
  }
  // An edge taken: the first frame after the start is there. Returns true for the first one (for the log).
  bool edge()
  {
    if (!waiting) return false;
    waiting = false;
    ++edges;
    return true;
  }
  // Whether a read still needs an edge or the line's level; the grace ends by itself after kStartGraceMs.
  bool holds(uint64_t nowMs)
  {
    if (waiting && nowMs >= sinceMs && nowMs - sinceMs >= kStartGraceMs) {
      waiting = false;
      ++expired;
    }
    return waiting;
  }
};
