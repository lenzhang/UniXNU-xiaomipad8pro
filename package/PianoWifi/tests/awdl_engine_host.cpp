// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic fixtures and a busy transport. No RF, hardware identities or captured traffic.
#include "WifiAwdlEngine.h"
#include "WifiAwdlCore.h"
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <vector>

using namespace pianowifi;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"failure at %d: %s\n", __LINE__, #x); std::abort(); } } while (0)
using Bytes = std::vector<uint8_t>;
constexpr uint8_t primary[] = {2, 1, 2, 3, 4, 5};
constexpr uint8_t other[] = {2, 6, 7, 8, 9, 10};
constexpr uint64_t start = 1000000;

struct Fixture {
  alignas(2048) uint8_t window[65536] = {};
  AwdlEngine e;
  AwdlSettings settings;
  ChanList channels;
  nw_sta_coex_state sta = {};
  sheng_awdl_ioctl_state state;
  sheng_awdl_ops ops = {};
  std::vector<Bytes> wmi, htt;
  std::vector<bool> btCoexEvents;
  bool wmiBusy = false;
  int httCredits = -1;

  explicit Fixture(uint8_t offchanSvc = kWmiOffchanSvcTxWmi | kWmiOffchanSvcDataTid)
  {
    Arena arena;
    arenaInit(arena, window, 0x4000000u, sizeof window);
    CHECK(e.begin({this, sendWmi, sendHtt, onBtCoex}, primary, 2, arena, offchanSvc));
    sta.radio_enabled = true;
    for (auto f : {2437, 5180, 5220, 5745}) channels.entry[channels.count++].freq = f;
    sheng_awdl_state_init(&state, primary);
    ops.ctx = &settings;
    ops.configure = [](void *p, int on, uint32_t mode, const uint8_t *mac) {
      return static_cast<AwdlSettings *>(p)->configure(on, mode, mac);
    };
    ops.set_chanseq = [](void *p, const uint16_t *freq, size_t n) { return static_cast<AwdlSettings *>(p)->setSequence(freq,n); };
    ops.set_service_tlvs = [](void *p, const uint8_t *v, size_t n) { return static_cast<AwdlSettings *>(p)->setServices(v,n); };
    ops.set_election_params = [](void *p, const pw_awdl_election_params *v) { return static_cast<AwdlSettings *>(p)->setElection(*v); };
  }
  ~Fixture() { nw_awdl_rx_hook_unbind(&e.rx); }
  static int sendWmi(void *p, const uint8_t *msg, uint32_t n)
  {
    auto &f = *static_cast<Fixture *>(p);
    if (f.wmiBusy) return 0;
    f.wmi.emplace_back(msg, msg + n);
    return 1;
  }
  static int sendHtt(void *p, const uint8_t *msg, uint32_t n)
  {
    auto &f = *static_cast<Fixture *>(p);
    if (!f.httCredits) return 0;
    if (f.httCredits > 0) --f.httCredits;
    f.htt.emplace_back(msg, msg + n);
    return 1;
  }
  static void onBtCoex(void *p, bool active)
  {
    static_cast<Fixture *>(p)->btCoexEvents.push_back(active);
  }
  void set(int type, void *data, uint32_t n)
  {
    int32_t val = 0;
    const sheng_awdl_errnos err = {22, 45};
    CHECK(!sheng_awdl_handle_ioctl(&state, &ops, &err, 1, type, &val, &n, static_cast<uint8_t *>(data), n));
    e.apply(settings, "US", start / 1000);
  }
  void enable()
  {
    uint32_t req[3] = {1, 0, 1};
    set(117, req, sizeof req);
    CHECK(e.proto.enabled && e.proto.election.self_metric == (settings.election.has_metric ? settings.election.self_metric : 50) && !memcmp(e.proto.self_mac, state.mac, 6));
  }
  void turn(uint64_t ms) { e.turn(sta, channels, ms * 1000, 0); }
  void scan(uint32_t type, uint32_t ms = 1001)
  {
    uint8_t msg[32] = {};
    WmiWriter w;
    wmiBegin(w, msg, sizeof msg, kWmiEvtScan);
    auto *ev = wmiStruct(w, kWmiTagScanEvent, 6);
    wmiPut(ev, 0, type);
    wmiPut(ev, 2, e.roc.target_freq_mhz);
    wmiPut(ev, 4, e.scan.scanId);
    wmiPut(ev, 5, 1);
    CHECK(e.event(kWmiEvtScan, msg + 4, wmiEnd(w) - 4, ms * 1000ull));
  }
  void ready()
  {
    turn(1000);
    CHECK(e.roc.state == NW_ROC_STARTING && e.roc.dwell_ms == 56);
    CHECK(wmiGet(wmi[0].data(), 0) == kWmiCmdVdevCreate && wmiGet(wmi[0].data(), 2) == 1);
    CHECK(wmiGet(wmi[0].data(), 3) == 2 && wmiGet(wmi[0].data(), 4) == 1);
    CHECK(wmiGet(wmi[1].data(), 0) == kWmiCmdStartScan && wmiGet(wmi[1].data(), 16) == 0x6111);
    scan(kWmiScanEvForeignChannel);
  }
  // A peer heard on the air, on our channel in every slot.
  nw_awdl_peer &heard(uint64_t ms, uint8_t channel = 44)
  {
    auto &p = e.proto.peers[0];
    p = {};
    p.in_use = p.has_chanseq = true;
    memcpy(p.mac, other, 6);
    memset(p.chanseq, channel, sizeof p.chanseq);
    p.last_seen_ms = ms;
    e.proto.peer_count = 1;
    return p;
  }
  void complete(uint32_t desc, uint32_t status, uint64_t ms)
  {
    uint32_t done[] = {(kWmiTagOffchanDataTxComplEvent << 16) | 12, desc, status, 0};
    CHECK(e.event(kWmiEvtOffchanDataTxCompletion, reinterpret_cast<uint8_t *>(done), sizeof done, ms * 1000));
  }
  void restored()
  {
    CHECK(!e.selection.pending() && !e.selection.active() && htt.size() >= 4);
    for (unsigned i = 0; i < 4; ++i) {
      const Bytes &m = htt[htt.size() - 4 + i];
      CHECK(m.size() == 72 && !(wmiGet(m.data(), 0) & (1u << 28)) && !wmiGet(m.data(), 3));
      if (i < 2) {
        uint8_t baseline[72];
        CHECK(httBuildRxSelection(baseline, sizeof baseline, i) == 72);
        baseline[3] &= ~0x10u; // rxmon_disable, all other en0 bytes identical
        CHECK(!memcmp(m.data(), baseline, sizeof baseline));
      } else for (unsigned k = 2; k < 18; ++k) CHECK(!wmiGet(m.data(), k));
    }
  }
};

static const uint8_t *tlv(const uint8_t *f, size_t len, uint8_t type, size_t min)
{
  for (size_t at = 40; at + 3 <= len;) {
    size_t n = f[at + 1] + 256u * f[at + 2];
    CHECK(n <= len - at - 3);
    if (f[at] == type) { CHECK(n >= min); return f + at + 3; }
    at += 3 + n;
  }
  return nullptr;
}

