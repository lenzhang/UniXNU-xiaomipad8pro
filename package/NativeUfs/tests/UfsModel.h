// SPDX-License-Identifier: BSD-2-Clause-Patent
// The controller and device model of the host tests: UFSHCI registers (IS write-one-to-clear, HCS with UPMCRS, the doorbells, AHIT,
// the UIC command registers with DME_GET of TX lane 0's FSM, DME_HIBERNATE_ENTER and EXIT), the request list in region A (even
// entries), command UPIUs (NOP OUT, query, SCSI: READ(10), WRITE(10), SYNCHRONIZE CACHE) and their faults.
// From ShengUfs b11de87 tests/RootCommands.cpp and UniXNU-Odin3 6d58c09 tests/RootCommands.cpp (the fault fixture, BSD-2-Clause-Patent,
// blu-sharky; ../UPSTREAM). UniXNU-piano: Hibern8 enter, the link's rule for a doorbell (a hibernated link leaves Hibern8 for a
// doorbell only with auto-hibernate on; with AHIT 0 the command never completes), the power commands' preconditions (no doorbell,
// AHIT 0), the order of events, the sleep hook; coherent DMA: the CPU's writes reach the controller no later than ufsDmaWmb, the
// controller's reach the CPU no earlier than ufsDmaRmb, and one byte written by both in between is a broken hand-over.
#include "Bridge.h"
#include <new>
#include <array>
#include <algorithm>
#include <functional>
#include <map>

enum class Fault { None, Empty, Type, Tag, Lun, Query, Residual, Underflow, Oversize, SenseLength, CheckCondition, Ocs, Timeout,
  StuckWithReply, Fatal, Stop, Start, HighBase, Busy, TaskSetFull, Aggregation, AggregationEnable,
  UicTimeout, UicResult, UicFatal, ExitTimeout, ExitDelayed, ExitStatus, StillHibern8, AutoHibernate,
  // UniXNU-piano: the power sequence
  EnterResult, EnterTimeout, EnterStatus, EnterNoChange, ExitFailOnce, ExitFailAlways, SyncCheck, SyncTimeout, PowerDownTimeout, NopTimeout,
  // UniXNU-piano 2026-11-29 (ufs-ahit, RootRecover.h): faults of a running link, each `faultLeft` times (0: every time)
  AutoExitUe,      // the controller's own Hibern8 exit at a doorbell fails: IS.UE + UHXS, UPMCRS PWR_FATAL_ERROR, the link stays in
                   // HIBERN8 and the command stays the controller's (its doorbell bit set)
  LinkLost,        // a doorbell finds the link gone: IS.ULLS (fatal), the link down, the command stuck
  Stuck,           // a command is accepted and never completes (no status bit at all): a timeout
  Slow,            // a command is accepted and completes 5 s later (a device busy inside, no error anywhere)
  StuckAll,        // as Stuck for every command, NOP OUT included, after a host reset too: unrecoverable
  FatalOnce,       // a doorbell sets IS.SBFES (fatal), the command stuck
  SpuriousUhes,    // a command completes, and IS.UHES is left set with UPMCRS 0 (a misread rule, not a broken link)
  LinkStartFail,   // DME_LINKSTARTUP never finds the device (a host reset cannot bring the link back)
  PmcFail,         // the power mode change answers PWR_ERROR_CAP
  // W-671: a host reset's own faults
  PhyNotReady,     // PCS ready never comes
  StartupRefused,  // DME_LINKSTARTUP answers a failure
  HceStuck,        // HCE does not read 0 until the core's reset
  LateDevice };    // after its reset pin the device lets the first NOP OUT go unanswered

