// SPDX-License-Identifier: BSD-2-Clause-Patent
// Concrete IO80211AWDLProtocol implementation for awdl0 (macOS 27.3 / 26C5035r).
#include "PianoAwdlInterface.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <net/if.h>
#include <net/if_media.h>
#include <net/kpi_interface.h>
#include <string.h>
#include <sys/kpi_mbuf.h>

namespace {

// 304-byte opaque IOSkywalkEthernetInterface::RegistrationInfo buffer (26C5035r).
struct alignas(8) SkywalkRegistrationInfo {
  uint8_t bytes[0x130];
};
static_assert(sizeof(SkywalkRegistrationInfo) == 0x130u, "26C5035r RegistrationInfo size");

// Verified 26C5035r non-virtual exported symbols from IOSkywalkFamily and IO80211Family.
extern "C" IOReturn appleDeferBSD(IOSkywalkNetworkInterface *, bool)
    __asm__("__ZN25IOSkywalkNetworkInterface14deferBSDAttachEb");
extern "C" void *appleBSDInterface(const IOSkywalkNetworkInterface *)
    __asm__("__ZNK25IOSkywalkNetworkInterface15getBSDInterfaceEv");
extern "C" bool appleInterfaceIsEnabled(IOSkywalkNetworkInterface *)
    __asm__("__ZN25IOSkywalkNetworkInterface9isEnabledEv");
extern "C" IOReturn appleReportLinkStatus(IOSkywalkNetworkInterface *, uint32_t, uint32_t)
    __asm__("__ZN25IOSkywalkNetworkInterface16reportLinkStatusEjj");
extern "C" IOReturn appleReportLinkQuality(IOSkywalkNetworkInterface *, uint32_t)
    __asm__("__ZN25IOSkywalkNetworkInterface17reportLinkQualityEj");
extern "C" bool appleInitRegistration(IOSkywalkEthernetInterface *, SkywalkRegistrationInfo *, uint32_t, size_t)
    __asm__("__ZN26IOSkywalkEthernetInterface20initRegistrationInfoEPNS_16RegistrationInfoEjm");
extern "C" IOReturn appleRegisterEthernet(IOSkywalkEthernetInterface *, const SkywalkRegistrationInfo *,
                                          IOSkywalkPacketQueue **, uint32_t,
                                          IOSkywalkPacketBufferPool *, IOSkywalkPacketBufferPool *, uint32_t)
    __asm__("__ZN26IOSkywalkEthernetInterface25registerEthernetInterfaceEPKNS_16RegistrationInfoEPP20IOSkywalkPacketQueuejP25IOSkywalkPacketBufferPoolS7_j");
extern "C" IOReturn appleDeregisterEthernet(IOSkywalkEthernetInterface *, uint32_t)
    __asm__("__ZN26IOSkywalkEthernetInterface27deregisterEthernetInterfaceEj");
extern "C" void appleBpfTapInput(IO80211VirtualInterface *, mbuf_t, unsigned int, void *, unsigned long)
    __asm__("__ZN23IO80211VirtualInterface11bpfTapInputEP6__mbufjPvm");
extern "C" void appleLoadCardCapabilities(IO80211Controller *, IO80211SkywalkInterface *)
    __asm__("__ZN17IO80211Controller20loadCardCapabilitiesEP23IO80211SkywalkInterface");

constexpr uint32_t kIfnetFamilyEthernet = 2u;   // IFNET_FAMILY_ETHERNET
constexpr uint32_t kLqmGood = 100u;             // IFNET_LQM_THRESH_GOOD

// Static-lifetime BSD interface name prefix referenced by RegistrationInfo +0x30.
const char kAwdlPrefix[] = "awdl";

constexpr uint32_t kDisableOffloadCaps =
    IFCAP_HWCSUM | IFCAP_TSO | IFCAP_CSUM_PARTIAL | IFCAP_CSUM_ZERO_INVERT;

void configureAwdlIfnet(ifnet_t ifp)
{
  if (!ifp) return;
  if (ifnet_mtu(ifp) != piano_awdl::kMaxPayloadBytes) {
    ifnet_set_mtu(ifp, piano_awdl::kMaxPayloadBytes);
  }
  // AWDL frames traverse PianoWifi's WMI/Native-WiFi path without hardware TSO or partial
  // checksum offload; clear inherited offload flags (including flags applied when Skywalk
  // netif/flowswitch attaches) so XNU segments at MTU 1500 and computes full software TCP/UDP
  // checksums while preserving IFCAP_CHANNEL_IO.
  if (ifnet_offload(ifp) != 0) {
    ifnet_set_offload(ifp, 0);
  }
  const uint32_t en = ifnet_capabilities_enabled(ifp) & kDisableOffloadCaps;
  if (en != 0u) {
    ifnet_set_capabilities_enabled(ifp, 0u, en);
  }
  const uint32_t sup = ifnet_capabilities_supported(ifp) & kDisableOffloadCaps;
  if (sup != 0u) {
    ifnet_set_capabilities_supported(ifp, 0u, sup);
  }
}

}  // namespace

OSDefineMetaClassAndStructors(PianoAwdlInterface, IO80211AWDLProtocol)

void PianoAwdlInterface::free()
{
  queues_.close();
  releaseRxResources();
  IO80211VirtualInterface::free();
}

// Slots 272/273 (PAC 0xa4ed / 0xf2f6): event-driven interface up/down from IOSkywalkNetworkBSDClient.
IOReturn PianoAwdlInterface::enable(unsigned int flags)
{
  const IOReturn rc = IO80211VirtualInterface::enable(flags);
  if (rc == kIOReturnSuccess && !__atomic_load_n(&retiring_, __ATOMIC_ACQUIRE)) requestDatapathSync();
  return rc;
}

