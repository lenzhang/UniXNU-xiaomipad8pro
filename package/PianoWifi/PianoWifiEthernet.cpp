// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifiEthernet: the macOS side of the Wi-Fi path as docs/drivers/wifi.md section 5.2 B settles it — **an Ethernet-like
// interface, not a Wi-Fi one**: an IOEthernetController whose interface is the tablet's built-in primary en0, as a MacBook's
// Wi-Fi is. With PianoWifi's level 8 it carries the station's frames (802.3 both ways) through PianoWifi's network boundary
// (PianoWifiNet.h): it attaches with piano_wifi_net_attach_packets, its output goes to piano_wifi_net_send_packet, PianoWifi's
// thread hands it the received frames and the link's state (up once the port is authorized, down when the association ends).
// Managed EAP uses en0 before carrier, with EAPOL-Key on the privileged port throughout.
//
// Why a separate kext: the controller needs IONetworkingFamily, and PianoWifi — which owns the chip, the rails and the DMA
// window — needs nothing of it. Its provider is PianoWifi, the Wi-Fi function, which carries what a Mac's device tree carries
// on its Wi-Fi function (built-in, network-interface-unit-en = 0, local-mac-address) and registers at its start, before any
// firmware is there and whatever the radio does later. So the interface exists from the boot on, link down until the station's
// port opens:
//   - IONetworkInterface takes IOBuiltin from its controller's provider's built-in property, and IOPrimaryInterface is that
//     property with unit 0 (IONetworkingFamily IONetworkInterface.cpp, init and setUnitNumber);
//   - the kernel names it en0 as soon as the network stack is up (PianoIfSelfName.h, selfNameThread below), before configd
//     runs; the unit the provider reserves (network-interface-unit-en) is configd's InterfaceNamer's answer to the same
//     question, for a boot in which that request was refused, and keeps unit 0 from every other interface;
//   - IOTimeSyncClockManager takes its clock identifier from the first built-in Ethernet-class interface's MAC: at its start
//     if the interface is registered by then, else once the interface is published with its BSD name (IOTimeSyncFamily
//     IOTimeSyncClockManager::start, interfaceMatched, delayedClockIDLookup). clocksyncd, and WindowServer behind it, wait for
//     that clock, so login depends on this interface existing, never on the radio.
// It links against PianoWifi (a library dependency) for the boundary functions.
//
// The address: the provider's local-mac-address, the unit's own (PianoUnitMac.h: /chosen mac-address-wifi0, else made from
// the hardware serial); the station's virtual device takes the same one.
#include "../include/PianoDriverDefaults.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOBSD.h>   // kIOBSDNameKey
#include <kern/thread.h>   // the naming request waits for the network stack on its own kernel thread
#include <mach/mach_time.h>   // mach_absolute_time: the milliseconds of nowMs below
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <sys/sysctl.h>
#include <net/kpi_interface.h>
#include <net/if_private.h>   // IFNET_LQM_THRESH_*: the link quality's tiers, pinned to ours below
#include <net/if.h>   // IFF_UP, IFF_RUNNING
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"   // the family's headers mix anonymous enums
#define __PRIVATE_SPI__   // the shipped family uses IONetworkController's reserved slots 2-5
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkData.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IONetworkStats.h>
#include <IOKit/network/IOOutputQueue.h>   // kIOReturnOutputDropped
#pragma clang diagnostic pop
#include "../include/PianoIfSelfName.h"   // en0 takes unit 0 in the kernel, whatever configd's database holds (2026-12-05)
#include "PianoWifiNet.h"
#include "WifiLinkQuality.h"
#include "WifiTxPull.h"   // TX pull accounting, shared with tests/tx_pull_host.cpp
#include "WifiApple80211.h"   // kSheng*: the UniXNU-sheng binding bits, read where the medium is chosen (below; the class
                              // that acts on them is included at the end of this file)

// The k27 family's private SPI, called directly: the shipped family exports the symbols (the SDK header hides them), and a
// virtual re-declaration would call through a vtable slot that is not the family's. PianoUsbNet's pattern (oqStart...).
//   configureOutputPullModel(queueSlots, options, bufPool, bufSize, startDelayTimeoutUs): the family's driver queue and the
//   switch that makes it call outputStart instead of outputPacket (the classq's packets then give the sending socket the
//   flow advisory).
//   dequeueOutputPackets(maxCount, head, tail, &got, &bytes): takes a list of up to maxCount packets out of the family's
//   classq after the boundary has reserved room. Each packet is chained to the next by mbuf_nextpkt.
//   signalOutputThread(0): wakes the family's output thread, which calls outputStart again.
//   startOutputThread(0) / stopOutputThread(0): the output thread is born in state Init|Halted (the family's
//   IONetworkInterface constructor) and if_start_precheck returns early while Halted, so outputStart is never reached
//   until the driver starts the thread (this is why the pull boots showed outstart=0: configureOutputPullModel alone
//   does not run it). Pull-model drivers call startOutputThread when they are ready to send and stopOutputThread when
//   they stop. Names verified against the k27 KC's exports (out/k27/kc-k27-native.nm).
IOReturn ifaceConfigureOutputPullModel(IONetworkInterface *, UInt32, UInt32, UInt32, UInt32, UInt32)
    __asm("__ZN18IONetworkInterface24configureOutputPullModelEjjjjj");
