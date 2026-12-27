// SPDX-License-Identifier: BSD-2-Clause-Patent
// M1 discovery. The ladder is the only owner of firmware, ROC, protocol and DMA state.
// IOUC callers hand over bounded copies through AwdlSettings. No interrupt calls into this file.
#pragma once
#include "PianoWifiAwdlAbi.h"
#include "WifiDmaLayout.h"
#include "awdl/nw_awdl_proto.h"

namespace pianowifi {

struct AwdlSettings {
  bool enabled = false;
  uint32_t mode = 0;
  uint8_t mac[6] = {};
  uint16_t freq[16] = {};
  size_t count = 0;
  pw_awdl_election_params election = {};
  uint8_t services[NW_AWDL_MAX_SERVICE_TLVS] = {};
  size_t bytes = 0;
  bool dirty = false, scheduleChanged = false, electionChanged = false, servicesChanged = false;

  int configure(int on, uint32_t operMode, const uint8_t *address)
  {
    if (on && (!address || !nw_p2p_mac_is_valid_unicast(address))) return -1;
    if (address) memcpy(mac, address, sizeof mac);
    enabled = on && operMode;
    mode = operMode;
    dirty = true;
    return 0;
  }
  int setSequence(const uint16_t *f, size_t n)
  {
    if (!f || !n || n > NW_AWDL_CHANSEQ_LEN) return -1;
    for (size_t i = 0; i < n; ++i)
      if (f[i] && !nw_awdl_is_supported_channel(f[i])) return -1;
    memcpy(freq, f, n * sizeof *f);
    count = n;
    dirty = scheduleChanged = true;
    return 0;
  }
  int setServices(const uint8_t *p, size_t n)
  {
    if (n > sizeof services || nw_awdl_validate_tlvs(p, n, nullptr)) return -1;
    if (n) memcpy(services, p, n);
    bytes = n;
    dirty = servicesChanged = true;
    return 0;
  }
  int setElection(const pw_awdl_election_params &p)
  {
    if (p.has_id) { election.election_id = p.election_id; election.has_id = 1; }
    if (p.has_metric) { election.self_metric = p.self_metric; election.has_metric = 1; }
    if (p.has_counter) { election.master_counter = p.master_counter; election.has_counter = 1; }
    dirty = electionChanged = true;
    return 0;
  }
};

struct AwdlAction {
  uint8_t dst[6] = {}, body[NW_AWDL_MAX_FRAME_LEN - NW_IEEE80211_HDR_LEN] = {};
  uint32_t freq = 0;
  size_t bytes = 0;
  int put(const uint8_t *da, uint32_t mhz, const uint8_t *p, size_t n)
  {
    if (!p || n < 16 || n > sizeof body || (mhz && !nw_awdl_is_social_channel(mhz)) ||
        p[0] != NW_WLAN_CATEGORY_VENDOR_SPEC || p[1] != NW_AWDL_OUI_0 || p[2] != NW_AWDL_OUI_1 ||
        p[3] != NW_AWDL_OUI_2 || p[4] != NW_AWDL_ACTION_TYPE || !p[5] || nw_awdl_validate_tlvs(p + 16, n - 16, nullptr))
      return -1;
    if (da) memcpy(dst, da, sizeof dst);
    else memset(dst, 0xff, sizeof dst);
    freq = mhz;
    memcpy(body, p, n);
    bytes = n;
    return 0;
  }
};

struct AwdlTransport {
  void *ctx = nullptr;
  int (*wmi)(void *, const uint8_t *, uint32_t) = nullptr;
  int (*htt)(void *, const uint8_t *, uint32_t) = nullptr;
  void (*btCoex)(void *, bool) = nullptr;
};

// Bounded Ethernet TX queue for awdl0 data frames (lives on heap inside AwdlControl / AwdlPass, never on stack).
template <uint32_t Slots>
struct AwdlFrameQueue {
  static constexpr uint32_t kSlots = Slots;
  static constexpr uint64_t kMaxAgeMs = 700u;
  struct Entry {
    uint64_t queuedMs = 0;
    uint16_t len = 0;
    uint8_t eth[NW_AWDL_MAX_ETH_FRAME] = {};
  } entries[kSlots] = {};
  uint32_t head = 0, count = 0;
  uint32_t droppedFull = 0, expired = 0;

  bool empty() const { return count == 0; }
  bool full() const { return count >= kSlots; }
  void clear() { head = count = 0; }

  bool push(const uint8_t *eth, size_t len, uint64_t nowMs)
  {
    return eth && pushCopy(len, nowMs, [&](uint8_t *out) { memcpy(out, eth, len); return true; });
  }

  template<class Copy>
  bool pushCopy(size_t len, uint64_t nowMs, Copy copy)
  {
    if (len < 14 || len > NW_AWDL_MAX_ETH_FRAME) return false;
    if (count >= kSlots) {
      ++droppedFull;
      return false;
    }
    const uint32_t idx = (head + count) % kSlots;
    if (!copy(entries[idx].eth)) return false;
    entries[idx].queuedMs = nowMs;
    entries[idx].len = uint16_t(len);
    ++count;
    return true;
  }

  const Entry &at(uint32_t offset) const { return entries[(head + offset) % kSlots]; }

  void popFront()
  {
    if (!count) return;
    head = (head + 1) % kSlots;
    --count;
  }

  void eraseOffset(uint32_t offset)
  {
    if (offset >= count) return;
    for (uint32_t i = offset; i + 1 < count; ++i) {
      entries[(head + i) % kSlots] = entries[(head + i + 1) % kSlots];
    }
    --count;
  }

  void expireOlderThan(uint64_t nowMs)
  {
    while (count) {
      const Entry &e = entries[head];
      if (nowMs >= e.queuedMs && nowMs - e.queuedMs > kMaxAgeMs) {
        popFront();
        ++expired;
      } else {
        break;
      }
    }
  }
};

using AwdlDataQueue = AwdlFrameQueue<16>;

// The network stack's bursts wait here while the radio serves the station: 128 frames, as WifiAwdlBridge.h's data queue
// (onepluspad-2pro-macos kAwdlDataQueueCap).
// The producer never touches the ladder's queue. Remember a down edge until
// the ladder consumes it, even if BSD has already brought the link back up.
struct AwdlTxStage {
  AwdlFrameQueue<128> queue;
  bool up = false, live = false, flush = false;

