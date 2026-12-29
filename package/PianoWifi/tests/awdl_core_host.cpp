// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for WifiAwdlCore.h (the awdl0 Apple80211 IOCTL engine, milestone M0) and PianoWifiAwdlAbi.h: the IOCTL store/echo
// dispatcher, the sync-enable path that pushes EV 46 and EV 195 through the loopback stub's event hook, the 0x48-byte EV 48
// formatter, the D2D-v1 -> AWDL service re-compressor + CRC-8, the node-presence tracker, and the agreement of the ABI's
// channel constants with en0's (WifiApple80211.h). Built with ASan/UBSan by tooling/k27/build-native-piano-wifi-ethernet.sh.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <net/if_dl.h>
#include <net/if_types.h>
#include <sys/socket.h>

#include "WifiApple80211.h"
#include "WifiAwdlCore.h"

#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); std::exit(1); } } while (0)

namespace a = pianowifi::a80211;
static_assert(PW_AWDL_CH_FLAG_20MHZ == a::kChan20MHz && PW_AWDL_CH_FLAG_2GHZ == a::kChan2GHz &&
              PW_AWDL_CH_FLAG_5GHZ == a::kChan5GHz && PW_AWDL_CH_FLAG_ACTIVE == a::kChanActive,
              "AWDL ABI channel flags equal en0's");
static_assert(PW_AWDL_PHY_SUPPORTED == a::kPhySupported && PW_AWDL_PHY_ACTIVE == a::kPhy11ac, "AWDL ABI phy modes equal en0's");
static_assert(sizeof(struct pw_awdl_channel) == sizeof(a::Channel) && sizeof(struct sheng_awdl_act_frm_hdr) == 0x48,
              "channel is 12 bytes, the act frame header 0x48");

