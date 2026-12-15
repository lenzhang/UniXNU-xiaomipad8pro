// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifiAwdl: milestone M1 of the AWDL port (docs/drivers/wifi-awdl.md), included once by PianoWifiEthernet.cpp after
// PianoWifiEthernet's class: the macOS control plane of `awdl0` and the discovery callbacks. Off unless `piano-wifi-awdl=1`
// (default 0): PianoWifi80211::start then spawns
//   PianoWifiAwdl           an IOEthernetController, a child of en0's controller (IOClassNameOverride IO80211Controller), whose
//                           interface is
//   PianoWifiAwdlInterface  an IOEthernetInterface subclass (getNamePrefix "awdl"; IFEF_AWDL_MASK 0x3e0000; subfamily Wi-Fi;
//                           IO80211VirtualInterfaceRole "AirLink"; IOClassNameOverride IO80211P2PInterface; kIOMediumIEEE80211Auto;
//                           NativeSandboxGrantProcess), and its clients
//   PianoWifiAwdlUc         IOUserClient selectors 0..7 of 27.3's IO80211 (selector 5 answers 1: the event pipe), the 64 KiB
//                           read-only ring (clientMemoryForType 1) and 16 KiB read-write state (type 2), sendAsyncResult64.
// The IOCTL table, the EV 46/48/195 payloads and the 48-byte ring records are WifiAwdlCore.h / WifiAwdlIoucRing.h (host-tested in
// tests/awdl_core_host.cpp, awdl_ring_host.cpp). PianoWifi's ladder owns the radio and calls back here after draining RX.
#pragma once
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>   // clock_get_calendar_microtime: the ring records' stamp
#include <net/if_dl.h>   // sockaddr_dl: the neighbour announcements
#include <sys/kauth.h>   // kauth_cred_issuser: the legacy ioctl's SET gate
#include "PianoWifiAwdlAbi.h"
#include "PianoWifiUcTransport.h"
#include "WifiAwdlCore.h"

// The family's exported non-virtual members (the same labels as PianoWifi80211.h's declarations of them).
extern "C" bool piano_netif_set_subtype(IONetworkInterface *netif, unsigned int subfamily)
    __asm__("__ZN18IONetworkInterface19setInterfaceSubTypeEj");
extern "C" bool piano_netif_set_flags(IONetworkInterface *netif, unsigned short flags, unsigned short clear)
    __asm__("__ZN18IONetworkInterface8setFlagsEtt");

namespace pianowifi {
namespace awdl {
constexpr uint32_t kEflagsAwdlMask = 0x003e0000u;   // IFEF_LOCALNET_PRIVATE|IFEF_IPV6_ND6ALT|IFEF_RESTRICTED_RECV|IFEF_AWDL|IFEF_NOACKPRI
constexpr uint32_t kScratchBytes = 0x3000;          // the largest GET answer served (peer database 0x2e60) plus headroom
constexpr uint32_t kUcSelRequest = 0, kUcSelUseIouc = 1, kUcSelAsync = 2, kUcSelPipeInit = 3, kUcSelPipeHalt = 4,
                   kUcSelUsePipe = 5, kUcSelRequestBig = 6, kUcSelDkSupport = 7, kUcSelMax = 8;
constexpr uint32_t kMemRing = 1, kMemState = 2;
// The selector structures of 27.3's IO80211 (the same facts as PianoWifi80211Uc.h's kUc*, which is included later).
constexpr uint32_t kReqSmall = 0x3c30, kReqLarge = 0x3c030, kReqCmdAt = 0, kReqLenAt = 4, kReqDataAt = 8, kReqNameAt = 0x3c08,
                   kReqTypeAt = 0x3c18, kReqValAt = 0x3c1c;
static_assert(sizeof(sheng_awdl_iouc_ring_state) <= SHENG_AWDL_IOUC_STATE_BYTES, "the ring's offsets fit the state page");
}  // namespace awdl
}  // namespace pianowifi

class PianoWifiAwdl;

// ---- the user client -----------------------------------------------------------------------------------------------------------
// The selectors of 27.3's IO80211 on awdl0 (docs/drivers/wifi-awdl.md): 0 request (structure 0x3c30), 1 useIOUC (1), 2 register the
// async notification, 3 start the event pipe, 4 halt it, 5 useEventPipe (1 here; en0's client answers 0), 6 request (0x3c030),
// 7 DriverKit support (0). clientMemoryForType 1 is the 64 KiB ring (read-only), 2 the 16 KiB state (read-write).
class PianoWifiAwdlUc : public IOUserClient {
  OSDeclareDefaultStructors(PianoWifiAwdlUc)

  PianoWifiAwdl *fOwner = nullptr;   // retained
  task_t fTask = nullptr;
  uint32_t fType = 0, fSeen = 0;
  uint64_t fCalls = 0;
  bool fClosed = false;

  IOReturn request(IOExternalMethodArguments *args, bool large, uint32_t &answered, uint32_t &requestType);

 public:
  bool initWithOwner(PianoWifiAwdl *owner, task_t task, uint32_t type);
  // The async notification (sendAsyncResult64 is the user client's to call): the owner wakes the reader through these.
  static IOReturn wake(OSAsyncReference64 ref)
  {
    io_user_reference_t none[1] = {0};
    return sendAsyncResult64(ref, kIOReturnSuccess, none, 0);
  }
  static void dropAsync(OSAsyncReference64 ref) { releaseAsyncReference64(ref); }
  IOReturn clientClose() override;
  void free() override;
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *dispatch, OSObject *target,
                          void *reference) override;
  IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
};

class PianoWifiAwdlInterface : public IOEthernetInterface {
  OSDeclareDefaultStructors(PianoWifiAwdlInterface)