IOReturn ifaceDequeueOutputPackets(IONetworkInterface *, UInt32, mbuf_t *, mbuf_t *, UInt32 *, UInt64 *)
    __asm("__ZN18IONetworkInterface20dequeueOutputPacketsEjPP6__mbufS2_PjPy");
IOReturn ifaceSignalOutputThread(IONetworkInterface *, UInt32) __asm("__ZN18IONetworkInterface18signalOutputThreadEj");
IOReturn ifaceStartOutputThread(IONetworkInterface *, UInt32) __asm("__ZN18IONetworkInterface17startOutputThreadEj");
IOReturn ifaceStopOutputThread(IONetworkInterface *, UInt32) __asm("__ZN18IONetworkInterface16stopOutputThreadEj");

namespace {
// The link speed en0 reports: this chip's 2x2 HE160 PHY rate. ifnet's baudrate, TCP's auto-tuning and the scheduler's queue
// sizes are built from it, so a 2.4 GHz 150 Mbps figure left them sized for a tenth of the radio's real width; macOS shows it too.
constexpr UInt64 kLinkSpeed = 2400ULL * 1000000ULL;
// How long the naming thread goes on asking once the network stack is there. The stack knows every interface registered before
// its own start by then, and the first request is accepted; the bound is the one the hand-over's request had.
constexpr uint32_t kSelfNameBudgetMs = 1000;

static_assert(pianowifi::kTxPullRingFull == ENOBUFS, "kTxPullRingFull is the full ring's answer (ENOBUFS)");
static_assert(pianowifi::kTxPullQueueSlots >= pianowifi::kTxPullBatch);

// The metric's tiers as the stack defines them (net/if_private.h) are the ones WifiLinkQuality.h names. The host tests compile
// that header alone, so this is where the two are held together.
static_assert(pianowifi::kLqmOff == IFNET_LQM_THRESH_OFF && pianowifi::kLqmUnknown == IFNET_LQM_THRESH_UNKNOWN &&
              pianowifi::kLqmAbort == IFNET_LQM_THRESH_ABORT &&
              pianowifi::kLqmMinimallyViable == IFNET_LQM_THRESH_MINIMALLY_VIABLE &&
              pianowifi::kLqmPoor == IFNET_LQM_THRESH_POOR && pianowifi::kLqmGood == IFNET_LQM_THRESH_GOOD,
              "the link quality tiers are the stack's");

// The TX pull model's counters (WifiTxPull.h): file-statics so machdep.piano_wifi_tx_pull_state reads them without holding
// on to a driver (PianoWifi.cpp's gNetSend* pattern). The family's output thread and PianoWifi's thread meet on them, so the
// kext reaches every field with __atomic builtins; mode and configured are fixed before the attach lets callbacks in.
// (sysctl.h's own SYSCTL_DECL(_machdep) gives sysctl__machdep_children; PianoWifi80211.h repeats it further down.)
pianowifi::TxPullModel gTxPull;
struct sysctl_oid gOidTxPullState;
bool gOidTxPullUp;

int sysctlTxPullState(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  pianowifi::TxPullModel snapshot;
  snapshot.configured = gTxPull.configured;
  snapshot.outputStartCalls = __atomic_load_n(&gTxPull.outputStartCalls, __ATOMIC_RELAXED);
  snapshot.dequeued = __atomic_load_n(&gTxPull.dequeued, __ATOMIC_RELAXED);
  snapshot.fullStops = __atomic_load_n(&gTxPull.fullStops, __ATOMIC_RELAXED);
  snapshot.signals = __atomic_load_n(&gTxPull.signals, __ATOMIC_RELAXED);
  snapshot.turns = __atomic_load_n(&gTxPull.turns, __ATOMIC_RELAXED);
  char line[192];
  const size_t n = snapshot.format(line, sizeof line);
  if (req->newptr) return EPERM;
  return SYSCTL_OUT(req, line, n + 1);
}

// PianoWifi's thread measures in milliseconds this way (its nowMs); the link quality's publish gate is stamped with it.
uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[300];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoWifiEthernet: %s\n", line);
}
}  // namespace

class PianoWifiEthernet : public IOEthernetController {
  OSDeclareDefaultStructors(PianoWifiEthernet)

