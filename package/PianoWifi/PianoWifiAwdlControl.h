// SPDX-License-Identifier: BSD-2-Clause-Patent
// awdl0's requests to the ladder's thread (PianoWifiAwdlRadio.h includes it; host test: tests/awdl_control_host.cpp). Every
// entry that leaves something for the thread kicks it after the store: with nothing to do it sleeps up to a second, and the
// engine's own short sleeps begin only with the first turn that sees the request.
// Like gNetLock, the published control locks live for the boot.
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

// A request the ladder's thread has to see: stored under the lock, then the kick. The reads use awdlControl: a status poll wakes
// nobody.
template<class Fn>
int awdlStore(Fn fn)
{
  const int result = awdlControl(fn);
  if (!result) workKick();
  return result;
}
} // namespace

// The radio has an AWDL side, so awdl0 may exist. Settled before the network interface is published.
extern "C" int piano_wifi_awdl_available()
{
  return __atomic_load_n(&gAwdlControl, __ATOMIC_ACQUIRE) != nullptr;
}

extern "C" int piano_wifi_awdl_attach(const pw_awdl_events *ev)
{
  if (!ev || !ev->ctx) return -1;
  return awdlStore([&](AwdlControl &c) {
    if (c.sink.ctx || c.quiescing) return -1;
    c.sink = *ev;
    return 0;
  });
}

extern "C" void piano_wifi_awdl_wake_worker()
{
  if (gArgs.awdl) workKick();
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
    workKick();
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
  const int rc = awdlStore([&](AwdlControl &s) {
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
  return awdlStore([&](AwdlControl &c) {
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
  return awdlStore([&](AwdlControl &c) { return c.settings.setSequence(freqs, count); });
}
extern "C" int piano_wifi_awdl_set_election_params(const pw_awdl_election_params *params)
{
  return awdlStore([&](AwdlControl &c) { return params ? c.settings.setElection(*params) : -1; });
}
extern "C" int piano_wifi_awdl_set_service_tlvs(const uint8_t *tlvs, size_t len)
{
  return awdlStore([&](AwdlControl &c) { return c.settings.setServices(tlvs, len); });
}
extern "C" int piano_wifi_awdl_tx_action(const uint8_t *dst, uint32_t freq, const uint8_t *body, size_t len)
{
  return awdlStore([&](AwdlControl &c) {
    return c.settings.enabled ? c.action.put(dst, freq, body, len) : -1;
  });
}
extern "C" void piano_wifi_awdl_interface_up(void *ctx, int up)
{
  awdlStore([&](AwdlControl &c) {
    if (ctx != c.sink.ctx) return -1;
    IOSimpleLockLock(c.txLock);
    c.tx.update(up != 0, c.tx.live);
    IOSimpleLockUnlock(c.txLock);
    return 0;
  });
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
  if (!rc) workKick();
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
