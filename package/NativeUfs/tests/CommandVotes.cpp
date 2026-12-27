// SPDX-License-Identifier: BSD-2-Clause-Patent
// Storage's memory and CPU votes (../UfsVotes.h) over the driver's own command, power and recovery paths and the controller model: who
// owns a hold from the doorbell to the proven end of the command, and what each receiver is told. The receivers, the worker and its
// timer are this file's; nothing here decides a hold.
#include "../UfsVotes.h"
#define NATIVE_UFS_VOTES 1
#include "UfsModel.h"

struct Told { unsigned receiver; bool on; };
struct Bench {
  UfsVotes votes;
  bool kicked = false, armed = false, locked = false, sending = false;
  uint64_t alarm = 0;
  bool inForce[kUfsVoteReceivers] {};                       // what the receiver acts on
  UfsVoteReply reply[kUfsVoteReceivers] {};                 // its answer (Taken unless a test says otherwise)
  bool lost[kUfsVoteReceivers] {};                          // Failed although the request took effect
  std::vector<Told> told;
  std::function<void (unsigned receiver, bool on)> during;  // while the transaction runs
};
static Bench b;
struct Port {
  uint64_t now () { return m.now; }
  uint64_t ticks (uint32_t us) { return us; }
  void lock () { assert (!b.locked); b.locked = true; }
  void unlock () { assert (b.locked); b.locked = false; }
  uint32_t rung (uint32_t bits) { assert (b.locked); return reg (0x58) & bits; }
  void sendLock () { assert (!b.locked && !b.sending); b.sending = true; }
  void sendUnlock () { assert (!b.locked && b.sending); b.sending = false; }
  UfsVoteReply send (unsigned receiver, bool on)
  {
    assert (!b.locked && b.sending);                        // the command path never waits for this
    b.told.push_back ({receiver, on});
    if (b.during) b.during (receiver, on);
    if (b.reply[receiver] == UfsVoteReply::Taken || b.lost[receiver]) b.inForce[receiver] = on;
    return b.reply[receiver];
  }
  void kick () { assert (b.locked); b.kicked = true; }
  void arm (uint64_t at) { assert (b.locked); b.armed = true; b.alarm = at; }
};
static Port port;
static void hostOwnBegin (uint32_t bit, bool detached) { ufsVotesBegin (port, b.votes, bit, detached); }
static void hostOwnWait (uint32_t bit) { ufsVotesWait (port, b.votes, bit); }
static void hostOwnEnd (uint32_t bit) { ufsVotesEnd (port, b.votes, bit); }
static void hostOwnAbandon (uint32_t bit) { ufsVotesAbandon (port, b.votes, bit); }
static void hostOwnStopped () { ufsVotesStopped (port, b.votes); }
static void hostOwnPark (bool park) { if (park) ufsVotesPark (port, b.votes); else ufsVotesUnpark (port, b.votes); }

// The worker, whenever it was asked for.
static void work ()
{
  while (b.kicked || (b.armed && m.now >= b.alarm)) {
    if (b.kicked) { b.kicked = false; ufsVotesSettle (port, b.votes); }
    if (b.armed && m.now >= b.alarm) { b.armed = false; ufsVotesTimer (port, b.votes); }
  }
}
// Time passes, the worker's timer at its times.
static void pass (uint64_t us)
{
  const uint64_t end = m.now + us;
  work ();
  while (b.armed && b.alarm <= end) { m.now = std::max (m.now, b.alarm); work (); }
  m.now = std::max (m.now, end);
}
static bool cpu () { return b.inForce[kUfsVoteCpu]; }
static bool ddr () { return b.inForce[kUfsVoteMemory]; }
static unsigned told (unsigned receiver, bool on)
{
  unsigned n = 0;
  for (const Told &t : b.told) n += t.receiver == receiver && t.on == on;
  return n;
}
static void fresh (Fault f = Fault::None) { reset (f); b = Bench {}; }
// Nothing owned, held, on its way or due.
static void rest ()
{
  assert (!cpu () && !ddr () && !b.votes.live && !b.votes.orphan && !b.votes.stopped && !b.kicked && !b.armed && !b.votes.timed);
  for (const UfsVote &v : b.votes.vote) assert (!v.held && v.holds == v.releases);
}

struct Read {
  UfsSlot slot;
  uint64_t deadline = 0;
  uint32_t status = 0;
  bool live = false;
  IOReturn submit (uint32_t timeout = 1000000)
  {
    const uint8_t cdb[10] = {0x28, 0, 0, 0, 0, 7, 0, 0, 1, 0};
    return hostScsiIssue (slot, 0, cdb, sizeof (cdb), 2, 4096, timeout, &deadline, &status);
  }
  IOReturn finish () { return hostScsiAwait (slot, 0, 4096, deadline, &status, &live); }
};

