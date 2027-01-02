// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi level 8, the data path: the rings the host programs itself and the frames that go through them — a portable piece
// the owner steps from the ladder's thread (host tests: tests/dp_host.cpp, against a model of the chip's rings). New code for
// this repository; the registers, ring identifiers, descriptor layouts and bit positions are WifiHw.h's (§13.6), facts of the
// Ubuntu tree of docs/drivers/wifi.md §3 for WCN7860 (QCC2072's HAL), read for those facts only — no code, comment or table of
// it is here.
//
// The rings (all in the 32-bit window; each the copy engine's register layout, programmed through the chip window):
//   transmit      TCL data ring 1 (host -> TCL), its completions on WBM2SW0: a frame of en0 (802.3) goes out as one
//                 descriptor naming a transmit buffer of ours; its completion gives the buffer back
//   receive       REO2SW1: every received MSDU of our peer, reordered (the hash steering of the reorder unit all to this ring);
//                 REO2SW0: the reorder unit's exceptions (counted and passed over); WBM2SW3, the receive error ring: receive
//                 buffers the hardware released (given back); the WBM idle link ring and its link descriptors (the lists the
//                 receive DMA and the reorder unit build). WBM2SW1 is left alone: this chip's own host never programs it (the
//                 buffers' manager "software ring 1" names them as the host's, the releases come on ring 3), and a ring the
//                 firmware may own is not ours to reprogram.
//                 SW2WBM0 returns the locally owned link descriptors named by REO2SW0.
//   queue update  REO CMD (host -> REO) changes the live queue's window and SSN. REO STATUS returns the command status.
//   refill        the data interface's refill ring (WifiHtt.h): every receive buffer that comes back is posted again, so the
//                 radio never runs dry (before level 8 the 511 buffers were handed out once)
// Received frames are 802.3 (the device's receive decapsulation is Ethernet since level 7's parameters): the frame starts at
// the receive descriptor's end plus its L3 padding. An EAPOL frame (type 0x888e) goes to the owner's 802.1X path, every other
// frame to en0. Each subframe of an A-MSDU is an MSDU of its own buffer, delivered as any frame once the A-MSDU's first subframe
// passed (DpRxMpdu); an MSDU over more than one buffer is dropped. Nothing here allocates, maps or sleeps.
#pragma once
#include <stdint.h>
#include <string.h>
#include "WifiCe.h"
#include "WifiHtt.h"
#include "WifiHw.h"
#include "WifiMhi.h"

namespace pianowifi {

// The data path's depths for HE160: four of the access point's 256-MPDU block-ack windows stand in the transmit side at once
// (the buffers and the TCL ring), and the receive side holds four windows of subframes before this host drains them. Before
// 2026-12-12 one window filled the whole transmit pool, so level8Transmit found no buffer 35593 times in a bulk transfer.
constexpr uint32_t kDpTclEntries = 1024, kDpTxCompEntries = 2048, kDpReoEntries = 2048, kDpReoExcEntries = 128,
                   kDpRelEntries = 2048, kDpIdleEntries = 2048, kDpReoCmdEntries = 256, kDpReoStatusEntries = 2048;
constexpr uint32_t kDpTxBuffers = 1024, kDpTxBufferBytes = 2048;
constexpr uint32_t kDpTxIndexBits = 10, kDpTxCookieMask = (1u << 20) - 1;
static_assert(kDpTxBuffers == 1u << kDpTxIndexBits);
constexpr uint64_t kDpTxPublishUs = 200;
static_assert(kDpTxBufferBytes % kDpPayloadAlign == 0);
static_assert(kDpTxCompEntries > kDpTxBuffers && kDpRelEntries >= kRxRefillEntries);
constexpr uint32_t kDpLinkReturnEntries = 64;   // ath12k DP_WBM_RELEASE_RING_SIZE
constexpr uint32_t kDpReoErrQueueAddrZero = 0;   // the reorder unit's error 0: no queue descriptor for the frame's TID
constexpr uint32_t kDpLinkDescBytes = 128;
// An MSDU link descriptor (the exception ring's entries name these): a 4-byte header, the next descriptor's address info (8),
// a word, the PN (16), then six MSDU details of 16 bytes each, each starting with its buffer's address info (cookie in 31:12 of
// its second word). 32 + 6 * 16 = 128 (layout facts as ath12k's hal_rx_msdu_link; no code taken).
constexpr uint32_t kDpLinkNextAt = 4, kDpLinkMsduAt = 32, kDpLinkMsduBytes = 16, kDpLinkMsduInfoAt = 8, kDpMsdusPerLink = 6;
static_assert(kDpLinkMsduAt + kDpMsdusPerLink * kDpLinkMsduBytes == kDpLinkDescBytes, "MSDU link descriptor layout");
// The longest descriptor chain of one MPDU the return ring can take at once.
constexpr uint32_t kDpMaxLinkChain = kDpLinkReturnEntries - 1u;
// An AWDL MSDU over several receive buffers (its A-MSDU arrives undivided, in native Wi-Fi form): what is put together.
constexpr uint32_t kDpReasmBytes = 8192, kDpReasmMaxBufs = 5;
constexpr uint32_t kDpFrameMax = 1600;   // an 802.3 frame of en0 (1514 and a VLAN tag, rounded)

// piano-wifi-l8=N, level 8's switches (each the A/B of a default): bit 0 the receive buffers return to software ring 1 (the
// refill ring's manager; off: the firmware's own, as levels 6 and 7 have it), bit 1 the receive ring selection sent for both
// radio buffer rings, bit 2 the data path's rings programmed at all (off: level 8 does nothing), bit 3 EAPOL frames
// also to en0 (by default only to the 802.1X port), bit 4 the transmit side (off: nothing is sent, the receive side runs).
// Bit 5: the rings programmed at level 6's start, before the copy engine (off: at level 7's start). Boot 10c's reset at that
// placement was the ladder's stack overflowing (10d's mailbox), not the rings.
constexpr uint32_t kL8RbmSw1 = 1u << 0, kL8RxSelection = 1u << 1, kL8Rings = 1u << 2, kL8EapolToEn0 = 1u << 3, kL8Tx = 1u << 4,
                   kL8AtLevel6 = 1u << 5;
// Since boots 10f-a/b (2026-11-14): software ring 1 for the buffers, confirmed on the tablet (with the firmware's manager the
// firmware asserts as the first data frames come; 10f-b), and the rings at level 6's start so that a buffer released during
// the scan finds its ring: 0x37.
constexpr uint32_t kL8Default = kL8RbmSw1 | kL8RxSelection | kL8Rings | kL8Tx | kL8AtLevel6;

struct DpTxBuf {
  uint8_t *va = nullptr;
  uint64_t bus = 0;
  uint64_t submittedBus = 0;
  void *owner = nullptr;
  uint32_t generation = 0;
  uint16_t nextRetired = kDpTxBuffers;
  bool busy = false, unicast = false, mapped = false, retiring = false;
};

struct DpPacketCounters {
  uint64_t txPackets = 0, txCopies = 0, txBounceBytes = 0, txDirect = 0;
  uint64_t txDescriptors = 0, txDoorbells = 0, packetSyncFailures = 0;
  uint64_t rxLoans = 0, rxCopies = 0, rxLowWater = 0;

  static void add(uint64_t &counter, uint64_t n = 1) { __atomic_add_fetch(&counter, n, __ATOMIC_RELAXED); }
  static uint64_t read(const uint64_t &counter) { return __atomic_load_n(&counter, __ATOMIC_RELAXED); }
};

// One released receive buffer as the release ring and the buffer itself describe it (boot 10f-c: 1891 releases after the
// keys, no frame delivered): the release's source and its push reason and error code, the descriptor's error bits, and two
// protocol facts of the frame (group addressed or not, its Ethernet type). Nothing private: no address, no payload.
struct DpRelRecord {
  uint32_t source = 0, rxdmaPush = 0, rxdmaError = 0, reoPush = 0, reoError = 0, info13 = 0, length = 0, etherType = 0;
  bool groupAddressed = false, descRead = false;
};
constexpr unsigned kDpRelRecords = 16;

struct DpStats {
  // receive
  uint64_t rxBytes = 0;
  uint32_t rxEntries = 0, rxFrames = 0, rxEapol = 0, rxNotDone = 0, rxBadCookie = 0, rxErrors = 0, rxNullData = 0,
           rxMulti = 0 /* buffers of MSDUs over more than one receive buffer: dropped, not put together */,
           rxAmsdu = 0 /* subframes delivered */, rxAmsduDropped = 0 /* subframes DpRxMpdu refused */,
           rxNotEthernet = 0, rxTooLong = 0, rxLinkDesc = 0, rxRecycled = 0, rxRecycleFull = 0;
  uint32_t errDstEntries = 0, errDstLinks = 0, errDstBufRecycled = 0, errDstDelivered = 0, errDstForeign = 0;
  uint32_t errDstCoalesced = 0, errDstCoalesceDrop = 0;
  uint32_t lastErrDstPush = 0, lastErrDstCode = 0, lastErrDstDecap = 0, lastErrDstInfo13 = 0, lastErrDstLen = 0,
           lastErrDstFc = 0;
  uint32_t excEntries = 0, relEntries = 0, relRecycled = 0, relOther = 0, relDelivered = 0;
  uint32_t excLinks = 0, excBufRecycled = 0, excBufOther = 0, excLinkForeign = 0;   // the exception ring's buffers taken back
  uint32_t relBySource[8] = {}, relRxdmaError[32] = {}, relReoError[32] = {}, relGroup = 0, relUnicast = 0;
  DpRelRecord rel[kDpRelRecords];   // the first kDpRelRecords releases
  uint32_t relRecorded = 0;
  uint32_t groupRead = 0, groupMissed = 0, groupMissedKey = 0;
  uint32_t reoUpdateStatuses = 0, reoUpdateFailures = 0;
  uint32_t lastEapolLength = 0, lastDecap = 0, lastErrors = 0, lastPushReason = 0, lastErrorCode = 0;
  // transmit
  uint64_t txBytes = 0;
  uint32_t txFrames = 0, txNoBuffer = 0, txRingFull = 0, txTooLong = 0, txNotReady = 0, txCompletions = 0,
           txAcked = 0, txNotAcked = 0, txFwReleased = 0, txOtherRelease = 0, txBadCookie = 0, txEapol = 0;
  uint32_t txUnicastAcked = 0, lastTxReason = 0, lastTxSource = 0;
};

// Optional boot-wide counts. The worker owns increments and sysctl readers
// sample each bucket atomically. Invalid completions never enter the histograms.
struct DpTxOutcomes {
  uint64_t submitted = 0, invalid = 0;
  uint64_t source[kDpRelSrcMask + 1] = {}, tqm[kDpTqmReasonMask + 1] = {}, fw[kDpFwTxStatusMask + 1] = {};

  void complete(uint32_t info, bool valid)
  {
    if (!valid) {
      __atomic_add_fetch(&invalid, 1ull, __ATOMIC_RELAXED);
      return;
    }
    const uint32_t module = info & kDpRelSrcMask;
    __atomic_add_fetch(&source[module], 1ull, __ATOMIC_RELAXED);
    if (module == kDpRelSrcTqm)
      __atomic_add_fetch(&tqm[(info >> kDpTqmReasonShift) & kDpTqmReasonMask], 1ull, __ATOMIC_RELAXED);
    else if (module == kDpRelSrcFw)
      __atomic_add_fetch(&fw[(info >> kDpFwTxStatusShift) & kDpFwTxStatusMask], 1ull, __ATOMIC_RELAXED);
  }

  DpTxOutcomes snapshot() const
  {
    DpTxOutcomes result;
    result.submitted = __atomic_load_n(&submitted, __ATOMIC_RELAXED);
    result.invalid = __atomic_load_n(&invalid, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i <= kDpRelSrcMask; ++i) result.source[i] = __atomic_load_n(&source[i], __ATOMIC_RELAXED);
    for (uint32_t i = 0; i <= kDpTqmReasonMask; ++i) result.tqm[i] = __atomic_load_n(&tqm[i], __ATOMIC_RELAXED);
    for (uint32_t i = 0; i <= kDpFwTxStatusMask; ++i) result.fw[i] = __atomic_load_n(&fw[i], __ATOMIC_RELAXED);
    return result;
  }
};

// The worker writes these counters and the sysctl takes a best-effort snapshot.
// Head and tail are entry indices sampled at the start of each ring's poll.
struct DpRingActivity {
  volatile uint64_t entries = 0, workTurns = 0;
  volatile uint32_t head = 0, tail = 0;
  volatile uint64_t emptyIrqTurns = 0;
  volatile int msiData = -1;
  volatile uint32_t intSetup = 0;
  uint64_t lastIrqs = 0;

