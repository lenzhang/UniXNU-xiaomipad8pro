// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included once by PianoWifi.cpp: AWDL's place in the radio driver. awdl0 itself is PianoAwdl's (PianoAwdl/PianoAwdlRadio.h is
// the boundary between the two), the second station device and its frames are WifiAwdlBridge.h's.
// Origin: yzddmr6/onepluspad-2pro-macos drivers/soc/wifi/Sm8750Wifi/Sm8750Wifi.cpp @ 8ba1bacd308cd8c9f370867ffa0f331450a854c4
// (298ae3004, fe34b3cb8, 6c2cdadd5), adapted to this driver's worker, receive pages and clocks.
//
// All WMI/HTT/TCL work stays on the ladder's thread. Callers from outside (PianoWifi80211 and PianoAwdl) put bounded items in
// a mailbox under the leaf lock gAwdlTxLock and kick the thread.
// Lock order: gAwdlCallLock (callback serialization) -> {gAwdlTxLock, gTxLock} (disjoint leaf locks).
#pragma once

namespace {

constexpr uint32_t kAwdlInboxDataCap = 16;

struct AwdlInbox {
  bool configPending = false;
  piano_wifi_awdl_config config{};
  bool tmplPending = false;
  uint8_t tmpl[PIANO_WIFI_AWDL_MAX_TEMPLATE] = {};
  uint32_t tmplLen = 0;
  uint32_t tmplIntervalMs = kAwdlDefaultSyncIntervalMs;
  bool mifPending = false;
  uint8_t mif[PIANO_WIFI_AWDL_MAX_TEMPLATE] = {};
  uint32_t mifLen = 0;
  uint32_t mifIntervalMs = kAwdlDefaultSyncIntervalMs;
  AwdlPeerCmd peerQ[kAwdlPeerCmdQueueCap];
  uint32_t peerHead = 0, peerCount = 0;
  AwdlActionItem actionQ[kAwdlActionQueueCap];
  uint32_t actionHead = 0, actionCount = 0;
  AwdlDataItem dataQ[kAwdlInboxDataCap];
  uint32_t dataHead = 0, dataCount = 0;
  uint32_t inboxDataDrop = 0;
  bool radioReadySnap = false;
  uint8_t staMacSnap[6] = {};
  char country[3] = {};
};

IOLock *gAirLinkCreateLock;
piano_wifi_airlink_create_fn gAirLinkCreateFn;
void *gAirLinkCreateCtx;

IOLock *gAwdlCallLock;
IOLock *gAwdlTxLock;
bool gAwdlAttached;
piano_wifi_awdl_ops gAwdlOps;
void *gAwdlCtx;
WifiAwdlBridge *gAwdlBridge;
AwdlInbox *gAwdlInbox;
bool gAwdlDmaFailed;   // this radio pass could not give AWDL its DMA
uint64_t gAwdlLastPropMs;
uint32_t gAwdlLastPropState = 0xffffffffu;
IOService *gAwdlOwner;      // the driver, for its property
uint64_t gAwdlStopAt;       // when this pass was asked to stop, 0 while it runs

void awdlRegister()
{
  if (!gAirLinkCreateLock) gAirLinkCreateLock = IOLockAlloc();
  if (!gAwdlCallLock) gAwdlCallLock = IOLockAlloc();
  if (!gAwdlTxLock) gAwdlTxLock = IOLockAlloc();
  if (!gAwdlBridge) {
    void *mem = IOMallocZero(sizeof(WifiAwdlBridge));
    if (mem) gAwdlBridge = ::new (mem) WifiAwdlBridge();
  }
  if (!gAwdlInbox) {
    void *mem = IOMallocZero(sizeof(AwdlInbox));
    if (mem) gAwdlInbox = ::new (mem) AwdlInbox();
  }
}

int awdlIoSendWmi(void *, const uint8_t *buf, uint32_t len)
{
  // Never starve STA (en0) control WMI when only 1 HTC credit remains and STA has a command queued.
  if (gSta.outLength && gLink.endpoint > 0 && gLink.endpoint < int(kHtcEndpoints) &&
      gLink.htc.ep[gLink.endpoint].credits <= 1) {
    return 0;
  }
  return linkSendWmi(gLink, buf, len);
}

void awdlIoChannelChanged(void *, uint32_t freqMhz, uint8_t ch, uint8_t bwMhz)
{
  if (!gAwdlCallLock) return;
  IOLockLock(gAwdlCallLock);
  if (gAwdlAttached && gAwdlOps.channel_changed) gAwdlOps.channel_changed(gAwdlCtx, freqMhz, ch, bwMhz);
  IOLockUnlock(gAwdlCallLock);
}

void awdlIoPeerState(void *, const uint8_t mac[6], bool active)
{
  if (!gAwdlCallLock) return;
  IOLockLock(gAwdlCallLock);
  if (gAwdlAttached && gAwdlOps.peer_state) gAwdlOps.peer_state(gAwdlCtx, mac, active ? 1 : 0);
  IOLockUnlock(gAwdlCallLock);
}

void awdlIoRxAction(void *, const piano_wifi_awdl_rx_action *meta, const uint8_t *frame, uint32_t len)
{
  if (!gAwdlCallLock) return;
  IOLockLock(gAwdlCallLock);
  if (gAwdlAttached && gAwdlOps.rx_action) gAwdlOps.rx_action(gAwdlCtx, meta, frame, len);
  IOLockUnlock(gAwdlCallLock);
}

void awdlIoRxData(void *, const piano_wifi_awdl_rx_data *meta, const uint8_t *payload, uint32_t len)
{
  if (!gAwdlCallLock) return;
  IOLockLock(gAwdlCallLock);
  if (gAwdlAttached && gAwdlOps.rx_data) gAwdlOps.rx_data(gAwdlCtx, meta, payload, len);
  IOLockUnlock(gAwdlCallLock);
}

bool awdlIoSetRxFilter(void *, uint32_t radio, bool awdlRx)
{
  if (!gL8.on || !gL8.selectionSent || radio >= kRxRadios) return false;
  uint8_t m[kHttRxSelectionWords * 4];
  const uint32_t n = httBuildRxSelection(m, sizeof m, radio, awdlRx);
  return n && linkSendHtt(gLink, m, n) == 1;
}

AwdlBridgeIo awdlBridgeIo()
{
  AwdlBridgeIo io;
  io.sendWmi = awdlIoSendWmi;
  io.onChannelChanged = awdlIoChannelChanged;
  io.onPeerState = awdlIoPeerState;
  io.onRxAction = awdlIoRxAction;
  io.onRxData = awdlIoRxData;
  io.setRxFilter = awdlIoSetRxFilter;
  return io;
}

__attribute__((noinline)) bool awdlWmiEvent(uint32_t id, const uint8_t *payload, uint32_t length, uint64_t now)
{
  if (!gAwdlBridge) return false;
  const AwdlBridgeIo io = awdlBridgeIo();
  return gAwdlBridge->onWmiEvent(id, payload, length, nowUs(), &io, now);
}

__attribute__((noinline)) void awdlDrainInbox()
{
  if (!gAwdlBridge || !gAwdlInbox || !gAwdlTxLock) return;
  IOLockLock(gAwdlTxLock);
  if (gLink.reg.seen) {
    gAwdlInbox->country[0] = gLink.reg.alpha2[0];
    gAwdlInbox->country[1] = gLink.reg.alpha2[1];
  }
  if (gAwdlInbox->configPending) {
    gAwdlBridge->setDesiredConfig(gAwdlInbox->config);
    gAwdlInbox->configPending = false;
  }
  if (gAwdlInbox->tmplPending) {
    gAwdlBridge->setSyncTemplate(gAwdlInbox->tmpl, gAwdlInbox->tmplLen, gAwdlInbox->tmplIntervalMs);
    gAwdlInbox->tmplPending = false;
  }
  if (gAwdlInbox->mifPending) {
    gAwdlBridge->setMifTemplate(gAwdlInbox->mif, gAwdlInbox->mifLen, gAwdlInbox->mifIntervalMs);
    gAwdlInbox->mifPending = false;
  }
  while (gAwdlInbox->peerCount > 0) {
    const AwdlPeerCmd &c = gAwdlInbox->peerQ[gAwdlInbox->peerHead];
    if (!gAwdlBridge->enqueuePeerCmd(c.add, c.mac, c.flags)) break;
    gAwdlInbox->peerHead = (gAwdlInbox->peerHead + 1) % kAwdlPeerCmdQueueCap;
    --gAwdlInbox->peerCount;
  }
  while (gAwdlInbox->actionCount > 0) {
    const AwdlActionItem &a = gAwdlInbox->actionQ[gAwdlInbox->actionHead];
    if (!gAwdlBridge->enqueueAction(a.frame, a.length)) break;
    gAwdlInbox->actionHead = (gAwdlInbox->actionHead + 1) % kAwdlActionQueueCap;
    --gAwdlInbox->actionCount;
  }
  while (gAwdlInbox->dataCount > 0) {
    const AwdlDataItem &d = gAwdlInbox->dataQ[gAwdlInbox->dataHead];
    if (!gAwdlBridge->enqueueData(d.dstMac, d.etherType, d.payload, d.length)) break;
    gAwdlInbox->dataHead = (gAwdlInbox->dataHead + 1) % kAwdlInboxDataCap;
    --gAwdlInbox->dataCount;
  }
  if (gAwdlInbox->inboxDataDrop) {
    gAwdlBridge->stats.tx_data_drop += gAwdlInbox->inboxDataDrop;
    gAwdlInbox->inboxDataDrop = 0;
  }
  IOLockUnlock(gAwdlTxLock);
}

// awdlPublishProperty runs on the ladder's thread only (awdlTurn, awdlRadioUp and awdlEnd): its line lives here, not
// under the thread's other frames (setProperty copies it before it returns).
char gAwdlPropLine[448];

__attribute__((noinline)) void awdlPublishProperty(uint64_t now, bool force)
{
  if (!gAwdlOwner || !gAwdlBridge) return;
  const uint32_t st = uint32_t(gAwdlBridge->state);
  if (gAwdlLastPropState == 0xffffffffu && !awdlInUse()) return;   // no property until AWDL is first used
  const bool stateChanged = (st != gAwdlLastPropState);
  // Throttle periodic IORegistry telemetry updates to 2 s (state transitions always publish immediately).
  if (!force && !stateChanged && now < gAwdlLastPropMs + 2000u) return;
  gAwdlLastPropState = st;
  gAwdlLastPropMs = now;
  const piano_wifi_awdl_stats &s = gAwdlBridge->stats;
  char *const line = gAwdlPropLine;
  snprintf(line, sizeof gAwdlPropLine,
           "state=%u.%u up=%u type=%u freq=%u st=%u peers=%u tsf=%u rx_act=%u tx_act=%u/%u(to=%u,st=%u) rx_data=%u(snap=%u,amsdu=%u) tx_data=%u/%u(ok=%u,er=%u,rt=%u,fw=%u,r=%#x) td=%u rxf=%#x dp=rxd:%u/reo:%u/err:%u/rxe:%u ed=%u/%u/%u(c=%u/%u,p=%u,e=%u,d=%u,l=%u,i13=%#x,fc=%#x) lr=%u/%u reo_rx=%u",
           st, unsigned(gAwdlBridge->subStep), s.vdev_up, s.vdev_type, s.freq_mhz, s.last_start_status, s.peers_active,
           s.hw_tsf_seen, s.rx_action, s.tx_action_ok, s.tx_action_err, s.tx_action_timeout, s.last_tx_act_status,
           s.rx_data, s.rx_rfc1042_stripped, gAwdlBridge->rxAmsduSubframes, s.tx_data_ok, s.tx_data_drop,
           s.tx_data_tqm_ok, s.tx_data_tqm_err, gAwdlBridge->txDataRetries, s.tx_data_fw_rel, s.last_tx_data_reason,
           s.teardowns, unsigned(gAwdlBridge->rxFilterMask),
           gDp.st.relBySource[kDpRelSrcRxdma], gDp.st.relBySource[kDpRelSrcReo],
           gHttPlanned ? gTransport->htt.errorsSeen : 0u, gDp.st.rxErrors, gDp.st.errDstDelivered, gDp.st.errDstLinks,
           gDp.st.errDstBufRecycled, gDp.st.errDstCoalesced, gDp.st.errDstCoalesceDrop, gDp.st.lastErrDstPush,
           gDp.st.lastErrDstCode, gDp.st.lastErrDstDecap, gDp.st.lastErrDstLen, gDp.st.lastErrDstInfo13,
           gDp.st.lastErrDstFc, unsigned(gDp.exceptionLinksReturned), unsigned(gDp.exceptionReturnFull), gDp.st.rxEntries);
  gAwdlOwner->setProperty("piano-awdl", line);
  // One line for a link that came up or went away; the steps between are in the property.
  if (stateChanged && (gAwdlBridge->state == AwdlState::Running || gAwdlBridge->state == AwdlState::Off))
    note("level 8: AWDL %s", line);
}

// PianoBluetooth narrows its LE scan while AWDL holds channel 6 (PianoWcnRails.h): both share the 2.4 GHz front end.
void awdlShareChannel()
{
  const bool ch6 = gAwdlBridge && gAwdlBridge->rxActive() && gAwdlBridge->activeFreq == 2437u;
  __atomic_store_n(&piano_wcn_wifi_ch6_coex, ch6 ? 1u : 0u, __ATOMIC_RELEASE);
}

__attribute__((noinline)) void awdlTurn(uint64_t now)
{
  if (!gAwdlBridge || !gAwdlInbox || !gAwdlTxLock) return;
  awdlDrainInbox();
  gAwdlBridge->setStationFreq(!staLinkLive(gSta) || !gSta.vdevUp ? 0 : gSta.choice.freq ? gSta.choice.freq : gSta.choice.net.freq);
  // AWDL's DMA comes out of this radio pass's window only once awdl0 asks for the radio: a pass without AirDrop takes none.
  if (gAwdlBridge->desiredEnabled && !gAwdlBridge->dmaReady && !gAwdlDmaFailed && !gAwdlBridge->initDma(gArena)) {
    gAwdlDmaFailed = true;
    note("level 8: AWDL DMA allocation failed (arena %u/%u)", gArena.used, gArena.bytes);
  }
  const AwdlBridgeIo io = awdlBridgeIo();
  gAwdlBridge->step(io, now, nowUs(), gHttPlanned ? &gTransport->htt : nullptr);
  awdlShareChannel();
  awdlPublishProperty(now, false);
}

__attribute__((noinline)) void awdlRadioUp(IOService *owner, uint32_t chains)
{
  if (!gAwdlBridge || !gAwdlInbox || !gAwdlCallLock || !gAwdlTxLock) return;
  gAwdlOwner = owner;
  gAwdlStopAt = 0;
  gAwdlDmaFailed = false;
  gAwdlBridge->setRadioReady(true, chains, kWmiPdevIdSoc);
  IOLockLock(gAwdlCallLock);
  IOLockLock(gAwdlTxLock);
  gAwdlInbox->radioReadySnap = true;
  for (unsigned i = 0; i < 6; ++i) gAwdlInbox->staMacSnap[i] = gLink.vdevMac[i];
  const uint8_t mac[6] = {gLink.vdevMac[0], gLink.vdevMac[1], gLink.vdevMac[2],
                          gLink.vdevMac[3], gLink.vdevMac[4], gLink.vdevMac[5]};
  IOLockUnlock(gAwdlTxLock);
  if (gAwdlAttached && gAwdlOps.radio_state) gAwdlOps.radio_state(gAwdlCtx, 1, mac);
  IOLockUnlock(gAwdlCallLock);
  awdlPublishProperty(nowMs(), true);
}

// A stop was asked for (a system sleep, the radio's switch, a shutdown): AWDL's teardown runs beside the station's, each answer
// waited for 200 ms at most.
void awdlStop(uint64_t now)
{
  if (!gAwdlStopAt) gAwdlStopAt = now;
  if (gAwdlBridge && gAwdlBridge->state != AwdlState::Off) gAwdlBridge->beginShutdown(now, 200u);
}

// The end of the radio's pass: what is left of the teardown, then awdl0 told that the radio is gone. After a stop the station,
// AWDL and the transport's own end (<= 1000 ms) share stopRadio()'s 2500 ms, so the rest here is the smaller of 400 ms and
// what 1500 ms leave.
__attribute__((noinline)) void awdlEnd(bool requested)
{
  if (!gAwdlBridge || !gAwdlInbox || !gAwdlCallLock || !gAwdlTxLock) return;
  if (gAwdlBridge->state != AwdlState::Off) {
    uint32_t maxMs = kAwdlStepTimeoutMs;
    const uint64_t began = nowMs();
    if (requested) {
      awdlStop(began);
      const uint64_t elapsed = began - gAwdlStopAt;
      maxMs = elapsed >= 1500 ? 0 : 1500 - elapsed < 400 ? uint32_t(1500 - elapsed) : 400;
    } else {
      gAwdlBridge->beginShutdown(began, kAwdlStepTimeoutMs);
    }
    // AWDL's events still reach it without touching the finished join (an idle scan under way keeps the station's hook).
    if (gLink.hook != staHook) gLink.hook = awdlOnlyHook;
    while (gAwdlBridge->state != AwdlState::Off && nowMs() < began + maxMs) {
      if (gChipDead || gLink.step == kLinkStopped || mhiHealth(gMhiIo, gBoot.bhi).dead()) break;
      const uint32_t seen = gMsixWake.now();
      const uint64_t now = nowMs();
      radioLinkTurn(now);
      if (gDpPlanned && gDp.programmed) {
        dpAwdlRx(gDp, true);
        dpPollEx(gDp, gChipIo, [](DpRxKind, const DpRxMeta &, const uint8_t *, uint32_t) {}, false);
      }
      awdlTurn(now);
      if (gAwdlBridge->state == AwdlState::Off) break;
      workSleep(seen, kSleepStepMs, gSta.step, [] { return cePending(gCe) || (gL8.on && dpTrafficPending(gDp)); });
    }
    if (gLink.hook == awdlOnlyHook) gLink.hook = nullptr;
  }
  gAwdlBridge->setRadioReady(false, 0, 0);
  awdlShareChannel();
  dpAwdlRx(gDp, false);
  IOLockLock(gAwdlCallLock);
  IOLockLock(gAwdlTxLock);
  gAwdlInbox->radioReadySnap = false;
  IOLockUnlock(gAwdlTxLock);
  static const uint8_t kZeroMac[6] = {};
  if (gAwdlAttached && gAwdlOps.radio_state) gAwdlOps.radio_state(gAwdlCtx, 0, kZeroMac);
  IOLockUnlock(gAwdlCallLock);
  awdlPublishProperty(nowMs(), true);
}

bool awdlInUse()
{
  return gAwdlBridge && (gAwdlBridge->state != AwdlState::Off || gAwdlBridge->desiredEnabled);
}

// AWDL holds the radio (its device exists): the station does not doze meanwhile.
bool awdlActive() { return gAwdlBridge && gAwdlBridge->state != AwdlState::Off; }

bool awdlNeedsFastWake()
{
  if (!gAwdlBridge) return false;
  if (gAwdlBridge->needsFastWake()) return true;
  if (gAwdlInbox && gAwdlTxLock) {
    IOLockLock(gAwdlTxLock);
    const bool pending = gAwdlInbox->configPending || gAwdlInbox->tmplPending || gAwdlInbox->mifPending ||
                         (gAwdlInbox->peerCount > 0 && gAwdlBridge->peerCmdCount < kAwdlPeerCmdQueueCap) ||
                         (gAwdlInbox->actionCount > 0 && gAwdlBridge->actionCount < kAwdlActionQueueCap) ||
                         (gAwdlInbox->dataCount > 0 && gAwdlBridge->dataCount < kAwdlDataQueueCap);
    IOLockUnlock(gAwdlTxLock);
    if (pending) return true;
  }
  return false;
}

}  // namespace