// Two readers: the end of one takes nothing from the other, whose DMA goes on. A refused command owns nothing.
static void overlap ()
{
  fresh ();
  Read a{ufsSlot (0)}, c{ufsSlot (1)};
  assert (a.submit (0) == kIOReturnBadArgument && !m.doorbells && !b.votes.live && !b.kicked);
  assert (!a.submit () && b.votes.live == a.slot.bit && b.told.empty ());   // asked for, not waited for
  work ();
  assert (cpu () && ddr () && b.told.size () == 2);
  assert (!c.submit ());
  assert (!hostSuspend () && gPower.abortKind == UfsAbort::InFlight && !b.votes.parked);
  assert (!c.finish () && c.slot.data[0] == 0x7c);
  pass (10 * kUfsVoteLingerUs[kUfsVoteMemory]);
  assert (cpu () && ddr () && b.votes.live == a.slot.bit && b.told.size () == 2);
  assert (!a.finish () && a.slot.data[0] == 0x7b);
  pass (kUfsVoteLingerUs[kUfsVoteCpu] - 10);
  assert (cpu () && ddr ());
  pass (20);
  assert (!cpu () && ddr ());
  pass (kUfsVoteLingerUs[kUfsVoteMemory]);
  rest ();
  assert (b.told.size () == 4);
}

// Every bit of the request list, ended in reverse order; one hold for all of them and one release.
static void depth (unsigned count)
{
  fresh ();
  alignas (4096) static uint8_t second[kRegionBBytes], entries[4096];
  m.device.resize (kDmaBytes + kRegionBBytes);
  gTestRegionB = second;
  gTestList = entries;
  hostSlotGeometryRegionA (kRegionSlots, entries);
  hostSlotGeometryRegionB (entries, second, gHost.phys + kDmaBytes);
  hostSlotsInit (kSlots, nullptr);
  std::vector<Read> reads;
  for (unsigned n = 0; n < count; ++n) {
    reads.push_back (Read{ufsSlot (n)});
    assert (!reads.back ().submit ());
    work ();
    assert (cpu () && ddr () && b.votes.live == __atomic_load_n (&gOutstanding, __ATOMIC_ACQUIRE));
  }
  assert (b.votes.live == (count == 32 ? ~0U : (1U << count) - 1));
  while (!reads.empty ()) {
    Read &r = reads.back ();
    pass (2 * kUfsVoteLingerUs[kUfsVoteMemory] / count);
    assert (cpu () && ddr () && !r.finish ());
    for (unsigned i = 0; i < 4096; ++i) assert (r.slot.data[i] == 0x7b + r.slot.index);
    reads.pop_back ();
  }
  assert (!b.votes.live && b.told.size () == 2);
  pass (kUfsVoteLingerUs[kUfsVoteMemory] + 1);
  rest ();
  assert (b.told.size () == 4);
}

// The store's writes, started and collected apart (what the write-back keeps outstanding), on the zero-copy path's own begin and end.
static void writes ()
{
  fresh ();
  gStoreFirst = 1000;
  gStoreBlocks = 64;
  gStoreOpen = true;
  alignas (4096) static uint8_t buffer[2][4096];
  memset (buffer[0], 0x31, 4096);
  memset (buffer[1], 0x32, 4096);
  m.stageDevice.assign (2 * 4096, 0);
  gTestStages = { { buffer[0], sizeof (buffer) } };
  gTestDmaMap = [] (const uint8_t *p) -> uint64_t {
    const uintptr_t at = uintptr_t (p) - uintptr_t (buffer);
    return at < sizeof (buffer) ? gHost.phys + m.device.size () + at : 0;
  };
  UfsStoreOp op[2];
  for (unsigned i = 0; i < 2; ++i) {
    assert (!hostStoreBegin (op[i], 1000 + i, 1, buffer[i], true, false, false, false));
    work ();
  }
  const uint32_t both = op[0].slot.bit | op[1].slot.bit;
  assert (b.votes.live == both && cpu () && ddr ());
  bool live = false;
  assert (!hostStoreEnd (op[1], &live) && !live);
  pass (10 * kUfsVoteLingerUs[kUfsVoteMemory]);
  assert (b.votes.live == op[0].slot.bit && cpu () && ddr ());
  assert (!hostStoreEnd (op[0], &live) && !live);
  pass (kUfsVoteLingerUs[kUfsVoteMemory] + 1);
  rest ();

  // Detached writes that nobody collects: no clock for them, the memory until they are done, and nothing at rest although they are
  // still to be collected. A read in between has its own hold, and its end is not theirs.
  constexpr uint64_t look = kUfsVoteLingerUs[kUfsVoteMemory];
  assert (!hostStoreBegin (op[0], 1000, 1, buffer[0], true, false, false, true));
  work ();
  assert (!cpu () && ddr () && b.votes.detached == op[0].slot.bit);
  reg (0x58) |= op[0].slot.bit;                              // the device takes its time
  pass (10 * look);
  assert (!cpu () && ddr () && b.votes.live == op[0].slot.bit);
  Read a{ufsSlot (0)};
  assert (!a.submit ());
  work ();
  assert (cpu () && ddr () && !a.finish ());
  pass (2 * look);
  assert (!cpu () && ddr ());
  assert (!hostStoreBegin (op[1], 1001, 1, buffer[1], true, false, false, true));
  pass (2 * look);
  assert (ddr () && b.votes.live == op[0].slot.bit);         // the second is done, the first is not
  reg (0x58) &= ~op[0].slot.bit;
  pass (2 * look);
  rest ();
  assert (gOutstanding == (op[0].slot.bit | op[1].slot.bit));
  for (UfsStoreOp &o : op) assert (!hostStoreEnd (o, &live) && !live);
  rest ();
  // Collected while it runs: waited for from then on.
  assert (!hostStoreBegin (op[0], 1000, 1, buffer[0], true, false, false, true));
  work ();
  assert (!cpu () && ddr ());
  const unsigned asked = told (kUfsVoteCpu, true);
  assert (!b.kicked && !hostStoreEnd (op[0], &live) && b.kicked);
  work ();
  assert (!cpu () && ddr () && told (kUfsVoteCpu, true) == asked);   // over before the worker came: not asked for
  pass (look + 1);
  rest ();
}