 public:
  PianoWifiAwdl *fAwdl = nullptr;   // the controller (not retained: the interface is its client and dies first)
  const char *getNamePrefix() const override { return "awdl"; }
  IOReturn attachToDataLinkLayer(IOOptionBits options, void *parameter) override;
  SInt32 performCommand(IONetworkController *controller, unsigned long cmd, void *arg0, void *arg1) override;
  using IOEthernetInterface::newUserClient;
  IOReturn newUserClient(task_t owningTask, void *security, UInt32 type, OSDictionary *properties,
                         IOUserClient **handler) override;
};

class PianoWifiAwdl : public IOEthernetController {
  OSDeclareDefaultStructors(PianoWifiAwdl)

  friend class PianoWifiAwdlUc;
  friend class PianoWifiAwdlInterface;
  IOWorkLoop *fWorkLoop = nullptr;
  IOLock *fLock = nullptr;
  IOLock *fTxLock = nullptr;
  PianoWifiAwdlInterface *fInterface = nullptr;
  IONetworkMedium *fMedium = nullptr;
  IOEthernetAddress fAddress = {};
  uint8_t fParentMac[6] = {};
  sheng_awdl_ioctl_state *fSt = nullptr;   // heap (5 KiB): the dispatcher's state, serialized by fLock
  sheng_awdl_nodes *fNodes = nullptr;      // real-peer IPv6 ND6ALT presence/absence tracker (ifnet_notice_node_*)
  uint8_t *fScratch = nullptr;             // the request/answer buffer of one IOCTL (heap: the kext's frames stay small)
  uint8_t *fTxBuf = nullptr;               // heap 1514 B TX copy buffer for outputPacket (serialized by fTxLock)
  IOBufferMemoryDescriptor *fRingMem = nullptr, *fStateMem = nullptr;
  uint8_t *fRing = nullptr;
  volatile sheng_awdl_iouc_ring_state *fRingState = nullptr;
  uint16_t fRingSeq = 0;
  OSAsyncReference64 fAsyncRef = {};
  bool fAsyncSet = false, fPipeActive = false, fLinkActive = false, fWakeDue = false;
  bool fLastSyncEnabled = false, fLastMaster = false;
  bool fQuiesce = false;
  uint64_t fIoctls = 0, fEventsPosted = 0, fEventsDropped = 0, fNodeEvents = 0;
  uint64_t fTxDataFrames = 0, fTxDataDrops = 0, fRxDataFrames = 0, fRxDataDrops = 0;
  uint32_t fOpens = 0, fClients = 0;
  bool fStopping = false;

  static void actionRx(void *ctx, const pw_awdl_action_meta *meta, const uint8_t *body, size_t len);
  static void stateChanged(void *ctx, const pw_awdl_status *status);
  static void sequenceChanged(void *ctx);
  static void dataRx(void *ctx, const uint8_t *eth, size_t len);
  void wakeReader();
  void postEvent(uint32_t code, const void *payload, size_t len);   // the ring record + the async wake
  void drainNodeEvents(bool stopping = false);   // ifnet_notice_node_presence/absence outside every lock

 protected:
  bool createWorkLoop() override
  {
    fWorkLoop = IOWorkLoop::workLoop();
    return fWorkLoop != nullptr;
  }
  void free() override;

 public:
  static bool enabled();   // boot-arg piano-wifi-awdl=1
  static PianoWifiAwdl *spawn(IOService *parent, const uint8_t parentMac[6]);   // retained, or null
  IOWorkLoop *getWorkLoop() const override { return fWorkLoop; }
  bool initWithParent(const uint8_t parentMac[6]);
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  IONetworkInterface *createInterface() override;
  bool configureInterface(IONetworkInterface *netif) override;
  IOReturn getHardwareAddress(IOEthernetAddress *address) override
  {
    *address = fAddress;
    return kIOReturnSuccess;
  }
  IOReturn enable(IONetworkInterface *) override { return kIOReturnSuccess; }
  IOReturn disable(IONetworkInterface *) override { return kIOReturnSuccess; }
  UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }
  UInt32 outputPacket(mbuf_t packet, void *) override;
  IOReturn setPromiscuousMode(bool) override { return kIOReturnSuccess; }
  IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
  IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }
  // One Apple80211 request, any thread: `buf` is a kernel buffer of `cap` bytes (the SET payload in, the GET answer out).
  int request(bool set, int32_t type, int32_t *val, uint32_t *length, uint8_t *buf, uint32_t cap);
  bool ringMemory(uint32_t type, IOOptionBits *options, IOMemoryDescriptor **memory);
  IOReturn setAsync(const io_user_reference_t *ref, uint32_t count);
  void setPipe(bool on);
  void noteUc(const char *what, uint32_t selector, uint32_t a, uint32_t b, IOReturn rc);
};
OSDefineMetaClassAndStructors(PianoWifiAwdlInterface, IOEthernetInterface)
OSDefineMetaClassAndStructors(PianoWifiAwdl, IOEthernetController)

// ---- the controller --------------------------------------------------------------------------------------------------------

bool PianoWifiAwdl::enabled()
{
  uint32_t on = 0;
  return PE_parse_boot_argn("piano-wifi-awdl", &on, sizeof on) && on == 1;
}

bool PianoWifiAwdl::initWithParent(const uint8_t parentMac[6])
{
  if (!IOEthernetController::init(nullptr)) return false;
  memcpy(fParentMac, parentMac, 6);
  return true;
}