  bool enabled() const { return up && live; }
  void update(bool interfaceUp, bool passLive)
  {
    up = interfaceUp;
    live = passLive;
    if (!enabled()) {
      queue.clear();
      flush = true;
    }
  }

  bool moveOne(AwdlDataQueue &radio, uint64_t now)
  {
    if (flush) {
      radio.clear();
      flush = false;
    }
    queue.expireOlderThan(now);
    if (queue.empty() || radio.full()) return false;
    const auto &entry = queue.at(0);
    if (!radio.push(entry.eth, entry.len, entry.queuedMs)) return false;
    queue.popFront();
    return true;
  }
};

// Only a Retry can repeat a recent delivery in the same 802.11 sequence space.
struct AwdlDataRxDedup {
  static constexpr uint32_t kSlots = 16u;
  struct Entry {
    uint8_t sa[6] = {};
    uint16_t seqCtrl = 0;
    uint64_t seenMs = 0;
    uint8_t tid = 0;
    bool valid = false;
  } slot[kSlots] = {};
  uint32_t cursor = 0;

  void reset()
  {
    for (auto &e : slot) e = {};
    cursor = 0;
  }

  bool isDuplicate(const uint8_t sa[6], uint16_t seqCtrl, uint8_t tid, bool retry, uint64_t nowMs)
  {
    if (retry) {
      for (const auto &e : slot) {
        if (e.valid && e.seqCtrl == seqCtrl && e.tid == tid && nowMs >= e.seenMs &&
            nowMs - e.seenMs <= DpRxDedup::kWindowMs && memcmp(e.sa, sa, 6) == 0) return true;
      }
    }
    slot[cursor].seenMs = nowMs;
    slot[cursor].tid = tid;
    memcpy(slot[cursor].sa, sa, 6);
    slot[cursor].seqCtrl = seqCtrl;
    slot[cursor].valid = true;
    cursor = (cursor + 1) % kSlots;
    return false;
  }
};

// Four independent HTT messages (2 radio buffer rings + 2 monitor status rings). A busy CE must not lose a partial
// restore. A new FOREIGN_CHAN restarts the whole sequence, including when firmware reports the same channel again.
struct AwdlSelection {
  static constexpr unsigned total = 2 * kRxRadios;
  unsigned next = total;
  HttRxSelMode mode = kHttRxModeNormal;
  bool pending() const { return next != total; }
  bool active() const { return mode != kHttRxModeNormal; }
  void request(HttRxSelMode m) { mode = m; next = 0; }
  void request(bool on) { request(on ? kHttRxModeAwdlAction : kHttRxModeNormal); }

  void send(const AwdlTransport &io)
  {
    while (pending()) {
      uint8_t cmd[kHttRxSelectionWords * 4];
      const uint32_t n = next < kRxRadios
        ? httBuildRxSelectionForMode(cmd, sizeof cmd, next, mode, mode == kHttRxModeNormal)
        : httBuildMonStatusSelectionForMode(cmd, sizeof cmd, next - kRxRadios, mode);
      if (io.htt(io.ctx, cmd, n) != 1) break;
      ++next;
    }
  }
};

struct AwdlEngine {
  static constexpr uint8_t device = 1;
  static_assert(kWmiCfgNumVdevs > device && NW_AWDL_MAX_FRAME_LEN <= kAwdlMgmtTxSlotBytes &&
                NW_AWDL_MAX_DOT11_DATA_FRAME <= kAwdlDataTxSlotBytes);
  struct Slot {
    uint8_t *va;
    uint64_t bus;
    uint32_t desc;   // nonzero until the matching completion, even across ROC and vdev deletion
  } tx[kAwdlMgmtTxSlots] = {};
  // A data frame keeps its slot from the first transmission to its last completion. Between two tries (`waiting`) the slot has
  // no descriptor and the firmware does not own its memory.
  struct DataSlot : Slot {
    uint64_t queuedMs, retryAt;
    uint16_t bytes;
    uint8_t retries, generation;   // a slot's consecutive descriptors differ, so a late completion never frees a successor
    bool waiting;
    bool unicast() const { return !(va[4] & 1u); }
    bool free() const { return !desc && !waiting; }
  } dataTx[kAwdlDataTxSlots] = {};
  // The completion's status (WMI_MGMT_TX_COMP_TYPE): the peer did not acknowledge, or the firmware dropped the frame at a
  // channel switch. Both come back when the peer was away, so a unicast frame is tried again. Values, count and delay as
  // onepluspad-2pro-macos WifiHw.h / WifiAwdlBridge.h.
  static constexpr uint32_t kTxDiscard = 1, kTxNoAck = 3, kDataRetryMs = 35;
  static constexpr uint8_t kDataRetries = 3;
  // The monitor destination ring has no interrupt. Look at it this often while it can fill.
  static constexpr uint32_t kRingPollMs = 4;
  AwdlTransport io = {};
  AwdlSelection selection;
  nw_roc_engine roc = {};
  nw_vdev_table vdevs = {};
  nw_awdl_proto proto = {};
  nw_awdl_rx_ring rx = {};
  AwdlAction action;
  AwdlDataQueue dataQueue;
  AwdlDataRxDedup dataRxDedup;
  uint8_t decapBuf[NW_AWDL_MAX_ETH_FRAME] = {};
  uint8_t msduBuf[NW_AWDL_MAX_DOT11_DATA_FRAME] = {};   // one MSDU of an A-MSDU as a data frame of its own
  DpAwdlMoStats mo;
  WmiScanRequest scan;
  uint8_t command[256] = {};
  uint32_t chains = 0, serial = 0, electionId = 0;
  uint8_t offchanServices = 0;
  uint64_t settleUntil = 0, nextSlot = 0, cancelUntil = 0, monitorLastActiveMs = 0, divertedMs = 0;
  uint32_t txOffchanData = 0, txOffchanFallback = 0, txOffchanCompletions = 0, txOffchanOk = 0, txOffchanErrors = 0;
  uint32_t txDataAcked = 0, txDataFailed = 0, txDataRetries = 0;
  uint32_t rxDataOther = 0, rxDataDedup = 0, rxAmsduMsdus = 0;
  bool deleting = false, stopPending = false, ch6CoexActive = false, staConnected = false;
  bool held = false;   // the last turn left this slot to the station, the regulatory rules or a vdev on its way out
  uint32_t staHomeFreq = 0;
  bool present() const { return nw_vdev_get(&vdevs, device) != nullptr; }
  bool idle() const { return roc.state == NW_ROC_IDLE && !selection.pending(); }
  bool quiet() const { return idle() && !present(); }
  bool ready() const { return roc.state == NW_ROC_ON_CHANNEL && selection.active() && !selection.pending(); }
  // The last restore can complete before the ladder drains already diverted RXDMA entries.
  bool en0DedupActive(uint64_t nowMs) const
  {
    return selection.active() || selection.pending() ||
           (monitorLastActiveMs && nowMs >= monitorLastActiveMs && nowMs - monitorLastActiveMs <= DpRxDedup::kWindowMs);
  }