struct Model {
  Fault fault = Fault::None;
  std::vector<uint8_t> device = std::vector<uint8_t> (kDmaBytes);
  std::vector<uint8_t> stageDevice;            // the pages of gTestStages, where gTestDmaMap puts them
  std::vector<uint8_t> listDevice = std::vector<uint8_t> (4096);   // gTestList
  std::vector<uint8_t> agreed, stageAgreed, listAgreed;            // what both sides last saw
  std::array<uint32_t, 0x3000 / 4> registers {};
  uint64_t now = 0;
  unsigned writes = 0, releases = 0, acquires = 0, sleeps = 0;
  bool released = false, wrote = false, bringUp = false, exitBroken = false;   // exitBroken: every Hibern8 exit fails, whatever the fault
  uint32_t txState = 5;                        // TX lane 0's FSM: 1 HIBERN8, anything else an active lane
  unsigned getCommands = 0, enterCommands = 0, exitCommands = 0, exitFailures = 0;
  unsigned syncs = 0, nops = 0, doorbells = 0, doorbellInHibern8 = 0, autoExits = 0;
  uint64_t exitAt = 0;
  unsigned busyLeft = 0, lastSlot = 0;
  std::vector<uint8_t> written;
  std::vector<UfsPrd> lastPrds;
  std::vector<std::string> events;             // "get", "uic17", "uic18", "ahit=<hex>", "nop", "sync", "read", "write"
  std::function<void (uintptr_t)> onSleep;     // a thread would sleep on this event: the test plays the other thread
  std::function<void (bool release)> onBarrier;                      // a barrier, before it takes effect
  std::function<void (unsigned slot, const uint8_t *cmd)> onDoorbell;  // a doorbell, before the fault it meets is chosen
  std::function<void (uint64_t address, uint64_t bytes, bool write)> onAccess;   // every access of the controller to memory
  // Optional backing media for READ(10), WRITE(10) and SYNCHRONIZE CACHE, with payload gathered or scattered by the PRDT.
  std::function<void (uint8_t lun, const uint8_t *cdb, uint8_t *data)> onBlockCommand;
  // UniXNU-piano 2026-11-25 (RootDevice.h): the device's query state. Flags and attributes by IDN (index 0); a set bit of
  // queryRefused answers that IDN with response code 0xF5 (invalid IDN); flagSticky: SET FLAG answers success but the flag stays 0.
  std::array<uint32_t, 64> flags {}, attrs {};
  uint64_t queryRefused = 0;
  bool flagSticky = false;
  // UniXNU-piano 2026-11-29 (ufs-slots): READ DESCRIPTOR (opcode 1) answers descriptors[IDN] (index ignored), at most the request's
  // LENGTH, in the data segment; descriptorEcho: the answer names another IDN in its header (a well framed wrong answer).
  std::array<std::vector<uint8_t>, 16> descriptors {};
  bool descriptorEcho = false;
  std::vector<std::string> queries;            // "r3:02", "r5:0e", "s6:0e" ... in order
  // UniXNU-piano 2026-12-31 (RootRpmb.h): the RPMB unit. It gets each command's CDB and data area and returns the SCSI status; its
  // first rpmbAttention commands are answered with UNIT ATTENTION instead.
  std::function<uint8_t (const uint8_t *cdb, uint8_t *data)> onRpmb;
  unsigned rpmbAttention = 0;
  // UniXNU-piano 2026-11-29 (ufs-ahit): the host controller enable, the link start-up, UniPro attributes (local and the device's),
  // the vendor registers the boot firmware set, the device's init and unit attentions, the doorbells a recovery clears.
  uint64_t enterDone = 0;                      // autoHibernating: when the controller's own enter ends (0 none)
  unsigned faultLeft = 0;                      // faults of the kinds above still to inject (0 with such a fault: always)
  bool hce = true, linkUp = true, deviceInit = true;
  uint32_t gear = 5, stuck = 0, uaPending = 0, slow = 0;
  uint64_t slowUntil = 0;
  unsigned resets = 0, linkStartups = 0, pmcs = 0, clears = 0, dmeSets = 0, peerSets = 0, initSets = 0, uaReported = 0;
  std::map<uint32_t, uint32_t> dme, peer, dmeBoot, peerBoot;
  std::map<unsigned, uint32_t> vendorBoot;
  // W-671, the resets below HCE: the core's (GCC BCR) takes the controller's registers and the PHY's configuration with it, and no
  // register of the controller answers while it is held and for 1 ms after it; the device's pin takes the device's state. On the tablet a
  // link started without them lost commands in 7 of 10 resets: here always (`fragile`).
  std::map<uint32_t, uint32_t> phy, phyBoot;
  uint32_t bcr = 0, pin = 1, spareBoot = 0x40001;
  uint64_t bcrAt = 0, settledAt = 0, pinAt = 0;
  bool phyReady = true, pinReset = false, coreReset = false, fragile = false;
  unsigned devicePulses = 0, corePulses = 0, phyStarts = 0, clockRegisterWrites = 0;
  std::function<void ()> onCoreReset;          // the core is held in reset: the test plays another thread
};
static Model m;

// One side's new bytes become visible to the other.
static void share (const uint8_t *from, uint8_t *to, uint8_t *agreed, size_t bytes)
{
  for (size_t at = 0; at < bytes; at += 4096) {
    const size_t end = std::min (bytes, at + 4096);
    if (!memcmp (from + at, agreed + at, end - at)) continue;
    for (size_t i = at; i < end; ++i) {
      if (from[i] == agreed[i]) continue;
      assert ((to[i] == agreed[i] || to[i] == from[i]) && "the CPU and the controller both wrote this byte");
      to[i] = agreed[i] = from[i];
    }
  }
}
static void barrier (bool release)
{
  // A poll that finds nothing new: the controller has written no more than a completion's OCS since the last acquire (wrote).
  const bool whole = release || m.wrote;
  if (!release) m.wrote = false;
  const auto known = [] (std::vector<uint8_t> &agreed, const std::vector<uint8_t> &device) {
    const size_t had = std::min (agreed.size (), device.size ());
    agreed.resize (device.size ());
    std::copy (device.begin () + long (had), device.end (), agreed.begin () + long (had));
  };
  const auto pass = [release] (uint8_t *cpu, uint8_t *device, uint8_t *agreed, size_t bytes) {
    if (release) share (cpu, device, agreed, bytes);
    else share (device, cpu, agreed, bytes);
  };
  known (m.agreed, m.device);
  known (m.stageAgreed, m.stageDevice);
  known (m.listAgreed, m.listDevice);
  const size_t a = std::min (m.device.size (), size_t (kDmaBytes));
  pass (memory, m.device.data (), m.agreed.data (), whole ? a : 4096);
  if (whole && gTestRegionB) pass (gTestRegionB, m.device.data () + a, m.agreed.data () + a, m.device.size () - a);
  if (gTestList) pass (gTestList, m.listDevice.data (), m.listAgreed.data (), 4096);
  if (!whole) return;
  for (const TestStage &stage : gTestStages)
    for (size_t at = 0; at < stage.bytes; at += 4096) {
      const uint64_t address = hostDmaAddress (stage.cpu + at);
      if (!address) continue;
      const uint64_t offset = address - gHost.phys - m.device.size ();
      if (offset + 4096 <= m.stageDevice.size ()) pass (stage.cpu + at, m.stageDevice.data () + offset, m.stageAgreed.data () + offset, 4096);
    }
}
// The controller's view of a slot's request list entry.
static uint8_t *deviceUtrd (unsigned slot)
{
  if (gTestList) return m.listDevice.data () + (gSlotGeom[slot].utrd - gTestList);
  return m.device.data () + ufsSlotUtrdOffset (slot);
}