IOReturn PianoAwdlInterface::disable(unsigned int flags)
{
  const IOReturn rc = IO80211SkywalkInterface::disable(flags);
  if (!__atomic_load_n(&retiring_, __ATOMIC_ACQUIRE)) requestDatapathSync();
  return rc;
}

// Slots 445/446 (getTxPacketPool, getRxPacketPool) stay IO80211SkywalkInterface's, which answer nullptr. The family asks for a pool
// in one place, allocBpfResources(), for the one packet sendToBpfTap() copies every Action frame into that its AWDL manager
// turns down: all of them once AWDL is off, and those that find its queue full. It never prepares that packet, and a packet of
// IOSkywalkPacketBufferPool has no buffer before prepareWithQueue(), so with a pool of ours the first such frame was a kernel
// data abort in IOSkywalkPacket::getDataVirtualAddress() (W-579). Without a packet sendToBpfTap() returns.

// Slot 492 (PAC 0x11b5): stock IO80211VirtualInterface::peerToPeerConfigureIfnet() only sets MTU
// 1500 when controller->metaCast("AppleBCMWLANCore") succeeds, defaulting all other controllers
// to MTU 1484 (breaking >1484 B IPv6/QUIC AirDrop frames). Force MTU 1500 right after stock init
// and mark BSD attach when IOSkywalkNetworkBSDClient prepares awdl0.
void PianoAwdlInterface::configureIfnet()
{
  IO80211VirtualInterface::configureIfnet();
  auto *ifp = static_cast<ifnet_t>(appleBSDInterface(this));
  configureAwdlIfnet(ifp);
  if (!ifp || __atomic_load_n(&retiring_, __ATOMIC_ACQUIRE)) return;
  if (!__atomic_exchange_n(&bsdUp_, true, __ATOMIC_ACQ_REL)) {
    setProperty("PianoAwdlBSD", "awdl0-attached");
    requestDatapathSync();
  }
}

IOReturn PianoAwdlInterface::failActivate(uint32_t stage, IOReturn status)
{
  IOLog("PianoAwdlInterface: activate failed at stage %u (0x%x)\n", stage, unsigned(status));
  setProperty("PianoAwdlStage", stage, 32);
  retire();
  return status;
}

IOReturn PianoAwdlInterface::activate(IOService *controller, IOWorkLoop *loop, const uint8_t macBytes[6])
{
  if (!controller || !controller->metaCast("IO80211Controller") || !loop ||
      !piano_awdl::isNonZeroMac(macBytes)) {
    return kIOReturnBadArgument;
  }

  memcpy(mac_.octet, macBytes, sizeof(mac_.octet));
  ether_addr mutableMac = mac_;
  if (!IO80211VirtualInterface::init(reinterpret_cast<IO80211Controller *>(controller),
                                     &mutableMac, piano_awdl::kAwdlRole, kAwdlPrefix)) {
    IOLog("PianoAwdlInterface: activate failed at stage 1 (super::init)\n");
    return kIOReturnError;
  }

  controller_ = controller;
  setName("PianoAwdlInterface");
  // IOSkywalkFamily puts an IONetworkInterface node for older software below this one, and configd would list it as a second
  // "Wi-Fi" port with a network service. Its key for that, set before the node exists. Not HiddenConfiguration: on a built-in
  // interface that one makes configd run a DHCP service of its own.
  setProperty("HiddenInterface", true);
  if (!attach(controller)) return failActivate(2u, kIOReturnError);
  attached_ = true;

  const IOReturn deferRc = appleDeferBSD(this, true);
  if (deferRc != kIOReturnSuccess) return failActivate(3u, deferRc);

  SkywalkRegistrationInfo reg{};
  if (!appleInitRegistration(this, &reg, 1u, sizeof(reg))) return failActivate(4u, kIOReturnError);

  uint32_t family = 0u;
  memcpy(&family, reg.bytes + 0x08u, sizeof(family));
  if (family != kIfnetFamilyEthernet) return failActivate(4u, kIOReturnUnsupported);

  // Patch verified 26C5035r RegistrationInfo fields so wifip2pd claims awdl0:
  //   +0x0c subfamily = 3 (IFNET_SUBFAMILY_WIFI)
  //   +0x24/+0x28 active/current media = 0x80 (IFM_IEEE80211 | IFM_AUTO)
  //   +0x30 BSD prefix pointer = "awdl"
  const uint32_t subfamily = piano_awdl::kSubfamilyWifi;
  const uint32_t media = piano_awdl::kMediaWifiAuto;
  const char *prefixPtr = kAwdlPrefix;
  memcpy(reg.bytes + 0x0cu, &subfamily, sizeof(subfamily));
  memcpy(reg.bytes + 0x24u, &media, sizeof(media));
  memcpy(reg.bytes + 0x28u, &media, sizeof(media));
  memcpy(reg.bytes + 0x30u, &prefixPtr, sizeof(prefixPtr));

  const IOReturn qRc = queues_.open(this, loop, &PianoAwdlInterface::onTxEthernet, this);
  if (qRc != kIOReturnSuccess) return failActivate(5u, qRc);

  IOSkywalkPacketQueue *qs[PianoAwdlQueues::kQueues]{};
  queues_.registrationQueues(qs);
  const IOReturn regRc = appleRegisterEthernet(this, &reg, qs, PianoAwdlQueues::kQueues,
                                               queues_.txPool(), queues_.rxPool(), 0u);
  if (regRc != kIOReturnSuccess) return failActivate(6u, regRc);
  registered_ = true;

  started_ = IO80211VirtualInterface::start(controller);
  if (!started_) return failActivate(7u, kIOReturnNotReady);

  // Populate IO80211Controller->_ivars+0xb38 card capabilities (kCapDualBand / kCapAwdl) before
  // BSD attach so IO80211AWDLPeerManager::configure() validates dual-band AWDL channels.
  appleLoadCardCapabilities(reinterpret_cast<IO80211Controller *>(controller), this);

  ether_addr readback{};
  const IOReturn addrRc = getHardwareAddress(&readback);
  if (addrRc != kIOReturnSuccess || memcmp(&readback, &mac_, sizeof(mac_)) != 0) {
    return failActivate(8u, addrRc != kIOReturnSuccess ? addrRc : kIOReturnIOError);
  }

  setProperty("IOBuiltin", true);

  loop_ = loop;
  loop_->retain();

  rxLock_ = IOLockAlloc();
  rxRing_ = static_cast<piano_awdl::ActionRxRing *>(IOMallocZeroData(sizeof(piano_awdl::ActionRxRing)));
  rxWake_ = IOInterruptEventSource::interruptEventSource(this, &PianoAwdlInterface::onRxDrain);
  if (!rxLock_ || !rxRing_ || !rxWake_) {
    return failActivate(9u, kIOReturnNoMemory);
  }
  if (loop_->addEventSource(rxWake_) != kIOReturnSuccess) return failActivate(9u, kIOReturnNoMemory);
  rxWakeAdded_ = true;

  piano_wifi_awdl_ops ops{};
  ops.version = PIANO_WIFI_AWDL_VERSION;
  ops.radio_state = &PianoAwdlInterface::onRadioState;
  ops.rx_action = &PianoAwdlInterface::onActionRx;
  ops.rx_data = &PianoAwdlInterface::onDataRx;
  ops.channel_changed = &PianoAwdlInterface::onChannelChanged;
  ops.peer_state = &PianoAwdlInterface::onPeerState;
  radioAttached_ = (piano_wifi_awdl_attach(&ops, this) == 0);
  if (radioAttached_) pushRadioConfig(true);

  const IOReturn bsdGo = appleDeferBSD(this, false);
  if (bsdGo != kIOReturnSuccess) return failActivate(10u, bsdGo);

  registerService();
  publishDiagnostics();
  IOLog("PianoAwdlInterface: awdl0 activated (radio=%u)\n", unsigned(radioAttached_));
  return kIOReturnSuccess;
}

