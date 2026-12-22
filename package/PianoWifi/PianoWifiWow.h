// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by PianoWifi.cpp on the ladder's side of the power contract.

struct WowTransition {
  uint32_t sleep, generation;
  uint64_t suspendBy;
  uint16_t seq;
  uint64_t saQueryPn;
  uint32_t irqMask = 0, keys = 0;
  bool keepalive = false, keyTraffic = false, peerData = false;
};

WowTransition gWowTransition;
uint8_t gWowCommand[48];       // one ladder, reused across the bounded CE sends
uint64_t gWowStepMs[uint32_t(WowStep::Count)];

bool wowTerminal()
{
  return __atomic_load_n(&gRadioStopped, __ATOMIC_ACQUIRE);
}

bool wowStationLive(uint32_t generation)
{
  const uint32_t user = gUserControl.read();
  const auto request = joinRequest();
  return gL8.live && gSta.authorized && gSta.vdevUp && staLinkLive(gSta) &&
         gUserControl.allowed(user) && (!request.nativeOwner || request.generation == generation);
}

bool wowKeys(WowTransition &t, bool afterSleep)
{
  IOLockLock(gPortLock);
  const bool usable = !gPortLeaveWanted && !gL8.keyUnconfirmed && !gKeys.inFlight &&
      !gKeys.pairwiseWaiting && !gKeys.groupWaiting && !gKeys.igtkWaiting &&
      (!gSta.rsn || (gKeys.pairwiseDone && gKeys.groupDone && (!stadetail::staPmfActive(gSta) || gSta.pmf.have))) &&
      (!afterSleep || t.keys == gKeys.installed);
  if (!afterSleep) t.keys = gKeys.installed;
  IOLockUnlock(gPortLock);
  return usable && !t.keyTraffic;
}

void wowRecord(IOService *owner, WowStep why, uint32_t sleep)
{
  const bool retained = why == WowStep::Count;
  const uint32_t byReason = retained ? ++gWowRetained : ++gWowColdByReason[uint32_t(why)];
  if (!retained) ++gWowCold;
  owner->setProperty("piano-wifi-wow-retained", gWowRetained, 32);
  owner->setProperty("piano-wifi-wow-cold", gWowCold, 32);
  char result[104];
  snprintf(result, sizeof result, "sleep=%u result=%s reason=%s count_for_reason=%u",
           sleep, retained ? "retained" : "cold", wowStepName(why), byReason);
  owner->setProperty("piano-wifi-wow-last", result);
  note("WoW %s retained_total=%u cold_total=%u", result, gWowRetained, gWowCold);
}

bool wowWaitMhi(uint32_t wanted, uint64_t until, bool acceptM1 = false)
{
  do {
    const auto h = mhiHealth(gMhiIo, gBoot.bhi);
    if (h.dead() || wowTerminal()) return false;
    if (!h.gone && (h.state == wanted || (acceptM1 && h.state == kStateM1))) return true;
    IOSleep(1);
  } while (nowMs() < until);
  return false;
}

bool wowTransportAlive()
{
  const auto h = mhiHealth(gMhiIo, gBoot.bhi);
  return !h.gone && !h.dead() && !wowTerminal() && gLink.step == kLinkHandOff;
}

template <class Turn>
bool wowWait(uint64_t until, Turn turn)
{
  while (nowMs() < until) {
    if (!wowTransportAlive()) return false;
    const int result = turn();
    if (result != 0) return result > 0;
    IOSleep(1);
  }
  return false;
}

bool wowSend(const uint8_t *command, uint32_t bytes, uint64_t until)
{
  return wowWait(until, [&] {
    const int rc = linkSendWmi(gLink, command, bytes);
    if (!rc) linkPump(gLink, nowMs());
    return rc;
  });
}