static uint8_t *dmaData (uint64_t address, uint64_t bytes, bool write = false)
{
  if (m.onAccess) m.onAccess (address, bytes, write);
  assert (address >= gHost.phys);
  uint64_t offset = address - gHost.phys;
  if (offset < m.device.size ()) {
    assert (bytes <= m.device.size () - offset);
    return m.device.data () + offset;
  }
  offset -= m.device.size ();
  assert (offset <= m.stageDevice.size () && bytes <= m.stageDevice.size () - offset);
  return m.stageDevice.data () + offset;
}

// What survives neither the host controller's disable nor the core's reset.
static void hostStateLost ()
{
  m.hce = m.linkUp = false;
  m.stuck = m.slow = 0;
  for (unsigned r : { 0x18U, 0x20U, 0x24U, 0x30U, 0x34U, 0x4cU, 0x50U, 0x54U, 0x58U, 0x60U }) m.registers[r / 4] = 0;
  for (auto &v : m.vendorBoot) m.registers[v.first / 4] = 0;
  m.dme.clear ();
  m.txState = 0;
}
// PA_PWRMODEUSERDATA0..5 cannot be read back: 0xffff on the tablet.
static bool userData (uint32_t attr) { return attr >= 0x15b00000 && attr <= 0x15b50000; }

static std::string hex (uint32_t value) { char text[16]; snprintf (text, sizeof (text), "%x", value); return text; }
static uint32_t &reg (unsigned offset) { return m.registers.at (offset / 4); }
// The controller's timer ran out: the link in Hibern8, UHES left set in IS (a software enter or exit must clear it before its own).
static void autoHibernated () { assert (reg (0x18)); m.txState = 1; reg (0x20) |= 0x40; reg (0x30) = (reg (0x30) & ~0x700U) | (1U << 8); }
// The timer has run out and the controller is taking the link down: for `us` the UIC layer is not ready (HCS.UCRDY 0, as Linux
// ufshcd_ready_for_uic_cmd says), then the link is in Hibern8, whatever AHIT holds by then.
static void autoHibernating (uint64_t us) { assert (reg (0x18) && m.txState != 1); reg (0x30) &= ~8U; m.enterDone = m.now + us; }
static void autoHibernatingStep (bool now = false)
{
  if (!m.enterDone || (!now && m.now < m.enterDone)) return;
  m.enterDone = 0;
  m.txState = 1;
  reg (0x20) |= 0x40;
  reg (0x30) = (reg (0x30) & ~0x700U) | (1U << 8) | 8U;
}
// UniXNU-piano (ufs-ahit): a fault of the running link fires (and counts down when limited).
static bool faultFires (Fault f)
{
  if (m.fault != f) return false;
  if (!m.faultLeft) return true;
  if (m.faultLeft == 1) { m.faultLeft = 0; m.fault = Fault::None; return true; }
  --m.faultLeft;
  return true;
}