  void record(uint32_t headSlot, uint32_t tailSlot, uint32_t reaped, uint64_t irqs, bool splitDp)
  {
    head = headSlot;
    tail = tailSlot;
    if (reaped) {
      entries = entries + reaped;
      workTurns = workTurns + 1;
    } else if (splitDp && headSlot == tailSlot && irqs != lastIrqs) {
      emptyIrqTurns = emptyIrqTurns + 1;
    }
    if (splitDp) lastIrqs = irqs;
  }
};

// The MPDU a receive path is in the middle of. The hardware writes mpdu_start (the 802.11 addresses, the peer) with the first
// MSDU only, so what the later subframes of an A-MSDU are judged by is kept here, over the end of a poll and over other rings'
// entries. The QoS bit that says A-MSDU is not authenticated: an MPDU of one MSDU, its bit flipped on the air, comes apart into
// subframes of the attacker's choosing (CVE-2020-24588). The rules are mac80211's (net/mac80211/rx.c __ieee80211_rx_h_amsdu,
// net/wireless/util.c ieee80211_amsdu_to_8023s): nothing of an A-MSDU sent to a group, or whose first subframe's DA is an
// LLC/SNAP header (what such an MPDU begins with), or whose first subframe could not be read; a subframe for another station
// is passed over alone; an EAPOL frame is ours or the port access entity group's.
struct DpRxMpdu {
  bool open = false;             // the first subframe passed: the next ones may
  bool raValid = false, taValid = false;
  uint16_t peerId = 0xffff;
  uint8_t ra[6] = {}, ta[6] = {};
  // while AWDL receives (dpPollEx), the rest of mpdu_start that en0's check reads
  uint16_t fctrl = 0;
  uint8_t tid = 0, addr3[6] = {};
  bool toDs = false, fromDs = false, encrypted = false, addrValid = false;

  void begin(const uint8_t *frame, uint32_t info13)
  {
    static constexpr uint8_t kLlcSnap[6] = {0xaa, 0xaa, 0x03, 0, 0, 0};
    const bool group = raValid ? ra[0] & 1 : info13 & kRxDescMcbc;
    open = !group && memcmp(frame, kLlcSnap, 6);
  }

  bool forUs(const uint8_t *frame, uint32_t info13) const
  {
    static constexpr uint8_t kPae[6] = {0x01, 0x80, 0xc2, 0, 0, 0x03};
    if (frame[0] & 1) return frame[12] != 0x88 || frame[13] != 0x8e || !memcmp(frame, kPae, 6);
    return raValid ? !memcmp(frame, ra, 6) : !(info13 & kRxDescAmsduAddrMismatch);
  }
};
// What the descriptor says about a received MSDU, for AWDL's classifier and en0's isolation check while AWDL receives.
struct DpRxMeta {
  uint16_t peerId = 0xffffu, fctrl = 0;
  uint32_t peerMeta = 0, decap = 0;
  uint8_t tid = 0;
  bool first = false, last = false, toDs = false, fromDs = false, encrypted = false, mcbc = false, addrValid = false;
  bool fromErrDst = false;
  uint8_t addr1[6] = {}, addr2[6] = {}, addr3[6] = {};
  int8_t rssiDbm = 0;   // the frame's own msdu_end info12 USER_RSSI in dBm; 0 = none
  uint64_t ppduTs = 0;
};

struct Dp {
  CeRing tcl, txComp, reo, reoExc, rel3, idle, reoCmd, reoStatus, linkReturn;
  uint8_t *linkVa = nullptr;
  uint64_t linkBus = 0;
  uint32_t linkDescs = 0;
  DpTxBuf tx[kDpTxBuffers];
  DmaCache txCache;
  void (*txFreePacket)(void *) = nullptr;
  void (*txUnmap)(uint32_t) = nullptr;
  bool (*txSync)() = nullptr;
  uint16_t txFree[kDpTxBuffers];
  uint16_t txRetired = kDpTxBuffers;
  uint32_t txFreeHead = 0, txFreeCount = 0, txUnpublished = 0, tclReapedSincePoll = 0;
  bool txNeedsCacheBarrier = false;
  HttRx *rx = nullptr;             // the refill ring the receive buffers go back into
  bool planned = false, programmed = false, txReady = false;
  uint8_t bssid[6] = {};   // the station AP for group traffic accounting
  uint32_t vdevId = 0, pdevId = 0, bank = 0, tclMetadata = 0, searchIndex = 0, cacheSet = 0, tid = 0;
  uint32_t writes = 0;
  uint32_t reoCookieCfg = 0, wbmCookieConvert = 0;   // read back at programming, for the log (WifiHw.h)
  uint32_t probeGen = 0, probeIdleMisc = 0;          // block 0's two reads
  uint32_t blocksDone = 0;                           // how many of dpProgramBlocks' blocks ran
  DpStats st;
  DpTxOutcomes *txOutcomes = nullptr;
  DpPacketCounters *packetCounters = nullptr;
  DpRingActivity ringActivity[kDpMsiRingCount];
  uint64_t lastDpIrqs = 0;
  volatile uint64_t emptyInterruptTurns = 0;
  volatile uint64_t exceptionLinksReturned = 0, exceptionLinksConsumed = 0, exceptionReturnFull = 0;
  volatile int reoAging = -1;          // programmed state, or -1 before ring programming
  // A received MSDU the hardware spread over more than one buffer goes on in the next entry of the same ring (its msdu_continuation
  // bit). REO2SW1 remembers, entry by entry, whether its previous buffer went on, the entries it cannot read included. WBM2SW3
  // has a flag of its own, so a buffer released there never ends nor begins a chain of REO2SW1's; the release entries carry no
  // continuation bit here, so that flag is never set. Cleared with the rest of the data path (renew, WifiHw.h).
  bool rxContinuationReo = false, rxContinuationRel = false;
  DpRxMpdu rxMpduReo, rxMpduRel;   // each delivering ring's own, as the chains are
  DpRxMpdu awdlMpduReo, awdlMpduRel;   // the same for a frame that only AWDL may take: neither goes on with the other's
  uint8_t errDstReasm[kDpReasmBytes] = {};   // an AWDL MSDU over several buffers of the non-monitor destination ring
  uint32_t rxDeliveryBuffer = kRxRefillEntries;  // valid only during a REO/WBM Ethernet delivery
  bool rxChecksumGood = false;                   // of the frame being delivered (dpRxChecksumGood), false between deliveries