// The child of en0's controller: attach and start; the caller keeps the returned reference (and terminates it at its own stop).
PianoWifiAwdl *PianoWifiAwdl::spawn(IOService *parent, const uint8_t parentMac[6])
{
  PianoWifiAwdl *awdl = OSTypeAlloc(PianoWifiAwdl);
  if (!awdl) return nullptr;
  if (!awdl->initWithParent(parentMac) || !awdl->attach(parent)) {
    awdl->release();
    return nullptr;
  }
  if (!awdl->start(parent)) {
    awdl->detach(parent);
    awdl->release();
    return nullptr;
  }
  return awdl;
}

IONetworkInterface *PianoWifiAwdl::createInterface()
{
  PianoWifiAwdlInterface *netif = OSTypeAlloc(PianoWifiAwdlInterface);
  if (netif && !netif->init(this)) {
    netif->release();
    netif = nullptr;
  }
  if (netif) netif->fAwdl = this;
  return netif;
}

// Before the interface registers: its Wi-Fi subfamily, role, class name, grant and (by default) the whole BSD identity, so a
// racing wifip2pd or InterfaceNamer finds "awdl0" complete (piano-wifi-awdl-name=0 leaves the naming to InterfaceNamer).
bool PianoWifiAwdl::configureInterface(IONetworkInterface *netif)
{
  if (!IOEthernetController::configureInterface(netif)) return false;
  if (!piano_netif_set_flags(netif, IFF_UP, 0)) return false;
  const bool subtype = piano_netif_set_subtype(netif, 3 /* IFNET_SUBFAMILY_WIFI */);
  netif->setProperty("IO80211VirtualInterfaceRole", "AirLink");
  netif->setProperty("IOClassNameOverride", "IO80211P2PInterface");
  netif->setProperty("NativeSandboxGrantProcess", "airportd,wifip2pd,sharingd,wifivelocityd,rapportd");
  netif->setProperty(kIOBuiltin, true);
  netif->setProperty(kIOPrimaryInterface, false);
  uint32_t name = 1;
  PE_parse_boot_argn("piano-wifi-awdl-name", &name, sizeof name);
  if (name) {
    OSString *ifname = OSString::withCString("awdl0");
    OSNumber *unit = OSNumber::withNumber(0ULL, 32);
    if (ifname && unit) {
      netif->setProperty(kIOBSDNameKey, ifname);
      netif->setProperty("BSD Name", ifname);
      netif->setProperty("IOInterfaceName", ifname);
      netif->setProperty("IOInterfaceNamePrefix", "awdl");
      netif->setProperty("IOInterfaceUnit", unit);
    }
    OSSafeReleaseNULL(ifname);
    OSSafeReleaseNULL(unit);
  }
  note("awdl0: the interface is a Wi-Fi one (subfamily 3 %s), IO80211VirtualInterfaceRole AirLink, IOClassNameOverride "
       "IO80211P2PInterface, grant airportd,wifip2pd,sharingd,wifivelocityd,rapportd, BSD identity %s",
       subtype ? "taken" : "REFUSED", name ? "preassigned awdl0" : "left to InterfaceNamer");
  return true;
}

bool PianoWifiAwdl::start(IOService *provider)
{
  using namespace pianowifi::awdl;
  if (!IOEthernetController::start(provider)) return false;
  fLock = IOLockAlloc();
  fTxLock = IOLockAlloc();
  fSt = static_cast<sheng_awdl_ioctl_state *>(IOMallocZeroData(sizeof(sheng_awdl_ioctl_state)));
  fNodes = static_cast<sheng_awdl_nodes *>(IOMallocZeroData(sizeof(sheng_awdl_nodes)));
  fScratch = static_cast<uint8_t *>(IOMallocZeroData(kScratchBytes));
  fTxBuf = static_cast<uint8_t *>(IOMallocZeroData(PW_AWDL_MAX_ETH_FRAME));
  fRingMem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared),
                                                         SHENG_AWDL_IOUC_RING_BYTES, PAGE_SIZE);
  fStateMem = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared),
                                                          SHENG_AWDL_IOUC_STATE_BYTES, PAGE_SIZE);
  if (!fLock || !fTxLock || !fSt || !fNodes || !fScratch || !fTxBuf || !fRingMem || !fStateMem) {
    note("awdl0: no memory for the control/data plane: not started");
    return false;
  }
  fRing = static_cast<uint8_t *>(fRingMem->getBytesNoCopy());
  fRingState = static_cast<volatile sheng_awdl_iouc_ring_state *>(fStateMem->getBytesNoCopy());
  if (!fRing || !fRingState) return false;
  bzero(fRing, SHENG_AWDL_IOUC_RING_BYTES);
  bzero(const_cast<sheng_awdl_iouc_ring_state *>(fRingState), SHENG_AWDL_IOUC_STATE_BYTES);
  sheng_awdl_state_init(fSt, fParentMac);
  sheng_awdl_nodes_init(fNodes);
  memcpy(fAddress.bytes, fSt->mac, 6);
  fSt->election_metric = 50;
  // The medium: IEEE 802.11 auto, selected, so SIOCGIFMEDIA answers IFM_IEEE80211 while the link is inactive.
  OSDictionary *media = OSDictionary::withCapacity(1);
  IONetworkMedium *medium = IONetworkMedium::medium(IOMediumType(kIOMediumIEEE80211Auto), 0);
  if (!media || !medium || !IONetworkMedium::addMedium(media, medium) || !publishMediumDictionary(media)) {
    OSSafeReleaseNULL(media);
    OSSafeReleaseNULL(medium);
    note("awdl0: cannot publish the medium");
    return false;
  }
  media->release();
  fMedium = medium;
  setSelectedMedium(medium);
  setLinkStatus(kIONetworkLinkValid, medium, 0);
  setProperty("IOClassNameOverride", "IO80211Controller");
  setProperty("IO80211VirtualInterfaceRole", "AirLink");
  setProperty("NativeSandboxGrantProcess", "airportd,wifip2pd,sharingd,wifivelocityd,rapportd");
  setProperty(kIOBuiltin, true);
  setProperty("piano-wifi-awdl", true);
  if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&fInterface), false)) {
    OSSafeReleaseNULL(fMedium);
    note("awdl0: cannot attach the interface");
    return false;
  }
  const pw_awdl_events sink = {this, actionRx, stateChanged, sequenceChanged, dataRx};
  if (piano_wifi_awdl_attach(&sink)) {
    detachInterface(fInterface);
    OSSafeReleaseNULL(fInterface);
    OSSafeReleaseNULL(fMedium);
    return false;
  }
  fInterface->registerService(kIOServiceSynchronous);
  note("awdl0: discovery + data plane attached, ring %u + state %u bytes",
       unsigned(SHENG_AWDL_IOUC_RING_BYTES), unsigned(SHENG_AWDL_IOUC_STATE_BYTES));
  return true;
}

