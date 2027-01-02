// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by DpuSlices.cpp after publish() and reread(). Platform actions
// run after device power-off and before device power-on. No mapping, thread
// wake or wait for a display worker is needed to restore an unclocked link.
struct ColdRegion {
  uint64_t pa;
  uint32_t size;
  IOMemoryMap *map = nullptr;
};
ColdRegion gColdRegions[] = {
  {cold::pinCfg(cold::kPanelResetGpio), 0x1000}, {cold::pinCfg(cold::kPanelVspGpio), 0x1000},
  {cold::pinCfg(cold::kPanelVsnGpio), 0x1000}, {cold::pinCfg(kPanelIdGpio), 0x1000},
  {kGcc + 0x27000, 0x1000}, {kDispCc, 0x10000}, {kMdss, 0x98000}, {kVbif, 0x1000},
  {0x16520000, 0x10000},   // apps DRV-2, as in voteDisplayBandwidth
};
cold::Suspend gCold;

struct ColdIo {
  Sm8750RpmhIo drv{};
  uint32_t ldo = 0, mmcx = 0, nom = 0;
  PianoMmVotes votes{};

  uintptr_t va(uint64_t pa) const
  {
    for (const auto &r : gColdRegions)
      if (pa >= r.pa && pa - r.pa < r.size)
        return uintptr_t(r.map->getVirtualAddress()) + uintptr_t(pa - r.pa);
    return 0;
  }
  uint32_t rd(uint64_t pa)
  {
    const uintptr_t a = va(pa);
    return a ? rd32(a) : 0xffffffffu;
  }
  bool wr(uint64_t pa, uint32_t v, int = -1)
  {
    const uintptr_t a = va(pa);
    if (!a || !cold::storeAllowed(pa)) return false;
    wr32(a, v);
    return true;
  }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IODelay(1000 * ms); }
  uint64_t nowUs() { return ::nowUs(); }
  uintptr_t irqOff() { return uintptr_t(ml_set_interrupts_enabled(FALSE)); }
  void irqRestore(uintptr_t s) { ml_set_interrupts_enabled(boolean_t(s)); }

  bool active(uint32_t addr, uint32_t data)
  {
    const Sm8750RpmhCmd c{addr, data};
    Sm8750RpmhResult result{};
    return Sm8750RpmhWriteActive(&drv, &c, 1, 1, &result) == Sm8750RpmhOk;
  }
  bool vddio(bool on)
  {
    // qcom-rpmh-regulator.c RPMH_REGULATOR_REG_ENABLE. Leave voltage alone.
    return active(ldo + 4, on ? 1u : 0u);
  }
  bool bandwidth(unsigned hz) { return voteScanoutDdr(hz) == kIOReturnSuccess; }

  // DP owns PIANO_MM_DISPLAY on Piano. Do not overwrite its need or exempt
  // it from the holder check. ABL left the panel at NOM_L1 before the first
  // broker transaction. Keep any higher acknowledged aggregate.
  uint32_t held() const
  {
    const uint32_t sent = piano_mm_load(&votes.words[piano_mm_sent_index(PIANO_MM_MMCX)]);
    const uint32_t valid = piano_mm_load(&votes.words[PIANO_MM_SENT_VALID]);
    return (valid & (1u << PIANO_MM_MMCX)) && sent > nom ? sent : nom;
  }
  enum { kRpmhWake = 1, kRpmhSleep = 2 };   // piano_rpmh.h's states: the kernel's table only, nothing is sent
  int cached(uint32_t state, uint32_t data)
  {
    const piano_rpmh_cmd c{mmcx, data, 0};
    return piano_rpmh_write_batch(state, &c, 1);
  }
  bool mmcxSleep()
  {
    if (piano_mm_lock(&votes)) return false;
    // k27 0205 keeps MMCX up asleep, for a display that keeps its registers. This one has none left: the kernel's
    // table gets the wake value first, then zero asleep. mmcxActive takes the zero back at every wake.
    const bool taken = !piano_mm_holders(&votes, PIANO_MM_MMCX) && !cached(kRpmhWake, held()) && !cached(kRpmhSleep, 0);
    piano_mm_unlock(&votes);
    return taken;
  }
  bool mmcxActive()
  {
    if (piano_mm_lock(&votes)) return false;
    const bool kept = !cached(kRpmhSleep, UINT32_MAX);   // no sleep value: MMCX stays up asleep again
    const bool ok = kept && active(mmcx, held());
    piano_mm_unlock(&votes);
    return ok;
  }

  void reportHosts(const cold::Report &on)
  {
    if (!on.dsiChecked) return;
    note("cold #%u: DSI TPG at reset %08x/%08x, words rebuilt %u/%u, readback differences %u/%u, DCS sent %u",
         gCold.scan.seq, on.tpgFound[0], on.tpgFound[1], on.resetDiffer[0], on.resetDiffer[1],
         on.dsiDiffer[0], on.dsiDiffer[1], on.dcsSent);
    for (unsigned k = 0; k < on.diffs; ++k) {
      const auto &d = on.diff[k];
      note("cold #%u: DSI%u+%03x %08x -> %08x", gCold.scan.seq, d.link, d.off, d.was, d.now);
    }
    if (on.dcsFailed) note("cold #%u: DCS %02x %s", gCold.scan.seq, on.lastDcs, on.dcsWhy);
  }

  bool resources()
  {
    auto *db = static_cast<Sm8750CmdDb *>(IOMallocData(sizeof(Sm8750CmdDb)));
    if (!db) return false;
    IOMemoryMap *map = mapVoteRange(0x81c60000, Sm8750CmdDbBytes);
    bool ok = false;
    if (map) {
      const auto read = [](void *p, uint32_t off) { return rd32(uintptr_t(p) + off); };
      const Sm8750RpmhIo src{reinterpret_cast<void *>(map->getVirtualAddress()), read, nullptr, nullptr};
      Sm8750RpmhArc arc{};
      unsigned n = 0;
      if (!Sm8750CmdDbCopy(&src, db) && !Sm8750CmdDbVrm(db, "ldob12", &ldo) &&
          !Sm8750CmdDbArc(db, "mmcx.lvl", &arc.addr, arc.vlvl, &n)) {
        arc.present = true;
        arc.count = uint8_t(n);
        mmcx = arc.addr;
        ok = !Sm8750RpmhArcLevel(&arc, kMmcxNomL1, &nom);
      }
      map->release();
    }
    IOFreeData(db, sizeof(Sm8750CmdDb));
    if (!ok) return false;
    for (auto &r : gColdRegions) {
      r.map = mapVoteRange(r.pa, r.size);
      if (!r.map) {
        for (auto &mapped : gColdRegions) {
          if (mapped.map) mapped.map->release();
          mapped.map = nullptr;
        }
        return false;
      }
    }
    drv = {reinterpret_cast<void *>(va(0x16520000)),
           [](void *p, uint32_t off) { return rd32(uintptr_t(p) + off); },
           [](void *p, uint32_t off, uint32_t v) { wr32(uintptr_t(p) + off, v); },
           [](void *, unsigned us) { IODelay(us); }};
    static const PianoMmVotesOps lockOps{nullptr, nullptr, nullptr, nullptr,
                                         [](void *, uint32_t ms) { IODelay(1000 * ms); }, nullptr};
    votes.words = piano_mm_votes;
    votes.lock = &piano_mm_votes_owner;
    votes.tag = 0x44495350u;   // DISP, donor shared lock tag and bound
    votes.bound_ms = 100;
    votes.ops = &lockOps;
    return true;
  }
} gColdIo;

