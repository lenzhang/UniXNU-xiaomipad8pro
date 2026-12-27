// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoWifi level 8's network boundary (PianoWifiNet.h, WifiNet.h): the 802.1X port's messages as a client sends
// them (each field read, every malformed one refused), the kext's messages read back field by field, an EAPOL PDU wrapped into
// the frame the access point gets, the handshakes' messages told apart, the frame queue's limits, and the keys' order (a
// group key that comes first waits for the pairwise key's completion; the copies wiped once sent).
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. net_host.cpp -o /tmp/net_host && /tmp/net_host
#include "WifiNet.h"
#include <cstdio>
#include <cstring>
#include <vector>

using namespace pianowifi;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static const uint8_t kOwn[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x04};
static const uint8_t kAp[6] = {0x3c, 0x52, 0xa1, 0x10, 0x20, 0x30};

template <class Body>
static std::vector<uint8_t> message(uint16_t type, uint32_t seq, const Body &body, const std::vector<uint8_t> &tail = {})
{
  std::vector<uint8_t> m(8 + sizeof body + tail.size());
  const uint16_t length = uint16_t(m.size());
  std::memcpy(m.data(), &type, 2);
  std::memcpy(m.data() + 2, &length, 2);
  std::memcpy(m.data() + 4, &seq, 4);
  std::memcpy(m.data() + 8, &body, sizeof body);
  if (!tail.empty()) std::memcpy(m.data() + 8 + sizeof body, tail.data(), tail.size());
  return m;
}

// An EAPOL-Key PDU with the given key information (the rest zeros, `data` bytes of key data).
static std::vector<uint8_t> keyPdu(uint16_t info, uint16_t data = 0)
{
  std::vector<uint8_t> p(99 + data, 0);
  p[0] = 2;
  p[1] = 3;
  p[2] = uint8_t((95 + data) >> 8);
  p[3] = uint8_t(95 + data);
  p[4] = 2;
  p[5] = uint8_t(info >> 8);
  p[6] = uint8_t(info);
  p[97] = uint8_t(data >> 8);
  p[98] = uint8_t(data);
  return p;
}

