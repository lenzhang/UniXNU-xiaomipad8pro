// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included once by PianoWifi.cpp: the ladder's side of AWDL. awdl0's side, the requests: PianoWifiAwdlControl.h.
#pragma once
#include "PianoWifiAwdlControl.h"

namespace {
struct AwdlPass {
  AwdlEngine engine;
  DpRxDedup en0Dedup;
  pw_awdl_status snapshot;
  uint64_t windowStart, lastFrame;
  uint32_t frames, previous, lastPeerEvents;
  bool busy, en0DedupWasActive;

  bool dedupActive(uint64_t now)
  {
    if (engine.en0DedupActive(now)) {
      en0DedupWasActive = true;
      return true;
    }
    if (en0DedupWasActive) {
      en0Dedup.reset();
      en0DedupWasActive = false;
    }
    return false;
  }

  void traffic(nw_sta_coex_state &sta, uint64_t now)
  {
    const uint32_t total = gDp.st.rxFrames + gDp.st.txFrames;
    if (total != previous) lastFrame = now;
    previous = total;
    if (now - windowStart >= 250) {
      busy = total - frames >= 500;
      frames = total;
      windowStart = now;
    }
    sta.sta_active = sta.connected && now - lastFrame < 100;
    sta.bulk_throughput = sta.connected && (busy || total - frames >= 500);
  }
};
AwdlPass *gAwdlPass; // ladder only

inline DpRxDedup *awdlEn0Dedup(uint64_t now)
{
  return gAwdlPass && gAwdlPass->dedupActive(now) ? &gAwdlPass->en0Dedup : nullptr;
}

void awdlBegin()
{
  if (!gAwdlControl || !gL8.on || gLink.httEndpoint <= 0) return;
  void *storage = IOMallocZero(sizeof(AwdlPass));
  if (!storage) return;
  auto *pass = ::new (storage) AwdlPass();
  const uint8_t offchanSvc = wmiOffchanDataTxServices(gLink.caps, gLink.services);
  const AwdlTransport io = {nullptr,
    [](void *, const uint8_t *p, uint32_t n) { return linkSendWmi(gLink, p, n); },
    [](void *, const uint8_t *p, uint32_t n) { return linkSendHtt(gLink, p, n); },
    [](void *, bool active) { __atomic_store_n(&piano_wcn_wifi_ch6_coex, active ? 1u : 0u, __ATOMIC_RELEASE); }};
  if (!pass->engine.begin(io, gLink.vdevMac, linkdetail::chainCountOf(gLink.caps.rfChains), gArena, offchanSvc)) {
    IOFree(pass, sizeof *pass);
    note("AWDL: no discovery/data engine for this radio pass");
    return;
  }
  note("AWDL: service-available=%u offchan-svc=%#x (bit123=%u bit144=%u) ext=%08x %08x %08x %08x",
       gLink.services.seen ? 1u : 0u, unsigned(offchanSvc),
       (offchanSvc & kWmiOffchanSvcTxWmi) ? 1u : 0u, (offchanSvc & kWmiOffchanSvcDataTid) ? 1u : 0u,
       gLink.services.extBitmap[0], gLink.services.extBitmap[1], gLink.services.extBitmap[2], gLink.services.extBitmap[3]);
  gTransport->htt.moOwned = true;
  gAwdlPass = pass;
}

bool awdlEvent(uint32_t id, const uint8_t *p, uint32_t n)
{
  return gAwdlPass && gAwdlPass->engine.event(id, p, n, nowUs());
}

__attribute__((noinline)) void awdlPollMo(AwdlPass &pass, bool active, bool radioEnabled, const pw_awdl_events &sink)
{
  auto &a = pass.engine;
  const uint64_t us = nowUs();
  const uint64_t ms = us / 1000;
  const DpRxAssociation en0{gSta.bssid, gSta.env.ownMac, gSta.peerId, gSta.peerMapped};
  const bool reinject = radioEnabled && a.en0ReinjectActive(ms, gL8.live && staLinkLive(gSta));
  DpRxDedup *const dedup = pass.dedupActive(ms) ? &pass.en0Dedup : nullptr;
  bool reinjectedNow = false;
  dpPollAwdlMo(gDp, gChipIo, a.mo, active && a.ready(), reinject ? &en0 : nullptr, a.roc.target_freq_mhz, us, dedup,
               [&](const uint8_t *p, uint32_t n, bool raw, int8_t rssi, uint32_t freq, uint64_t ts) {
                 return a.receive(p, n, raw, rssi, freq, ts);
               },
               [&](const uint8_t *p, uint32_t n, bool raw, int8_t, uint32_t, uint64_t ts) {
                 return a.receiveData(p, n, raw, ts, sink);
               },
               [&](uint32_t kind, const uint8_t *frame, uint32_t length) {
                 reinjectedNow = true;
                 level8Deliver(kind, frame, length, ms);
               });
  if (reinjectedNow || gRxPool.retiredCount) {
    rxFlushLoans();
    level8FinishRxBatch();
  }
}

void awdlAcknowledge(AwdlControl &c)
{
  c.live = false;
  if (c.quiescing) {
    c.quiescing = false;
    IOLockWakeup(c.lock, &c.quiescing, false);
  }
}

// Never enter awdl0 with the settings lock held. The call lock nests outside both
// the settings lock and awdl0's lock, and is never taken by an ioctl.
__attribute__((noinline)) void awdlTurn(bool safe, bool connected, bool stopping = false)
{
  if (!gAwdlPass) return;
  auto &pass = *gAwdlPass;
  auto &a = pass.engine;
  auto &c = *gAwdlControl;
  nw_sta_coex_state sta = {};
  sta.scanning = gBgScan == kBgScanSent;
  sta.authenticating = !safe || gConnMonitor.probing() || !gL8.selectionSent;
  sta.connected = connected;
  sta.home_freq_mhz = connected ? gSta.choice.freq : 0;
  pass.traffic(sta, nowMs());

  IOLockLock(c.calls);
  IOLockLock(c.lock);
  if (gLink.reg.seen) memcpy(c.cc, gLink.reg.alpha2, 3);
  // Sample the PM generation while holding the same lock as the quiesce waiter, before marking live.
  sta.radio_enabled = !stopping && scanPowerAvailable();
  sta.sleeping = !sta.radio_enabled;
  const bool run = c.settings.enabled && !c.quiescing && sta.radio_enabled;
  c.setTxLive(run);
  if (run) {
    c.live = true;
    if (c.settings.dirty || !a.proto.enabled) a.apply(c.settings, c.cc, nowMs());
    else nw_awdl_proto_set_country(&a.proto, c.cc);
    if (c.action.bytes && !a.action.bytes) {
      a.action = c.action;
      c.action.bytes = 0;
    }
  }
  const pw_awdl_events sink = c.sink;
  IOLockUnlock(c.lock);

  awdlPollMo(pass, run, sta.radio_enabled, sink);
  if (run) {
    a.drain(sink);
    // Serialize the final handoff and WMI submissions with BSD disable. No
    // callbacks into awdl0 under this mutex. Hold the spin lock for one copy.
    IOLockLock(c.lock);
    for (;;) {
      IOSimpleLockLock(c.txLock);
      if (c.tx.flush) a.dropData();   // awdl0 went down in between: its frames that wait for another try go too
      const bool moved = c.tx.moveOne(a.dataQueue, nowMs());
      IOSimpleLockUnlock(c.txLock);
      if (!moved) break;
      const auto &item = a.dataQueue.at(a.dataQueue.count - 1);
      a.noteTx(item.eth, item.len, item.queuedMs);
    }
    if (c.settings.enabled && !c.quiescing)
      a.turn(sta, gLink.chanList, nowUs(), gLink.options.settleMs);
    IOLockUnlock(c.lock);
  } else a.shutdown(nowMs());

  auto &st = pass.snapshot;
  a.status(st, nowMs());
  const uint32_t peerEvents = a.proto.stats.peers_added + a.proto.stats.peers_expired;
  IOLockLock(c.lock);
  const bool sync = st.enabled != c.status.enabled || st.is_master != c.status.is_master ||
                    memcmp(st.master_mac, c.status.master_mac, 6) != 0 || st.peer_count != c.status.peer_count ||
                    peerEvents != pass.lastPeerEvents;
  pass.lastPeerEvents = peerEvents;
  const uint32_t peers = c.status.peer_count;
  const bool seq = st.enabled && memcmp(st.chanseq, c.status.chanseq, sizeof st.chanseq);
  c.status = st;
  if (!run && a.quiet()) awdlAcknowledge(c);
  IOLockUnlock(c.lock);
  // Discovery and data apart, without a peer's address: once when somebody is there, once when nobody is left.
  if (peers != st.peer_count && (!peers || !st.peer_count))
    note("AWDL: %u peers, Data tx %u (acked %u failed %u retries %u) rx %u (A-MSDU %u dropped %u)", st.peer_count, st.tx_data,
         st.tx_data_acked, st.tx_data_failed, st.tx_data_retries, st.rx_data, a.rxAmsduMsdus, st.rx_dropped);
  if (sync && sink.state_changed) sink.state_changed(sink.ctx, &st);
  if (seq && sink.chanseq_changed) sink.chanseq_changed(sink.ctx);
  IOLockUnlock(c.calls);
}

uint32_t awdlWait(uint32_t ms)
{
  return gAwdlPass ? gAwdlPass->engine.waitMs(ms, nowUs()) : ms;
}

bool awdlYield(nw_roc_end_reason why)
{
  return !gAwdlPass || gAwdlPass->engine.preempt(why, nowMs());
}

// Before disabling CE, finish pending filter restores and the secondary vdev delete while the hook still owns events.
__attribute__((noinline)) void awdlEnd()
{
  if (!gAwdlPass) return;
  awdlControl([](AwdlControl &c) { c.setTxLive(false); return 0; });
  auto &a = gAwdlPass->engine;
  const uint64_t deadline = nowMs() + 45;
  while (!gChipDead && gLink.ce) {
    const uint32_t seen = gMsixWake.now();
    a.shutdown(nowMs());
    if (a.quiet() && !a.deleting) break;
    if (nowMs() >= deadline && a.quiet()) break;
    if (nowMs() >= deadline + 955 || gLink.step == kLinkStopped) {
      note("AWDL: transport stopped before quiesce, radio teardown follows");
      break;
    }
    linkPump(gLink, nowMs());
    const pw_awdl_events noSink = {};
    awdlPollMo(*gAwdlPass, false, false, noSink);
    linkSleep(seen);
  }
  __atomic_store_n(&piano_wcn_wifi_ch6_coex, 0u, __ATOMIC_RELEASE);
  // Distinguish status-only reception from payload delivery at the RAM boot without logging any peer data.
  note("AWDL: ROC starts %u completed %u, PSF/MIF tx %u/%u rx %u/%u, Data tx %u (offchan %u fallback %u compl %u "
       "acked %u failed %u retries %u) rx %u (dedup %u A-MSDU %u), "
       "MO status %u act %u/%u data %u/%u en0-reinj %u en0-dedup %u",
       a.roc.stats.starts, a.roc.stats.completions, a.proto.stats.tx_psf, a.proto.stats.tx_mif,
       a.proto.stats.rx_psf, a.proto.stats.rx_mif, a.proto.stats.tx_data, a.txOffchanData, a.txOffchanFallback,
       a.txOffchanCompletions, a.txDataAcked, a.txDataFailed, a.txDataRetries, a.proto.stats.rx_data, a.rxDataDedup,
       a.rxAmsduMsdus, a.mo.statusPpdus,
       a.mo.errActionCandidates, a.mo.errActionDelivered, a.mo.errDataCandidates, a.mo.errDataDelivered,
       a.mo.errEn0Reinjected, a.mo.errEn0DedupDropped);
  nw_awdl_rx_hook_unbind(&a.rx);
  gTransport->htt.moOwned = false;
  // A dead transport may skip the normal final turn. Publish the withdrawal
  // through the same callback barrier, without holding the settings lock.
  auto &c = *gAwdlControl;
  IOLockLock(c.calls);
  IOLockLock(c.lock);
  const pw_awdl_events sink = c.sink;
  auto &st = gAwdlPass->snapshot;
  memset(&st, 0, sizeof st);
  c.status = st;
  awdlAcknowledge(c);
  IOLockUnlock(c.lock);
  if (sink.state_changed) sink.state_changed(sink.ctx, &st);
  IOLockUnlock(c.calls);
  IOFree(gAwdlPass, sizeof *gAwdlPass);
  gAwdlPass = nullptr;
  if (gBgScan != kBgScanSent) gLink.hook = nullptr;
}
} // namespace
