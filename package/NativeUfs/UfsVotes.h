// SPDX-License-Identifier: BSD-2-Clause-Patent
// UfsVotes.h: what the commands on the controller ask of the rest of the SoC (UniXNU-piano 2026-12-27, W-030): the DRAM bandwidth of
// their DMA and a CPU clock floor for the threads that wait for them. Behaviour as Linux ufs-qcom's interconnect vote (peak only) and as
// onepluspad-2pro-macos 8ba1bacd (a8333dca, 475653ff) pairs with its CPU hold; UPSTREAM. The accounting here is new.
//
// Owned: a doorbell bit is owned from before its doorbell until the command is known to be off the controller. That is its completion,
// or a host controller disable that read back (HCE 0). A timeout, a cleared doorbell or a late reply is not: the bit stays owned with no
// waiter (an orphan) until a disable proves it. An orphan's DMA may go on, so it keeps the memory; nobody waits, so it needs no clock.
// A detached command (hostStoreBegin) has no waiter until somebody collects it, which on an idle system may be much later: it asks for
// the memory alone, and the worker looks at the doorbell for its end. A doorbell the controller cleared is the completion; only recovery
// clears one otherwise, and it rings the command again. The end of a command that timed out is never read there: it is quarantined.
// Bits rather than a count: a command rung again after a recovery is the same owner, and a second end takes nothing from anybody else.
//
// Held: each receiver on its own. The first owned command asks for it at once, on the port's worker and never in the command path: an
// answer may take milliseconds and no command waits for one. It is given back `linger` after the last command left. Between the two a
// new command keeps it. A receiver that refused or did not answer may still have the request in force: it is asked again while commands
// run and told to drop it when none do, until it has said so. Neither receiver's trouble touches the other.
//
// Port:  uint64_t now (); uint64_t ticks (uint32_t us);
//        void lock (), unlock ();            the state; the command path takes it (short, no call out but kick and arm)
//        uint32_t rung (uint32_t bits);      under lock: those whose doorbell is still set
//        void sendLock (), sendUnlock ();    one sender at a time; may sleep
//        UfsVoteReply send (unsigned receiver, bool on);   may sleep
//        void kick ();                       ufsVotesSettle soon on the worker
//        void arm (uint64_t at);             ufsVotesTimer at `at`, replacing the time armed before
#pragma once
#include <stdint.h>

// The clock floor first: it is a store, the memory vote a transaction of a millisecond or more.
enum UfsVoteReceiver : unsigned { kUfsVoteCpu, kUfsVoteMemory, kUfsVoteReceivers };
enum class UfsVoteReply : uint8_t { Taken, Failed, Absent };   // Absent: nobody there, nothing was asked

// Linux ufs-qcom.c ufs_qcom_bw_table[MODE_HS_RB][UFS_HS_G5][UFS_LANE_2].mem_bw, voted as icc_set_bw (icc_ddr, 0, mem_bw): a peak in
// kB/s of one channel. Piano's link runs HS-G5 rate B on two lanes (docs/drivers/ufs.md, read back by machdep's link line).
static constexpr uint32_t kUfsMemoryKbps = 5836800;
static constexpr uint32_t kUfsVoteLingerUs[kUfsVoteReceivers] = {
  10000,   // as the CPU latency hold (CpuQos.h)
  64000 }; // Linux icc-bwmon lowers after 16 windows of 4 ms
static constexpr uint32_t kUfsVoteRetryUs = 100000, kUfsVoteAbsentUs = 1000000;

struct UfsVote {
  bool held = false;        // the receiver may have our request in force
  bool confirmed = false;   // ... and said so
  uint64_t retryAt = 0;     // not asked again before this
  uint64_t since = 0, heldTicks = 0;
  uint64_t holds = 0, releases = 0, failures = 0;
};
struct UfsVotes {
  uint32_t live = 0;        // owned doorbell bits
  uint32_t orphan = 0;      // of these, without a waiter
  uint32_t detached = 0;    // of these, not waited for yet
  uint32_t stopped = 0;     // of these, off the controller by a disable and not rung again yet
  bool parked = false;      // system sleep: nothing is held whatever is owned
  bool kicked = false;      // the worker is on its way
  bool timed = false;       // the timer is, at timedAt
  uint64_t timedAt = 0, lastIdle = 0, detachedAt = 0;   // detachedAt: the last detached ring
  UfsVote vote[kUfsVoteReceivers];
};

