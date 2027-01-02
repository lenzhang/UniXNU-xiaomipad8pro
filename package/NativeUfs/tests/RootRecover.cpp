// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano 2026-11-29 (ufs-ahit): RootRecover.h against the model (UfsModel.h) with the production command, queue and power code:
// the live auto-hibernate switch (on: snapshot, armed, the idle rule; off: a hibernated link brought out before any doorbell), the
// controller's own Hibern8 transitions counted, and error injection proving the root disk survives: an IS.UE during the controller's
// Hibern8 exit (link tier: doorbells cleared, Hibern8 exit, NOP, requeue), the same with the exit failing (host reset: HCE, vendor
// registers and UniPro attributes back, link start-up, power mode, request list, device init, unit attention, requeue), a link lost,
// a command timeout, two commands in flight, a fatal status found before a command, the one-slot host, a wake whose exits fail; the
// bounded failures (a device that never answers; a command that fails after every recovery; mode 1 without a link-tier case) end in
// the quarantine as before, never in a hang; the host reset's own steps (W-671: the device's pin, the core's reset, the PHY, in Linux's
// order, the device's timeouts after it, nobody at the registers while the core is in reset); the stop rule turning auto-hibernate off; a suspect event that heals by itself, and the
// misread rule falling back to counting; mode 0 and auto-hibernate never on: byte for byte the old path.
#include "UfsModel.h"
#include "../CpuQos.h"

static std::array<uint8_t, 131072> out;
static bool has (const char *needle) { return linesContain (needle); }

// The model's UIC error code registers clear when read, as the controller's do.
static uint64_t ioRecover (unsigned op, uint64_t address, uint64_t value, void *bytes)
{
  if (op == 0 && address >= 0x38 && address <= 0x48) {
    const uint32_t v = reg (unsigned (address));
    reg (unsigned (address)) = 0;
    return v;
  }
  return io (op, address, value, bytes);
}

static void start (Fault f = Fault::None, unsigned left = 1, uint32_t mode = kRecoverReset)
{
  reset (f);
  m.faultLeft = left;
  callback = ioRecover;
  gRecover.mode = mode;
}

static void readOk (uint64_t lba = 3)
{
  out.fill (0);
  const uint32_t status = hostRead4k (0, lba, 1, out.data ());
  if (status) { for (auto &l : gPowerLines) printf ("  | %s\n", l.c_str ()); }
  assert (status == 0 && out[0] == uint8_t (0x7b + m.lastSlot) && out[4095] == out[0]);
}
static void assertHealthy (uint32_t ahit)
{
  assert (!gHost.poisoned && gHost.ready && reg (0x18) == ahit && !gRecover.running && !gRecover.closed && gRecover.issuing == 0);
  assert (!gPanicSlotBusy && gPanics == 0);
  assert (std::find (m.events.begin (), m.events.end (), "ua-on-data") == m.events.end ());
  readOk ();
}

static void defaults ()
{
  // Mode 2 (the default) but auto-hibernate never on: not armed; a timeout quarantines exactly as before, nothing is reset.
  start (Fault::Stuck, 1, kRecoverReset);
  assert (!hostRecoverArmed ());
  assert (hostRead4k (0, 3, 1, out.data ()) == kIOReturnTimeout);
  assert (m.resets == 0 && m.clears == 0 && gRecover.recoveries == 0 && gPowerLines.empty ());
  assertQuarantined ();
  // Mode 0 with auto-hibernate on: the same.
  start (Fault::Stuck, 1, kRecoverOff);
  assert (hostAhitSet (1000) == 0 && !hostRecoverArmed ());
  assert (hostRead4k (0, 3, 1, out.data ()) == kIOReturnTimeout && m.resets == 0 && gRecover.recoveries == 0);
  assertQuarantined ();
  puts ("PASS: defaults: not armed without auto-hibernate (mode 2) or with mode 0: a timeout quarantines as before, nothing reset");
}