static void uic (uint32_t command)
{
  assert (!(reg (0x20) & 0x400));   // the stale completion was acknowledged
  if (m.bringUp) assert (reg (0x60) == 0 && reg (0x58) == 0 && m.releases == 0);
  const uint32_t attr = reg (0x94);
  if (command == 0x01 && attr != 0x00410000) {   // UniXNU-piano (ufs-ahit): any other local attribute
    reg (0x9c) = userData (attr) ? 0xffff : m.dme[attr];
    reg (0x98) = m.fault == Fault::UicResult ? 1 : 0;
    reg (0x20) |= 0x400;
    return;
  }
  if (command == 0x02 || command == 0x03 || command == 0x04) {
    assert (m.hce);
    auto &table = command == 0x02 ? m.dme : m.peer;
    if (command != 0x02 && !m.linkUp) { reg (0x98) = 1; reg (0x20) |= 0x400; return; }
    reg (0x98) = 0;
    if (command == 0x03) reg (0x9c) = table[attr];
    else {
      ++(command == 0x02 ? m.dmeSets : m.peerSets);
      table[attr] = reg (0x9c);
    }
    reg (0x20) |= 0x400;
    if (command == 0x02 && attr == 0x15710000) {
      // PA_PWRMODE: every power mode attribute and the device's tuning as the boot firmware left them
      ++m.pmcs;
      m.events.push_back ("pmc");
      assert (m.linkUp);
      for (uint32_t a : { 0x15680000U, 0x15830000U, 0x15600000U, 0x15800000U, 0x15690000U, 0x15840000U, 0x156a0000U,
                          0xd0410000U, 0xd0430000U, 0x15d40000U, 0x15710000U })
        assert (m.dme[a] == m.dmeBoot[a]);
      for (uint32_t a : { 0x15a80000U, 0x15a70000U }) assert (m.peer[a] == m.peerBoot[a]);
      // The device takes its data link timeouts from the user data as written: FC0, TC0, AFC0, FC1, TC1, AFC1.
      for (uint32_t i = 0; i < 6; ++i) m.peer[(i < 3 ? 0x20410000U : 0x205e0000U) + (i << 16)] = m.dme[0x15b00000U + (i << 16)];
      if (faultFires (Fault::PmcFail)) { reg (0x30) = (reg (0x30) & ~0x700U) | (4U << 8); reg (0x20) |= 0x10; return; }
      m.gear = m.dme[0x15680000];
      m.txState = 5;
      reg (0x30) = (reg (0x30) & ~0x700U) | (1U << 8);
      reg (0x20) |= 0x10;
    }
    return;
  }
  if (command == 0x16) {
    // DME_LINKSTARTUP: the vendor registers and the attributes the boot firmware set before it are back
    assert (m.hce && !m.linkUp);
    ++m.linkStartups;
    m.events.push_back ("linkstartup");
    for (auto &v : m.vendorBoot) assert (reg (v.first) == v.second);
    for (uint32_t a : { 0xd0020000U, 0x155e0000U }) assert (m.dme[a] == m.dmeBoot[a]);
    // No link without a PHY that runs with the boot firmware's configuration.
    bool phy = m.phyReady;
    for (auto &p : m.phyBoot) phy = phy && m.phy[p.first] == p.second;
    reg (0x98) = !phy || faultFires (Fault::StartupRefused) ? 1 : 0;
    reg (0x20) |= 0x400;
    if (reg (0x98) || m.fault == Fault::LinkStartFail) return;
    m.fragile = !m.coreReset || !m.pinReset;
    m.coreReset = m.pinReset = false;
    m.linkUp = true;
    m.deviceInit = false;
    m.uaPending = 0xffU;
    m.gear = 1;
    m.txState = 4;
    m.peer.clear ();
    m.flags[1] = 0;
    reg (0x30) |= 7;
    reg (0x20) |= 0x100;
    return;
  }
  if (command == 0x01) {
    ++m.getCommands;
    m.events.push_back ("get");
    assert (reg (0x94) == 0x00410000);
    if (m.fault == Fault::UicTimeout) return;
    reg (0x9c) = m.txState;
    reg (0x98) = m.fault == Fault::UicResult ? 1 : 0;
    reg (0x20) |= m.fault == Fault::UicFatal ? 0x20400 : 0x400;
    return;
  }
  // DME_HIBERNATE_ENTER / EXIT: nothing outstanding, and (the rule RootPower.h follows) auto-hibernate off.
  assert (reg (0x58) == 0 && reg (0x78) == 0);
  assert (reg (0x18) == 0);
  const auto upmcrs = [] (uint32_t value) { reg (0x30) = (reg (0x30) & ~0x700U) | (value << 8); };
  if (command == 0x17) {
    ++m.enterCommands;
    m.events.push_back ("uic17");
    assert (m.txState != 1 && !(reg (0x20) & 0x40));
    switch (m.fault) {
    case Fault::EnterResult: reg (0x98) = 1; reg (0x20) |= 0x400; return;                       // refused, the link unchanged
    case Fault::EnterTimeout: m.txState = 1; reg (0x98) = 0; reg (0x20) |= 0x400; return;       // in Hibern8, UHES never comes
    case Fault::EnterStatus: m.txState = 1; reg (0x98) = 0; reg (0x20) |= 0x440; upmcrs (5); return;   // PWR_FATAL_ERROR
    case Fault::EnterNoChange: reg (0x98) = 0; reg (0x20) |= 0x440; upmcrs (1); return;         // says done, lane still active
    default: m.txState = 1; reg (0x98) = 0; reg (0x20) |= 0x440; upmcrs (1); return;
    }
  }
  assert (command == 0x18);
  ++m.exitCommands;
  m.events.push_back ("uic18");
  assert (m.txState == 1 && !(reg (0x20) & 0x20));
  if (m.exitBroken || m.fault == Fault::ExitFailAlways || (m.fault == Fault::ExitFailOnce && !m.exitFailures)) {
    ++m.exitFailures;
    reg (0x98) = 0;
    reg (0x20) |= 0x400;   // UCCS, no UHXS: the wait for the link times out
    return;
  }
  reg (0x98) = 0;
  reg (0x20) |= (m.fault == Fault::ExitTimeout || m.fault == Fault::ExitDelayed) ? 0x400 : 0x420;
  if (m.fault == Fault::ExitDelayed) m.exitAt = m.now + 250000;
  upmcrs (m.fault == Fault::ExitStatus ? 2 : 1);
  if (m.fault != Fault::StillHibern8) m.txState = 5;
}

static bool cmdIsData (unsigned slot)
{
  const uint8_t *cmd = dmaData (gSlotGeom[slot].ucdPhys, kUcdStride);
  return cmd[0] == 1 && (cmd[16] == 0x28 || cmd[16] == 0x2a);
}