void PianoAwdlInterface::releaseRxResources()
{
  if (rxRing_) {
    IOFreeData(rxRing_, sizeof(*rxRing_));
    rxRing_ = nullptr;
  }
  if (rxLock_) {
    IOLockFree(rxLock_);
    rxLock_ = nullptr;
  }
}

void PianoAwdlInterface::retire()
{
  __atomic_store_n(&retiring_, true, __ATOMIC_RELEASE);

  if (radioAttached_) {
    pushRadioConfig(false);
    // Detach first so PianoWifi's gAwdlCallLock drains all in-flight callbacks (onPeerState/onActionRx/
    // onChannelChanged) and disables VDEV 1 (flushing/deleting all peers) before touching state_.peers.
    piano_wifi_awdl_detach(this);
    radioAttached_ = false;
    if (rxLock_) {
      IOLockLock(rxLock_);
      state_.peers.clear();
      IOLockUnlock(rxLock_);
    } else {
      state_.peers.clear();
    }
  }

  queues_.quiesce();

  // Stop the Apple virtual interface (terminating IOSkywalkNetworkBSDClient) before releasing
  // rxWake_ / rxLock_, so any concurrent enable()/disable()/configureIfnet() callback cannot UAF them.
  if (started_) {
    IO80211VirtualInterface::stop(controller_);
    started_ = false;
    registered_ = false;
  } else if (registered_) {
    appleDeregisterEthernet(this, 0u);
    registered_ = false;
  }

  if (rxWake_) {
    if (rxWakeAdded_ && loop_) loop_->removeEventSource(rxWake_);
    rxWakeAdded_ = false;
    rxWake_->release();
    rxWake_ = nullptr;
  }

  releaseRxResources();
  queues_.close();

  if (controller_ && controller_->isOpen(this)) controller_->close(this);
  if (attached_ && controller_) {
    detach(controller_);
    attached_ = false;
  }
  if (loop_) {
    loop_->release();
    loop_ = nullptr;
  }
  controller_ = nullptr;
}

// Skywalk TX submission callback (runs on loop_). Must never wedge; return non-zero on drop
// and PianoAwdlQueues::submit() always tail-drops and completes via txDone_.
int PianoAwdlInterface::onTxEthernet(void *context, const uint8_t *frame, uint32_t length)
{
  auto *self = static_cast<PianoAwdlInterface *>(context);
  if (!self || __atomic_load_n(&self->retiring_, __ATOMIC_ACQUIRE) ||
      !self->radioAttached_ || !__atomic_load_n(&self->radioReady_, __ATOMIC_ACQUIRE)) {
    if (self) __atomic_fetch_add(&self->txDataDrop_, 1u, __ATOMIC_RELAXED);
    return -1;
  }

  uint8_t dstMac[6]{};
  uint16_t etherType = 0u;
  const uint8_t *payload = nullptr;
  uint32_t payloadLen = 0u;
  if (!piano_awdl::parseEthernetTx(frame, length, dstMac, etherType, payload, payloadLen)) {
    __atomic_fetch_add(&self->txDataDrop_, 1u, __ATOMIC_RELAXED);
    return -1;
  }

  const int rc = piano_wifi_awdl_send_data(dstMac, etherType, payload, payloadLen);
  if (rc == 0) {
    __atomic_fetch_add(&self->txDataOk_, 1u, __ATOMIC_RELAXED);
  } else {
    __atomic_fetch_add(&self->txDataDrop_, 1u, __ATOMIC_RELAXED);
  }
  return rc;
}