static void liveSwitch ()
{
  start ();
  assert (hostAhitSet (200000) == 22 && reg (0x18) == 0 && !gSnap.taken);
  assert (hostAhitSet (1000) == 0);
  assert (reg (0x18) == 0xfe8 && gPower.ahitRuntime == 0xfe8 && hostRecoverArmed () && gTestAhitIdleUs == 1000000);
  assert (gSnap.taken && gSnap.localOk == (1U << kSnapLocals) - 1 && gSnap.peerOk == 3 && gSnap.local[7] == 5 && gSnap.vendor[4] == 0x02000101);
  assert (has ("link snapshot for a host reset: 19 of 19 local and 2 of 2 device attributes"));
  assert (has ("auto-hibernate: on (machdep.native_ufs_ahit=1000): AHIT 00000fe8"));
  assert (hostAhitSet (5) == 0 && reg (0x18) == 0xc05 && gTestAhitIdleUs == 5000);   // Android's 5 ms (below the boot argument's 10)
  assert (hostAhitSet (150) == 0 && reg (0x18) == ((3U << 10) | 150) && gTestAhitIdleUs == 150000);
  // Off with the link active: AHIT 0, no exit.
  assert (hostAhitSet (0) == 0 && reg (0x18) == 0 && gPower.ahitRuntime == 0 && m.exitCommands == 0 && gTestAhitIdleUs == 0);
  assert (hostRecoverArmed ());   // armed from the first time on
  // Off with the link hibernated by the timer: brought out before the next doorbell (with AHIT 0 a doorbell would never complete).
  assert (hostAhitSet (1000) == 0);
  autoHibernated ();
  assert (hostAhitSet (0) == 0 && reg (0x18) == 0 && m.exitCommands == 1 && m.txState == 5);
  readOk ();
  assert (m.doorbellInHibern8 == 0 && !gRecover.closed);
  // Refusals: no AUTOH8, a held queue, a quarantined transport.
  start (); reg (0x00) &= ~(1U << 23); assert (hostAhitSet (1000) == 45 && reg (0x18) == 0);
  start (); gHostHeld = true; assert (hostAhitSet (1000) == 16); gHostHeld = false;
  start (); gHost.poisoned = true; assert (hostAhitSet (1000) == 5 && reg (0x18) == 0);
  start (Fault::AutoHibernate); assert (hostAhitSet (1000) == 5 && gPower.ahitRuntime == 0 && has ("read back 00000000"));
  // The hold's linger follows the idle time (CpuQos.h).
  UfsQos q;
  q.lingerUs = 10000; q.lingerCapUs = 5000; assert (ufsQosLinger (q) == 5000);
  q.lingerCapUs = 150000; assert (ufsQosLinger (q) == 10000);
  q.lingerCapUs = 0; assert (ufsQosLinger (q) == 10000);
  puts ("PASS: machdep.native_ufs_ahit: on (snapshot of 19 local + 2 device attributes, 8 vendor registers and the PHY, recovery armed, the "
        "linger cap), change, off (a hibernated link brought out first), refusals");
}

static void transitions ()
{
  start ();
  assert (hostAhitSet (1000) == 0);
  for (unsigned k = 0; k < 3; ++k) {
    m.now += 2000000;            // the link idles past the timer
    autoHibernated ();
    readOk ();
  }
  assert (m.autoExits == 3 && gRecover.h8Enter >= 1 && gRecover.h8Exit >= 1 && gRecover.ah8Errors == 0 && gRecover.recoveries == 0);
  assert (gRecover.cold == 3);   // each first command after the gap paid the exit: counted, no spin, no service sample
  // the auto path's own enter/exit, inferred from the cold commands (AHIT-H8.md): one exit and its entry per cold completion
  assert (gRecover.ah8ExitsInferred == 3 && gRecover.ah8EntersInferred == 3);
  readOk ();                     // right after: warm
  assert (gRecover.cold == 3 && gRecover.warm >= 1);
  assert (gRecover.ah8ExitsInferred == 3 && gRecover.ah8EntersInferred == 3);   // the warm completion moves nothing
  puts ("PASS: the controller's own Hibern8 enter/exit counted (UHES/UHXS with PWR_LOCAL: no error), the first command after an idle "
        "gap marked cold");
}