extern "C" int piano_wifi_airlink_register_create(piano_wifi_airlink_create_fn fn, void *ctx)
{
  if (!gAirLinkCreateLock || !fn) return EINVAL;
  IOLockLock(gAirLinkCreateLock);
  if (gAirLinkCreateFn) {
    IOLockUnlock(gAirLinkCreateLock);
    return EBUSY;
  }
  gAirLinkCreateFn = fn;
  gAirLinkCreateCtx = ctx;
  IOLockUnlock(gAirLinkCreateLock);
  return 0;
}

extern "C" void piano_wifi_airlink_unregister_create(void *ctx)
{
  if (!gAirLinkCreateLock) return;
  IOLockLock(gAirLinkCreateLock);
  if (gAirLinkCreateCtx == ctx) {
    gAirLinkCreateFn = nullptr;
    gAirLinkCreateCtx = nullptr;
  }
  IOLockUnlock(gAirLinkCreateLock);
}

extern "C" int piano_wifi_airlink_available(void)
{
  if (!gAirLinkCreateLock) return 0;
  IOLockLock(gAirLinkCreateLock);
  const int avail = gAirLinkCreateFn != nullptr ? 1 : 0;
  IOLockUnlock(gAirLinkCreateLock);
  return avail;
}

extern "C" int piano_wifi_airlink_request_create(const char *parent, const uint8_t mac[6], uint32_t role)
{
  if (!gAirLinkCreateLock || !parent || !mac) return ENODEV;
  IOLockLock(gAirLinkCreateLock);
  const int rc = gAirLinkCreateFn ? gAirLinkCreateFn(gAirLinkCreateCtx, parent, mac, role) : ENODEV;
  IOLockUnlock(gAirLinkCreateLock);
  return rc;
}