void PianoWifiAwdl::stop(IOService *provider)
{
  if (fLock) {
    IOLockLock(fLock);
    __atomic_store_n(&fStopping, true, __ATOMIC_RELEASE);
    fPipeActive = false;
    if (fAsyncSet) PianoWifiAwdlUc::dropAsync(fAsyncRef);
    fAsyncSet = false;
    sheng_awdl_nodes_clear(fNodes);
    IOLockUnlock(fLock);
    piano_wifi_awdl_detach(this); // callback barrier, with fLock released
    drainNodeEvents(true);        // wait for ioctl delivery and finish withdrawals before detachInterface
  }
  if (fInterface) {
    detachInterface(fInterface);
    OSSafeReleaseNULL(fInterface);
  }
  OSSafeReleaseNULL(fMedium);
  IOEthernetController::stop(provider);
}

void PianoWifiAwdl::free()
{
  OSSafeReleaseNULL(fRingMem);
  OSSafeReleaseNULL(fStateMem);
  if (fSt) IOFreeData(fSt, sizeof(sheng_awdl_ioctl_state));
  if (fNodes) IOFreeData(fNodes, sizeof(sheng_awdl_nodes));
  if (fScratch) IOFreeData(fScratch, pianowifi::awdl::kScratchBytes);
  if (fTxBuf) IOFreeData(fTxBuf, PW_AWDL_MAX_ETH_FRAME);
  if (fTxLock) IOLockFree(fTxLock);
  if (fLock) IOLockFree(fLock);
  fSt = nullptr;
  fNodes = nullptr;
  fScratch = nullptr;
  fTxBuf = nullptr;
  fTxLock = nullptr;
  fLock = nullptr;
  OSSafeReleaseNULL(fWorkLoop);
  IOEthernetController::free();
}

// The ladder holds the callback lock until we return. fLock serializes all writers and
// keeps the async send right alive through the nonblocking notification, including during stop.
void PianoWifiAwdl::wakeReader()
{
  if (fWakeDue && fAsyncSet && fPipeActive) (void)PianoWifiAwdlUc::wake(fAsyncRef);
  fWakeDue = false;
}

void PianoWifiAwdl::actionRx(void *ctx, const pw_awdl_action_meta *meta, const uint8_t *body, size_t len)
{
  auto *self = static_cast<PianoWifiAwdl *>(ctx);
  IOLockLock(self->fLock);
  size_t bytes = 0;
  if (!self->fStopping && self->fSt->sync_enabled &&
      sheng_awdl_build_af_rx_event(meta, body, len, self->fScratch, pianowifi::awdl::kScratchBytes, &bytes))
    self->postEvent(SHENG_A80211_EV_AWDL_AF_RX, self->fScratch, bytes);
  self->wakeReader();
  IOLockUnlock(self->fLock);
}

void PianoWifiAwdl::stateChanged(void *ctx, const pw_awdl_status *status)
{
  auto *self = static_cast<PianoWifiAwdl *>(ctx);
  IOLockLock(self->fLock);
  if (!self->fStopping && status) {
    sheng_awdl_nodes_update(self->fNodes, status);
    const bool en = status->enabled != 0;
    const bool master = status->is_master != 0;
    if (self->fSt->sync_enabled && (en != self->fLastSyncEnabled || master != self->fLastMaster)) {
      self->fLastSyncEnabled = en;
      self->fLastMaster = master;
      const uint32_t state = en ? (master ? 2u : 1u) : 0u;
      self->postEvent(SHENG_A80211_EV_AWDL_SYNC_STATE, &state, sizeof state);
      self->wakeReader();
    }
  }
  IOLockUnlock(self->fLock);
  self->drainNodeEvents();
}

void PianoWifiAwdl::sequenceChanged(void *ctx)
{
  auto *self = static_cast<PianoWifiAwdl *>(ctx);
  IOLockLock(self->fLock);
  if (!self->fStopping && self->fSt->sync_enabled) {
    self->postEvent(SHENG_A80211_EV_AWDL_CHAN_SEQ, nullptr, 0);
    self->wakeReader();
  }
  IOLockUnlock(self->fLock);
}