// PianoWifi ladder callbacks: copy/flag and wake workLoop without blocking or re-entering PianoWifi.
void PianoAwdlInterface::onRadioState(void *ctx, int ready, const uint8_t *)
{
  auto *self = static_cast<PianoAwdlInterface *>(ctx);
  if (!self || __atomic_load_n(&self->retiring_, __ATOMIC_ACQUIRE)) return;
  __atomic_store_n(&self->radioReady_, ready != 0, __ATOMIC_RELEASE);
  __atomic_store_n(&self->pendingRadioEvent_, ready ? 2u : 1u, __ATOMIC_RELEASE);
  if (self->rxWake_) self->rxWake_->interruptOccurred(nullptr, nullptr, 0);
}

void PianoAwdlInterface::onActionRx(void *ctx, const piano_wifi_awdl_rx_action *meta,
                                       const uint8_t *frame, uint32_t length)
{
  auto *self = static_cast<PianoAwdlInterface *>(ctx);
  if (!self || __atomic_load_n(&self->retiring_, __ATOMIC_ACQUIRE) ||
      !meta || !frame || !self->rxLock_ || !self->rxRing_) {
    return;
  }
  const uint64_t fwTsUs = meta->has_hw_tsf ? meta->rx_tsf : meta->host_ts_us;
  IOLockLock(self->rxLock_);
  const bool pushed = self->rxRing_->push(frame, length, meta->channel, meta->rssi_dbm, fwTsUs, meta->host_ts_us);
  IOLockUnlock(self->rxLock_);
  if (pushed && self->rxWake_) self->rxWake_->interruptOccurred(nullptr, nullptr, 0);
}

void PianoAwdlInterface::onDataRx(void *ctx, const piano_wifi_awdl_rx_data *meta,
                                     const uint8_t *payload, uint32_t length)
{
  auto *self = static_cast<PianoAwdlInterface *>(ctx);
  if (!self || __atomic_load_n(&self->retiring_, __ATOMIC_ACQUIRE) ||
      !meta || length > piano_awdl::kMaxPayloadBytes) {
    if (self) __atomic_fetch_add(&self->rxDataDrop_, 1u, __ATOMIC_RELAXED);
    return;
  }
  if (self->queues_.enqueueRxParts(meta->dst_mac, meta->src_mac, meta->ether_type, payload, length)) {
    __atomic_fetch_add(&self->rxDataOk_, 1u, __ATOMIC_RELAXED);
  } else {
    __atomic_fetch_add(&self->rxDataDrop_, 1u, __ATOMIC_RELAXED);
  }
}

void PianoAwdlInterface::onChannelChanged(void *ctx, uint32_t, uint8_t channel, uint8_t)
{
  auto *self = static_cast<PianoAwdlInterface *>(ctx);
  if (!self || __atomic_load_n(&self->retiring_, __ATOMIC_ACQUIRE)) return;
  if (channel != 0u) __atomic_store_n(&self->radioChannel_, uint32_t(channel), __ATOMIC_RELEASE);
}

void PianoAwdlInterface::onPeerState(void *ctx, const uint8_t mac[6], int active)
{
  auto *self = static_cast<PianoAwdlInterface *>(ctx);
  if (!self || __atomic_load_n(&self->retiring_, __ATOMIC_ACQUIRE) || !mac || !self->rxLock_) return;
  IOLockLock(self->rxLock_);
  if (active) {
    (void)self->state_.peers.add(mac);
  } else {
    (void)self->state_.peers.remove(mac);
  }
  IOLockUnlock(self->rxLock_);
}