  bool en0ReinjectActive(uint64_t nowMs, bool en0Live) const { return en0Live && en0DedupActive(nowMs); }

  bool begin(AwdlTransport transport, const uint8_t *primary, uint32_t streams, Arena &arena, uint8_t offchanSvc = 0)
  {
    if (nw_vdev_table_init(&vdevs, primary, kWmiPdevIdSoc)) return false;
    io = transport;
    chains = streams;
    offchanServices = offchanSvc;
    for (auto &s : tx) {
      s.va = arenaAlloc(arena, kAwdlMgmtTxSlotBytes, &s.bus);
      if (!s.va) return false;
    }
    for (auto &s : dataTx) {
      s.va = arenaAlloc(arena, kAwdlDataTxSlotBytes, &s.bus);
      if (!s.va) return false;
    }
    const nw_roc_ops ops = {startScan, stopScan, nullptr, nullptr};
    nw_roc_init(&roc, &ops, this);
    nw_awdl_rx_ring_init(&rx, nullptr, nullptr);
    nw_awdl_rx_hook_bind(&rx);
    return true;
  }

  void updateBtCoex(bool active)
  {
    if (active == ch6CoexActive) return;
    ch6CoexActive = active;
    if (io.btCoex) io.btCoex(io.ctx, ch6CoexActive);
  }

  HttRxSelMode desiredSelectionMode() const
  {
    if (roc.state != NW_ROC_ON_CHANNEL) return kHttRxModeNormal;
    // The data selection also takes en0's unicast frames past the reorder unit. A peer sends no data before its action
    // frames, and those need no data selection: open it for a peer that was heard, never for a frame of our own.
    return proto.peer_count ? kHttRxModeAwdlData : kHttRxModeAwdlAction;
  }

  void select(HttRxSelMode mode, uint64_t now)
  {
    selection.request(mode);
    monitorLastActiveMs = now;
    selection.send(io);
    noteDiversion(now);
  }

  // The data selection takes en0's unicast frames to the monitor destination ring, and some still lie there after the restore.
  bool diverted(uint64_t now) const
  {
    return divertedMs && now >= divertedMs && now - divertedMs <= DpRxDedup::kWindowMs;
  }

  void noteDiversion(uint64_t now)
  {
    if (selection.mode == kHttRxModeAwdlData || (selection.pending() && diverted(now))) divertedMs = now;
  }

  bool dataPending() const
  {
    if (!dataQueue.empty()) return true;
    for (const auto &s : dataTx) if (s.waiting) return true;
    return false;
  }

  // Traffic with a peer that is there. macOS sends mDNS on awdl0 with nobody around: such a frame goes out in a visit that
  // takes place anyway and asks for no more of the station's time.
  bool peerTraffic(uint64_t now) const
  {
    return proto.peer_count && (dataPending() || nw_awdl_proto_is_escalated(&proto, now));
  }

  void noteTx(const uint8_t *eth, size_t len, uint64_t nowMs)
  {
    if (proto.peer_count) nw_awdl_proto_note_tx_eth(&proto, eth, len, nowMs);
  }

  // Data received from a peer, or acknowledged by it, is as good a sign of life as its action frames.
  void peerAlive(const uint8_t *mac, uint64_t now)
  {
    for (auto &p : proto.peers)
      if (p.in_use && !memcmp(p.mac, mac, 6) && p.last_seen_ms < now) p.last_seen_ms = now;
  }

  // The end of a session. The firmware keeps the slots it still owns; their completions free them and start no retry.
  void dropData()
  {
    dataQueue.clear();
    dataRxDedup.reset();
    for (auto &s : dataTx) {
      s.waiting = false;
      s.retries = 0;
    }
  }

  // Enqueue one outbound 802.3 frame from awdl0; with a peer there it triggers 5 GHz escalation at once when matched.
  bool enqueueData(const uint8_t *eth, size_t len, uint64_t nowMs)
  {
    if (!proto.enabled || !eth || len < 14 || len > NW_AWDL_MAX_ETH_FRAME) return false;
    noteTx(eth, len, nowMs);
    return dataQueue.push(eth, len, nowMs);
  }

  // Called under the settings lock. This never touches the transport or the IOUC sink.
  void apply(AwdlSettings &s, const char *cc, uint64_t now)
  {
    const bool start = s.enabled && (!proto.enabled || memcmp(proto.self_mac, s.mac, 6));
    if (start) {
      nw_awdl_proto_init(&proto, s.mac, now);
      memcpy(proto.hostname, "piano", 6);
      nw_awdl_proto_set_enabled(&proto, true, s.mode, now);
      nw_awdl_rx_ring_flush(&rx);
      dropData();
      nextSlot = 0;
    }
    if (!s.enabled && proto.enabled) {
      nw_awdl_proto_set_enabled(&proto, false, 0, now);
      nw_awdl_rx_ring_flush(&rx);
      dropData();
      action.bytes = 0;
    }
    nw_awdl_rx_ring_set_enabled(&rx, proto.enabled);
    nw_awdl_proto_set_country(&proto, cc);
    if (proto.enabled) {
      if (s.count && (start || s.scheduleChanged)) {
        nw_awdl_proto_set_chanseq_mhz(&proto, s.freq, s.count);
        nextSlot = 0;
      }
      if (start || s.electionChanged) {
        electionId = s.election.election_id;
        proto.election.self_metric = s.election.has_metric ? s.election.self_metric : 50;
        proto.election.self_counter = s.election.master_counter;
        nw_awdl_proto_recompute_election(&proto, now);
        proto.election.id = uint16_t(electionId);
      }
      if (start || s.servicesChanged) {
        memcpy(proto.hostname, "piano", 6);
        nw_awdl_proto_set_service_tlvs(&proto, s.services, s.bytes);
      }
    }
    s.dirty = s.scheduleChanged = s.electionChanged = s.servicesChanged = false;
  }