static void doorbell (uint32_t value)
{
  assert (m.released);
  m.released = false;
  m.wrote = true;
  // Exactly one doorbell bit. Region A's list uses even entries only.
  assert (value && !(value & (value - 1)));
  const unsigned entry = unsigned (__builtin_ctz (value));
  assert (gTestList || entry % 2 == 0);
  assert (gEntrySlot[entry] >= 0);
  const unsigned slot = static_cast<unsigned> (gEntrySlot[entry]);
  m.lastSlot = slot;
  if (m.onDoorbell) m.onDoorbell (slot, m.device.data () + (gSlotGeom[slot].ucdPhys - gHost.phys));
  ++m.doorbells;
  autoHibernatingStep (true);   // a doorbell waits for the enter to end, then finds the link hibernated
  // UniXNU-piano (ufs-ahit): after a host reset nothing may be rung before the link and the request list are back, and no SCSI command
  // before the power mode is too (Linux: NOP OUT and fDeviceInit first).
  if (m.resets) {
    assert (m.hce && m.linkUp && reg (0x60) == 1 && reg (0x50) == uint32_t (gHost.phys));
    assert (m.gear == 5 || *dmaData (gSlotGeom[slot].ucdPhys, kUcdStride) != 1);
  }
  if (m.fault == Fault::StuckAll) { m.stuck |= value; return; }
  if (!m.linkUp) { m.stuck |= value; return; }
  if (m.txState == 1) {
    // UniXNU-piano: the controller takes a hibernated link out for a doorbell only with auto-hibernate on.
    if (!reg (0x18)) { ++m.doorbellInHibern8; m.stuck |= value; return; }
    if (faultFires (Fault::AutoExitUe)) {
      reg (0x20) |= 0x24;
      reg (0x30) = (reg (0x30) & ~0x700U) | (5U << 8);
      reg (0x3c) = 0x80002000U;   // the data link layer's PA_INIT error
      m.stuck |= value;
      return;
    }
    m.txState = 5;
    ++m.autoExits;
    reg (0x20) |= 0x20;   // the controller's own exit leaves UHXS set, as its own enter leaves UHES (autoHibernated)
    reg (0x30) = (reg (0x30) & ~0x700U) | (1U << 8);
  }
  if (m.fragile && cmdIsData (slot)) { m.stuck |= value; return; }
  if (m.fault == Fault::LateDevice && m.devicePulses && *dmaData (gSlotGeom[slot].ucdPhys, kUcdStride) == 0 && faultFires (Fault::LateDevice)) {
    m.stuck |= value;
    return;
  }
  if (faultFires (Fault::LinkLost)) { reg (0x20) |= 0x80; m.linkUp = false; m.txState = 0; m.stuck |= value; return; }
  if (faultFires (Fault::FatalOnce)) { reg (0x20) |= 0x20000; m.stuck |= value; return; }
  // The entry points at this slot's command descriptor.
  uint8_t *utrd = deviceUtrd (slot);
  if (m.onAccess && !gTestList) m.onAccess (gHost.phys + entry * 32, 32, true);
  const uint64_t ucd = *reinterpret_cast<const uint32_t *> (utrd + 16) | uint64_t (*reinterpret_cast<const uint32_t *> (utrd + 20)) << 32;
  assert (ucd == gSlotGeom[slot].ucdPhys);
  if (m.fault == Fault::Fatal) { reg (0x20) = 0x20000; return; }
  if (cmdIsData (slot) && faultFires (Fault::Stuck)) { m.stuck |= value; return; }
  if (cmdIsData (slot) && faultFires (Fault::Slow)) { m.slow = value; m.slowUntil = m.now + 5000000; return; }
  reg (0x58) &= ~value;
  if (m.fault == Fault::Timeout) return;
  uint8_t *cmd = dmaData (ucd, kUcdStride), *rsp = cmd + kRspOffset;
  if (cmd[0] == 1) assert (cmd[3] == entry);   // SCSI task tag: the request list entry
  if (cmd[0] == 1) assert (m.deviceInit);      // ufs-ahit: no SCSI command before fDeviceInit cleared after a host reset
  std::fill (rsp, rsp + 512, 0);
  const bool scsi = cmd[0] == 1, nop = cmd[0] == 0;
  const bool sync = scsi && cmd[16] == 0x35, write = scsi && cmd[16] == 0x2a, read = scsi && cmd[16] == 0x28;
  const bool rpmb = scsi && cmd[2] == 0xc4 && m.onRpmb;
  uint8_t rpmbStatus = 0;
  if (nop) {
    ++m.nops;
    m.events.push_back ("nop");
    if (faultFires (Fault::NopTimeout)) { reg (0x58) |= value; return; }
  }
  if (sync) {
    assert (cmd[2] == 0 && cmd[1] == 0);
    ++m.syncs;
    m.events.push_back ("sync");
    if (m.fault == Fault::SyncTimeout) { reg (0x58) |= value; return; }
  }
  if (scsi && cmd[16] == 0x1b && cmd[20] == 0x30) {
    assert (cmd[2] == 0xd0 && cmd[1] == 0 && !(cmd[17] | cmd[18] | cmd[19] | cmd[21]));
    m.events.push_back ("power-down");
    if (m.fault == Fault::PowerDownTimeout) { reg (0x58) |= value; return; }
  }
  if (read || write) {
    m.events.push_back (read ? "read" : "write");
    const uint32_t bytes = loadBe32 (cmd + 12);
    assert (bytes == (uint32_t (cmd[23]) << 8 | cmd[24]) * 4096 && bytes <= kXferMax);
    const uint32_t geometry = reinterpret_cast<const uint32_t *> (utrd)[7];
    const unsigned entries = geometry & 0xffff;
    assert ((geometry >> 16) == kPrdtOffset / 4 && entries && entries <= kMaxPrds);
    auto &payload = m.written;
    std::vector<uint8_t> incoming;
    auto &data = write ? payload : incoming;
    data.resize (bytes);
    if (read) std::fill (data.begin (), data.end (), 0x7b + slot);
    m.lastPrds.clear ();
    const auto *prd = reinterpret_cast<const uint32_t *> (cmd + kPrdtOffset);
    uint32_t at = 0;
    for (unsigned i = 0; i < entries; ++i, prd += 4) {
      const uint64_t address = uint64_t (prd[1]) << 32 | prd[0];
      const uint32_t size = prd[3] + 1;
      assert (!prd[2] && size && size <= kPrdMax && !(size & 4095) && !(address & 4095) && size <= bytes - at);
      m.lastPrds.push_back ({address, size});
      if (write) memcpy (data.data () + at, dmaData (address, size), size);
      at += size;
    }
    assert (at == bytes);
    const bool busy = m.busyLeft && (m.fault == Fault::Busy || m.fault == Fault::TaskSetFull);
    if (m.onBlockCommand && !busy) m.onBlockCommand (cmd[2], cmd + 16, data.data ());
    if (read) {
      at = 0;
      for (auto piece : m.lastPrds) {
        memcpy (dmaData (piece.addr, piece.bytes, true), data.data () + at, piece.bytes);
        at += piece.bytes;
      }
    }
  } else {
    auto *data = dmaData (gSlotGeom[slot].dataPhys, kDataMax, true);
    if (rpmb) rpmbStatus = m.rpmbAttention ? 2 : m.onRpmb (cmd + 16, data);
    else memset (data, 0x7b + slot, kDataMax);
    if (sync && m.onBlockCommand) m.onBlockCommand (cmd[2], cmd + 16, data);
  }
  *reinterpret_cast<uint32_t *> (utrd + 8) = m.fault == Fault::Ocs ? 2 : 0;
  if (m.fault == Fault::Empty) return;
  memcpy (rsp, cmd, 32);
  rsp[0] = cmd[0] + 0x20;
  rsp[1] = 0;
  if (m.fault == Fault::StuckWithReply) reg (0x58) |= value;
  if (scsi) putBe32 (rsp + 12, 0);
  if (cmd[0] == 0x16) {
    const uint8_t op = cmd[12], idn = cmd[13] & 63;
    m.queries.push_back ((cmd[5] == 0x81 ? "s" : "r") + std::to_string (op) + ":" + hex (cmd[13]));
    assert ((op == 6 || op == 7) ? cmd[5] == 0x81 : cmd[5] == 0x01);   // write opcodes only as a standard write request
    if (m.queryRefused >> idn & 1) rsp[6] = 0xf5;
    else if (op == 3) putBe32 (rsp + 20, m.attrs[idn]);
    else if (op == 5 && idn == 1) {   // ufs-ahit: fDeviceInit reads 1 once after its SET, then the device has cleared it
      putBe32 (rsp + 20, m.flags[1]);
      if (m.flags[1]) { m.flags[1] = 0; m.deviceInit = true; }
    }
    else if (op == 6 && idn == 1) { ++m.initSets; m.flags[1] = 1; putBe32 (rsp + 20, 1); }
    else if (op == 5) putBe32 (rsp + 20, m.flags[idn]);
    else if (op == 6) { if (!m.flagSticky) m.flags[idn] = 1; putBe32 (rsp + 20, m.flags[idn]); }
    else if (op == 7) { m.flags[idn] = 0; putBe32 (rsp + 20, 0); }
    else if (op == 1) {
      const auto &d = m.descriptors[idn & 15];
      const unsigned asked = (unsigned (cmd[18]) << 8) | cmd[19];
      const unsigned n = unsigned (d.size ()) < asked ? unsigned (d.size ()) : asked;
      if (!n) rsp[6] = 0xf5;
      if (n) memcpy (rsp + 32, d.data (), n);
      if (m.descriptorEcho && n > 1) rsp[33] ^= 1;
      rsp[10] = uint8_t (n >> 8); rsp[11] = uint8_t (n);
      rsp[18] = uint8_t (n >> 8); rsp[19] = uint8_t (n);
    }
  }
  if (m.fault == Fault::Type) rsp[0] = 0x3f;
  if (m.fault == Fault::Tag) ++rsp[3];
  if (m.fault == Fault::Lun) ++rsp[2];
  if (m.fault == Fault::Query) ++rsp[13];
  if (m.fault == Fault::Residual) putBe32 (rsp + 12, 4096);
  if (m.fault == Fault::Underflow) rsp[1] = 0x20;
  if (m.fault == Fault::Oversize) rsp[10] = 0xff;
  if (m.fault == Fault::SenseLength) { rsp[11] = 2; rsp[33] = 18; }
  if ((m.fault == Fault::Busy || m.fault == Fault::TaskSetFull) && m.busyLeft) { --m.busyLeft; rsp[7] = m.fault == Fault::Busy ? 0x08 : 0x28; }
  const bool unitAttention = scsi && cmd[2] < 8 && (m.uaPending >> cmd[2] & 1);
  if (unitAttention) { m.uaPending &= ~(1U << cmd[2]); ++m.uaReported; if (read || write) m.events.push_back ("ua-on-data"); }
  if (rpmbStatus) {
    rsp[7] = rpmbStatus; rsp[11] = 20; rsp[33] = 18; rsp[34] = 0x70;
    rsp[36] = m.rpmbAttention ? 6 : 5;
    if (m.rpmbAttention) --m.rpmbAttention;
  }
  if (m.fault == Fault::SpuriousUhes) { reg (0x20) |= 0x40; reg (0x30) &= ~0x700U; }
  if (m.fault == Fault::CheckCondition || (m.fault == Fault::SyncCheck && sync) || unitAttention) {
    rsp[7] = 2; rsp[11] = 20; rsp[33] = 18; rsp[34] = 0x70;
    rsp[36] = 6; rsp[46] = 0x29; rsp[47] = 0;
  }
}

