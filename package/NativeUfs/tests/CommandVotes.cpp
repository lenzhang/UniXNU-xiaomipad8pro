// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline counterexamples and a reference lifetime for two independent
// storage clients. Only the host model has these ports. Never borrow a
// display, Wi-Fi, video, HID or CPU ICC client's request to implement one.
#define UFS_TEST_WAIT_PORT
#include "UfsModel.h"
#include "../../PianoThermal/Perf.h"
#include "../../PianoPower/CpuIcc.h"

static unsigned waits, started;
static void hostWaitBegin () { ++waits; ++started; }
static void hostWaitEnd (uint32_t, uint64_t, uint64_t) { assert (waits); --waits; }

struct Client {
  bool held = false;
  unsigned starts = 0, stops = 0;

  void request (bool active)
  {
    if (active == held) return;
    held = active;
    if (held) ++starts;
    else ++stops;
  }
  void balanced () const { assert (!held && starts == stops); }
};

struct Demand {
  Client memory, cpu;
  bool memoryAvailable = true, cpuAvailable = true;

  // Observe only at serialized model boundaries. An IRQ hint is NOT a
  // retirement. During recovery the same logical request may ring again.
  void observe ()
  {
    const bool active = __atomic_load_n (&gOutstanding, __ATOMIC_ACQUIRE) != 0;
    memory.request (memoryAvailable && active);
    cpu.request (cpuAvailable && active);
  }
  void drained () const { memory.balanced (); cpu.balanced (); }
};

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
  IOReturn finish ()
  {
    return hostScsiAwait (slot, 0, 2, 4096, deadline, &status, nullptr, false, &live);
  }
};

static void overlap (bool memory, bool cpu)
{
  reset ();
  Demand d;
  d.memoryAvailable = memory;
  d.cpuAvailable = cpu;
  Read a{ufsSlot (0)}, b{ufsSlot (1)};
  assert (a.submit (0) == kIOReturnBadArgument);
  d.observe ();
  assert (!m.doorbells && !d.memory.starts && !d.cpu.starts);
  const unsigned before = started;
  assert (!a.submit ());
  d.observe ();
  assert (d.memory.held == memory && d.cpu.held == cpu);
  assert (!b.submit ());
  d.observe ();
  assert (started == before && !waits && gOutstanding == (a.slot.bit | b.slot.bit));
  assert (!hostSuspend () && gPower.abortKind == UfsAbort::InFlight);
  d.observe ();
  assert (!b.finish () && !b.live && b.slot.data[0] == 0x7c);
  d.observe ();
  assert (!waits && gOutstanding == a.slot.bit && d.memory.held == memory && d.cpu.held == cpu);
  assert (!a.finish () && !a.live && a.slot.data[0] == 0x7b);
  d.observe ();
  assert (d.memory.starts == unsigned (memory) && d.cpu.starts == unsigned (cpu));
  d.drained ();
  assert (hostSuspend () && !gOutstanding);
  d.observe ();
  d.drained ();
  assert (hostResume () && !gOutstanding);
  d.observe ();
  d.drained ();
}

// Exercise every bit of the actual uncached request list, including bit
// 31. Compare the entire read payload and retire in reverse issue order.
static void depth (unsigned count)
{
  reset ();
  alignas (4096) static uint8_t second[kRegionBBytes], entries[4096];
  m.device.resize (kDmaBytes + kRegionBBytes);
  gTestRegionB = second;
  hostSlotGeometryRegionA (kRegionSlots, entries);
  hostSlotGeometryRegionB (entries, second, gHost.phys + kDmaBytes);
  hostSlotsInit (kSlots, nullptr);
  Demand d;
  std::vector<Read> reads;
  for (unsigned n = 0; n < count; ++n) {
    reads.push_back (Read{ufsSlot (n)});
    assert (!reads.back ().submit ());
    d.observe ();
    assert (d.cpu.held && d.memory.held && (__atomic_load_n (&gOutstanding, __ATOMIC_ACQUIRE) & (1U << n)));
  }
  while (!reads.empty ()) {
    Read &r = reads.back ();
    assert (!r.finish () && !r.live);
    for (unsigned i = 0; i < 4096; ++i) assert (r.slot.data[i] == 0x7b + r.slot.index);
    reads.pop_back ();
    d.observe ();
    assert (d.cpu.held == !reads.empty () && d.memory.held == !reads.empty ());
  }
  assert (!gOutstanding && d.memory.starts == 1 && d.cpu.starts == 1);
  d.drained ();
}