// Runs on loop_: drains radio_state transitions (s2idle recovery) and queued Action RX frames.
void PianoAwdlInterface::onRxDrain(OSObject *owner, IOInterruptEventSource *, int)
{
  auto *self = static_cast<PianoAwdlInterface *>(owner);
  if (!self || __atomic_load_n(&self->retiring_, __ATOMIC_ACQUIRE)) return;

  const bool syncReq = __atomic_exchange_n(&self->syncNeeded_, false, __ATOMIC_ACQ_REL);
  const uint32_t radioEv = __atomic_exchange_n(&self->pendingRadioEvent_, 0u, __ATOMIC_ACQ_REL);
  if (radioEv == 1u) {
    // Radio went down (e.g. s2idle suspend): clear transient peers and report link down.
    if (self->rxLock_) {
      IOLockLock(self->rxLock_);
      self->state_.peers.clear();
      IOLockUnlock(self->rxLock_);
    }
    self->syncQueuesAndLink();
    self->publishDiagnostics();
  } else if (radioEv == 2u) {
    // Radio came back up (e.g. s2idle resume): re-push active config and saved PSF/MIF templates.
    if (self->radioAttached_) {
      self->pushRadioConfig(true);
      self->pushSyncFrame();
      self->pushMifFrame();
    }
    self->syncQueuesAndLink();
    self->publishDiagnostics();
  } else if (syncReq) {
    self->syncQueuesAndLink();
    self->publishDiagnostics();
  }

  if (!self->rxLock_ || !self->rxRing_) return;
  for (;;) {
    IOLockLock(self->rxLock_);
    const bool got = piano_awdl::takeActionRx(self->state_, *self->rxRing_);
    IOLockUnlock(self->rxLock_);
    if (!got) break;

    auto &slot = self->rxRing_->drainScratch;
    // Register newly discovered unicast AWDL peer (<= 8 cap) with PianoWifi.
    const uint8_t *srcMac = slot.actHdr + 0x00u;
    if (self->radioAttached_ && piano_awdl::isValidUnicastMac(srcMac) &&
        memcmp(srcMac, self->mac_.octet, 6u) != 0) {
      bool inserted = false;
      IOLockLock(self->rxLock_);
      (void)self->state_.peers.add(srcMac, &inserted);
      IOLockUnlock(self->rxLock_);
      if (inserted) (void)piano_wifi_awdl_add_peer(srcMac, 0u);
    }

    mbuf_t m = nullptr;
    unsigned int maxChunks = 2u;
    if (mbuf_allocpacket(MBUF_DONTWAIT, slot.bodyLen, &maxChunks, &m) == 0 && m) {
      if (mbuf_copyback(m, 0, slot.bodyLen, slot.body, MBUF_DONTWAIT) == 0) {
        appleBpfTapInput(self, m, piano_awdl::kBpfTapTypeAction, slot.actHdr, piano_awdl::kActFrmHdrBytes);
        ++self->rxInjected_;
      } else {
        ++self->rxMbufFail_;
      }
      mbuf_freem(m);
    } else {
      ++self->rxMbufFail_;
    }
  }
}

void PianoAwdlInterface::requestDatapathSync()
{
  if (__atomic_load_n(&retiring_, __ATOMIC_ACQUIRE)) return;
  if (loop_ && loop_->inGate()) {
    syncQueuesAndLink();
    publishDiagnostics();
    return;
  }
  __atomic_store_n(&syncNeeded_, true, __ATOMIC_RELEASE);
  if (rxWake_) rxWake_->interruptOccurred(nullptr, nullptr, 0);
}

void PianoAwdlInterface::syncQueuesAndLink()
{
  if (!__atomic_load_n(&bsdUp_, __ATOMIC_ACQUIRE) || __atomic_load_n(&retiring_, __ATOMIC_ACQUIRE)) return;

  const bool enabled = appleInterfaceIsEnabled(this);
  const bool radioOk = __atomic_load_n(&radioReady_, __ATOMIC_ACQUIRE);

  ether_addr hw{};
  if (enabled && getHardwareAddress(&hw) == kIOReturnSuccess && piano_awdl::isNonZeroMac(hw.octet) &&
      memcmp(&hw, &mac_, sizeof(mac_)) != 0) {
    mac_ = hw;
    pushRadioConfig(true);
    pushSyncFrame();
    pushMifFrame();
  }

  const auto act = piano_awdl::planDatapathSync(enabled, radioOk, queuesEnabled_, linkReportedUp_);
  if (act.enableQueues) {
    queues_.enableQueues();
    queuesEnabled_ = true;
  } else if (act.disableQueues) {
    queues_.disableQueues();
    queuesEnabled_ = false;
  }

  // Re-check MTU and offload flags after Skywalk netif/flowswitch attach or queue enable;
  // configureAwdlIfnet() is a no-op once MTU=1500 and offload/TSO/CSUM bits are already clear.
  if (enabled) configureAwdlIfnet(static_cast<ifnet_t>(appleBSDInterface(this)));

  if (act.reportLinkUp) {
    const uint32_t link = IFM_AVALID | IFM_ACTIVE;
    const IOReturn rc = appleReportLinkStatus(this, link, piano_awdl::kMediaWifiAuto);
    if (rc == kIOReturnSuccess) {
      linkReportedUp_ = true;
      (void)appleReportLinkQuality(this, kLqmGood);
    } else {
      IOLog("PianoAwdlInterface: reportLinkStatus(up) failed (0x%x)\n", unsigned(rc));
    }
  } else if (act.reportLinkDown) {
    (void)appleReportLinkStatus(this, IFM_AVALID, piano_awdl::kMediaWifiAuto);
    linkReportedUp_ = false;
  }
}

void PianoAwdlInterface::pushRadioConfig(bool active)
{
  if (!radioAttached_) return;
  piano_wifi_awdl_config cfg{};
  piano_awdl::buildRadioConfig(state_, mac_.octet, active, cfg);
  if (piano_wifi_awdl_configure(&cfg) == 0) {
    ++radioCfgPushed_;
  }
}

void PianoAwdlInterface::pushSyncFrame()
{
  if (!radioAttached_ || state_.syncTemplateLen == 0u) return;
  const uint32_t flen = piano_awdl::buildAwdlActionFrame(
      state_, mac_.octet, piano_awdl::kBroadcastMac, piano_awdl::kAwdlSubtypePsf,
      state_.syncTemplate, state_.syncTemplateLen, actionTxScratch_, sizeof(actionTxScratch_));
  if (flen > 0u && piano_wifi_awdl_set_sync_template(actionTxScratch_, flen,
                                                     piano_awdl::kDefaultPsfIntervalMs) == 0) {
    ++radioTplPushed_;
  }
}

