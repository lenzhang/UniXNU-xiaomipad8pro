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
  void *ctx;
  int (*wmi)(void *, const uint8_t *, uint32_t);
  int (*htt)(void *, const uint8_t *, uint32_t);
};

// Four independent HTT messages. A busy CE must not lose a partial restore. A new FOREIGN_CHAN
// restarts the whole sequence, including when firmware reports the same channel again.
struct AwdlSelection {
  static constexpr unsigned total = 2 * kRxRadios;
  unsigned next = total;
  bool action = false;
  bool pending() const { return next != total; }
  void request(bool on) { action = on; next = 0; }

  void send(const AwdlTransport &io)
  {
    while (pending()) {
      uint8_t cmd[kHttRxSelectionWords * 4];
      const uint32_t n = next < kRxRadios
        ? httBuildRxSelectionForMode(cmd, sizeof cmd, next, action ? kHttRxModeAwdlAction : kHttRxModeNormal, !action)
        : httBuildMonStatusSelection(cmd, sizeof cmd, next - kRxRadios, action);
      if (io.htt(io.ctx, cmd, n) != 1) break;
      ++next;
    }
  }
};

struct AwdlEngine {
  static constexpr uint8_t device = 1;
  static_assert(kWmiCfgNumVdevs > device && NW_AWDL_MAX_FRAME_LEN <= kAwdlMgmtTxSlotBytes);
  struct Slot {
    uint8_t *va;
    uint64_t bus;
    uint32_t desc;   // nonzero until the matching completion, even across ROC and vdev deletion
  } tx[kAwdlMgmtTxSlots] = {};
  AwdlTransport io = {};
  AwdlSelection selection;
  nw_roc_engine roc = {};
  nw_vdev_table vdevs = {};
  nw_awdl_proto proto = {};
  nw_awdl_rx_ring rx = {};
  AwdlAction action;
  DpAwdlMoStats mo;
  WmiScanRequest scan;
  uint8_t command[256] = {};
  uint32_t chains = 0, serial = 0, electionId = 0;
  uint64_t settleUntil = 0, nextSlot = 0, cancelUntil = 0;
  bool deleting = false, stopPending = false;
  bool present() const { return nw_vdev_get(&vdevs, device) != nullptr; }
  bool idle() const { return roc.state == NW_ROC_IDLE && !selection.pending(); }
  bool quiet() const { return idle() && !present(); }
  bool ready() const { return roc.state == NW_ROC_ON_CHANNEL && selection.action && !selection.pending(); }

  bool begin(AwdlTransport transport, const uint8_t *primary, uint32_t streams, Arena &arena)
  {
    if (nw_vdev_table_init(&vdevs, primary, kWmiPdevIdSoc)) return false;
    io = transport;
    chains = streams;
    for (auto &s : tx) {
      s.va = arenaAlloc(arena, kAwdlMgmtTxSlotBytes, &s.bus);
      if (!s.va) return false;
    }
    const nw_roc_ops ops = {startScan, stopScan, nullptr, nullptr};
    nw_roc_init(&roc, &ops, this);
    nw_awdl_rx_ring_init(&rx, nullptr, nullptr);
    nw_awdl_rx_hook_bind(&rx);
    return true;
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
      nextSlot = 0;
    }
    if (!s.enabled && proto.enabled) {
      nw_awdl_proto_set_enabled(&proto, false, 0, now);
      nw_awdl_rx_ring_flush(&rx);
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
    r.extraFlags = kWmiScanFlagPromisc | kWmiScanFlagOffchanMgmtTx;
    r.extraEventMask = kWmiScanEvForeignChannelExit | kWmiScanEvStartFailed | kWmiScanEvPreempted;
    WmiWriter w;
    return a.sendWmi(wmiBuildStartScan(w, a.command, sizeof a.command, r, d->freq_mhz)) ? 0 : -1;
  }
  static int stopScan(void *ctx, uint8_t, uint32_t)
  {
    auto &a = *static_cast<AwdlEngine *>(ctx);
    a.stopPending = true;
    a.selection.request(false);
    return 0;
  }