static void frames()
{
  Fixture f;
  uint8_t seq[400] = {1, 0, 0, 0, 0, 16};
  seq[16] = 6;
  seq[28] = 44;
  f.set(129, seq, sizeof seq);
  uint32_t election[14] = {1, 0, 3, 51};
  f.set(155, election, sizeof election);
  uint8_t svc[44] = {1};
  svc[4] = 7; svc[8] = 1; svc[12] = 0x80;
  f.set(119, svc, sizeof svc);
  f.enable();
  CHECK(f.e.proto.idle_chanseq[0] == 6 && f.e.proto.idle_chanseq[1] == 44);
  CHECK(f.e.proto.election.self_metric == 51 && f.e.proto.election.master_counter == 3);
  CHECK(f.e.proto.service_tlv_len == 13 && f.e.proto.service_tlvs[12] == 0x80);
  uint8_t req[49] = {};
  const uint8_t ptr[] = {2,26,0,14,0,8,'_','a','i','r','d','r','o','p',0xc0,12,0,12,1,6,0,0,0,3,'f','o','o',0xc0,12};
  req[16] = sizeof ptr;
  memcpy(req + 20, ptr, sizeof ptr);
  f.set(120, req, sizeof req);
  f.ready();
  f.turn(1002);
  CHECK(f.wmi.size() == 4);
  for (unsigned i = 0; i < 2; ++i) {
    auto &cmd = f.wmi[i+2];
    const uint8_t *m = cmd.data() + 8, *frame = f.e.tx[i].va;
    size_t n = wmiGet(m, 5);
    CHECK(wmiGet(cmd.data(), 0) == kWmiCmdMgmtTxSend && wmiGet(m, 0) == 1 && wmiGet(m, 2) == 2437);
    CHECK(wmiGet(m, 1) == f.e.tx[i].desc && wmiGet(m, 3) == f.e.tx[i].bus && wmiGet(m, 6) == 64);
    CHECK(n <= 1500 && cmd.size() == 108 && !memcmp(frame, cmd.data() + 44, 64));
    const uint8_t prefix[] = {0x7f,0,0x17,0xf2,8,0x10};
    CHECK(!memcmp(frame + 24, prefix, 6) && frame[30] == i * 3 && !memcmp(frame + 16, kShengAwdlBssid, 6));
    CHECK(tlv(frame,n,4,71) && tlv(frame,n,7,1) && tlv(frame,n,0x15,2)[0] == 0xa2);
    CHECK(tlv(frame,n,5,21)[15] == 51 && tlv(frame,n,0x18,40)[12] == 3);
    CHECK(tlv(frame,n,6,10)[3] == 8 && tlv(frame,n,2,1));
    CHECK(bool(tlv(frame,n,0x10,5)) == bool(i));
    nw_awdl_rx_meta meta;
    CHECK(nw_awdl_classify_rx_frame(frame,n,2437,-40,start,&meta) == (i ? NW_MGMT_RX_AWDL_MIF : NW_MGMT_RX_AWDL_PSF));
  }
  CHECK(f.e.tx[0].desc && f.e.tx[1].desc);
  uint32_t done[4] = {(kWmiTagMgmtTxComplEvent << 16) | 12, f.e.tx[0].desc, 0, 0};
  CHECK(f.e.event(kWmiEvtMgmtTxCompletion,reinterpret_cast<uint8_t *>(done),sizeof done,start));
  CHECK(!f.e.tx[0].desc && f.e.tx[1].desc);
  f.turn(1019);
  CHECK(f.e.tx[0].desc && f.e.tx[0].desc != done[1]);
  CHECK(f.e.event(kWmiEvtMgmtTxCompletion,reinterpret_cast<uint8_t *>(done),sizeof done,start));
  CHECK(f.e.tx[0].desc);
  uint32_t off[3] = {1,0,0};
  f.set(117, off, sizeof off);
  f.turn(1020);
  f.restored();
  CHECK(!f.e.proto.enabled && f.e.tx[1].desc);
}

static void exits()
{
  for (auto end : {kWmiScanEvCompleted,kWmiScanEvDequeued,kWmiScanEvStartFailed,kWmiScanEvPreempted,
                   kWmiScanEvForeignChannelExit,kWmiScanEvBssChannel}) {
    Fixture f;
    f.enable();
    f.ready();
    CHECK(f.e.ready() && f.htt.size() == 4);
    f.scan(kWmiScanEvForeignChannel);
    CHECK(f.htt.size() == 8);
    f.e.scanEvent({kWmiScanEvCompleted,0,0,0,f.e.scan.scanId + 1,1},1001);
    CHECK(f.e.ready());
    f.httCredits = 2;
    f.scan(end);
    CHECK(!f.e.ready() && f.e.selection.pending());
    f.httCredits = -1;
    f.turn(1003);
    f.restored();
    f.turn(1040);
    CHECK(f.e.idle());
  }
  for (unsigned scenario = 0; scenario < 6; ++scenario) {
    Fixture f;
    f.enable();
    f.ready();
    if (!scenario) f.sta.scanning = true;
    if (scenario == 1) f.sta.authenticating = true;
    if (scenario == 2) f.sta.radio_enabled = false;
    if (scenario == 3) f.sta.sleeping = true;
    if (scenario == 4) f.sta.bulk_throughput = true;
    f.wmiBusy = true;
    f.turn(scenario == 5 ? 1058 : 1002);
    CHECK(f.e.stopPending && f.e.roc.state == NW_ROC_CANCELLING);
    f.restored();
    f.wmiBusy = false;
    f.turn(scenario == 5 ? 1059 : 1003);
    CHECK(wmiGet(f.wmi.back().data(),0) == kWmiCmdStopScan);
    // Firmware may reset the filters *after* the eager software cancel. Every reported
    // transition must repair the whole pair of radios, including after a partial send.
    const auto before = f.htt.size();
    const uint32_t endAt = scenario == 5 ? 1060 : 1004;
    f.scan(kWmiScanEvForeignChannelExit, endAt);
    CHECK(f.htt.size() == before + 4);
    f.restored();
    f.httCredits = 1;
    f.scan(kWmiScanEvCompleted, endAt);
    CHECK(f.e.selection.pending() && !f.e.idle());
    f.httCredits = -1;
    f.turn(endAt + 1);
    f.restored();
    if (scenario == 2 || scenario == 3) CHECK(f.e.quiet() && f.e.deleting && wmiGet(f.wmi.back().data(),0) == kWmiCmdVdevDelete);
  }
  Fixture f;
  CHECK(f.e.waitMs(20,start) == 20);
  f.enable();
  f.sta.scanning = true;
  f.turn(1000);
  CHECK(f.wmi.empty());
  f.sta.scanning = false;
  f.channels.entry[2].info = kWmiChanInfoPassive;
  f.turn(1000);
  CHECK(f.e.idle());
  f.channels.entry[2].info = 0;
  f.turn(1001);
  CHECK(f.e.roc.state == NW_ROC_STARTING && f.e.waitMs(20,start) <= 4);
  f.turn(1090);
  f.restored();
  CHECK(f.e.roc.stats.start_timeouts == 1);
}

static void cadence()
{
  Fixture f;
  const uint16_t sequence[] = {2437, 5220, 5745};
  CHECK(!f.settings.setSequence(sequence, 3));
  f.enable();
  f.httCredits = 1;
  f.ready();
  const auto old = f.e.scan.scanId;
  f.turn(1002);
  CHECK(!f.e.ready() && f.wmi.size() == 2 && f.htt.size() == 1);
  f.scan(kWmiScanEvCompleted, 1003); // interrupt a partial enable with a restore
  f.turn(1066);
  CHECK(f.e.selection.pending() && f.wmi.size() == 2);
  f.httCredits = -1;
  f.sta.connected = f.sta.sta_active = true;
  f.sta.home_freq_mhz = 2437;
  f.turn(1067);
  f.restored();
  CHECK(f.e.scan.scanId != old && f.e.roc.target_freq_mhz == 5220 && f.e.roc.dwell_ms == 16);
  f.scan(kWmiScanEvForeignChannel, 1068);
  CHECK(f.e.ready() && f.htt.size() == 9);
  f.e.scanEvent({kWmiScanEvCompleted,0,0,0,old,1},1069);
  CHECK(f.e.ready());
  f.sta.sleeping = true;
  f.turn(1070);
  f.restored();
  f.scan(kWmiScanEvCompleted, 1071);
  f.turn(1072);
  CHECK(f.e.deleting && f.e.quiet());
  f.sta.sleeping = false;
  f.e.apply(f.settings, "US", 1073);
  f.turn(1074);
  CHECK(!f.e.present());
  uint32_t ack[] = {(kWmiTagVdevDeleteRespEvent << 16) | 4, 0};
  CHECK(!f.e.event(kWmiEvtVdevDeleteResp, reinterpret_cast<uint8_t *>(ack), sizeof ack, 1075000));
  CHECK(f.e.deleting);
  ack[1] = 1;
  CHECK(f.e.event(kWmiEvtVdevDeleteResp, reinterpret_cast<uint8_t *>(ack), sizeof ack, 1076000));
  f.turn(1077);
  CHECK(f.e.present() && f.e.roc.target_freq_mhz == 2437 && !f.e.deleting);
}