static void ueDuringExit ()
{
  // The controller's Hibern8 exit at the doorbell fails (UE + UHXS with PWR_FATAL_ERROR, a PA_INIT error): the link tier.
  start (Fault::AutoExitUe, 1);
  assert (hostAhitSet (1000) == 0);
  m.now += 2000000;
  autoHibernated ();
  readOk ();
  assert (gRecover.ah8Errors == 1 && gRecover.uicErrors == 1 && gRecover.linkOk == 1 && gRecover.resetOk == 0 && m.resets == 0);
  assert (m.clears == 1 && m.exitCommands == 1 && gRecover.requeued == 1 && gTestIrqRestores == 1);
  assert (has ("recover 1: auto-hibernate exit error") && has (": link in "));
  assertHealthy (0);
  // The same with every software exit failing too: the link tier gives up, the host reset brings the link back.
  start (Fault::AutoExitUe, 1);
  assert (hostAhitSet (1000) == 0);
  m.now += 2000000;
  autoHibernated ();
  m.exitBroken = true;
  readOk ();
  assert (gRecover.linkOk == 0 && gRecover.resetOk == 1 && m.resets == 1 && m.linkStartups == 1 && m.pmcs == 1 && m.initSets == 1);
  assert (m.uaReported == 1 && gRecover.requeued == 1);
  for (auto &v : m.vendorBoot) assert (reg (v.first) == v.second);
  assert (m.dme[0x15680000] == 5 && m.peer[0x15a80000] == 2 && m.gear == 5);
  assert (has ("link tier FAILED at Hibern8 exit") && has (": host reset in "));
  assertHealthy (0);
  puts ("PASS: UE during the controller's Hibern8 exit: link tier (UTRLCLR, Hibern8 exit, NOP, requeue); with the exits failing, host "
        "reset (HCE, vendor registers, attributes, link start-up, fDeviceInit, HS-G5 x2 again, unit attention, requeue); data intact");
}

static void linkLostAndTimeout ()
{
  start (Fault::LinkLost, 1);
  assert (hostAhitSet (1000) == 0);
  readOk ();
  assert (gRecover.linkOk == 0 && gRecover.resetOk == 1 && m.resets == 1 && gRecover.requeued == 1);
  assert (has ("fatal status") && has (": host reset in "));
  assertHealthy (0);
  // A command the device never answers (no status bit at all): the timeout, the link up: a host reset (the device may hold the task).
  start (Fault::Stuck, 1);
  assert (hostAhitSet (1000) == 0);
  const uint64_t t0 = m.now;
  readOk ();
  assert (gRecover.resetOk == 1 && gRecover.linkOk == 0 && m.stuck == 0 && has ("command timeout (timeout)"));
  assert (m.now - t0 > kScsiTimeoutUs && m.now - t0 < kScsiTimeoutUs + 500000);   // Linux's command timeout and the reset
  assertHealthy (0);
  // A device busy inside for 5 s answers late, without an error anywhere: waited for, nothing reset (W-671).
  start (Fault::Slow, 1);
  assert (hostAhitSet (1000) == 0);
  const uint64_t t1 = m.now;
  readOk ();
  assert (gRecover.recoveries == 0 && m.resets == 0 && gRecover.requeued == 0 && m.now - t1 > 5000000 && m.now - t1 < 6000000);
  assertHealthy (0xfe8);   // auto-hibernate stays on
  puts ("PASS: a link lost (fatal ULLS) and a command timeout with the link up: host reset and requeue, never the link tier; an answer "
        "after 5 s is waited for");
}