static void recovery ()
{
  reset (Fault::Stuck);
  gRecover.mode = kRecoverReset;
  m.faultLeft = 2;
  assert (!hostAhitSet (1000));
  Demand d;
  Read a{ufsSlot (0)}, b{ufsSlot (1)};
  assert (!a.submit () && !b.submit ());
  d.observe ();
  assert (!a.finish () && !a.live && m.resets == 1 && gRecover.requeued == 1);
  d.observe ();
  assert (d.memory.held && d.cpu.held && gOutstanding == b.slot.bit);
  assert (!b.finish () && !b.live && gRecover.requeued == 2 && m.resets == 1);
  d.observe ();
  assert (d.memory.starts == 1 && d.cpu.starts == 1);
  d.drained ();

  reset (Fault::Ocs);
  assert (!a.submit ());
  d.observe ();
  assert (a.finish () == kIOReturnIOError && !a.live);
  d.observe ();
  d.drained ();

  reset (Fault::StuckWithReply);
  assert (!a.submit (1000));
  d.observe ();
  assert (a.finish () == kIOReturnTimeout && a.live && gHost.poisoned);
  d.observe ();
  assert (d.memory.held && d.cpu.held && !hostSuspend ());
  // A late device reply cannot hand the quarantined allocation back to
  // the CPU. Only a confirmed controller reset ends this fake lifetime.
  m.fault = Fault::None;
  reg (0x58) &= ~a.slot.bit;  // late device clear, OCS already written
  assert (!reg (0x58) && gHost.poisoned && gOutstanding == a.slot.bit);
  d.observe ();
  assert (d.memory.held && d.cpu.held);
  reset ();
  d.observe ();
  d.drained ();
}

// Why a pulse to the existing input receiver cannot implement a hold.
// Check its actual default window, plus the CPU ICC top tier and decay.
static bool paired ()
{
  using namespace pianothermal::perf;
  constexpr uint64_t start = 1000000000, ms = 1000000;
  const bool afterShort = boostAt (start + ms, 0, 0, start, 200) == BoostKind::input;
  const bool duringLong = boostAt (start + 201 * ms, 0, 0, start, 200) == BoostKind::input;
  cpuicc::Demand bus;
  assert (bus.update (start, true, true, 0, 0, true) == 19046400);
  const uint32_t after = bus.update (start + ms, true, true, 0, 0, false);
  assert (bus.update (start + ms + cpuicc::kDownHoldNs, true, true, 0, 0, false) == 0);
  assert (bus.update (start + 2 * cpuicc::kDownHoldNs, true, true, 500, 0, false) == 19046400);
  assert (!bus.update (start + 3 * cpuicc::kDownHoldNs, false, true, 1000, 0, true));
  printf ("existing input after 1 ms retirement=%u during 201 ms command=%u CPU ICC after withdrawal=%u\n",
          unsigned (afterShort), unsigned (duringLong), after);
  return !afterShort && duringLong && !after;
}

int main (int argc, char **argv)
{
  const bool ok = paired ();
  if (argc == 2 && !strcmp (argv[1], "--require-pair")) return ok ? 0 : 1;
  assert (!ok);
  overlap (true, false);
  overlap (false, true);
  overlap (true, true);
  for (unsigned n : {1, 8, 32}) depth (n);
  recovery ();
  puts ("PASS: reference holds over the production UFS model, refusal, overlap, suspend, timeout, requeue, quarantine and late reply");
}