static void managedReceipts()
{
  ManagedPort port;
  NetKeys keys;
  const uint64_t owner = 42, other = 43;  // opaque process lifetime handles
  port.begin(71, 12);
  CHECK(!port.observe(71, owner));
  port.listening = true;
  CHECK(!port.accept(71, owner) && !port.observe(71, 0));
  CHECK(port.observe(71, owner) && port.observe(71, owner));
  CHECK(!port.observe(71, other) && !port.accept(71, other));
  CHECK(!port.accept(70, owner) && !port.deliver(71));
  CHECK(port.accept(71, owner) && !port.accept(71, owner));
  CHECK(!port.permitsKeys(71) && !port.deliver(72));
  CHECK(port.deliver(71) && !port.deliver(71) && !port.accept(71, owner));
  CHECK(!port.canAuthorize(71, keys, false));
  // Only completion metadata, never key bytes.
  auto complete = [&](bool group, unsigned index, bool success) {
    keys.inFlight = true;
    keys.inFlightGroup = group;
    keys.inFlightIndex = index;
    CHECK(!port.canAuthorize(71, keys, false));
    netKeysDone(keys, success);
  };
  complete(false, 0, true);
  CHECK(!port.canAuthorize(71, keys, false));
  complete(true, 1, false);
  CHECK(!port.canAuthorize(71, keys, false));
  complete(true, 1, true);
  CHECK(port.canAuthorize(71, keys, false) && !port.canAuthorize(71, keys, true));
  complete(true, 4, true);
  CHECK(port.canAuthorize(71, keys, true) && !port.canAuthorize(72, keys, true));
  CHECK(!port.permitsData(71, false, true) && !port.permitsData(71, true, false));
  CHECK(port.permitsData(71, true, true) && !port.permitsData(72, true, true));
  // A roam or reauthentication can retain the SET20 serial. It loses the receipt.
  port.begin(72, 12);
  port.listening = true;
  CHECK(!port.accept(71, owner) && !port.accept(72, owner));
  CHECK(!port.canAuthorize(72, keys, false));
  CHECK(port.observe(72, other) && port.accept(72, other));
  port.cancel(13); // refused trust
  port.cancel(60);
  CHECK(port.failure == 13 && !port.owner && !port.pending && !port.handed && !port.listening);
  CHECK(!port.deliver(72) && !port.canAuthorize(72, keys, true));
  port.begin(73, 13);
  port.listening = true;
  CHECK(port.observe(73, owner) && !port.accept(72, other) && !port.accept(72, owner));
  CHECK(port.accept(73, owner) && port.deliver(73));
  port.cancel(6); // loss of interface or sleep
  CHECK(!port.canAuthorize(73, keys, false) && !port.permitsKeys(73));
  CHECK(!port.permitsData(73, true, true));

  uint8_t request[23] = {};
  std::memcpy(request, kOwn, 6);
  request[12] = 0x88; request[13] = 0x8e;
  request[14] = 2; request[17] = 5; request[18] = 1; request[21] = 5; request[22] = 1;
  CHECK(nativeEap(request, sizeof request, kOwn) && !nativeEap(request, sizeof request, kAp));
  CHECK(!nativeEap(request, 21, kOwn));
  EarlyRequest early;
  early.hold(71, request, sizeof request);
  request[19] = 7;
  early.hold(71, request, sizeof request);
  CHECK(!early.ready(71, false) && early.ready(71, true) && !early.bytes[19]);
  CHECK(!early.ready(72, true) && !early.size && !early.bytes[12]);
  early.hold(72, request, sizeof request);
  early.clear();
  CHECK(!early.ready(72, true) && !early.size && !early.bytes[19]);

  std::memcpy(request, kAp, 6);
  request[18] = 2;
  CHECK(!interfaceFrame(true, true, false, request, sizeof request, kAp, kOwn));
  std::memcpy(request + 6, kOwn, 6);
  CHECK(!interfaceFrame(true, false, false, request, sizeof request, kAp, kOwn));
  CHECK(interfaceFrame(true, true, false, request, sizeof request, kAp, kOwn));
  request[15] = 1;
  CHECK(!interfaceFrame(true, true, false, request, sizeof request, kAp, kOwn));
  request[17] = 0;
  CHECK(interfaceFrame(true, true, false, request, sizeof request, kAp, kOwn));
  request[15] = 3;
  CHECK(!interfaceFrame(true, true, true, request, sizeof request, kAp, kOwn));
  request[12] = 8; request[13] = 0;
  CHECK(!interfaceFrame(true, true, false, request, sizeof request, kAp, kOwn));
  CHECK(interfaceFrame(true, true, true, request, sizeof request, kAp, kOwn));
  CHECK(!interfaceFrame(false, false, false, request, sizeof request, kAp, kOwn));
  CHECK(interfaceFrame(false, false, true, request, sizeof request, kAp, kOwn));
}