  bool sendWmi(uint32_t n) { return n && io.wmi(io.ctx, command, n) == 1; }

  static int startScan(void *ctx, const nw_roc_wmi_scan_desc *d)
  {
    auto &a = *static_cast<AwdlEngine *>(ctx);
    WmiScanRequest &r = a.scan;
    r.vdevId = d->vdev_id;
    r.scanId = kAwdlScanIdBase | (d->scan_id & ~kAwdlScanIdMask);
    r.dwellPassiveMs = r.dwellActiveMs = d->dwell_ms;
    r.minRestMs = 0;
    r.maxScanTimeMs = d->dwell_ms + 32;
    r.extraFlags = kWmiScanFlagPromisc | kWmiScanFlagOffchanMgmtTx | kWmiScanFlagOffchanDataTx;
    r.extraEventMask = kWmiScanEvForeignChannelExit | kWmiScanEvStartFailed | kWmiScanEvPreempted;
    WmiWriter w;
    return a.sendWmi(wmiBuildStartScan(w, a.command, sizeof a.command, r, d->freq_mhz)) ? 0 : -1;
  }
  static int stopScan(void *ctx, uint8_t, uint32_t)
  {
    auto &a = *static_cast<AwdlEngine *>(ctx);
    a.stopPending = true;
    a.selection.request(kHttRxModeNormal);
    return 0;
  }

  void serviceExit(uint64_t now)
  {
    if (selection.active() || selection.pending()) monitorLastActiveMs = now;
    selection.send(io);
    noteDiversion(now);
    if (roc.state != NW_ROC_CANCELLING) return;
    if (stopPending) {
      WmiWriter w;
      if (sendWmi(wmiBuildStopScanForVdev(w, command, sizeof command, scan.requestorId, scan.scanId, device)))
        stopPending = false;
    }
    // Even a lost COMPLETED cannot strand the scheduler. Firmware has its own short maxScanTime.
    if (!cancelUntil) cancelUntil = now + 32;
    if (now >= cancelUntil && (!stopPending || now >= roc.requested_at_ms + scan.maxScanTimeMs))
      complete(true);
  }

  void complete(bool error)
  {
    if (roc.state == NW_ROC_IDLE) return;
    // Firmware can reset both rings as it switches home, after an eager host-side cancel.
    // The terminal event (or its timeout) therefore starts a fresh restore even while cancelling.
    selection.request(kHttRxModeNormal);
    nw_roc_on_scan_complete(&roc, error);
    cancelUntil = 0;
    stopPending = false;
    selection.send(io);
  }

  bool preempt(nw_roc_end_reason why, uint64_t now)
  {
    nw_roc_preempt(&roc, why);
    serviceExit(now);
    return idle();
  }

  void scanEvent(const WmiScanEvent &e, uint64_t now)
  {
    if (roc.state == NW_ROC_IDLE || e.scanId != scan.scanId) return;
    if (e.type & (kWmiScanEvCompleted | kWmiScanEvDequeued | kWmiScanEvStartFailed | kWmiScanEvPreempted)) {
      monitorLastActiveMs = now;
      complete(!wmiScanCompleted(e));
    } else if (e.type & (kWmiScanEvForeignChannelExit | kWmiScanEvBssChannel)) {
      monitorLastActiveMs = now;
      if (roc.state == NW_ROC_CANCELLING) {
        selection.request(kHttRxModeNormal);
        serviceExit(now);
      } else if (roc.state == NW_ROC_ON_CHANNEL || (e.type & kWmiScanEvForeignChannelExit)) {
        preempt(NW_ROC_END_EXPIRED, now);
      }
    } else if ((e.type & kWmiScanEvForeignChannel) && e.freq == roc.target_freq_mhz) {
      if (roc.state == NW_ROC_STARTING) {
        nw_roc_on_foreign_chan(&roc, e.freq, now);
        mo.lastRssiDbm = DpAwdlMoStats{}.lastRssiDbm;
      }
      select(desiredSelectionMode(), now);
    }
  }

  bool receive(const uint8_t *frame, uint32_t length, bool raw, int8_t rssi, uint32_t freq, uint64_t us)
  {
    // RAW RXDMA includes FCS. Native-WiFi and WMI supply the unpadded management frame.
    if (raw && length >= 4) length -= 4;
    return proto.enabled && nw_awdl_mgmt_rx_hook(frame, length, freq, rssi, us);
  }

  // RAW or Native-WiFi 802.11 AWDL Data frame -> 802.3 Ethernet decap -> escalation check -> awdl0 RX callback.
  bool receiveData(const uint8_t *frame, uint32_t length, bool raw, uint64_t us, const pw_awdl_events &events)
  {
    if (!proto.enabled || !frame) return false;
    if (raw && length >= 4) length -= 4;
    if (length >= NW_IEEE80211_HDR_LEN && ((frame[1] & 0x04u) || (frame[22] & 0x0fu))) {   // a fragment is no packet
      ++proto.stats.rx_data_dropped;
      return false;
    }
    uint32_t header = 0;
    const bool amsdu = aggregate(frame, length, header);
    if (amsdu || header) return receiveMsdus(frame, length, header, amsdu, us, events);
    size_t ethLen = 0;
    if (nw_awdl_data_decap(frame, length, decapBuf, sizeof decapBuf, &ethLen) != 0) {
      ++proto.stats.rx_data_dropped;
      return false;
    }
    // Drop our own transmitted frames echoed back by the monitor path.
    if (memcmp(decapBuf + 6, proto.self_mac, 6) == 0) return false;
    // Drop unicast frames addressed to other AWDL stations.
    if ((decapBuf[0] & 1u) == 0 && memcmp(decapBuf, proto.self_mac, 6) != 0) {
      ++rxDataOther;
      return false;
    }
    const uint16_t seqCtrl = uint16_t(frame[22] | (uint16_t(frame[23]) << 8));
    // Decap validated a three-address header and the optional QoS control.
    const uint8_t tid = (frame[0] & NW_IEEE80211_STYPE_QOS_DATA) ? (frame[24] & 15u) : 16;
    if (dataRxDedup.isDuplicate(decapBuf + 6, seqCtrl, tid, (frame[1] & 0x08u) != 0, us / 1000)) {
      ++rxDataDedup;
      return false;
    }
    deliverData(ethLen, us / 1000, events);
    return true;
  }