// The GCC page, the PHY and the page of the device's reset pin.
static uint64_t resetBlocks (bool write, uint64_t address, uint32_t value)
{
  using namespace ufs_core_reset;
  const Block block = Block (address >> 16);
  const uint32_t at = uint32_t (address) & 0xffff;
  if (block == Block::Gcc) {
    if (at != kCoreBcr) { if (write) ++m.clockRegisterWrites; return gTestGcc[at >> 2]; }
    if (!write) return m.bcr;
    if ((value & 1) && !(m.bcr & 1)) {
      assert (!gHost.ready || gRecover.running);
      ++m.corePulses;
      m.events.push_back ("core");
      hostStateLost ();
      reg (0x284c) = 0;
      m.phy.clear ();
      m.phy[kPhySwReset] = 1;
      m.phyReady = false;
      m.coreReset = true;
      if (m.fault == Fault::HceStuck) m.fault = Fault::None;
      m.bcrAt = m.now;
    }
    if (!(value & 1) && (m.bcr & 1)) { assert (m.now - m.bcrAt >= 200); m.settledAt = m.now + 1000; }
    m.bcr = value;
    if ((value & 1) && m.onCoreReset) m.onCoreReset ();
    return 0;
  }
  if (block == Block::Tlmm) {
    assert (at == kDevicePin);
    if (!write) return m.pin;
    if (!(value & 1) && (m.pin & 1)) {
      ++m.devicePulses;
      m.events.push_back ("device");
      m.pinAt = m.now;
      m.linkUp = m.deviceInit = false;
      m.pinReset = true;
    }
    if ((value & 1) && !(m.pin & 1)) assert (m.now - m.pinAt >= 10);
    m.pin = value;
    return 0;
  }
  if (!write) return m.phy[at];
  const uint32_t before = m.phy[at];
  m.phy[at] = value;
  const bool control = at == kPhyPower || at == kPhySwReset || at == kPhyStart;
  if (!control) assert ((m.phy[kPhyPower] & 1) && (m.phy[kPhySwReset] & 1) && "the configuration of a PHY that is off, or runs");
  if (at == kPhyStart && (value & 1) && !(before & 1)) {
    ++m.phyStarts;
    m.events.push_back ("phy");
    assert (!(m.phy[kPhySwReset] & 1) && (m.phy[kPhyPower] & 1));
    m.phyReady = m.fault != Fault::PhyNotReady;
    m.phy[kPhyReady] = m.phyReady;
  }
  return 0;
}