// Bursts closer than the linger share one hold; a command that arrives while the release is on its way gets the hold back at once.
static void lateRelease ()
{
  fresh ();
  Read a{ufsSlot (0)}, c{ufsSlot (1)};
  for (unsigned i = 0; i < 50; ++i) {
    assert (!a.submit ());
    work ();
    assert (!a.finish ());
    pass (kUfsVoteLingerUs[kUfsVoteCpu] / 2);
  }
  assert (b.told.size () == 2);
  b.during = [&] (unsigned receiver, bool on) {
    if (receiver == kUfsVoteMemory && !on && !b.votes.live) assert (!c.submit ());
  };
  pass (kUfsVoteLingerUs[kUfsVoteMemory] + 1);
  assert (b.votes.live == c.slot.bit && cpu () && ddr ());
  assert (told (kUfsVoteMemory, false) == 1 && told (kUfsVoteMemory, true) == 2);
  b.during = nullptr;
  assert (!c.finish ());
  pass (kUfsVoteLingerUs[kUfsVoteMemory] + 1);
  rest ();
}

// One receiver refuses, answers late or is not there: the commands run, the other receiver has its hold, and what may be in force
// although it was reported failed is taken back.
static void receivers ()
{
  for (unsigned bad = 0; bad < kUfsVoteReceivers; ++bad)
    for (bool lost : {false, true}) {
      const unsigned good = 1 - bad;
      fresh ();
      b.reply[bad] = UfsVoteReply::Failed;
      b.lost[bad] = lost;
      Read a{ufsSlot (0)};
      assert (!a.submit ());
      work ();
      assert (b.inForce[good] && b.inForce[bad] == lost && told (bad, true) == 1);
      pass (kUfsVoteRetryUs / 2);
      assert (told (bad, true) == 1);
      pass (kUfsVoteRetryUs * 4);
      assert (told (bad, true) >= 4 && told (bad, true) <= 6 && told (good, true) == 1);
      assert (!a.finish () && a.slot.data[0] == 0x7b);
      pass (kUfsVoteRetryUs * 3);                         // the release fails as well
      assert (b.votes.vote[bad].held && !b.votes.vote[good].held && !b.inForce[good] && told (bad, false) >= 2);
      b.reply[bad] = UfsVoteReply::Taken;
      pass (kUfsVoteRetryUs + 1);
      rest ();
    }
  // A receiver that comes back while the command runs gets the hold then.
  fresh ();
  b.reply[kUfsVoteMemory] = UfsVoteReply::Absent;
  Read a{ufsSlot (0)};
  assert (!a.submit ());
  work ();
  assert (cpu () && !ddr () && !b.votes.vote[kUfsVoteMemory].held);
  b.reply[kUfsVoteMemory] = UfsVoteReply::Taken;
  pass (kUfsVoteAbsentUs + 1);
  assert (ddr () && told (kUfsVoteMemory, true) == 2 && !a.finish ());
  pass (kUfsVoteLingerUs[kUfsVoteMemory] + 1);
  rest ();
  // Nobody there at all, and no command left: nothing to do, nothing armed after the last retry.
  fresh ();
  b.reply[0] = b.reply[1] = UfsVoteReply::Absent;
  assert (!a.submit ());
  work ();
  assert (!a.finish ());
  pass (2 * kUfsVoteAbsentUs);
  rest ();
  assert (b.told.size () == 2);
}