  void deliverData(size_t ethLen, uint64_t now, const pw_awdl_events &events)
  {
    peerAlive(decapBuf + 6, now);
    nw_awdl_proto_note_rx_eth(&proto, decapBuf, ethLen, now);
    ++proto.stats.rx_data;
    if (events.data_rx) events.data_rx(events.ctx, decapBuf, ethLen);
  }

  // Whether nw_awdl_data_decap cannot read this frame as it stands: an A-MSDU (true), or one MSDU behind an HT control field or
  // the RFC 1042 header the chip puts in front of a body over 1500 bytes. `header` is then where the bodies begin.
  static bool aggregate(const uint8_t *f, uint32_t n, uint32_t &header)
  {
    const bool qos = n >= 26 && (f[0] & NW_IEEE80211_STYPE_QOS_DATA);
    const uint32_t at = !qos ? 24u : (f[1] & 0x80u) ? 30u : 26u;
    if (qos && (f[24] & 0x80u)) {
      header = at;
      return true;
    }
    const uint32_t wrap = wrapped(f + at, n > at ? n - at : 0);
    if (at == 30u || wrap) header = at + wrap;
    return false;
  }

  static uint32_t wrapped(const uint8_t *body, uint32_t n)
  {
    static const uint8_t rfc1042[6] = {0xaa, 0xaa, 3, 0, 0, 0}, apple[8] = {0xaa, 0xaa, 3, 0, 0x17, 0xf2, 8, 0};
    if (n < 16 || memcmp(body, rfc1042, 6) || memcmp(body + 8, apple, 8)) return 0;
    const uint32_t inner = uint32_t(body[6]) << 8 | body[7];
    return inner > 1500 && inner == n - 8 ? 8 : 0;
  }

  // Each MSDU becomes a plain data frame in msduBuf and takes nw_awdl_data_decap's checks. The addresses and the duplicate
  // check are the MPDU's; a subframe has its own destination and source.
  bool receiveMsdus(const uint8_t *f, uint32_t n, uint32_t at, bool amsdu, uint64_t us, const pw_awdl_events &events)
  {
    if (n < at || (f[1] & 0x43u) || memcmp(f + 16, nw_awdl_default_bssid, 6)) {   // protected, or to or from an access point
      ++proto.stats.rx_data_dropped;
      return false;
    }
    if (!memcmp(f + 10, proto.self_mac, 6)) return false;
    if (!(f[4] & 1u) && memcmp(f + 4, proto.self_mac, 6)) {
      ++rxDataOther;
      return false;
    }
    const uint8_t tid = (f[0] & NW_IEEE80211_STYPE_QOS_DATA) ? (f[24] & 15u) : 16;
    if (dataRxDedup.isDuplicate(f + 10, uint16_t(f[22] | uint16_t(f[23]) << 8), tid, (f[1] & 8u) != 0, us / 1000)) {
      ++rxDataDedup;
      return false;
    }
    bool delivered = false;
    while (at < n) {
      const uint8_t *da = f + 4, *sa = f + 10;
      uint32_t bytes = n - at;
      if (amsdu) {
        if (bytes < 14) break;
        da = f + at;
        sa = da + 6;
        const uint32_t inner = uint32_t(da[12]) << 8 | da[13];
        at += 14;
        if (inner > n - at) break;
        bytes = inner;
      }
      const uint8_t *body = f + at;
      at += bytes;
      if (amsdu) {
        at += (4 - (bytes + 14) % 4) % 4;   // the padding between two subframes
        const uint32_t wrap = wrapped(body, bytes);
        body += wrap;
        bytes -= wrap;
      }
      size_t ethLen = 0;
      if (NW_IEEE80211_HDR_LEN + bytes > sizeof msduBuf) {
        ++proto.stats.rx_data_dropped;
        continue;
      }
      memset(msduBuf, 0, NW_IEEE80211_HDR_LEN);
      msduBuf[0] = NW_IEEE80211_FC_DATA;
      memcpy(msduBuf + 4, da, 6);
      memcpy(msduBuf + 10, sa, 6);
      memcpy(msduBuf + 16, nw_awdl_default_bssid, 6);
      memcpy(msduBuf + NW_IEEE80211_HDR_LEN, body, bytes);
      if (nw_awdl_data_decap(msduBuf, NW_IEEE80211_HDR_LEN + bytes, decapBuf, sizeof decapBuf, &ethLen)) {
        ++proto.stats.rx_data_dropped;
        continue;
      }
      if (!(da[0] & 1u) && memcmp(da, proto.self_mac, 6)) {
        ++rxDataOther;
        continue;
      }
      if (amsdu) ++rxAmsduMsdus;
      deliverData(ethLen, us / 1000, events);
      delivered = true;
    }
    return delivered;
  }