  IOEthernetInterface *fInterface = nullptr;
  // A work loop of its own (PianoUsbNet's pattern). Boot 10g: without one the controller had its provider's (IOResources,
  // none), the family's command gate never ran, and en0 was UP and RUNNING in ifconfig while enable() was never called and
  // not one frame reached outputPacket.
  IOWorkLoop *fWorkLoop = nullptr;
  IOEthernetAddress fAddress = {};   // the provider's local-mac-address (start); the station's when a join names its own
  bool fAttached = false;
  UInt64 fTxFrames = 0, fTxDrops = 0, fRxFrames = 0, fRxDrops = 0, fLinkChanges = 0;
  // RX and link quality run on the radio thread. Stop waits for its callbacks.
  pianowifi::RxBatchStats fRxBatch;
  IONetworkStats *fNetworkStats = nullptr;
  int fPreviousQuality = 0;   // the interface's metric before ours: put back when the publish switch goes off
  unsigned fQualityIfindex = 0;
  pianowifi::LqmPublishGate fQualityGate;   // when the metric goes out again (WifiLinkQuality.h)
  // after boot 10f-c (the port open, en0 "link up", and not one frame of en0's ever handed to PianoWifi): why each output was
  // dropped, whether the stack brought the interface up at all, and the first frames each way (length, type, group bit)
  UInt64 fTxDown = 0, fTxSize = 0, fTxRefused = 0, fEnables = 0, fDisables = 0;
  int fLastRefusal = 0;
  unsigned fTxLogged = 0;
  void counters(const char *why);
  // Skywalk's interface counters (WifiLinkQuality.h skywalkAccount): the packets and bytes handed up, the packets sent.
  void skywalkIn(uint32_t packets, uint64_t bytes);
  void skywalkOut();
  // Success transfers the chain to the radio.
  int sendOutput(mbuf_t packet, uint64_t ticket, bool deferKick);
  bool receiveFrame(const uint8_t *frame, uint32_t length, mbuf_t packet);
  static int netPacketInput(void *ctx, const uint8_t *frame, uint32_t length, void *packet);
  void flushRxBatch();
  static void netBatchFinish(void *ctx, int enabled, int rssi);
  static void netLink(void *ctx, int up, const uint8_t *mac);
  static void netSent(void *ctx, int drained);   // the boundary's completions callback (PianoWifiNet.h v2)

 protected:
  // Called after the link state and selected medium are updated. The plain
  // Ethernet personality has no additional event work; PianoWifi80211 uses
  // the hook for the sheng event pair.
  virtual void linkChanged(bool) {}
  void syncRunning(bool authorized, bool force = false);

  // The link's medium, for PianoWifi80211 (the subclass included at the end of this file): the Ethernet one is always there,
  // the IEEE 802.11 one (piano-wifi-sheng bit 0x1, the UniXNU-sheng macOS fact: "the framework lists wireless interfaces by
  // this media type" — their en0's SIOCGIFMEDIA answer, ShengEthernet.cpp:271-277) beside it while the apple80211 front end
  // runs, and which of the two is the selected medium is a run-time switch (machdep.piano_wifi_sheng re-selects).
  IONetworkMedium *fMedium = nullptr;
  IONetworkMedium *fMedium11 = nullptr;
  bool fMedium11On = false;
  int fLinkState = PianoLinkDown;
  uint32_t fEapListeners = 0;
  int linkState() const { return __atomic_load_n(&fLinkState, __ATOMIC_ACQUIRE); }
  bool linkUp() const { return linkState() == PianoLinkData; }

 protected:   // PianoWifi80211's free() reaches the chain (the medium members above too: applyMedium re-selects them)
  bool createWorkLoop() override
  {
    fWorkLoop = IOWorkLoop::workLoop();
    return fWorkLoop != nullptr;
  }
  void free() override
  {
    OSSafeReleaseNULL(fWorkLoop);
    IOEthernetController::free();
  }

 public:
  IOWorkLoop *getWorkLoop() const override { return fWorkLoop; }
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  IOReturn getHardwareAddress(IOEthernetAddress *address) override
  {
    *address = fAddress;
    return kIOReturnSuccess;
  }
  IOReturn enable(IONetworkInterface *) override
  {
    ++fEnables;
    note("the interface is brought up (enable %llu): the stack may send now%s", fEnables, linkUp() ? "" : " (the link is down)");
    return kIOReturnSuccess;
  }
  IOReturn disable(IONetworkInterface *) override
  {
    ++fDisables;
    piano_wifi_net_interface_lost(this);
    note("the interface is taken down (disable %llu)", fDisables);
    return kIOReturnSuccess;
  }
  UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }
  // PianoWifi asks the chip for the checksums the stack leaves out, and marks the received ones it read as right. The IPv4
  // header's stays the stack's, as with ath12k (NETIF_F_HW_CSUM).
  IOReturn getChecksumSupport(UInt32 *mask, UInt32 family, bool) override
  {
    if (!mask) return kIOReturnBadArgument;
    *mask = family == kChecksumFamilyTCPIP ? kChecksumTCP | kChecksumUDP | kChecksumTCPIPv6 | kChecksumUDPIPv6 : 0;
    return family == kChecksumFamilyTCPIP ? kIOReturnSuccess : kIOReturnUnsupported;
  }
  IOReturn outputStart(IONetworkInterface *interface, IOOptionBits options) override;   // the pull model (the default)
  IOReturn setPromiscuousMode(bool) override { return kIOReturnSuccess; }
  IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
  IOReturn setMulticastList(IOEthernetAddress *, UInt32) override { return kIOReturnSuccess; }
};

