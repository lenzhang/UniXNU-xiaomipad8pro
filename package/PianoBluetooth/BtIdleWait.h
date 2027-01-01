// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PIANO_BT_IDLE_WAIT_H
#define PIANO_BT_IDLE_WAIT_H

#include <stdint.h>

namespace pianobt {

enum class IdleWait { poll, host, probe, uart };
constexpr uint32_t kRxWakeProbeMs = 50;
inline uint32_t rxWakeProbeMs(uint32_t pollMs) { return pollMs < kRxWakeProbeMs ? pollMs : kRxWakeProbeMs; }

// A detached tty cannot consume controller data. Its open (or recovery) kicks
// the worker. An attached tty also needs a wake source for unsolicited HCI RX.
inline IdleWait idleWait(bool ready, bool busy, bool attached, bool irq, bool proved)
{
  if (!ready) return IdleWait::poll;
  if (!attached) return IdleWait::host;
  if (busy || !irq) return IdleWait::poll;
  return proved ? IdleWait::uart : IdleWait::probe;
}

// A link that carries something has the 1 ms poll: a stream, a moving mouse, a key that is held. One that carried no byte either way
// for half a second (a mouse at rest, headphones without sound) waits for the UART's interrupt like a worker without links: its next
// byte comes to the worker at once, and not at the next poll. nowMs and movedMs: this turn, and the last one with something to do.
constexpr uint32_t kLinkQuietMs = 500;
inline bool linkBusy(bool live, uint64_t nowMs, uint64_t movedMs) { return live && nowMs - movedMs < kLinkQuietMs; }

// How long an idle worker waits: 0 without a time limit. The pump publishes its counters every five seconds while packets move, so
// what moved after the last time would stay unseen until the next packet; the worker then wakes once more, when they are due.
inline uint32_t idleStatsMs(bool unpublished, uint64_t nowUs, uint64_t dueUs)
{
  if (!unpublished) return 0;
  return dueUs > nowUs ? uint32_t((dueUs - nowUs + 999) / 1000) : 1;
}

// An idle worker with something to look at from time to time: the turns of several advertising instances (a turn lasts 200 ms), or
// the coexistence word that AWDL writes without a wake. The scan parameters are also sent again before any host command that
// follows, so that look may be slow. 0 without a time limit.
// A quiet link: a look every 50 ms, should the one interrupt that says it carries something again ever be lost.
constexpr uint32_t kMadvLookMs = 50, kCoexLookMs = 500, kLinkLookMs = 50;
inline uint32_t idleLimitMs(uint32_t statsMs, bool rotating, bool coex, bool live = false)
{
  uint32_t ms = statsMs;
  if (live && (!ms || ms > kLinkLookMs)) ms = kLinkLookMs;
  if (rotating && (!ms || ms > kMadvLookMs)) ms = kMadvLookMs;
  if (coex && (!ms || ms > kCoexLookMs)) ms = kCoexLookMs;
  return ms;
}

} // namespace pianobt
#endif