static void twoInFlight ()
{
  start (Fault::Stuck, 2);
  assert (hostAhitSet (1000) == 0);
  const uint8_t cdb[10] = { 0x28, 0, 0, 0, 0, 7, 0, 0, 1, 0 };
  uint64_t d0 = 0, d1 = 0;
  uint32_t s0 = 0, s1 = 0;
  const UfsSlot a = ufsSlot (0), b = ufsSlot (1);
  assert (hostScsiIssue (a, 0, cdb, 10, 2, 4096, 1000000, &d0, &s0) == 0);
  assert (hostScsiIssue (b, 0, cdb, 10, 2, 4096, 1000000, &d1, &s1) == 0);
  assert (m.stuck == (a.bit | b.bit));
  assert (hostScsiAwait (a, 0, 4096, d0, &s0) == 0 && a.data[0] == 0x7b);
  assert (gRecover.recoveries == 1 && gRecover.requeued == 1 && gRecover.lastAbandoned == (a.bit | b.bit));
  assert (hostScsiAwait (b, 0, 4096, d1, &s1) == 0 && b.data[0] == 0x7c);
  assert (gRecover.recoveries == 1 && gRecover.requeued == 2 && m.resets == 1);
  assert (has ("2 commands rung again"));
  assertHealthy (0);
  puts ("PASS: two commands in flight: one recovery, both rung again (the second by its own waiter, epoch changed), both complete");
}

static void beforeCommand ()
{
  start ();
  assert (hostAhitSet (1000) == 0);
  reg (0x20) |= 0x20000;         // a system bus fatal error between two commands
  readOk ();
  assert (gRecover.resetOk == 1 && has ("fatal status before a command"));
  assertHealthy (0);
  puts ("PASS: a fatal status found before a command: recovered, the command then built and run");
}

static void oneSlot ()
{
  start (Fault::Stuck, 1);
  ufs_test_slots (1);
  assert (hostAhitSet (1000) == 0);
  readOk ();
  assert (gRecover.resetOk == 1 && gRecover.requeued == 1 && m.lastSlot == 0);
  assertHealthy (0);
  puts ("PASS: a one-slot host: the recovery's commands on slot 0 with the waiting command saved and restored, then requeued");
}

static void bounded ()
{
  // A device that never answers again: both host resets fail at their NOP OUT; quarantined as before, the time bounded, no panic.
  start (Fault::StuckAll, 0);
  assert (hostAhitSet (1000) == 0);
  const uint64_t t0 = m.now;
  assert (hostRead4k (0, 3, 1, out.data ()) == kIOReturnTimeout);
  assert (gRecover.failed == 1 && gRecover.resetOk == 0 && m.resets == 2 && gPanics == 0 && m.now - t0 < kScsiTimeoutUs + 4000000);
  assert (has ("NOT recovered (host reset: no NOP IN at NOP OUT)"));
  assertQuarantined ();
  // A link start-up that never finds the device.
  start (Fault::Stuck, 1);
  assert (hostAhitSet (1000) == 0);
  m.fault = Fault::Stuck; m.faultLeft = 1;
  // (the stuck command first; then the start-up fault for the resets)
  {
    const uint8_t cdb[10] = { 0x28, 0, 0, 0, 0, 3, 0, 0, 1, 0 };
    uint64_t d = 0; uint32_t sc = 0;
    assert (hostScsiIssue (ufsSlot (0), 0, cdb, 10, 2, 4096, 1000000, &d, &sc) == 0);
    m.fault = Fault::LinkStartFail;
    assert (hostScsiAwait (ufsSlot (0), 0, 4096, d, &sc) == kIOReturnTimeout);
  }
  assert (gRecover.failed == 1 && m.linkStartups == 2 && has ("no device present"));
  assertQuarantined ();
  // A command that fails after every recovery: kUfsRequeueMax rings, then the quarantine; the stop rule turned auto-hibernate off.
  start (Fault::Stuck, 0);
  assert (hostAhitSet (1000) == 0);
  assert (hostRead4k (0, 3, 1, out.data ()) == kIOReturnTimeout);
  assert (gRecover.recoveries == kUfsRequeueMax && gRecover.requeued == kUfsRequeueMax && gRecover.autoOff == 1);
  assert (gPower.ahitRuntime == 0 && reg (0x18) == 0 && has ("auto-hibernate OFF until the next boot (stop rule"));
  assertQuarantined ();
  // Mode 1 (link tier only) and a link lost: no link-tier case, no reset: quarantined.
  start (Fault::LinkLost, 1, kRecoverLink);
  assert (hostAhitSet (1000) == 0);
  assert (hostRead4k (0, 3, 1, out.data ()) == kIOReturnIOError && m.resets == 0 && gRecover.failed == 1);
  assertQuarantined ();
  puts ("PASS: bounded failures: a device that never answers (two resets), no device at the link start-up, a command failing after "
        "every recovery (3 rings, the stop rule), mode 1 with a fatal status: each ends in the quarantine as before, no hang, no panic");
}