int main()
{
  managedReceipts();
  CHECK(!piano_wifi_net_link_is_up(PIANO_WIFI_8021X_STATE_IDLE));
  CHECK(!piano_wifi_net_link_is_up(PIANO_WIFI_8021X_STATE_ASSOCIATED));
  CHECK(piano_wifi_net_link_is_up(PIANO_WIFI_8021X_STATE_AUTHORIZED));
  CHECK(piano_wifi_post_join_disconnect_grace(1250, 1000));
  CHECK(!piano_wifi_post_join_disconnect_grace(1500, 1000));
  // ---- EAPOL_TX: the PDU found, its generation read; a length that does not add up refused
  {
    piano_wifi_8021x_eapol e = {};
    e.generation = 7;
    std::vector<uint8_t> pdu = keyPdu(0x010a, 22);
    e.pdu_len = uint16_t(pdu.size());
    std::vector<uint8_t> m = message(PIANO_WIFI_8021X_EAPOL_TX, 41, e, pdu);
    NetRequest r = netParseRequest(m.data(), uint32_t(m.size()));
    CHECK(r.kind == kNetReqEapol && r.seq == 41 && r.generation == 7 && r.pduLength == pdu.size());
    CHECK(r.pdu && std::memcmp(r.pdu, pdu.data(), pdu.size()) == 0);
    m[8 + 10] = uint8_t(pdu.size() + 1);   // the PDU's length one more than the message has
    CHECK(netParseRequest(m.data(), uint32_t(m.size())).kind == kNetReqNone);
    m[8 + 10] = uint8_t(pdu.size());
    CHECK(netParseRequest(m.data(), uint32_t(m.size()) - 1).kind == kNetReqNone);   // the header's length is not the message's
    CHECK(netParseRequest(m.data(), 4).error == 22);
  }
  // ---- KEY: CCMP pairwise and group, TKIP group; the wrong shapes refused
  {
    piano_wifi_8021x_key k = {};
    k.generation = 3;
    k.cipher = kRsnCipherCcmp;
    k.key_len = 16;
    for (unsigned i = 0; i < 16; ++i) k.key[i] = uint8_t(0xa0 + i);
    std::vector<uint8_t> m = message(PIANO_WIFI_8021X_KEY, 5, k);
    NetRequest r = netParseRequest(m.data(), uint32_t(m.size()));
    CHECK(r.kind == kNetReqKey && r.generation == 3 && !r.key.group && r.key.key_len == 16 && r.key.key[15] == 0xaf);
    netWipeRequest(r);
    bool zero = true;
    for (uint8_t b : r.key.key) zero = zero && b == 0;
    CHECK(zero);
    auto refused = [&](piano_wifi_8021x_key bad) {
      std::vector<uint8_t> mm = message(PIANO_WIFI_8021X_KEY, 6, bad);
      NetRequest rr = netParseRequest(mm.data(), uint32_t(mm.size()));
      bool wiped = true;
      for (uint8_t b : rr.key.key) wiped = wiped && b == 0;
      return rr.kind == kNetReqNone && rr.error == 22 && wiped;
    };
    piano_wifi_8021x_key bad = k;
    bad.index = 1;   // a pairwise key has index 0
    CHECK(refused(bad));
    bad = k;
    bad.key_len = 32;
    CHECK(refused(bad));
    bad = k;
    bad.cipher = kRsnCipherTkip;   // TKIP only for the group key
    bad.key_len = 32;
    CHECK(refused(bad));
    bad = k;
    bad.cipher = 9;
    CHECK(refused(bad));
    piano_wifi_8021x_key g = k;
    g.group = 1;
    g.index = 2;
    g.rsc = 0x0000112233445566ull;
    m = message(PIANO_WIFI_8021X_KEY, 7, g);
    r = netParseRequest(m.data(), uint32_t(m.size()));
    CHECK(r.kind == kNetReqKey && r.key.group && r.key.index == 2 && r.key.rsc == 0x0000112233445566ull);
    bad = g;
    bad.index = 4;
    CHECK(refused(bad));
    bad = g;
    bad.index = 0;
    CHECK(refused(bad));
    g.cipher = kRsnCipherTkip;
    g.key_len = 32;
    m = message(PIANO_WIFI_8021X_KEY, 8, g);
    CHECK(netParseRequest(m.data(), uint32_t(m.size())).kind == kNetReqKey);
    m.push_back(0);   // one byte too many
    m[2] = uint8_t(m.size());
    CHECK(netParseRequest(m.data(), uint32_t(m.size())).kind == kNetReqNone);
  }
  // ---- AUTHORIZE, LINK_QUERY, LEAVE; an unknown type
  {
    piano_wifi_8021x_request q = {};
    q.generation = 9;
    q.reason = 15;
    std::vector<uint8_t> m = message(PIANO_WIFI_8021X_AUTHORIZE, 1, q);
    NetRequest r = netParseRequest(m.data(), uint32_t(m.size()));
    CHECK(r.kind == kNetReqAuthorize && r.generation == 9);
    m = message(PIANO_WIFI_8021X_LEAVE, 2, q);
    r = netParseRequest(m.data(), uint32_t(m.size()));
    CHECK(r.kind == kNetReqLeave && r.reason == 15);
    m = message(PIANO_WIFI_8021X_LINK_QUERY, 3, q);
    CHECK(netParseRequest(m.data(), uint32_t(m.size())).kind == kNetReqLinkQuery);
    m = message(PIANO_WIFI_8021X_LINK, 4, q);   // a kext -> client type sent by the client
    CHECK(netParseRequest(m.data(), uint32_t(m.size())).kind == kNetReqNone);
  }
  // ---- the kext's messages, read back as a client reads them
  {
    piano_wifi_8021x_link l = {};
    l.version = PIANO_WIFI_8021X_VERSION;
    l.state = PIANO_WIFI_8021X_STATE_ASSOCIATED;
    l.generation = 4;
    std::memcpy(l.own, kOwn, 6);
    std::memcpy(l.bssid, kAp, 6);
    l.aid = 20;
    l.freq = 5200;
    l.own_rsn_len = uint8_t(netRsnElement(l.own_rsn, sizeof l.own_rsn, kRsnCipherCcmp, kRsnCipherCcmp, kRsnAkmPsk));
    CHECK(l.own_rsn_len == 22 && l.own_rsn[0] == 48 && l.own_rsn[1] == 20 && l.own_rsn[7] == 4 && l.own_rsn[19] == 2);
    uint8_t m[PIANO_WIFI_8021X_MSG_MAX];
    const uint32_t n = netBuildLink(m, sizeof m, 11, l);
    CHECK(n == 8 + 164);
    uint16_t type = 0, length = 0;
    std::memcpy(&type, m, 2);
    std::memcpy(&length, m + 2, 2);
    CHECK(type == PIANO_WIFI_8021X_LINK && length == n);
    piano_wifi_8021x_link back;
    std::memcpy(&back, m + 8, sizeof back);
    CHECK(back.state == 1 && back.generation == 4 && back.aid == 20 && back.freq == 5200 && std::memcmp(back.bssid, kAp, 6) == 0);
    CHECK(netBuildLink(m, 100, 11, l) == 0);
    piano_wifi_8021x_profile profile = {};
    profile.version = PIANO_WIFI_8021X_PROFILE_VERSION;
    profile.generation = 4;
    profile.security = 1;
    profile.ssid_len = 4;
    profile.psk_len = 64;
    std::memcpy(profile.ssid, "test", 4);
    std::memset(profile.psk, 'a', profile.psk_len);
    const uint32_t pn = netBuildProfile(m, sizeof m, 12, profile);
    CHECK(pn == 8 + sizeof profile && *reinterpret_cast<uint16_t *>(m) == PIANO_WIFI_8021X_PROFILE &&
          *reinterpret_cast<uint16_t *>(m + 2) == pn);
    piano_wifi_8021x_profile profileBack;
    std::memcpy(&profileBack, m + 8, sizeof profileBack);
    CHECK(profileBack.generation == 4 && profileBack.psk_len == 64 && std::memcmp(profileBack.ssid, "test", 4) == 0);
    std::vector<uint8_t> pdu = keyPdu(0x008a);
    const uint32_t e = netBuildEapolRx(m, sizeof m, 13, 4, kAp, pdu.data(), uint32_t(pdu.size()));
    CHECK(e == 8 + 12 + pdu.size());
    piano_wifi_8021x_eapol eb;
    std::memcpy(&eb, m + 8, sizeof eb);
    CHECK(eb.generation == 4 && eb.pdu_len == pdu.size() && std::memcmp(eb.peer, kAp, 6) == 0);
    CHECK(std::memcmp(m + 20, pdu.data(), pdu.size()) == 0);
    std::vector<uint8_t> huge(PIANO_WIFI_8021X_EAPOL_MAX + 1, 0);
    CHECK(netBuildEapolRx(m, sizeof m, 12, 4, kAp, huge.data(), uint32_t(huge.size())) == 0);
    const uint32_t res = netBuildResult(m, sizeof m, 5, PIANO_WIFI_8021X_KEY, -70, 3, 4);
    CHECK(res == 20);
    piano_wifi_8021x_result rb;
    std::memcpy(&rb, m + 8, sizeof rb);
    CHECK(rb.request == PIANO_WIFI_8021X_KEY && rb.status == -70 && rb.detail == 3 && rb.generation == 4);
  }
  // ---- an EAPOL PDU into the frame the access point gets
  {
    std::vector<uint8_t> pdu = keyPdu(0x010a, 22);
    uint8_t f[PIANO_WIFI_NET_FRAME_MAX];
    const uint32_t n = netEapolFrame(f, sizeof f, kOwn, kAp, pdu.data(), uint32_t(pdu.size()));
    CHECK(n == 14 + pdu.size());
    CHECK(std::memcmp(f, kAp, 6) == 0 && std::memcmp(f + 6, kOwn, 6) == 0 && f[12] == 0x88 && f[13] == 0x8e);
    CHECK(std::memcmp(f + 14, pdu.data(), pdu.size()) == 0);
    CHECK(netEapolFrame(f, 20, kOwn, kAp, pdu.data(), uint32_t(pdu.size())) == 0);
  }
  // ---- the handshakes' messages (the key information words of a WPA2 exchange)
  {
    std::vector<uint8_t> m1 = keyPdu(0x008a), m2 = keyPdu(0x010a, 22), m3 = keyPdu(0x13ca, 56), m4 = keyPdu(0x030a),
                         g1 = keyPdu(0x1382, 40), g2 = keyPdu(0x0302);
    CHECK(netEapolKind(m1.data(), uint32_t(m1.size())).message == 1);
    CHECK(netEapolKind(m2.data(), uint32_t(m2.size())).message == 2);
    const EapolKind k3 = netEapolKind(m3.data(), uint32_t(m3.size()));
    CHECK(k3.message == 3 && k3.keyDataLength == 56 && k3.descriptor == 2 && k3.keyInfo == 0x13ca);
    CHECK(netEapolKind(m4.data(), uint32_t(m4.size())).message == 4);
    CHECK(netEapolKind(g1.data(), uint32_t(g1.size())).message == 5);
    CHECK(netEapolKind(g2.data(), uint32_t(g2.size())).message == 6);
    uint8_t start[4] = {2, 1, 0, 0};   // EAPOL-Start: not a key frame
    const EapolKind ks = netEapolKind(start, 4);
    CHECK(ks.message == 0 && ks.type == 1);
    CHECK(netEapolKind(m1.data(), 50).message == 0);   // cut short
  }
  // ---- the frame queue
  {
    static NetQueue q;
    uint8_t frame[100] = {};
    CHECK(!netQueuePut(q, frame, 10, false));
    CHECK(!netQueuePut(q, frame, PIANO_WIFI_NET_FRAME_MAX + 1, false));
    uint32_t put = 0;
    while (netQueuePut(q, frame, sizeof frame, put == 0)) ++put;
    CHECK(put == kNetQueueSlots - 1 && q.full == 1 && netQueueCount(q) == kNetQueueSlots - 1);
    const NetFrame *f = netQueuePeek(q);
    CHECK(f && f->eapol && f->length == 100);
    CHECK(netQueueTake(q).packet == frame);
    netQueueAccount(q, true);
    CHECK(!netQueuePeek(q)->eapol && q.sent == 1);
    netQueueClear(q, [&](void *packet) { CHECK(packet == frame); });
    CHECK(!netQueuePeek(q) && q.dropped == kNetQueueSlots - 2 && netQueueCount(q) == 0);
  }
  // ---- the keys' order
  {
    NetKeys k;
    piano_wifi_8021x_key pk = {}, gk = {};
    pk.key_len = 16;
    pk.key[0] = 0x11;
    gk.group = 1;
    gk.index = 1;
    gk.key_len = 16;
    gk.key[0] = 0x22;
    uint32_t seq = 0;
    CHECK(netKeysOffer(k, gk, 31));                 // the group key first: held
    CHECK(netKeysOffer(k, gk, 32));                 // a second group key beside it (a PMF association's IGTK)
    piano_wifi_8021x_key gk2 = gk;
    CHECK(!netKeysOffer(k, gk2, 33));               // a third one while both wait: EBUSY
    CHECK(netKeysNext(k, &seq) == nullptr);
    CHECK(netKeysOffer(k, pk, 30));
    const piano_wifi_8021x_key *next = netKeysNext(k, &seq);
    CHECK(next && !next->group && seq == 30);
    netKeysSent(k, false, 1000);
    CHECK(k.pairwise.key[0] == 0 && k.inFlight);    // our copy wiped once sent
    CHECK(netKeysNext(k, &seq) == nullptr);         // one in flight at a time
    CHECK(netKeysDone(k, true) == 30 && k.pairwiseDone);
    next = netKeysNext(k, &seq);
    CHECK(next && next->group && next->key[0] == 0x22 && seq == 31);
    netKeysSent(k, true, 1100);
    CHECK(k.group.key[0] == 0);
    KeyComplete event;
    const uint8_t peer[6] = {2, 0, 0, 0, 0, 1};
    event.seen = true;
    event.vdevId = 1;
    event.index = 1;
    event.flags = kWmiKeyGroup | 0x8;   // bit 0 names the key's kind, higher usage bits are the firmware's
    for (unsigned i = 0; i < 6; ++i) event.peer[i] = peer[i];
    CHECK(netKeysMatches(k, event, 1, peer));
    CHECK(!netKeysMatches(k, event, 0, peer));
    event.flags = kWmiKeyPairwise;   // a late pairwise completion of the same index is not this group key's
    CHECK(!netKeysMatches(k, event, 1, peer));
    event.flags = kWmiKeyGroup;
    event.peer[5] = 2;
    CHECK(!netKeysMatches(k, event, 1, peer));
    event.peer[5] = 1;
    event.index = 0;
    CHECK(!netKeysMatches(k, event, 1, peer));
    CHECK(netKeysDone(k, false) == 31 && k.refused == 1 && k.installed == 1);
    // a new association: nothing of the old one waits, the counters stay
    CHECK(netKeysOffer(k, gk, 40));
    netKeysReset(k);
    CHECK(!k.groupWaiting && !k.pairwiseDone && k.group.key[0] == 0 && k.installed == 1);
    CHECK(!netKeysMatches(k, event, 1, peer));
  }
  // An old socket can disappear after the install is sent, then a new socket
  // can offer a key with the same sequence and firmware completion tuple.
  for (bool group : {false, true}) {
    for (bool ok : {false, true}) {
      NetKeys k;
      piano_wifi_8021x_key key = {}, queued = {};
      key.group = group;
      key.index = group ? 1 : 0;
      key.key[0] = 0x11;
      queued.key[0] = 0x22;
      k.pairwiseDone = group;
      CHECK(netKeysOffer(k, key, 0));
      netKeysSent(k, group, 123);
      CHECK(netKeysOffer(k, queued, 1));
      netKeysDiscardClient(k);
      CHECK(!k.pairwiseWaiting && !k.groupWaiting && !k.pairwise.key[0] && !k.group.key[0]);
      CHECK(k.inFlight && k.inFlightAt == 123 && k.pairwiseDone == group);
      CHECK(netKeysOffer(k, key, 0));
      uint32_t seq = 1;
      CHECK(!netKeysNext(k, &seq));
      KeyComplete event;
      event.seen = true;
      event.vdevId = 1;
      event.index = key.index;
      event.flags = group ? kWmiKeyGroup : kWmiKeyPairwise;
      std::memcpy(event.peer, kAp, sizeof event.peer);
      CHECK(netKeysMatches(k, event, 1, kAp));
      bool reply = true;
      CHECK(netKeysDone(k, ok, &reply) == 0 && !reply);
      CHECK(k.installed == unsigned(ok) && k.refused == unsigned(!ok));
      CHECK(!netKeysMatches(k, event, 1, kAp));
      CHECK(netKeysNext(k, &seq) && seq == 0);
      netKeysSent(k, group, 124);
      CHECK(netKeysMatches(k, event, 1, kAp));
      CHECK(netKeysDone(k, true, &reply) == 0 && reply);
    }
  }
  {
    NetKeys k;
    piano_wifi_8021x_key key = {};
    key.key[0] = 0x11;
    CHECK(netKeysOffer(k, key, 42));
    netKeysSent(k, false, 123);
    netKeysDiscardClient(k);
    CHECK(k.inFlight && k.inFlightAt == 123); // worker can still detect an unconfirmed install on teardown
    netKeysReset(k);
    CHECK(!k.inFlight && !k.inFlightOrphaned && !k.pairwiseDone);
  }
  for (unsigned failed = 0; failed < 3; ++failed) {
    NetKeys k;
    piano_wifi_8021x_key pairwise = {}, group = {};
    group.group = 1;
    group.index = 1;
    CHECK(!netKeysReady(k));
    CHECK(netKeysOffer(k, group, 2) && netKeysOffer(k, pairwise, 1));
    CHECK(!netKeysReady(k));
    netKeysSent(k, false, 100);
    CHECK(!netKeysReady(k));
    CHECK(netKeysDone(k, failed != 1) == 1 && !netKeysReady(k));
    if (failed == 1) {
      CHECK(!netKeysNext(k, nullptr));
    } else {
      CHECK(netKeysNext(k, nullptr) == &k.group);
      netKeysSent(k, true, 110);
      CHECK(!netKeysReady(k));
      CHECK(netKeysDone(k, failed != 2) == 2);
      CHECK(netKeysReady(k) == (failed == 0));
    }
    netKeysReset(k);
    CHECK(!netKeysReady(k));
  }
  for (bool groupFirst : {false, true}) {
    NetKeys k;
    piano_wifi_8021x_key pairwise = {}, group = {};
    group.group = 1;
    group.index = 1;
    if (groupFirst) CHECK(netKeysOffer(k, group, 2) && !netKeysNext(k, nullptr));
    CHECK(netKeysOffer(k, pairwise, 1) && netKeysNext(k, nullptr) == &k.pairwise);
    netKeysSent(k, false, 100);
    if (!groupFirst) CHECK(netKeysOffer(k, group, 2));
    CHECK(netKeysDone(k, true) == 1 && !netKeysReady(k));
    CHECK(netKeysNext(k, nullptr) == &k.group);
    netKeysSent(k, true, 110);
    CHECK(netKeysDone(k, true) == 2 && netKeysReady(k));

    // A rotating GTK can go out on the established PTK even after client
    // turnover. Initial readiness can change without altering the open port.
    netKeysDiscardClient(k);
    group.index = 2;
    CHECK(netKeysOffer(k, group, 3) && netKeysNext(k, nullptr) == &k.group);
    netKeysSent(k, true, 120);
    CHECK(k.pairwiseDone && !k.groupDone && !netKeysReady(k));
    CHECK(netKeysDone(k, true) == 3 && netKeysReady(k));

    CHECK(netKeysOffer(k, pairwise, 4));
    netKeysSent(k, false, 130);
    CHECK(netKeysDone(k, true) == 4 && !netKeysReady(k) && !k.groupDone);
  }
  if (failures) {
    std::printf("net_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("net_host: 5 key client turnover and 5 authorization/rekey scenarios passed\n");
  std::printf("net_host: all checks passed\n");
  return 0;
}