static uint64_t io (unsigned op, uint64_t address, uint64_t value, void *)
{
  if (op <= 1) assert (hostPowerClocksUp ());   // a controller register with its clocks off stalls the bus
  if (op <= 1) assert (!(m.bcr & 1) && m.now >= m.settledAt && "a controller register while its core is in reset");
  if (op >= 7) return resetBlocks (op == 8, address, uint32_t (value));
  if (op == 0) {
    autoHibernatingStep ();
    if (address == 0x20 && m.exitAt && m.now >= m.exitAt) { reg (0x20) |= 0x20; m.exitAt = 0; }
    if (m.slow && m.now >= m.slowUntil) { const uint32_t late = m.slow; m.slow = 0; m.released = true; doorbell (late); }
    return m.registers.at (address / 4);
  }
  if (op == 1) {
    ++m.writes;
    if (address == 0x20) { reg (0x20) &= ~uint32_t (value); return 0; }
    if (address == 0x18) {
      if (m.fault == Fault::AutoHibernate) return 0;   // the register ignores every write
      reg (0x18) = uint32_t (value);
      m.events.push_back ("ahit=" + hex (uint32_t (value)));
      return 0;
    }
    if ((address == 0x60 && ((m.fault == Fault::Stop && !value) || (m.fault == Fault::Start && value))) ||
        (address == 0x54 && m.fault == Fault::HighBase) ||
        (address == 0x4c && (m.fault == Fault::Aggregation ||
                             (m.fault == Fault::AggregationEnable && (value & kUtriacrIaen))))) return 0;
    if (address == 0x58) { reg (0x58) |= uint32_t (value); doorbell (uint32_t (value)); return 0; }
    if (address == 0x5c) { ++m.clears; reg (0x58) &= uint32_t (value); m.stuck &= uint32_t (value); return 0; }
    if (address == 0x34) {
      if (!(value & 1)) {
        // HCE 0: the UTP and UIC layers reset; the vendor registers and the local attributes lose what the boot firmware set
        ++m.resets;
        m.events.push_back ("hce0");
        if (m.fault == Fault::HceStuck) return 0;
        hostStateLost ();
      } else if (!m.hce) {
        m.events.push_back ("hce1");
        m.hce = true;
        m.txState = m.phyReady ? 1 : 0;   // the PHY from DISABLED to HIBERN8 (ufs-qcom checks exactly this)
        reg (0x30) = 8;         // UIC ready
      }
      reg (0x34) = uint32_t (value & 1);
      return 0;
    }
    if (address == 0x4c) {
      // UTRIACR as real UFSHCI silicon: IAPWEN (bit 24) is WRITE-ONLY and never reads back; a write carrying it latches
      // IAEN and the parameters (IACTH, IATOVAL), a write without it leaves the parameters as they were (Linux's per-batch
      // reset: IAEN | CTRST only). CTRST's own read-back value is not checked anywhere, so it is stored as written.
      const uint32_t previous = reg (0x4c);
      uint32_t stored = value & ~kUtriacrIapwen;
      if (!(value & kUtriacrIapwen))
        stored |= previous & ((kUtriacrCthMask << kUtriacrCthShift) | kUtriacrTmoMask);
      reg (0x4c) = stored;
      return 0;
    }
    m.registers.at (address / 4) = uint32_t (value);
    if (address == 0x90) {
      assert ((reg (0x30) & 8) && "a UIC command while the controller is not ready for one");
      uic (uint32_t (value));
    }
    return 0;
  }
  if (op == 2 || op == 3) {
    if (m.onBarrier) m.onBarrier (op == 2);
    ++(op == 2 ? m.releases : m.acquires);
    if (op == 2) m.released = true;
    barrier (op == 2);
    return 0;
  }
  if (op == 4) return m.now++;
  if (op == 5) { ++m.sleeps; m.now += value; return 0; }
  if (op == 6) {
    assert (m.onSleep && "a thread would sleep with nobody to wake it");
    m.onSleep (uintptr_t (address));
    return 0;
  }
  return 0;
}