bool wowConfigure(const WowTransition &t, bool arm, uint64_t until)
{
  auto &command = gWowCommand;
  const auto vdev = gSta.options.vdevId;
  for (const auto bit : kWowWakeBits)
    if (!wowSend(command, wowWakeEvent(command, sizeof command, vdev, bit, arm), until)) return false;
  if (t.keepalive && !wowSend(command, wowKeepalive(command, sizeof command, vdev, arm), until)) return false;
  return wowWait(until, [] {
    linkPump(gLink, nowMs());
    return ceIdle(*gLink.ce) ? 1 : 0;
  });
}

bool wowSuspendFirmware(uint64_t until)
{
  auto &command = gWowCommand;
  const uint32_t bytes = wowEnable(command, sizeof command);
  for (unsigned attempt = 0; attempt < 10 && nowMs() < until; ++attempt) {
    gLink.wow.suspend = WowReply::Waiting;
    if (!wowSend(command, bytes, until) || !wowWait(until, [] {
          linkPump(gLink, nowMs());
          return gLink.wow.suspend != WowReply::Waiting && ceIdle(*gLink.ce) ? 1 : 0;
        })) return false;
    if (gLink.wow.suspend == WowReply::Complete) return true;
    note("WoW HTC suspend NACK attempt=%u", attempt + 1);
    if (nowMs() + 200 >= until) break;
    IOSleep(200);
  }
  return false;
}

bool wowMsiMask(WowTransition &t, bool mask)
{
  if (!gMsixLine.up) return true;
  const uintptr_t base = gWin[kWinDbi].va;
  if (!base) return false;
  const auto maskReg = base + kMsiRxIntrMask(kMsixCtrlCount - 1);
  const auto status = base + kMsiRxIntrStatus(kMsixCtrlCount - 1);
  if (mask) {
    t.irqMask = rd32(maskReg);
    __atomic_store_n(&gWowIrqMasked, 1u, __ATOMIC_RELEASE);
    wr32(maskReg, kMsixRxEnableWord);
  }
  // Ring completions survive a receiver clear. The ladder polls the first
  // CE and DP completions after M0.
  wr32(status, kMsixRxEnableWord);
  dsb();
  if (!mask) {
    __atomic_store_n(&gWowIrqMasked, 0u, __ATOMIC_RELEASE);
    wr32(maskReg, t.irqMask);
    dsb();
  }
  return rd32(maskReg) == (mask ? kMsixRxEnableWord : t.irqMask);
}

void wowPollDp(WowTransition &t)
{
  dpPoll(gDp, gChipIo, [&](uint32_t kind, const uint8_t *frame, uint32_t len) {
    if (kind == kDpRxEapol && len >= 14 && memcmp(frame + 6, gSta.bssid, 6) == 0)
      t.keyTraffic = true;
  }, [&](const uint8_t *transmitter, uint16_t peer, const uint8_t *, uint32_t) {
    t.peerData |= transmitter ? memcmp(transmitter, gSta.bssid, 6) == 0 : gSta.peerMapped && peer == gSta.peerId;
  }, &gMsix);
  // Finish published replacement pages and retire old mappings before the
  // transition. Previously handed-up loans already belong to the stack.
  rxFlushLoans(true);
}

bool wowMhiTxIdle()
{
  if (!gIpcrPlanned) return true;
  if (gIpcr.cmdPending) return false;
  for (const auto &b : gIpcr.tx)
    if (b.busy) return false;
  return true;
}

__attribute__((noinline)) bool wowQuiesceScan(uint64_t until)
{
  if (gReg11d && gReg11d->scan) {
    WmiWriter w;
    auto &command = gWowCommand;
    const auto bytes = wmiBuild11dScanStop(w, command, sizeof command, gSta.options.vdevId);
    if (!wowSend(command, bytes, until)) return false;
  }
  if (gReg11d) gReg11d->association(false);
  return wowWait(until, [] {
    const uint64_t now = nowMs();
    cancelBgScan(now);
    linkPump(gLink, now);
    if (gArgs.awdl) awdlTurn(false, false, true);
    const bool scanIdle = gBgScan != kBgScanSent || gBgScanFlight.done;
    return scanIdle && (!gAwdlPass || (gAwdlPass->engine.quiet() && !gAwdlPass->engine.deleting)) ? 1 : 0;
  });
}