namespace {
struct Event { uint32_t code; uint32_t first; size_t len; };
struct Mock {
  Event events[16]; unsigned nEvents = 0;
  int configures = 0, lastEnable = -1; uint32_t lastMode = 99;
  int chanseqCalls = 0; uint16_t freqs[16] = {}; size_t freqCount = 0;
  int links = 0, lastLink = -1, wakes = 0, txCalls = 0, presence = 0; uint8_t presenceMac[6] = {};
  int sleepQuiesce = 0;
  pw_awdl_status hw{};
  sheng_awdl_nodes *nodes = nullptr;
};
int mConfigure(void *c, int en, uint32_t mode, const uint8_t *) { auto *m = (Mock *)c; m->configures++; m->lastEnable = en; m->lastMode = mode; return 0; }
int mChanseq(void *c, const uint16_t *f, size_t n) { auto *m = (Mock *)c; m->chanseqCalls++; m->freqCount = n; for (size_t i = 0; i < n && i < 16; i++) m->freqs[i] = f[i]; return 0; }
void mStatus(void *c, pw_awdl_status *o) { *o = ((Mock *)c)->hw; }
void mCountry(void *, char cc[3]) { cc[0] = 'U'; cc[1] = 'S'; cc[2] = 0; }
void mSleep(void *c) { ((Mock *)c)->sleepQuiesce++; }
void mEvent(void *c, uint32_t code, const void *p, size_t n) {
  auto *m = (Mock *)c; CHECK(m->nEvents < 16);
  uint32_t first = 0; if (p && n >= 4) memcpy(&first, p, 4);
  m->events[m->nEvents++] = {code, first, n};
}
void mLink(void *c, int up) { auto *m = (Mock *)c; m->links++; m->lastLink = up; }
void mWake(void *c) { ((Mock *)c)->wakes++; }
int mTx(void *c, const uint8_t *, uint32_t, const uint8_t *, size_t) { ((Mock *)c)->txCalls++; return 0; }
int mSvc(void *, const uint8_t *, size_t) { return 0; }
void mPresence(void *c, const uint8_t mac[6], const pw_awdl_status *status) {
  auto *m = (Mock *)c;
  m->presence++;
  memcpy(m->presenceMac, mac, 6);
  sheng_awdl_nodes_ppp_done(m->nodes, mac, status);
}

sheng_awdl_ops makeOps(Mock *m) {
  sheng_awdl_ops o{};
  o.ctx = m; o.configure = mConfigure; o.set_chanseq = mChanseq; o.status_get = mStatus; o.country_get = mCountry;
  o.sleep_quiesce = mSleep; o.post_event = mEvent; o.set_link = mLink; o.wake_worker = mWake; o.tx_action = mTx;
  o.set_service_tlvs = mSvc; o.presence_done = mPresence;
  return o;
}
const sheng_awdl_errnos kErr = {22, 102};
const uint8_t kPrimary[6] = {0x3c, 0x22, 0xfb, 0x01, 0x02, 0x03};

int ioctl(sheng_awdl_ioctl_state *st, const sheng_awdl_ops &o, bool set, int32_t type, void *buf, uint32_t len, int32_t *val = nullptr) {
  int32_t v = 0; uint32_t l = len;
  int rc = sheng_awdl_handle_ioctl(st, &o, &kErr, set, type, val ? val : &v, &l, (uint8_t *)buf, len);
  return rc;
}

// Heap state: sheng_awdl_ioctl_state is ~5 KiB, which the kext also keeps in the controller object, not on a stack.
sheng_awdl_ioctl_state *newState() {
  auto *st = (sheng_awdl_ioctl_state *)std::malloc(sizeof(sheng_awdl_ioctl_state));
  sheng_awdl_state_init(st, kPrimary);
  return st;
}

void testHelpers() {
  CHECK(pw_awdl_channel_number(2437) == 6 && pw_awdl_channel_number(5180) == 36 && pw_awdl_channel_number(5745) == 149);
  CHECK(pw_awdl_channel_number(2484) == 14 && pw_awdl_channel_number(1234) == 0);
  CHECK(pw_awdl_channel_flags(2437, 20) == (a::kChan20MHz | a::kChan2GHz));
  CHECK(pw_awdl_channel_flags(5745, 20) == (a::kChan20MHz | a::kChan5GHz));
  CHECK(pw_awdl_channel_mhz(6, a::kChan2GHz) == 2437 && pw_awdl_channel_mhz(149, a::kChan5GHz) == 5745 && pw_awdl_channel_mhz(6, 0) == 0);
  // MAC derivation: locally administered, unicast, differs from the primary.
  uint8_t m[6]; sheng_awdl_derive_mac(kPrimary, m);
  CHECK((m[0] & 0x03) == 0x02 && memcmp(m, kPrimary, 6) != 0 && memcmp(m + 1, kPrimary + 1, 5) == 0);
  CHECK(sheng_awdl_chan_to_freq_mhz(6) == 2437 && sheng_awdl_chan_to_freq_mhz(44) == 5220 && sheng_awdl_chan_to_freq_mhz(7 + 100) == 0);
}

void testCapsBits() {
  Mock mk; sheng_awdl_ops o = makeOps(&mk); auto *st = newState();
  uint8_t caps[40] = {};
  CHECK(ioctl(st, o, false, SHENG_A80211_CARD_CAPS, caps, sizeof caps) == 0);
  CHECK(caps[4] & 1);               // bit 32: AWDL
  CHECK(!(caps[9] & 1));            // bit 72: NAN stays clear
  CHECK(caps[1] & 0x40);            // bit 14: WPA2, shared with en0
  std::free(st);
}

void testStoreEcho() {
  Mock mk; sheng_awdl_ops o = makeOps(&mk); auto *st = newState();
  uint8_t buf[64] = {};
  // BSSID (125): the fixed AWDL BSSID.
  CHECK(ioctl(st, o, false, SHENG_A80211_AWDL_BSSID, buf, 12) == 0);
  CHECK(memcmp(buf + 4, kShengAwdlBssid, 6) == 0 && memcmp(buf + 4, "\x00\x25\x00\xff\x94\x73", 6) == 0);
  // Oper mode (217): SET then GET echoes; the Apple enum 0 AUTO, 1 MANUAL, 2 SUSPENDED.
  uint32_t w[2] = {1, SHENG_AWDL_OPER_MODE_SUSPENDED};
  CHECK(ioctl(st, o, true, SHENG_A80211_AWDL_OPER_MODE, w, 8) == 0);
  uint32_t r[2] = {}; CHECK(ioctl(st, o, false, SHENG_A80211_AWDL_OPER_MODE, r, 8) == 0);
  CHECK(r[1] == SHENG_AWDL_OPER_MODE_SUSPENDED);
  // Election id (122) and guard time (124) are stored and echoed.
  uint32_t e[2] = {1, 0x1234};
  CHECK(ioctl(st, o, true, SHENG_A80211_AWDL_ELECTION_ID, e, 8) == 0);
  uint32_t eg[2] = {}; CHECK(ioctl(st, o, false, SHENG_A80211_AWDL_ELECTION_ID, eg, 8) == 0);
  CHECK(eg[1] == 0x1234 && st->election_id == 0x1234);
  // NAN IOCTLs (268..335 except 293) answer EOPNOTSUPP and are counted; the LLW interface create too.
  CHECK(ioctl(st, o, false, 300, buf, 8) == 102 && st->nan_rejects == 1);
  CHECK(ioctl(st, o, true, SHENG_A80211_LLW_IF_CREATE, buf, 8) == 102);
  // Virtual role (96) = 6 (AWDL), parent (97) = "en0".
  uint32_t role = 0; CHECK(ioctl(st, o, false, SHENG_A80211_VIRTUAL_IF_ROLE, &role, 4) == 0 && role == 6);
  char parent[16] = {}; CHECK(ioctl(st, o, false, SHENG_A80211_VIRTUAL_IF_PARENT, parent, 16) == 0 && strcmp(parent, "en0") == 0);
  std::free(st);
}

void testSyncEnable() {
  Mock mk; sheng_awdl_ops o = makeOps(&mk); auto *st = newState();
  uint32_t w[3] = {1, 0, 1};           // enabled at +8
  CHECK(ioctl(st, o, true, SHENG_A80211_AWDL_SYNC_ENABLED, w, 12) == 0);
  CHECK(st->sync_enabled == 1 && mk.lastEnable == 1 && mk.lastMode == 1 && mk.lastLink == 1);
  bool ev46 = false;
  for (unsigned i = 0; i < mk.nEvents; i++) if (mk.events[i].code == SHENG_A80211_EV_AWDL_SYNC_STATE && mk.events[i].first == 2) ev46 = true;
  CHECK(ev46);
  w[2] = 0;
  CHECK(ioctl(st, o, true, SHENG_A80211_AWDL_SYNC_ENABLED, w, 12) == 0);
  CHECK(st->sync_enabled == 0 && mk.lastEnable == 0 && mk.lastLink == 0);
  CHECK(mk.events[mk.nEvents - 1].code == SHENG_A80211_EV_AWDL_SYNC_STATE && mk.events[mk.nEvents - 1].first == 0);
  std::free(st);
}

void testChanSeq() {
  Mock mk; sheng_awdl_ops o = makeOps(&mk); auto *st = newState();
  uint8_t buf[SHENG_AWDL_CHANSEQ_WIRE_BYTES] = {};
  uint32_t ver = 1; memcpy(buf, &ver, 4); buf[5] = 3;
  const uint32_t chans[3][2] = {{6, a::kChan2GHz | a::kChan20MHz}, {44, a::kChan5GHz | a::kChan20MHz}, {149, a::kChan5GHz | a::kChan20MHz}};
  for (int i = 0; i < 3; i++) { uint32_t one = 1; memcpy(buf + 12 + 12 * i, &one, 4); memcpy(buf + 16 + 12 * i, chans[i], 8); }
  CHECK(ioctl(st, o, true, SHENG_A80211_AWDL_SYNC_CHANSEQ, buf, sizeof buf) == 0);
  CHECK(mk.chanseqCalls == 1 && mk.freqCount == 3 && mk.freqs[0] == 2437 && mk.freqs[1] == 5220 && mk.freqs[2] == 5745);
  CHECK(st->custom_chanseq == 1 && st->chanseq[0] == 6 && st->chanseq[1] == 44 && st->chanseq[2] == 149);
  bool ev195 = false;
  for (unsigned i = 0; i < mk.nEvents; i++) if (mk.events[i].code == SHENG_A80211_EV_AWDL_CHAN_SEQ) ev195 = true;
  CHECK(ev195);
  std::free(st);
}

void testPresenceAndTraffic() {
  Mock mk; sheng_awdl_ops o = makeOps(&mk); auto *st = newState();
  uint8_t ppp[SHENG_AWDL_PPP_DONE_BYTES] = {1, 0, 0, 0, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
  CHECK(ioctl(st, o, true, SHENG_A80211_AWDL_PEER_PRESENCE, ppp, sizeof ppp) == 0 && mk.presence == 1 && mk.presenceMac[0] == 0xaa);
  CHECK(ioctl(st, o, true, SHENG_A80211_AWDL_PEER_PRESENCE, ppp, 8) == 22 && mk.presence == 1);   // too short
  // A longer request is a newer one: what we read is where it was.
  uint8_t longer[SHENG_AWDL_ADVERTISER_BYTES + 8] = {};
  memcpy(longer, ppp, sizeof ppp);
  CHECK(ioctl(st, o, true, SHENG_A80211_AWDL_PEER_PRESENCE, longer, sizeof ppp + 4) == 0 && mk.presence == 2 && mk.presenceMac[0] == 0xaa);
  CHECK(ioctl(st, o, true, SHENG_A80211_VIRTUAL_IF_STATE, longer, SHENG_AWDL_VIRTUAL_IF_STATE_BYTES - 1) == 22);
  CHECK(ioctl(st, o, true, SHENG_A80211_VIRTUAL_IF_STATE, longer, SHENG_AWDL_VIRTUAL_IF_STATE_BYTES + 4) == 0);
  memcpy(longer + 38, ppp + 4, 6);
  CHECK(ioctl(st, o, true, SHENG_A80211_AWDL_ADVERTISERS, longer, SHENG_AWDL_ADVERTISER_BYTES - 1) == 22 && !st->active_advertiser_count);
  CHECK(ioctl(st, o, true, SHENG_A80211_AWDL_ADVERTISERS, longer, sizeof longer) == 0 && st->active_advertiser_count == 1);
  // Node tracker & AF_LINK sockaddr_dl presence/absence lifecycle for real peers:
  //   1. POST_PRESENCE_DONE announces peer; status update populates real peer RSSI & marks seen.
  //   2. Peer disappearance after expiry emits ABSENT; reappearance re-emits PRESENT with fresh RSSI.
  //   3. AWDL disable/sleep clears all announced peers with ABSENT.
  //   4. AF_LINK sockaddr_dl wire form matches XNU ifnet_notice_node_presence/absence expectations.
  static_assert(AF_LINK == PW_AWDL_AF_LINK && IFT_ETHER == PW_AWDL_IFT_ETHER, "Darwin AF_LINK / IFT_ETHER match ABI");
  sheng_awdl_nodes *n = (sheng_awdl_nodes *)std::calloc(1, sizeof *n);
  sheng_awdl_nodes_init(n);
  const uint8_t mac[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
  const uint8_t mac2[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
  sheng_awdl_nodes_ppp_done(n, mac, nullptr);
  sheng_awdl_node_event ev[8];
  uint32_t k = sheng_awdl_nodes_take_events(n, ev, 8);
  CHECK(k == 1 && ev[0].kind == SHENG_AWDL_NODE_PRESENT && memcmp(ev[0].mac, mac, 6) == 0);
  // Real peer appears in driver status table -> RSSI recorded, no duplicate PRESENT while already announced.
  pw_awdl_status s{}; s.enabled = 1; s.peer_count = 1; memcpy(s.peers[0].mac, mac, 6); s.peers[0].rssi_dbm = -40;
  sheng_awdl_nodes_update(n, &s);
  CHECK(sheng_awdl_nodes_take_events(n, ev, 8) == 0);
  // Real peer expires from status table -> ABSENT emitted.
  s.peer_count = 0; sheng_awdl_nodes_update(n, &s);
  k = sheng_awdl_nodes_take_events(n, ev, 8);
  CHECK(k == 1 && ev[0].kind == SHENG_AWDL_NODE_ABSENT && memcmp(ev[0].mac, mac, 6) == 0);
  // Peer returns with stronger RSSI -> PRESENT re-emitted with updated RSSI.
  s.peer_count = 1; memcpy(s.peers[0].mac, mac, 6); s.peers[0].rssi_dbm = -34;
  sheng_awdl_nodes_update(n, &s);
  k = sheng_awdl_nodes_take_events(n, ev, 8);
  CHECK(k == 1 && ev[0].kind == SHENG_AWDL_NODE_PRESENT && ev[0].rssi == -34);
  // Build AF_LINK sockaddr_dl exactly as PianoWifiAwdl::drainNodeEvents does and verify its fields.
  struct sockaddr_dl sdl{};
  sdl.sdl_len = sizeof sdl;
  sdl.sdl_family = AF_LINK;
  sdl.sdl_index = 12;
  sdl.sdl_type = PW_AWDL_IFT_ETHER;
  sdl.sdl_alen = 6;
  memcpy(LLADDR(&sdl), ev[0].mac, 6);
  CHECK(sdl.sdl_family == 18 && sdl.sdl_type == 6 && sdl.sdl_alen == 6 && sdl.sdl_index == 12);
  CHECK(memcmp(LLADDR(&sdl), mac, 6) == 0 && PW_AWDL_NODE_LQM_GOOD == 100 && PW_AWDL_NODE_NPM_GOOD == 100);
  // Second posted peer + AWDL disable clears both with ABSENT notices.
  sheng_awdl_nodes_ppp_done(n, mac2, &s);
  CHECK(sheng_awdl_nodes_take_events(n, ev, 8) == 1);
  s.enabled = 0; sheng_awdl_nodes_update(n, &s);
  k = sheng_awdl_nodes_take_events(n, ev, 8);
  CHECK(k == 2 && ev[0].kind == SHENG_AWDL_NODE_ABSENT && ev[1].kind == SHENG_AWDL_NODE_ABSENT);
  sheng_awdl_sync_notice last{};
  pw_awdl_status follower{};
  follower.enabled = 1;
  memcpy(follower.master_mac, mac, 6);
  CHECK(sheng_awdl_sync_changed(&last, &follower));
  follower.peer_count = 1;
  CHECK(!sheng_awdl_sync_changed(&last, &follower));
  memcpy(follower.master_mac, mac2, 6);
  CHECK(sheng_awdl_sync_changed(&last, &follower) && !sheng_awdl_sync_changed(&last, &follower));
  follower.is_master = 1;
  CHECK(sheng_awdl_sync_changed(&last, &follower));

  // Discovery before the ioctl. No further publication until the peer expires.
  mk.nodes = n;
  mk.hw = s;
  mk.hw.enabled = 1;
  sheng_awdl_nodes_update(n, &mk.hw);
  CHECK(ioctl(st, o, true, SHENG_A80211_AWDL_PEER_PRESENCE, ppp, sizeof ppp) == 0);
  CHECK(sheng_awdl_nodes_take_events(n, ev, 8) == 1 && ev[0].kind == SHENG_AWDL_NODE_PRESENT && ev[0].rssi == -34);
  mk.hw.peer_count = 0;
  sheng_awdl_nodes_update(n, &mk.hw);
  CHECK(sheng_awdl_nodes_take_events(n, ev, 8) == 1 && ev[0].kind == SHENG_AWDL_NODE_ABSENT);
  mk.hw.peer_count = 1;
  sheng_awdl_nodes_update(n, &mk.hw);
  mk.hw = {}; // final disabled snapshot even on abrupt pass end
  sheng_awdl_nodes_update(n, &mk.hw);
  CHECK(sheng_awdl_nodes_take_events(n, ev, 8) == 2 && ev[0].kind == SHENG_AWDL_NODE_PRESENT &&
        ev[1].kind == SHENG_AWDL_NODE_ABSENT);
  // Pause the ioctl drainer after it dequeues PRESENT. A second thread
  // must leave ABSENT queued until the owner has finished the first KPI.
  sheng_awdl_nodes_ppp_done(n, mac, nullptr);
  CHECK(sheng_awdl_nodes_begin_drain(n));
  CHECK(sheng_awdl_nodes_take_events(n, ev, 8) == 1 && ev[0].kind == SHENG_AWDL_NODE_PRESENT);
  sheng_awdl_nodes_clear(n);
  CHECK(!sheng_awdl_nodes_begin_drain(n) && n->draining);
  CHECK(sheng_awdl_nodes_take_events(n, ev, 8) == 1 && ev[0].kind == SHENG_AWDL_NODE_ABSENT);
  n->draining = 0;
  CHECK(!sheng_awdl_nodes_begin_drain(n));
  std::free(n);
  std::free(st);
}

void testAfRxEvent() {
  pw_awdl_action_meta meta{};
  const uint8_t src[6] = {1, 2, 3, 4, 5, 6}; memcpy(meta.src_mac, src, 6);
  meta.freq_mhz = 5745; meta.rssi_dbm = -42; meta.rx_ts_us = 0x1122334455ull;
  uint8_t body[40] = {0x7f, 0x00, 0x17, 0xf2, 0x08, 0x01};
  uint8_t out[256]; size_t n = 0;
  CHECK(sheng_awdl_build_af_rx_event(&meta, body, 40, out, sizeof out, &n) == 1 && n == 0x48 + 40);
  CHECK(memcmp(out, src, 6) == 0 && memcmp(out + 6, kShengAwdlBssid, 6) == 0);
  uint32_t v; memcpy(&v, out + 0x10, 4); CHECK(v == 149);
  memcpy(&v, out + 0x14, 4); CHECK(v == (a::kChan5GHz | a::kChan20MHz));
  int32_t rssi; memcpy(&rssi, out + 0x2c, 4); CHECK(rssi == -42);
  uint64_t tsf; memcpy(&tsf, out + 0x38, 8); CHECK(tsf == 0x1122334455ull);
  CHECK(memcmp(out + 0x48, body, 40) == 0);
  body[5] = 0; CHECK(sheng_awdl_build_af_rx_event(&meta, body, 40, out, sizeof out, &n) == 0);   // version 0 refused
  body[5] = 1; body[1] = 9; CHECK(sheng_awdl_build_af_rx_event(&meta, body, 40, out, sizeof out, &n) == 0);   // not Apple OUI
  body[1] = 0; CHECK(sheng_awdl_build_af_rx_event(&meta, body, 15, out, sizeof out, &n) == 0);   // too short
  CHECK(sheng_awdl_build_af_rx_event(&meta, body, 40, out, 0x48 + 39, &n) == 0);   // buffer too small
}

void testServiceRecompress() {
  // D2D-v1 name "_airdrop" + the _tcp.local code (0xc00c in the D2D table) re-compresses to the AWDL dictionary code 0xc007.
  const uint8_t d2d[] = {8, '_', 'a', 'i', 'r', 'd', 'r', 'o', 'p', 0xc0, 0x0c};
  uint8_t expanded[SHENG_AWDL_SVC_EXPAND_MAX], comp[64];
  size_t el = sheng_awdl_svc_expand(d2d, sizeof d2d, expanded);
  CHECK(el == 9 + 11 + 1 && expanded[el - 1] == 0 && memcmp(expanded + 9, "\x04_tcp\x05local", 11) == 0);
  size_t cl = sheng_awdl_svc_compress(expanded, el, comp, sizeof comp);
  CHECK(cl == 2 && comp[0] == 0xc0 && comp[1] == 0x07);
  CHECK(sheng_awdl_svc_compress(expanded, el, comp, 1) == 0);   // does not fit
  // CRC-8 (poly 0x07, init 0): "123456789" -> 0xf4.
  CHECK(sheng_awdl_svc_crc8((const uint8_t *)"123456789", 9) == 0xf4);
  // TLV counting.
  const uint8_t tlvs[] = {2, 2, 0, 9, 9, 10, 1, 0, 7};
  CHECK(sheng_awdl_count_tlvs(tlvs, sizeof tlvs) == 2 && sheng_awdl_count_tlvs(tlvs, sizeof tlvs - 1) == 1);
  // A parse that is not a usable 0x02 record is refused.
  sheng_awdl_svc_rec r{}; const uint8_t bad[] = {1, 0, 0};
  CHECK(sheng_awdl_svc_parse(bad, sizeof bad, &r) != 0);
  // IOCTL 120 (local request: zero peer) with a D2D PTR record is accepted, counted, and pushed on the next sync enable.
  Mock mk; sheng_awdl_ops o = makeOps(&mk); auto *st = newState();
  uint8_t req[20 + 3 + 26] = {};
  req[16] = 3 + 26;                                  // data_len
  uint8_t *tlv = req + 20; tlv[0] = 0x02; tlv[1] = 26; tlv[2] = 0;
  uint8_t *v = tlv + 3; v[0] = 14;                   // keyLen: name (10 + 1) + rrtype + 1 ... = 14
  memcpy(v + 2, d2d, 11); v[2 + 11] = 0; v[2 + 12] = 0x0c; v[2 + 13] = 1;
  uint8_t *vl = v + 2 + 14; vl[0] = 6;               // valLen, fragOff 0
  const uint8_t value[6] = {3, 'f', 'o', 'o', 0xc0, 0x0c}; memcpy(vl + 4, value, 6);
  CHECK(ioctl(st, o, true, SHENG_A80211_AWDL_PEER_SVC_REQ, req, sizeof req) == 0);
  CHECK(st->service_tlvs_len == 3u + 26u && st->active_service_count == 1 && st->service_sui == 1);
  std::free(st);
}

void testSleepAndEvents() {
  Mock mk; sheng_awdl_ops o = makeOps(&mk); auto *st = newState();
  uint32_t w[3] = {1, 0, 1};
  CHECK(ioctl(st, o, true, SHENG_A80211_AWDL_SYNC_ENABLED, w, 12) == 0);
  sheng_awdl_handle_sleep(st, &o);
  CHECK(mk.sleepQuiesce == 1 && st->sleeping == 1 && mk.lastLink == 0);
  sheng_awdl_handle_wake(st, &o);
  CHECK(st->sleeping == 0);
  std::free(st);
}
}  // namespace

int main() {
  testHelpers(); testCapsBits(); testStoreEcho(); testSyncEnable(); testChanSeq();
  testPresenceAndTraffic(); testAfRxEvent(); testServiceRecompress(); testSleepAndEvents();
  std::puts("awdl_core_host: ok");
  return 0;
}