// Decapped 802.3 Ethernet frame from the AWDL data path -> awdl0 BSD interface (runs on Wi-Fi radio thread).
__attribute__((noinline)) void PianoWifiAwdl::dataRx(void *ctx, const uint8_t *eth, size_t len)
{
  auto *self = static_cast<PianoWifiAwdl *>(ctx);
  if (!self || !eth || len < 14 || len > PW_AWDL_MAX_ETH_FRAME) return;
  if (__atomic_load_n(&self->fStopping, __ATOMIC_ACQUIRE) || !self->fInterface) return;
  mbuf_t m = self->allocatePacket(uint32_t(len));
  if (m && mbuf_copyback(m, 0, len, eth, MBUF_DONTWAIT) != 0) {
    self->freePacket(m);
    m = nullptr;
  }
  if (!m) {
    ++self->fRxDataDrops;
    return;
  }
  self->fInterface->inputPacket(m, uint32_t(len));
  if (ifnet_t ifp = self->fInterface->getIfnet()) {
    pianowifi::skywalkAccount(ifnet_capabilities_supported(ifp), 1, uint64_t(len), [ifp](uint32_t p, uint64_t b) {
      ifnet_stat_increment_in(ifp, p, b > UINT32_MAX ? UINT32_MAX : uint32_t(b), 0);
    });
  }
  ++self->fRxDataFrames;
}

__attribute__((noinline)) UInt32 PianoWifiAwdl::outputPacket(mbuf_t packet, void *)
{
  if (!packet) return kIOReturnOutputDropped;
  const size_t len = mbuf_pkthdr_len(packet);
  if (len < 14 || len > PW_AWDL_MAX_ETH_FRAME || !fTxBuf || !fTxLock ||
      __atomic_load_n(&fStopping, __ATOMIC_ACQUIRE)) {
    freePacket(packet);
    ++fTxDataDrops;
    if (ifnet_t ifp = fInterface ? fInterface->getIfnet() : nullptr) ifnet_stat_increment_out(ifp, 0, 0, 1);
    return kIOReturnOutputDropped;
  }
  IOLockLock(fTxLock);
  const int copyErr = mbuf_copydata(packet, 0, len, fTxBuf);
  const int rc = copyErr == 0 ? piano_wifi_awdl_tx_data(fTxBuf, len) : -EINVAL;
  IOLockUnlock(fTxLock);
  freePacket(packet);
  ifnet_t ifp = fInterface ? fInterface->getIfnet() : nullptr;
  if (rc == 0) {
    ++fTxDataFrames;
    if (ifp) {
      pianowifi::skywalkAccount(ifnet_capabilities_supported(ifp), 1, uint64_t(len), [ifp](uint32_t p, uint64_t b) {
        ifnet_stat_increment_out(ifp, p, b > UINT32_MAX ? UINT32_MAX : uint32_t(b), 0);
      });
    }
    return kIOReturnOutputSuccess;
  }
  ++fTxDataDrops;
  if (ifp) ifnet_stat_increment_out(ifp, 0, 0, 1);
  return rc == -ENOBUFS ? UInt32(ENOBUFS) : kIOReturnOutputDropped;
}

void PianoWifiAwdl::postEvent(uint32_t code, const void *payload, size_t len)
{
  clock_sec_t sec = 0;
  clock_usec_t usec = 0;
  clock_get_calendar_microtime(&sec, &usec);
  if (!fClients || !fPipeActive || !fRing || !fRingState ||
      !sheng_awdl_iouc_ring_write(fRing, SHENG_AWDL_IOUC_RING_BYTES, fRingState, &fRingSeq, code, "awdl0", payload, len,
                                  uint64_t(sec), uint64_t(usec))) {
    ++fEventsDropped;
    return;
  }
  ++fEventsPosted;
  fWakeDue = true;
}

// IPv6 neighbours: awdl0 carries IFEF_IPV6_ND6ALT, so a peer's fe80:: address is reachable only once the driver announces it.
void PianoWifiAwdl::drainNodeEvents(bool stopping)
{
  static_assert(AF_LINK == PW_AWDL_AF_LINK, "AF_LINK matches ABI");
  sheng_awdl_node_event ev[8];
  IOLockLock(fLock);
  while (stopping && fNodes->draining)
    IOLockSleep(fLock, &fNodes->draining, THREAD_UNINT);
  if ((!stopping && fStopping) || !sheng_awdl_nodes_begin_drain(fNodes)) {
    IOLockUnlock(fLock);
    return;
  }
  for (;;) {
    const uint32_t n = sheng_awdl_nodes_take_events(fNodes, ev, 8);
    if (!n) {
      fNodes->draining = 0;
      if (fStopping) IOLockWakeup(fLock, &fNodes->draining, false);
      IOLockUnlock(fLock);
      return;
    }
    IOLockUnlock(fLock);
    ifnet_t ifp = fInterface ? fInterface->getIfnet() : nullptr;
    for (uint32_t i = 0; ifp && i < n; i++) {
      struct sockaddr_dl sdl;
      bzero(&sdl, sizeof sdl);
      sdl.sdl_len = sizeof sdl;
      sdl.sdl_family = AF_LINK;
      sdl.sdl_index = uint16_t(ifnet_index(ifp));
      sdl.sdl_type = PW_AWDL_IFT_ETHER;   // IFT_ETHER (net/if_types.h is not in the kext headers)
      sdl.sdl_alen = 6;
      memcpy(LLADDR(&sdl), ev[i].mac, 6);
      if (ev[i].kind == SHENG_AWDL_NODE_PRESENT) {
        uint8_t srvinfo[48] = {};
        (void)ifnet_notice_node_presence(ifp, reinterpret_cast<struct sockaddr *>(&sdl), ev[i].rssi,
                                         PW_AWDL_NODE_LQM_GOOD, PW_AWDL_NODE_NPM_GOOD, srvinfo);
      } else {
        (void)ifnet_notice_node_absence(ifp, reinterpret_cast<struct sockaddr *>(&sdl));
      }
      ++fNodeEvents;
    }
    IOLockLock(fLock);
  }
}