__attribute__((noinline)) bool wowDrain(WowTransition &t, uint64_t until)
{
  // Synchronize with a producer that passed its admission check before
  // kOff. Park the software queue and revoke its pull reservation.
  IOLockLock(gNetLock);
  IOLockLock(gTxLock);
  NetQueue &q = gTransport->txQueue;
  netQueueRelease(q, q.reservation);
  q.kickDue = false;
  for (uint32_t i = q.tail; i != q.head; i = (i + 1) % kNetQueueSlots)
    t.keyTraffic |= q.slot[i].eapol;
  IOLockUnlock(gTxLock);
  IOLockUnlock(gNetLock);
  dpPublishTx(gDp, gChipIo);
  if (gDp.rx) httRefillFlush(*gDp.rx);
  return wowWait(until, [&] {
    const uint64_t now = nowMs();
    linkPump(gLink, now);
    if (!wowStationLive(t.generation) || t.keyTraffic) return -1;
    baTurn(now, false);
    saQueryTurn(now, false);
    wowPollDp(t);
    if (gIpcrPlanned && !wowMhiTxIdle()) {
      bool fatal = false;
      pump(fatal);
      if (fatal) return -1;
    }
    return ceIdle(*gLink.ce) && dpTxIdle(gDp) && !gRxPool.retiredCount && !gPacketSyncFailed &&
           wowMhiTxIdle() && !pollBaBusy() && !gSta.saq.pending ? 1 : 0;
  });
}

__attribute__((noinline)) bool wowSendDataProbe()
{
  ConnProbeTarget target;
  IOLockLock(gNetCallLock);
  const uint32_t ifindex = gNetAttached && gNetClient.ifindex ? gNetClient.ifindex(gNetClient.ctx) : 0;
  IOLockUnlock(gNetCallLock);
  return piano_wifi_probe_route(ifindex, target.source, target.gateway) && target.arp() && connSendArp(target);
}

__attribute__((noinline)) bool wowValidate(WowTransition &t, uint64_t until)
{
  if (!wowStationLive(t.generation) || gSta.seq != t.seq || gSta.saq.txPn != t.saQueryPn) return false;
  // Use the existing directed AP liveness probe and the matched completion.
  // An idle station owes no unsolicited RX packet after wake.
  t.peerData = false;
  const uint64_t dataGrace = wowSendDataProbe() ? nowMs() + 35 : 0;
  bool acked = false;
  uint32_t attempts = 0;
  const bool alive = wowWait(until, [&] {
    if (!wowStationLive(t.generation) || t.keyTraffic) return -1;
    if (!gWowProbe && !acked && attempts < 2) {
      gWowProbe = connSendApProbe(false);
      if (gWowProbe) ++attempts;
    }
    linkPump(gLink, nowMs());
    wowPollDp(t);
    if (gWowProbeDone) {
      acked = gWowProbeStatus == kWmiMgmtTxStatusOk;
      gWowProbe = 0;
      gWowProbeDone = false;
    }
    // Give the AP a chance to report class-3 loss after a data probe.
    // Restoring a TCP-only, IPv6-only or idle link requires no ARP reply.
    return dpTxIdle(gDp) && (t.peerData || (acked && nowMs() >= dataGrace)) ? 1 : 0;
  });
  gWowProbe = 0;
  gWowProbeDone = false;
  return alive && wowStationLive(t.generation);
}

