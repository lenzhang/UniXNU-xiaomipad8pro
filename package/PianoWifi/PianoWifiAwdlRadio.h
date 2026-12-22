// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included once by PianoWifi.cpp. Like gNetLock, the published control locks live for the boot.
// No pointer to a pass's engine, DMA or Link crosses the kext boundary.
#pragma once

namespace {
struct AwdlControl {
  IOLock *lock, *calls;
  IOSimpleLock *txLock; // leaf, also taken from direct network output
  pw_awdl_events sink;
  AwdlSettings settings;
  AwdlAction action;
  AwdlTxStage tx;
  pw_awdl_status status;
  char cc[3];
  bool live, quiescing;

  void setTxLive(bool livePass)
  {
    IOSimpleLockLock(txLock);
    tx.update(tx.up, livePass);
    IOSimpleLockUnlock(txLock);
  }
};
AwdlControl *gAwdlControl;

void awdlInit()
{
  void *storage = IOMallocZero(sizeof(AwdlControl));
  if (!storage) return;
  auto *c = ::new (storage) AwdlControl();
  c->lock = IOLockAlloc();
  c->calls = IOLockAlloc();
  c->txLock = IOSimpleLockAlloc();
  if (!c->lock || !c->calls || !c->txLock) {
    if (c->txLock) IOSimpleLockFree(c->txLock);
    if (c->lock) IOLockFree(c->lock);
    if (c->calls) IOLockFree(c->calls);
    IOFree(c, sizeof *c);
    return;
  }
  memcpy(c->cc, "XX", 3);
  __atomic_store_n(&gAwdlControl, c, __ATOMIC_RELEASE);
}

template<class Fn>
int awdlControl(Fn fn)
{
  auto *c = __atomic_load_n(&gAwdlControl, __ATOMIC_ACQUIRE);
  if (!c) return -1;
  IOLockLock(c->lock);
  const int result = fn(*c);
  IOLockUnlock(c->lock);
  return result;
}
} // namespace

extern "C" int piano_wifi_awdl_attach(const pw_awdl_events *ev)
{
  if (!ev || !ev->ctx) return -1;
  return awdlControl([&](AwdlControl &c) {
    if (c.sink.ctx || c.quiescing) return -1;
    c.sink = *ev;
    return 0;
  });
}

extern "C" void piano_wifi_awdl_wake_worker()
{
  if (gArgs.awdl) gMsixWake.kick();
}

extern "C" void piano_wifi_awdl_sleep_quiesce()
{
  // Release BT 2.4 GHz channel-6 coexistence immediately on sleep quiesce (REA §2.3).
  __atomic_store_n(&piano_wcn_wifi_ch6_coex, 0u, __ATOMIC_RELEASE);
  auto *c = __atomic_load_n(&gAwdlControl, __ATOMIC_ACQUIRE);
  if (!c) return;
  // No controller/callback lock held here. Only the ladder can stop a scan or change the HTT rings.
  IOLockLock(c->lock);
  c->setTxLive(false);
  if (c->live) {
    c->quiescing = true;
    gMsixWake.kick();
    uint64_t deadline;
    clock_interval_to_deadline(45, kMillisecondScale, &deadline);
    while (c->quiescing && mach_absolute_time() < deadline)
      IOLockSleepDeadline(c->lock, &c->quiescing, deadline, THREAD_UNINT);
  }
  const bool pending = c->quiescing;
  IOLockUnlock(c->lock);
  if (pending) note("AWDL: quiesce still pending after 45 ms");
}

extern "C" void piano_wifi_awdl_detach(void *ctx)
{
  auto *c = __atomic_load_n(&gAwdlControl, __ATOMIC_ACQUIRE);
  if (!c) return;
  IOLockLock(c->calls); // waits out every use of the old sink
  const int rc = awdlControl([&](AwdlControl &s) {
    if (ctx != s.sink.ctx) return -1;
    s.sink = {};
    if (s.live) s.quiescing = true;
    renew(s.settings);
    s.action.bytes = 0;
    IOSimpleLockLock(s.txLock);
    s.tx.update(false, false);
    IOSimpleLockUnlock(s.txLock);
    memset(&s.status, 0, sizeof s.status);
    return 0;
  });
  IOLockUnlock(c->calls);
  if (!rc) piano_wifi_awdl_sleep_quiesce();
}