  DpRingActivity &activity(DpMsiRing ring) { return ringActivity[unsigned(ring)]; }
};

inline void dpStartIrqSample(Dp &dp, const Msix &msix)
{
  dp.lastDpIrqs = msix.dpIrqCount();
  if (msix.splitDp()) {
    for (unsigned i = 0; i < kDpMsiRingCount; ++i) dp.ringActivity[i].lastIrqs = msix.dpRingIrqCount(DpMsiRing(i));
  }
}

namespace dpdetail {

inline void put32(uint8_t *at, uint32_t v)
{
  for (unsigned i = 0; i < 4; ++i) at[i] = uint8_t(v >> (8 * i));
}
inline uint32_t get32(const uint8_t *at)
{
  uint32_t v = 0;
  for (unsigned i = 0; i < 4; ++i) v |= uint32_t(at[i]) << (8 * i);
  return v;
}
inline uint32_t get16(const uint8_t *at) { return uint32_t(at[0] | at[1] << 8); }

// The stores into the window (a descriptor, a buffer) are seen by the chip before the pointer write that publishes them.
inline void publishBarrier()
{
#if defined(__aarch64__)
  __asm__ volatile("dmb oshst" ::: "memory");
#else
  __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

inline void write(Dp &dp, const ChipIo &io, uint32_t address, uint32_t value)
{
  ++dp.writes;
  io.write(io.ctx, address, value);
}

// Do not let the device overwrite a destination entry while the CPU
// still reads it. One full barrier and one tail write per changed ring.
inline void publishTail(Dp &dp, const ChipIo &io, const CeRing &r)
{
  dmaCacheBarrier();
  write(dp, io, r.r2 + 4, r.ours * r.words);
}

inline bool plan(CeRing &r, Arena &arena, uint32_t entries, uint32_t words, uint32_t r0, uint32_t r2, uint32_t ringId,
                 uint8_t *pointers, uint64_t pointersBus, uint32_t &index)
{
  uint64_t bus = 0;
  uint8_t *va = arenaAlloc(arena, entries * words * 4, &bus);
  if (!va) return false;
  r.va = va;
  r.bus = bus;
  r.entries = entries;
  r.words = words;
  r.r0 = r0;
  r.r2 = r2;
  r.ringId = ringId;
  r.ours = r.taken = 0;
  r.theirs = reinterpret_cast<volatile uint32_t *>(pointers + 4 * index);
  r.theirsBus = pointersBus + 4 * index;
  ++index;
  return true;
}

// One ring's registers: the copy engine's sequence (WifiCe.h programRing), with the idle link ring's two differences — no ring
// identifier check (misc bit 0) and no tail pointer address (the WBM keeps its own). `msi`: the MSI wake's words (WifiMsix.h).
inline void program(Dp &dp, const ChipIo &io, CeRing &r, bool hostProduces, bool idleLink = false,
                    const MsixRingWords *msi = nullptr, uint32_t miscFlags = 0)
{
  const uint32_t sizeWords = r.entries * r.words;
  r.ours = r.taken = 0;
  if (r.theirs) *r.theirs = 0;
  write(dp, io, r.r0, uint32_t(r.bus & kRingAddrLowMask));
  write(dp, io, r.r0 + kRingBaseMsb,
        uint32_t((r.bus >> kRingAddrHiShift) & kRingBaseMsbAddrHi) | (sizeWords & kRingBaseMsbSizeMask) << kRingBaseMsbSizeShift);
  write(dp, io, r.r0 + kRingId, (r.words & kRingIdEntrySizeMask) | (hostProduces ? 0u : (r.ringId & 0xffu) << kRingIdRingIdShift));
  if (hostProduces) {
    write(dp, io, r.r0 + kSrcRingConsumerInt0, msi ? msi->intSetup : 0);
    write(dp, io, r.r0 + kSrcRingConsumerInt1, 0);
    if (!idleLink) {
      write(dp, io, r.r0 + kSrcRingTpAddrLo, uint32_t(r.theirsBus & kRingAddrLowMask));
      write(dp, io, r.r0 + kSrcRingTpAddrHi, uint32_t(r.theirsBus >> kRingAddrHiShift));
    }
  } else {
    write(dp, io, r.r0 + kDstRingProducerInt, msi ? msi->intSetup : 0);
    write(dp, io, r.r0 + kDstRingHpAddrLo, uint32_t(r.theirsBus & kRingAddrLowMask));
    write(dp, io, r.r0 + kDstRingHpAddrHi, uint32_t(r.theirsBus >> kRingAddrHiShift));
  }
  if (msi) {
    write(dp, io, r.r0 + kRingMsiBaseLo, msi->baseLo);
    write(dp, io, r.r0 + kRingMsiBaseHi, msi->baseHi);
    write(dp, io, r.r0 + kRingMsiData, msi->data);
  }
  write(dp, io, r.r2, 0);
  write(dp, io, r.r2 + 4, 0);
  write(dp, io, r.r0 + kRingMisc,
        kRingMiscEnable | (hostProduces ? kRingMiscLoopCountDisable : 0u) | (idleLink ? kRingMiscNoRingId : 0u) | miscFlags);
}

inline uint32_t slotOf(const CeRing &r, uint32_t pointer)
{
  const uint32_t size = r.entries * r.words;
  return size ? (pointer % size) / r.words : 0;
}

using cedetail::load;

// The cookie of a buffer address info (bits 31:12 of its second word), and its address.
inline uint32_t cookieOf(const uint8_t *e) { return get32(e + 4) >> 12; }
inline uint64_t addrOf(const uint8_t *e) { return uint64_t(get32(e)) | uint64_t(get32(e + 4) & 0xffu) << 32; }

}  // namespace dpdetail

inline uint32_t dpRingAdvance(uint32_t from, uint32_t to, uint32_t entries)
{
  return to >= from ? to - from : entries - from + to;
}

// Every ring, the link descriptors and the transmit buffers out of the window. False when it has no room.
inline bool dpPlan(Dp &dp, Arena &arena, HttRx *rx, DpTxOutcomes *txOutcomes = nullptr)
{
  using namespace dpdetail;
  renew(dp);
  dp.rx = rx;
  dp.txOutcomes = txOutcomes;
  dp.txCache = arena.dpCache;
  uint64_t pointersBus = 0;
  uint8_t *pointers = arenaAlloc(arena, 4 * 9, &pointersBus);
  if (!pointers) return false;
  uint32_t index = 0;
  if (!plan(dp.tcl, arena, kDpTclEntries, kDpTclEntryWords, kDpTcl1R0, kDpTcl1R2, 0, pointers, pointersBus, index) ||
      !plan(dp.txComp, arena, kDpTxCompEntries, kDpWbmEntryWords, kDpWbm2Sw0R0, kDpWbm2Sw0R2, kDpRingIdWbm2Sw0, pointers,
            pointersBus, index) ||
      !plan(dp.reo, arena, kDpReoEntries, kDpReoEntryWords, kDpReo2Sw1R0, kDpReo2Sw1R2, kDpRingIdReo2Sw1, pointers, pointersBus,
            index) ||
      !plan(dp.reoExc, arena, kDpReoExcEntries, kDpReoEntryWords, kDpReo2Sw0R0, kDpReo2Sw0R2, kDpRingIdReo2Sw0, pointers,
            pointersBus, index) ||
      !plan(dp.rel3, arena, kDpRelEntries, kDpWbmEntryWords, kDpWbm2Sw0R0 + 3 * kDpWbm2SwR0Stride,
            kDpWbm2Sw0R2 + 3 * kDpWbm2SwR2Stride, kDpRingIdWbm2Sw0 + 3, pointers, pointersBus, index) ||
      !plan(dp.idle, arena, kDpIdleEntries, kDpIdleEntryWords, kDpIdleLinkR0, kDpIdleLinkR2, 0, pointers, pointersBus, index) ||
      !plan(dp.reoCmd, arena, kDpReoCmdEntries, kDpReoCmdEntryWords, kDpReoCmdR0, kDpReoCmdR2, kDpRingIdReoCmd, pointers,
            pointersBus, index) ||
      !plan(dp.reoStatus, arena, kDpReoStatusEntries, kDpReoStatusEntryWords, kDpReoStatusR0, kDpReoStatusR2, kDpRingIdReoStatus,
            pointers, pointersBus, index) ||
      !plan(dp.linkReturn, arena, kDpLinkReturnEntries, kDpWbmEntryWords, kDpSw2WbmR0, kDpSw2WbmR2, 0, pointers, pointersBus,
            index))
    return false;
  dp.linkDescs = kDpIdleEntries - 1;
  dp.linkVa = arenaAlloc(arena, dp.linkDescs * kDpLinkDescBytes, &dp.linkBus);   // 128-byte aligned (the arena's rule)
  if (!dp.linkVa) return false;
  for (DpTxBuf &b : dp.tx) {
    b.va = arenaAllocDpPayload(arena, kDpTxBufferBytes, &b.bus);
    if (!b.va) return false;
  }
  for (uint32_t i = 0; i < kDpTxBuffers; ++i) dp.txFree[i] = uint16_t(i);
  dp.txFreeCount = kDpTxBuffers;
  dp.planned = true;
  return true;
}

// The register blocks dpProgram writes, in order (boot 10c, 2026-11-14, reset the tablet right after the firmware's mode with
// these programmed at level 6's start and no line of it printed: each block is now named, with its addresses, before its first
// access, and the owner may stop after any of them). Block 0 only reads.
enum DpBlock : uint32_t {
  kDpBlockProbe = 0,    // reads: the reorder unit's general enable, the idle link ring's misc
  kDpBlockTcl = 1,      // TCL data ring 1
  kDpBlockTxComp = 2,   // WBM2SW0, its completions
  kDpBlockReo = 3,      // REO2SW1
  kDpBlockReoExc = 4,   // REO2SW0
  kDpBlockRel = 5,      // WBM2SW3
  kDpBlockIdle = 6,     // the WBM idle link ring and the SW2WBM0 return ring
  kDpBlockReoSetup = 7, // REO command and status rings, reorder unit set-up and cookie conversion reads
  kDpBlocks = 8
};

inline const char *dpBlockName(uint32_t block)
{
  switch (block) {
  case kDpBlockProbe: return "two reads of the data path's units (REO1_GEN_ENABLE, the WBM idle link ring's misc)";
  case kDpBlockTcl: return "TCL data ring 1 (transmit)";
  case kDpBlockTxComp: return "WBM2SW0 (transmit completions)";
  case kDpBlockReo: return "REO2SW1 (received MSDUs)";
  case kDpBlockReoExc: return "REO2SW0 (the reorder unit's exceptions)";
  case kDpBlockRel: return "WBM2SW3 (the receive error release ring)";
  case kDpBlockIdle: return "the WBM idle link and SW2WBM0 return rings";
  case kDpBlockReoSetup: return "the reorder unit's command and status rings, aging, routing and cookie setup";
  default: return "?";
  }
}

// A block's addresses: its R0 range and its R2 pair, or for the set-up blocks the lowest and highest register they touch.
struct DpBlockRange {
  uint32_t first = 0, last = 0, r2 = 0;
};
inline DpBlockRange dpBlockRange(const Dp &dp, uint32_t block)
{
  auto ring = [&](const CeRing &r, bool msi) {
    DpBlockRange g;
    g.first = r.r0;
    g.last = r.r0 + (msi ? kRingMsiData : kSrcRingConsumerInt1);
    g.r2 = r.r2;
    return g;
  };
  switch (block) {
  case kDpBlockProbe: return DpBlockRange{kDpReoGenEnable, kDpIdleLinkR0 + kRingMisc, 0};
  case kDpBlockTcl: return ring(dp.tcl, false);
  case kDpBlockTxComp: return ring(dp.txComp, true);
  case kDpBlockReo: return ring(dp.reo, true);
  case kDpBlockReoExc: return ring(dp.reoExc, true);
  case kDpBlockRel: return ring(dp.rel3, true);
  case kDpBlockIdle: return ring(dp.idle, false);
  case kDpBlockReoSetup: return DpBlockRange{kDpReoGenEnable, kDpReoStatusR2 + 4, 0};
  default: return DpBlockRange{};
  }
}

// The rings' registers, the idle link ring filled with every link descriptor, and the reorder unit's set-up, block by block.
// `trace(ctx, block)` runs before each block's first access (the owner logs it and lets the console take the line); blocks
// above `lastBlock` are left out, and then the data path is not "programmed" (nothing polls a half-made set of rings).
// Only change the two enable bits. Keep the thresholds and the other REO setup for both settings.
inline void dpSetReoAging(Dp &dp, const ChipIo &io, bool enabled)
{
  constexpr uint32_t mask = kDpReoGenAgingList | kDpReoGenAgingFlush;
  const uint32_t gen = io.read(io.ctx, kDpReoGenEnable);
  dpdetail::write(dp, io, kDpReoGenEnable, enabled ? gen | mask : gen & ~mask);
  dp.reoAging = enabled ? 1 : 0;
}

// Interrupts (WifiMsix.h): the four rings the chip produces into use the shared DP vector or one vector each: TX
// completion 1000 us / 256 entries, REO2SW1 and WBM2SW3 200 us / 128, the exception ring 256 us / 1. TCL (the host's transmit
// source ring) and the idle link ring have no MSI, as in ath12k (dp.c ath12k_dp_srng_calculate_msi_group: HAL_TCL_DATA is in
// no interrupt group, msi_addr 0): a transmitted frame's end arrives on TX completion, and the TCL tail is read on that turn.
// pad2 Step 82 (RCA-frame-pacing-1220 round 4): with TCL's consumer interrupt on, the empty TCL ring raised ~120 MSIs a second
// with Wi-Fi powered and not associated (tcl0 irqs 483790, of them 483491 empty turns), each one a ladder wake-up.
template <class Trace>
inline void dpProgramBlocks(Dp &dp, const ChipIo &io, uint32_t lastBlock, Trace trace, bool splitDp = false)
{
  using namespace dpdetail;
  if (!dp.planned) return;
  auto programMsiRing = [&](DpMsiRing ring, CeRing &r, uint32_t timerUs, uint32_t batchEntries) {
    const MsixRingWords w = msixRingWords(false, kMsixTargetAddr, msixDpVector(ring, splitDp), timerUs, r.words * batchEntries);
    program(dp, io, r, false, false, &w);
    DpRingActivity &activity = dp.activity(ring);
    activity.msiData = int(w.data);
    activity.intSetup = w.intSetup;
  };
  for (uint32_t block = 0; block < kDpBlocks; ++block) {
    if (block > lastBlock) return;
    if (!trace(block)) return;
    switch (block) {
    case kDpBlockProbe:
      dp.probeGen = io.read(io.ctx, kDpReoGenEnable);
      dp.probeIdleMisc = io.read(io.ctx, kDpIdleLinkR0 + kRingMisc);
      break;
    case kDpBlockTcl: {
      program(dp, io, dp.tcl, true);   // no consumer interrupt, no MSI words (see above)
      DpRingActivity &activity = dp.activity(DpMsiRing::tcl);
      activity.msiData = -1;
      activity.intSetup = 0;
      break;
    }
    case kDpBlockTxComp:
      programMsiRing(DpMsiRing::txComp, dp.txComp, kMsixTmrTxUs, kMsixBatchTxEntries);
      break;
    case kDpBlockReo:
      programMsiRing(DpMsiRing::reo, dp.reo, kMsixTmrRxUs, kMsixBatchRxEntries);
      break;
    case kDpBlockReoExc:
      programMsiRing(DpMsiRing::reoExc, dp.reoExc, kMsixTmrOtherUs, kMsixBatchOtherEntries);
      break;
    case kDpBlockRel:
      programMsiRing(DpMsiRing::rel3, dp.rel3, kMsixTmrRxUs, kMsixBatchRxEntries);
      break;
    case kDpBlockIdle: {
      program(dp, io, dp.linkReturn, true);
      program(dp, io, dp.idle, true, true);
      // each link descriptor one entry of the idle ring (its address, manager "WBM idle descriptor list", cookie = its index)
      for (uint32_t i = 0; i < dp.linkDescs; ++i) {
        uint8_t *e = dp.idle.va + i * dp.idle.words * 4;
        const uint64_t bus = dp.linkBus + uint64_t(i) * kDpLinkDescBytes;
        put32(e, uint32_t(bus & 0xffffffffu));
        put32(e + 4, uint32_t((bus >> 32) & 0xffu) | kDpRbmIdleDescDev0 << 8 | (i & 0xfffffu) << 12);
      }
      dp.idle.ours = dp.linkDescs;
      publishBarrier();
      write(dp, io, dp.idle.r2, dp.idle.ours * dp.idle.words);
      break;
    }
    case kDpBlockReoSetup: {
      program(dp, io, dp.reoStatus, false);
      program(dp, io, dp.reoCmd, true, false, nullptr, kRingMiscNoRingId);
      // Fragments and BARs to the exception ring, the aging thresholds, every hash entry to REO2SW1.
      dpSetReoAging(dp, io, true);
      const uint32_t misc = io.read(io.ctx, kDpReoMiscCtrl) & ~(kDpReoMiscFragMask | kDpReoMiscBarMask);
      write(dp, io, kDpReoMiscCtrl, misc | kDpRingIdReo2Sw0 << 17 | kDpRingIdReo2Sw0 << 21);
      write(dp, io, kDpReoAgingIx0 + 0, kDpReoAgingBeUs);
      write(dp, io, kDpReoAgingIx0 + 4, kDpReoAgingBeUs);
      write(dp, io, kDpReoAgingIx0 + 8, kDpReoAgingBeUs);
      write(dp, io, kDpReoAgingIx0 + 12, kDpReoAgingVoUs);
      write(dp, io, kDpReoDestIx2, kDpReoHashAllSw1);
      write(dp, io, kDpReoDestIx3, kDpReoHashAllSw1);
      dp.reoCookieCfg = io.read(io.ctx, kDpReoSwCookieCfg1);
      dp.wbmCookieConvert = io.read(io.ctx, kDpWbmCookieConvert);
      break;
    }
    default: break;
    }
    dp.blocksDone = block + 1;
  }
  dp.programmed = true;
}

inline void dpProgram(Dp &dp, const ChipIo &io, bool splitDp = false)
{
  dpProgramBlocks(dp, io, kDpBlocks - 1, [](uint32_t) { return true; }, splitDp);
}

// Return the command number on publication, 0 if the ring is full, or -1 if the ring or queue cannot be used.
// ath12k/wifi7/dp_rx.c:194-231 and wifi7/hal_rx.c:96-216. Update the window and SSN alone, leaving the other queue fields to REO.
inline int dpReoUpdateQueue(Dp &dp, const ChipIo &io, uint64_t queueBus, uint32_t window, uint32_t ssn)
{
  using namespace dpdetail;
  if (!dp.programmed || !queueBus || queueBus >> 40 || (queueBus & (kReoQueueAlign - 1)) ||
      !window || window > kReoQueueBaWindowMask + 1 || ssn > kReoQueueSsnMask)
    return -1;
  CeRing &r = dp.reoCmd;
  const uint32_t next = (r.ours + 1) % r.entries;
  if (next == slotOf(r, load(r.theirs))) return 0;

  const uint32_t number = r.ours + 1;
  uint8_t *entry = r.va + r.ours * r.words * 4;
  const uint32_t payloadBytes = 9 * 4;
  const uint32_t windowField = (window == 1 ? 2 : window) - 1;   // QoS window 1 uses the hardware encoding for 2
  put32(entry, kReoUpdateRxQueueTag << kReoTlvTagShift | payloadBytes << kReoTlvLengthShift);
  put32(entry + 4, number | kReoCmdNeedStatus);
  put32(entry + 8, uint32_t(queueBus));
  put32(entry + 12, uint32_t(queueBus >> 32) | kReoUpdateBaWindow | kReoUpdateSsn);
  put32(entry + 16, 0);
  put32(entry + 20, windowField | ssn << kReoUpdateSsnShift);
  for (uint32_t offset = 24; offset < r.words * 4; offset += 4) put32(entry + offset, 0);
  r.ours = next;
  publishBarrier();
  write(dp, io, r.r2, r.ours * r.words);
  return int(number);
}

// True when the hardware would rewrite the entries' cookies (something else set conversion up): the log says so.
inline bool dpCookieConversionOn(const Dp &dp)
{
  return (dp.reoCookieCfg & kDpReoCookieEnables) || (dp.wbmCookieConvert & kDpWbmCookieEnables);
}

// The transmit side for a joined station: the bank's configuration (bank 0), the TCL metadata naming the device and its radio,
// and the access point's search index (the peer map's hardware peer and hash, which only the second and third peer-map forms
// carry; the first gives none, and then they are 0, as this chip's host leaves them).
inline void dpTxSetup(Dp &dp, const ChipIo &io, uint32_t vdevId, uint32_t pdevId, uint32_t searchIndex, uint32_t cacheSet)
{
  using namespace dpdetail;
  dp.vdevId = vdevId;
  dp.pdevId = pdevId;
  dp.bank = 0;
  dp.tclMetadata = kDpTclMetaVdevType | (vdevId & 0xffu) << kDpTclMetaVdevShift | (pdevId & 0x3u) << kDpTclMetaPdevShift;
  dp.searchIndex = searchIndex & 0xfffffu;
  dp.cacheSet = cacheSet & 0xfu;
  write(dp, io, kDpTclBankConfig + 4 * dp.bank, kDpBankStation);
  dp.txReady = dp.programmed;
}

// The same from the access point's peer map (null: no map, index 0).
inline void dpTxSetupPeer(Dp &dp, const ChipIo &io, uint32_t vdevId, uint32_t pdevId, const HttPeerMap *peer)
{
  const bool search = peer && peer->hasSearch;
  dpTxSetup(dp, io, vdevId, pdevId, search ? peer->hwPeerId : 0, search ? peer->astHash : 0);
}

inline void dpTxStop(Dp &dp)
{
  dp.txReady = false;
  dp.rxContinuationReo = dp.rxContinuationRel = false;
  dp.rxMpduReo = dp.rxMpduRel = dp.awdlMpduReo = dp.awdlMpduRel = {};
}

// The receive DMA's ring selection for radio buffer ring `radio` (0, 1): what this chip's host sends for each of them — data
// frames (unicast, multicast, null data) and BARs to the host, the descriptor's TLVs (MPDU start, MSDU end, the packet) at the
// offsets QCC2072's descriptor has them. `awdlRx` adds the monitor-direct and monitor-other data frames, so AWDL peers outside
// the station's address search reach the host. Returns its length.
inline uint32_t httBuildRxSelection(uint8_t *at, uint32_t capacity, uint32_t radio, bool awdlRx = false)
{
  using namespace dpdetail;
  const uint32_t bytes = kHttRxSelectionWords * 4;
  if (!at || capacity < bytes) return 0;
  for (uint32_t i = 0; i < bytes; ++i) at[i] = 0;
  put32(at + 0, kHttMsgRxRingSelectionCfg | ((radio + 1) & 0xffu) << 8 | kHttRingRxdmaHostBuf << 16 | kHttRxSelOffsetValid |
                    kHttRxSelRxMon);
  put32(at + 4, kRxBufferBytes & 0xffffu);
  put32(at + 4 * 4, kHttRxSelCtrlBar);
  put32(at + 4 * 5, kHttRxSelDataMcast | kHttRxSelDataUcast | kHttRxSelDataNull | (awdlRx ? kHttRxSelDataAwdl : 0u));
  put32(at + 4 * 6, kHttRxSelTlvs);
  put32(at + 4 * 7, (kRxDescBytes & 0xffffu) | (kRxDescPktHdr & 0xffffu) << 16);
  put32(at + 4 * 8, (kRxDescMpduStartTag & 0xffffu) << 16);
  put32(at + 4 * 9, kRxDescMsduEndTag & 0xffffu);
  return bytes;
}

inline uint64_t dpCleanTxBounce(const DmaCache &cache, const DpTxBuf &slot, uint32_t length)
{
  if (cache.line) cache.clean(slot.va, length, cache.line);
  return slot.bus;
}

inline uint64_t dpCopyTxBounce(const DmaCache &cache, const DpTxBuf &slot, const uint8_t *frame, uint32_t length)
{
  __builtin_memcpy(slot.va, frame, length);
  return dpCleanTxBounce(cache, slot, length);
}

inline bool dpTxPublishDue(const Dp &dp, uint64_t elapsedUs)
{
  return dp.txUnpublished && elapsedUs >= kDpTxPublishUs;
}

inline uint32_t dpPublishTx(Dp &dp, const ChipIo &io)
{
  const uint32_t count = dp.txUnpublished;
  if (count) {
    if (dp.txNeedsCacheBarrier) dmaCacheBarrier();
    else dpdetail::publishBarrier();
    dpdetail::write(dp, io, dp.tcl.r2, dp.tcl.ours * dp.tcl.words);
    dp.txUnpublished = 0;
    dp.txNeedsCacheBarrier = false;
    if (auto *c = dp.packetCounters) {
      c->add(c->txDescriptors, count);
      c->add(c->txDoorbells);
    }
  }
  return count;
}

inline void dpReturnTx(Dp &dp, uint32_t index)
{
  DpTxBuf &b = dp.tx[index];
  if (b.owner) dp.txFreePacket(b.owner);
  b.owner = nullptr;
  b.busy = b.mapped = b.retiring = false;
  b.nextRetired = kDpTxBuffers;
  ++b.generation;
  dp.txFree[(dp.txFreeHead + dp.txFreeCount) % kDpTxBuffers] = uint16_t(index);
  ++dp.txFreeCount;
}

// Only after PCIe DMA is fenced. Link loss alone does not return ownership.
inline void dpReleaseTxAfterFence(Dp &dp)
{
  for (uint32_t i = 0; i < kDpTxBuffers; ++i)
    if (dp.tx[i].busy) dpReturnTx(dp, i);
  dp.txRetired = kDpTxBuffers;
  dp.txUnpublished = 0;
  dp.txNeedsCacheBarrier = false;
}

inline uint32_t dpTxRoom(Dp &dp)
{
  using namespace dpdetail;
  if (!dp.txReady) {
    ++dp.st.txNotReady;
    return 0;
  }
  if (!dp.txFreeCount) {
    ++dp.st.txNoBuffer;
    return 0;
  }
  CeRing &r = dp.tcl;
  // Use the last poll's conservative space until exhausted. A fresh tail
  // then allows progress even if hardware caught up during submission.
  if ((r.ours + 1) % r.entries == r.taken) {
    const uint32_t theirs = slotOf(r, load(r.theirs));
    dp.tclReapedSincePoll += dpRingAdvance(r.taken, theirs, r.entries);
    r.taken = theirs;
  }
  const uint32_t ringRoom = r.entries - 1 - dpRingAdvance(r.taken, r.ours, r.entries);
  if (!ringRoom) ++dp.st.txRingFull;
  return ringRoom < dp.txFreeCount ? ringRoom : dp.txFreeCount;
}

// The worker has already checked room. Prepare either a direct bus address or
// the slot's bounce buffer before changing the head or taking ownership.
// `checksum`: the stack left the frame's TCP or UDP checksum to the chip.
template <class Prepare>
inline bool dpStageTxPacket(Dp &dp, uint32_t length, bool eapol, bool unicast, void *owner, Prepare prepare,
                            bool checksum = false)
{
  using namespace dpdetail;
  const uint32_t buffer = dp.txFree[dp.txFreeHead];
  DpTxBuf &b = dp.tx[buffer];
  const uint64_t bus = prepare(b, buffer);
  if (!bus) return false;
  b.submittedBus = bus;
  dp.txNeedsCacheBarrier = dp.txNeedsCacheBarrier || bus != b.bus;
  b.owner = owner;
  b.unicast = unicast;
  b.busy = true;
  dp.txFreeHead = (dp.txFreeHead + 1) % kDpTxBuffers;
  --dp.txFreeCount;
  const uint32_t cookie = ((b.generation << kDpTxIndexBits) | buffer) & kDpTxCookieMask;
  CeRing &r = dp.tcl;
  uint8_t *e = r.va + r.ours * r.words * 4;
  put32(e + 0, uint32_t(bus));
  put32(e + 4, uint32_t((bus >> 32) & 0xffu) | kDpRbmSw0 << 8 | cookie << 12);
  put32(e + 8, (dp.bank & 0x3fu) << kDpTclBankShift);                          // a buffer, bank 0
  put32(e + 12, (dp.tclMetadata & 0xffffu) << kDpTclCmdNumShift);
  put32(e + 16, (length & 0xffffu) | (checksum ? kDpTclChecksums : 0));         // no offset, not to the firmware
  put32(e + 20, kDpTclTidOverwrite | (dp.tid & 0xfu) << kDpTclTidShift | (dp.vdevId & 0xffu) << kDpTclVdevShift);
  put32(e + 24, dp.searchIndex | dp.cacheSet << kDpTclCacheSetShift);
  put32(e + 28, 0);
  r.ours = (r.ours + 1) % r.entries;
  ++dp.txUnpublished;
  ++dp.st.txFrames;
  if (auto *c = dp.packetCounters) {
    c->add(c->txPackets);
    if (b.submittedBus == b.bus) {
      c->add(c->txCopies);
      c->add(c->txBounceBytes, length);
    } else c->add(c->txDirect);
  }
  if (dp.txOutcomes) __atomic_add_fetch(&dp.txOutcomes->submitted, 1ull, __ATOMIC_RELAXED);
  dp.st.txBytes += length;
  if (eapol) ++dp.st.txEapol;
  return true;
}

inline bool dpStageTx(Dp &dp, const uint8_t *frame, uint32_t length)
{
  if (!frame || length < 14 || length > kDpTxBufferBytes) {
    ++dp.st.txTooLong;
    return false;
  }
  if (!dpTxRoom(dp)) return false;
  return dpStageTxPacket(dp, length, frame[12] == 0x88 && frame[13] == 0x8e, !(frame[0] & 1), nullptr,
                         [&](DpTxBuf &b, uint32_t) {
    return dpCopyTxBounce(dp.txCache, b, frame, length);
  });
}

inline bool dpSend(Dp &dp, const ChipIo &io, const uint8_t *frame, uint32_t length)
{
  if (!dpStageTx(dp, frame, length)) return false;
  dpPublishTx(dp, io);
  return true;
}

// What a received frame is to the owner: 0 an 802.3 frame for en0, 1 an EAPOL frame (for the 802.1X path), 2 a frame only AWDL
// may take (dpPollEx).
enum DpRxKind : uint32_t { kDpRxEthernet = 0, kDpRxEapol = 1, kDpRxOther = 2 };

// en0's check while AWDL receives (strictFilter): with the monitor-direct and monitor-other selection open, a frame reaches en0
// only from our access point (from DS, not to DS, address 2 the BSSID), to us or group addressed, and encrypted on an RSN
// association unless it is EAPOL.
inline bool dpAllowEn0Frame(DpRxKind kind, const DpRxMeta &meta, bool staLive, bool staRsn, const uint8_t bssid[6],
                            const uint8_t selfMac[6], bool strictFilter)
{
  if (kind == kDpRxOther) return false;
  if (!strictFilter) return true;
  if (!staLive || !meta.addrValid || !meta.fromDs || meta.toDs || memcmp(meta.addr2, bssid, 6)) return false;
  if (!(meta.addr1[0] & 1) && memcmp(meta.addr1, selfMac, 6)) return false;
  return !staRsn || kind == kDpRxEapol || meta.encrypted;
}

struct DpRxExceptions {
  uint32_t push[4] = {}, error[32] = {};
};

struct DpRxReport {
  uint64_t nextHost = 0, nextFirmware = 0;
  uint32_t lastFrames = 0;