// ---- Under port.lock () ----------------------------------------------------------------------------------------------------------
static inline uint32_t ufsVoteOwners (const UfsVotes &q, unsigned receiver)
{
  return receiver == kUfsVoteCpu ? q.live & ~(q.orphan | q.detached) : q.live;
}
template <class Port>
static bool ufsVoteWanted (Port &port, const UfsVotes &q, unsigned receiver, uint64_t now)
{
  const UfsVote &v = q.vote[receiver];
  if (q.parked) return false;
  return ufsVoteOwners (q, receiver) || (v.held && v.confirmed && now - q.lastIdle < port.ticks (kUfsVoteLingerUs[receiver]));
}
// Is there something to tell this receiver, retries included?
static inline bool ufsVoteOwed (const UfsVote &v, bool want) { return want ? !v.held || !v.confirmed : v.held; }

template <class Port>
static void ufsVotesArm (Port &port, UfsVotes &q, uint64_t at)
{
  if (q.timed && q.timedAt <= at) return;
  q.timed = true;
  q.timedAt = at;
  port.arm (at);
}
template <class Port>
static void ufsVotesKick (Port &port, UfsVotes &q)
{
  if (q.kicked || q.parked) return;
  bool due = false;
  for (unsigned i = 0; i < kUfsVoteReceivers; ++i) {
    const UfsVote &v = q.vote[i];
    due = due || (ufsVoteOwners (q, i) && ufsVoteOwed (v, true) && (!v.retryAt || port.now () >= v.retryAt));
  }
  if (!due) return;
  q.kicked = true;
  port.kick ();
}
// When to look for the end of the detached commands, while no other command's end will. Not before the last one's doorbell is surely
// rung.
template <class Port>
static uint64_t ufsVotesLook (Port &port, const UfsVotes &q, uint64_t now)
{
  const uint64_t wait = port.ticks (kUfsVoteLingerUs[kUfsVoteMemory]);
  if (!q.live || (q.live & ~q.detached)) return UINT64_MAX;
  return now - q.detachedAt < wait ? q.detachedAt + wait : now + wait;
}
// The last owner of a receiver may just have gone.
template <class Port>
static void ufsVotesIdle (Port &port, UfsVotes &q)
{
  q.lastIdle = port.now ();
  uint64_t at = ufsVotesLook (port, q, q.lastIdle);
  for (unsigned i = 0; i < kUfsVoteReceivers; ++i) {
    if (!q.vote[i].held || ufsVoteOwners (q, i)) continue;
    const uint64_t end = q.lastIdle + (q.vote[i].confirmed ? port.ticks (kUfsVoteLingerUs[i]) : 0);
    if (end < at) at = end;
  }
  if (at != UINT64_MAX) ufsVotesArm (port, q, at);
}

// ---- The command path ------------------------------------------------------------------------------------------------------------
// Before the doorbell, the first ring and any later one.
template <class Port>
static void ufsVotesBegin (Port &port, UfsVotes &q, uint32_t bit, bool detached)
{
  port.lock ();
  q.live |= bit;
  q.orphan &= ~bit;
  q.stopped &= ~bit;
  q.detached = detached ? q.detached | bit : q.detached & ~bit;
  if (detached) q.detachedAt = port.now ();
  ufsVotesKick (port, q);
  port.unlock ();
}
// A detached command is waited for now.
template <class Port>
static void ufsVotesWait (Port &port, UfsVotes &q, uint32_t bit)
{
  port.lock ();
  q.detached &= ~bit;
  ufsVotesKick (port, q);
  port.unlock ();
}
// The command completed, whatever its status.
template <class Port>
static void ufsVotesEnd (Port &port, UfsVotes &q, uint32_t bit)
{
  port.lock ();
  if (q.live & bit) {
    q.live &= ~bit;
    q.orphan &= ~bit;
    q.detached &= ~bit;
    q.stopped &= ~bit;
    if (!ufsVoteOwners (q, kUfsVoteCpu)) ufsVotesIdle (port, q);
  }
  port.unlock ();
}
// Its waiter gave up. Off the controller already: the end. Else nobody knows, and the controller may still move its data.
template <class Port>
static void ufsVotesAbandon (Port &port, UfsVotes &q, uint32_t bit)
{
  port.lock ();
  const bool stopped = q.stopped & bit;
  if (!stopped && (q.live & bit)) {
    q.orphan |= bit;
    q.detached &= ~bit;
    if (!ufsVoteOwners (q, kUfsVoteCpu)) ufsVotesIdle (port, q);
  }
  port.unlock ();
  if (stopped) ufsVotesEnd (port, q, bit);
}
// The host controller read back disabled: no command is on it. Orphans end; the others wait for their next ring.
template <class Port>
static void ufsVotesStopped (Port &port, UfsVotes &q)
{
  port.lock ();
  const bool was = q.live != 0;
  q.live &= ~q.orphan;
  q.orphan = 0;
  q.stopped = q.live;
  if (was && !ufsVoteOwners (q, kUfsVoteCpu)) ufsVotesIdle (port, q);
  port.unlock ();
}

