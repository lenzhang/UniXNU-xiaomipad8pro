// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic fixtures and a busy transport. No RF, hardware identities or captured traffic.
#include "WifiAwdlEngine.h"
#include "WifiAwdlCore.h"
#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace pianowifi;
#define CHECK(x) do { if (!(x)) { std::fprintf(stderr,"failure at %d: %s\n", __LINE__, #x); std::abort(); } } while (0)
using Bytes = std::vector<uint8_t>;
constexpr uint8_t primary[] = {2, 1, 2, 3, 4, 5};
constexpr uint8_t other[] = {2, 6, 7, 8, 9, 10};
constexpr uint64_t start = 1000000;

struct Fixture {
  alignas(2048) uint8_t window[16384] = {};
  AwdlEngine e;
  AwdlSettings settings;
  ChanList channels;
  nw_sta_coex_state sta = {};
  sheng_awdl_ioctl_state state;
  sheng_awdl_ops ops = {};
  std::vector<Bytes> wmi, htt;
  bool wmiBusy = false;
  int httCredits = -1;

  Fixture()
  {
    Arena arena;
    arenaInit(arena, window, 0x4000000u, sizeof window);
    CHECK(e.begin({this, sendWmi, sendHtt}, primary, 2, arena));
    sta.radio_enabled = true;
    for (auto f : {2437, 5220, 5745}) channels.entry[channels.count++].freq = f;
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
    CHECK(wmiGet(wmi[1].data(), 0) == kWmiCmdStartScan && wmiGet(wmi[1].data(), 16) == 0x2111);
    scan(kWmiScanEvForeignChannel);
  }
  void restored()
  {
    CHECK(!e.selection.pending() && !e.selection.action && htt.size() >= 4);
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
  f.channels.entry[1].info = kWmiChanInfoPassive;
  f.turn(1000);
  CHECK(f.e.idle());
  f.channels.entry[1].info = 0;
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
  CHECK(nw_awdl_proto_expire_peers(&f.e.proto,7000) == 1 && nw_awdl_proto_is_master(&f.e.proto));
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
int main()
{
  frames();
  exits();
  cadence();
  backpressure();
  reception();
  std::puts("awdl_engine_host: 5/5 (IOC + PSF/MIF TX, ROC + HTT restore, slots + sleep/wake, DMA pressure, Action RX + sync/election + EV 48)");
}