OSDefineMetaClassAndStructors(PianoWifiEthernet, IOEthernetController)

void PianoWifiEthernet::counters(const char *why)
{
  ifnet_t ifp = fInterface ? fInterface->getIfnet() : nullptr;
  const uint32_t flags = ifp ? uint32_t(ifnet_flags(ifp)) : 0;
  OSString *name = fInterface ? OSDynamicCast(OSString, fInterface->getProperty(kIOBSDNameKey)) : nullptr;
  note("%s: %s (%s), interface flags %#x (up %u, running %u), enables %llu; out %llu sent, dropped %llu (link down %llu, "
       "size %llu, refused %llu, last %d); in %llu, dropped %llu",
       why, name ? name->getCStringNoCopy() : "no BSD name yet", ifp ? "attached to the network stack" : "not attached",
       flags, (flags & IFF_UP) ? 1u : 0u, (flags & IFF_RUNNING) ? 1u : 0u, fEnables, fTxFrames, fTxDrops, fTxDown, fTxSize,
       fTxRefused, fLastRefusal, fRxFrames, fRxDrops);
}

#ifdef IFCAP_SKYWALK
static_assert(pianowifi::kIfcapSkywalk == IFCAP_SKYWALK, "net/if.h IFCAP_SKYWALK");
#endif

void PianoWifiEthernet::skywalkIn(uint32_t packets, uint64_t bytes)
{
  ifnet_t ifp = fInterface ? fInterface->getIfnet() : nullptr;
  if (!ifp) return;
  pianowifi::skywalkAccount(ifnet_capabilities_supported(ifp), packets, bytes, [ifp](uint32_t p, uint64_t b) {
    ifnet_stat_increment_in(ifp, p, b > UINT32_MAX ? UINT32_MAX : uint32_t(b), 0);
  });
}

void PianoWifiEthernet::skywalkOut()
{
  ifnet_t ifp = fInterface ? fInterface->getIfnet() : nullptr;
  if (!ifp) return;
  pianowifi::skywalkAccount(ifnet_capabilities_supported(ifp), 1, 0, [ifp](uint32_t p, uint64_t) {
    ifnet_stat_increment_out(ifp, p, 0, 0);   // the bytes out are counted by the dequeue
  });
}

int PianoWifiEthernet::netPacketInput(void *ctx, const uint8_t *frame, uint32_t length, void *packet)
{
  return static_cast<PianoWifiEthernet *>(ctx)->receiveFrame(frame, length, static_cast<mbuf_t>(packet));
}

bool PianoWifiEthernet::receiveFrame(const uint8_t *frame, uint32_t length, mbuf_t m)
{
  if (!fInterface || !frame || length < 14 || length > PIANO_WIFI_NET_FRAME_MAX) {
    if (m) freePacket(m);
    return false;
  }
  if (!fInterface->getIfnet()) {
    if (m) freePacket(m);
    m = nullptr;
  } else if (!m) {
    // A borrowed frame must be copied before the radio reposts its buffer.
    m = allocatePacket(length);
    if (m && mbuf_copyback(m, 0, length, frame, MBUF_DONTWAIT) != 0) {
      freePacket(m);
      m = nullptr;
    }
  }
  const bool queued = m != nullptr;
  if (m) fInterface->inputPacket(m, length, IONetworkInterface::kInputOptionQueuePacket);
  if (fRxBatch.add(queued, length)) flushRxBatch();
  return queued;
}