// ---- The worker ------------------------------------------------------------------------------------------------------------------
// Until every receiver has what is wanted now or waits for its retry; then the timer for what comes next. The demand is read again after
// every answer: a command that arrived during a release gets the hold back before this returns.
template <class Port>
static void ufsVotesSettle (Port &port, UfsVotes &q)
{
  port.sendLock ();
  for (;;) {
    port.lock ();
    q.kicked = false;
    const uint64_t now = port.now ();
    unsigned receiver = kUfsVoteReceivers;
    bool on = false;
    uint64_t next = UINT64_MAX;
    for (unsigned i = 0; i < kUfsVoteReceivers && receiver == kUfsVoteReceivers; ++i) {
      const UfsVote &v = q.vote[i];
      on = ufsVoteWanted (port, q, i, now);
      uint64_t at = UINT64_MAX;
      if (!ufsVoteOwed (v, on)) {
        if (on && !ufsVoteOwners (q, i)) at = q.lastIdle + port.ticks (kUfsVoteLingerUs[i]);
      } else if (v.retryAt && now < v.retryAt) {
        at = v.retryAt;
      } else {
        receiver = i;
      }
      if (at < next) next = at;
    }
    if (receiver == kUfsVoteReceivers) {
      const uint64_t look = ufsVotesLook (port, q, now);
      if (look < next) next = look;
      if (next != UINT64_MAX) ufsVotesArm (port, q, next);
      port.unlock ();
      break;
    }
    port.unlock ();

    const UfsVoteReply reply = port.send (receiver, on);

    port.lock ();
    UfsVote &v = q.vote[receiver];
    const uint64_t then = port.now ();
    if (reply == UfsVoteReply::Failed) ++v.failures;
    if (on && reply != UfsVoteReply::Absent) {
      if (!v.held) { ++v.holds; v.since = then; }
      v.held = true;
      v.confirmed = reply == UfsVoteReply::Taken;
    } else if (!on) {
      v.confirmed = false;
      if (reply != UfsVoteReply::Failed) {
        v.held = false;
        ++v.releases;
        v.heldTicks += then - v.since;
      }
    }
    v.retryAt = reply == UfsVoteReply::Failed ? then + port.ticks (kUfsVoteRetryUs) :
                on && reply == UfsVoteReply::Absent ? then + port.ticks (kUfsVoteAbsentUs) : 0;
    port.unlock ();
  }
  port.sendUnlock ();
}
template <class Port>
static void ufsVotesTimer (Port &port, UfsVotes &q)
{
  port.lock ();
  q.timed = false;
  if (q.detached && port.now () - q.detachedAt >= port.ticks (kUfsVoteLingerUs[kUfsVoteMemory])) {
    const uint32_t ended = q.detached & ~port.rung (q.detached);
    q.live &= ~ended;
    q.detached &= ~ended;
    q.stopped &= ~ended;
    if (ended && !q.live && q.lastIdle < q.detachedAt) q.lastIdle = q.detachedAt;   // its linger has passed with the look
  }
  port.unlock ();
  ufsVotesSettle (port, q);
}

// A system sleep, in the caller's thread: on return every receiver has been told. A release that failed goes on with its retries.
template <class Port>
static void ufsVotesPark (Port &port, UfsVotes &q)
{
  port.lock ();
  q.parked = true;
  for (UfsVote &v : q.vote) v.retryAt = 0;
  port.unlock ();
  ufsVotesSettle (port, q);
}
template <class Port>
static void ufsVotesUnpark (Port &port, UfsVotes &q)
{
  port.lock ();
  q.parked = false;
  ufsVotesKick (port, q);
  port.unlock ();
}