  uint32_t sample(uint64_t now, bool active, uint32_t frames)
  {
    if (!active) {
      nextHost = 0;
      return 0;
    }
    if (now < nextHost) return 0;
    const uint32_t received = nextHost ? frames - lastFrames : 0;
    lastFrames = frames;
    nextHost = now + 30000;
    return received;
  }

  bool firmwareDue(uint64_t now, uint32_t received) const
  {
    return received >= 20000 && now >= nextFirmware;
  }

  void firmwareAttempt(uint64_t now) { nextFirmware = now + 120000; }
};

namespace dpdetail {
// The CPU writes an RX buffer only as httWriteRefill posts it, and cleans what it wrote, so no dirty lines survive a repost. After completion, make only the bytes the CPU
// will read visible, including the descriptor and payload sharing the line at byte 392. Never invalidate that line twice.
struct RxBufferView {
  const uint8_t *va;
  const DmaCache &cache;
  uint32_t readable = 0;

  void syncThrough(uint32_t end)
  {
    if (!cache.line || end <= readable) return;
    cache.invalidate(va + readable, end - readable, cache.line);
    readable = uint32_t((end + cache.line - 1) & ~(cache.line - 1));
  }
};

// RXDMA leaves the raw data header and CCMP or TKIP header on a failed decrypt. Only count group traffic from our AP.
inline void countGroupMissed(Dp &dp, RxBufferView &buffer, uint32_t push, uint32_t error)
{
  const uint8_t *va = buffer.va;
  if (push != kDpEntrPushErrDetected || error != kDpRxdmaErrDecrypt || !(get32(va + kRxDescInfo13) & kRxDescMcbc)) return;
  const uint32_t pad = (get16(va + kRxDescInfo5) >> kRxDescL3PadShift) & kRxDescL3PadMask;
  const uint32_t length = get32(va + kRxDescInfo10) & kRxDescMsduLenMask;
  const uint32_t start = kRxDescBytes + pad;
  constexpr uint32_t ivBytes = 8;
  if (length < kDot11HeaderBytes + ivBytes || length > kRxBufferBytes - start) return;
  buffer.syncThrough(start + kDot11HeaderBytes + 2 + 4);   // through the key ID even with QoS control
  const uint8_t *f = va + start;
  const uint32_t header = kDot11HeaderBytes + ((f[0] & 0x80u) ? 2u : 0u);
  if (length < header + ivBytes || (f[0] & 0x0cu) != 0x08u || (f[1] & 0x43u) != 0x42u ||
      !(f[4] & 1u) || memcmp(f + 10, dp.bssid, 6)) return;
  ++dp.st.groupMissed;
  dp.st.groupMissedKey = f[header + 3] >> 6;
}

// The chip read a whole TCP or UDP packet and every checksum of it is right. Anything it did not read to the end (a fragment, an
// extension header, another protocol) is the stack's to check.
inline bool dpRxChecksumGood(const uint8_t *va)
{
  constexpr uint32_t ip = kRxDescIpv4 | kRxDescIpv6, l4 = kRxDescTcp | kRxDescUdp, read = kRxDescIpHeader | kRxDescL4Header;
  const uint32_t info11 = get32(va + kRxDescInfo11), info13 = get32(va + kRxDescInfo13);
  const uint32_t v = info11 & ip, p = info11 & l4;
  return (v == kRxDescIpv4 || v == kRxDescIpv6) && (p == kRxDescTcp || p == kRxDescUdp) && (info11 & read) == read &&
         !(info11 & (kRxDescIpFragment | kRxDescIpExtension)) && !(info13 & (kRxDescL4ChecksumBad | kRxDescIpChecksumBad));
}

// The frame's own receive signal (msdu_end info12 7:0, signed dBm, ath12k's RX_MSDU_END_INFO12_USER_RSSI): read from the
// descriptor of the frame itself, so a monitor status ring that trails another PPDU cannot colour it. 0x00 and 0x80 mean
// none, and only a plausible dBm value is kept; otherwise 0 = unknown.
inline int8_t dpRxUserRssi(const uint8_t *desc)
{
  const uint8_t raw = uint8_t(get32(desc + kRxDescInfo12) & kRxDescUserRssiMask);
  const int8_t dbm = int8_t(raw);
  return (raw != 0u && dbm != kRxDescRssiInvalid && dbm >= kRxDescRssiMinDbm && dbm <= kRxDescRssiMaxDbm) ? dbm : int8_t(0);
}

// The addresses and the peer of the MPDU that begins with this buffer.
inline void beginMpdu(DpRxMpdu &mpdu, const uint8_t *va)
{
  const uint32_t info4 = get32(va + kRxDescMpduInfo4);
  mpdu = {};
  mpdu.raValid = info4 & kRxDescAddr1Valid;
  mpdu.taValid = info4 & kRxDescAddr2Valid;
  mpdu.peerId = uint16_t(get16(va + kRxDescPeerId));
  memcpy(mpdu.ra, va + kRxDescAddr1, 6);
  memcpy(mpdu.ta, va + kRxDescAddr2, 6);
}

// ---- AWDL's receive (dpPollEx only)
inline uint32_t decapOf(const uint8_t *va) { return (get32(va + kRxDescInfo11) >> kRxDescDecapShift) & kRxDescDecapMask; }

// The rest of mpdu_start, for the later subframes too: the hardware writes it with the first MSDU only (beginMpdu).
inline void captureMpduStart(DpRxMpdu &mpdu, const uint8_t *va)
{
  const uint32_t info4 = get32(va + kRxDescMpduInfo4), info5 = get16(va + kRxDescInfo5);
  mpdu.fctrl = uint16_t(get16(va + kRxDescFrameCtrl));
  mpdu.tid = uint8_t((get32(va + kRxDescMpduInfo2) >> kRxDescTidShift) & kRxDescTidMask);
  mpdu.toDs = (info5 & kRxDescInfo5ToDs) || (info4 & kRxDescMpduToDs);
  mpdu.fromDs = (info5 & kRxDescInfo5FromDs) || (info4 & kRxDescMpduFromDs);
  mpdu.encrypted = info4 & kRxDescMpduEncrypted;
  mpdu.addrValid = (info4 & kRxDescCoreAddrValid) == kRxDescCoreAddrValid;
  memcpy(mpdu.addr3, va + kRxDescAddr3, 6);
}

// One MSDU's metadata: the MPDU's part as its first MSDU gave it, the rest from the msdu_end of the buffer it ends in.
inline DpRxMeta rxMetaOf(const DpRxMpdu &mpdu, const uint8_t *endVa, bool first, bool last, bool fromErrDst)
{
  DpRxMeta meta;
  meta.peerId = mpdu.peerId;
  meta.fctrl = mpdu.fctrl;
  meta.tid = mpdu.tid;
  meta.toDs = mpdu.toDs || (get16(endVa + kRxDescInfo5) & kRxDescInfo5ToDs);
  meta.fromDs = mpdu.fromDs;
  meta.encrypted = mpdu.encrypted;
  meta.addrValid = mpdu.addrValid;
  memcpy(meta.addr1, mpdu.ra, 6);
  memcpy(meta.addr2, mpdu.ta, 6);
  memcpy(meta.addr3, mpdu.addr3, 6);
  meta.first = first;
  meta.last = last;
  meta.fromErrDst = fromErrDst;
  meta.peerMeta = get32(endVa + kRxDescPeerMeta);
  meta.decap = decapOf(endVa);
  meta.mcbc = get32(endVa + kRxDescInfo13) & kRxDescMcbc;
  meta.rssiDbm = dpRxUserRssi(endVa);
  meta.ppduTs = uint64_t(get32(endVa + kRxDescPpduTsLo)) | uint64_t(get32(endVa + kRxDescPpduTsHi)) << 32;
  return meta;
}

// A frame only AWDL may take (kDpRxOther): done, one buffer, not null data, no error — with `relaxCrypto` (frames the receive
// DMA released, which an unencrypted AWDL peer's are) the decryption and TKIP MIC errors pass. Station counters untouched.
// `mpdu` is the ring's memory of the frame it belongs to: the later MSDUs of an A-MSDU have no mpdu_start of their own. They take
// the first one's for as long as nothing was refused; one that follows no such frame has only its own words, as before.
template <class DeliverEx>
__attribute__((noinline)) inline bool deliverOther(RxBufferView &buffer, bool first, bool last, bool continuation, bool relaxCrypto, bool fromErrDst,
                         DpRxMpdu &mpdu, DeliverEx &deliverEx)
{
  buffer.syncThrough(kRxDescBytes);
  const uint8_t *va = buffer.va;
  DpRxMpdu now = mpdu;
  mpdu = {};
  if (first || !now.open) {
    beginMpdu(now, va);
    captureMpduStart(now, va);
  } else {
    const uint32_t info5 = get16(va + kRxDescInfo5);
    now.toDs = now.toDs || (info5 & kRxDescInfo5ToDs);
    now.fromDs = now.fromDs || (info5 & kRxDescInfo5FromDs);
  }
  const uint32_t info14 = get32(va + kRxDescInfo14), info13 = get32(va + kRxDescInfo13);
  const uint32_t pad = (get16(va + kRxDescInfo5) >> kRxDescL3PadShift) & kRxDescL3PadMask;
  const uint32_t length = get32(va + kRxDescInfo10) & kRxDescMsduLenMask;
  const uint32_t decap = decapOf(va);
  const uint32_t errors = relaxCrypto ? kRxDescErrors & ~((1u << 29) | (1u << 28)) : kRxDescErrors;
  const uint32_t minLen = (decap == kRxDecapNativeWifi || decap == kRxDecapRaw) ? 24u : 14u;
  if (!(info14 & kRxDescMsduDone) || (info13 & errors) || (info13 & kRxDescNullData) || continuation) return false;
  if (length < minLen || kRxDescBytes + pad + length > kRxBufferBytes) return false;
  if (!(first && last) && (get16(va + kRxDescInfo7) & kRxDescAmsduParserError)) return false;
  buffer.syncThrough(kRxDescBytes + pad + length);
  if (!last && (first || now.open)) {
    mpdu = now;
    mpdu.open = true;
  }
  deliverEx(kDpRxOther, rxMetaOf(now, va, first, last, fromErrDst), va + kRxDescBytes + pad, length);
  return true;
}

// An AWDL MSDU over 2..kDpReasmMaxBufs buffers of the non-monitor destination ring, copied into dp.errDstReasm and delivered
// as kDpRxOther: mpdu_start and the payload's L3 padding in buffer 0, the finished msdu_end (done, total length, decapsulation,
// errors) in the last buffer, each later buffer's payload right after its descriptor.
template <class DeliverEx>
inline bool deliverCoalescedEx(Dp &dp, const uint8_t *const *vas, uint32_t count, bool first, bool last, DeliverEx &deliver)
{
  if (!vas || count < 2u || count > kDpReasmMaxBufs) return false;
  const DmaCache wc;
  const DmaCache &cache = dp.rx ? dp.rx->refillCache : wc;
  for (uint32_t i = 0; i < count; ++i) {
    if (!vas[i]) return false;
    RxBufferView{vas[i], cache}.syncThrough(kRxBufferBytes);
  }
  const uint8_t *lastVa = vas[count - 1u];
  const uint32_t info14 = get32(lastVa + kRxDescInfo14), info13 = get32(lastVa + kRxDescInfo13);
  const uint32_t pad = (get16(lastVa + kRxDescInfo5) >> kRxDescL3PadShift) & kRxDescL3PadMask;
  const uint32_t totalLen = get32(lastVa + kRxDescInfo10) & kRxDescMsduLenMask;
  const uint32_t decap = decapOf(lastVa);
  constexpr uint32_t kRejectErrors = kRxDescErrors & ~((1u << 29) | (1u << 28));
  const uint32_t minLen = (decap == kRxDecapNativeWifi || decap == kRxDecapRaw) ? 24u : 14u;
  if (!(info14 & kRxDescMsduDone) || (info13 & kRejectErrors) || (info13 & kRxDescNullData)) return false;
  if (totalLen < minLen || totalLen > kDpReasmBytes || kRxDescBytes + pad >= kRxBufferBytes) return false;
  uint32_t rem = totalLen, out = 0;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t at = kRxDescBytes + (i ? 0u : pad), cap = kRxBufferBytes - at;
    const bool end = i + 1u == count;
    if (end ? !rem || rem > cap : rem <= cap) return false;   // a buffer before the last is full and more bytes follow
    const uint32_t take = end ? rem : cap;
    __builtin_memcpy(dp.errDstReasm + out, vas[i] + at, take);
    out += take;
    rem -= take;
  }
  DpRxMpdu mpdu;
  beginMpdu(mpdu, vas[0]);
  captureMpduStart(mpdu, vas[0]);
  deliver(kDpRxOther, rxMetaOf(mpdu, lastVa, first, last, true), dp.errDstReasm, totalLen);
  return true;
}

// One received MSDU out of its buffer: the descriptor's checks (done, no error, not null data, Ethernet II, a length that
// fits), then deliver(kind, frame, length). `continuation` is the ring entry's msdu_continuation (this MSDU goes on in the
// ring's next buffer) and `chained` the ring's own memory of it (REO2SW1's or WBM2SW3's, Dp). An A-MSDU's subframes arrive
// each as an MSDU of its own buffer (the receive decapsulation is Ethernet: the chip gives every subframe a descriptor of its
// own), `first` and `last` its place in the MPDU and `mpdu` the ring's memory of that MPDU (DpRxMpdu). An MSDU over
// more than one buffer is not put together at this level: every buffer of it is dropped, its last one included (it carries the
// rest of a frame, not a frame's beginning). While AWDL receives (`Awdl`), `deliver` gets the MSDU's metadata after the kind.
// Returns true when the frame was delivered.
template <bool Awdl, class Deliver, class Observe>
__attribute__((noinline)) inline bool deliverBuffer(Dp &dp, RxBufferView &buffer, bool continuation, bool &chained, bool first, bool last, DpRxMpdu &mpdu,
                          Deliver &deliver, Observe &observe, bool fromErrDst = false)
{
  buffer.syncThrough(kRxDescBytes);
  const uint8_t *va = buffer.va;
  const uint32_t info14 = get32(va + kRxDescInfo14), info13 = get32(va + kRxDescInfo13);
  const uint32_t info5 = get16(va + kRxDescInfo5), info11 = get32(va + kRxDescInfo11);
  const uint32_t pad = (info5 >> kRxDescL3PadShift) & kRxDescL3PadMask;
  const uint32_t length = get32(va + kRxDescInfo10) & kRxDescMsduLenMask;
  const uint32_t decap = (info11 >> kRxDescDecapShift) & kRxDescDecapMask;
  dp.st.lastDecap = decap;
  bool amsdu = !first || !last;
  if (first) {
    beginMpdu(mpdu, va);
    if constexpr (Awdl) captureMpduStart(mpdu, va);
    amsdu = amsdu || (get32(va + kRxDescMpduInfo6) & kRxDescAmsduPresent);
  }
  // Every way out of here but a passed subframe leaves the MPDU closed.
  DpRxMpdu now = mpdu;
  mpdu.open = false;
  if (last) mpdu = {};
  const uint8_t *transmitter = now.taValid ? now.ta : nullptr;
  const uint16_t peerId = now.peerId;
  // Known by the ring entry alone, before the descriptor's checks: a buffer of such an MSDU that is not done or carries an
  // error bit begins the chain all the same (its last buffer would otherwise pass for a frame), and whatever its last buffer's
  // descriptor says, it ends it. The entry after a chain is never left behind as still chained.
  const bool inChain = continuation || chained;
  chained = continuation;
  if (inChain) {
    mpdu.open = now.open && !last;   // a later subframe that is not put together takes only itself away
    ++dp.st.rxMulti;
    observe(transmitter, peerId, nullptr, 0);
    return false;
  }
  if (!(info14 & kRxDescMsduDone)) {
    ++dp.st.rxNotDone;
    return false;
  }
  if (info13 & kRxDescErrors) {
    ++dp.st.rxErrors;
    dp.st.lastErrors = info13 & kRxDescErrors;
    return false;
  }
  const bool validLength = length >= 14 && kRxDescBytes + pad + length <= kRxBufferBytes;
  const bool ethernet = !(info13 & kRxDescNullData) && decap == kRxDecapEthernet && validLength;
  if (ethernet) buffer.syncThrough(kRxDescBytes + pad + length);
  const uint8_t *frame = va + kRxDescBytes + pad;
  bool forUs = true;
  if (ethernet && amsdu) {
    if (first) now.begin(frame, info13);
    if (get16(va + kRxDescInfo7) & kRxDescAmsduParserError) now.open = false;
    mpdu.open = now.open && !last;
    forUs = now.open && now.forUs(frame, info13);
    if (!forUs) ++dp.st.rxAmsduDropped;
    if (!now.open) {
      observe(transmitter, peerId, nullptr, 0);
      return false;
    }
  }
  observe(transmitter, peerId, ethernet && forUs ? frame : nullptr, ethernet && forUs ? length : 0);
  if (info13 & kRxDescNullData) {
    ++dp.st.rxNullData;
  } else if (decap != kRxDecapEthernet) {
    ++dp.st.rxNotEthernet;
  } else if (!validLength) {
    ++dp.st.rxTooLong;
  } else {
    if (!forUs) return false;
    const bool eapol = frame[12] == 0x88 && frame[13] == 0x8e;
    ++dp.st.rxFrames;
    if ((info13 & kRxDescMcbc) && (!transmitter || !memcmp(transmitter, dp.bssid, 6))) ++dp.st.groupRead;
    if (amsdu) ++dp.st.rxAmsdu;
    dp.st.rxBytes += length;
    if (eapol) {
      ++dp.st.rxEapol;
      dp.st.lastEapolLength = length;
    }
    dp.rxChecksumGood = dpRxChecksumGood(va);
    const DpRxKind kind = eapol ? kDpRxEapol : kDpRxEthernet;
    if constexpr (Awdl) deliver(kind, rxMetaOf(now, va, first, last, fromErrDst), frame, length);
    else deliver(kind, frame, length);
    dp.rxChecksumGood = false;
    return true;
  }
  return false;
}

inline bool isOwnedLinkAddr(const Dp &dp, const uint8_t *info)
{
  const uint32_t index = cookieOf(info);
  return dp.linkVa && index < dp.linkDescs && ((get32(info + 4) >> kRxBufRbmShift) & 0xfu) == kDpRbmIdleDescDev0 &&
         addrOf(info) == dp.linkBus + uint64_t(index) * kDpLinkDescBytes;
}

// How many owned link descriptors a chain holds (at most kDpMaxLinkChain; a cycle ends the count).
inline uint32_t countOwnedLinkChain(const Dp &dp, const uint8_t *first)
{
  auto next = [&](const uint8_t *p) -> const uint8_t * {
    if (!p || !isOwnedLinkAddr(dp, p)) return nullptr;
    return dp.linkVa + uint64_t(cookieOf(p)) * kDpLinkDescBytes + kDpLinkNextAt;
  };
  const uint8_t *slow = first, *fast = next(first);
  uint32_t count = 0;
  while (count < kDpMaxLinkChain && slow && isOwnedLinkAddr(dp, slow)) {
    ++count;
    slow = next(slow);
    if (fast) fast = next(fast);
    if (fast) fast = next(fast);
    if (slow && fast && isOwnedLinkAddr(dp, slow) && isOwnedLinkAddr(dp, fast) && cookieOf(slow) == cookieOf(fast)) break;
  }
  return count;
}

inline uint32_t linkReturnFree(const Dp &dp)
{
  const CeRing &release = dp.linkReturn;
  if (!release.entries) return 0;
  return (slotOf(release, load(release.theirs)) + release.entries - 1 - release.ours) % release.entries;
}

// What the chip has taken of the link descriptors given back.
inline void reapLinkReturn(Dp &dp)
{
  CeRing &release = dp.linkReturn;
  const uint32_t tail = slotOf(release, load(release.theirs));
  dp.exceptionLinksConsumed = dp.exceptionLinksConsumed + dpRingAdvance(release.taken, tail, release.entries);
  release.taken = tail;
}

inline void pushLinkReturn(Dp &dp, uint32_t lo, uint32_t hi)
{
  CeRing &release = dp.linkReturn;
  uint8_t *command = release.va + release.ours * release.words * 4;
  put32(command, lo);
  put32(command + 4, hi);
  put32(command + 8, kDpRelSrcSw | kDpWbmPutInIdle | kDpWbmMsduLink);
  for (uint32_t word = 3; word < release.words; ++word) put32(command + word * 4, 0);
  release.ours = (release.ours + 1) % release.entries;
  dp.exceptionLinksReturned = dp.exceptionLinksReturned + 1;
}

inline void publishLinkReturn(Dp &dp, const ChipIo &io)
{
  // Order link descriptor reads as well as release command writes before returning ownership.
#if defined(__aarch64__)
  __asm__ volatile("dmb osh" ::: "memory");
#else
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
  write(dp, io, dp.linkReturn.r2, dp.linkReturn.ours * dp.linkReturn.words);
}

// AWDL: the receive DMA's non-monitor destination ring (hal_reo_entrance_ring). With the MD/MO selection, frames of AWDL peers
// outside the address search come here as MSDU link descriptor chains (or single buffers); so may some of en0's own. Every
// buffer goes back to the refill ring and every owned link descriptor to the idle list; a clean 802.3 MSDU (routed, no error)
// goes through en0's checks marked fromErrDst, anything else non-fatal to AWDL only (allowNonEth). A chain the return ring has
// no room for waits at errors.ours.
template <class DeliverEx, class Observe>
inline uint32_t pollErrDst(Dp &dp, uint32_t free, DeliverEx &deliverEx, Observe &observe, bool allowNonEth)
{
  HttRx *rx = dp.rx;
  if (!rx || !rx->errDstOwnedByDp || !rx->ring[kHttErrDst].announced) return 0;
  HttRing &errors = rx->ring[kHttErrDst];
  const uint32_t head = httdetail::slotOf(errors, load(errors.head));
  if (head == errors.ours) return 0;
  uint32_t seen = 0;
  DpRxMpdu mpdu, awdlMpdu;   // en0's and AWDL's A-MSDU state within one MPDU, as on REO2SW1
  auto give = [&](uint32_t index) {
    if (httRefillPost(*rx, index, true)) ++dp.st.errDstBufRecycled;
    else ++dp.st.rxRecycleFull;
  };
  auto single = [&](uint32_t index, uint32_t push, uint32_t error, bool fatal, uint32_t place, bool stray) {
    RxBufferView buffer{rx->refillVa[index], rx->refillCache};
    if (fatal || !buffer.va) {
      mpdu = awdlMpdu = {};
      return;
    }
    buffer.syncThrough(kRxDescBytes);
    countGroupMissed(dp, buffer, push, error);
    const uint8_t *va = buffer.va;
    const uint32_t info5 = get16(va + kRxDescInfo5);
    const bool first = (info5 & kRxDescFirstMsdu) || (place & kDpMsduFirst), last = (info5 & kRxDescLastMsdu) || (place & kDpMsduLast);
    const uint32_t decap = decapOf(va);
    const bool cleanEth = push == kDpEntrPushRouting && !error && decap == kRxDecapEthernet;
    if (first) mpdu = {};
    if (cleanEth) awdlMpdu = {};
    if (!allowNonEth && !cleanEth) {
      mpdu = {};
      return;
    }
    dp.st.lastErrDstPush = push;
    dp.st.lastErrDstCode = error;
    dp.st.lastErrDstDecap = decap;
    dp.st.lastErrDstInfo13 = get32(va + kRxDescInfo13);
    dp.st.lastErrDstLen = get32(va + kRxDescInfo10) & kRxDescMsduLenMask;
    dp.st.lastErrDstFc = get16(va + kRxDescFrameCtrl);
    bool delivered = false;
    if (cleanEth) {
      bool chained = false;
      dp.rxDeliveryBuffer = index;
      if (stray) mpdu = {};
      else delivered = deliverBuffer<true>(dp, buffer, false, chained, first, last, mpdu, deliverEx, observe, true);
      dp.rxDeliveryBuffer = kRxRefillEntries;
    } else {
      mpdu = {};
      delivered = deliverOther(buffer, first, last, stray, true, true, awdlMpdu, deliverEx);
    }
    if (delivered) ++dp.st.errDstDelivered;
  };
  while (errors.ours != head) {
    const uint8_t *e = errors.va + errors.ours * errors.entryWords * 4;
    const uint32_t chain = countOwnedLinkChain(dp, e);
    if (chain > free) {
      dp.exceptionReturnFull = dp.exceptionReturnFull + 1;
      break;
    }
    const uint32_t info1 = get32(e + kDpEntrInfo1At);
    const uint32_t push = info1 & kDpEntrRxdmaPushMask, error = (info1 >> kDpEntrRxdmaErrShift) & kDpEntrRxdmaErrMask;
    const bool fatal = push > kDpEntrPushRouting ||
                       (push == kDpEntrPushErrDetected && ((1u << error) & kDpRxdmaFatalErrMask) != 0);
    errors.ours = (errors.ours + 1) % errors.entries;
    ++seen;
    ++rx->errorsSeen;
    ++dp.st.errDstEntries;
    mpdu = awdlMpdu = {};
    if (!chain) {
      const uint32_t cookie = cookieOf(e);
      if (httRefillOwns(*rx, cookie, addrOf(e))) {
        const uint32_t index = httRefillIndex(cookie);
        uint32_t info5 = 0;
        if (rx->refillVa[index]) {
          RxBufferView{rx->refillVa[index], rx->refillCache}.syncThrough(kRxDescBytes);
          info5 = get16(rx->refillVa[index] + kRxDescInfo5);
        }
        single(index, push, error, fatal, 0, !(info5 & (kRxDescFirstMsdu | kRxDescLastMsdu)));
        give(index);
      } else if (addrOf(e)) {
        ++dp.st.errDstForeign;
      }
      continue;
    }
    // An MSDU over several buffers: they are given back once it is put together, which reads them again.
    const uint8_t *parts[kDpReasmMaxBufs] = {};
    uint32_t held[kDpReasmMaxBufs] = {}, count = 0;
    bool open = false, poisoned = false, partsFirst = false;
    auto closeParts = [&] {
      for (uint32_t i = 0; i < count; ++i) give(held[i]);
      count = 0;
      open = poisoned = partsFirst = false;
    };
    uint32_t lo = get32(e), hi = get32(e + 4);
    for (uint32_t hop = 0; hop < chain; ++hop) {
      const uint8_t *link = dp.linkVa + uint64_t(hi >> 12) * kDpLinkDescBytes;
      const uint32_t nextLo = get32(link + kDpLinkNextAt), nextHi = get32(link + kDpLinkNextAt + 4);
      ++dp.st.errDstLinks;
      for (uint32_t m = 0; m < kDpMsdusPerLink; ++m) {
        const uint8_t *info = link + kDpLinkMsduAt + m * kDpLinkMsduBytes;
        if (!addrOf(info)) break;   // Slots past the first empty one may still name live buffers.
        const uint32_t cookie = cookieOf(info), index = httRefillIndex(cookie), place = get32(info + kDpLinkMsduInfoAt);
        const bool ours = httRefillOwns(*rx, cookie, addrOf(info)), more = place & kDpMsduContinuation;
        if (!more && !open) {
          if (ours) single(index, push, error, fatal, place, false);
          else mpdu = awdlMpdu = {};
        } else {
          mpdu = awdlMpdu = {};
          if (!open) {
            open = true;
            partsFirst = place & kDpMsduFirst;
          }
          if (!ours || !rx->refillVa[index] || count == kDpReasmMaxBufs) {
            poisoned = true;
          } else {
            held[count] = index;
            parts[count++] = rx->refillVa[index];
            if (!more) {
              if (allowNonEth && !fatal && !poisoned &&
                  deliverCoalescedEx(dp, parts, count, partsFirst, place & kDpMsduLast, deliverEx)) {
                ++dp.st.errDstCoalesced;
                dp.st.errDstDelivered += count;
              } else if (allowNonEth) {
                ++dp.st.errDstCoalesceDrop;
              }
              closeParts();
              continue;
            }
            continue;
          }
          if (!more) {
            if (allowNonEth) ++dp.st.errDstCoalesceDrop;
            closeParts();
          }
        }
        if (ours) give(index);
        else ++dp.st.excBufOther;
      }
      pushLinkReturn(dp, lo, hi);
      --free;
      lo = nextLo;
      hi = nextHi;
    }
    if (open) {
      if (allowNonEth) ++dp.st.errDstCoalesceDrop;
      closeParts();
    }
  }
  return seen;
}
}  // namespace dpdetail

// AWDL's receive on or off (WifiAwdlBridge.h, from the MD/MO selection's first send until it is taken back): while on, the
// receive DMA's non-monitor destination ring is the data path's (httTurn passes it over) and a buffer given back loses its done
// and mpdu_start words before it is posted again. Off, the station's data path is as without AWDL. An A-MSDU under way at the
// switch is dropped: its first subframe passed the other mode's checks.
inline void dpAwdlRx(Dp &dp, bool on)
{
  if (!dp.rx || dp.rx->errDstOwnedByDp == on) return;
  dp.rx->errDstOwnedByDp = on;
  dp.rxMpduReo = dp.rxMpduRel = dp.awdlMpduReo = dp.awdlMpduRel = {};
}

// One turn: the transmit completions, the received MSDUs (each delivered and its buffer posted again), the release rings'
// buffers posted again, the exception ring and the REO command statuses. `deliver(kind, frame, length)` gets each frame;
// the frame lives in the receive buffer only until deliver returns. Returns how many entries were seen.
struct DpIgnoreRx {
  void operator()(const uint8_t *, uint16_t, const uint8_t *, uint32_t) const {}
};

namespace dpdetail {
template <bool Awdl, class Deliver, class Observe>
__attribute__((noinline)) inline uint32_t poll(Dp &dp, const ChipIo &io, Deliver &deliver, Observe &observe, const Msix *msix,
                                               DpRxExceptions *rxExceptions, bool allowNonEth)
{
  uint32_t seen = 0;
  if (!dp.programmed) return 0;
  const uint64_t irqs = msix ? msix->dpIrqCount() : dp.lastDpIrqs;
  const bool splitDp = msix && msix->splitDp();
  // Snapshot before reaping. Multiple deliveries between polls coalesce into one empty turn per ring.
  uint64_t ringIrqs[kDpMsiRingCount] = {};
  if (splitDp) {
    for (unsigned i = 0; i < kDpMsiRingCount; ++i) ringIrqs[i] = msix->dpRingIrqCount(DpMsiRing(i));
  }
  auto record = [&](DpMsiRing ring, uint32_t head, uint32_t tail, uint32_t reaped) {
    dp.activity(ring).record(head, tail, reaped, ringIrqs[unsigned(ring)], splitDp);
  };
  // TCL is a source ring. Hardware reaps its entries and advances the tail.
  CeRing &tcl = dp.tcl;
  const uint32_t tclTail = tcl.taken == tcl.ours ? tcl.taken : slotOf(tcl, load(tcl.theirs));
  const uint32_t tclReaped = dp.tclReapedSincePoll + dpRingAdvance(tcl.taken, tclTail, tcl.entries);
  record(DpMsiRing::tcl, tcl.ours, tclTail, tclReaped);
  tcl.taken = tclTail;
  dp.tclReapedSincePoll = 0;
  // The command requests status without waiting for it, as in ath12k/wifi7/dp_rx.c:148-172. Keep the status ring drained.
  {
    CeRing &r = dp.reoStatus;
    const uint32_t head = slotOf(r, load(r.theirs));
    if (r.ours != head) {
      do {
        const uint8_t *entry = r.va + r.ours * r.words * 4;
        if (((get32(entry) >> kReoTlvTagShift) & kReoTlvTagMask) == kReoUpdateRxQueueStatusTag) {
          ++dp.st.reoUpdateStatuses;
          if ((get32(entry + 8) >> kReoStatusExecShift) & kReoStatusExecMask) ++dp.st.reoUpdateFailures;
        }
        ++seen;
        r.ours = (r.ours + 1) % r.entries;
      } while (r.ours != head);
      publishTail(dp, io, r);
    }
  }
  // ---- transmit completions
  {
    CeRing &r = dp.txComp;
    const uint32_t head = slotOf(r, load(r.theirs));
    const uint32_t tail = r.ours;
    bool moved = false;
    while (r.ours != head) {
      const uint8_t *e = r.va + r.ours * r.words * 4;
      const uint32_t cookie = cookieOf(e), info0 = get32(e + 8);
      const uint32_t source = info0 & kDpRelSrcMask, reason = (info0 >> kDpTqmReasonShift) & kDpTqmReasonMask;
      ++dp.st.txCompletions;
      dp.st.lastTxSource = source;
      dp.st.lastTxReason = reason;
      if (source == kDpRelSrcTqm) {
        if (reason == 0) ++dp.st.txAcked;
        else ++dp.st.txNotAcked;
      } else if (source == kDpRelSrcFw) {
        ++dp.st.txFwReleased;
      } else {
        ++dp.st.txOtherRelease;
      }
      const uint32_t index = cookie & (kDpTxBuffers - 1);
      const DpTxBuf &buffer = dp.tx[index];
      const uint32_t expected = ((buffer.generation << kDpTxIndexBits) | index) & kDpTxCookieMask;
      const bool valid = buffer.busy && !buffer.retiring && addrOf(e) == buffer.submittedBus && cookie == expected;
      if (dp.txOutcomes) dp.txOutcomes->complete(info0, valid);
      if (valid) {
        if (source == kDpRelSrcTqm && reason == 0 && buffer.unicast) ++dp.st.txUnicastAcked;
        if (buffer.mapped) {
          dp.txUnmap(index);
          dp.tx[index].retiring = true;
          dp.tx[index].nextRetired = dp.txRetired;
          dp.txRetired = uint16_t(index);
        } else {
          dpReturnTx(dp, index);
        }
      } else {
        ++dp.st.txBadCookie;
      }
      r.ours = (r.ours + 1) % r.entries;
      moved = true;
      ++seen;
    }
    if (moved) publishTail(dp, io, r);
    if (dp.txRetired != kDpTxBuffers && dp.txSync()) {
      while (dp.txRetired != kDpTxBuffers) {
        const uint32_t index = dp.txRetired;
        dp.txRetired = dp.tx[index].nextRetired;
        dpReturnTx(dp, index);
      }
    }
    record(DpMsiRing::txComp, head, tail, dpRingAdvance(tail, r.ours, r.entries));
  }
  // ---- received MSDUs
  {
    CeRing &r = dp.reo;
    const uint32_t head = slotOf(r, load(r.theirs));
    const uint32_t tail = r.ours;
    bool moved = false;
    while (r.ours != head) {
      const uint8_t *e = r.va + r.ours * r.words * 4;
      r.ours = (r.ours + 1) % r.entries;
      moved = true;
      ++seen;
      ++dp.st.rxEntries;
      const uint32_t info0 = get32(e + 28), msdu = get32(e + 16);
      if (info0 & kDpReoBufTypeLinkDesc) {   // a link descriptor on the data ring: not ours to read at this level
        ++dp.st.rxLinkDesc;
        dp.rxMpduReo = dp.awdlMpduReo = {};
        continue;
      }
      const uint32_t cookie = cookieOf(e);
      const uint32_t index = httRefillIndex(cookie);
      HttRx *rx = dp.rx;
      // The ring's chain memory follows every buffer entry, read or not: a first buffer the cookie check turns away, or one
      // without a mapping, began its MSDU all the same, so the buffer after it is never taken for a frame.
      const bool continuation = (msdu & kDpMsduContinuation) != 0;
      if (!rx || !httRefillOwns(*rx, cookie, addrOf(e))) {
        dp.rxContinuationReo = continuation;
        dp.rxMpduReo = dp.awdlMpduReo = {};
        ++dp.st.rxBadCookie;
        continue;
      }
      RxBufferView buffer{rx->refillVa[index], rx->refillCache};
      dp.rxDeliveryBuffer = index;
      bool other = false;
      if constexpr (Awdl) {
        if (allowNonEth && buffer.va) {
          buffer.syncThrough(kRxDescBytes);
          other = decapOf(buffer.va) != kRxDecapEthernet;
          if (other)
            deliverOther(buffer, (msdu & kDpMsduFirst) != 0, (msdu & kDpMsduLast) != 0, continuation || dp.rxContinuationReo,
                         false, false, dp.awdlMpduReo, deliver);
        }
        if (!other) dp.awdlMpduReo = {};
      }
      if (buffer.va && !other)
        deliverBuffer<Awdl>(dp, buffer, continuation, dp.rxContinuationReo, (msdu & kDpMsduFirst) != 0,
                            (msdu & kDpMsduLast) != 0, dp.rxMpduReo, deliver, observe);
      else {
        dp.rxContinuationReo = continuation;
        dp.rxMpduReo = {};
      }
      dp.rxDeliveryBuffer = kRxRefillEntries;
      // the buffer goes back into the refill ring whatever its frame was
      if (httRefillPost(*rx, index, true)) ++dp.st.rxRecycled;
      else ++dp.st.rxRecycleFull;
    }
    if (moved) publishTail(dp, io, r);
    record(DpMsiRing::reo, head, tail, dpRingAdvance(tail, r.ours, r.entries));
  }
  // ---- the reorder unit's exceptions (2026-11-20, WIFI-RX-STALL.md): the frames are dropped, their receive buffers are not.
  // An entry names an MSDU link descriptor (one of ours: its cookie is its index in the bank, its address that slot's) whose MSDU
  // details carry the receive buffers, or, with buffer type MSDU, one receive buffer itself. Every such buffer goes back into the
  // refill ring. Reserve SW2WBM0 space for every owned link before advancing the exception tail or recycling a buffer.
  {
    CeRing &r = dp.reoExc;
    const uint32_t head = slotOf(r, load(r.theirs));
    const uint32_t tail = r.ours;
    CeRing &release = dp.linkReturn;
    // REO and AWDL share one SW2WBM reservation and doorbell. A chain is
    // admitted only if every link fits in the space left by both consumers.
    if (release.ours != release.taken) reapLinkReturn(dp);
    const uint32_t releaseHead = release.ours;
    uint32_t free = release.entries ? release.entries - 1 - dpRingAdvance(release.taken, releaseHead, release.entries) : 0;
    while (r.ours != head) {
      const uint8_t *e = r.va + r.ours * r.words * 4;
      const uint32_t info0 = get32(e + 28);
      const bool isLink = (info0 & kDpReoBufTypeLinkDesc) != 0;
      const uint32_t chain = isLink ? countOwnedLinkChain(dp, e) : 0;
      if (chain > free) {
        dp.exceptionReturnFull = dp.exceptionReturnFull + 1;
        break;
      }
      dp.st.lastPushReason = (info0 >> kDpReoPushShift) & 0x3u;
      dp.st.lastErrorCode = (info0 >> kDpReoErrShift) & 0x1fu;
      if (rxExceptions) {
        ++rxExceptions->push[dp.st.lastPushReason];
        if (dp.st.lastPushReason == 0) ++rxExceptions->error[dp.st.lastErrorCode];
      }
      r.ours = (r.ours + 1) % r.entries;
      ++seen;
      ++dp.st.excEntries;
      HttRx *rx = dp.rx;
      auto takeBack = [&](const uint8_t *info) {
        const uint64_t bus = addrOf(info);
        const uint32_t cookie = cookieOf(info);
        if (rx && httRefillOwns(*rx, cookie, bus) && httRefillPost(*rx, httRefillIndex(cookie), true))
          ++dp.st.excBufRecycled;
        else if (bus)
          ++dp.st.excBufOther;
      };
      if (!isLink) {
        takeBack(e);
        continue;
      }
      if (!chain) {
        ++dp.st.excLinkForeign;
        continue;
      }
      const uint8_t *address = e;
      for (uint32_t hop = 0; hop < chain; ++hop) {
        ++dp.st.excLinks;
        const uint8_t *link = dp.linkVa + uint64_t(cookieOf(address)) * kDpLinkDescBytes;
        for (uint32_t m = 0; m < kDpMsdusPerLink; ++m) {
          const uint8_t *info = link + kDpLinkMsduAt + m * kDpLinkMsduBytes;
          if (!addrOf(info)) break;
          takeBack(info);
        }
        pushLinkReturn(dp, get32(address), get32(address + 4));
        address = link + kDpLinkNextAt;
      }
      free -= chain;
    }
    uint32_t errors = 0;
    if constexpr (Awdl) {
      errors = pollErrDst(dp, free, deliver, observe, allowNonEth);
      seen += errors;
    }
    if (release.ours != releaseHead) publishLinkReturn(dp, io);
    if (errors) httdetail::publishTail(dp.rx->ring[kHttErrDst]);
    if (r.ours != tail) publishTail(dp, io, r);
    record(DpMsiRing::reoExc, head, tail, dpRingAdvance(tail, r.ours, r.entries));
  }
  // ---- released receive buffers (ring 3, this chip's host's receive error ring)
  {
    CeRing &r = dp.rel3;
    const uint32_t head = slotOf(r, load(r.theirs));
    const uint32_t tail = r.ours;
    bool moved = false;
    while (r.ours != head) {
      const uint8_t *e = r.va + r.ours * r.words * 4;
      const uint32_t cookie = cookieOf(e);
      const uint32_t index = httRefillIndex(cookie);
      r.ours = (r.ours + 1) % r.entries;
      moved = true;
      ++seen;
      ++dp.st.relEntries;
      HttRx *rx = dp.rx;
      const bool ours = rx && httRefillOwns(*rx, cookie, addrOf(e));
      // why it was released: info0 (word 2) the source (2:0), the receive DMA's push reason (18:17) and error (23:19), the
      // reorder unit's push reason (25:24) and error (30:26)
      const uint32_t info0 = get32(e + 8);
      DpRelRecord rec;
      rec.source = info0 & kDpRelSrcMask;
      rec.rxdmaPush = (info0 >> 17) & 0x3u;
      rec.rxdmaError = (info0 >> 19) & 0x1fu;
      rec.reoPush = (info0 >> 24) & 0x3u;
      rec.reoError = (info0 >> 26) & 0x1fu;
      ++dp.st.relBySource[rec.source];
      if (rec.source == kDpRelSrcRxdma) ++dp.st.relRxdmaError[rec.rxdmaError];
      if (rec.source == kDpRelSrcReo) ++dp.st.relReoError[rec.reoError];
      if (ours && rx->refillVa[index]) {
        const uint8_t *va = rx->refillVa[index];
        RxBufferView buffer{va, rx->refillCache};
        buffer.syncThrough(kRxDescBytes);
        if (rec.source == kDpRelSrcRxdma) countGroupMissed(dp, buffer, rec.rxdmaPush, rec.rxdmaError);
        const uint32_t info5 = get16(va + kRxDescInfo5);
        rec.descRead = true;
        rec.info13 = get32(va + kRxDescInfo13);
        rec.length = get32(va + kRxDescInfo10) & kRxDescMsduLenMask;
        const uint32_t pad = (info5 >> kRxDescL3PadShift) & kRxDescL3PadMask;
        const uint8_t *frame = va + kRxDescBytes + pad;
        if (rec.length >= 14 && kRxDescBytes + pad + 14 <= kRxBufferBytes) {
          buffer.syncThrough(kRxDescBytes + pad + 14);
          rec.groupAddressed = (frame[0] & 1) != 0;
          rec.etherType = uint32_t(frame[12]) << 8 | frame[13];
        }
        if (rec.groupAddressed || (rec.info13 & kRxDescMcbc)) ++dp.st.relGroup;
        else ++dp.st.relUnicast;
        // The reorder unit may release group frames for which it has no queue. Apply the usual RX checks and deliver them.
        dp.rxDeliveryBuffer = index;
        const bool noQueue = rec.source == kDpRelSrcReo && rec.reoPush == 0 && rec.reoError == kDpReoErrQueueAddrZero;
        if (!noQueue && rec.source == kDpRelSrcReo) dp.rxMpduRel = {};
        if (noQueue &&
            deliverBuffer<Awdl>(dp, buffer, false, dp.rxContinuationRel, (info5 & kRxDescFirstMsdu) != 0,
                                (info5 & kRxDescLastMsdu) != 0, dp.rxMpduRel, deliver, observe))
          ++dp.st.relDelivered;
        // On the AWDL device a peer's data frame (address 2 not the BSSID) is released by the receive DMA with push reason 0
        // (error detected) or 1 (routing), never 2 (flush): its single-buffer MSDUs go to AWDL only. An A-MSDU's come one after
        // the other, each with an entry of its own.
        if constexpr (Awdl) {
          if (allowNonEth && rec.source == kDpRelSrcRxdma && rec.rxdmaPush <= kDpEntrPushRouting) {
            const bool place = info5 & (kRxDescFirstMsdu | kRxDescLastMsdu);
            deliverOther(buffer, (info5 & kRxDescFirstMsdu) != 0, (info5 & kRxDescLastMsdu) != 0,
                         (get32(e + kDpRelInfo3At) & kDpRelContinuation) || (!place && !dp.awdlMpduRel.open), true, false,
                         dp.awdlMpduRel, deliver);
          } else {
            dp.awdlMpduRel = {};
          }
        }
        dp.rxDeliveryBuffer = kRxRefillEntries;
      } else {
        dp.rxMpduRel = dp.awdlMpduRel = {};
      }
      if (dp.st.relRecorded < kDpRelRecords) dp.st.rel[dp.st.relRecorded++] = rec;
      if (ours && httRefillPost(*rx, index, true))
        ++dp.st.relRecycled;
      else
        ++dp.st.relOther;
    }
    if (moved) publishTail(dp, io, r);
    record(DpMsiRing::rel3, head, tail, dpRingAdvance(tail, r.ours, r.entries));
  }
  if (dp.rx) {
    // A drain may run several passes before the next control turn. Give
    // waiting pages the same tail snapshot and publish the combined batch.
    if (dp.rx->refillWaitCount) httRefillRetry(*dp.rx, httRefillBatchTail(*dp.rx));
    else httRefillFlush(*dp.rx);
  }
  if (irqs != dp.lastDpIrqs && !seen && !tclReaped) dp.emptyInterruptTurns = dp.emptyInterruptTurns + 1;
  dp.lastDpIrqs = irqs;
  return seen;
}
}  // namespace dpdetail

template <class Deliver, class Observe = DpIgnoreRx>
inline uint32_t dpPoll(Dp &dp, const ChipIo &io, Deliver deliver, Observe observe = {}, const Msix *msix = nullptr,
                       DpRxExceptions *rxExceptions = nullptr)
{
  return dpdetail::poll<false>(dp, io, deliver, observe, msix, rxExceptions, false);
}

// The same turn while AWDL receives (dpAwdlRx on): `deliverEx(kind, meta, frame, length)` gets en0's frames with their
// metadata (the caller applies dpAllowEn0Frame) and, with `allowNonEth`, AWDL's frames as kDpRxOther; the non-monitor
// destination ring is drained too.
template <class DeliverEx, class Observe = DpIgnoreRx>
inline uint32_t dpPollEx(Dp &dp, const ChipIo &io, DeliverEx deliverEx, bool allowNonEth, Observe observe = {},
                         const Msix *msix = nullptr, DpRxExceptions *rxExceptions = nullptr)
{
  return dpdetail::poll<true>(dp, io, deliverEx, observe, msix, rxExceptions, allowNonEth);
}

namespace dpdetail {
inline bool pending(const CeRing &r) { return r.va && r.ours != slotOf(r, load(r.theirs)); }
inline bool reoExcPending(const Dp &dp)
{
  const CeRing &r = dp.reoExc;
  if (!pending(r)) return false;
  const uint8_t *e = r.va + r.ours * r.words * 4;
  if (!(get32(e + 28) & kDpReoBufTypeLinkDesc)) return true;
  return countOwnedLinkChain(dp, e) <= linkReturnFree(dp);
}
// The non-monitor destination ring while AWDL receives; a chain the return ring has no room for is not pending.
inline bool errDstPending(const Dp &dp)
{
  if (!dp.rx || !dp.rx->errDstOwnedByDp) return false;
  const HttRing &errors = dp.rx->ring[kHttErrDst];
  if (!errors.announced || httdetail::slotOf(errors, httdetail::load(errors.head)) == errors.ours) return false;
  const uint32_t need = countOwnedLinkChain(dp, errors.va + errors.ours * errors.entryWords * 4);
  return !need || linkReturnFree(dp) >= need;
}
}  // namespace dpdetail

// Whether a ring that raises an interrupt has something the next dpPoll takes: the sleep's look before and after it
// (WifiIrq.h), after ath12k's ath12k_pci_ext_grp_napi_poll. The reorder unit's status ring is not here: it has no MSI
// (kDpBlockReoSetup), nobody waits for its entries, and an entry in it is no lost interrupt. Nor has AWDL's ring one: without
// its filter open (`awdlData` false) it holds errors only, which the next turn takes.
inline bool dpTrafficPending(const Dp &dp, bool awdlData = true)
{
  using namespace dpdetail;
  return dp.programmed && (pending(dp.reo) || pending(dp.txComp) || pending(dp.rel3) ||
                           reoExcPending(dp) || (awdlData && errDstPending(dp)));
}

// Whether something waits for room the chip makes, or for the SMMU, without an interrupt: an exception for the link return ring,
// a receive buffer for the refill ring, a transmitted packet for the translation's invalidation.
inline bool dpWaitsForRoom(const Dp &dp)
{
  return dp.programmed && (dpdetail::pending(dp.reoExc) || (dp.rx && dp.rx->refillWaitCount) || dp.txRetired != kDpTxBuffers);
}

constexpr unsigned kDpPollPasses = 8;

// The first pass services teardown too. New work earns another pass until a stop, an empty pass, or the budget.
// True means the last pass still had work and the ladder should run its control path again before sleeping.
template <class Poll, class Stopping>
inline bool dpDrain(Poll poll, Stopping stopping)
{
  for (unsigned pass = 0; pass < kDpPollPasses; ++pass)
    if (!poll() || stopping()) return false;
  return true;
}

}  // namespace pianowifi