void PianoAwdlInterface::pushMifFrame()
{
  if (!radioAttached_) return;
  if (state_.mifTemplateLen == 0u) {
    (void)piano_wifi_awdl_set_mif_template(nullptr, 0u, 0u);
    return;
  }
  const uint32_t flen = piano_awdl::buildAwdlActionFrame(
      state_, mac_.octet, state_.mifDstMac, piano_awdl::kAwdlSubtypeMif,
      state_.mifTemplate, state_.mifTemplateLen, actionTxScratch_, sizeof(actionTxScratch_));
  if (flen > 0u && piano_wifi_awdl_set_mif_template(actionTxScratch_, flen,
                                                    piano_awdl::kDefaultPsfIntervalMs) == 0) {
    ++radioMifPushed_;
  }
}

void PianoAwdlInterface::publishDiagnostics()
{
  if (__atomic_load_n(&retiring_, __ATOMIC_ACQUIRE)) return;
  char ctrlText[160]{};
  uint32_t late = 0u;
  if (rxLock_) {
    IOLockLock(rxLock_);
    piano_awdl::formatSummary(state_, ctrlText, sizeof(ctrlText));
    if (rxRing_) late = rxRing_->late;
    IOLockUnlock(rxLock_);
  } else {
    piano_awdl::formatSummary(state_, ctrlText, sizeof(ctrlText));
  }
  setProperty("PianoAwdlControl", ctrlText);

  const auto qst = queues_.statistics();
  char dpText[240]{};
  snprintf(dpText, sizeof(dpText),
           "bsd=%u q_en=%u lnk=%u radio=%u rch=%u cfg=%u tpl=%u mif=%u inj=%u late=%u mbuf_err=%u tx=%u/%u rx=%u/%u qtx=%u/%u qrx=%u/%u",
           unsigned(__atomic_load_n(&bsdUp_, __ATOMIC_ACQUIRE)), unsigned(queuesEnabled_), unsigned(linkReportedUp_),
           unsigned(radioAttached_ && __atomic_load_n(&radioReady_, __ATOMIC_ACQUIRE)),
           __atomic_load_n(&radioChannel_, __ATOMIC_ACQUIRE),
           radioCfgPushed_, radioTplPushed_, radioMifPushed_, rxInjected_, late, rxMbufFail_,
           __atomic_load_n(&txDataOk_, __ATOMIC_RELAXED), __atomic_load_n(&txDataDrop_, __ATOMIC_RELAXED),
           __atomic_load_n(&rxDataOk_, __ATOMIC_RELAXED), __atomic_load_n(&rxDataDrop_, __ATOMIC_RELAXED),
           qst.txAccepted, qst.txDropped, qst.rxDelivered, qst.rxDropped);
  setProperty("PianoAwdlDatapath", dpText);
}

// ---------------------------------------------------------------------- Slot 504: setMacAddress
IOReturn PianoAwdlInterface::setMacAddress(ether_addr &addr)
{
  if (!piano_awdl::isNonZeroMac(addr.octet)) return kIOReturnBadArgument;
  // Keep IOSkywalkEthernetInterface's stored hardware address aligned so syncQueuesAndLink()
  // does not revert a direct setMacAddress() rotation back to a stale address.
  if (!syncingHwAddr_) {
    ether_addr hw{};
    if (getHardwareAddress(&hw) != kIOReturnSuccess || memcmp(&hw, &addr, sizeof(addr)) != 0) {
      syncingHwAddr_ = true;
      (void)setHardwareAddress(&addr);
      syncingHwAddr_ = false;
    }
  }
  if (memcmp(&addr, &mac_, sizeof(mac_)) == 0) return kIOReturnSuccess;
  mac_ = addr;
  pushRadioConfig(true);
  pushSyncFrame();
  pushMifFrame();
  publishDiagnostics();
  return kIOReturnSuccess;
}

// ---------------------------------------------------- Slots 521-584: IO80211AWDLProtocol pure virtuals
IOReturn PianoAwdlInterface::getSSID(apple80211_ssid_data *) { return kIOReturnUnsupported; }
IOReturn PianoAwdlInterface::getCHANNEL(apple80211_channel_data *) { return kIOReturnUnsupported; }
IOReturn PianoAwdlInterface::getBSSID(apple80211_bssid_data *) { return kIOReturnUnsupported; }
IOReturn PianoAwdlInterface::getSTATE(apple80211_state_data *) { return kIOReturnUnsupported; }