extern "C" int piano_wifi_awdl_attach(const struct piano_wifi_awdl_ops *ops, void *ctx)
{
  if (!gAwdlCallLock || !gAwdlTxLock || !gAwdlInbox || !ops || ops->version != PIANO_WIFI_AWDL_VERSION) return EINVAL;
  IOLockLock(gAwdlCallLock);
  if (gAwdlAttached) {
    IOLockUnlock(gAwdlCallLock);
    return EBUSY;
  }
  gAwdlOps = *ops;
  gAwdlCtx = ctx;
  gAwdlAttached = true;
  IOLockLock(gAwdlTxLock);
  const bool ready = gAwdlInbox->radioReadySnap;
  uint8_t mac[6];
  for (unsigned i = 0; i < 6; ++i) mac[i] = gAwdlInbox->staMacSnap[i];
  IOLockUnlock(gAwdlTxLock);
  if (gAwdlOps.radio_state) gAwdlOps.radio_state(gAwdlCtx, ready ? 1 : 0, mac);
  IOLockUnlock(gAwdlCallLock);
  return 0;
}

extern "C" void piano_wifi_awdl_detach(void *ctx)
{
  if (!gAwdlCallLock) return;
  IOLockLock(gAwdlCallLock);
  const bool owned = gAwdlAttached && gAwdlCtx == ctx;
  if (owned) {
    gAwdlAttached = false;
    bzero(&gAwdlOps, sizeof gAwdlOps);
    gAwdlCtx = nullptr;
  }
  IOLockUnlock(gAwdlCallLock);
  if (!owned) return;
  if (gAwdlTxLock && gAwdlInbox) {
    IOLockLock(gAwdlTxLock);
    bzero(&gAwdlInbox->config, sizeof gAwdlInbox->config);
    gAwdlInbox->config.enabled = 0;
    gAwdlInbox->configPending = true;
    IOLockUnlock(gAwdlTxLock);
    workKick();
  }
}