static void stopRule ()
{
  // The first recovery turns auto-hibernate off; the disk keeps running, recovery stays armed for the next fault.
  start (Fault::LinkLost, 1);
  assert (hostAhitSet (1000) == 0);
  readOk ();
  assert (gRecover.resetOk == 1 && gRecover.autoOff == 1 && gPower.ahitRuntime == 0 && reg (0x18) == 0 && gTestAhitIdleUs == 0);
  assert (has ("auto-hibernate OFF until the next boot (stop rule"));
  assertHealthy (0);
  m.fault = Fault::LinkLost; m.faultLeft = 1;
  readOk ();
  assert (gRecover.resetOk == 2 && gRecover.autoOff == 1);
  assertHealthy (0);
  // The sysctl turns it on again; the next recovery stops it again.
  assert (hostAhitSet (1000) == 0 && reg (0x18) == 0xfe8);
  m.fault = Fault::LinkLost; m.faultLeft = 1;
  readOk ();
  assert (gRecover.autoOff == 2);
  assertHealthy (0);
  puts ("PASS: stop rule: the first recovery with auto-hibernate on turns it off, the disk keeps running, the sysctl turns it on again");
}

// What the bring-up does (NativeUfs.cpp): the default, the boot argument, and the cases in which auto-hibernate stays off.
static void bringUp ()
{
  start ();
  assert (kAhitDefaultMs == 100);
  hostAhitBringUp (kAhitDefaultMs);
  assert (reg (0x18) == 0xc64 && hostRecoverArmed () && gSnap.taken && gTestAhitIdleUs == 100000);
  assert (has ("auto-hibernate: on (native-ufs-ahit=100): AHIT 00000c64"));
  m.now += 2000000;
  autoHibernated ();
  readOk ();
  assert (m.autoExits == 1 && gRecover.recoveries == 0);
  assertHealthy (0xc64);
  start (); hostAhitBringUp (0);
  assert (reg (0x18) == 0 && !hostRecoverArmed () && !gSnap.taken && gPowerLines.empty ());
  // Nothing that could reset the host: off. Mode 3 takes its snapshot with auto-hibernate off too.
  for (uint32_t mode : { kRecoverOff, kRecoverLink }) {
    start (Fault::None, 1, mode); hostAhitBringUp (kAhitDefaultMs);
    assert (reg (0x18) == 0 && !hostRecoverArmed () && has ("auto-hibernate: off: no host reset to fall back on"));
    readOk ();
  }
  start (Fault::UicResult); hostAhitBringUp (kAhitDefaultMs);   // the attributes could not be read
  assert (reg (0x18) == 0 && has ("0 of 19 local and "));
  start (Fault::None, 1, kRecoverAlways); hostAhitBringUp (0);
  assert (reg (0x18) == 0 && gSnap.taken && hostRecoverArmed ());
  start (); reg (0x00) &= ~(1U << 23); hostAhitBringUp (kAhitDefaultMs);
  assert (reg (0x18) == 0 && !hostRecoverArmed () && has ("the controller has no auto-hibernate"));
  puts ("PASS: bring-up: 100 ms by default, 0 off, off without a host reset to fall back on, without every attribute or without AUTOH8");
}