// A timeout proves nothing: the memory stays for DMA that may go on, whatever the doorbell or a late reply says; the clock goes, nobody
// waits. A reset that read back 0 ends it.
static void timeout ()
{
  fresh (Fault::StuckWithReply);
  Read a{ufsSlot (0)};
  assert (!a.submit (1000));
  work ();
  assert (a.finish () == kIOReturnTimeout && a.live && gHost.poisoned && b.votes.orphan == a.slot.bit);
  pass (20 * kUfsVoteLingerUs[kUfsVoteMemory]);
  assert (!cpu () && ddr () && !hostSuspend ());
  m.fault = Fault::None;
  reg (0x58) &= ~a.slot.bit;       // the device's late end, its status written
  pass (20 * kUfsVoteLingerUs[kUfsVoteMemory]);
  assert (ddr () && b.votes.live == a.slot.bit);
  hostOwnStopped ();
  pass (kUfsVoteLingerUs[kUfsVoteMemory] + 1);
  rest ();

  // A command that ended with an error has ended.
  fresh (Fault::Ocs);
  Read c{ufsSlot (0)};
  assert (!c.submit ());
  work ();
  assert (c.finish () == kIOReturnIOError && !c.live);
  pass (kUfsVoteLingerUs[kUfsVoteMemory] + 1);
  rest ();
}

// The host reset of RootRecover.h rings its commands again: one owner through all of it, and the holds never drop.
static void recovery ()
{
  fresh (Fault::Stuck);
  gRecover.mode = kRecoverReset;
  m.faultLeft = 2;
  assert (!hostAhitSet (1000));
  Read a{ufsSlot (0)}, c{ufsSlot (1)};
  assert (!a.submit () && !c.submit ());
  work ();
  assert (!a.finish () && !a.live && m.resets == 1 && gRecover.requeued == 1);
  work ();
  assert (cpu () && ddr () && b.votes.live == c.slot.bit);
  assert (!c.finish () && !c.live && gRecover.requeued == 2 && m.resets == 1);
  assert (told (kUfsVoteMemory, true) == 1 && told (kUfsVoteCpu, true) == 1);
  pass (kUfsVoteLingerUs[kUfsVoteMemory] + 1);
  rest ();

  // The link does not come back. The controller was off: both commands are over, nothing is kept for them.
  fresh (Fault::LinkStartFail);
  gRecover.mode = kRecoverReset;
  assert (!hostAhitSet (1000));
  m.txState = 0;
  m.linkUp = false;
  assert (!a.submit () && !c.submit ());
  work ();
  assert (a.finish () && c.finish () && m.resets && gHost.poisoned);
  pass (kUfsVoteLingerUs[kUfsVoteMemory] + 1);
  rest ();
}

// System sleep: nothing is held once hostSuspend returned, though the linger had not run out; the wake's own commands ask for nothing
// until the port is up, and the next command does.
static void sleepWake ()
{
  fresh ();
  Read a{ufsSlot (0)};
  assert (!a.submit ());
  work ();
  assert (!a.finish () && cpu () && ddr ());
  assert (hostSuspend () && !cpu () && !ddr () && b.votes.parked);
  pass (10 * kUfsVoteRetryUs);
  assert (!cpu () && !ddr ());
  const size_t before = b.told.size ();
  assert (hostResume () && !b.votes.parked);
  pass (10 * kUfsVoteLingerUs[kUfsVoteMemory]);
  assert (b.told.size () >= before);
  rest ();
  assert (!a.submit ());
  work ();
  assert (cpu () && ddr () && !a.finish ());
  // A release the receiver does not confirm goes on in the background; the sleep does not wait for it.
  b.reply[kUfsVoteMemory] = UfsVoteReply::Failed;
  assert (hostSuspend () && !cpu () && ddr () && b.votes.vote[kUfsVoteMemory].held);
  b.reply[kUfsVoteMemory] = UfsVoteReply::Taken;
  pass (kUfsVoteRetryUs + 1);
  assert (!ddr ());
  assert (hostResume ());
  pass (10 * kUfsVoteLingerUs[kUfsVoteMemory]);
  rest ();
}

int main ()
{
  overlap ();
  for (unsigned n : {1, 8, 32}) depth (n);
  writes ();
  lateRelease ();
  receivers ();
  timeout ();
  recovery ();
  sleepWake ();
  puts ("PASS: storage's memory and CPU votes: refusal, overlapping readers, depth 1/8/32, outstanding writes, a release that races a "
        "command, each receiver failing or absent, timeout, late reply, reset and requeue, sleep, nothing held at rest");
}