  bool event(uint32_t id, const uint8_t *p, uint32_t n, uint64_t us)
  {
    if (id == kWmiEvtScan) {
      WmiScanEvent e;
      if (!wmiParseScanEvent(e, p, n) || e.vdevId != device || (e.scanId & kAwdlScanIdMask) != kAwdlScanIdBase)
        return false;
      scanEvent(e, us / 1000);
      return true; // stale AWDL events must never complete an en0 scan
    }
    if (id == kWmiEvtVdevDeleteResp) {
      uint32_t v = 0;
      if (!wmiParseVdevDeleteResp(v, p, n) || v != device) return false;
      deleting = false;
      return true;
    }
    if (id == kWmiEvtMgmtTxCompletion) {
      MgmtTxComplete c;
      if (!assocParseMgmtTxComplete(c, p, n) || (c.descId & kAwdlDescMask) != kAwdlDescBase) return false;
      for (auto &s : tx) if (s.desc == c.descId) s.desc = 0;
      completeData(c, us / 1000);
      return true;
    }
    if (id == kWmiEvtOffchanDataTxCompletion) {
      MgmtTxComplete c;
      if (!assocParseOffchanDataTxComplete(c, p, n) || (c.descId & kAwdlDescMask) != kAwdlDescBase) return false;
      ++txOffchanCompletions;
      if (c.status == kWmiMgmtTxStatusOk) ++txOffchanOk;
      else ++txOffchanErrors;
      completeData(c, us / 1000);
      return true;
    }
    if (id != kWmiEvtMgmtRx || !proto.enabled) return false;
    WmiMgmtRx m;
    if (!wmiParseMgmtRx(m, p, n) || m.status) return false;
    return receive(m.frame, m.bytes, false, int8_t(m.signalDbm), m.freq ? m.freq : dot11ChannelFreq(m.channel, 0), us);
  }

  void completeData(const MgmtTxComplete &c, uint64_t now)
  {
    for (auto &s : dataTx) {
      if (!s.desc || s.desc != c.descId) continue;
      s.desc = 0;
      if (!s.unicast()) return;   // nobody acknowledges a group frame
      if (c.status == kWmiMgmtTxStatusOk) {
        ++txDataAcked;
        peerAlive(s.va + 4, now);
      } else if (s.retries && proto.enabled && (c.status == kTxNoAck || c.status == kTxDiscard)) {
        --s.retries;
        s.waiting = true;
        s.retryAt = now + kDataRetryMs;
        s.va[1] |= 0x08u;   // the 802.11 Retry bit: the peer drops the second copy when only its answer was lost
      } else {
        ++txDataFailed;
      }
      return;
    }
  }

  // Inspect the ring only on the ladder, after linkPump/dpPoll. Neither source keeps a pointer into a recycled DMA buffer.
  void drain(const pw_awdl_events &events)
  {
    while (rx.count) {
      const auto &slot = rx.slots[rx.head];
      const auto &m = slot.meta;
      if (memcmp(m.sa, proto.self_mac, 6) &&
          !nw_awdl_proto_ingest_rx(&proto, &m, slot.frame, slot.len, m.rx_ts_us / 1000) && events.action_rx) {
        pw_awdl_action_meta meta = {};
        memcpy(meta.src_mac, m.sa, 6);
        memcpy(meta.bssid, m.bssid, 6);
        meta.freq_mhz = m.freq_mhz;
        meta.rssi_dbm = m.rssi_dbm;
        meta.rx_ts_us = m.rx_ts_us;
        events.action_rx(events.ctx, &meta, slot.frame + NW_IEEE80211_HDR_LEN, slot.len - NW_IEEE80211_HDR_LEN);
      }
      size_t len = 0;
      nw_awdl_rx_ring_pop(&rx, nullptr, nullptr, 0, &len);
    }
  }

  bool create(const nw_sta_coex_state &sta, uint64_t now, uint32_t settleMs)
  {
    uint8_t id = 0;
    nw_vdev_wmi_create_desc d;
    if (nw_vdev_create_secondary(&vdevs, NW_VDEV_ROLE_AWDL, proto.self_mac, &sta, &id, &d)) return false;
    WmiWriter w;
    if (!sendWmi(wmiBuildVdevCreate(w, command, sizeof command, id, d.mac, d.pdev_id, chains, d.wmi_type, d.wmi_subtype))) {
      nw_vdev_wmi_delete_desc unused;
      nw_vdev_delete(&vdevs, id, &unused);
      return false;
    }
    settleUntil = now + settleMs;
    return true;
  }

  void shutdown(uint64_t now)
  {
    updateBtCoex(false);
    if (proto.enabled) {
      nw_awdl_proto_set_enabled(&proto, false, 0, now);
      nw_awdl_rx_ring_set_enabled(&rx, false);
      nw_awdl_rx_ring_flush(&rx);
      dropData();
      action.bytes = 0;
    }
    if (!preempt(NW_ROC_END_PREEMPT_SLEEP, now) || !present()) return;
    WmiWriter w;
    if (sendWmi(wmiBuildVdevDelete(w, command, sizeof command, device))) {
      nw_vdev_wmi_delete_desc d;
      nw_vdev_delete_guarded(&vdevs, &roc, device, &d);
      deleting = true;
    }
  }

  enum Frame { psf, mif, peer };
  bool transmit(Frame kind, uint64_t us)
  {
    unsigned i = 0;
    while (i < kAwdlMgmtTxSlots && tx[i].desc) ++i;
    if (i == kAwdlMgmtTxSlots) return false;
    Slot &s = tx[i];
    const uint16_t cursor = proto.service_tlv_cursor;
    const uint64_t last = kind == psf ? proto.last_psf_ms : proto.last_mif_ms;
    size_t n = 0;
    int rc;
    if (kind == psf) rc = nw_awdl_proto_build_psf(&proto, us, s.va, kAwdlMgmtTxSlotBytes, &n);
    else if (kind == mif) rc = nw_awdl_proto_build_mif(&proto, us, s.va, kAwdlMgmtTxSlotBytes, &n);
    else rc = nw_awdl_wrap_raw_action_frame(action.dst, proto.self_mac, nullptr, proto.action_seq++, action.body,
                                              action.bytes, s.va, kAwdlMgmtTxSlotBytes, &n);
    if (rc) return false;
    MgmtTx m;
    m.vdevId = device;
    // Include the slot in the ID so a lost completion cannot collide with another slot after serial wrap.
    m.descId = kAwdlDescBase + ((serial++ * kAwdlMgmtTxSlots + i) % kAwdlMgmtDescCount);
    m.freq = roc.target_freq_mhz;
    m.frame = s.va;
    m.bus = s.bus;
    m.bytes = uint32_t(n);
    WmiWriter w;
    if (!sendWmi(assocBuildMgmtTx(w, command, sizeof command, m))) {
      proto.service_tlv_cursor = cursor;
      if (kind == psf) { --proto.stats.tx_psf; proto.last_psf_ms = last; }
      if (kind == mif) { --proto.stats.tx_mif; proto.last_mif_ms = last; }
      return false;
    }
    s.desc = m.descId;
    if (kind == peer) action.bytes = 0;
    return true;
  }