void PianoWifiEthernet::flushRxBatch()
{
  if (!fRxBatch.pending) return;
  if (!fNetworkStats) {
    IONetworkData *data = fInterface->getNetworkData(kIONetworkStatsKey);
    if (data && data->getSize() == sizeof(IONetworkStats))
      fNetworkStats = static_cast<IONetworkStats *>(const_cast<void *>(data->getBuffer()));
  }
  const unsigned refused = fRxBatch.pending - fRxBatch.queued;
  // The family forwards changes in inputErrors when it next pushes packets to BSD.
  if (fNetworkStats) fNetworkStats->inputErrors += refused;
  const unsigned submitted = fRxBatch.queued ? fInterface->flushInputQueue() : 0;
  skywalkIn(submitted, fRxBatch.submittedBytes(submitted));
  const unsigned dropped = fRxBatch.finish(submitted);
  if (fNetworkStats) {
    fNetworkStats->inputPackets += submitted;
    fNetworkStats->inputErrors += dropped - refused;
  } else if (dropped) {
    if (ifnet_t ifp = fInterface->getIfnet()) ifnet_stat_increment_in(ifp, 0, 0, dropped);
  }
  fRxFrames += submitted;
  fRxDrops += dropped;
  if ((fRxBatch.batches <= 512 ? (fRxBatch.batches & 127) == 1 : (fRxBatch.batches & 16383) == 1) ||
      (dropped && fRxBatch.drops == dropped)) {
    const auto &s = fRxBatch.sizes;
    note("WifiLink RX batches=%llu largest=%u drops=%llu sizes 1=%llu 2=%llu 4=%llu 8=%llu 16=%llu 32=%llu 64=%llu",
         fRxBatch.batches, fRxBatch.largest, fRxBatch.drops, s[0], s[1], s[2], s[3], s[4], s[5], s[6]);
  }
}

void PianoWifiEthernet::netBatchFinish(void *ctx, int enabled, int rssi)
{
  auto *self = static_cast<PianoWifiEthernet *>(ctx);
  self->flushRxBatch();
  if (!enabled && !self->fQualityIfindex) return;
  ifnet_t ifp = self->fInterface ? self->fInterface->getIfnet() : nullptr;
  const unsigned index = ifp ? ifnet_index(ifp) : 0;
  const bool published = index && index == self->fQualityIfindex;
  if (!published) self->fQualityIfindex = 0;
  if (!index || (!enabled && !published)) return;
  const bool active = self->linkUp() && (ifnet_flags(ifp) & IFF_UP);
  const int metric = enabled ? pianowifi::linkQuality(active, rssi) : self->fPreviousQuality;
  // A tier the stack carries already goes out again at the period's end only, never once per poll.
  const uint64_t now = nowMs();
  if (enabled && published && !self->fQualityGate.due(now, metric)) return;
  const int previous = published ? self->fPreviousQuality : ifnet_link_quality(ifp);
  // XNU publishes KEV_DL_LINK_QUALITY_METRIC_CHANGED when the metric changes.
  if (!ifnet_set_link_quality(ifp, metric)) {
    const bool changed = !published || metric != self->fQualityGate.metric;
    self->fPreviousQuality = previous;
    self->fQualityIfindex = enabled ? index : 0;
    if (enabled) self->fQualityGate.taken(now, metric);
    if (changed || !enabled) note("WifiLink enabled=%d rssi=%d metric=%d", enabled, active ? rssi : 0, metric);
  } else if (enabled) {
    self->fQualityGate.refused(now);   // the interface is not fully attached: asked for again in a second at the soonest
  }
}

// The link's state, on PianoWifi's thread (and once from the attach).
void PianoWifiEthernet::netLink(void *ctx, int up, const uint8_t *mac)
{
  auto *self = static_cast<PianoWifiEthernet *>(ctx);
  if (!self) return;
  const bool now = up == PianoLinkData;
  // The station takes en0's address unless a join profile names one of its own (WifiProfile.h, mac=); en0 then takes the
  // station's, as a Mac's Wi-Fi interface takes a private address, so that its frames carry the source the station joined with.
  if (mac && now && memcmp(mac, self->fAddress.bytes, sizeof self->fAddress.bytes) != 0) {
    ifnet_t ifp = self->fInterface ? self->fInterface->getIfnet() : nullptr;
    const errno_t rc = ifp ? ifnet_set_lladdr(ifp, mac, sizeof self->fAddress.bytes) : ENXIO;
    if (!rc) memcpy(self->fAddress.bytes, mac, sizeof self->fAddress.bytes);
    note("the station's address is not the interface's (a join profile names its own): the interface %s (%d)",
         rc ? "cannot take it, its frames carry the wrong source" : "takes it", rc);
  }
  if (up == self->linkState()) { self->syncRunning(now); return; }
  __atomic_store_n(&self->fLinkState, up, __ATOMIC_RELEASE);
  ++self->fLinkChanges;
  IONetworkMedium *medium = (self->fMedium11On && self->fMedium11) ? self->fMedium11 : self->fMedium;
  self->setLinkStatus(now ? (kIONetworkLinkValid | kIONetworkLinkActive) : kIONetworkLinkValid, medium,
                      now ? kLinkSpeed : 0);
  self->syncRunning(now, true);
  self->linkChanged(now);
  // A link's up after the ring was cleared (netLinkSnapshot, which frees the slots without a completions turn) must
  // restart a pull the family may still hold stopped; an idle family only runs an outputStart that finds nothing.
  if (up != PianoLinkDown && gTxPull.active() && self->fInterface) ifaceSignalOutputThread(self->fInterface, 0);
  note("the link is %s", now ? "authorized" : up == PianoLinkEap ? "EAP only" : "down");
  self->counters(now ? "at the link's up" : up == PianoLinkEap ? "at EAP start" : "at the link's down");
}