// Turned off, or a sleep, or a shutdown, in the moment the timer takes the link down: the enter ends first, then the lane is read.
static void inTheMiddle ()
{
  for (uint64_t us : { 1ULL, 300ULL, 5000ULL }) {
    start ();
    hostAhitBringUp (kAhitDefaultMs);
    autoHibernating (us);
    assert (hostAhitSet (0) == 0 && reg (0x18) == 0 && m.exitCommands == 1 && m.txState == 5);
    assertHealthy (0);
    assert (m.doorbellInHibern8 == 0);

    start ();
    hostAhitBringUp (kAhitDefaultMs);
    autoHibernating (us);
    assert (hostSuspend () && m.txState == 1 && m.enterCommands == 0 && has ("link already in Hibern8 (auto-hibernate)"));
    assert (hostResume () && m.exitCommands == 1 && m.doorbellInHibern8 == 0);
    assertHealthy (0xc64);

    start ();
    hostAhitBringUp (kAhitDefaultMs);
    autoHibernating (us);
    readOk ();                     // a command in that moment: the controller's own exit
    assert (m.autoExits == 1 && gRecover.recoveries == 0);
    assertHealthy (0xc64);
  }
  // An enter that never ends: the sleep is cancelled with auto-hibernate as it was; nothing was rung.
  start ();
  hostAhitBringUp (kAhitDefaultMs);
  autoHibernating (60000000);
  const unsigned rings = m.doorbells;
  assert (!hostSuspend () && ufsCancelWanted (gPower.abortKind) && reg (0x18) == 0xc64 && !gHostHeld && m.doorbells == rings);
  puts ("PASS: off, a sleep and a command while the timer takes the link down: the enter ends first, no doorbell meets a link that stays "
        "in Hibern8; an enter that never ends cancels the sleep");
}

static size_t at (const char *event, size_t from = 0)
{
  const auto it = std::find (m.events.begin () + long (from), m.events.end (), event);
  assert (it != m.events.end ());
  return size_t (it - m.events.begin ());
}

// W-671: the resets below HCE.
static void wholeReset ()
{
  start ();
  assert (hostAhitSet (1000) == 0);
  assert (gSnap.phy.ok && gSnap.version == 0x60020000 && gSnap.spare == m.spareBoot && has ("PHY read; hw 60020000 spare 00040001"));
  // Another thread polls its command, the interrupt and the counters come by while the core is held: nobody touches a register (io).
  unsigned polled = 0;
  m.onCoreReset = [&] {
    HardwareTransferPort port = { ufsSlot (1), 0, 0 };
    assert (port.doorbell () == 1 && port.interrupt () == kUfsSyntheticRequeue && !hostRegistersEnter ());
    char line[1024];
    hostRecoverFormat (line, sizeof (line), 5, [] (uint64_t t) { return t; });
    assert (strstr (line, "ahit=00000000 ah8_cfg=00000000"));
    ++polled;
  };
  m.events.clear ();
  gLogOpen = true;   // a window that takes writes
  assert (hostRecoverTest (2) == 0 && gRecover.resetOk == 1 && polled == 1 && !gRegisterUsers);
  // Linux's order, each once: the pin, HCE 0, the core, the PHY, HCE 1, the link, the device (NOP OUT), the power mode.
  const size_t order[] = { at ("device"), at ("hce0"), at ("core"), at ("phy"), at ("hce1"), at ("linkstartup"), at ("nop"), at ("pmc") };
  assert (std::is_sorted (std::begin (order), std::end (order)));
  assert (at ("sync") < at ("device"));   // the device's cache on the medium before its pin
  assert (m.devicePulses == 1 && m.corePulses == 1 && m.phyStarts == 1 && m.resets == 1 && m.linkStartups == 1 && m.pmcs == 1);
  assert (m.pin == 1 && !(m.bcr & 1) && m.clockRegisterWrites == 0);
  for (auto &p : m.phyBoot) assert (m.phy[p.first] == p.second);
  for (auto &v : m.vendorBoot) assert (reg (v.first) == v.second);
  assert (reg (0x284c) == m.spareBoot);
  // The device has the timeouts it had: 0x1fff 0xffff 0x7fff, not what the user data reads back as.
  for (auto &p : m.peerBoot) assert (m.peer[p.first] == p.second);
  assertHealthy (0xfe8);
  // Commands after it: none lost, no further reset.
  const auto before = gRecover.recoveries;
  for (unsigned k = 0; k < 256; ++k) readOk (1000 + k);
  assert (gRecover.recoveries == before && !m.stuck);

  gLogOpen = false;

  // Before 6.2 Linux leaves the start-up mode register alone.
  start ();
  reg (0xe4) = 0x60010000;
  assert (hostAhitSet (1000) == 0 && hostRecoverTest (2) == 0 && reg (0x284c) == 0);
  assertHealthy (0xfe8);
  puts ("PASS: a host reset in Linux's order: device pin, HCE 0, core reset, PHY with the boot firmware's 155 values, HCE 1, link "
        "start-up, NOP OUT, fDeviceInit, power mode; the device's six timeouts as at boot; no register read while the core is in reset; "
        "256 reads after it without a loss");
}