int PianoWifiAwdl::request(bool set, int32_t type, int32_t *val, uint32_t *length, uint8_t *buf, uint32_t cap)
{
  if (!fSt || !fLock) return EIO;
  sheng_awdl_ops ops = {};
  ops.ctx = this;
  ops.configure = [](void *, int en, uint32_t mode, const uint8_t *mac) { return piano_wifi_awdl_configure(en, mode, mac); };
  ops.set_chanseq = [](void *, const uint16_t *f, size_t n) { return piano_wifi_awdl_set_chanseq(f, n); };
  ops.status_get = [](void *, pw_awdl_status *s) { piano_wifi_awdl_status_get(s); };
  ops.country_get = [](void *, char cc[3]) { piano_wifi_awdl_country_get(cc); };
  ops.sleep_quiesce = [](void *ctx) {
    piano_wifi_awdl_configure(0, 0, nullptr);
    static_cast<PianoWifiAwdl *>(ctx)->fQuiesce = true;
  };
  ops.post_event = [](void *ctx, uint32_t code, const void *p, size_t n) {
    static_cast<PianoWifiAwdl *>(ctx)->postEvent(code, p, n);
  };
  ops.set_link = [](void *ctx, int up) { static_cast<PianoWifiAwdl *>(ctx)->fLinkActive = up != 0; };
  ops.wake_worker = [](void *) { piano_wifi_awdl_wake_worker(); };
  ops.tx_action = [](void *, const uint8_t *da, uint32_t freq, const uint8_t *p, size_t n) {
    return piano_wifi_awdl_tx_action(da, freq, p, n);
  };
  ops.set_service_tlvs = [](void *, const uint8_t *p, size_t n) { return piano_wifi_awdl_set_service_tlvs(p, n); };
  ops.set_election_params = [](void *, const pw_awdl_election_params *p) { return piano_wifi_awdl_set_election_params(p); };
  ops.presence_done = [](void *ctx, const uint8_t mac[6], const pw_awdl_status *status) {
    sheng_awdl_nodes_ppp_done(static_cast<PianoWifiAwdl *>(ctx)->fNodes, mac, status);
  };
  const sheng_awdl_errnos err = {EINVAL, EOPNOTSUPP};
  IOLockLock(fLock);
  if (fStopping) {
    IOLockUnlock(fLock);
    return ENXIO;
  }
  ++fIoctls;
  const bool wasActive = fLinkActive;
  const int rc = sheng_awdl_handle_ioctl(fSt, &ops, &err, set, type, val, length, buf, cap);
  if (!fSt->sync_enabled || fQuiesce) {
    sheng_awdl_nodes_clear(fNodes);
    fLastSyncEnabled = false;
    fLastMaster = false;
  }
  wakeReader();
  const bool quiesce = fQuiesce, linkNow = fLinkActive;
  fQuiesce = false;
  IONetworkMedium *medium = linkNow != wasActive ? fMedium : nullptr;
  if (medium) medium->retain();
  IOLockUnlock(fLock);
  if (quiesce) piano_wifi_awdl_sleep_quiesce();
  if (medium) {
    setLinkStatus(linkNow ? (kIONetworkLinkValid | kIONetworkLinkActive) : kIONetworkLinkValid, medium, 0);
    medium->release();
  }
  drainNodeEvents();
  return rc;
}

IOReturn PianoWifiAwdl::setAsync(const io_user_reference_t *ref, uint32_t count)
{
  if (!count || count > sizeof fAsyncRef / sizeof *ref) return kIOReturnBadArgument;
  IOLockLock(fLock);
  if (fStopping) {
    IOLockUnlock(fLock);
    return kIOReturnNotReady;
  }
  if (fAsyncSet) PianoWifiAwdlUc::dropAsync(fAsyncRef);
  memset(fAsyncRef, 0, sizeof fAsyncRef);
  memcpy(fAsyncRef, ref, count * sizeof *ref);
  fAsyncSet = true;
  IOLockUnlock(fLock);
  return kIOReturnSuccess;
}

// Selector 3 starts the pipe: both offsets rewind, so a reader that attaches late never sees a stale record; selector 4 halts it.
void PianoWifiAwdl::setPipe(bool on)
{
  IOLockLock(fLock);
  if (on && !fStopping && fRingState) {
    fRingState->read_offset = 0;
    fRingState->write_offset = 0;
    fRingSeq = 0;
  }
  fPipeActive = on && !fStopping;
  IOLockUnlock(fLock);
}

bool PianoWifiAwdl::ringMemory(uint32_t type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
  IOBufferMemoryDescriptor *mem = type == pianowifi::awdl::kMemRing ? fRingMem : type == pianowifi::awdl::kMemState ? fStateMem : nullptr;
  if (!mem) return false;
  *options = type == pianowifi::awdl::kMemRing ? kIOMapReadOnly : 0;   // the ring is the kernel's to write; the state page is shared
  mem->retain();   // the caller of clientMemoryForType releases it
  *memory = mem;
  return true;
}

void PianoWifiAwdl::noteUc(const char *what, uint32_t selector, uint32_t a, uint32_t b, IOReturn rc)
{
  note("awdl0 user client: %s (selector %u, %u, %u) -> %#x [%llu ioctls, %llu events posted, %llu dropped]", what, selector, a, b,
       unsigned(rc), (unsigned long long)fIoctls, (unsigned long long)fEventsPosted, (unsigned long long)fEventsDropped);
}

OSDefineMetaClassAndStructors(PianoWifiAwdlUc, IOUserClient)