void coldInit(IOService *dpu)
{
  if (gA.level < 2 || !gA.panel || !gA.cold) return;
  if (!gColdIo.resources()) {
    note("cold: panel L12B, MMCX or register mapping unavailable");
    return;
  }
  dpu->setProperty("IOPlatformSleepAction", sleep_scanout::kPlatformActionPriority, 32);
  dpu->setProperty("IOPlatformWakeAction", sleep_scanout::kPlatformActionPriority, 32);
}

// SliceOwner excludes timing and colour writers between the platform actions.
// The flip pause was set before DCS sleep. DP cannot connect under that pause.
void coldAction(bool wake)
{
  IOLockLock(gLock);
  if (wake) {
    if (gS.owner != SliceOwner::platform) {
      IOLockUnlock(gLock);
      return;
    }
  } else {
    if (gS.owner != SliceOwner::idle || gS.panelBusy || !gAsleep || gPanelUnsafe || gTimingHeld.hz) {
      IOLockUnlock(gLock);
      return;
    }
    gS.owner = SliceOwner::platform;
  }
  IOLockUnlock(gLock);
  const unsigned hz = gHz ? gHz : modes::kInheritedModeHz;
  if (!wake) {
    auto *lock = flipTransactionLock();
    if (lock) {
      IOLockLock(lock);
      const sleep_scanout::DisplayPolicy policy{true, flipPanelPaused(), dp::dpOwnsDisplayResources(), gEnginesStopped};
      IOLockUnlock(lock);
      if (gCold.enter(gColdIo, policy, hz, gNightShiftLast.ucsc)) {
        gEnginesStopped = true;
        publish();
        note("cold #%u: %s %s, %u stores, %llu us, MMCX sleep zero %u", gCold.scan.seq, gCold.step, gCold.why,
             gCold.stores, (unsigned long long)gCold.us, unsigned(gCold.sleepVote));
        return;
      }
    }
  } else {
    const bool ok = gCold.resume(gColdIo, hz);
    gEnginesStopped = gCold.scan.stopped;
    if (!ok) gPanelUnsafe = gPanelBroken = true;
    publish();
    note("cold #%u: resume %s at %s %s, %u stores, %llu us", gCold.scan.seq, ok ? "ok" : "failed", gCold.step,
         gCold.why, gCold.stores, (unsigned long long)gCold.us);
  }
  IOLockLock(gLock);
  gS.owner = SliceOwner::idle;
  IOLockWakeup(gLock, &gS, false);
  IOLockUnlock(gLock);
}

// Only the synchronous display-on request consumes a dark restore. The
// worker replays the latest composite colour before it answers that call.
bool displayWake()
{
  if (gCold.phase == cold::Suspend::fault) return false;
  if (gCold.phase != cold::Suspend::dark) return panelWake() && (!gTimingHeld.hz || recoverTiming());
  ++gPanelWakes;
  const bool ok = !flipPresentationQuarantined() && reread("cold wake");
  if (!ok) {
    ++gPanelWakeFails;
    gPanelBroken = gPanelUnsafe = true;
    gCold.fail("bonded scanout readback failed");
  } else {
    gCold.phase = cold::Suspend::retained;
    gAsleep = false;
    if (gA.pcc) pccUpdate(true, "cold wake");
    if (gA.nightShift) gNightShiftReplay.require();
  }
  if (ok && !gA.nightShift) flipPanelEnd(false);
  publish();
  return ok;
}