__attribute__((noinline)) WowStep wowRunStage(WowTransition &t, WowStep step, bool suspend)
{
  const uint64_t start = nowMs();
  const uint64_t stepBy = start + (step == WowStep::SuspendAck ? 540 : step == WowStep::Scan ? 230 : 180);
  const uint64_t until = suspend && t.suspendBy < stepBy ? t.suspendBy : stepBy;
  WowStep failure = wowTerminal() ? WowStep::Stopped : start >= until ? WowStep::SleepDeadline : step;
  if (failure == step) {
    bool ok = false;
    switch (step) {
    case WowStep::MhiReady:
      ok = mhiDevWake(gMhiIo, gMhiRegLen, true) && wowWaitMhi(kStateM0, until, true);
      break;
    case WowStep::Scan:
      ok = wowQuiesceScan(until);
      break;
    case WowStep::Drain:
      ok = wowDrain(t, until);
      if (!wowKeys(t, false)) { failure = WowStep::Keys; ok = false; }
      if (!wowStationLive(t.generation)) { failure = WowStep::AccessPoint; ok = false; }
      t.seq = gSta.seq;
      t.saQueryPn = gSta.saq.txPn;
      break;
    case WowStep::Arm:
      ok = wowConfigure(t, true, until);
      break;
    case WowStep::SuspendAck:
      ok = wowSuspendFirmware(until);
      if (!ok && gLink.wow.suspend == WowReply::Nack) failure = WowStep::FirmwareRefused;
      if (!wowStationLive(t.generation)) { failure = WowStep::AccessPoint; ok = false; }
      break;
    case WowStep::InterruptMask:
      ok = wowMsiMask(t, true);
      break;
    case WowStep::M3:
      if (wowWaitMhi(kStateM0, until, true) && mhiDevWake(gMhiIo, gMhiRegLen, false))
        ok = mhiPowerTransition(gMhiIo, gBoot.bhi, kStateM0, kStateM3, true) && wowWaitMhi(kStateM3, until);
      break;
    case WowStep::DdrDrop:
      // M3 has stopped device access to DDR. A failed release may leave the
      // vote in place. Restore an affirmative floor before allowing DMA.
      if (gDdrFloor.pending && pcieDdrFloor(0) != kIOReturnSuccess) note("WoW DDR floor release unconfirmed");
      ok = true;
      break;
    case WowStep::DdrRestore:
      do {
        ok = !gArgs.ddrFloorKbps || pcieDdrFloor(gArgs.ddrFloorKbps) == kIOReturnSuccess;
        if (!ok) IOSleep(5);
      } while (!ok && !wowTerminal() && nowMs() < until);
      break;
    case WowStep::M0: {
      if (!mhiPowerTransition(gMhiIo, gBoot.bhi, kStateM3, kStateM0)) break;
      do {
        const auto h = mhiHealth(gMhiIo, gBoot.bhi);
        if (h.dead() || wowTerminal()) break;
        if (!h.gone && (h.state == kStateM0 || h.state == kStateM2)) {
          ok = mhiDevWake(gMhiIo, gMhiRegLen, true) && wowWaitMhi(kStateM0, until);
          break;
        }
        IOSleep(1);
      } while (nowMs() < until);
      if (ok && gIpcrPlanned) {
        ipcrRingAll(gIpcr, gContexts, gMhiIo);
        ipcrPoll(gIpcr, gContexts, gMhiIo,
                 [](uint32_t kind, uint32_t, uint32_t, uint32_t length, uint8_t *data) {
          if (kind == kIpcrPacket && qcom_qrtr_receive(&gRouter, data, length)) ++gQrtrUnrouted;
        });
        ipcrPostRx(gIpcr, gMhiIo);
      }
      break;
    }
    case WowStep::InterruptRestore:
      ok = wowMsiMask(t, false);
      break;
    case WowStep::HostWake: {
      auto &command = gWowCommand;
      gLink.wow.waitingForWake = true;
      ok = wowSend(command, wowHostWake(command, sizeof command), until) && wowWait(until, [] {
        linkPump(gLink, nowMs());
        return gLink.wow.woke ? 1 : 0;
      });
      if (ok && gLink.wow.reason == kWowWakePageFault) ok = false;
      if (ok && wowWakeLostLink(gLink.wow.reason)) { failure = WowStep::AccessPoint; ok = false; }
      if (ok && wowWakeNeedsKeys(gLink.wow.reason)) { failure = WowStep::Keys; ok = false; }
      break;
    }
    case WowStep::Cleanup:
      ok = wowConfigure(t, false, until);
      break;
    case WowStep::Validate:
      if (!wowKeys(t, true)) { failure = WowStep::Keys; break; }
      ok = wowValidate(t, until);
      if (!wowKeys(t, true)) { failure = WowStep::Keys; ok = false; }
      if (!wowStationLive(t.generation)) { failure = WowStep::AccessPoint; ok = false; }
      if (ok && !gArgs.wake) ok = mhiDevWake(gMhiIo, gMhiRegLen, false);
      break;
    default:
      break;
    }
    if (ok) failure = WowStep::Count;
  }
  const uint64_t elapsed = nowMs() - start;
  const uint64_t total = (gWowStepMs[uint32_t(step)] += elapsed);
  note("WoW phase sleep=%u step=%s ms=%llu total_ms=%llu result=%s", t.sleep, wowStepName(step),
       (unsigned long long)elapsed, (unsigned long long)total, failure == WowStep::Count ? "ok" : wowStepName(failure));
  return failure;
}