bool PianoWifiAwdlUc::initWithOwner(PianoWifiAwdl *owner, task_t task, uint32_t type)
{
  if (!owner || !IOUserClient::init()) return false;
  owner->retain();
  fOwner = owner;
  fTask = task;
  fType = type;
  return true;
}

IOReturn PianoWifiAwdlUc::clientClose()
{
  if (fOwner && !fClosed) {
    fClosed = true;
    IOLockLock(fOwner->fLock);
    if (fOwner->fClients) --fOwner->fClients;
    if (!fOwner->fClients) {
      fOwner->fPipeActive = false;
      if (fOwner->fAsyncSet) dropAsync(fOwner->fAsyncRef);
      fOwner->fAsyncSet = false;
    }
    IOLockUnlock(fOwner->fLock);
    fOwner->noteUc("closed", ~0u, uint32_t(fCalls), 0, kIOReturnSuccess);
  }
  terminate();
  return kIOReturnSuccess;
}

void PianoWifiAwdlUc::free()
{
  OSSafeReleaseNULL(fOwner);
  IOUserClient::free();
}

IOReturn PianoWifiAwdlUc::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
  if (!fOwner || !options || !memory) return kIOReturnBadArgument;
  const bool ok = fOwner->ringMemory(type, options, memory);
  fOwner->noteUc("clientMemoryForType", ~0u, uint32_t(type), 0, ok ? kIOReturnSuccess : kIOReturnUnsupported);
  return ok ? kIOReturnSuccess : kIOReturnUnsupported;
}

// One apple80211 request through selector 0/6: the five fields of the structure, the payload of a SET inline at +8 (what the
// 27.3 wrapper does, PianoWifi80211.h ucRequest), a GET's answer into the output, a SET's {length, value} pair back.
IOReturn PianoWifiAwdlUc::request(IOExternalMethodArguments *args, bool large, uint32_t &answered, uint32_t &requestType)
{
  using namespace pianowifi::a80211;
  using namespace pianowifi::awdl;
  const uint32_t offset = large ? kReqLarge - kReqSmall : 0, want = large ? kReqLarge : kReqSmall;
  IOMemoryDescriptor *inDesc = args->structureInputDescriptor;
  const uint8_t *inline_ = static_cast<const uint8_t *>(args->structureInput);
  const uint64_t inBytes = inDesc ? inDesc->getLength() : args->structureInputSize;
  if (inBytes < want || (!inDesc && !inline_)) return kIOReturnBadArgument;
  DescriptorPreparation<IOMemoryDescriptor> inPrep(inDesc, kIODirectionOut);
  if (!inPrep.ok()) return kIOReturnBadArgument;
  auto readIn = [&](uint64_t at, void *dst, uint32_t n) -> bool {
    if (at + n > inBytes) return false;
    if (inDesc) return inDesc->readBytes(at, dst, n) == n;
    memcpy(dst, inline_ + at, n);
    return true;
  };
  uint32_t cmd = 0, length = 0, type = 0;
  int32_t val = 0;
  uint8_t head[16], tail[0x18];
  if (!readIn(0, head, sizeof head) || !readIn(offset + kReqNameAt, tail, sizeof tail)) return kIOReturnBadArgument;
  memcpy(&cmd, head + kReqCmdAt, 4);
  memcpy(&length, head + kReqLenAt, 4);
  memcpy(&type, tail + (kReqTypeAt - kReqNameAt), 4);
  memcpy(&val, tail + (kReqValAt - kReqNameAt), 4);
  requestType = type;
  if (!ucCommandAccepted(cmd)) return kIOReturnBadArgument;
  const bool set = cmd == kUcSetCmd;
  const uint32_t cap = pianowifi::awdl::kScratchBytes;
  uint8_t *buf = static_cast<uint8_t *>(IOMallocZeroData(cap));
  if (!buf) return kIOReturnNoMemory;
  IOMemoryDescriptor *outDesc = args->structureOutputDescriptor;
  uint32_t outBytes = args->structureOutputSize;
  if (outDesc) {
    const IOByteCount n = outDesc->getLength();
    outBytes = n > UINT32_MAX ? UINT32_MAX : uint32_t(n);
    if (args->structureOutputDescriptorSize && args->structureOutputDescriptorSize < outBytes) outBytes = args->structureOutputDescriptorSize;
  }
  DescriptorPreparation<IOMemoryDescriptor> outPrep(outDesc, kIODirectionIn);
  IOReturn result = outPrep.ok() ? kIOReturnSuccess : kIOReturnBadArgument;
  const uint32_t want80211 = set ? length : (outBytes ? outBytes : length);
  uint32_t len = want80211 < cap ? want80211 : cap;
  if (result == kIOReturnSuccess && set && len && !readIn(kReqDataAt, buf, len)) result = kIOReturnBadArgument;
  if (result == kIOReturnSuccess) {
    const int e = fOwner->request(set, int32_t(type), &val, &len, buf, cap);
    if (e) {
      result = IOReturn(e > 0 ? e : -e);
    } else if (!set && len) {
      const uint32_t n = len < outBytes ? len : outBytes;
      if (outDesc && writeDescriptor(outDesc, outBytes, 0, buf, n)) { args->structureOutputDescriptorSize = n; answered = n; }
      else if (args->structureOutput && n <= args->structureOutputSize) { memcpy(args->structureOutput, buf, n); args->structureOutputSize = n; answered = n; }
    } else if (set) {
      const uint32_t pair[2] = {len, uint32_t(val)};
      if (outDesc && outBytes >= 8 && writeDescriptor(outDesc, outBytes, 0, pair, sizeof pair)) { args->structureOutputDescriptorSize = 8; answered = 8; }
      else if (args->structureOutput && args->structureOutputSize >= 8) { memcpy(args->structureOutput, pair, 8); args->structureOutputSize = 8; answered = 8; }
    }
  }
  IOFreeData(buf, cap);
  return result;
}