static void backpressure()
{
  Fixture f;
  f.enable();
  f.wmiBusy = true;
  f.turn(1000);
  CHECK(!f.e.present() && f.wmi.empty());
  f.wmiBusy = false;
  f.ready();
  f.wmiBusy = true;
  f.turn(1002);
  CHECK(f.wmi.size() == 2 && !f.e.tx[0].desc && !f.e.proto.stats.tx_psf && !f.e.proto.stats.tx_mif);
  f.wmiBusy = false;
  f.turn(1003);
  f.turn(1019);
  f.turn(1035);
  CHECK(f.wmi.size() == 6 && f.e.proto.stats.tx_psf == 1 && f.e.proto.stats.tx_mif == 3);
  Bytes pending(f.window, f.window + sizeof f.window);
  f.turn(1051);
  CHECK(f.wmi.size() == 6 && !memcmp(f.window, pending.data(), pending.size()));
  uint32_t done[4] = {(kWmiTagMgmtTxComplEvent << 16) | 12, 1, 0, 0};
  CHECK(!f.e.event(kWmiEvtMgmtTxCompletion, reinterpret_cast<uint8_t *>(done), sizeof done, 1052000));
  for (auto &slot : f.e.tx) CHECK(slot.desc);
  f.scan(kWmiScanEvCompleted,1053);
  f.restored();
  for (auto &slot : f.e.tx) {
    done[1] = slot.desc;
    CHECK(f.e.event(kWmiEvtMgmtTxCompletion, reinterpret_cast<uint8_t *>(done), sizeof done, 1054000));
    CHECK(!slot.desc);
  }
}

static void reception()
{
  Fixture f;
  f.enable();
  f.ready();
  CHECK(f.e.selection.mode == kHttRxModeAwdlAction);
  nw_awdl_proto sender;
  CHECK(!nw_awdl_proto_init(&sender,other,998));
  nw_awdl_proto_set_enabled(&sender,true,1,998);
  uint8_t frame[1504] = {};
  size_t n = 0;
  CHECK(!nw_awdl_proto_build_mif(&sender,start,frame,1500,&n));
  uint8_t msg[1700];
  WmiWriter w;
  wmiBegin(w,msg,sizeof msg,kWmiEvtMgmtRx);
  auto *hdr = wmiStruct(w,kWmiTagMgmtRxHeader,17);
  wmiPut(hdr,1,55);
  wmiPut(hdr,4,uint32_t(n));
  wmiPut(hdr,16,5220);
  memcpy(wmiTlv(w,kWmiTagArrayByte,uint32_t(n)),frame,n);
  const auto bytes = wmiEnd(w) - 4;
  CHECK(!f.e.event(kWmiEvtMgmtRx,msg+4,bytes-1,start+2000));
  CHECK(f.e.event(kWmiEvtMgmtRx,msg+4,bytes,start+2000));
  CHECK(f.e.receive(frame,uint32_t(n+4),true,-40,5220,start+2100));
  CHECK(f.e.rx.count == 1 && f.e.rx.stats.rx_dedup_dropped == 1);
  unsigned events = 0;
  pw_awdl_events sink = {};
  sink.ctx = &events;
  sink.action_rx = [](void *p, const pw_awdl_action_meta *meta, const uint8_t *body, size_t len) {
    uint8_t buf[1600], ring[65536] = {};
    sheng_awdl_iouc_ring_state s = {};
    size_t total = 0;
    CHECK(sheng_awdl_build_af_rx_event(meta,body,len,buf,sizeof buf,&total));
    CHECK(sheng_awdl_iouc_ring_write(ring,sizeof ring,&s,nullptr,48,"awdl0",buf,total,0,0));
    CHECK(wmiGet(ring,7) == 48 && !memcmp(ring+48,other,6) && !memcmp(ring+48+72,body,len));
    ++*static_cast<unsigned *>(p);
  };
  f.e.drain(sink);
  pw_awdl_status st;
  f.e.status(st,1003);
  CHECK(events == 1 && st.rx_mif == 1 && st.peer_count == 1 && !st.is_master);
  CHECK(st.master_metric == 60 && !memcmp(other,st.master_mac,6) && f.e.proto.has_master_sync);
  CHECK(f.e.desiredSelectionMode() == kHttRxModeAwdlData);
  CHECK(nw_awdl_proto_expire_peers(&f.e.proto,7000) == 1 && nw_awdl_proto_is_master(&f.e.proto));
  f.e.status(st,7000);
  CHECK(!st.peer_count && f.e.desiredSelectionMode() == kHttRxModeAwdlAction);
  uint8_t fixture[45] = {0xd0};
  memset(fixture+4,0xff,6);
  memcpy(fixture+10,other,6);
  memcpy(fixture+16,kShengAwdlBssid,6);
  const uint8_t vendor[] = {0x7f,0,0x17,0xf2,8,0x10,0,0};
  memcpy(fixture+24,vendor,sizeof vendor);
  fixture[40] = 0x15; fixture[41] = 2; fixture[43] = 0xa2; fixture[44] = 1;
  nw_awdl_rx_meta meta;
  CHECK(nw_awdl_classify_rx_frame(fixture,45,2437,-44,start,&meta) == NW_MGMT_RX_AWDL_PSF);
  fixture[0] = 0xe0; fixture[30] = 3;
  CHECK(nw_awdl_classify_rx_frame(fixture,45,2437,-44,start,&meta) == NW_MGMT_RX_AWDL_MIF);
  for (unsigned i = 0; i < 40; ++i)
    CHECK(nw_awdl_classify_rx_frame(fixture,i,2437,-44,start,&meta) == NW_MGMT_RX_MALFORMED);
  fixture[41] = 255;
  CHECK(nw_awdl_classify_rx_frame(fixture,45,2437,-44,start,&meta) == NW_MGMT_RX_MALFORMED);
  fixture[28] = 9;
  CHECK(!f.e.receive(fixture,45,false,-44,2437,start));
  CHECK(f.e.action.put(other,0,frame,1504) < 0);
  CHECK(f.settings.setServices(frame,2049) < 0);
}

static Bytes makeIpv6Tcp(const uint8_t dst[6], const uint8_t src[6], uint16_t sport, uint16_t dport,
                         uint8_t flags, size_t payloadLen = 0)
{
  Bytes eth(14 + 40 + 20 + payloadLen, 0);
  memcpy(eth.data(), dst, 6);
  memcpy(eth.data() + 6, src, 6);
  eth[12] = 0x86; eth[13] = 0xdd;
  eth[14] = 0x60;
  const uint16_t ipLen = uint16_t(20 + payloadLen);
  eth[18] = uint8_t(ipLen >> 8); eth[19] = uint8_t(ipLen);
  eth[20] = 6; eth[21] = 64;
  uint8_t *tcp = eth.data() + 54;
  tcp[0] = uint8_t(sport >> 8); tcp[1] = uint8_t(sport);
  tcp[2] = uint8_t(dport >> 8); tcp[3] = uint8_t(dport);
  tcp[12] = 0x50; tcp[13] = flags;
  for (size_t i = 0; i < payloadLen; ++i) tcp[20 + i] = uint8_t(i ^ 0x5a);
  return eth;
}

static Bytes makeIpv6Udp(const uint8_t dst[6], const uint8_t src[6], uint16_t sport, uint16_t dport,
                         size_t payloadLen, uint8_t firstByte = 0x11)
{
  Bytes eth(14 + 40 + 8 + payloadLen, 0);
  memcpy(eth.data(), dst, 6);
  memcpy(eth.data() + 6, src, 6);
  eth[12] = 0x86; eth[13] = 0xdd;
  eth[14] = 0x60;
  const uint16_t ipLen = uint16_t(8 + payloadLen);
  eth[18] = uint8_t(ipLen >> 8); eth[19] = uint8_t(ipLen);
  eth[20] = 17; eth[21] = 64;
  uint8_t *udp = eth.data() + 54;
  udp[0] = uint8_t(sport >> 8); udp[1] = uint8_t(sport);
  udp[2] = uint8_t(dport >> 8); udp[3] = uint8_t(dport);
  udp[4] = uint8_t(ipLen >> 8); udp[5] = uint8_t(ipLen);
  if (payloadLen) udp[8] = firstByte;
  return eth;
}