__attribute__((noinline)) bool wowSleep(IOService *owner, uint32_t generation)
{
  gWowColdReason = WowStep::Admission;
  if (!wowStationLive(generation)) return false;
  if (!gDp.programmed) { gWowColdReason = WowStep::NoDatapath; return false; }
  if (!wmiServiceBit(gLink.caps, gLink.services, kWowService)) { gWowColdReason = WowStep::NoService; return false; }

  IOLockLock(gScanLock);
  auto &t = gWowTransition;
  t = {__atomic_load_n(&gSleeps, __ATOMIC_RELAXED), generation, gSleepRequestedAt + 1050, gSta.seq, gSta.saq.txPn};
  IOLockUnlock(gScanLock);
  if (!wowKeys(t, false)) {
    gWowColdReason = WowStep::Keys;
    return false;
  }
  t.keepalive = wmiServiceBit(gLink.caps, gLink.services, kWowKeepaliveService);
  gLink.wow = {};
  gWowResetRequired = true;
  gConnMonitor.setActive(false, nowMs());
  gWowColdReason = wowRun(kWowSuspendSteps, [&](WowStep step) { return wowRunStage(t, step, true); });
  if (gWowColdReason != WowStep::Count) return false;
  for (;;) {
    const uint32_t seen = gRestartWake.now();
    IOLockLock(gScanLock);
    t.sleep = __atomic_load_n(&gSleeps, __ATOMIC_RELAXED);
    __atomic_store_n(&gSleepReadyFor, t.sleep, __ATOMIC_RELEASE);
    const bool awake = __atomic_load_n(&gWakes, __ATOMIC_RELAXED) == t.sleep;
    IOLockUnlock(gScanLock);
    if (wowTerminal()) { gWowColdReason = WowStep::Stopped; return false; }
    if (awake) break;
    gRestartWake.wait(seen);
  }
  gWowColdReason = wowRun(kWowResumeSteps, [&](WowStep step) { return wowRunStage(t, step, false); });
  note("WoW firmware wake sleep=%u reason=%#x result=%s", t.sleep, gLink.wow.reason, wowStepName(gWowColdReason));
  if (gWowColdReason != WowStep::Count) return false;
  gWowResetRequired = false;
  gBgScan = kBgScanOver;
  gBgScanNext = nowMs() + 10000;
  gBgScanSendBy = 0;
  nameScanEnd(gNameScan);
  gBgScanRecovery.reset();
  // Open en0 only after the firmware and station checks. A second kOff
  // arriving here still leaves admission closed for its newer generation.
  __atomic_store_n(&gScanWake, t.sleep, __ATOMIC_RELEASE);
  __atomic_store_n(&gSleepHandled, t.sleep, __ATOMIC_RELEASE);
  netTellLink(true);
  netTellSent();
  wowRecord(owner, WowStep::Count, t.sleep);
  gWowColdReason = WowStep::Admission;
  return true;
}