// Family enable can set RUNNING while the station is still waiting for its
// first profile. A repeated down is also meaningful after late BSD attach or
// re-enable; repair only this bit, without changing administrative IFF_UP.
void PianoWifiEthernet::syncRunning(bool authorized, bool force)
{
  ifnet_t ifp = fInterface ? fInterface->getIfnet() : nullptr;
  if (ifp) {
    if (!force && ((ifnet_flags(ifp) & IFF_RUNNING) != 0) == authorized) return;
    ifnet_set_flags(ifp, authorized ? IFF_RUNNING : 0, IFF_RUNNING);
    const uint32_t flags = uint32_t(ifnet_flags(ifp));
    note("the authorized link set IFF_RUNNING=%u (PianoWifiBsdLinkV1 ifnet flags %#x; DHCP gate %s)", (flags & IFF_RUNNING) ? 1u : 0u, flags,
         (flags & IFF_RUNNING) ? "open" : "closed");
  }
}

int PianoWifiEthernet::sendOutput(mbuf_t packet, uint64_t ticket, bool deferKick)
{
  const size_t length = mbuf_pkthdr_len(packet);
  const bool up = linkState() != PianoLinkDown;
  uint8_t header[14];
  const bool log = up && fTxLogged < 6 && length >= sizeof header && length <= PIANO_WIFI_NET_FRAME_MAX &&
                   mbuf_copydata(packet, 0, sizeof header, header) == 0;
  const int rc = up ? piano_wifi_net_send_packet(packet, ticket, deferKick) : ENETDOWN;
  if (rc) freePacket(packet);
  if (log) {
    ++fTxLogged;
    note("out: frame %llu, %zu bytes, type %#06x, %s: %s (%d)", fTxFrames + fTxDrops + 1, length,
         unsigned(header[12] << 8 | header[13]), (header[0] & 1) ? "group addressed" : "unicast",
         rc ? "dropped" : "handed to PianoWifi", rc);
  }
  if (rc) {
    ++fTxDrops;
    if (rc == ENETDOWN) ++fTxDown;
    else if (rc == EMSGSIZE) ++fTxSize;
    else ++fTxRefused;
    fLastRefusal = rc;
    return rc;
  }
  skywalkOut();
  ++fTxFrames;
  if (fTxFrames <= 1024 ? (fTxFrames & 255) == 0 : (fTxFrames & 65535) == 0) counters("frames out");
  return 0;
}

// Stop before dequeueing when the TX ring has no room or the link is down.
// A batch reservation keeps concurrent writers from taking its slots.
// A transmit turn that frees space restarts
// the pull through netSent.
IOReturn PianoWifiEthernet::outputStart(IONetworkInterface *interface, IOOptionBits)
{
  __atomic_add_fetch(&gTxPull.outputStartCalls, 1ull, __ATOMIC_RELAXED);
  bool full = false;
  while (gTxPull.wantFrame(full)) {
    UInt32 maxCount = pianowifi::kTxPullBatch;
    const uint64_t ticket = piano_wifi_net_tx_reserve_batch(&maxCount);
    if (!ticket) {
      __atomic_add_fetch(&gTxPull.fullStops, 1ull, __ATOMIC_RELAXED);
      full = true;
      break;
    }
    mbuf_t head = nullptr, tail = nullptr;
    UInt32 got = 0;
    UInt64 bytes = 0;
    ifaceDequeueOutputPackets(interface, maxCount, &head, &tail, &got, &bytes);
    __atomic_add_fetch(&gTxPull.dequeued, got, __ATOMIC_RELAXED);
    for (mbuf_t packet = head; packet;) {
      const mbuf_t next = mbuf_nextpkt(packet);
      mbuf_setnextpkt(packet, nullptr);
      if (sendOutput(packet, ticket, got > 1) == pianowifi::kTxPullRingFull) full = true;
      packet = next;
    }
    piano_wifi_net_tx_cancel(ticket);
    if (full) __atomic_add_fetch(&gTxPull.fullStops, 1ull, __ATOMIC_RELAXED);
    if (!head) break;
  }
  return full ? kIOReturnNoResources : kIOReturnSuccess;
}

// PianoWifi's thread: a transmit turn freed at least one slot of the TX ring (once per turn, never per frame). One
// signalOutputThread per such turn while the pull is this boot's model: a full-ring stop and its restart can never miss
// each other, and an idle family only runs an outputStart that finds its classq empty.
void PianoWifiEthernet::netSent(void *ctx, int drained)
{
  auto *self = static_cast<PianoWifiEthernet *>(ctx);
  if (!self || !drained) return;
  __atomic_add_fetch(&gTxPull.turns, 1ull, __ATOMIC_RELAXED);
  if (!gTxPull.active()) return;
  __atomic_add_fetch(&gTxPull.signals, 1ull, __ATOMIC_RELAXED);
  if (self->fInterface) ifaceSignalOutputThread(self->fInterface, 0);
}