extern "C" int piano_wifi_awdl_configure(int enable, uint32_t mode, const uint8_t *mac)
{
  return awdlControl([&](AwdlControl &c) {
    if (!enable) {
      c.action.bytes = 0;
      if (c.live) c.quiescing = true;
    }
    const int rc = c.settings.configure(enable, mode, mac);
    if (!rc && !c.settings.enabled) c.setTxLive(false);
    return rc;
  });
}
extern "C" int piano_wifi_awdl_set_chanseq(const uint16_t *freqs, size_t count)
{
  return awdlControl([&](AwdlControl &c) { return c.settings.setSequence(freqs, count); });
}
extern "C" int piano_wifi_awdl_set_election_params(const pw_awdl_election_params *params)
{
  const int result = awdlControl([&](AwdlControl &c) { return params ? c.settings.setElection(*params) : -1; });
  if (!result) gMsixWake.kick();
  return result;
}
extern "C" int piano_wifi_awdl_set_service_tlvs(const uint8_t *tlvs, size_t len)
{
  return awdlControl([&](AwdlControl &c) { return c.settings.setServices(tlvs, len); });
}
extern "C" int piano_wifi_awdl_tx_action(const uint8_t *dst, uint32_t freq, const uint8_t *body, size_t len)
{
  return awdlControl([&](AwdlControl &c) {
    return c.settings.enabled ? c.action.put(dst, freq, body, len) : -1;
  });
}
extern "C" void piano_wifi_awdl_interface_up(void *ctx, int up)
{
  awdlControl([&](AwdlControl &c) {
    if (ctx != c.sink.ctx) return -1;
    IOSimpleLockLock(c.txLock);
    c.tx.update(up != 0, c.tx.live);
    IOSimpleLockUnlock(c.txLock);
    return 0;
  });
  gMsixWake.kick();
}
extern "C" int piano_wifi_awdl_tx_data(mbuf_t packet, size_t len)
{
  if (!packet || len < 14 || len > NW_AWDL_MAX_ETH_FRAME) return -EINVAL;
  auto *c = __atomic_load_n(&gAwdlControl, __ATOMIC_ACQUIRE);
  if (!c) return -ENETDOWN;
  // No allocation, settings mutex or radio work on the direct push path.
  IOSimpleLockLock(c->txLock);
  int rc = -ENETDOWN;
  if (c->tx.enabled()) {
    auto copy = [&](uint8_t *out) { return mbuf_copydata(packet, 0, len, out) == 0; };
    rc = c->tx.queue.full() ? -ENOBUFS : c->tx.queue.pushCopy(len, nowMs(), copy) ? 0 : -EINVAL;
  }
  IOSimpleLockUnlock(c->txLock);
  if (!rc) gMsixWake.kick();
  return rc;
}
extern "C" void piano_wifi_awdl_status_get(pw_awdl_status *out)
{
  if (awdlControl([&](AwdlControl &c) { *out = c.status; return 0; })) memset(out, 0, sizeof *out);
}
extern "C" void piano_wifi_awdl_country_get(char cc[3])
{
  if (awdlControl([&](AwdlControl &c) { memcpy(cc, c.cc, 3); return 0; })) memcpy(cc, "XX", 3);
}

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
      const bool moved = c.tx.moveOne(a.dataQueue, nowMs());
      IOSimpleLockUnlock(c.txLock);
      if (!moved) break;
      const auto &item = a.dataQueue.at(a.dataQueue.count - 1);
      nw_awdl_proto_note_tx_eth(&a.proto, item.eth, item.len, item.queuedMs);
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
  const bool seq = st.enabled && memcmp(st.chanseq, c.status.chanseq, sizeof st.chanseq);
  c.status = st;
  if (!run && a.quiet()) awdlAcknowledge(c);
  IOLockUnlock(c.lock);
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
  while (!gChipDead && !gWowResetRequired && gLink.ce) {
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
    IOSleep(1);
  }
  __atomic_store_n(&piano_wcn_wifi_ch6_coex, 0u, __ATOMIC_RELEASE);
  // Distinguish status-only reception from payload delivery at the RAM boot without logging any peer data.
  note("AWDL: ROC starts %u completed %u, PSF/MIF tx %u/%u rx %u/%u, Data tx %u (offchan %u fallback %u compl %u) rx %u (dedup %u), "
       "MO status %u act %u/%u data %u/%u en0-reinj %u en0-dedup %u",
       a.roc.stats.starts, a.roc.stats.completions, a.proto.stats.tx_psf, a.proto.stats.tx_mif,
       a.proto.stats.rx_psf, a.proto.stats.rx_mif, a.proto.stats.tx_data, a.txOffchanData, a.txOffchanFallback,
       a.txOffchanCompletions, a.proto.stats.rx_data, a.rxDataDedup, a.mo.statusPpdus,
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
