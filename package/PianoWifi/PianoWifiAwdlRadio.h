// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included once by PianoWifi.cpp. Like gNetLock, the published control locks live for the boot.
// No pointer to a pass's engine, DMA or Link crosses the kext boundary.
#pragma once

namespace {
struct AwdlControl {
  IOLock *lock, *calls;
  pw_awdl_events sink;
  AwdlSettings settings;
  AwdlAction action;
  pw_awdl_status status;
  char cc[3];
  bool live, quiescing;
};
AwdlControl *gAwdlControl;

void awdlInit()
{
  void *storage = IOMallocZero(sizeof(AwdlControl));
  if (!storage) return;
  auto *c = ::new (storage) AwdlControl();
  c->lock = IOLockAlloc();
  c->calls = IOLockAlloc();
  if (!c->lock || !c->calls) {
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
  auto *c = __atomic_load_n(&gAwdlControl, __ATOMIC_ACQUIRE);
  if (!c) return;
  // No controller/callback lock held here. Only the ladder can stop a scan or change the HTT rings.
  IOLockLock(c->lock);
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
    return c.settings.configure(enable, mode, mac);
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
  pw_awdl_status snapshot;
  uint64_t windowStart, lastFrame;
  uint32_t frames, previous;
  bool busy;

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

void awdlBegin()
{
  if (!gAwdlControl || !gL8.on || gLink.httEndpoint <= 0) return;
  void *storage = IOMallocZero(sizeof(AwdlPass));
  if (!storage) return;
  auto *pass = ::new (storage) AwdlPass();
  const AwdlTransport io = {nullptr,
    [](void *, const uint8_t *p, uint32_t n) { return linkSendWmi(gLink, p, n); },
    [](void *, const uint8_t *p, uint32_t n) { return linkSendHtt(gLink, p, n); }};
  if (!pass->engine.begin(io, gLink.vdevMac, linkdetail::chainCountOf(gLink.caps.rfChains), gArena)) {
    IOFree(pass, sizeof *pass);
    note("AWDL: no discovery engine for this radio pass");
    return;
  }
  gTransport->htt.moOwned = true;
  gAwdlPass = pass;
}

bool awdlEvent(uint32_t id, const uint8_t *p, uint32_t n)
{
  return gAwdlPass && gAwdlPass->engine.event(id, p, n, nowUs());
}

__attribute__((noinline)) void awdlPollMo(AwdlEngine &a, bool active)
{
  dpPollAwdlMo(gDp, gChipIo, a.mo, active && a.ready(), a.roc.target_freq_mhz, nowUs(),
               [&](const uint8_t *p, uint32_t n, bool raw, int8_t rssi, uint32_t freq, uint64_t us) {
                 return a.receive(p, n, raw, rssi, freq, us);
               });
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

  awdlPollMo(a, run);
  if (run) {
    a.drain(sink);
    a.turn(sta, gLink.chanList, nowUs(), gLink.options.settleMs);
  } else a.shutdown(nowMs());

  auto &st = pass.snapshot;
  a.status(st, nowMs());
  IOLockLock(c.lock);
  const bool sync = st.enabled && c.status.enabled &&
                    (st.is_master != c.status.is_master || memcmp(st.master_mac, c.status.master_mac, 6));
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
  auto &a = gAwdlPass->engine;
  const uint64_t deadline = nowMs() + 45;
  while (!gChipDead && gLink.ce) {
    a.shutdown(nowMs());
    if (a.quiet() && !a.deleting) break;
    if (nowMs() >= deadline && a.quiet()) break;
    if (nowMs() >= deadline + 955 || gLink.step == kLinkStopped) {
      note("AWDL: transport stopped before quiesce, radio teardown follows");
      break;
    }
    linkPump(gLink, nowMs());
    awdlPollMo(a, false);
    IOSleep(1);
  }
  // Distinguish status-only reception from payload delivery at the RAM boot without logging any peer data.
  note("AWDL: ROC starts %u completed %u, PSF/MIF submitted %u/%u received %u/%u, MO status %u candidates %u accepted %u",
       a.roc.stats.starts, a.roc.stats.completions, a.proto.stats.tx_psf, a.proto.stats.tx_mif,
       a.proto.stats.rx_psf, a.proto.stats.rx_mif, a.mo.statusPpdus, a.mo.errActionCandidates, a.mo.errActionDelivered);
  nw_awdl_rx_hook_unbind(&a.rx);
  gTransport->htt.moOwned = false;
  awdlControl([](AwdlControl &c) {
    memset(&c.status, 0, sizeof c.status);
    awdlAcknowledge(c);
    return 0;
  });
  IOFree(gAwdlPass, sizeof *gAwdlPass);
  gAwdlPass = nullptr;
  if (gBgScan != kBgScanSent) gLink.hook = nullptr;
}
} // namespace