  // Hands one encapsulated frame to the firmware, the first time or again, under a descriptor of its own.
  // Unicast Data uses WMI_OFFCHAN_DATA_TX_SEND_CMDID when firmware advertises offchan WMI support;
  // multicast/broadcast Data (and fallback when firmware lacks offchan bits) uses WMI_MGMT_TX_SEND_CMDID.
  bool sendData(DataSlot &s)
  {
    MgmtTx m;
    m.vdevId = device;
    m.descId = kAwdlDataDescBase + s.generation * kAwdlDataTxSlots + uint32_t(&s - dataTx);
    m.freq = roc.target_freq_mhz;
    m.frame = s.va;
    m.bus = s.bus;
    m.bytes = s.bytes;
    const bool offchan = s.unicast() && offchanServices != 0;
    WmiWriter w;
    if (!sendWmi(offchan ? assocBuildOffchanDataTx(w, command, sizeof command, m)
                         : assocBuildMgmtTx(w, command, sizeof command, m))) return false;
    s.desc = m.descId;
    s.generation = uint8_t((s.generation + 1u) % (kAwdlDataDescCount / kAwdlDataTxSlots));
    s.waiting = false;
    if (offchan) ++txOffchanData;
    else if (s.unicast()) ++txOffchanFallback;
    return true;
  }

  // Up to 4 frames per turn into the 16-slot AWDL Data TX DMA pool, the ones that wait for another try first.
  uint32_t transmitData(uint64_t us)
  {
    const uint64_t now = us / 1000;
    dataQueue.expireOlderThan(now);
    uint32_t sent = 0;
    for (auto &s : dataTx) {
      if (sent == 4) return sent;
      if (!s.waiting || now < s.retryAt || !nw_awdl_proto_peer_ready_on_chan(&proto, s.va + 4, roc.target_freq_mhz, us)) continue;
      if (!sendData(s)) return sent;
      ++txDataRetries;
      ++sent;
    }
    while (sent < 4 && !dataQueue.empty()) {
      unsigned slotIdx = 0;
      while (slotIdx < kAwdlDataTxSlots && !dataTx[slotIdx].free()) ++slotIdx;
      if (slotIdx == kAwdlDataTxSlots) break;
      // Pick the first queued frame whose destination is ready on the active ROC channel.
      uint32_t qOff = dataQueue.count;
      for (uint32_t k = 0; k < dataQueue.count; ++k) {
        const auto &cand = dataQueue.at(k);
        if (nw_awdl_proto_peer_ready_on_chan(&proto, cand.eth, roc.target_freq_mhz, us)) {
          qOff = k;
          break;
        }
      }
      if (qOff == dataQueue.count) break;
      const auto &entry = dataQueue.at(qOff);
      DataSlot &s = dataTx[slotIdx];
      const uint16_t prevSeq = proto.data_seq;
      const uint32_t prevTxData = proto.stats.tx_data;
      size_t n = 0;
      if (nw_awdl_data_encap(&proto, entry.eth, entry.len, s.va, kAwdlDataTxSlotBytes, &n) != 0) {
        dataQueue.eraseOffset(qOff);
        continue;
      }
      s.bytes = uint16_t(n);
      s.queuedMs = entry.queuedMs;
      s.retries = kDataRetries;
      if (!sendData(s)) {
        proto.data_seq = prevSeq;
        proto.stats.tx_data = prevTxData;
        break;
      }
      dataQueue.eraseOffset(qOff);
      ++sent;
    }
    return sent;
  }

  // A try that waits past the frame's original deadline is over, whether or not there is a visit to send it in.
  void expireData(uint64_t now)
  {
    dataQueue.expireOlderThan(now);
    for (auto &s : dataTx)
      if (s.waiting && now >= s.queuedMs && now - s.queuedMs > AwdlDataQueue::kMaxAgeMs) {
        s.waiting = false;
        ++txDataFailed;
      }
  }

  static bool permitted(uint32_t freq, const ChanList &channels)
  {
    if (!nw_awdl_is_supported_channel(freq)) return false;
    for (uint32_t i = 0; i < channels.count; ++i)
      if (channels.entry[i].freq == freq)
        return !(channels.entry[i].info & (kWmiChanInfoPassive | kWmiChanInfoDfs));
    return false;
  }