static void wholeResetFaults ()
{
  // The PHY never gets ready: two attempts, bounded, no link start-up on it.
  start (Fault::PhyNotReady);
  assert (hostAhitSet (1000) == 0);
  const uint64_t t0 = m.now;
  assert (hostRecoverTest (2) == 5 && m.linkStartups == 0 && m.corePulses == 2 && m.now - t0 < 1000000);
  assert (has ("FAILED at PHY: PCS ready did not come"));
  assertQuarantined ();
  // A refused link start-up begins again from the controller's stop (Linux: four in all), the device's pin once.
  start (Fault::StartupRefused, 3);
  assert (hostAhitSet (1000) == 0);
  assert (hostRecoverTest (2) == 0 && m.linkStartups == 4 && m.corePulses == 4 && m.phyStarts == 4 && m.devicePulses == 1);
  assertHealthy (0xfe8);
  // HCE that does not read 0: the core's reset stops the controller.
  start (Fault::HceStuck);
  assert (hostAhitSet (1000) == 0);
  assert (hostRecoverTest (2) == 0 && m.corePulses == 1);
  assertHealthy (0xfe8);
  // A device that starts slowly after its pin: the second NOP OUT.
  start (Fault::LateDevice, 1);
  assert (hostAhitSet (1000) == 0);
  assert (hostRecoverTest (2) == 0 && m.clears == 1 && m.resets == 1);
  assertHealthy (0xfe8);
  // The SYNCHRONIZE CACHE before the test refused or never answered: said, and the reset goes on.
  for (Fault sync : { Fault::SyncCheck, Fault::SyncTimeout }) {
    start (sync, 100);
    assert (hostAhitSet (1000) == 0);
    gLogOpen = true;
    assert (hostRecoverTest (2) == 0 && m.resets == 1 && has ("SYNCHRONIZE CACHE before the reset failed"));
    gLogOpen = false;
    assertHealthy (0xfe8);
  }
  // A register access that never ends: the core is not reset under it.
  start ();
  assert (hostAhitSet (1000) == 0);
  gRegisterUsers = 1;
  assert (hostRecoverTest (2) == 5 && m.corePulses == 0 && has ("a register access in progress did not end"));
  gRegisterUsers = 0;
  assertQuarantined ();
  // No PHY values, nothing to reset with: auto-hibernate stays off and the test refuses with the link untouched.
  for (bool mapped : { false, true }) {
    start ();
    gTestResetUnmapped = !mapped;
    if (mapped) m.phy[ufs_core_reset::kPhyPower] = 0;
    hostAhitBringUp (kAhitDefaultMs);
    assert (reg (0x18) == 0 && !hostRecoverArmed () && has ("2 of 2 device attributes, PHY not read"));
    assert (hostRecoverTest (2) == 45 && m.resets == 0 && m.devicePulses == 0);
    assertHealthy (0);
  }
  puts ("PASS: a host reset's faults: the PHY not ready, a refused start-up (again from the stop), HCE stuck, a device that starts late, "
        "a register access that does not end, no PHY values; each bounded");
}