static void offchanDataTx()
{
  // No live pass, no admission. A down/up edge between ladder turns
  // invalidates both queues without losing a new submission.
  {
    auto stage = std::make_unique<AwdlTxStage>();
    auto radio = std::make_unique<AwdlDataQueue>();
    stage->update(true, false);
    CHECK(!stage->enabled());
    stage->update(true, true);
    uint8_t frame[14] = {};
    CHECK(stage->enabled() && stage->queue.push(frame, sizeof frame, 1000));
    CHECK(stage->moveOne(*radio, 1690) && radio->at(0).queuedMs == 1000);
    radio->expireOlderThan(1701);
    CHECK(radio->empty());
    CHECK(stage->queue.push(frame, sizeof frame, 2000));
    CHECK(!stage->moveOne(*radio, 2701) && stage->queue.expired == 1);
    CHECK(stage->queue.push(frame, sizeof frame, 3000) && stage->moveOne(*radio, 3001));
    CHECK(stage->queue.push(frame, sizeof frame, 3002));
    stage->update(false, true);
    CHECK(!stage->enabled() && stage->queue.empty());
    stage->update(true, true);
    CHECK(stage->queue.push(frame, sizeof frame, 3003) && stage->moveOne(*radio, 3004));
    CHECK(radio->count == 1 && radio->at(0).queuedMs == 3003);
    CHECK(stage->queue.push(frame, sizeof frame, 3005));
    stage->update(true, false);
    CHECK(!stage->enabled() && stage->queue.empty());
    stage->update(true, true);
    CHECK(!stage->moveOne(*radio, 3006) && radio->empty());
  }
  // Direct output copies into an unpublished slot. A failed copy consumes
  // nothing, and a full queue never touches another packet.
  {
    auto stage = std::make_unique<AwdlDataQueue>();
    CHECK(!stage->pushCopy(14, 10, [](uint8_t *p) { p[0] = 99; return false; }));
    CHECK(stage->empty());
    for (unsigned i = 0; i < stage->kSlots; ++i)
      CHECK(stage->pushCopy(14, 11 + i, [i](uint8_t *p) { memset(p, int(i), 14); return true; }));
    CHECK(!stage->pushCopy(14, 99, [](uint8_t *) { CHECK(false); return true; }));
    for (unsigned i = 0; i < stage->kSlots; ++i) {
      CHECK(stage->at(0).len == 14 && stage->at(0).eth[13] == i && stage->at(0).queuedMs == 11 + i);
      stage->popFront();
    }
  }
  // 1. Unicast Data uses WMI_OFFCHAN_DATA_TX_SEND_CMDID (tag 0x283), multicast uses WMI_MGMT_TX_SEND_CMDID (tag 0x1a6).
  {
    auto f = std::make_unique<Fixture>(kWmiOffchanSvcTxWmi | kWmiOffchanSvcDataTid);
    f->enable();
    f->ready();
    const Bytes uc = makeIpv6Tcp(other, f->state.mac, 49152, 8770, 0x02 /* SYN */, 16);
    const uint8_t mcast[6] = {0x33, 0x33, 0x00, 0x00, 0x00, 0xfb};
    const Bytes mc = makeIpv6Udp(mcast, f->state.mac, 5353, 5353, 24);
    f->heard(1002);
    CHECK(f->e.enqueueData(uc.data(), uc.size(), 1002));
    CHECK(f->e.enqueueData(mc.data(), mc.size(), 1002));
    CHECK(nw_awdl_proto_is_escalated(&f->e.proto, 1002));
    const size_t wmiBefore = f->wmi.size();
    const size_t httBefore = f->htt.size();
    f->turn(1002);
    // Mid-ROC upgrade to Mode 2 (MO Action + MO/MD Data) happens as soon as a peer is heard.
    CHECK(f->e.selection.mode == kHttRxModeAwdlData && f->htt.size() == httBefore + 4);
    CHECK((wmiGet(f->htt[httBefore].data(), 5) & kHttRxSelDataAwdlMoMd) == kHttRxSelDataAwdlMoMd);
    // PSF + MIF + unicast offchan data + multicast mgmt data.
    uint32_t sawOffchan = 0, sawMcastData = 0;
    uint32_t offDesc = 0, mcDesc = 0;
    for (size_t i = wmiBefore; i < f->wmi.size(); ++i) {
      const auto &cmd = f->wmi[i];
      const uint32_t id = wmiGet(cmd.data(), 0);
      const uint32_t tag = wmiGet(cmd.data(), 1) >> kWmiTlvTagShift;
      const uint8_t *m = cmd.data() + 8;
      if (id == kWmiCmdOffchanDataTxSend) {
        CHECK(tag == kWmiTagOffchanDataTxSendCmd && wmiGet(m, 0) == 1 && wmiGet(m, 2) == f->e.roc.target_freq_mhz);
        offDesc = wmiGet(m, 1);
        CHECK(offDesc >= kAwdlDataDescBase && offDesc < kAwdlDataDescBase + kAwdlDataDescCount);
        const uint32_t flen = wmiGet(m, 5);
        CHECK(flen == NW_IEEE80211_HDR_LEN + NW_AWDL_LLC_LEN + NW_AWDL_DATA_SUBHDR_LEN + uc.size() - 14);
        CHECK(wmiGet(m, 6) == kWmiMgmtTxInlineMax);
        const uint8_t *dot11 = cmd.data() + 44;
        const uint8_t appleLlc[8] = {0xaa, 0xaa, 0x03, 0x00, 0x17, 0xf2, 0x08, 0x00};
        CHECK(dot11[0] == 0x08 && !memcmp(dot11 + 4, other, 6) && !memcmp(dot11 + 16, kShengAwdlBssid, 6));
        CHECK(!memcmp(dot11 + 24, appleLlc, 8) && dot11[32] == 0x03 && dot11[33] == 0x04);
        CHECK(dot11[38] == 0x86 && dot11[39] == 0xdd);
        ++sawOffchan;
      } else if (id == kWmiCmdMgmtTxSend && wmiGet(m, 1) >= kAwdlDataDescBase) {
        mcDesc = wmiGet(m, 1);
        CHECK(tag == kWmiTagMgmtTxSendCmd);
        ++sawMcastData;
      }
    }
    CHECK(sawOffchan == 1 && sawMcastData == 1 && f->e.txOffchanData == 1 && f->e.txOffchanFallback == 0);
    // Complete offchan unicast on kWmiEvtOffchanDataTxCompletion and multicast on kWmiEvtMgmtTxCompletion.
    uint32_t offDone[4] = {(kWmiTagOffchanDataTxComplEvent << 16) | 12, offDesc, 0, 0};
    CHECK(f->e.event(kWmiEvtOffchanDataTxCompletion, reinterpret_cast<uint8_t *>(offDone), sizeof offDone, 1003000));
    CHECK(f->e.txOffchanCompletions == 1 && f->e.txOffchanOk == 1);
    uint32_t mcDone[4] = {(kWmiTagMgmtTxComplEvent << 16) | 12, mcDesc, 0, 0};
    CHECK(f->e.event(kWmiEvtMgmtTxCompletion, reinterpret_cast<uint8_t *>(mcDone), sizeof mcDone, 1003000));
    for (auto &s : f->e.dataTx) CHECK(!s.desc);
  }

  // 2. Fallback when firmware lacks offchan service bits (0): unicast Data falls back to WMI_MGMT_TX and is counted.
  {
    auto f = std::make_unique<Fixture>(0);
    f->enable();
    f->ready();
    const Bytes uc = makeIpv6Tcp(other, f->state.mac, 49152, 8770, 0x02, 8);
    CHECK(f->e.enqueueData(uc.data(), uc.size(), 1002));
    f->turn(1002);
    CHECK(f->e.txOffchanData == 0 && f->e.txOffchanFallback == 1 && f->e.proto.stats.tx_data == 1);
  }

  // 3. Peer channel readiness + stale expiry + WMI backpressure rollback.
  {
    auto f = std::make_unique<Fixture>(kWmiOffchanSvcTxWmi);
    f->enable();
    // Register peer whose chanseq puts ch 149 (not 44) in every slot, while our slot 0 is ch 44 (5220).
    f->e.proto.peers[0].in_use = true;
    memcpy(f->e.proto.peers[0].mac, other, 6);
    f->e.proto.peers[0].has_chanseq = true;
    f->e.proto.peers[0].last_seen_ms = 1000;
    memset(f->e.proto.peers[0].chanseq, 149, NW_AWDL_CHANSEQ_LEN);
    f->e.proto.peer_count = 1;
    f->ready();
    CHECK(f->e.roc.target_freq_mhz == 5220 && f->e.selection.mode == kHttRxModeAwdlData);
    const Bytes uc = makeIpv6Tcp(other, f->state.mac, 49152, 8770, 0x02, 8);
    const uint8_t mcast[6] = {0x33, 0x33, 0x00, 0x00, 0x00, 0xfb};
    const Bytes mc = makeIpv6Udp(mcast, f->state.mac, 5353, 5353, 12);
    CHECK(f->e.enqueueData(uc.data(), uc.size(), 1002));
    CHECK(f->e.enqueueData(mc.data(), mc.size(), 1002));
    f->turn(1002);
    // Unicast waits (peer is on ch 149, not 44), while multicast is NOT head-of-line blocked and sends immediately.
    CHECK(f->e.txOffchanData == 0 && f->e.proto.stats.tx_data == 1 && f->e.dataQueue.count == 1);
    // WMI backpressure when peer moves to ch 44: sequence number & stats roll back, frame stays queued.
    memset(f->e.proto.peers[0].chanseq, 44, NW_AWDL_CHANSEQ_LEN);
    f->wmiBusy = true;
    const uint16_t seqBefore = f->e.proto.data_seq;
    f->turn(1003);
    CHECK(f->e.proto.data_seq == seqBefore && f->e.dataQueue.count == 1 && f->e.txOffchanData == 0);
    // Stale expiry after > 700 ms drops the queued frame cleanly.
    f->wmiBusy = false;
    f->e.dataQueue.expireOlderThan(1703);
    CHECK(f->e.dataQueue.empty() && f->e.dataQueue.expired == 1);
  }
}