  void turn(const nw_sta_coex_state &sta, const ChanList &channels, uint64_t us, uint32_t settleMs)
  {
    const uint64_t now = us / 1000;
    staConnected = sta.connected;
    staHomeFreq = sta.home_freq_mhz;
    if (!proto.enabled || !sta.radio_enabled || sta.sleeping) {
      shutdown(now);
      return;
    }
    held = false;
    nw_awdl_proto_expire_peers(&proto, now);
    expireData(now);
    nw_vdev_set_primary_state(&vdevs, sta.connected, sta.home_freq_mhz);
    const bool traffic = peerTraffic(now);
    const uint32_t freq = nw_awdl_proto_slot_freq_mhz(&proto, nw_awdl_proto_slot_at(&proto, us), now);
    proto.current_slot_freq_mhz = freq;
    updateBtCoex(nw_awdl_proto_ch6_active(&proto, now));
    if (!nw_p2p_sta_coex_allows_roc(&sta) || sta.high_throughput ||
        (sta.bulk_throughput && !traffic)) {
      held = true;
      preempt(sta.scanning ? NW_ROC_END_PREEMPT_SCAN : NW_ROC_END_PREEMPT_ROAM, now);
      return;
    }
    nw_roc_tick(&roc, now);
    serviceExit(now);
    if (deleting) {
      held = true;
      return;
    }
    if (!present() && !create(sta, now, settleMs)) return;
    const uint32_t left = nw_awdl_proto_slot_remaining_ms(&proto, us);
    held = !permitted(freq, channels);
    if (held || (roc.state != NW_ROC_IDLE && freq != roc.target_freq_mhz)) {
      preempt(NW_ROC_END_EXPIRED, now);
      return;
    }
    // The first peer heard during a visit opens Mode 2 (MO Action+Data) at once, the last one lost closes it.
    if (roc.state == NW_ROC_ON_CHANNEL && !selection.pending()) {
      const HttRxSelMode want = desiredSelectionMode();
      if (want != selection.mode) select(want, now);
    }
    if (idle() && now >= settleUntil && now >= nextSlot && left >= NW_ROC_MIN_DWELL_MS) {
      // One passive visit per 64 TU slot. Shorter visits when the station has recent interactive traffic and AWDL is idle.
      const uint32_t limit = (sta.sta_active && !traffic) ? 16 : 56;
      uint64_t cookie;
      if (!nw_roc_request(&roc, &vdevs, &sta, device, freq, left < limit ? left : limit, now, &cookie)) {
        nextSlot = now + left;
        roc.deadline_ms = now + scan.maxScanTimeMs;
      }
    }
    if (!ready() || !nw_roc_can_tx_offchan_with_margin(&roc, device, freq, now, 2)) return;
    proto.election.id = uint16_t(electionId);
    if (!proto.last_psf_ms || now >= proto.last_psf_ms + NW_AWDL_PSF_PERIOD_MS) transmit(psf, us);
    if (!proto.last_mif_ms || now >= proto.last_mif_ms + NW_AWDL_MIF_PERIOD_MS) transmit(mif, us);
    if (action.bytes && (!action.freq || action.freq == freq)) transmit(peer, us);
    if (dataPending()) transmitData(us);
  }

  // When the next visit can begin. The rest of a slot that is spent or not ours asks for no turn: whatever ends that early
  // (the station's scan, an answer of the firmware, a request of awdl0's) wakes the thread by itself.
  uint32_t nextVisitMs(uint64_t us) const
  {
    const uint64_t now = us / 1000;
    const uint8_t slot = nw_awdl_proto_slot_at(&proto, us);
    const uint32_t left = nw_awdl_proto_slot_remaining_ms(&proto, us);
    if (!held && nw_awdl_proto_slot_freq_mhz(&proto, slot, now)) {
      uint64_t at = nextSlot > settleUntil ? nextSlot : settleUntil;
      if (at < now) at = now;
      if (at + NW_ROC_MIN_DWELL_MS <= now + left) return at > now ? uint32_t(at - now) : kRingPollMs;
    }
    for (uint32_t k = 1; k <= NW_AWDL_CHANSEQ_LEN; ++k)
      if (nw_awdl_proto_slot_freq_mhz(&proto, uint8_t(slot + k), now)) return left + (k - 1) * NW_AWDL_SLOT_US / 1000;
    return UINT32_MAX;
  }

  uint32_t waitMs(uint32_t normal, uint64_t us) const
  {
    const uint64_t now = us / 1000;
    uint32_t ms = normal;
    const auto within = [&](uint32_t due) { if (due < ms) ms = due ? due : 1; };
    if (selection.pending() || roc.state == NW_ROC_CANCELLING) within(1);
    // Drain what the data selection diverted from en0 promptly, also after the visit and after AWDL went off.
    if (diverted(now)) within(kRingPollMs);
    if (roc.state != NW_ROC_IDLE) {
      within(nw_roc_next_wait_ms(&roc, now));
      if (proto.enabled) within(nw_awdl_proto_slot_remaining_ms(&proto, us));
      within(kRingPollMs);
    } else if (proto.enabled) {
      within(nextVisitMs(us));
    }
    return ms;
  }

  void status(pw_awdl_status &out, uint64_t now) const
  {
    memset(&out, 0, sizeof out);
    if (!proto.enabled) return;
    const bool escalated = nw_awdl_proto_is_escalated(&proto, now);
    out.enabled = 1;
    out.escalated = escalated ? 1u : 0u;
    out.ch6_active = ch6CoexActive ? 1u : 0u;
    out.offchan_services = offchanServices;
    out.current_freq_mhz = ready() ? roc.target_freq_mhz : 0;
    out.is_master = nw_awdl_proto_is_master(&proto);
    memcpy(out.master_mac, proto.election.master_addr, 6);
    memcpy(out.chanseq, escalated ? proto.active_chanseq : proto.idle_chanseq, sizeof out.chanseq);
    out.self_metric = proto.election.self_metric;
    out.master_metric = proto.election.master_metric;
    out.master_counter = proto.election.master_counter;
    out.dist_to_master = proto.election.dist_to_master;
    out.tx_psf = proto.stats.tx_psf;
    out.tx_mif = proto.stats.tx_mif;
    out.rx_psf = proto.stats.rx_psf;
    out.rx_mif = proto.stats.rx_mif;
    out.tx_data = proto.stats.tx_data;
    out.rx_data = proto.stats.rx_data;
    out.rx_dropped = rx.stats.rx_malformed + rx.stats.rx_dropped_full + proto.stats.rx_data_dropped;
    out.tx_offchan_data = txOffchanData;
    out.tx_offchan_fallback = txOffchanFallback;
    out.tx_offchan_completions = txOffchanCompletions;
    out.rx_data_dedup = rxDataDedup;
    out.tx_data_acked = txDataAcked;
    out.tx_data_failed = txDataFailed;
    out.tx_data_retries = txDataRetries;
    static_assert(PW_AWDL_MAX_PEERS == NW_AWDL_MAX_PEERS);
    for (auto &p : proto.peers) if (p.in_use) {
      auto &peer = out.peers[out.peer_count++];
      memcpy(peer.mac, p.mac, 6);
      peer.rssi_dbm = p.rssi_dbm;
      peer.version = p.version;
      peer.last_freq_mhz = p.last_freq_mhz;
      peer.age_ms = now >= p.last_seen_ms ? uint32_t(now - p.last_seen_ms) : 0;
    }
  }
};

} // namespace pianowifi