static void heal ()
{
  start (Fault::SpuriousUhes, 0);
  assert (hostAhitSet (1000) == 0);
  for (unsigned k = 0; k < kHealLimit + 4; ++k) readOk (100 + k);
  assert (gRecover.healed == kHealLimit && gRecover.ah8CountOnly && gRecover.ah8Errors >= kHealLimit + 4);
  assert (gRecover.resetOk == 0 && gRecover.linkOk == 0 && m.resets == 0 && m.clears == 0 && gRecover.requeued == 0);
  assert (gRecover.repolled == kHealLimit && has ("counted only from now on"));
  puts ("PASS: a suspect auto-hibernate event with the link up heals by itself (nothing reset, the command polled again); after 8 in "
        "a row the rule falls back to counting");
}

static void sleepAndTest ()
{
  // A suspend while a recovery runs: aborted (precondition), the link untouched.
  start ();
  assert (hostAhitSet (1000) == 0);
  gRecover.running = true;
  assert (!hostSuspend () && has ("a link recovery is in progress") && m.enterCommands == 0);
  gRecover.running = false;
  // A wake whose Hibern8 exits all fail: one host reset instead of the panic.
  start ();
  assert (hostAhitSet (1000) == 0);
  assert (hostSuspend () && m.txState == 1);
  m.exitBroken = true;
  assert (hostResume () && gPanics == 0 && gRecover.resetOk == 1 && m.resets == 1 && gPower.state == UfsPower::On && !gHostHeld);
  assert (has ("the link is back after a host reset"));
  assertHealthy (0);   // the stop rule
  // A wake whose exit worked but whose NOP gets no answer: the recovery runs from inside the wake (it takes the controller's lock
  // itself), resets the host, and the wake goes on.
  start (Fault::NopTimeout, 1);
  assert (hostAhitSet (1000) == 0);
  assert (hostSuspend () && hostResume () && gPanics == 0 && gRecover.resetOk == 1 && m.resets == 1 && !gHostHeld);
  assertHealthy (0);   // the stop rule
  // The test entry: the link tier with the link hibernated by the timer (the exit path), then a host reset.
  start ();
  assert (hostAhitSet (1000) == 0);
  autoHibernated ();
  assert (hostRecoverTest (1) == 0 && gRecover.linkOk == 1 && m.exitCommands == 1 && m.resets == 0 && gRecover.tests == 1);
  assertHealthy (0xfe8);
  assert (hostRecoverTest (2) == 0 && gRecover.resetOk == 1 && m.resets == 1);
  assertHealthy (0xfe8);
  assert (hostRecoverTest (3) == 22);
  // UFS_AH8_CFG's clock control: set, and set again after a host reset.
  assert (hostAh8ClockSet (1) == 0 && reg (0xfc) == 0x3c);
  assert (hostRecoverTest (2) == 0 && reg (0xfc) == 0x3c);
  assert (hostAh8ClockSet (0) == 0 && reg (0xfc) == 0);
  // The state line.
  char line[1024];
  hostRecoverFormat (line, sizeof (line), 5, [] (uint64_t t) { return t; });
  if (getenv ("UFS_TEST_VERBOSE")) printf ("  %s\n", line);
  assert (strstr (line, "ahit_ms=1000 ahit=00000fe8") && strstr (line, "reset_ok=2") && strstr (line, "recover=2 armed=1 snapshot=1"));
  assert (strstr (line, "ah8_enters_inferred=0 ah8_exits_inferred=0 tx_fsm=5"));   // the appended fields (nothing cold in this arm)
  puts ("PASS: a suspend during a recovery aborts; a wake whose exits fail gets a host reset instead of the panic; "
        "machdep.native_ufs_recover_test 1 (with the Hibern8 exit) and 2; UFS_AH8_CFG clock control kept across a reset; the state line");
}

int main ()
{
  defaults ();
  liveSwitch ();
  transitions ();
  ueDuringExit ();
  linkLostAndTimeout ();
  twoInFlight ();
  beforeCommand ();
  oneSlot ();
  bounded ();
  stopRule ();
  bringUp ();
  inTheMiddle ();
  wholeReset ();
  wholeResetFaults ();
  heal ();
  sleepAndTest ();
  return 0;
}