extern "C" int piano_wifi_awdl_configure(const struct piano_wifi_awdl_config *cfg)
{
  if (!gAwdlTxLock || !gAwdlInbox || !cfg) return EINVAL;
  IOLockLock(gAwdlTxLock);
  gAwdlInbox->config = *cfg;
  gAwdlInbox->configPending = true;
  IOLockUnlock(gAwdlTxLock);
  workKick();
  return 0;
}

extern "C" int piano_wifi_awdl_set_sync_template(const uint8_t *frame, uint32_t length, uint32_t interval_ms)
{
  if (!gAwdlTxLock || !gAwdlInbox) return ENODEV;
  if (length && (!frame || length > PIANO_WIFI_AWDL_MAX_TEMPLATE)) return EINVAL;
  IOLockLock(gAwdlTxLock);
  if (length) __builtin_memcpy(gAwdlInbox->tmpl, frame, length);
  gAwdlInbox->tmplLen = length;
  gAwdlInbox->tmplIntervalMs = interval_ms;
  gAwdlInbox->tmplPending = true;
  IOLockUnlock(gAwdlTxLock);
  workKick();
  return 0;
}

extern "C" int piano_wifi_awdl_set_mif_template(const uint8_t *frame, uint32_t length, uint32_t interval_ms)
{
  if (!gAwdlTxLock || !gAwdlInbox) return ENODEV;
  if (length && (!frame || length > PIANO_WIFI_AWDL_MAX_TEMPLATE)) return EINVAL;
  IOLockLock(gAwdlTxLock);
  if (length) __builtin_memcpy(gAwdlInbox->mif, frame, length);
  gAwdlInbox->mifLen = length;
  gAwdlInbox->mifIntervalMs = interval_ms;
  gAwdlInbox->mifPending = true;
  IOLockUnlock(gAwdlTxLock);
  workKick();
  return 0;
}