  void serviceExit(uint64_t now)
  {
    selection.send(io);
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
    selection.request(false);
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
      complete(!wmiScanCompleted(e));
    } else if (e.type & (kWmiScanEvForeignChannelExit | kWmiScanEvBssChannel)) {
      if (roc.state == NW_ROC_CANCELLING) {
        selection.request(false);
        serviceExit(now);
      } else if (roc.state == NW_ROC_ON_CHANNEL || (e.type & kWmiScanEvForeignChannelExit)) {
        preempt(NW_ROC_END_EXPIRED, now);
      }
    } else if ((e.type & kWmiScanEvForeignChannel) && e.freq == roc.target_freq_mhz) {
      if (roc.state == NW_ROC_STARTING) {
        nw_roc_on_foreign_chan(&roc, e.freq, now);
        mo.lastRssiDbm = DpAwdlMoStats{}.lastRssiDbm;
      }
      selection.request(roc.state == NW_ROC_ON_CHANNEL);
      selection.send(io);
    }
  }

  bool receive(const uint8_t *frame, uint32_t length, bool raw, int8_t rssi, uint32_t freq, uint64_t us)
  {
    // RAW RXDMA includes FCS. Native-WiFi and WMI supply the unpadded management frame.
    if (raw && length >= 4) length -= 4;
    return proto.enabled && nw_awdl_mgmt_rx_hook(frame, length, freq, rssi, us);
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
      return true;
    }
    if (id != kWmiEvtMgmtRx || !proto.enabled) return false;
    WmiMgmtRx m;
    if (!wmiParseMgmtRx(m, p, n) || m.status) return false;
    return receive(m.frame, m.bytes, false, int8_t(m.signalDbm), m.freq ? m.freq : dot11ChannelFreq(m.channel, 0), us);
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
    if (proto.enabled) {
      nw_awdl_proto_set_enabled(&proto, false, 0, now);
      nw_awdl_rx_ring_set_enabled(&rx, false);
      nw_awdl_rx_ring_flush(&rx);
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
    m.descId = kAwdlDescBase | ((serial++ * kAwdlMgmtTxSlots + i) & ~kAwdlDescMask);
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

  static bool permitted(uint32_t freq, const ChanList &channels)
  {
    if (!nw_awdl_is_social_channel(freq)) return false;
    for (uint32_t i = 0; i < channels.count; ++i)
      if (channels.entry[i].freq == freq)
        return !(channels.entry[i].info & (kWmiChanInfoPassive | kWmiChanInfoDfs));
    return false;
  }

  void turn(const nw_sta_coex_state &sta, const ChanList &channels, uint64_t us, uint32_t settleMs)
  {
    const uint64_t now = us / 1000;
    if (!proto.enabled || !sta.radio_enabled || sta.sleeping) {
      shutdown(now);
      return;
    }
    nw_awdl_proto_expire_peers(&proto, now);
    nw_vdev_set_primary_state(&vdevs, sta.connected, sta.home_freq_mhz);
    if (!nw_p2p_sta_coex_allows_roc(&sta) || sta.high_throughput || sta.bulk_throughput) {
      preempt(sta.scanning ? NW_ROC_END_PREEMPT_SCAN : NW_ROC_END_PREEMPT_ROAM, now);
      return;
    }
    nw_roc_tick(&roc, now);
    serviceExit(now);
    if (deleting) return;
    if (!present() && !create(sta, now, settleMs)) return;
    const uint32_t freq = nw_awdl_proto_slot_freq_mhz(&proto, nw_awdl_proto_slot_at(&proto, us), now);
    const uint32_t left = nw_awdl_proto_slot_remaining_ms(&proto, us);
    if (!permitted(freq, channels) || (roc.state != NW_ROC_IDLE && freq != roc.target_freq_mhz)) {
      preempt(NW_ROC_END_EXPIRED, now);
      return;
    }
    if (idle() && now >= settleUntil && now >= nextSlot && left >= NW_ROC_MIN_DWELL_MS) {
      // One passive visit per 64 TU slot. Shorter visits when the station has recent interactive traffic.
      const uint32_t limit = sta.sta_active ? 16 : 56;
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
  }

  uint32_t waitMs(uint32_t normal, uint64_t us) const
  {
    if (!proto.enabled && quiet()) return normal;
    uint32_t ms = nw_roc_next_wait_ms(&roc, us / 1000);
    const uint32_t slot = nw_awdl_proto_slot_remaining_ms(&proto, us);
    if (slot < ms) ms = slot;
    if (ms > 4) ms = 4;
    if (selection.pending() || roc.state == NW_ROC_CANCELLING || !ms) ms = 1;
    return normal < ms ? normal : ms;
  }

  void status(pw_awdl_status &out, uint64_t now) const
  {
    memset(&out, 0, sizeof out);
    if (!proto.enabled) return;
    out.enabled = 1;
    out.current_freq_mhz = ready() ? roc.target_freq_mhz : 0;
    out.is_master = nw_awdl_proto_is_master(&proto);
    memcpy(out.master_mac, proto.election.master_addr, 6);
    memcpy(out.chanseq, proto.idle_chanseq, sizeof out.chanseq);
    out.self_metric = proto.election.self_metric;
    out.master_metric = proto.election.master_metric;
    out.master_counter = proto.election.master_counter;
    out.dist_to_master = proto.election.dist_to_master;
    out.tx_psf = proto.stats.tx_psf;
    out.tx_mif = proto.stats.tx_mif;
    out.rx_psf = proto.stats.rx_psf;
    out.rx_mif = proto.stats.rx_mif;
    out.rx_dropped = rx.stats.rx_malformed + rx.stats.rx_dropped_full;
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