static void reset (Fault f = Fault::None)
{
  m.~Model ();
  new (&m) Model;
  m.fault = f;
  gTestClocks = {};
  gTestClockStuck = 0;
  gTestClockRefused = false;
  gTestClockNoGcc = false;
  for (auto &branch : ufs_sleep_clocks::kBranches) gTestGcc[branch.pageOff >> 2] = 1;   // as UEFI leaves them: enabled and running
  m.attrs[2] = 0x11;                 // bCurrentPowerMode: active
  reg (0x00) = (1U << 23) | 0x1f;   // CAP: auto-hibernate, 32 request slots
  reg (0x34) = 1;                    // HCE
  reg (0x30) = 15;                   // HCS: device present, both lists ready, UIC ready
  reg (0x60) = 1;                    // the request list runs
  // UniXNU-piano (ufs-ahit): the link as the boot firmware left it (this tablet's perf link line: HS-G5 x2 rate B, fast mode)
  m.dmeBoot = { { 0xd0020000, 0x12c }, { 0x90070000, 0x14 }, { 0x155e0000, 0 }, { 0xa00b0000, 0x3 }, { 0x90040000, 0x1f },
                { 0x15a80000, 0x0a }, { 0x15a70000, 0x80 }, { 0x15680000, 5 }, { 0x15830000, 5 }, { 0x15600000, 2 }, { 0x15800000, 2 },
                { 0x15690000, 1 }, { 0x15840000, 1 }, { 0x156a0000, 2 },
                { 0xd0410000, 0x1fff }, { 0xd0420000, 0xffff }, { 0xd0430000, 0x7fff }, { 0x15d40000, 1 }, { 0x15710000, 0x11 } };
  m.peerBoot = { { 0x15a80000, 0x02 }, { 0x15a70000, 0x40 }, { 0x20410000, 0x1fff }, { 0x20420000, 0xffff }, { 0x20430000, 0x7fff },
                 { 0x20610000, 0x1fff }, { 0x20620000, 0xffff }, { 0x20630000, 0x7fff } };
  m.dme = m.dmeBoot;
  m.peer = m.peerBoot;
  m.vendorBoot = { { 0xc0, 0x13 }, { 0xc4, 0x00140014 }, { 0xd0, 0x2 }, { 0xd8, 0x1 }, { 0xdc, 0x02000101 }, { 0xe0, 0x1f }, { 0xf8, 0x1 },
                   { 0xfc, 0x0 } };
  for (auto &v : m.vendorBoot) reg (v.first) = v.second;
  // W-671: a controller of version 6.2 with the boot firmware's start-up mode, and the PHY as that firmware configured it: a value of its
  // own in every register.
  reg (0xe4) = 0x60020000;
  reg (0x284c) = m.spareBoot;
  for (const auto &run : ufs_core_reset::kPhyRuns)
    for (unsigned i = 0; i < run.count; ++i) m.phyBoot[run.base + run.at[i]] = 1 + m.phyBoot.size () % 255;
  m.phy = m.phyBoot;
  m.phy[ufs_core_reset::kPhyStart] = m.phy[ufs_core_reset::kPhyPower] = m.phy[ufs_core_reset::kPhyReady] = 1;
  ufs_test_reset (io, 0x8cb5e9000);
}

static void assertQuarantined ()
{
  assert (gHost.poisoned);
  const std::vector<uint8_t> old (memory, memory + sizeof (memory));
  const unsigned oldWrites = m.writes, oldReleases = m.releases;
  uint8_t cdb[6] = {};
  uint32_t scsi = 0, value = 0xabcdef;
  assert (hostNop () != 0);
  assert (hostQueryRead (3, 2, &value) != 0 && value == 0xabcdef);
  assert (ufs_test_scsi (0, cdb, 6, false, 0, &scsi) != 0);
  assert (m.writes == oldWrites && m.releases == oldReleases);
  assert (!memcmp (old.data (), memory, sizeof (memory)));
}