extern "C" int piano_wifi_awdl_add_peer(const uint8_t mac[6], uint32_t flags)
{
  if (!gAwdlTxLock || !gAwdlInbox || !mac) return EINVAL;
  IOLockLock(gAwdlTxLock);
  if (gAwdlInbox->peerCount >= kAwdlPeerCmdQueueCap) {
    IOLockUnlock(gAwdlTxLock);
    return ENOBUFS;
  }
  AwdlPeerCmd &c = gAwdlInbox->peerQ[(gAwdlInbox->peerHead + gAwdlInbox->peerCount) % kAwdlPeerCmdQueueCap];
  c.add = true;
  for (unsigned i = 0; i < 6; ++i) c.mac[i] = mac[i];
  c.flags = flags;
  ++gAwdlInbox->peerCount;
  IOLockUnlock(gAwdlTxLock);
  workKick();
  return 0;
}

extern "C" int piano_wifi_awdl_send_action(const uint8_t *frame, uint32_t length)
{
  if (!gAwdlTxLock || !gAwdlInbox || !frame || length < 24 || length > PIANO_WIFI_AWDL_MAX_ACTION) return EINVAL;
  IOLockLock(gAwdlTxLock);
  if (gAwdlInbox->actionCount >= kAwdlActionQueueCap) {
    IOLockUnlock(gAwdlTxLock);
    return ENOBUFS;
  }
  AwdlActionItem &a = gAwdlInbox->actionQ[(gAwdlInbox->actionHead + gAwdlInbox->actionCount) % kAwdlActionQueueCap];
  a.length = uint16_t(length);
  __builtin_memcpy(a.frame, frame, length);
  ++gAwdlInbox->actionCount;
  IOLockUnlock(gAwdlTxLock);
  workKick();
  return 0;
}