IOReturn PianoAwdlInterface::getAWDL_SYNC_PARAMS(apple80211_awdl_sync_params *arg)
{ return piano_awdl::handleGetSyncParams(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::getAWDL_SYNC_ENABLED(apple80211_awdl_sync_enabled *arg)
{ return piano_awdl::handleGetSyncEnabled(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::getAWDL_EXTENSION_STATE_MACHINE_PARAMETERS(
    apple80211_awdl_extension_state_machine_parameter *arg)
{ return piano_awdl::handleGetExtensionParams(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::getAWDL_ELECTION_ID(apple80211_awdl_election_id *arg)
{ return piano_awdl::handleGetElectionId(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::getAWDL_ELECTION_METRIC(apple80211_awdl_election_metric *arg)
{ return piano_awdl::handleGetElectionMetric(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::getAWDL_SYNCHRONIZATION_CHANNEL_SEQUENCE(
    apple80211_awdl_sync_channel_sequence *arg)
{ return piano_awdl::handleGetChanSeq(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::getPEER_CACHE_MAXIMUM_SIZE(apple80211_peer_cache_maximum_size *arg)
{ return piano_awdl::handleGetPeerCacheMaxSize(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::getAWDL_MASTER_CHANNEL(apple80211_awdl_master_channel *arg)
{ return piano_awdl::handleGetMasterChannel(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::getAWDL_SYNC_STATE(apple80211_awdl_sync_state *arg)
{ return piano_awdl::handleGetSyncState(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::getAWDL_ELECTION_RSSI_THRESHOLDS(apple80211_awdl_election_rssi_thresholds *arg)
{ return piano_awdl::handleGetElectionRssiThresholds(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::getAWDL_PRESENCE_MODE(apple80211_awdl_presence_mode *arg)
{ return piano_awdl::handleGetPresenceMode(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::getAWDL_ELECTION_PARAMS(apple80211_awdl_election_params *arg)
{ return piano_awdl::handleGetElectionParams(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::getAWDL_DEVICE_CAPABILITIES(apple80211_awdl_device_capabilities *)
{ return kIOReturnUnsupported; }

IOReturn PianoAwdlInterface::getAWDL_SECONDARY_MASTER_CHANNEL(apple80211_awdl_secondary_master_channel *arg)
{ return piano_awdl::handleGetSecondaryMasterChannel(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::getAWDL_AF_TX_MODE(apple80211_awdl_af_tx_mode *arg)
{ return piano_awdl::handleGetAfTxMode(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::getAWDL_MIN_RATE(apple80211_awdl_min_rate *arg)
{ return piano_awdl::handleGetMinRate(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::getAWDL_ENCRYPTION_TYPE(apple80211_encrypt *arg)
{ return piano_awdl::handleGetEncryptionType(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::getAWDL_TXCAL_PERIOD(apple80211_awdl_txcal_period *) { return kIOReturnUnsupported; }
IOReturn PianoAwdlInterface::getAWDL_DEV_STATS(apple80211_awdl_dev_stats *) { return kIOReturnUnsupported; }
IOReturn PianoAwdlInterface::getAWDL_DFSP_CONFIG(apple80211_awdl_dfsp_config *) { return kIOReturnUnsupported; }
IOReturn PianoAwdlInterface::getAWDL_CCA(apple80211_awdl_cca *) { return kIOReturnUnsupported; }

IOReturn PianoAwdlInterface::getAWDL_AF_SECONDARY_PAYLOAD_CAPABILITIES(apple80211_awdl_cap *arg)
{ return piano_awdl::handleGetSecondaryPayloadCaps(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::getLLW_PARAMS(apple80211_llw_params *) { return kIOReturnUnsupported; }

IOReturn PianoAwdlInterface::setSSID(apple80211_ssid_data *) { return kIOReturnUnsupported; }
IOReturn PianoAwdlInterface::setCHANNEL(apple80211_channel_data *) { return kIOReturnUnsupported; }

IOReturn PianoAwdlInterface::setAWDL_SYNC_PARAMS(apple80211_awdl_sync_params *arg)
{ return piano_awdl::handleSetSyncParams(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::setAWDL_SYNC_ENABLED(apple80211_awdl_sync_enabled *arg)
{
  if (!piano_awdl::handleSetSyncEnabled(state_, arg)) return kIOReturnBadArgument;
  pushRadioConfig(true);
  publishDiagnostics();
  return kIOReturnSuccess;
}

IOReturn PianoAwdlInterface::setAWDL_EXTENSION_STATE_MACHINE_PARAMETERS(
    apple80211_awdl_extension_state_machine_parameter *arg)
{ return piano_awdl::handleSetExtensionParams(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::setAWDL_ELECTION_ID(apple80211_awdl_election_id *arg)
{
  if (!piano_awdl::handleSetElectionId(state_, arg)) return kIOReturnBadArgument;
  pushSyncFrame();
  pushMifFrame();
  return kIOReturnSuccess;
}

IOReturn PianoAwdlInterface::setAWDL_BSSID(apple80211_awdl_bssid *arg)
{
  if (!piano_awdl::handleSetBssid(state_, arg)) return kIOReturnBadArgument;
  pushRadioConfig(true);
  pushSyncFrame();
  pushMifFrame();
  return kIOReturnSuccess;
}

IOReturn PianoAwdlInterface::setAWDL_ELECTION_METRIC(apple80211_awdl_election_metric *arg)
{
  if (!piano_awdl::handleSetElectionMetric(state_, arg)) return kIOReturnBadArgument;
  pushSyncFrame();
  pushMifFrame();
  return kIOReturnSuccess;
}

IOReturn PianoAwdlInterface::setAWDL_SYNCHRONIZATION_CHANNEL_SEQUENCE(
    apple80211_awdl_sync_channel_sequence *arg)
{
  if (!piano_awdl::handleSetChanSeq(state_, arg)) return kIOReturnBadArgument;
  pushRadioConfig(true);
  return kIOReturnSuccess;
}

IOReturn PianoAwdlInterface::setAWDL_MASTER_CHANNEL(apple80211_awdl_master_channel *arg)
{
  if (!piano_awdl::handleSetMasterChannel(state_, arg)) return kIOReturnBadArgument;
  pushRadioConfig(true);
  pushSyncFrame();
  pushMifFrame();
  return kIOReturnSuccess;
}

IOReturn PianoAwdlInterface::setAWDL_SYNC_STATE(apple80211_awdl_sync_state *arg)
{
  if (!piano_awdl::handleSetSyncState(state_, arg)) return kIOReturnBadArgument;
  pushSyncFrame();
  pushMifFrame();
  return kIOReturnSuccess;
}

IOReturn PianoAwdlInterface::setAWDL_ELECTION_RSSI_THRESHOLDS(apple80211_awdl_election_rssi_thresholds *arg)
{ return piano_awdl::handleSetElectionRssiThresholds(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::setAWDL_PRESENCE_MODE(apple80211_awdl_presence_mode *arg)
{
  if (!piano_awdl::handleSetPresenceMode(state_, arg)) return kIOReturnBadArgument;
  pushRadioConfig(true);
  pushSyncFrame();
  pushMifFrame();
  return kIOReturnSuccess;
}

IOReturn PianoAwdlInterface::setPEER_CACHE_CONTROL(apple80211_peer_cache_control *arg)
{ return piano_awdl::handleSetPeerCacheControl(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::setAWDL_OOB_REQUEST(apple80211_awdl_oob_request *arg)
{
  uint8_t dstMac[6]{};
  const uint8_t *payload = nullptr;
  uint16_t payloadLen = 0u;
  if (!piano_awdl::handleSetOobRequest(state_, arg, dstMac, payload, payloadLen)) {
    return kIOReturnBadArgument;
  }
  if (radioAttached_) {
    const uint32_t flen = piano_awdl::buildAwdlActionFrame(
        state_, mac_.octet, dstMac, piano_awdl::kAwdlSubtypeMif,
        payload, payloadLen, actionTxScratch_, sizeof(actionTxScratch_));
    if (flen > 0u) (void)piano_wifi_awdl_send_action(actionTxScratch_, flen);
  }
  return kIOReturnSuccess;
}

IOReturn PianoAwdlInterface::setAWDL_SYNC_FRAME_TEMPLATE(apple80211_awdl_sync_frame_template *arg)
{
  if (!piano_awdl::handleSetSyncFrameTemplate(state_, arg)) return kIOReturnBadArgument;
  pushSyncFrame();
  publishDiagnostics();
  return kIOReturnSuccess;
}

IOReturn PianoAwdlInterface::setAWDL_ELECTION_PARAMS(apple80211_awdl_election_params *arg)
{
  if (!piano_awdl::handleSetElectionParams(state_, arg)) return kIOReturnBadArgument;
  pushSyncFrame();
  pushMifFrame();
  return kIOReturnSuccess;
}

IOReturn PianoAwdlInterface::setAWDL_PEER_TRAFFIC_REGISTRATION(apple80211_awdl_peer_traffic_registration *arg)
{ return piano_awdl::handleSetPeerTrafficReg(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::setAWDL_SECONDARY_MASTER_CHANNEL(apple80211_awdl_secondary_master_channel *arg)
{
  if (!piano_awdl::handleSetSecondaryMasterChannel(state_, arg)) return kIOReturnBadArgument;
  pushRadioConfig(true);
  pushSyncFrame();
  pushMifFrame();
  return kIOReturnSuccess;
}

IOReturn PianoAwdlInterface::setAWDL_AF_TX_MODE(apple80211_awdl_af_tx_mode *arg)
{ return piano_awdl::handleSetAfTxMode(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::setAWDL_MIN_RATE(apple80211_awdl_min_rate *arg)
{ return piano_awdl::handleSetMinRate(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::setAWDL_ENCRYPTION_KEYS(apple80211_key *) { return kIOReturnUnsupported; }

IOReturn PianoAwdlInterface::setAWDL_ENCRYPTION_TYPE(apple80211_encrypt *arg)
{ return piano_awdl::handleSetEncryptionType(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::setAWDL_OOB_AUTO_REQUEST(apple80211_awdl_oob_request *arg)
{
  if (!piano_awdl::handleSetOobAutoRequest(state_, arg)) return kIOReturnBadArgument;
  pushMifFrame();
  publishDiagnostics();
  return kIOReturnSuccess;
}

IOReturn PianoAwdlInterface::setAWDL_TXCAL_PERIOD(apple80211_awdl_txcal_period *) { return kIOReturnUnsupported; }

IOReturn PianoAwdlInterface::setAWDL_AWDL_ADVERTISERS(awdl_peer_advert_add *arg)
{ return piano_awdl::handleSetAwdlAdvertisers(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::setAWDL_DFSP_CONFIG(apple80211_awdl_dfsp_config *) { return kIOReturnUnsupported; }
IOReturn PianoAwdlInterface::setAWDL_DFSP_UCSA_CONFIG(apple80211_awdl_dfsp_ucsa_config *) { return kIOReturnUnsupported; }
IOReturn PianoAwdlInterface::setCOMPANION_SKYWALK_IF_CREATE(apple80211_companion_skywalk_if_create *) { return kIOReturnUnsupported; }
IOReturn PianoAwdlInterface::setAWDL_OOB_SEC_PAYLOAD_REQUEST(apple80211_awdl_af_sec_payload_request *) { return kIOReturnUnsupported; }
IOReturn PianoAwdlInterface::setLLW_PARAMS(apple80211_llw_params *) { return kIOReturnUnsupported; }
IOReturn PianoAwdlInterface::setTX_RATE(apple80211_tx_rate *) { return kIOReturnUnsupported; }

IOReturn PianoAwdlInterface::setP2P_COEX_PROTECTION(apple80211_p2p_coex_protection *arg)
{ return piano_awdl::handleSetP2pCoexProtection(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::setPSF_DWELL(apple80211_awdl_psf_dwell_params *arg)
{ return piano_awdl::handleSetPsfDwell(state_, arg) ? kIOReturnSuccess : kIOReturnBadArgument; }

IOReturn PianoAwdlInterface::setAWDL_CONFIG(apple80211_awdl_config_request *) { return kIOReturnUnsupported; }
IOReturn PianoAwdlInterface::setAWDL_RTG_PEER_STATS_CONFIG(apple80211_rtg_peer_stats_cfg *) { return kIOReturnUnsupported; }
IOReturn PianoAwdlInterface::setAGGRESSIVE_EDCA(apple80211_aggressive_edca *) { return kIOReturnUnsupported; }