static void dataDecapAndEscalation()
{
  auto f = std::make_unique<Fixture>(kWmiOffchanSvcTxWmi);
  f->enable();
  f->ready();
  nw_awdl_proto peer;
  CHECK(!nw_awdl_proto_init(&peer, other, 1000));
  nw_awdl_proto_set_enabled(&peer, true, 1, 1000);

  std::vector<Bytes> delivered;
  pw_awdl_events ev = {};
  ev.ctx = &delivered;
  ev.data_rx = [](void *ctx, const uint8_t *eth, size_t len) {
    static_cast<std::vector<Bytes> *>(ctx)->emplace_back(eth, eth + len);
  };

  // 1. Apple AWDL LLC/SNAP Data frame (RAW with 4-byte FCS) -> decapped & triggers 5 GHz escalation.
  const Bytes tcpSyn = makeIpv6Tcp(f->state.mac, other, 8770, 50000, 0x02, 20);
  uint8_t dot11[NW_AWDL_MAX_DOT11_DATA_FRAME + 4] = {};
  size_t dlen = 0;
  CHECK(!nw_awdl_data_encap(&peer, tcpSyn.data(), tcpSyn.size(), dot11, sizeof dot11 - 4, &dlen));
  CHECK(f->e.receiveData(dot11, uint32_t(dlen + 4), true, 1002000, ev));
  CHECK(delivered.size() == 1 && delivered[0] == tcpSyn);
  CHECK(f->e.proto.stats.rx_data == 1 && nw_awdl_proto_is_escalated(&f->e.proto, 1002));
  // Retry with identical (sa, seq_ctrl) is dropped by AWDL data RX dedup.
  dot11[1] |= 0x08;
  CHECK(!f->e.receiveData(dot11, uint32_t(dlen + 4), true, 1002100, ev));
  CHECK(delivered.size() == 1 && f->e.rxDataDedup == 1);

  // 2. QoS Data frame (Native-WiFi, no FCS) with Apple AWDL LLC/SNAP -> decapped cleanly.
  Bytes qos(26 + 8 + 8 + 20, 0);
  qos[0] = 0x88;   // QoS Data
  memcpy(qos.data() + 4, f->state.mac, 6);
  memcpy(qos.data() + 10, other, 6);
  memcpy(qos.data() + 16, kShengAwdlBssid, 6);
  qos[22] = 0x20;  // seq 2
  const uint8_t appleLlc[8] = {0xaa, 0xaa, 0x03, 0x00, 0x17, 0xf2, 0x08, 0x00};
  memcpy(qos.data() + 26, appleLlc, 8);
  qos[34] = 0x03; qos[35] = 0x04; qos[40] = 0x86; qos[41] = 0xdd;
  qos[42] = 0x60;
  CHECK(f->e.receiveData(qos.data(), uint32_t(qos.size()), false, 1003000, ev));
  CHECK(delivered.size() == 2 && delivered[1].size() == 14 + 20 && delivered[1][12] == 0x86 && delivered[1][13] == 0xdd);

  // 3. RFC 1042 fallback (00:00:00 OUI) -> decapped cleanly.
  Bytes rfc(24 + 8 + 16, 0);
  rfc[0] = 0x08;
  memcpy(rfc.data() + 4, f->state.mac, 6);
  memcpy(rfc.data() + 10, other, 6);
  memcpy(rfc.data() + 16, kShengAwdlBssid, 6);
  rfc[22] = 0x30;  // seq 3
  rfc[24] = 0xaa; rfc[25] = 0xaa; rfc[26] = 0x03;
  rfc[30] = 0x86; rfc[31] = 0xdd;
  rfc[32] = 0x60;
  CHECK(f->e.receiveData(rfc.data(), uint32_t(rfc.size()), false, 1004000, ev));
  CHECK(delivered.size() == 3 && delivered[2].size() == 14 + 16);

  // 4. Rejections: own-SA echo, foreign unicast DA, protected bit, wrong BSSID.
  uint8_t echo[NW_AWDL_MAX_DOT11_DATA_FRAME] = {};
  size_t elen = 0;
  CHECK(!nw_awdl_data_encap(&f->e.proto, tcpSyn.data(), tcpSyn.size(), echo, sizeof echo, &elen));
  CHECK(!f->e.receiveData(echo, uint32_t(elen), false, 1005000, ev));
  const uint8_t third[6] = {2, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
  Bytes foreign = rfc;
  memcpy(foreign.data() + 4, third, 6);
  foreign[22] = 0x40;
  CHECK(!f->e.receiveData(foreign.data(), uint32_t(foreign.size()), false, 1005000, ev));
  CHECK(f->e.rxDataOther == 1);
  Bytes prot = rfc;
  prot[1] = 0x40;   // Protected bit
  CHECK(!f->e.receiveData(prot.data(), uint32_t(prot.size()), false, 1005000, ev));
  CHECK(f->e.proto.stats.rx_data_dropped == 1);
  CHECK(delivered.size() == 3);

  // A fresh original may reuse a sequence immediately. A retry after idle also
  // reaches the stack, then arms the cache for the next retry.
  rfc[1] = 0;
  CHECK(f->e.receiveData(rfc.data(), uint32_t(rfc.size()), false, 1006000, ev));
  rfc[1] = 0x08;
  CHECK(!f->e.receiveData(rfc.data(), uint32_t(rfc.size()), false, 1007000, ev));
  qos[1] = 0x08;
  qos[22] = rfc[22];
  CHECK(f->e.receiveData(qos.data(), uint32_t(qos.size()), false, 1008000, ev));
  qos[24] = 5;
  CHECK(f->e.receiveData(qos.data(), uint32_t(qos.size()), false, 1009000, ev));
  CHECK(!f->e.receiveData(qos.data(), uint32_t(qos.size()), false, 1010000, ev));
  CHECK(delivered.size() == 6);

  // 5. 5 GHz escalation switches active chanseq & allows non-social 5 GHz channel (ch 36 = 5180 MHz) when permitted.
  pw_awdl_status st;
  f->e.status(st, 1002);
  CHECK(st.escalated == 1 && st.chanseq[1] == 44 && st.chanseq[3] == 44 && st.chanseq[9] == 149);
  // Expiry after NW_AWDL_ESCALATION_HOLD_MS (1200 ms) reverts back to idle chanseq (slots 1, 9 == 0).
  f->e.status(st, 2300);
  CHECK(st.escalated == 0 && st.chanseq[1] == 0 && st.chanseq[9] == 0);
  CHECK(f->e.receiveData(dot11, uint32_t(dlen + 4), true, 9000000, ev));
  CHECK(!f->e.receiveData(dot11, uint32_t(dlen + 4), true, 9001000, ev));
  dot11[1] &= ~0x08;
  CHECK(f->e.receiveData(dot11, uint32_t(dlen + 4), true, 9002000, ev));
  CHECK(delivered.size() == 8 && delivered.back() == tcpSyn);
  // Non-social 5 GHz channel 36 (5180 MHz) permitted when active in ChanList, blocked when DFS/passive.
  CHECK(AwdlEngine::permitted(5180, f->channels));
  f->channels.entry[1].info = kWmiChanInfoDfs;
  CHECK(!AwdlEngine::permitted(5180, f->channels));
  f->channels.entry[1].info = 0;
}

static void btCh6CoexAndMonitorWindow()
{
  auto f = std::make_unique<Fixture>(kWmiOffchanSvcTxWmi);
  f->enable();
  f->ready();
  // US default schedule includes ch 6 -> btCoex transitions to true on first active turn.
  CHECK(f->e.ch6CoexActive && f->btCoexEvents.size() == 1 && f->btCoexEvents.back());
  CHECK(f->e.en0ReinjectActive(1002, true) && f->e.en0DedupActive(1002));
  // Switch to a 5 GHz-only custom schedule (no ch 6) -> btCoex clears to false.
  const uint16_t fiveOnly[16] = {5220, 0, 5745, 0, 0, 0, 0, 0, 5220, 0, 5745, 0, 0, 0, 0, 0};
  CHECK(!f->settings.setSequence(fiveOnly, 16));
  f->e.apply(f->settings, "US", 1010);
  f->turn(1010);
  CHECK(!f->e.ch6CoexActive && f->btCoexEvents.size() == 2 && !f->btCoexEvents.back());
  // Re-introduce ch 6 -> btCoex asserts true; then sleep/shutdown -> btCoex clears false and monitor restores Mode 0.
  const uint16_t withCh6[16] = {5220, 0, 5745, 0, 0, 0, 0, 0, 2437, 0, 5745, 0, 0, 0, 0, 0};
  CHECK(!f->settings.setSequence(withCh6, 16));
  f->e.apply(f->settings, "US", 1015);
  f->turn(1015);
  CHECK(f->e.ch6CoexActive && f->btCoexEvents.size() == 3 && f->btCoexEvents.back());
  f->sta.sleeping = true;
  f->turn(1020);
  CHECK(!f->e.ch6CoexActive && f->btCoexEvents.size() == 4 && !f->btCoexEvents.back());
  f->scan(kWmiScanEvCompleted, 1021);
  f->restored();
  CHECK(!f->e.selection.active() && !f->e.selection.pending());
  CHECK(f->e.en0ReinjectActive(1021, true));
  CHECK(!f->e.en0ReinjectActive(1021, false));
  CHECK(f->e.en0ReinjectActive(1021 + 250, true));
  CHECK(!f->e.en0ReinjectActive(1021 + 251, true));
  CHECK(f->e.en0DedupActive(1021 + 250));
  CHECK(!f->e.en0DedupActive(1021 + 251));
}

static void fullQueueRejoin()
{
  auto stage = std::make_unique<AwdlTxStage>();
  auto radio = std::make_unique<AwdlDataQueue>();
  stage->update(true, true);
  uint8_t eth[60] = {};
  for (unsigned i = 0; i < radio->kSlots; ++i) {
    eth[14] = uint8_t(i);
    CHECK(stage->queue.push(eth, sizeof eth, 10));
    CHECK(stage->moveOne(*radio, 11));
  }
  CHECK(radio->full() && stage->queue.push(eth, sizeof eth, 12));
  CHECK(!stage->moveOne(*radio, 13) && stage->queue.count == 1);
  // Lose the pass and rejoin before the worker runs. A full old radio
  // queue must be invalidated before checking space for the new packet.
  stage->update(true, false);
  stage->update(true, true);
  eth[14] = 0xfe;
  CHECK(stage->queue.push(eth, sizeof eth, 14));
  CHECK(stage->moveOne(*radio, 15));
  CHECK(stage->queue.empty() && radio->count == 1 && radio->at(0).eth[14] == 0xfe);
  CHECK(!stage->moveOne(*radio, 16) && radio->count == 1);
}

static void sleepDuringData()
{
  auto f = std::make_unique<Fixture>();
  auto &e = f->e;
  f->sta.connected = true;
  f->sta.home_freq_mhz = 2437;
  f->enable();
  f->ready();
  const auto oldScan = e.scan.scanId;
  const Bytes packet = makeIpv6Tcp(other, f->state.mac, 49152, 8770, 2, 16);
  f->heard(1002);
  CHECK(e.enqueueData(packet.data(), packet.size(), 1002));
  f->turn(1002);
  const uint32_t old = e.dataTx[0].desc;
  CHECK(old && e.dataQueue.empty() && e.selection.mode == kHttRxModeAwdlData);
  Bytes pending(e.dataTx[0].va, e.dataTx[0].va + kAwdlDataTxSlotBytes);
  CHECK(e.enqueueData(packet.data(), packet.size(), 1003));
  f->sta.sleeping = true;
  f->httCredits = 1;
  f->turn(1004);
  CHECK(!e.proto.enabled && !e.ch6CoexActive && e.selection.pending());
  CHECK(e.dataQueue.empty() && !e.enqueueData(packet.data(), packet.size(), 1005));
  CHECK(e.dataTx[0].desc == old && !memcmp(pending.data(), e.dataTx[0].va, pending.size()));
  f->scan(kWmiScanEvCompleted, 1006);
  CHECK(!e.quiet() && !e.deleting);
  f->httCredits = -1;
  f->turn(1007);
  f->restored();
  CHECK(e.quiet() && e.deleting && e.dataTx[0].desc == old);
  f->complete(old, 3, 1008);   // not acknowledged, but the session is over: no second try
  CHECK(e.dataTx[0].free() && !e.txDataAcked && !e.dataPending());
  uint32_t ack[] = {(kWmiTagVdevDeleteRespEvent << 16) | 4, e.device};
  CHECK(e.event(kWmiEvtVdevDeleteResp, reinterpret_cast<uint8_t *>(ack), sizeof ack, 1009000));
  CHECK(e.waitMs(250, 1010000) == 4);   // en0's diverted frames are still coming out of the ring
  CHECK(e.waitMs(250, 1300000) == 250 && !e.en0DedupActive(1300));

  f->sta.sleeping = false;
  e.apply(f->settings, "US", 1300);
  f->turn(1300);
  CHECK(e.roc.state == NW_ROC_STARTING && e.scan.scanId != oldScan);
  f->scan(kWmiScanEvForeignChannel, 1301);
  e.scanEvent({kWmiScanEvCompleted, 0, 0, 0, oldScan, e.device}, 1302);
  CHECK(e.ready() && e.dataQueue.empty() && !e.proto.peer_count && !e.proto.stats.tx_data);
  CHECK(e.enqueueData(packet.data(), packet.size(), 1303));
  f->turn(1303);
  const uint32_t current = e.dataTx[0].desc;
  CHECK(current && current != old && e.proto.stats.tx_data == 1);
  f->complete(old, 0, 1304);
  CHECK(e.dataTx[0].desc == current);
  f->complete(current, 0, 1305);
  CHECK(!e.dataTx[0].desc);
  f->sta.scanning = true;
  f->turn(1306);
  f->scan(kWmiScanEvCompleted, 1307);
  f->restored();
  CHECK(e.idle() && e.staConnected && e.staHomeFreq == 2437);
}

// The stack's burst for one visit outgrows the radio's 16 slots: the stage holds it, in order, until the ladder comes round.
static void stagedBurst()
{
  auto stage = std::make_unique<AwdlTxStage>();
  auto radio = std::make_unique<AwdlDataQueue>();
  stage->update(true, true);
  uint8_t eth[60] = {};
  for (unsigned i = 0; i < 128; ++i) {
    eth[14] = uint8_t(i);
    CHECK(stage->queue.push(eth, sizeof eth, 10));
  }
  CHECK(!stage->queue.push(eth, sizeof eth, 10) && stage->queue.droppedFull == 1);
  for (unsigned i = 0; i < 128; ++i) {
    CHECK(stage->moveOne(*radio, 11) && radio->at(0).eth[14] == i);
    radio->popFront();
  }
  CHECK(stage->queue.empty());
}

// The firmware's side of one visit: on channel 1 ms after the start, back home at the end of the dwell.
static unsigned runMs(Fixture &f, uint64_t &ms, uint64_t until, uint64_t *onChannel = nullptr, uint32_t idleWait = 250)
{
  unsigned turns = 0;
  uint64_t arrive = 0, leave = 0;
  while (ms < until) {
    if (arrive && ms >= arrive) {
      f.scan(kWmiScanEvForeignChannel, uint32_t(ms));
      arrive = 0;
    }
    if (leave && ms >= leave) {
      f.scan(kWmiScanEvCompleted, uint32_t(ms));
      leave = 0;
    }
    f.turn(ms);
    ++turns;
    for (auto &s : f.e.tx) s.desc = 0;
    if (f.e.roc.state == NW_ROC_STARTING && !leave) {
      arrive = ms + 1;
      leave = arrive + f.e.roc.dwell_ms;
    }
    uint64_t next = ms + f.e.waitMs(idleWait, ms * 1000);
    CHECK(next > ms);
    if (arrive && arrive < next) next = arrive;   // an event of the firmware wakes the thread
    if (leave && leave < next) next = leave;
    if (onChannel && f.e.ready()) *onChannel += next - ms;
    ms = next;
  }
  return turns;
}

// Nobody around: no data selection, no escalation, no claim on a busy station, and the thread sleeps between the visits.
static void noPeer()
{
  const uint8_t mcast[6] = {0x33, 0x33, 0, 0, 0, 0xfb};
  {
    auto f = std::make_unique<Fixture>();
    f->enable();
    f->ready();
    const Bytes mdns = makeIpv6Udp(mcast, f->state.mac, 5353, 5353, 24);
    const Bytes syn = makeIpv6Tcp(other, f->state.mac, 49152, 8770, 2, 16);
    CHECK(f->e.enqueueData(mdns.data(), mdns.size(), 1002) && f->e.enqueueData(syn.data(), syn.size(), 1002));
    CHECK(!nw_awdl_proto_is_escalated(&f->e.proto, 1002) && !f->e.peerTraffic(1002));
    const size_t htt = f->htt.size();
    f->turn(1002);
    CHECK(f->e.proto.stats.tx_data == 2 && f->e.selection.mode == kHttRxModeAwdlAction && f->htt.size() == htt);
    // A station download keeps its radio although a frame is queued, and nothing polls for the rest of the slot.
    CHECK(f->e.enqueueData(mdns.data(), mdns.size(), 1003));
    f->sta.connected = f->sta.bulk_throughput = true;
    f->sta.home_freq_mhz = 5220;
    f->turn(1004);
    CHECK(f->e.roc.state == NW_ROC_CANCELLING);
    f->scan(kWmiScanEvCompleted, 1005);
    f->turn(1006);
    f->restored();
    CHECK(f->e.idle() && f->e.held && f->e.waitMs(250, 1006000) > 40);
  }
  auto f = std::make_unique<Fixture>();
  f->enable();
  uint64_t ms = 1000, onChannel = 0;
  runMs(*f, ms, 3000);
  const uint64_t from = ms;
  const unsigned turns = runMs(*f, ms, from + 10000, &onChannel);
  uint64_t slots = 0;
  for (uint8_t ch : f->e.proto.idle_chanseq) slots += ch != 0;
  std::printf("idle, no peer: %u turns and %llu ms on channel in %llu ms (%llu of 16 slots)\n", turns,
              (unsigned long long)onChannel, (unsigned long long)(ms - from), (unsigned long long)slots);
  // 4 ms polls while a visit lasts, a few turns around it, none between.
  CHECK(turns <= onChannel / 4 + 6 * slots * 10 && onChannel <= (ms - from) * slots / 16);
  // Off: no turn of its own at all.
  f->settings.configure(0, 0, nullptr);
  f->e.apply(f->settings, "US", ms);
  f->turn(ms);
  if (f->e.roc.state != NW_ROC_IDLE) f->scan(kWmiScanEvCompleted, uint32_t(ms + 1));
  f->turn(ms + 2);
  CHECK(f->e.quiet() && f->e.waitMs(250, (ms + 3) * 1000) == 250);
}

// A peer joins in the middle of a visit, stays while data is acknowledged, and leaves.
static void peerJoin()
{
  auto f = std::make_unique<Fixture>();
  auto &e = f->e;
  f->enable();
  f->ready();
  CHECK(e.selection.mode == kHttRxModeAwdlAction && !e.divertedMs);
  nw_awdl_proto sender;
  CHECK(!nw_awdl_proto_init(&sender, other, 1000));
  nw_awdl_proto_set_enabled(&sender, true, 1, 1000);
  uint8_t mif[1504] = {};
  size_t n = 0;
  CHECK(!nw_awdl_proto_build_mif(&sender, start, mif, 1500, &n));
  CHECK(e.receive(mif, uint32_t(n), false, -40, 5220, 1002000));
  e.drain({});
  CHECK(e.proto.peer_count == 1);
  const auto scan = e.scan.scanId;
  f->turn(1003);
  CHECK(e.ready() && e.selection.mode == kHttRxModeAwdlData && e.scan.scanId == scan && e.divertedMs == 1003);
  // A station download yields to traffic with a peer that is there, and to nothing less.
  f->sta.connected = f->sta.bulk_throughput = true;
  f->sta.home_freq_mhz = 5220;
  const Bytes syn = makeIpv6Tcp(other, f->state.mac, 49152, 8770, 2, 16);
  CHECK(e.enqueueData(syn.data(), syn.size(), 1004) && e.peerTraffic(1004));
  f->turn(1004);
  CHECK(e.ready() && !e.held);
  f->sta.bulk_throughput = false;
  // Five seconds without an action frame expire a peer, counted from the last frame it acknowledged.
  const auto &p = e.proto.peers[0];
  uint32_t desc = 0;
  for (auto &s : e.dataTx) if (s.desc) desc = s.desc;
  CHECK(desc && p.last_seen_ms == 1002);
  f->complete(desc, 0, 1005);
  CHECK(e.txDataAcked == 1 && p.last_seen_ms == 1005);
  f->scan(kWmiScanEvCompleted, 1050);
  f->restored();
  CHECK(e.waitMs(250, 1051000) <= 4);   // en0's diverted frames are still coming out of the ring
  uint64_t ms = 1051;
  runMs(*f, ms, 6003);
  CHECK(e.proto.peer_count == 1);
  f->turn(6004);
  CHECK(e.proto.peer_count == 1);
  f->turn(6005);
  CHECK(!e.proto.peer_count && !e.dataPending());
  ms = 6006;
  if (e.roc.state != NW_ROC_IDLE) f->scan(kWmiScanEvCompleted, 6006);
  const uint64_t last = e.divertedMs;
  runMs(*f, ms, 8000);
  CHECK(e.divertedMs == last && !e.diverted(ms) && e.selection.mode != kHttRxModeAwdlData);
}

// The firmware's verdict on a data frame decides: done, once more, or lost.
static void dataCompletions()
{
  auto f = std::make_unique<Fixture>();
  auto &e = f->e;
  f->enable();
  f->ready();
  f->heard(1002);
  const Bytes packet = makeIpv6Tcp(other, f->state.mac, 49152, 8770, 0x10, 32);
  auto &s = e.dataTx[0];
  CHECK(e.enqueueData(packet.data(), packet.size(), 1002));
  f->turn(1002);
  const uint32_t first = s.desc;
  CHECK(first && !(s.va[1] & 8) && s.bytes);
  Bytes sent(s.va, s.va + s.bytes);
  f->complete(first, 3, 1003);
  CHECK(!s.desc && s.waiting && !s.free() && e.dataPending() && !e.txDataFailed);
  // The buffer is the retry's: the next frame takes another slot.
  CHECK(e.enqueueData(packet.data(), packet.size(), 1004));
  f->turn(1004);
  CHECK(!s.desc && e.dataTx[1].desc);
  f->complete(e.dataTx[1].desc, 0, 1005);
  f->turn(1037);
  CHECK(!s.desc && !e.txDataRetries);
  f->turn(1038);
  CHECK(s.desc && s.desc != first && !s.waiting && e.txDataRetries == 1);
  sent[1] |= 8;   // the same frame, sequence number included, with the Retry bit
  CHECK(!memcmp(sent.data(), s.va, sent.size()));
  f->complete(first, 0, 1039);   // the first try's descriptor is spent
  CHECK(s.desc && e.txDataAcked == 1);
  f->complete(s.desc, 0, 1040);
  CHECK(s.free() && e.txDataAcked == 2 && !e.dataPending());

  // Three more tries, then it is lost. Any other verdict loses it at once, and a group frame has nobody to answer.
  uint64_t now = 1041;
  CHECK(e.enqueueData(packet.data(), packet.size(), now));
  CHECK(e.transmitData(now * 1000) == 1);
  for (unsigned i = 0; i < 3; ++i) {
    f->complete(s.desc, i & 1 ? 1 : 3, now);
    CHECK(s.waiting && !e.transmitData((now + 34) * 1000));
    now += 35;
    CHECK(e.transmitData(now * 1000) == 1);
  }
  f->complete(s.desc, 3, now);
  CHECK(s.free() && e.txDataFailed == 1 && e.txDataRetries == 4);
  CHECK(e.enqueueData(packet.data(), packet.size(), now) && e.transmitData(now * 1000) == 1);
  f->complete(s.desc, 2, now);
  CHECK(s.free() && e.txDataFailed == 2);
  const uint8_t mcast[6] = {0x33, 0x33, 0, 0, 0, 0xfb};
  const Bytes mdns = makeIpv6Udp(mcast, f->state.mac, 5353, 5353, 24);
  CHECK(e.enqueueData(mdns.data(), mdns.size(), now) && e.transmitData(now * 1000) == 1);
  f->complete(s.desc, 3, now);
  CHECK(s.free() && e.txDataFailed == 2 && e.txDataAcked == 2);

  // A busy command queue keeps the retry; the frame's own 700 ms end it, visit or not.
  CHECK(e.enqueueData(packet.data(), packet.size(), now) && e.transmitData(now * 1000) == 1);
  f->complete(s.desc, 3, now);
  f->wmiBusy = true;
  CHECK(!e.transmitData((now + 35) * 1000) && s.waiting);
  f->wmiBusy = false;
  f->sta.scanning = true;
  f->turn(now + 700);
  CHECK(s.waiting);
  f->turn(now + 701);
  CHECK(s.free() && e.txDataFailed == 3);
  f->sta.scanning = false;

  // Off cancels the waiting try, and what the firmware still holds starts none.
  now += 702;
  for (unsigned i = 0; i < 2; ++i) CHECK(e.enqueueData(packet.data(), packet.size(), now));
  e.proto.peers[0].last_seen_ms = now;
  CHECK(e.transmitData(now * 1000) == 2);
  f->complete(e.dataTx[0].desc, 3, now);
  const uint32_t held = e.dataTx[1].desc;
  f->settings.configure(0, 0, nullptr);
  e.apply(f->settings, "US", now);
  CHECK(e.dataTx[0].free() && e.dataTx[1].desc == held && !e.dataPending());
  f->complete(held, 3, now + 1);
  CHECK(e.dataTx[1].free() && !e.dataPending());
  pw_awdl_status st;
  f->settings.configure(1, 1, f->state.mac);
  e.apply(f->settings, "US", now + 2);
  e.status(st, now + 2);
  CHECK(st.enabled && st.tx_data_acked == 2 && st.tx_data_retries == 4 && st.tx_data_failed >= 3);
}

static void aggregates()
{
  auto f = std::make_unique<Fixture>();
  auto &e = f->e;
  f->enable();
  f->ready();
  f->heard(1002);
  std::vector<Bytes> got;
  pw_awdl_events ev = {};
  ev.ctx = &got;
  ev.data_rx = [](void *ctx, const uint8_t *eth, size_t len) { static_cast<std::vector<Bytes> *>(ctx)->emplace_back(eth, eth + len); };
  uint16_t seq = 0;
  // 802.11 header (26 bytes, 30 with an HT control field) and the body of one Ethernet packet with Apple's LLC and data header.
  auto header = [&](uint8_t qos, bool htc) {
    Bytes h(htc ? 30 : 26, 0);
    h[0] = 0x88;
    h[1] = htc ? 0x80 : 0;
    memcpy(&h[4], f->state.mac, 6);
    memcpy(&h[10], other, 6);
    memcpy(&h[16], kShengAwdlBssid, 6);
    h[22] = uint8_t(++seq << 4);
    h[23] = uint8_t(seq >> 4);
    h[24] = qos;
    return h;
  };
  auto body = [](const Bytes &eth) {
    Bytes b = {0xaa, 0xaa, 3, 0, 0x17, 0xf2, 8, 0, 3, 4, 0, 0, 0, 0, eth[12], eth[13]};
    b.insert(b.end(), eth.begin() + 14, eth.end());
    return b;
  };
  auto subframe = [](Bytes &out, const Bytes &eth, const Bytes &b, bool last) {
    out.insert(out.end(), eth.begin(), eth.begin() + 12);
    out.push_back(uint8_t(b.size() >> 8));
    out.push_back(uint8_t(b.size()));
    out.insert(out.end(), b.begin(), b.end());
    while (!last && (14 + b.size()) % 4 && (out.size() - 26) % 4) out.push_back(0);
  };
  auto wrap = [](const Bytes &b) {
    Bytes w = {0xaa, 0xaa, 3, 0, 0, 0, uint8_t(b.size() >> 8), uint8_t(b.size())};
    w.insert(w.end(), b.begin(), b.end());
    return w;
  };
  auto rx = [&](const Bytes &m, uint64_t ms = 1003) { return e.receiveData(m.data(), uint32_t(m.size()), false, ms * 1000, ev); };
  const Bytes one = makeIpv6Tcp(f->state.mac, other, 8770, 50000, 0x10, 33), two = makeIpv6Tcp(f->state.mac, other, 8770, 50000, 0x10, 1400);

  // Two packets in one A-MSDU, with the padding between them.
  Bytes m = header(0x80, false);
  subframe(m, one, body(one), false);
  subframe(m, two, body(two), true);
  CHECK(rx(m) && got.size() == 2 && got[0] == one && got[1] == two && e.rxAmsduMsdus == 2 && e.proto.stats.rx_data == 2);
  m[1] |= 8;
  CHECK(!rx(m) && got.size() == 2 && e.rxDataDedup == 1);
  // The first subframe survives a cut second one. Every shorter cut stays inside the frame.
  m = header(0x80, false);
  subframe(m, one, body(one), false);
  subframe(m, one, body(one), true);
  m.pop_back();
  got.clear();
  CHECK(rx(m) && got.size() == 1 && got[0] == one);
  while (m.size() > 26) {
    m.pop_back();
    std::unique_ptr<uint8_t[]> tight(new uint8_t[m.size()]);   // the sanitizer sees a read past the end
    memcpy(tight.get(), m.data(), m.size());
    e.receiveData(tight.get(), uint32_t(m.size()), false, 1003000, ev);
  }
  // One packet behind an HT control field, one behind the chip's RFC 1042 header, and both inside an A-MSDU.
  got.clear();
  m = header(0, true);
  auto b = body(two);
  m.insert(m.end(), b.begin(), b.end());
  CHECK(rx(m) && got.size() == 1 && got[0] == two);
  const Bytes full = makeIpv6Tcp(f->state.mac, other, 8770, 50000, 0x10, 1440);   // 1500 bytes of IP: a body of 1516
  CHECK(full.size() == 1514);
  m = header(0, false);
  b = wrap(body(full));
  m.insert(m.end(), b.begin(), b.end());
  CHECK(rx(m) && got.size() == 2 && got[1] == full);
  m = header(0x80, false);
  subframe(m, full, wrap(body(full)), false);
  subframe(m, one, body(one), true);
  CHECK(rx(m) && got.size() == 4 && got[2] == full && got[3] == one);
  // A subframe for another station, a fragment, a protected frame and a foreign BSSID are not ours to deliver.
  const auto dropped = e.proto.stats.rx_data_dropped;
  Bytes foreign = one;
  foreign[5] ^= 1;
  m = header(0x80, false);
  subframe(m, foreign, body(foreign), false);
  subframe(m, one, body(one), true);
  CHECK(rx(m) && got.size() == 5 && got[4] == one && e.rxDataOther == 1);
  m = header(0x80, false);
  subframe(m, one, body(one), true);
  Bytes bad = m;
  bad[1] |= 4;
  CHECK(!rx(bad));
  bad = m;
  bad[22] |= 1;
  CHECK(!rx(bad));
  bad = m;
  bad[1] |= 0x40;
  CHECK(!rx(bad));
  bad = m;
  bad[16] ^= 2;
  CHECK(!rx(bad) && got.size() == 5 && e.proto.stats.rx_data_dropped == dropped + 4);
  // Late data after sleep belongs to nobody.
  f->sta.sleeping = true;
  f->turn(1004);
  CHECK(!rx(m, 1005) && got.size() == 5);
}

int main()
{
  frames();
  exits();
  cadence();
  backpressure();
  reception();
  offchanDataTx();
  dataDecapAndEscalation();
  btCh6CoexAndMonitorWindow();
  fullQueueRejoin();
  sleepDuringData();
  stagedBurst();
  noPeer();
  peerJoin();
  dataCompletions();
  aggregates();
  std::puts("awdl_engine_host: 15/15 (discovery, data, coexistence, sleep, rejoin, peer activation, completions, aggregates)");
}