extern "C" int piano_wifi_awdl_send_data(const uint8_t dst_mac[6], uint16_t ether_type, const uint8_t *payload, uint32_t length)
{
  if (!gAwdlTxLock || !gAwdlInbox || !dst_mac || length > PIANO_WIFI_AWDL_MAX_PAYLOAD || (length && !payload)) return EINVAL;
  IOLockLock(gAwdlTxLock);
  if (gAwdlInbox->dataCount >= kAwdlInboxDataCap) {
    ++gAwdlInbox->inboxDataDrop;
    IOLockUnlock(gAwdlTxLock);
    return ENOBUFS;
  }
  AwdlDataItem &d = gAwdlInbox->dataQ[(gAwdlInbox->dataHead + gAwdlInbox->dataCount) % kAwdlInboxDataCap];
  for (unsigned i = 0; i < 6; ++i) d.dstMac[i] = dst_mac[i];
  d.etherType = ether_type;
  d.length = uint16_t(length);
  if (length) __builtin_memcpy(d.payload, payload, length);
  ++gAwdlInbox->dataCount;
  IOLockUnlock(gAwdlTxLock);
  workKick();
  return 0;
}

extern "C" void piano_wifi_awdl_get_country(char cc[4])
{
  if (!cc) return;
  bzero(cc, 4);
  if (gAwdlTxLock && gAwdlInbox) {
    IOLockLock(gAwdlTxLock);
    cc[0] = gAwdlInbox->country[0];
    cc[1] = gAwdlInbox->country[1];
    IOLockUnlock(gAwdlTxLock);
  }
  if (!cc[0] || !cc[1]) {
    cc[0] = 'X';
    cc[1] = '0';
  }
}

extern "C" int piano_wifi_awdl_get_sta_state(struct piano_wifi_sta_state *out)
{
  if (!out) return EINVAL;
  bzero(out, sizeof *out);
  struct piano_wifi_assoc_snapshot snap{};
  if (piano_wifi_assoc_snapshot_v8(&snap) != 0 || !snap.associated) return 0;
  out->associated = 1u;
  out->channel = uint8_t(snap.channel <= 255u ? snap.channel : 0u);
  out->bw_mhz = uint8_t(snap.channel_width_mhz && snap.channel_width_mhz <= 255u ? snap.channel_width_mhz : 20u);
  out->ht40_above = snap.channel_width_mhz == 40u && snap.center_frequency_mhz > snap.frequency_mhz ? 1u : 0u;
  __builtin_memcpy(out->bssid, snap.bssid, sizeof out->bssid);
  return 0;
}