IOReturn PianoWifiAwdlUc::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *,
                                         void *)
{
  using namespace pianowifi::awdl;
  if (!fOwner || !args) return kIOReturnNotReady;
  ++fCalls;
  IOReturn result = kIOReturnUnsupported;
  uint32_t answered = 0, requestType = ~0u;
  switch (selector) {
  case kUcSelRequest:
  case kUcSelRequestBig:
    result = request(args, selector == kUcSelRequestBig, answered, requestType);
    break;
  case kUcSelUseIouc:
  case kUcSelUsePipe:
  case kUcSelDkSupport: {
    // One byte out: prefer this client (1), the event pipe (1: awdl0 only; en0 answers 0), no DriverKit (0).
    const uint8_t value = selector == kUcSelDkSupport ? 0 : 1;
    if (args->structureOutput && args->structureOutputSize >= 1) {
      *static_cast<uint8_t *>(args->structureOutput) = value;
      answered = 1;
      result = kIOReturnSuccess;
    } else if (args->scalarOutput && args->scalarOutputCount >= 1) {
      args->scalarOutput[0] = value;
      result = kIOReturnSuccess;
    } else {
      result = kIOReturnBadArgument;
    }
    break;
  }
  case kUcSelAsync:
    result = args->asyncWakePort != MACH_PORT_NULL && args->asyncReference ? fOwner->setAsync(args->asyncReference, args->asyncReferenceCount)
                                                                          : kIOReturnBadArgument;
    break;
  case kUcSelPipeInit:
    fOwner->setPipe(true);
    result = kIOReturnSuccess;
    break;
  case kUcSelPipeHalt:
    fOwner->setPipe(false);
    result = kIOReturnSuccess;
    break;
  default:
    break;
  }
  const bool first = selector < kUcSelMax && !(fSeen & (1u << selector));
  if (selector < kUcSelMax) fSeen |= 1u << selector;
  if (first || result != kIOReturnSuccess)
    fOwner->noteUc("selector", selector, requestType, answered, result);
  return result;
}

// ---- the interface -----------------------------------------------------------------------------------------------------------

// IFEF_AWDL_MASK after the ifnet exists (ifnet_awdl_check_eflags wants all of the mask's bits together).
IOReturn PianoWifiAwdlInterface::attachToDataLinkLayer(IOOptionBits options, void *parameter)
{
  const IOReturn rc = IOEthernetInterface::attachToDataLinkLayer(options, parameter);
  if (rc == kIOReturnSuccess) {
    ifnet_t ifp = getIfnet();
    const errno_t e = ifp ? ifnet_set_eflags(ifp, pianowifi::awdl::kEflagsAwdlMask, pianowifi::awdl::kEflagsAwdlMask) : EINVAL;
    note("awdl0: ifnet_set_eflags(IFEF_AWDL_MASK %#x) -> %d, eflags now %#x", pianowifi::awdl::kEflagsAwdlMask, int(e),
         ifp ? unsigned(ifnet_eflags(ifp)) : 0u);
  }
  return rc;
}

// The legacy half: apple80211 ioctls on the awdl0 socket (SIOCSA80211/SIOCGA80211), answered by the same dispatcher as the
// user client's selector 0. Everything else is the family's.
SInt32 PianoWifiAwdlInterface::performCommand(IONetworkController *controller, unsigned long cmd, void *arg0, void *arg1)
{
  using namespace pianowifi::a80211;
  if ((cmd != kSiocSA80211 && cmd != kSiocGA80211) || !fAwdl || !arg0) return IOEthernetInterface::performCommand(controller, cmd, arg0, arg1);
  const bool set = cmd == kSiocSA80211;
  Req *rq = static_cast<Req *>(arg0);
  if (set && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  const uint32_t cap = pianowifi::awdl::kScratchBytes;
  uint8_t *buf = static_cast<uint8_t *>(IOMallocZeroData(cap));
  if (!buf) return ENOMEM;
  uint32_t length = rq->length < cap ? rq->length : cap;
  int32_t val = rq->value;
  int e = 0;
  if (set && rq->data && length && (e = copyin(rq->data, buf, length))) {
    IOFreeData(buf, cap);
    return e;
  }
  e = fAwdl->request(set, rq->type, &val, &length, buf, cap);
  if (!e && !set && rq->data && length && length <= cap) e = copyout(buf, rq->data, length);
  if (!e) {
    rq->value = val;
    rq->length = length;
  }
  IOFreeData(buf, cap);
  return e;
}

IOReturn PianoWifiAwdlInterface::newUserClient(task_t owningTask, void *security, UInt32 type, OSDictionary *properties,
                                               IOUserClient **handler)
{
  if (type != 0 || !handler || !fAwdl) return IOEthernetInterface::newUserClient(owningTask, security, type, handler);
  PianoWifiAwdlUc *client = OSTypeAlloc(PianoWifiAwdlUc);
  if (!client || !client->initWithOwner(fAwdl, owningTask, uint32_t(type))) {
    OSSafeReleaseNULL(client);
    return kIOReturnNoMemory;
  }
  if (!client->attach(this) || !client->start(this)) {
    client->detach(this);
    client->release();
    return kIOReturnError;
  }
  IOLockLock(fAwdl->fLock);
  ++fAwdl->fOpens;
  ++fAwdl->fClients;
  IOLockUnlock(fAwdl->fLock);
  fAwdl->noteUc("opened", ~0u, uint32_t(type), 0, kIOReturnSuccess);
  *handler = client;
  return kIOReturnSuccess;
}