// en0 names itself (PianoIfSelfName.h). On its own thread: this driver starts inside PianoWifi's registration, which can come
// before IOBSD starts the network stack, so the wait for the stack has no bound of ours. The interface is retained by start() for
// this thread; a stop meanwhile only makes the request fail (the stack refuses an interface that is no longer published).
static void selfNameThread(void *arg, wait_result_t)
{
  IONetworkInterface *netif = static_cast<IONetworkInterface *>(arg);
  if (OSDictionary *matching = IOService::serviceMatching("IONetworkStack")) {
    IOService *stack = IOService::waitForMatchingService(matching);
    matching->release();
    OSSafeReleaseNULL(stack);
  }
  const pianoifname::Result r = pianoIfNameUnit0(netif, kSelfNameBudgetMs);
  note("PianoEn0SelfNameV1 %s: unit %d, %u request(s), %u ms after the network stack's start, last error %#x%s",
       pianoifname::outcomeName(r.outcome), int(r.unit), r.attempts, r.waitedMs, unsigned(r.lastError),
       (r.outcome == pianoifname::kNamedByUs || r.outcome == pianoifname::kAlreadyNamed) && r.unit != 0 ? " (NOT en0)" : "");
  netif->release();
  thread_terminate(current_thread());
}

bool PianoWifiEthernet::start(IOService *provider)
{
  if (!IOEthernetController::start(provider)) return false;
  // The address PianoWifi gives its function (PianoWifi::start always sets it), read before attachInterface publishes it.
  if (OSData *mac = OSDynamicCast(OSData, provider->getProperty("local-mac-address")))
    if (mac->getLength() == sizeof fAddress.bytes) memcpy(fAddress.bytes, mac->getBytesNoCopy(), sizeof fAddress.bytes);

  // The medium: Ethernet auto full duplex (what the interface has been until now), and — while the apple80211 front end runs
  // — an IEEE 802.11 auto one beside it, the UniXNU-sheng macOS-verified form (their en0's SIOCGIFMEDIA answer; the family
  // answers that ioctl from this dictionary, ShengEthernet.cpp:271-277). piano-wifi-sheng bit 0x1 selects the 802.11 one from
  // the start; both stay published either way, so the run-time switch (machdep.piano_wifi_sheng, PianoWifi80211::applyMedium)
  // only re-selects, never re-publishes.
  // Without piano-wifi-sheng the 802.11 medium is selected (kShengBootDefault, PianoWifiMediaDefaultV1); =0 keeps the Ethernet one.
  uint32_t apple80211On = 1, sheng = pianowifi::a80211::kShengBootDefault;
  PE_parse_boot_argn("piano-wifi-apple80211", &apple80211On, sizeof apple80211On);   // absent: on, as the probe gate reads it
  PE_parse_boot_argn("piano-wifi-sheng", &sheng, sizeof sheng);
  OSDictionary *media = OSDictionary::withCapacity(2);
  IONetworkMedium *medium = IONetworkMedium::medium(IOMediumType(kIOMediumEthernetAuto) | IOMediumType(kIOMediumOptionFullDuplex),
                                                    kLinkSpeed);
  if (media && apple80211On) {
    if (IONetworkMedium *medium11 = IONetworkMedium::medium(IOMediumType(kIOMediumIEEE80211Auto), kLinkSpeed)) {
      if (IONetworkMedium::addMedium(media, medium11)) fMedium11 = medium11;
      else medium11->release();
    }
  }
  if (!media || !medium || !IONetworkMedium::addMedium(media, medium) || !publishMediumDictionary(media)) {
    OSSafeReleaseNULL(media);
    OSSafeReleaseNULL(medium);
    OSSafeReleaseNULL(fMedium11);
    note("cannot publish the medium");
    return false;
  }
  media->release();
  fMedium = medium;   // kept for the link's changes (released in stop)
  fMedium11On = apple80211On != 0 && (sheng & pianowifi::a80211::kShengMedium) != 0 && fMedium11 != nullptr;
  IONetworkMedium *selected = fMedium11On ? fMedium11 : medium;
  setSelectedMedium(selected);
  // The interface exists and is valid, but there is no link until PianoWifi's port is authorized.
  setLinkStatus(kIONetworkLinkValid, selected, 0);
  if (fMedium11)
    note("the medium dictionary carries an IEEE 802.11 auto medium beside the Ethernet one (piano-wifi-apple80211): %s is "
         "selected (piano-wifi-sheng bit 0x1, machdep.piano_wifi_sheng re-selects at run time)",
         fMedium11On ? "the 802.11 one" : "the Ethernet one");
  if (!attachInterface(reinterpret_cast<IONetworkInterface **>(&fInterface), false)) {
    OSSafeReleaseNULL(fMedium);
    OSSafeReleaseNULL(fMedium11);
    note("cannot attach the interface");
    return false;
  }
  if (!gOidTxPullUp) {
    bzero(&gOidTxPullState, sizeof gOidTxPullState);
    gOidTxPullState.oid_parent = &sysctl__machdep_children;
    gOidTxPullState.oid_number = OID_AUTO;
    gOidTxPullState.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gOidTxPullState.oid_name = "piano_wifi_tx_pull_state";
    gOidTxPullState.oid_handler = sysctlTxPullState;
    gOidTxPullState.oid_fmt = "A";
    gOidTxPullState.oid_descr = "PianoWifiEthernet's TX pull model this boot: mode and the outputStart/dequeue/full-stop/signal counts";
    gOidTxPullState.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gOidTxPullState);
    gOidTxPullUp = true;
  }
  const IOReturn pullRc = ifaceConfigureOutputPullModel(fInterface, pianowifi::kTxPullQueueSlots, 0, 0, 0, 0);
  gTxPull.configured = pullRc == kIOReturnSuccess;
  if (!gTxPull.configured) {
    note("the family refused the TX pull model (%#x)", pullRc);
    PianoWifiEthernet::stop(provider);
    return false;
  }
  // configureOutputPullModel leaves the output thread halted.
  const IOReturn startRc = ifaceStartOutputThread(fInterface, 0);
  if (startRc != kIOReturnSuccess) {
    note("the TX output thread refused to start (%#x)", startRc);
    PianoWifiEthernet::stop(provider);
    return false;
  }
  // IOBuiltin came from the provider's built-in property (IONetworkInterface::init); IOPrimaryInterface follows when the
  // interface is named with unit 0 (IONetworkInterface::setUnitNumber).
  fInterface->registerService(kIOServiceSynchronous);
  {
    fInterface->retain();
    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(selfNameThread, fInterface, &thread) == KERN_SUCCESS)
      thread_deallocate(thread);
    else {
      fInterface->release();
      note("PianoEn0SelfNameV1 no thread: configd names the interface with the unit PianoWifi reserves");
    }
  }
  // PianoWifi's network boundary: from here its thread may hand frames and the link's state to this driver.
  piano_wifi_net_client client;
  bzero(&client, sizeof client);
  client.version = PIANO_WIFI_NET_VERSION;
  client.ctx = this;
  client.eap_listener = [](void *ctx) -> int {
    auto *self = static_cast<PianoWifiEthernet *>(ctx);
    return __atomic_load_n(&self->fEapListeners, __ATOMIC_ACQUIRE) != 0;
  };
  client.packet_input = &PianoWifiEthernet::netPacketInput;
  client.finish = &PianoWifiEthernet::netBatchFinish;
  client.link = &PianoWifiEthernet::netLink;
  client.sent = &PianoWifiEthernet::netSent;
  client.ifindex = [](void *ctx) -> uint32_t {
    auto *self = static_cast<PianoWifiEthernet *>(ctx);
    ifnet_t ifp = self->fInterface ? self->fInterface->getIfnet() : nullptr;
    return ifp ? ifnet_index(ifp) : 0;
  };
  const int rc = piano_wifi_net_attach_packets(&client);
  fAttached = rc == 0;
  // The BSD name comes later (PianoEn0SelfNameV1's line, and the counters' lines carry it): getUnitNumber() is 0 until then.
  const OSObject *builtIn = fInterface->getProperty(kIOBuiltin);
  note("the interface is published (%s, link down until the station's port is authorized, its own work loop "
       "%s); PianoWifi's data path %s",
       builtIn == kOSBooleanTrue ? "built in" : "NOT built in",
       fWorkLoop ? "running" : "MISSING",
       fAttached ? "attached" : rc == ENODEV ? "not there (below level 6)" : "refused the attach");
  return true;
}

void PianoWifiEthernet::stop(IOService *provider)
{
  if (fAttached) piano_wifi_net_detach(this);   // returns when no callback of ours runs
  fAttached = false;
  counters("at the stop");
  if (fInterface) {
    if (fRxBatch.queued) fInterface->clearInputQueue();
    fRxBatch = {};
    fNetworkStats = nullptr;
    fQualityIfindex = 0;
    fQualityGate = {};
    // The pull model's output thread is halted before the interface goes away (the mirror of the start in start()).
    if (gTxPull.active()) ifaceStopOutputThread(fInterface, 0);
    detachInterface(fInterface);
    OSSafeReleaseNULL(fInterface);
  }
  OSSafeReleaseNULL(fMedium);
  OSSafeReleaseNULL(fMedium11);
  IOEthernetController::stop(provider);
}

// piano-wifi-apple80211=1: the same controller as a Wi-Fi interface for airportd (docs/drivers/wifi-menu.md section 5): a
// subclass of the class above, kept in its own file and compiled in this translation unit (it needs the class's declaration).
#include "PianoWifi80211.h"
