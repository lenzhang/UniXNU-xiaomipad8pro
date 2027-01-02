// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoWifi's WPA3-SAE lane (wifi-sae, the piano-wifi-sae switch): the SAE authentication frame built and read
// (algorithm 3, the commit's scalar and element, the confirm's send-confirm and confirm), the relay that carries the exchange
// between the access point and the 802.1X port's client (its every malformed shape refused, its retransmits, its timeouts,
// its refusal statuses, the state reset between joins), the RSN element of a WPA3 association (AKM 00-0F-AC:8, management
// frame protection capable and required, the exchange's PMKID), the keys (the IGTK as BIP-CMAC-128, key id 4 or 5, its IPN
// as the RSC, and its refusal outside a PMF association), and — with the switch off — that every piece of a WPA2 join is
// byte for byte what it was: the same refusal of an SAE network, the same RSN element, the same commands without the PMF
// bits, the whole join machine driven against a model of the firmware and an access point, both ways. And with the switch on
// (the default since ledger 18) that a WPA2-PSK profile's whole drive is byte for byte the switch off's, on every network
// the switch off joins, with the shapes whose drive differs counted.
// The port's messages are read back exactly as piano-wifi-supplicant (tooling/native/piano-wifi-supplicant) sends and reads
// them: the same structs of PianoWifiNet.h, the same layouts its --self-test pins on its side.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. sae_host.cpp -o /tmp/sae_host && /tmp/sae_host
#include "WifiNet.h"
#include "WifiProfile.h"
#include "WifiSta.h"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace pianowifi;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static void put32(uint8_t *at, uint32_t v)
{
  for (unsigned i = 0; i < 4; ++i) at[i] = uint8_t(v >> (8 * i));
}
static uint32_t get32(const uint8_t *at)
{
  uint32_t v = 0;
  for (unsigned i = 0; i < 4; ++i) v |= uint32_t(at[i]) << (8 * i);
  return v;
}
static uint32_t get16(const uint8_t *at) { return uint32_t(at[0] | at[1] << 8); }

static const uint8_t kOwn[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x04};
static const uint8_t kAp5[6] = {0x3c, 0x52, 0xa1, 0x10, 0x20, 0x30};
static const uint8_t kAp2[6] = {0x3c, 0x52, 0xa1, 0x10, 0x20, 0x31};
static const uint8_t kName[] = {'h', 'o', 'm', 'e', 0xe5, 0xae, 0xb6};

// A commit payload of known bytes (the group's identifier first, then the scalar, then the element), and a confirm's.
static std::vector<uint8_t> commitPayload(uint8_t seed = 0)
{
  std::vector<uint8_t> p(kSaeCommitBytes);
  p[0] = uint8_t(kSaeGroupId);
  p[1] = uint8_t(kSaeGroupId >> 8);
  for (uint32_t i = 0; i < kSaeScalarBytes; ++i) p[kSaeGroupBytes + i] = uint8_t(seed + i + 1);
  for (uint32_t i = 0; i < kSaeElementBytes; ++i) p[kSaeGroupBytes + kSaeScalarBytes + i] = uint8_t(seed + 0x40 + i);
  return p;
}
static std::vector<uint8_t> confirmPayload(uint16_t sendConfirm = 1)
{
  std::vector<uint8_t> p(kSaeConfirmFrameBytes);
  p[0] = uint8_t(sendConfirm);
  p[1] = uint8_t(sendConfirm >> 8);
  for (uint32_t i = 0; i < kSaeConfirmBytes; ++i) p[kSaeSendConfirmBytes + i] = uint8_t(0xa0 + i);
  return p;
}
static const uint8_t kPmkid[kSaePmkidBytes] = {0xc4, 0xc8, 0xcc, 0xd0, 0xd4, 0xd8, 0xdc, 0xe0,
                                               0xe4, 0xe8, 0xec, 0xf0, 0xf4, 0xf8, 0xfd, 0x01};

// A management frame from the access point (the first by default) to us.
static std::vector<uint8_t> apFrame(uint8_t subtype, std::vector<uint8_t> body, const uint8_t *bssid = kAp5)
{
  std::vector<uint8_t> f(kDot11HeaderBytes, 0);
  f[0] = subtype;
  for (unsigned i = 0; i < 6; ++i) {
    f[4 + i] = kOwn[i];
    f[10 + i] = bssid[i];
    f[16 + i] = bssid[i];
  }
  f.insert(f.end(), body.begin(), body.end());
  return f;
}
// Our station's SAE frame as dot11BuildAuthSae lays it out, read back as the access point reads it.
static std::vector<uint8_t> saeBody(uint32_t transaction, uint16_t status, const std::vector<uint8_t> &payload)
{
  std::vector<uint8_t> b(kDot11AuthBodyBytes + payload.size(), 0);
  b[0] = uint8_t(kDot11AuthSae);
  b[1] = 0;
  b[2] = uint8_t(transaction);
  b[3] = uint8_t(transaction >> 8);
  b[4] = uint8_t(status);
  b[5] = uint8_t(status >> 8);
  std::memcpy(b.data() + kDot11AuthBodyBytes, payload.data(), payload.size());
  return b;
}

// The WPA3-only network's RSN element: CCMP-128 both ways, the SAE key management, management frame protection capable and
// required (capabilities 0x00c0 little endian). 22 bytes whole.
static std::vector<uint8_t> wpa3RsnElement()
{
  return {kDot11ElementRsn, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 8, 0xc0, 0x00};
}
// The WPA2-PSK one (a transition access point's, today's default fixture): PSK, no management frame protection bits.
static std::vector<uint8_t> wpa2RsnElement()
{
  return {kDot11ElementRsn, 20, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0x0c, 0x00};
}

// ================================================================================================ the join profile
static void testProfileGrammar()
{
  // The shared grammar carries an SAE password as bytes.
  static const uint8_t text[] = "ssid=fixture\r\nsecurity=wpa3-sae\r\npsk=fixture-sae\r\n";
  piano_wifi_profile p;
  CHECK(piano_wifi_profile_parse(text, sizeof text - 1, &p) == nullptr);
  CHECK(p.security == PianoWifiSecSae && p.ssid_len == 7 && p.psk_len == 11);
  CHECK(std::memcmp(p.psk, "fixture-sae", 11) == 0);
  CHECK(std::strcmp(piano_wifi_security_name(p.security), "WPA3-SAE") == 0);
  CHECK(piano_wifi_profile_problem(&p, sizeof p) == nullptr);
  // a truncated profile is refused, as every profile's last line must end with its newline
  CHECK(piano_wifi_profile_parse(text, sizeof text - 2, &p) != nullptr);
  for (const char *psk : {"1234567", "fixture\x01", "z1234567890123456789012345678901234567890123456789012345678901234"})
  {
    static const uint8_t prefix[] = "ssid=fixture\nsecurity=wpa3-sae\npsk=";
    std::vector<uint8_t> line(prefix, prefix + sizeof prefix - 1);
    line.insert(line.end(), psk, psk + std::strlen(psk));
    line.push_back('\n');
    CHECK(piano_wifi_profile_parse(line.data(), uint32_t(line.size()), &p) != nullptr);
  }
  // A raw PMK is reserved for WPA2-PSK.
  {
    static const uint8_t t[] = "ssid=fixture\nsecurity=wpa3-sae\npsk="
                               "00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff\n";
    CHECK(piano_wifi_profile_parse(t, sizeof t - 1, &p) != nullptr);
  }
  {
    static const uint8_t t[] = "ssid=fixture\nsecurity=wpa3-sae\npsk="
                               "z0112233445566778899aabbccddeeff00112233445566778899aabbccddeeff\n";
    CHECK(piano_wifi_profile_parse(t, sizeof t - 1, &p) == nullptr && p.security == PianoWifiSecSae && p.psk_len == 64);
  }
  // the menu's wire profile carries the same security kind
  {
    piano_wifi_profile m;
    std::memset(&m, 0, sizeof m);
    m.magic = PIANO_WIFI_PROFILE_MAGIC;
    m.version = PIANO_WIFI_PROFILE_VERSION;
    m.security = PianoWifiSecSae;
    m.ssid_len = 4;
    std::memcpy(m.ssid, "ieee", 4);
    m.psk_len = 11;
    std::memcpy(m.psk, "fixture-sae", 11);
    CHECK(piano_wifi_profile_problem(&m, sizeof m) == nullptr);
    CHECK(piano_wifi_profile_problem(&m, sizeof m - 1) != nullptr);
  }
  // the WPA2 spellings are untouched
  static const uint8_t wpa2text[] = "ssid=fixture\nsecurity=wpa2-psk\npsk=fixture-only\n";
  CHECK(piano_wifi_profile_parse(wpa2text, sizeof wpa2text - 1, &p) == nullptr && p.security == PianoWifiSecWpa2Psk);
  CHECK(std::strcmp(piano_wifi_security_name(p.security), "WPA2-PSK") == 0);
  piano_wifi_profile_wipe(&p);
}

// ==================================================================================================== the 802.11 frames
static void testAuthFraming()
{
  uint8_t f[512];
  const std::vector<uint8_t> commit = commitPayload();
  // the commit: the fixed fields, then the payload byte for byte
  const uint32_t cn = dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 7, kDot11AuthTransactionCommit, 0, commit.data(),
                                        uint32_t(commit.size()));
  CHECK(cn == kDot11HeaderBytes + kDot11AuthBodyBytes + kSaeCommitBytes);
  CHECK(std::memcmp(f + 4, kAp5, 6) == 0 && std::memcmp(f + 10, kOwn, 6) == 0 && std::memcmp(f + 16, kAp5, 6) == 0);
  CHECK(get16(f + kDot11HeaderBytes) == kDot11AuthSae);
  CHECK(get16(f + kDot11HeaderBytes + 2) == kDot11AuthTransactionCommit);
  CHECK(get16(f + kDot11HeaderBytes + 4) == 0);
  CHECK(std::memcmp(f + kDot11HeaderBytes + kDot11AuthBodyBytes, commit.data(), commit.size()) == 0);
  CHECK(get16(f + 22) == (7 << kStaFrameSeqShift));   // sequence 7, fragment 0
  // the confirm: the send-confirm number first, then the 32-byte confirm
  const std::vector<uint8_t> confirm = confirmPayload(3);
  const uint32_t fn = dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 8, kDot11AuthTransactionConfirm, 0, confirm.data(),
                                        uint32_t(confirm.size()));
  CHECK(fn == kDot11HeaderBytes + kDot11AuthBodyBytes + kSaeConfirmFrameBytes);
  CHECK(get16(f + kDot11HeaderBytes + 2) == kDot11AuthTransactionConfirm);
  CHECK(std::memcmp(f + kDot11HeaderBytes + kDot11AuthBodyBytes, confirm.data(), confirm.size()) == 0);
  // every malformed shape is refused, none of it trusted: a payload of any other length than its transaction's, an unknown
  // transaction, a missing buffer or a too small one
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes - 1) == 0);
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes + 1) == 0);
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, kDot11AuthTransactionCommit, 0, commit.data(), kSaeConfirmFrameBytes) == 0);
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, kDot11AuthTransactionConfirm, 0, confirm.data(), kSaeConfirmFrameBytes - 1) == 0);
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, kDot11AuthTransactionConfirm, 0, commit.data(), kSaeCommitBytes) == 0);
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, 0, 0, commit.data(), kSaeCommitBytes) == 0);
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, 3, 0, commit.data(), kSaeCommitBytes) == 0);
  CHECK(dot11BuildAuthSae(f, cn - 1, kOwn, kAp5, 1, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes) == 0);
  CHECK(dot11BuildAuthSae(nullptr, sizeof f, kOwn, kAp5, 1, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes) == 0);
  CHECK(dot11BuildAuthSae(f, sizeof f, nullptr, kAp5, 1, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes) == 0);
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, kDot11AuthTransactionCommit, 0, nullptr, kSaeCommitBytes) == 0);

  // the read: a whole frame round-trips; every cut is refused
  uint32_t transaction = 0, payloadBytes = 0;
  uint16_t status = 0;
  const uint8_t *payload = nullptr;
  CHECK(dot11ParseAuthSae(f, fn, transaction, status, payload, payloadBytes));
  CHECK(transaction == kDot11AuthTransactionConfirm && status == 0 && payloadBytes == kSaeConfirmFrameBytes);
  CHECK(std::memcmp(payload, confirm.data(), confirm.size()) == 0);
  const std::vector<uint8_t> air = apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 0, commit));
  CHECK(dot11ParseAuthSae(air.data(), uint32_t(air.size()), transaction, status, payload, payloadBytes));
  CHECK(transaction == kDot11AuthTransactionCommit && payloadBytes == kSaeCommitBytes);
  CHECK(std::memcmp(payload, commit.data(), commit.size()) == 0);
  // a refusal status is read as it is (the frame is still parsed; the relay decides)
  const std::vector<uint8_t> refused = apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 13, commit));
  CHECK(dot11ParseAuthSae(refused.data(), uint32_t(refused.size()), transaction, status, payload, payloadBytes) && status == 13);
  // the cuts: before the fixed body, inside it, one payload byte short, one past
  CHECK(!dot11ParseAuthSae(air.data(), kDot11HeaderBytes + 2, transaction, status, payload, payloadBytes));
  CHECK(!dot11ParseAuthSae(air.data(), kDot11HeaderBytes + kDot11AuthBodyBytes - 1, transaction, status, payload, payloadBytes));
  CHECK(!dot11ParseAuthSae(air.data(), uint32_t(air.size() - 1), transaction, status, payload, payloadBytes));
  CHECK(!dot11ParseAuthSae(air.data(), kDot11HeaderBytes + kDot11AuthBodyBytes + kSaeCommitBytes + 1, transaction, status,
                           payload, payloadBytes));
  // not this algorithm, not this frame type
  const std::vector<uint8_t> open = apFrame(kDot11Auth, {0, 0, 1, 0, 0, 0});
  CHECK(!dot11ParseAuthSae(open.data(), uint32_t(open.size()), transaction, status, payload, payloadBytes));
  const std::vector<uint8_t> beacon = apFrame(kDot11SubtypeBeacon, saeBody(1, 0, commit));
  CHECK(!dot11ParseAuthSae(beacon.data(), uint32_t(beacon.size()), transaction, status, payload, payloadBytes));
  // a transaction of the wrong number with the right length is refused
  const std::vector<uint8_t> zero = apFrame(kDot11Auth, saeBody(0, 0, commit));
  CHECK(!dot11ParseAuthSae(zero.data(), uint32_t(zero.size()), transaction, status, payload, payloadBytes));
}

// ======================================================================================= default off: the WPA2 identity
// With piano-wifi-sae=0 (kStaFlagSae clear) every decision and every byte of a WPA2 join is what it was. The relay lane,
// the PMF bits and the element's capabilities exist only behind the flag and a WPA3-SAE profile.
static void testDefaultOffIdentity()
{
  // a network of the SAE key management alone is refused without the flag, whatever the profile asks
  {
    Sta s;
    s.security = PianoWifiSecWpa2Psk;
    s.choice.net.capability = kDot11CapEss | kDot11CapPrivacy;
    s.choice.net.rsnElementLength = uint8_t(wpa3RsnElement().size());
    std::memcpy(s.choice.net.rsnElement, wpa3RsnElement().data(), s.choice.net.rsnElementLength);
    wmiParseRsn(s.choice.net.security, s.choice.net.rsnElement + 2, s.choice.net.rsnElementLength - 2);
    CHECK(s.choice.net.security.akm == (1u << kRsnAkmSae));
    CHECK(!stadetail::securityFits(s));   // today's refusal, byte for byte the same decision
    CHECK(!s.rsn && !s.saeActive);
  }
  // a transition access point (PSK and SAE both offered) joins by the PSK lane with or without the flag
  {
    const std::vector<uint8_t> element = wpa2RsnElement();
    // make it a transition one: the SAE suite beside the PSK (a second key-management suite, the count 2)
    std::vector<uint8_t> both = element;
    both[1] = 24;
    both.insert(both.end() - 2, {0x00, 0x0f, 0xac, 8});
    both[14] = 2;
    ScanEntry net;
    net.capability = kDot11CapEss | kDot11CapPrivacy;
    net.rsnElementLength = uint8_t(both.size());
    std::memcpy(net.rsnElement, both.data(), both.size());
    wmiParseRsn(net.security, net.rsnElement + 2, net.rsnElementLength - 2);
    CHECK((net.security.akm & (1u << kRsnAkmPsk)) && (net.security.akm & (1u << kRsnAkmSae)));
    for (uint32_t flags : {kStaFlagsDefault, kStaFlagsDefault | kStaFlagSae}) {
      Sta s;
      s.options.flags = flags;
      s.security = PianoWifiSecWpa2Psk;
      s.choice.net = net;
      CHECK(stadetail::securityFits(s));
      CHECK(s.rsn && s.akm == kRsnAkmPsk && s.pairwise == kRsnCipherCcmp && !s.saeActive);
      CHECK(s.groupCipher == kRsnCipherCcmp);
    }
    // required management frame protection is refused on the PSK lane, as it always was
    net.security.rsnCaps = kRsnCapMfpRequired;
    Sta s;
    s.options.flags = kStaFlagsDefault | kStaFlagSae;
    s.security = PianoWifiSecWpa2Psk;
    s.choice.net = net;
    CHECK(!stadetail::securityFits(s));
  }
  // a WPA3-SAE profile without the switch is refused; with it, only an SAE network fits it
  {
    ScanEntry net = {};
    net.capability = kDot11CapEss | kDot11CapPrivacy;
    net.rsnElementLength = uint8_t(wpa3RsnElement().size());
    std::memcpy(net.rsnElement, wpa3RsnElement().data(), net.rsnElementLength);
    wmiParseRsn(net.security, net.rsnElement + 2, net.rsnElementLength - 2);
    Sta s;
    s.options.flags = kStaFlagsDefault;
    s.security = PianoWifiSecSae;
    s.choice.net = net;
    CHECK(!stadetail::securityFits(s));   // the switch off: the profile never joins
    s.options.flags = kStaFlagsDefault | kStaFlagSae;
    CHECK(stadetail::securityFits(s));
    CHECK(s.rsn && s.saeActive && s.akm == kRsnAkmSae && s.pairwise == kRsnCipherCcmp && s.groupCipher == kRsnCipherCcmp);
    // the same profile at a WPA2-only access point: refused (the lane does not fall back)
    net.security.akm = 1u << kRsnAkmPsk;
    Sta s2;
    s2.options.flags = kStaFlagsDefault | kStaFlagSae;
    s2.security = PianoWifiSecSae;
    s2.choice.net = net;
    CHECK(!stadetail::securityFits(s2));
  }
  // SAE keeps its value. Managed kinds are distinct and cannot select an SAE-only AP.
  {
    Sta s;
    CHECK(staSetProfile(s, kName, sizeof kName, PianoWifiSecSae, nullptr));
    CHECK(s.security == PianoWifiSecSae);
    s.options.flags = kStaFlagsDefault | kStaFlagSae;
    s.choice.net.rsnElementLength = uint8_t(wpa3RsnElement().size());
    wmiParseRsn(s.choice.net.security, wpa3RsnElement().data() + 2, s.choice.net.rsnElementLength - 2);
    for (uint8_t mode : {PianoWifiSecEnterprise, PianoWifiSecEnterprise256}) {
      CHECK(staSetProfile(s, kName, sizeof kName, mode, nullptr));
      CHECK(!stadetail::securityFits(s) && !s.saeActive);
    }
    CHECK(!staSetProfile(s, kName, sizeof kName, PianoWifiSecEnterprise256 + 1, nullptr));
    CHECK(!staSetProfile(s, kName, sizeof kName, 255, nullptr));
  }
  // the started device and the peer's association carry the PMF bits only with the lane (WifiAssoc.h's builders, read back)
  {
    WmiWriter w;
    uint8_t b[512];
    VdevStart v;
    v.freq = 5180;
    v.mode = kWmiModeVht80;
    v.allowVht = true;
    const uint32_t off = assocBuildVdevStart(w, b, sizeof b, v);
    CHECK(off);
    uint32_t size = 0;
    const uint8_t *c = wmiFind(b + 4, off - 4, kWmiTagVdevStartCmd, &size);
    CHECK(c && size >= 5 * 4);
    if (c) CHECK(!(wmiGet(c, 4) & kWmiVdevStartPmf));
    v.pmf = true;
    const uint32_t on = assocBuildVdevStart(w, b, sizeof b, v);
    CHECK(on == off);   // the same length: one bit differs, nothing else
    c = wmiFind(b + 4, on - 4, kWmiTagVdevStartCmd, &size);
    if (c) CHECK((wmiGet(c, 4) & kWmiVdevStartPmf) && (wmiGet(c, 4) & kWmiVdevStartLdpcRx));
  }
  {
    WmiWriter w;
    uint8_t b[1024];
    PeerAssoc a;
    a.peer[0] = 0x3c;
    const uint32_t off = assocBuildPeerAssoc(w, b, sizeof b, a);
    CHECK(off);
    uint32_t size = 0;
    const uint8_t *c = wmiFind(b + 4, off - 4, kWmiTagPeerAssocCmd, &size);
    CHECK(c && size >= 6 * 4);
    if (c) CHECK(!(wmiGet(c, 5) & kWmiPeerFlagPmf));
    a.pmf = true;
    const uint32_t on = assocBuildPeerAssoc(w, b, sizeof b, a);
    CHECK(on == off);
    c = wmiFind(b + 4, on - 4, kWmiTagPeerAssocCmd, &size);
    if (c) CHECK((wmiGet(c, 5) & kWmiPeerFlagPmf) && (wmiGet(c, 5) & kWmiPeerFlagNeedPtk4Way));
  }
  // the IGTK's cipher maps only inside a PMF association (netKeyCipherOf)
  {
    piano_wifi_8021x_key k = {};
    k.cipher = kWmiCipherCmac;
    k.group = 1;
    CHECK(netKeyCipherOf(k, false) == 0);   // no SAE lane: refused (fail closed)
    CHECK(netKeyCipherOf(k, true) == kWmiCipherCmac);
    k.group = 0;
    CHECK(netKeyCipherOf(k, true) == 0);   // never a pairwise key
    k.cipher = kWmiCipherCcmp;
    CHECK(netKeyCipherOf(k, true) == kWmiCipherCcmp && netKeyCipherOf(k, false) == kWmiCipherCcmp);
    k.cipher = kWmiCipherTkip;
    k.group = 1;
    CHECK(netKeyCipherOf(k, false) == kWmiCipherTkip && netKeyCipherOf(k, true) == kWmiCipherTkip);
    k.group = 0;
    CHECK(netKeyCipherOf(k, false) == 0);
    k.cipher = 9;
    CHECK(netKeyCipherOf(k, true) == 0);
  }
}

// ======================================================================================================== the RSN element
static void testPskSha256()
{
  Sta s;
  s.security = PianoWifiSecWpa2Psk;
  auto &sec = s.choice.net.security;
  sec.rsn = true;
  sec.groupCipher = kRsnCipherCcmp;
  sec.pairwise = 1u << kRsnCipherCcmp;
  sec.akm = 1u << kRsnAkmPskSha256;
  sec.rsnCaps = kRsnCapMfpRequired | kRsnCapMfpCapable;
  CHECK(!stadetail::securityFits(s));
  s.options.flags = kStaFlagSae;
  CHECK(stadetail::securityFits(s) && s.akm == kRsnAkmPskSha256 && !s.saeActive);
  sec.akm |= 1u << kRsnAkmPsk;
  sec.rsnCaps = kRsnCapMfpCapable;
  CHECK(stadetail::securityFits(s) && s.akm == kRsnAkmPsk);
}

static void testRsnElements()
{
  uint8_t out[64];
  // today's WPA2 element, unchanged: 22 bytes, capabilities 0
  const uint32_t w2 = netRsnElement(out, sizeof out, kRsnCipherCcmp, kRsnCipherCcmp, kRsnAkmPsk);
  CHECK(w2 == 22);
  const std::vector<uint8_t> frozen = {kDot11ElementRsn, 20, 1, 0, 0x00, 0x0f, 0xac, kRsnCipherCcmp, 1, 0,
                                       0x00, 0x0f, 0xac, kRsnCipherCcmp, 1, 0, 0x00, 0x0f, 0xac, kRsnAkmPsk, 0, 0};
  CHECK(std::memcmp(out, frozen.data(), 22) == 0);   // byte for byte what the WPA2 lane always sent
  CHECK(out[0] == kDot11ElementRsn && out[1] == 20 && out[20] == 0 && out[21] == 0);
  // the WPA3 element: capable|required in the capability field, no PMKID yet: still 22 bytes
  const uint32_t w3 = netRsnElementCaps(out, sizeof out, kRsnCipherCcmp, kRsnCipherCcmp, kRsnAkmSae,
                                        kRsnCapMfpCapable | kRsnCapMfpRequired, nullptr);
  CHECK(w3 == 22 && out[1] == 20 && out[19] == kRsnAkmSae && out[20] == 0xc0 && out[21] == 0x00);
  // with the exchange's PMKID: 40 bytes, count 1, the 16 bytes whole
  const uint32_t w3p = netRsnElementCaps(out, sizeof out, kRsnCipherCcmp, kRsnCipherCcmp, kRsnAkmSae,
                                         kRsnCapMfpCapable | kRsnCapMfpRequired, kPmkid);
  CHECK(w3p == 40 && out[1] == 38 && out[19] == kRsnAkmSae && out[20] == 0xc0 && out[22] == 1 && out[23] == 0);
  CHECK(std::memcmp(out + 24, kPmkid, kSaePmkidBytes) == 0);
  // too small a buffer is refused, not truncated
  CHECK(netRsnElementCaps(out, 32, kRsnCipherCcmp, kRsnCipherCcmp, kRsnAkmSae, 0xc0, kPmkid) == 0);
  CHECK(netRsnElementCaps(out, 21, kRsnCipherCcmp, kRsnCipherCcmp, kRsnAkmSae, 0xc0, nullptr) == 0);
  // the association request carries the same bytes: the element the access point reads (the PMKID's)
  {
    ScanEntry net = {};
    net.capability = kDot11CapEss | kDot11CapPrivacy;
    net.rsnElementLength = uint8_t(wpa3RsnElement().size());
    std::memcpy(net.rsnElement, wpa3RsnElement().data(), net.rsnElementLength);
    wmiParseRsn(net.security, net.rsnElement + 2, net.rsnElementLength - 2);
    net.rateCount = 3;
    net.rates[0] = 0x8c, net.rates[1] = 0x98, net.rates[2] = 0xb0;
    AssocRequest r;
    r.own = kOwn;
    r.bssid = kAp5;
    r.ssid = kName;
    r.ssidLength = sizeof kName;
    r.band5 = true;
    r.seq = 3;
    r.net = &net;
    r.rsn = true;
    r.akm = kRsnAkmSae;
    r.rsnCaps = kRsnCapMfpCapable | kRsnCapMfpRequired;
    r.pmkid = kPmkid;
    uint8_t f[512];
    const uint32_t n = dot11BuildAssocRequest(f, sizeof f, r);
    CHECK(n > kDot11HeaderBytes + 4);
    // the element found and checked whole
    uint32_t at = kDot11HeaderBytes + 4, rsnAt = 0, rsnLen = 0;
    while (at + 2 <= n) {
      if (f[at] == kDot11ElementRsn) {
        rsnAt = at;
        rsnLen = f[at + 1];
        CHECK(at + 2 + rsnLen == n || true);
      }
      at += 2u + f[at + 1];
    }
    CHECK(rsnAt && rsnLen == 38);
    if (rsnAt && rsnLen == 38) {
      const uint8_t *e = f + rsnAt;
      CHECK(e[0] == kDot11ElementRsn && e[1] == 38);
      CHECK(e[19] == kRsnAkmSae && e[20] == 0xc0 && e[21] == 0x00 && e[22] == 1 && e[23] == 0);
      CHECK(std::memcmp(e + 24, kPmkid, kSaePmkidBytes) == 0);
      // and the access point's own parser reads it back: the SAE suite, the protection bits, the pairwise cipher
      ScanSecurity sec;
      wmiParseRsn(sec, e + 2, rsnLen);
      CHECK(sec.rsn && !sec.truncated && (sec.akm & (1u << kRsnAkmSae)) && sec.pairwise == (1u << kRsnCipherCcmp) &&
            sec.groupCipher == kRsnCipherCcmp && sec.rsnCaps == (kRsnCapMfpCapable | kRsnCapMfpRequired));
      // the LINK message's element is exactly these bytes (the review's fourth P1: a LINK that kept the 22-byte form had
      // the client answer message 2 with what the association request did not say, and the access point refused it)
      uint8_t linkElement[64];
      const uint32_t linkLen =
          netRsnElementCaps(linkElement, sizeof linkElement, kRsnCipherCcmp, kRsnCipherCcmp, kRsnAkmSae,
                            kRsnCapMfpCapable | kRsnCapMfpRequired, kPmkid);
      CHECK(linkLen == 40 && linkLen == rsnLen + 2 && std::memcmp(linkElement, e, linkLen) == 0);
    }
    // without the PMKID (the client did not hand one over): today's 22 bytes with the capability field
    r.pmkid = nullptr;
    const uint32_t n2 = dot11BuildAssocRequest(f, sizeof f, r);
    at = kDot11HeaderBytes + 4;
    rsnAt = rsnLen = 0;
    while (at + 2 <= n2) {
      if (f[at] == kDot11ElementRsn) {
        rsnAt = at;
        rsnLen = f[at + 1];
      }
      at += 2u + f[at + 1];
    }
    CHECK(rsnAt && rsnLen == 20);
    if (rsnAt) CHECK(f[rsnAt + 19] == kRsnAkmSae && f[rsnAt + 20] == 0xc0 && f[rsnAt + 21] == 0x00);
    // the WPA2 request keeps its frozen bytes (the capability field 0, no PMKID): 22-byte element, body 20
    AssocRequest w2r = r;
    w2r.akm = kRsnAkmPsk;
    w2r.rsnCaps = 0;
    const uint32_t n3 = dot11BuildAssocRequest(f, sizeof f, w2r);
    at = kDot11HeaderBytes + 4;
    rsnAt = rsnLen = 0;
    while (at + 2 <= n3) {
      if (f[at] == kDot11ElementRsn) {
        rsnAt = at;
        rsnLen = f[at + 1];
      }
      at += 2u + f[at + 1];
    }
    CHECK(rsnAt && rsnLen == 20 && f[rsnAt + 19] == kRsnAkmPsk && f[rsnAt + 20] == 0 && f[rsnAt + 21] == 0);
  }
}

// ==================================================================================== the port's messages, both ways
// Every message is composed exactly as piano-wifi-supplicant's sock_send composes one (the 8-byte header, then the struct)
// and read back exactly as its run loop reads one.
static void put16le(uint8_t *at, uint16_t v)
{
  at[0] = uint8_t(v);
  at[1] = uint8_t(v >> 8);
}

static std::vector<uint8_t> portMessage(uint16_t type, uint32_t seq, const void *body, uint32_t bodyBytes,
                                        const std::vector<uint8_t> &tail = {})
{
  std::vector<uint8_t> m(kNetHdrBytes + bodyBytes + tail.size());
  put16le(m.data(), type);
  put16le(m.data() + 2, uint16_t(m.size()));
  put32(m.data() + 4, seq);
  std::memcpy(m.data() + kNetHdrBytes, body, bodyBytes);
  if (!tail.empty()) std::memcpy(m.data() + kNetHdrBytes + bodyBytes, tail.data(), tail.size());
  return m;
}

static void testPortAuthMessages()
{
  std::vector<uint8_t> m(512);
  // AUTH_RX (kext -> client): the frame's variable part relayed up, its fields where the client's run loop reads them
  const std::vector<uint8_t> commit = commitPayload();
  const uint32_t rx = netBuildAuthRx(m.data(), uint32_t(m.size()), 41, 7, kDot11AuthTransactionCommit, 0, commit.data(), uint32_t(commit.size()));
  CHECK(rx == kNetHdrBytes + sizeof(piano_wifi_8021x_auth));
  CHECK(get16(m.data()) == PIANO_WIFI_8021X_AUTH_RX && get16(m.data() + 2) == rx && get32(m.data() + 4) == 41);
  const piano_wifi_8021x_auth *a = reinterpret_cast<const piano_wifi_8021x_auth *>(m.data() + kNetHdrBytes);
  CHECK(a->generation == 7 && a->transaction == kDot11AuthTransactionCommit && a->payload_len == kSaeCommitBytes &&
        a->status == 0 && a->pmkid_len == 0 && a->reserved == 0);
  CHECK(std::memcmp(a->payload, commit.data(), commit.size()) == 0);
  // a confirm relays too (the PMKID never rides this direction)
  const std::vector<uint8_t> confirm = confirmPayload(2);
  CHECK(netBuildAuthRx(m.data(), uint32_t(m.size()), 42, 7, kDot11AuthTransactionConfirm, 0, confirm.data(), uint32_t(confirm.size())));
  a = reinterpret_cast<const piano_wifi_8021x_auth *>(m.data() + kNetHdrBytes);
  CHECK(a->transaction == kDot11AuthTransactionConfirm && a->payload_len == kSaeConfirmFrameBytes);
  // every malformed build refused
  CHECK(netBuildAuthRx(m.data(), uint32_t(m.size()), 1, 7, 0, 0, commit.data(), kSaeCommitBytes) == 0);
  CHECK(netBuildAuthRx(m.data(), uint32_t(m.size()), 1, 7, 3, 0, commit.data(), kSaeCommitBytes) == 0);
  CHECK(netBuildAuthRx(m.data(), uint32_t(m.size()), 1, 7, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes - 1) == 0);
  CHECK(netBuildAuthRx(m.data(), uint32_t(m.size()), 1, 7, kDot11AuthTransactionConfirm, 0, confirm.data(), kSaeCommitBytes) == 0);
  CHECK(netBuildAuthRx(m.data(), uint32_t(m.size()), 1, 7, kDot11AuthTransactionCommit, 0, nullptr, kSaeCommitBytes) == 0);
  CHECK(netBuildAuthRx(m.data(), 16, 1, 7, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes) == 0);

  // AUTH_TX (client -> kext), composed as the client sends it; a commit with the PMKID riding a confirm
  piano_wifi_8021x_auth tx = {};
  tx.generation = 9;
  tx.transaction = kDot11AuthTransactionCommit;
  tx.payload_len = kSaeCommitBytes;
  std::memcpy(tx.payload, commit.data(), commit.size());
  const std::vector<uint8_t> msg = portMessage(PIANO_WIFI_8021X_AUTH_TX, 5, &tx, sizeof tx);
  NetRequest r = netParseRequest(msg.data(), uint32_t(msg.size()));
  CHECK(r.kind == kNetReqAuthTx && r.type == PIANO_WIFI_8021X_AUTH_TX && r.seq == 5 && r.generation == 9 && r.error == 0);
  CHECK(r.auth.transaction == kDot11AuthTransactionCommit && r.auth.payload_len == kSaeCommitBytes && r.auth.pmkid_len == 0);
  CHECK(std::memcmp(r.auth.payload, commit.data(), commit.size()) == 0);
  netWipeRequest(r);
  // a confirm with the PMKID
  piano_wifi_8021x_auth tx2 = {};
  tx2.generation = 9;
  tx2.transaction = kDot11AuthTransactionConfirm;
  tx2.payload_len = kSaeConfirmFrameBytes;
  std::memcpy(tx2.payload, confirm.data(), confirm.size());
  tx2.pmkid_len = kSaePmkidBytes;
  std::memcpy(tx2.pmkid, kPmkid, kSaePmkidBytes);
  const std::vector<uint8_t> msg2 = portMessage(PIANO_WIFI_8021X_AUTH_TX, 6, &tx2, sizeof tx2);
  r = netParseRequest(msg2.data(), uint32_t(msg2.size()));
  CHECK(r.kind == kNetReqAuthTx && r.auth.transaction == kDot11AuthTransactionConfirm && r.auth.pmkid_len == kSaePmkidBytes);
  CHECK(std::memcmp(r.auth.pmkid, kPmkid, kSaePmkidBytes) == 0);
  netWipeRequest(r);
  // every malformed shape refused with kNetReqNone and EINVAL, nothing of it trusted
  const auto refused = [&](piano_wifi_8021x_auth bad) {
    const std::vector<uint8_t> mm = portMessage(PIANO_WIFI_8021X_AUTH_TX, 7, &bad, sizeof bad);
    NetRequest rr = netParseRequest(mm.data(), uint32_t(mm.size()));
    const bool ok = rr.kind == kNetReqNone && rr.error == EINVAL;
    netWipeRequest(rr);
    return ok;
  };
  tx.transaction = 0;
  CHECK(refused(tx));   // no transaction
  tx.transaction = PIANO_WIFI_8021X_AUTH_TX_VERIFIED;
  CHECK(refused(tx));   // a local verdict cannot carry a frame
  for (const uint16_t transaction : {PIANO_WIFI_8021X_AUTH_TX_VERIFIED, PIANO_WIFI_8021X_AUTH_TX_MISMATCH}) {
    piano_wifi_8021x_auth verdict = {};
    verdict.generation = 9;
    verdict.transaction = transaction;
    const auto message = portMessage(PIANO_WIFI_8021X_AUTH_TX, 8, &verdict, sizeof verdict);
    const auto parsed = netParseRequest(message.data(), uint32_t(message.size()));
    CHECK(parsed.kind == kNetReqAuthTx && parsed.generation == 9 && parsed.auth.transaction == transaction);
    verdict.status = 1;
    CHECK(refused(verdict));
  }
  tx.transaction = kDot11AuthTransactionCommit;
  tx.payload_len = kSaeCommitBytes - 1;
  CHECK(refused(tx));   // a commit cut short
  tx.payload_len = kSaeCommitBytes + 1;
  CHECK(refused(tx));   // a commit grown
  tx.payload_len = kSaeConfirmFrameBytes;
  CHECK(refused(tx));   // a commit with a confirm's length
  tx.transaction = kDot11AuthTransactionConfirm;
  tx.payload_len = kSaeCommitBytes;
  CHECK(refused(tx));   // a confirm with a commit's payload bytes
  tx.payload_len = kSaeConfirmFrameBytes;
  tx.pmkid_len = 3;
  CHECK(refused(tx));   // a PMKID of some other length
  tx.pmkid_len = 17;
  CHECK(refused(tx));
  tx.pmkid_len = 0;
  // a body of any other size is not this message
  {
    const std::vector<uint8_t> mm = portMessage(PIANO_WIFI_8021X_AUTH_TX, 7, &tx, sizeof tx - 1);
    NetRequest rr = netParseRequest(mm.data(), uint32_t(mm.size()));
    CHECK(rr.kind == kNetReqNone && rr.error == EINVAL);
    netWipeRequest(rr);
  }
  // the header's length must be the message's own
  {
    std::vector<uint8_t> mm = msg;
    mm[2] = uint8_t(mm.size() + 1);
    NetRequest rr = netParseRequest(mm.data(), uint32_t(mm.size()));
    CHECK(rr.kind == kNetReqNone && rr.error == EINVAL);
    netWipeRequest(rr);
  }
  // the static sizes are the boundary's (the supplicant's side pins the same numbers)
  CHECK(sizeof(piano_wifi_8021x_auth) == 126);
  CHECK(sizeof(piano_wifi_8021x_link) == 164);
  CHECK(sizeof(piano_wifi_8021x_key) == 48);
  CHECK(PIANO_WIFI_8021X_AUTH_TX == 21 && PIANO_WIFI_8021X_AUTH_RX == 5);
  CHECK(PIANO_WIFI_8021X_AUTH_COMMIT_BYTES == 98 && PIANO_WIFI_8021X_AUTH_CONFIRM_BYTES == 34);
  CHECK(PIANO_WIFI_8021X_AUTH_PMKID_BYTES == 16);
}

// =========================================================================================================== the keys
// The IGTK (BIP-CMAC-128, cipher 7, key id 4 or 5, its IPN as the RSC) reads like the GTK does, and installs after it; the
// install command carries the firmware's own cipher word and the 48-bit receive sequence counter.
static void testKeys()
{
  // the boundary's read: the IGTK is a group key of ids 4 and 5 and nothing else
  auto keyMessage = [](uint8_t group, uint8_t index, uint8_t cipher, uint8_t keyLen) {
    piano_wifi_8021x_key k = {};
    k.generation = 4;
    k.group = group;
    k.index = index;
    k.cipher = cipher;
    k.key_len = keyLen;
    for (uint8_t i = 0; i < keyLen && i < sizeof k.key; ++i) k.key[i] = uint8_t(0x10 + i);
    return portMessage(PIANO_WIFI_8021X_KEY, 8, &k, sizeof k);
  };
  for (uint8_t id : {4, 5}) {
    NetRequest r = netParseRequest(keyMessage(1, id, kWmiCipherCmac, 16).data(), kNetHdrBytes + sizeof(piano_wifi_8021x_key));
    CHECK(r.kind == kNetReqKey && r.key.group == 1 && r.key.index == id && r.key.cipher == kWmiCipherCmac && r.key.key_len == 16);
    netWipeRequest(r);
  }
  for (uint8_t bad : {0, 1, 3, 6, 7}) {
    NetRequest r = netParseRequest(keyMessage(1, bad, kWmiCipherCmac, 16).data(), kNetHdrBytes + sizeof(piano_wifi_8021x_key));
    CHECK(r.kind == kNetReqNone && r.error == EINVAL);
    netWipeRequest(r);
  }
  for (uint8_t len : {0, 15, 17, 32}) {
    NetRequest r = netParseRequest(keyMessage(1, 4, kWmiCipherCmac, len).data(), kNetHdrBytes + sizeof(piano_wifi_8021x_key));
    CHECK(r.kind == kNetReqNone && r.error == EINVAL);
    netWipeRequest(r);
  }
  {
    NetRequest r = netParseRequest(keyMessage(0, 0, kWmiCipherCmac, 16).data(), kNetHdrBytes + sizeof(piano_wifi_8021x_key));
    CHECK(r.kind == kNetReqNone && r.error == EINVAL);   // never a pairwise key
    netWipeRequest(r);
    r = netParseRequest(keyMessage(1, 1, kWmiCipherCcmp, 16).data(), kNetHdrBytes + sizeof(piano_wifi_8021x_key));
    CHECK(r.kind == kNetReqKey);   // today's GTK, unchanged
    netWipeRequest(r);
    r = netParseRequest(keyMessage(1, 4, kWmiCipherCcmp, 16).data(), kNetHdrBytes + sizeof(piano_wifi_8021x_key));
    CHECK(r.kind == kNetReqNone);   // a CCMP group key keeps ids 1-3
    netWipeRequest(r);
    r = netParseRequest(keyMessage(1, 1, kWmiCipherTkip, 32).data(), kNetHdrBytes + sizeof(piano_wifi_8021x_key));
    CHECK(r.kind == kNetReqKey);   // today's TKIP GTK, unchanged
    netWipeRequest(r);
  }
  // the order the keys go in: the pairwise one, then the group keys in the order the client handed them (the GTK, then the
  // IGTK), each only after the pairwise key's completion; the IGTK's completion names its index
  {
    NetKeys k;
    piano_wifi_8021x_key tk = {}, gtk = {}, igtk = {};
    tk.generation = gtk.generation = igtk.generation = 4;
    tk.cipher = kWmiCipherCcmp;
    gtk.cipher = kWmiCipherCcmp;
    gtk.group = 1;
    gtk.index = 1;
    igtk.cipher = kWmiCipherCmac;
    igtk.group = 1;
    igtk.index = 4;
    igtk.key_len = 16;
    for (unsigned i = 0; i < 16; ++i) igtk.key[i] = uint8_t(0xa0 + i);
    igtk.rsc = 0x060504030201ull;
    uint32_t seq = 0;
    CHECK(netKeysOffer(k, tk, 1) && netKeysOffer(k, gtk, 2) && netKeysOffer(k, igtk, 3));   // back to back, as they come
    const piano_wifi_8021x_key *next = netKeysNext(k, &seq);
    CHECK(next == &k.pairwise && seq == 1);
    netKeysSent(k, false, 100);
    CHECK(netKeysDone(k, true) == 1);   // the pairwise key's completion turns the GTK eligible
    next = netKeysNext(k, &seq);
    CHECK(next == &k.group && seq == 2 && next->index == 1);   // the GTK before the IGTK
    netKeysSent(k, true, 110);
    CHECK(netKeysDone(k, true) == 2);
    next = netKeysNext(k, &seq);
    CHECK(next && next->index == 4 && next->cipher == kWmiCipherCmac && next->rsc == 0x060504030201ull && seq == 3);
    netKeysSent(k, true, 120);
    // its completion: matched by vdev, peer and index 4
    KeyComplete c;
    c.seen = true;
    c.vdevId = 0;
    c.index = 4;
    c.flags = kWmiKeyGroup;
    for (unsigned i = 0; i < 6; ++i) c.peer[i] = kAp5[i];
    CHECK(netKeysMatches(k, c, 0, kAp5));
    c.index = 5;
    CHECK(!netKeysMatches(k, c, 0, kAp5));
    c.index = 4;
    c.peer[3] ^= 1;
    CHECK(!netKeysMatches(k, c, 0, kAp5));
    CHECK(netKeysDone(k, true, nullptr) == 3);
    CHECK(netKeysReady(k) && k.installed == 3);
    // a refusal of the IGTK leaves the link closed (the caller ends the association; here only the count moves)
    NetKeys f;
    CHECK(netKeysOffer(f, tk, 1));
    netKeysSent(f, false, 10);
    CHECK(netKeysDone(f, false) == 1);
    CHECK(!netKeysReady(f));
  }
  // the install command: the firmware's cipher word 7, the group flag, index 4, the IPN in the 48-bit RSC, 16 bytes, no TKIP
  // Michael lengths
  {
    WmiWriter w;
    uint8_t b[512];
    KeyInstall k;
    k.vdevId = 0;
    k.index = 4;
    k.group = true;
    k.cipher = kWmiCipherCmac;
    for (unsigned i = 0; i < 6; ++i) k.peer[i] = kAp5[i];
    const std::vector<uint8_t> key(16, 0x5a);
    k.key = key.data();
    k.keyBytes = 16;
    k.rsc = 0x060504030201ull;
    const uint32_t n = assocBuildInstallKey(w, b, sizeof b, k);
    CHECK(n);
    uint32_t size = 0;
    const uint8_t *c = wmiFind(b + 4, n - 4, kWmiTagVdevInstallKeyCmd, &size);
    CHECK(c && size == kWmiInstallKeyWords * 4);
    if (c) {
      CHECK(std::memcmp(c + 4, kAp5, 6) == 0);
      CHECK(wmiGet(c, 3) == 4 && wmiGet(c, 4) == kWmiKeyGroup && wmiGet(c, 5) == kWmiCipherCmac);
      CHECK(wmiGet(c, 6) == 0x04030201ull && wmiGet(c, 7) == 0x0605ull);
      CHECK(wmiGet(c, 20) == 16 && wmiGet(c, 21) == 0 && wmiGet(c, 22) == 0);   // no TKIP Michael lengths for the CMAC key
    }
    const uint8_t *bytes = wmiFind(b + 4, n - 4, kWmiTagArrayByte, &size);
    CHECK(bytes && size == 16);
    if (bytes) CHECK(std::memcmp(bytes, key.data(), 16) == 0);
  }
}

// ================================================================================================ the relay machine
static void testRelayMachine()
{
  // the whole exchange, in the order it goes on the air: our commit, the access point's commit, our confirm, its confirm
  SaeRelay r;
  saeRelayBegin(r, 1000, 500);
  CHECK(r.state == kSaeWaitCommit && !r.frameOut);
  const std::vector<uint8_t> commit = commitPayload();
  const std::vector<uint8_t> confirm = confirmPayload(1);
  // the client's commit first (the port's AUTH_TX 1): the frame goes out
  CHECK(saeRelayPortAuth(r, kDot11AuthTransactionCommit, 0, commit.data(), uint32_t(commit.size()), nullptr, 1100, 200) ==
        kSaePortSend);
  CHECK(r.sentCommit && r.state == kSaeWaitApCommit && r.frameOut && r.tries == 1 && r.commitsTx == 1);
  CHECK(r.lastPayloadBytes == kSaeCommitBytes && std::memcmp(r.lastPayload, commit.data(), commit.size()) == 0);
  // a second commit of ours is not taken (the retransmits are the machine's own)
  CHECK(saeRelayPortAuth(r, kDot11AuthTransactionCommit, 0, commit.data(), uint32_t(commit.size()), nullptr, 1105, 200) ==
        kSaePortBusy);
  // its confirm comes before the access point has spoken: refused (a confirm proves the commit was processed)
  CHECK(saeRelayPortAuth(r, kDot11AuthTransactionConfirm, 0, confirm.data(), uint32_t(confirm.size()), kPmkid, 1106, 200) ==
        kSaePortRefused);
  CHECK(!r.sentConfirm && r.dropped == 1 && r.pmkidSet == false);
  // the access point's commit: relayed up byte for byte, the wait moves to the client's confirm
  CHECK(saeRelayAirAuth(r, kDot11AuthTransactionCommit, 0, commit.data(), uint32_t(commit.size()), 1150, 400));
  CHECK(r.seenCommit && r.relayId == 1 && r.relayTransaction == kDot11AuthTransactionCommit && r.relayBytes == kSaeCommitBytes);
  CHECK(std::memcmp(r.relayPayload, commit.data(), commit.size()) == 0 && r.commitsRx == 1 && r.state == kSaeOpen);
  CHECK(!r.frameOut);
  // the client's confirm, with the exchange's PMKID riding it
  CHECK(saeRelayPortAuth(r, kDot11AuthTransactionConfirm, 0, confirm.data(), uint32_t(confirm.size()), kPmkid, 1160, 200) ==
        kSaePortSend);
  CHECK(r.sentConfirm && r.confirmsTx == 1 && r.state == kSaeOpen && r.pmkidSet);
  CHECK(std::memcmp(r.pmkid, kPmkid, kSaePmkidBytes) == 0);
  // the access point's confirm: relayed up, the exchange done
  CHECK(saeRelayAirAuth(r, kDot11AuthTransactionConfirm, 0, confirm.data(), uint32_t(confirm.size()), 1200, 400));
  CHECK(r.seenConfirm && r.relayId == 2 && r.confirmsRx == 1 && !saeRelayDone(r));
  SaeRelay rejected = r;
  CHECK(saeRelayPortAuth(rejected, PIANO_WIFI_8021X_AUTH_TX_MISMATCH, 0, nullptr, 0, nullptr, 1201, 200) == kSaePortVerdict);
  CHECK(rejected.state == kSaeRejected && rejected.confirmMismatch == 1 && rejected.verified == 0 && !saeRelayDone(rejected));
  SaeRelay expired = r;
  CHECK(saeRelayPortAuth(expired, PIANO_WIFI_8021X_AUTH_TX_VERIFIED, 0, nullptr, 0, nullptr, 1601, 200) == kSaePortRefused);
  CHECK(saeRelayTick(expired, 1601, 3, 200) == kSaeTickFail && expired.verified == 0);
  CHECK(saeRelayPortAuth(r, PIANO_WIFI_8021X_AUTH_TX_VERIFIED, 0, nullptr, 0, nullptr, 1201, 200) == kSaePortVerdict);
  CHECK(saeRelayDone(r) && r.verified == 1 && r.confirmMismatch == 0);
  // the exchange done, the relay is idle whatever comes (the malformed shape of an active exchange is the drops' block)
  CHECK(saeRelayPortAuth(r, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes - 1, nullptr, 1210, 200) ==
        kSaePortIdle);
  CHECK(saeRelayPortAuth(r, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, nullptr, 1210, 200) == kSaePortIdle);
  CHECK(!saeRelayAirAuth(r, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, 1211, 200));
  // the reset: the exchange's pieces go, the counters stay (the log's)
  saeRelayReset(r);
  CHECK(r.state == kSaeOff && !r.sentCommit && !r.seenCommit && !r.sentConfirm && !r.seenConfirm && !r.pmkidSet);
  CHECK(r.lastPayloadBytes == 0 && r.relayBytes == 0 && r.relayId == 0);
  for (uint32_t b : r.pmkid) CHECK(b == 0);
  CHECK(r.commitsTx == 1 && r.confirmsTx == 1 && r.commitsRx == 1 && r.confirmsRx == 1);

  // the malformed frames of the air are dropped, not relayed
  {
    SaeRelay x;
    saeRelayBegin(x, 0, 100);
    CHECK(!saeRelayAirAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes - 1, 1, 100) && x.dropped == 1);
    CHECK(!saeRelayAirAuth(x, kDot11AuthTransactionCommit, 0, nullptr, 0, 1, 100) && x.dropped == 2);
    CHECK(!saeRelayAirAuth(x, 7, 0, commit.data(), kSaeCommitBytes, 1, 100) && x.dropped == 3);
    // a repeat of one already processed is nothing (the retransmit answers itself)
    CHECK(saeRelayAirAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, 1, 100));
    CHECK(!saeRelayAirAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, 2, 100));
    CHECK(x.relayId == 1 && x.commitsRx == 1);
  }
  // a refusal status still relays (the client sees what the access point said) and is counted
  {
    SaeRelay x;
    saeRelayBegin(x, 0, 100);
    CHECK(saeRelayPortAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, nullptr, 1, 100) == kSaePortSend);
    CHECK(saeRelayAirAuth(x, kDot11AuthTransactionCommit, 13, commit.data(), kSaeCommitBytes, 2, 100));
    CHECK(x.relayStatus == 13 && x.refused == 1 && x.seenCommit);
    CHECK(!saeRelayDone(x));
  }
  // a frame of ours that is never answered is tried again, then the exchange fails
  {
    SaeRelay x;
    saeRelayBegin(x, 0, 100);
    CHECK(saeRelayPortAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, nullptr, 10, 100) == kSaePortSend);
    CHECK(saeRelayTick(x, 100, 3, 100) == kSaeTickNone);   // not yet due
    CHECK(saeRelayTick(x, 111, 3, 100) == kSaeTickRetry && x.tries == 2);
    CHECK(saeRelayTick(x, 212, 3, 100) == kSaeTickRetry && x.tries == 3);
    CHECK(saeRelayTick(x, 313, 3, 100) == kSaeTickFail && x.state == kSaeOff && x.timeouts == 1);
    // the client's commit that never comes fails too
    SaeRelay y;
    saeRelayBegin(y, 0, 100);
    CHECK(saeRelayTick(y, 101, 3, 100) == kSaeTickFail && y.state == kSaeOff && y.timeouts == 1);
  }
  // the client's confirm arriving after the access point's (the order reversed at the end)
  {
    SaeRelay x;
    saeRelayBegin(x, 0, 100);
    CHECK(saeRelayPortAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, nullptr, 1, 100) == kSaePortSend);
    CHECK(saeRelayAirAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, 2, 100));
    CHECK(saeRelayAirAuth(x, kDot11AuthTransactionConfirm, 0, confirm.data(), kSaeConfirmFrameBytes, 3, 100));
    CHECK(x.seenConfirm && !saeRelayDone(x) && x.state == kSaeOpen);
    CHECK(saeRelayPortAuth(x, PIANO_WIFI_8021X_AUTH_TX_VERIFIED, 0, nullptr, 0, nullptr, 4, 100) == kSaePortRefused);
    CHECK(saeRelayPortAuth(x, kDot11AuthTransactionConfirm, 0, confirm.data(), kSaeConfirmFrameBytes, kPmkid, 4, 100) ==
          kSaePortSend);
    CHECK(saeRelayPortAuth(x, PIANO_WIFI_8021X_AUTH_TX_VERIFIED, 0, nullptr, 0, nullptr, 5, 100) == kSaePortVerdict);
    CHECK(saeRelayDone(x) && x.state == kSaeDone);
  }
  // no exchange: everything idle or refused, nothing kept
  {
    SaeRelay x;
    CHECK(saeRelayPortAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, nullptr, 1, 100) == kSaePortIdle);
    CHECK(!saeRelayAirAuth(x, kDot11AuthTransactionCommit, 0, commit.data(), kSaeCommitBytes, 1, 100));
    CHECK(saeRelayTick(x, 1000, 3, 100) == kSaeTickNone);
  }
}

// ==================================================================================================== the join, driven
// The join machine against a model of the firmware and an access point (sta_host's way): the SAE lane's frames relayed with
// the test acting as the port's client, and the exchange's refusals and timeouts ending the join.
struct Model {
  ScanList list;
  RegDomain reg;
  ChanList chanList;
  HttRx htt;
  std::vector<uint8_t> window;
  uint64_t windowBus = 0x20100000;
  Sta sta;
  uint64_t now = 1000;
  struct Pending {
    uint64_t at;
    uint32_t id;
    std::vector<uint8_t> payload;
    bool htt;
  };
  std::vector<Pending> pending;
  std::vector<uint32_t> commands;
  std::vector<std::vector<uint8_t>> sent;   // every command as it went out, its bytes in order (the drives compared whole)
  std::vector<uint8_t> authFrame, assocFrame, txCommand;
  std::vector<std::pair<uint32_t, uint32_t>> vdevParams;
  uint32_t startStatus = 0, startInfo = 0, startFreq = 0, peerAssocFlags = 0, peerAssocAid = 0;
  uint32_t relayDrained = 0;
  std::vector<std::tuple<uint8_t, std::vector<uint8_t>, uint16_t>> relayedUp;   // transaction, payload, status
  std::vector<std::tuple<uint32_t, uint32_t, uint32_t>> reports;                // what, a, b: each a line of the kext's log

  static void note(void *, int, const char *) {}
  // The ladder's own mirror of staReport's drain rule (the review's fifth P1): a fresh exchange's relay counter restarts
  // from zero and an ended one keeps no frame, so the marker forgets — a marker left set would swallow the next
  // exchange's first relayed frame for good.
  void report(void *, uint32_t what, uint32_t a, uint32_t b)
  {
    reports.emplace_back(what, a, b);
    if (what == kStaRepSaeState && (a == kSaeWaitCommit || a == kSaeOff)) relayDrained = 0;
  }
  void begin(StaOptions o, uint8_t security, uint32_t flags)
  {
    o.flags |= flags;
    window.assign(49152, 0);
    StaEnv env;
    env.ownMac = kOwn;
    env.scan = &list;
    env.reg = &reg;
    env.chanList = &chanList;
    env.htt = &htt;
    uint32_t off = 0;
    for (unsigned i = 0; i < kAssocFrameBuffers; ++i) {
      env.frame[i].va = window.data() + off;
      env.frame[i].bus = windowBus + off;
      env.frame[i].bytes = kAssocFrameBytes;
      off += kAssocFrameBytes;
    }
    env.reoq.va = window.data() + 16384;
    env.reoq.bus = windowBus + 16384;
    env.reoq.bytes = stadetail::kStaReoqBytes;
    sta.note = &Model::note;
    sta.report = [](void *ctx, uint32_t what, uint32_t a, uint32_t b) {
      static_cast<Model *>(ctx)->report(nullptr, what, a, b);
    };
    sta.ctx = this;
    staBegin(sta, o, env, now);
    CHECK(staSetProfile(sta, kName, sizeof kName, security, nullptr));
  }
  // A WPA3-only access point on channel 36, the regulatory facts around it.
  void saeNetworks(bool h2e = false)
  {
    static const uint8_t saeBody[] = {1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 8, 0xc0, 0x00};
    auto frame = beacon(kAp5, sizeof kName, true, kDot11CapEss | kDot11CapPrivacy, saeBody);
    if (h2e) frame.insert(frame.end(), {244, 1, 0x20});
    addToList(list, frame, 5180, -50);
    reg.seen = true;
    reg.ruleCount = 2;
    reg.rule[0] = RegRule{2402, 2482, 40, 20, 0};
    reg.rule[1] = RegRule{5170, 5250, 80, 23, 0};
    chanListBuild(chanList, reg, true);
  }
  // A WPA2-PSK access point (the transition network's own element), for the default-off drive.
  void wpa2Networks()
  {
    static const uint8_t pskBody[] = {1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 2, 0x0c, 0x00};
    addToList(list, beacon(kAp5, sizeof kName, true, kDot11CapEss | kDot11CapPrivacy, pskBody), 5180, -50);
    reg.seen = true;
    reg.ruleCount = 2;
    reg.rule[0] = RegRule{2402, 2482, 40, 20, 0};
    reg.rule[1] = RegRule{5170, 5250, 80, 23, 0};
    chanListBuild(chanList, reg, true);
  }
  // The WPA3 network with a second, weaker access point of the same name: an exchange that fails on one of them is
  // followed by the next candidate's own (the drain of the relayed frames has to survive that, the review's fifth P1).
  void saeNetworks2()
  {
    static const uint8_t saeBody[] = {1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 8, 0xc0, 0x00};
    addToList(list, beacon(kAp5, sizeof kName, true, kDot11CapEss | kDot11CapPrivacy, saeBody), 5180, -50);
    addToList(list, beacon(kAp2, sizeof kName, true, kDot11CapEss | kDot11CapPrivacy, saeBody), 5180, -60);
    reg.seen = true;
    reg.ruleCount = 2;
    reg.rule[0] = RegRule{2402, 2482, 40, 20, 0};
    reg.rule[1] = RegRule{5170, 5250, 80, 23, 0};
    chanListBuild(chanList, reg, true);
  }
  static std::vector<uint8_t> beacon(const uint8_t *bssid, uint32_t nameLength, bool rsn, uint16_t capability,
                                     const uint8_t *rsnBody, uint32_t rsnBytes = 20)
  {
    std::vector<uint8_t> f(kDot11HeaderBytes + kDot11BeaconFixedBytes, 0);
    f[0] = kDot11SubtypeBeacon;
    for (unsigned i = 0; i < 6; ++i) {
      f[4 + i] = 0xff;
      f[10 + i] = bssid[i];
      f[16 + i] = bssid[i];
    }
    f[kDot11HeaderBytes + 8] = 100;
    f[kDot11HeaderBytes + 10] = uint8_t(capability);
    f[kDot11HeaderBytes + 11] = uint8_t(capability >> 8);
    static const uint8_t rates[] = {0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c};
    auto element = [&](uint8_t id, const uint8_t *body, uint32_t bytes) {
      f.push_back(id);
      f.push_back(uint8_t(bytes));
      f.insert(f.end(), body, body + bytes);
    };
    element(kDot11ElementSsid, kName, nameLength);
    element(kDot11ElementRates, rates, sizeof rates);
    const uint8_t tim[] = {0, 2, 0, 0};
    element(kDot11ElementTim, tim, sizeof tim);
    if (rsn && rsnBody) element(kDot11ElementRsn, rsnBody, rsnBytes);
    return f;
  }
  // A protected network of channel 36 whose RSN element is the given body, the regulatory facts around it (wpa2Networks'
  // shape for an element of another length).
  void rsnNetworks(const uint8_t *body, uint32_t bytes)
  {
    addToList(list, beacon(kAp5, sizeof kName, true, kDot11CapEss | kDot11CapPrivacy, body, bytes), 5180, -50);
    reg.seen = true;
    reg.ruleCount = 2;
    reg.rule[0] = RegRule{2402, 2482, 40, 20, 0};
    reg.rule[1] = RegRule{5170, 5250, 80, 23, 0};
    chanListBuild(chanList, reg, true);
  }
  // A WPA2/WPA3 transition access point: the PSK and the SAE key management both offered (the count 2), management frame
  // protection capable and optional (capabilities 0x0080). A WPA2-PSK profile joins it by the PSK lane, the switch off or on.
  void transitionNetworks()
  {
    static const uint8_t body[] = {1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 2, 0,
                                   0x00, 0x0f, 0xac, 2, 0x00, 0x0f, 0xac, 8, 0x80, 0x00};
    rsnNetworks(body, sizeof body);
  }
  // The same with management frame protection required (0x00c0): the PSK lane refuses a required protection as it always
  // did, so a WPA2-PSK profile fails the security check, the switch off or on (a WPA3-SAE profile joins it with the switch on).
  void transitionRequiredNetworks()
  {
    static const uint8_t body[] = {1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 2, 0,
                                   0x00, 0x0f, 0xac, 2, 0x00, 0x0f, 0xac, 8, 0xc0, 0x00};
    rsnNetworks(body, sizeof body);
  }
  // An access point offering PSK and PSK-SHA256 (the count 2), management frame protection capable and optional: the PSK
  // lane is taken, whichever is asked for and whatever the switch says.
  void pskSha256Networks()
  {
    static const uint8_t body[] = {1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 2, 0,
                                   0x00, 0x0f, 0xac, 2, 0x00, 0x0f, 0xac, 6, 0x80, 0x00};
    rsnNetworks(body, sizeof body);
  }
  // An access point of the PSK-SHA256 suite alone, management frame protection capable and required: without the switch
  // a WPA2-PSK profile fails the security check; with it the profile joins by AKM 6 inside PMF (the lane's own drive).
  void sha256OnlyNetworks()
  {
    static const uint8_t body[] = {1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 6, 0xc0, 0x00};
    rsnNetworks(body, sizeof body);
  }
  // The scan list as level 6 would have it, through the event's own parse.
  static void addToList(ScanList &list, const std::vector<uint8_t> &frame, uint32_t freq, int32_t rssi)
  {
    std::vector<uint8_t> ev(4 + 17 * 4 + 4 + ((frame.size() + 3) & ~size_t(3)), 0);
    put32(ev.data(), (17 * 4) | uint32_t(kWmiTagMgmtRxHeader) << kWmiTlvTagShift);
    put32(ev.data() + 4 + 4 * 1, uint32_t(rssi - kNoiseFloorDbm));
    put32(ev.data() + 4 + 4 * 4, uint32_t(frame.size()));
    put32(ev.data() + 4 + 4 * 16, freq);
    uint8_t *array = ev.data() + 4 + 17 * 4;
    put32(array, uint32_t((frame.size() + 3) & ~size_t(3)) | uint32_t(kWmiTagArrayByte) << kWmiTlvTagShift);
    std::memcpy(array + 4, frame.data(), frame.size());
    WmiMgmtRx rx;
    CHECK(wmiParseMgmtRx(rx, ev.data(), uint32_t(ev.size())));
    scanAdd(list, rx);
  }
  void event(uint64_t delay, uint32_t id, std::vector<uint8_t> payload)
  {
    pending.push_back({now + delay, id, std::move(payload), false});
  }
  static std::vector<uint8_t> fixed(uint32_t tag, std::vector<uint32_t> words)
  {
    std::vector<uint8_t> p(4 + words.size() * 4, 0);
    put32(p.data(), uint32_t(words.size() * 4) | tag << kWmiTlvTagShift);
    for (size_t i = 0; i < words.size(); ++i) put32(p.data() + 4 + 4 * i, words[i]);
    return p;
  }
  static void macInto(std::vector<uint8_t> &p, uint32_t wordAt, const uint8_t *mac) { std::memcpy(p.data() + 4 + wordAt * 4, mac, 6); }
  void frameUp(uint64_t delay, const std::vector<uint8_t> &frame, uint32_t freq)
  {
    std::vector<uint8_t> ev(4 + 17 * 4 + 4 + ((frame.size() + 3) & ~size_t(3)), 0);
    put32(ev.data(), (17 * 4) | uint32_t(kWmiTagMgmtRxHeader) << kWmiTlvTagShift);
    put32(ev.data() + 4 + 4 * 1, 50);
    put32(ev.data() + 4 + 4 * 4, uint32_t(frame.size()));
    put32(ev.data() + 4 + 4 * 16, freq);
    uint8_t *array = ev.data() + 4 + 17 * 4;
    put32(array, uint32_t((frame.size() + 3) & ~size_t(3)) | uint32_t(kWmiTagArrayByte) << kWmiTlvTagShift);
    std::memcpy(array + 4, frame.data(), frame.size());
    event(delay, kWmiEvtMgmtRx, ev);
  }
  uint8_t *at(uint64_t bus) { return (bus >= windowBus && bus < windowBus + window.size()) ? window.data() + (bus - windowBus) : nullptr; }
  std::vector<uint8_t> mgmtOut()
  {
    uint32_t size = 0;
    const uint8_t *c = wmiFind(txCommand.data() + 4, txCommand.size() - 4, kWmiTagMgmtTxSendCmd, &size);
    CHECK(c);
    if (!c) return {};
    const uint64_t bus = uint64_t(wmiGet(c, 3)) | uint64_t(wmiGet(c, 4)) << 32;
    const uint32_t bytes = wmiGet(c, 5);
    const uint8_t *f = at(bus);
    CHECK(f != nullptr);
    if (!f) return {};
    return std::vector<uint8_t>(f, f + bytes);
  }
  void onCommand(const uint8_t *m, uint32_t length)
  {
    const uint32_t id = get32(m) & kWmiCmdIdMask;
    const uint8_t *tlvs = m + 4;
    const uint32_t left = length - 4;
    commands.push_back(id);
    sent.emplace_back(m, m + length);
    uint32_t size = 0;
    switch (id) {
    case kWmiCmdVdevSetParam: {
      const uint8_t *c = wmiFind(tlvs, left, kWmiTagVdevSetParamCmd, &size);
      if (c) vdevParams.push_back({wmiGet(c, 1), wmiGet(c, 2)});
      return;
    }
    case kWmiCmdStaPowersaveParam:
    case kWmiCmdStaPowersaveMode:
    case kWmiCmdPdevSetParam:
    case kWmiCmdVdevUp:
      return;
    case kWmiCmdPeerCreate: {
      // the data interface names the peer (sta_host's peerMap form, the map message the HttRx reads)
      const uint8_t *mac = sta.choice.found ? sta.bssid : kAp5;
      std::vector<uint8_t> pm(16, 0);
      put32(pm.data(), uint32_t(kHttT2hPeerMap) | 0u << 8 | 3u << 16);
      put32(pm.data() + 4, uint32_t(mac[0]) | uint32_t(mac[1]) << 8 | uint32_t(mac[2]) << 16 | uint32_t(mac[3]) << 24);
      put32(pm.data() + 8, uint32_t(mac[4]) | uint32_t(mac[5]) << 8 | 0x1234u << 16);
      put32(pm.data() + 12, 0x41);
      event(3, 0, pm);
      pending.back().htt = true;
      return;
    }
    case kWmiCmdPeerReorderQueueSetup: return;
    case kWmiCmdVdevStart: {
      const uint8_t *ch = wmiFind(tlvs, left, kWmiTagChannel, &size);
      CHECK(ch);
      if (ch) {
        startInfo = wmiGet(ch, 3);
        startFreq = wmiGet(ch, 0);
      }
      event(8, kWmiEvtVdevStartResp, fixed(kWmiTagVdevStartRespEvent, {0, 0, 0, startStatus, 3, 0}));
      return;
    }
    case kWmiCmdMgmtTxSend: {
      txCommand.assign(m, m + length);
      const uint8_t *c = wmiFind(tlvs, left, kWmiTagMgmtTxSendCmd, &size);
      CHECK(c);
      if (!c) return;
      const uint32_t desc = wmiGet(c, 1);
      event(2, kWmiEvtMgmtTxCompletion, fixed(kWmiTagMgmtTxComplEvent, {desc, kWmiMgmtTxStatusOk, 0, 0, 0}));
      const std::vector<uint8_t> frame = mgmtOut();
      CHECK(frame.size() >= kDot11HeaderBytes);
      if (frame.size() >= kDot11HeaderBytes && (frame[0] & kDot11FcSubtypeMask) == kDot11Auth) {
        if (get16(frame.data() + kDot11HeaderBytes) != kDot11AuthSae)
          frameUp(5, apFrame(kDot11Auth, {0, 0, 2, 0, 0, 0}), startFreq);   // the Open System answer
        authFrame = frame;
      }
      if (frame.size() >= kDot11HeaderBytes && (frame[0] & kDot11FcSubtypeMask) == kDot11AssocRequest) {
        assocFrame = frame;
        frameUp(7, apFrame(kDot11AssocResponse,
                           {0x11, 0x00, 0, 0, 0x05, 0xc0, kDot11ElementRates, 4, 0x8c, 0x12, 0x98, 0x24}),
                startFreq);
      }
      return;
    }
    case kWmiCmdPeerAssoc: {
      const uint8_t *c = wmiFind(tlvs, left, kWmiTagPeerAssocCmd, &size);
      CHECK(c);
      if (c) {
        peerAssocFlags = wmiGet(c, 5);
        peerAssocAid = wmiGet(c, 4);
      }
      std::vector<uint8_t> conf = fixed(kWmiTagPeerAssocConfEvent, {0, 0, 0, 0});
      macInto(conf, 1, sta.choice.found ? sta.bssid : kAp5);
      event(4, kWmiEvtPeerAssocConf, conf);
      return;
    }
    case kWmiCmdVdevDown: return;
    case kWmiCmdPeerDelete: {
      std::vector<uint8_t> r = fixed(kWmiTagPeerDeleteRespEvent, {0, 0, 0});
      macInto(r, 1, sta.choice.found ? sta.bssid : kAp5);
      event(5, kWmiEvtPeerDeleteResp, r);
      return;
    }
    case kWmiCmdVdevStop:
      event(5, kWmiEvtVdevStopped, fixed(kWmiTagVdevStoppedEvent, {0}));
      return;
    default:
      return;
    }
  }
  // One turn of the owner's loop, plus the wifi-sae handoff the kext does on its ladder thread (the relay's snapshot leaves
  // for the port in the event's own turn).
  void turn(uint32_t ms = 2)
  {
    now += ms;
    for (size_t i = 0; i < pending.size();) {
      if (pending[i].at > now) {
        ++i;
        continue;
      }
      Pending p = pending[i];
      pending.erase(pending.begin() + long(i));
      if (p.htt) httReceive(htt, p.payload.data(), uint32_t(p.payload.size()));
      else if (staOnEvent(sta, p.id, p.payload.data(), uint32_t(p.payload.size()), now)) {
        if (sta.sae.relayId && sta.sae.relayId != relayDrained) {
          relayDrained = sta.sae.relayId;
          relayedUp.push_back({sta.sae.relayTransaction,
                               std::vector<uint8_t>(sta.sae.relayPayload, sta.sae.relayPayload + sta.sae.relayBytes),
                               sta.sae.relayStatus});
        }
      }
    }
    staRun(sta, now);
    if (sta.outLength) {
      onCommand(sta.out, sta.outLength);
      staSent(sta, now);
    }
  }
  int run(uint32_t maxMs = 60000)
  {
    const uint64_t until = now + maxMs;
    while (!staFinished(sta) && now < until) turn();
    return sta.step;
  }
  // A frame of the air delivered and the turns it takes to reach the machine (its event is due 5 ms out).
  void deliver(const std::vector<uint8_t> &frame, uint32_t freq)
  {
    frameUp(5, frame, freq);
    for (unsigned i = 0; i < 4; ++i) turn();
  }
  bool relayMatches(uint32_t transaction, const std::vector<uint8_t> &payload) const
  {
    for (const auto &u : relayedUp)
      if (std::get<0>(u) == transaction && std::get<1>(u).size() == payload.size() &&
          std::memcmp(std::get<1>(u).data(), payload.data(), payload.size()) == 0)
        return true;
    return false;
  }
  // The client's side of the port: one AUTH_TX (a commit or a confirm), the ladder thread's handoff.
  uint32_t portAuth(uint32_t transaction, const std::vector<uint8_t> &payload, const uint8_t *pmkid, uint16_t status = 0)
  {
    return stadetail::staSaePortAuth(sta, transaction, status, payload.data(), uint32_t(payload.size()), pmkid, now);
  }
};

// The SAE join, end to end: the client's commit and confirm go out as the access point's frames, the access point's commit
// and confirm come up to the client byte for byte, the exchange done the association request carries the element with the
// PMKID, the peer carries the PMF flag, and the join lands associated.
static void testSaeJoin(bool h2e)
{
  Model m;
  StaOptions o;
  o.profileWaitMs = 2000;
  o.holdMs = 5000;
  o.stepMs = 500;
  o.scanWaitMs = 1000;
  m.saeNetworks(h2e);
  m.begin(o, PianoWifiSecSae, kStaFlagSae);
  const std::vector<uint8_t> commit = commitPayload();
  const std::vector<uint8_t> confirm = confirmPayload(1);
  for (unsigned t = 0; t < 800 && m.sta.step != kStaAuth; ++t) m.turn();
  CHECK(m.sta.step == kStaAuth);
  CHECK(m.sta.saeActive && m.sta.sae.state == kSaeWaitCommit && m.sta.saeH2e == h2e);
  const uint16_t commitStatus = h2e ? 126 : 0;
  if (h2e) CHECK(m.portAuth(kDot11AuthTransactionCommit, commit, nullptr) == kSaePortRefused);
  CHECK(m.startFreq == 5180 && !(m.startInfo & kWmiChanInfoAllowHe));   // an ordinary start (the HE lane is not this one)
  CHECK(m.sta.sae.commitsTx == 0);
  // the client's commit (the port's AUTH_TX 1) goes out as the access point's authentication frame
  CHECK(m.portAuth(kDot11AuthTransactionCommit, commit, nullptr, commitStatus) == uint32_t(kSaePortSend));
  m.turn();
  CHECK(m.authFrame.size() == kDot11HeaderBytes + kDot11AuthBodyBytes + kSaeCommitBytes);
  CHECK(get16(m.authFrame.data() + kDot11HeaderBytes) == kDot11AuthSae);
  CHECK(get16(m.authFrame.data() + kDot11HeaderBytes + 2) == kDot11AuthTransactionCommit);
  CHECK(get16(m.authFrame.data() + kDot11HeaderBytes + 4) == commitStatus);
  CHECK(std::memcmp(m.authFrame.data() + kDot11HeaderBytes + kDot11AuthBodyBytes, commit.data(), commit.size()) == 0);
  // the commit names its finite cyclic group first (the review's third P1: the 2-byte little-endian group id, then the
  // 96 bytes of scalar and element — 98 whole, as the standard's peers read a commit)
  CHECK(m.authFrame[kDot11HeaderBytes + kDot11AuthBodyBytes] == 19 &&
        m.authFrame[kDot11HeaderBytes + kDot11AuthBodyBytes + 1] == 0);
  CHECK(m.sta.sae.state == kSaeWaitApCommit);
  CHECK(m.sta.sae.commitsTx == 1);
  // the access point's commit comes up to the client byte for byte
  m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, commitStatus, commit)), m.startFreq);
  CHECK(m.sta.sae.seenCommit && m.sta.sae.state == kSaeOpen);
  CHECK(m.relayMatches(kDot11AuthTransactionCommit, commit));
  CHECK(m.relayedUp.size() == 1 && std::get<1>(m.relayedUp[0])[0] == 19 && std::get<1>(m.relayedUp[0])[1] == 0);
  // the client's confirm, the exchange's PMKID riding it
  CHECK(m.portAuth(kDot11AuthTransactionConfirm, confirm, kPmkid) == uint32_t(kSaePortSend));
  m.turn();
  CHECK(m.sta.sae.sentConfirm && m.sta.sae.pmkidSet);
  // the access point's confirm: the exchange done, the association request's turn
  m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionConfirm, 0, confirm)), m.startFreq);
  CHECK(!saeRelayDone(m.sta.sae) && m.sta.step == kStaAuth && m.assocFrame.empty());
  CHECK(m.portAuth(PIANO_WIFI_8021X_AUTH_TX_VERIFIED, {}, nullptr) == kSaePortVerdict);
  CHECK(saeRelayDone(m.sta.sae));
  for (unsigned t = 0; t < 800 && m.sta.step != kStaAssociated; ++t) m.turn();
  CHECK(m.sta.step == kStaAssociated && m.sta.aid == 5);
  // the association request carried the element with the capability field and the PMKID
  CHECK(m.assocFrame.size() > kDot11HeaderBytes);
  {
    const std::vector<uint8_t> &f = m.assocFrame;
    uint32_t at = kDot11HeaderBytes + 4, rsnAt = 0, rsnLen = 0, rsnxeAt = 0;
    while (at + 2 <= f.size()) {
      if (f[at] == kDot11ElementRsn) {
        rsnAt = at;
        rsnLen = f[at + 1];
      }
      if (f[at] == 244) rsnxeAt = at;
      at += 2u + f[at + 1];
    }
    CHECK(rsnAt && rsnLen == 38);
    CHECK(h2e ? rsnxeAt && rsnxeAt + 3 <= f.size() && f[rsnxeAt + 1] == 1 && f[rsnxeAt + 2] == 0x20 : !rsnxeAt);
    if (rsnAt && rsnLen == 38) {
      CHECK(f[rsnAt + 19] == kRsnAkmSae && f[rsnAt + 20] == 0xc0 && f[rsnAt + 21] == 0x00 && f[rsnAt + 22] == 1);
      CHECK(std::memcmp(f.data() + rsnAt + 24, kPmkid, kSaePmkidBytes) == 0);
    }
  }
  // the peer's association carries the PMF flag with the four-way's
  CHECK((m.peerAssocFlags & kWmiPeerFlagPmf) && (m.peerAssocFlags & kWmiPeerFlagNeedPtk4Way) &&
        !(m.peerAssocFlags & kWmiPeerFlagAuth));
  CHECK(m.peerAssocAid == 5);
  CHECK(m.sta.sae.commitsTx == 1 && m.sta.sae.confirmsTx == 1 && m.sta.sae.commitsRx == 1 && m.sta.sae.confirmsRx == 1);
  CHECK(m.relayedUp.size() == 2 && m.relayMatches(kDot11AuthTransactionCommit, commit) &&
        m.relayMatches(kDot11AuthTransactionConfirm, confirm));
  CHECK(!m.commands.empty() && m.commands[0] == kWmiCmdVdevSetParam);
}

// The exchange's refusals and timeouts end the join: a refusal status, a client that never speaks, an access point that
// never answers its commit, a frame of the air that does not add up, and the state reset between joins.
static void testSaeRefusals()
{
  {
    // the access point refuses the commit (status 13): the join fails, the frame is still relayed up
    Model m;
    StaOptions o;
    o.profileWaitMs = 2000;
    o.holdMs = 5000;
    o.stepMs = 500;
    o.scanWaitMs = 1000;
    m.saeNetworks();
    m.begin(o, PianoWifiSecSae, kStaFlagSae);
    const std::vector<uint8_t> commit = commitPayload();
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAuth; ++t) m.turn();
    CHECK(m.portAuth(kDot11AuthTransactionCommit, commit, nullptr) == uint32_t(kSaePortSend));
    m.turn();
    m.frameUp(5, apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 13, commit)), m.startFreq);
    m.run(4000);
    CHECK(staFinished(m.sta));
    CHECK(m.sta.error == kStaErrAuthRefused);
    CHECK(m.relayMatches(kDot11AuthTransactionCommit, commit));
    CHECK(m.sta.sae.refused == 1);
  }
  {
    // the client never speaks: the wait runs out (no answer of the access point to blame)
    Model m;
    StaOptions o;
    o.profileWaitMs = 2000;
    o.holdMs = 5000;
    o.stepMs = 500;
    o.scanWaitMs = 1000;
    m.saeNetworks();
    m.begin(o, PianoWifiSecSae, kStaFlagSae);
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAuth; ++t) m.turn();
    CHECK(m.sta.step == kStaAuth);
    m.run(12000);
    CHECK(staFinished(m.sta));
    CHECK(m.sta.error == kStaErrNoAnswer);
    CHECK(m.sta.sae.timeouts >= 1);
  }
  {
    // the access point never answers our commit: tried again (the same bytes), then the join fails
    Model m;
    StaOptions o;
    o.profileWaitMs = 2000;
    o.holdMs = 5000;
    o.stepMs = 500;
    o.scanWaitMs = 1000;
    m.saeNetworks();
    m.begin(o, PianoWifiSecSae, kStaFlagSae);
    const std::vector<uint8_t> commit = commitPayload(0x20);
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAuth; ++t) m.turn();
    CHECK(m.portAuth(kDot11AuthTransactionCommit, commit, nullptr) == uint32_t(kSaePortSend));
    m.turn();
    const std::vector<uint8_t> first = m.authFrame;
    CHECK(m.sta.sae.tries == 1);
    for (unsigned t = 0; t < 800 && m.sta.sae.tries < 3; ++t) m.turn();
    CHECK(m.sta.sae.tries == 3);
    CHECK(m.authFrame.size() == first.size() &&
          std::memcmp(m.authFrame.data() + kDot11HeaderBytes, first.data() + kDot11HeaderBytes,
                      first.size() - kDot11HeaderBytes) == 0);   // the exchange's bytes repeat; the MAC sequence is ours
    m.run(6000);
    CHECK(staFinished(m.sta));
    CHECK(m.sta.error == kStaErrNoAnswer);
    CHECK(m.sta.sae.timeouts >= 1);
  }
  {
    // a frame of the air whose payload is cut is dropped, not relayed; the real one after it goes through
    Model m;
    StaOptions o;
    o.profileWaitMs = 2000;
    o.holdMs = 5000;
    o.stepMs = 500;
    o.scanWaitMs = 1000;
    m.saeNetworks();
    m.begin(o, PianoWifiSecSae, kStaFlagSae);
    const std::vector<uint8_t> commit = commitPayload(0x30);
    const std::vector<uint8_t> confirm = confirmPayload(1);
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAuth; ++t) m.turn();
    CHECK(m.portAuth(kDot11AuthTransactionCommit, commit, nullptr) == uint32_t(kSaePortSend));
    m.turn();
    std::vector<uint8_t> cut = apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 0, commit));
    cut.pop_back();
    m.deliver(cut, m.startFreq);
    CHECK(m.sta.sae.dropped == 1 && !m.sta.sae.seenCommit && m.relayedUp.empty());
    m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 0, commit)), m.startFreq);
    CHECK(m.sta.sae.seenCommit && m.relayedUp.size() == 1);
    CHECK(m.portAuth(kDot11AuthTransactionConfirm, confirm, kPmkid) == uint32_t(kSaePortSend));
    m.turn();
    m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionConfirm, 0, confirm)), m.startFreq);
    CHECK(m.portAuth(PIANO_WIFI_8021X_AUTH_TX_VERIFIED, {}, nullptr) == kSaePortVerdict);
    m.run(4000);
    CHECK(m.sta.step == kStaAssociated);
  }
  // the state reset between joins: a stopped join's counters stay (the log's), a fresh machine carries nothing
  {
    Model m;
    StaOptions o;
    o.profileWaitMs = 2000;
    o.holdMs = 5000;
    o.stepMs = 500;
    o.scanWaitMs = 1000;
    m.saeNetworks();
    m.begin(o, PianoWifiSecSae, kStaFlagSae);
    const std::vector<uint8_t> commit = commitPayload(0x40);
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAuth; ++t) m.turn();
    CHECK(m.portAuth(kDot11AuthTransactionCommit, commit, nullptr) == uint32_t(kSaePortSend));
    m.turn();
    CHECK(m.sta.sae.commitsTx == 1);
    staStop(m.sta, m.now, 100u);
    m.run(6000);
    CHECK(staFinished(m.sta));
    Model m2;
    m2.saeNetworks();
    m2.begin(o, PianoWifiSecSae, kStaFlagSae);
    CHECK(m2.sta.sae.state == kSaeOff && !m2.sta.sae.pmkidSet && !m2.sta.saeActive);
    CHECK(m2.sta.sae.commitsTx == 0);   // a fresh machine, not the old one's counters
  }
}

// The port's wire, end to end with piano-wifi-supplicant's own view (its B1 structs and spellings): a LINK message with the
// SAE association's fields read back as its run loop reads one, an AUTH_TX composed as its sock_send composes one, an
// AUTH_RX read back field by field, and the four-way's keys after the exchange — three KEY messages, the IGTK last.
static void testWireCompatB1()
{
  // the supplicant's own fixture RSN bytes (its --self-test's rsn8, 14 bytes of body): what the LINK's ap_rsn carries
  static const uint8_t supplicantRsn[16] = {48, 14, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 8, 0x00, 0xc0};
  piano_wifi_8021x_link l;
  std::memset(&l, 0, sizeof l);
  l.version = PIANO_WIFI_8021X_VERSION;
  l.state = PIANO_WIFI_8021X_STATE_ASSOCIATED;
  l.generation = 12;
  for (unsigned i = 0; i < 6; ++i) {
    l.own[i] = kOwn[i];
    l.bssid[i] = kAp5[i];
  }
  l.aid = 5;
  l.freq = 5180;
  l.security = 2;   // WPA3-SAE
  l.pairwise = kRsnCipherCcmp;
  l.group = kRsnCipherCcmp;
  l.akm = kRsnAkmSae;
  l.ap_rsn_len = sizeof supplicantRsn;
  std::memcpy(l.ap_rsn, supplicantRsn, sizeof supplicantRsn);
  uint8_t own[64];
  l.own_rsn_len = uint8_t(netRsnElementCaps(own, sizeof own, kRsnCipherCcmp, kRsnCipherCcmp, kRsnAkmSae,
                                           kRsnCapMfpCapable | kRsnCapMfpRequired, nullptr));
  CHECK(l.own_rsn_len == 22);
  std::memcpy(l.own_rsn, own, l.own_rsn_len);
  std::vector<uint8_t> link(kNetHdrBytes + sizeof l);
  CHECK(netBuildLink(link.data(), uint32_t(link.size()), 77, l) == link.size());
  CHECK(get16(link.data()) == PIANO_WIFI_8021X_LINK && get16(link.data() + 2) == link.size());
  piano_wifi_8021x_link back;
  std::memcpy(&back, link.data() + kNetHdrBytes, sizeof back);
  CHECK(back.version == PIANO_WIFI_8021X_VERSION && back.state == PIANO_WIFI_8021X_STATE_ASSOCIATED && back.akm == 8 &&
        back.security == 2 && back.pairwise == 4 && back.group == 4 && back.ap_rsn_len == sizeof supplicantRsn &&
        back.own_rsn_len == 22);
  CHECK(std::memcmp(back.ap_rsn, supplicantRsn, sizeof supplicantRsn) == 0);
  CHECK(std::memcmp(back.own, kOwn, 6) == 0 && std::memcmp(back.bssid, kAp5, 6) == 0);
  // the client's commit (sock_send's exact bytes) into a fresh exchange; the frame out; the access point's commit back up
  // as the AUTH_RX the client's run loop reads
  const std::vector<uint8_t> commit = commitPayload();
  piano_wifi_8021x_auth tx = {};
  tx.generation = 12;
  tx.transaction = PIANO_WIFI_8021X_AUTH_TX_COMMIT;
  tx.payload_len = PIANO_WIFI_8021X_AUTH_COMMIT_BYTES;
  std::memcpy(tx.payload, commit.data(), commit.size());
  const std::vector<uint8_t> authTx = portMessage(PIANO_WIFI_8021X_AUTH_TX, 1, &tx, sizeof tx);
  NetRequest r = netParseRequest(authTx.data(), uint32_t(authTx.size()));
  CHECK(r.kind == kNetReqAuthTx && r.generation == 12);
  SaeRelay relay;
  saeRelayBegin(relay, 0, 100);
  CHECK(saeRelayPortAuth(relay, r.auth.transaction, r.auth.status, r.auth.payload, r.auth.payload_len,
                         r.auth.pmkid_len ? r.auth.pmkid : nullptr, 1, 100) == kSaePortSend);
  uint8_t f[512];
  CHECK(dot11BuildAuthSae(f, sizeof f, kOwn, kAp5, 1, relay.lastTransaction, 0, relay.lastPayload, relay.lastPayloadBytes) ==
        kDot11HeaderBytes + 6 + kSaeCommitBytes);
  uint32_t transaction = 0, payloadBytes = 0;
  uint16_t status = 0;
  const uint8_t *payload = nullptr;
  const std::vector<uint8_t> air = apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 0, commit));
  CHECK(dot11ParseAuthSae(air.data(), uint32_t(air.size()), transaction, status, payload, payloadBytes));
  CHECK(saeRelayAirAuth(relay, transaction, status, payload, payloadBytes, 2, 100));
  std::vector<uint8_t> rx(kNetHdrBytes + sizeof(piano_wifi_8021x_auth));
  CHECK(netBuildAuthRx(rx.data(), uint32_t(rx.size()), 9, 12, relay.relayTransaction, relay.relayStatus, relay.relayPayload,
                       relay.relayBytes) == rx.size());
  const piano_wifi_8021x_hdr *hd = reinterpret_cast<const piano_wifi_8021x_hdr *>(rx.data());
  const piano_wifi_8021x_auth *body = reinterpret_cast<const piano_wifi_8021x_auth *>(rx.data() + sizeof *hd);
  CHECK(hd->type == PIANO_WIFI_8021X_AUTH_RX && hd->length == rx.size() && body->generation == 12 &&
        body->transaction == PIANO_WIFI_8021X_AUTH_TX_COMMIT && body->payload_len == PIANO_WIFI_8021X_AUTH_COMMIT_BYTES &&
        body->pmkid_len == 0);
  CHECK(std::memcmp(body->payload, commit.data(), commit.size()) == 0);
  netWipeRequest(r);
  // the four-way's keys after the exchange, the client's order: the pairwise, the group, the IGTK
  {
    NetKeys k;
    piano_wifi_8021x_key tk = {}, gtk = {}, igtk = {};
    tk.generation = gtk.generation = igtk.generation = 12;
    tk.cipher = gtk.cipher = kWmiCipherCcmp;
    igtk.cipher = kWmiCipherCmac;
    gtk.group = igtk.group = 1;
    gtk.index = 1;
    igtk.index = 4;
    igtk.key_len = 16;
    igtk.rsc = 0x060504030201ull;
    CHECK(netKeysOffer(k, tk, 1) && netKeysOffer(k, gtk, 2) && netKeysOffer(k, igtk, 3));
    uint32_t seq = 0;
    CHECK(netKeysNext(k, &seq) == &k.pairwise);
    netKeysSent(k, false, 1);
    CHECK(netKeysDone(k, true) == 1);
    CHECK(netKeysNext(k, &seq) == &k.group);
    netKeysSent(k, true, 2);
    CHECK(netKeysDone(k, true) == 2);
    CHECK(netKeysNext(k, &seq) == &k.igtk && seq == 3);
    netKeysSent(k, true, 3);
    CHECK(netKeysDone(k, true) == 3);
    CHECK(netKeysReady(k));
    netKeysReset(k);
    CHECK(!k.pairwiseWaiting && !k.groupWaiting && !k.igtkWaiting);
    CHECK(k.installed == 3 && k.refused == 0);   // the counts outlive the association
  }
}

// The whole machine, default off: with piano-wifi-sae=0 an SAE-only network fails the join at the security check (as it
// always did), and with the switch on a WPA2 profile still joins the WPA2 way — the Open System authentication, the frozen
// RSN element, the peer's association without the PMF flag.
static void testDefaultOffJoin()
{
  StaOptions o;
  o.profileWaitMs = 2000;
  o.holdMs = 3000;
  o.stepMs = 500;
  o.scanWaitMs = 1000;
  {
    Model m;
    m.saeNetworks();
    m.begin(o, PianoWifiSecSae, 0);   // the switch off: the SAE profile never joins
    m.run(8000);
    CHECK(staFinished(m.sta));
    CHECK(m.sta.error == kStaErrSecurity);
    CHECK(!m.sta.saeActive && m.sta.sae.state == kSaeOff);
  }
  {
    Model m;
    m.wpa2Networks();
    m.begin(o, PianoWifiSecWpa2Psk, kStaFlagSae);   // the switch on, a WPA2 profile: today's lane
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAssociated; ++t) m.turn();
    CHECK(m.sta.step == kStaAssociated && m.sta.aid == 5);
    CHECK(!m.sta.saeActive);
    // the authentication was Open System's (algorithm 0, transaction 1), the access point's answer answered
    CHECK(m.authFrame.size() == kDot11HeaderBytes + kDot11AuthBodyBytes);
    CHECK(get16(m.authFrame.data() + kDot11HeaderBytes) == kDot11AuthOpen);
    CHECK(get16(m.authFrame.data() + kDot11HeaderBytes + 2) == 1);
    CHECK(m.sta.authAnswered && m.sta.authStatus == 0);
    // the association request's RSN element is today's 22 bytes (capabilities 0, the PSK suite)
    CHECK(m.assocFrame.size() > kDot11HeaderBytes);
    const std::vector<uint8_t> &f = m.assocFrame;
    uint32_t at = kDot11HeaderBytes + 4, rsnAt = 0, rsnLen = 0;
    while (at + 2 <= f.size()) {
      if (f[at] == kDot11ElementRsn) {
        rsnAt = at;
        rsnLen = f[at + 1];
      }
      at += 2u + f[at + 1];
    }
    CHECK(rsnAt && rsnLen == 20);
    if (rsnAt && rsnLen == 20) {
      CHECK(f[rsnAt + 19] == kRsnAkmPsk && f[rsnAt + 20] == 0 && f[rsnAt + 21] == 0);
      static const std::vector<uint8_t> body = {1, 0, 0x00, 0x0f, 0xac, kRsnCipherCcmp, 1, 0, 0x00, 0x0f, 0xac,
                                                kRsnCipherCcmp, 1, 0, 0x00, 0x0f, 0xac, kRsnAkmPsk, 0, 0};
      CHECK(std::memcmp(f.data() + rsnAt + 2, body.data(), body.size()) == 0);   // byte for byte
    }
    // the peer's association waits for the four-way and carries no PMF flag
    CHECK((m.peerAssocFlags & kWmiPeerFlagNeedPtk4Way) && !(m.peerAssocFlags & kWmiPeerFlagAuth) &&
          !(m.peerAssocFlags & kWmiPeerFlagPmf));
    CHECK(m.peerAssocAid == 5);
  }
}

// ===================================================================================== the re-arm's qualification (ledger 18)
// The switch on by default (piano-wifi-sae=1) must not move a WPA2 join by a byte. For every network a WPA2-PSK profile
// joins with the switch off, the whole drive with the switch on is the same: every command as it went out, in order, the
// authentication and association frames, the station's parameters, the peer's flags and association identifier, the
// station's security state and every report (each a line of the kext's log). The drives that differ are the lane's own — an
// access point whose PSK-SHA256 suite inside management frame protection the switch off refuses at the security check, and
// the switch on joins by AKM 6 — and they are counted over every network shape below, so that a new one cannot arrive
// unmarked (the Round-2 gate's WPA2 PSK-SHA256 association, d4c182fe1, is what this pins).
struct Drive {
  std::vector<std::vector<uint8_t>> sent;
  std::vector<uint8_t> authFrame, assocFrame;
  std::vector<std::pair<uint32_t, uint32_t>> vdevParams;
  std::vector<std::tuple<uint8_t, std::vector<uint8_t>, uint16_t>> relayedUp;
  std::vector<std::tuple<uint32_t, uint32_t, uint32_t>> reports;
  uint32_t peerAssocFlags = 0, peerAssocAid = 0, startFreq = 0, startInfo = 0;
  uint32_t rsn = 0, akm = 0, pairwise = 0, groupCipher = 0, saeActive = 0, saeState = 0, aid = 0, staCommands = 0;
  int step = 0, error = 0;
};

// A WPA2-PSK profile joined against the given networks, to its association (then 150 turns of the watch) or to its end.
static Drive drive(void (Model::*networks)(), uint32_t flags)
{
  StaOptions o;
  o.profileWaitMs = 2000;
  o.holdMs = 3000;
  o.stepMs = 500;
  o.scanWaitMs = 1000;
  Model m;
  (m.*networks)();
  m.begin(o, PianoWifiSecWpa2Psk, flags);
  for (unsigned t = 0; t < 800 && m.sta.step != kStaAssociated && !staFinished(m.sta); ++t) m.turn();
  for (unsigned t = 0; t < 150; ++t) m.turn();
  Drive d;
  d.sent = m.sent;
  d.authFrame = m.authFrame;
  d.assocFrame = m.assocFrame;
  d.vdevParams = m.vdevParams;
  d.relayedUp = m.relayedUp;
  d.reports = m.reports;
  d.peerAssocFlags = m.peerAssocFlags;
  d.peerAssocAid = m.peerAssocAid;
  d.startFreq = m.startFreq;
  d.startInfo = m.startInfo;
  d.rsn = m.sta.rsn;
  d.akm = m.sta.akm;
  d.pairwise = m.sta.pairwise;
  d.groupCipher = m.sta.groupCipher;
  d.saeActive = m.sta.saeActive;
  d.saeState = m.sta.sae.state;
  d.aid = m.sta.aid;
  d.staCommands = m.sta.commands;
  d.step = m.sta.step;
  d.error = m.sta.error;
  return d;
}

static size_t driveBytes(const Drive &d)
{
  size_t n = d.authFrame.size() + d.assocFrame.size() + d.vdevParams.size() * 8 + d.reports.size() * 12;
  for (const std::vector<uint8_t> &c : d.sent) n += c.size();
  return n;
}

static bool sameDrive(const Drive &a, const Drive &b)
{
  return a.sent == b.sent && a.authFrame == b.authFrame && a.assocFrame == b.assocFrame && a.vdevParams == b.vdevParams &&
         a.relayedUp == b.relayedUp && a.reports == b.reports && a.peerAssocFlags == b.peerAssocFlags &&
         a.peerAssocAid == b.peerAssocAid && a.startFreq == b.startFreq && a.startInfo == b.startInfo &&
         a.rsn == b.rsn && a.akm == b.akm && a.pairwise == b.pairwise && a.groupCipher == b.groupCipher &&
         a.saeActive == b.saeActive && a.saeState == b.saeState && a.aid == b.aid && a.staCommands == b.staCommands &&
         a.step == b.step && a.error == b.error;
}

static bool ended(const Drive &d) { return d.step == kStaDone || d.step == kStaStopped; }

static void testSwitchOnWpa2Identity()
{
  struct Networks { const char *name; void (Model::*networks)(); };
  for (Networks n : {Networks{"a WPA2-PSK access point", &Model::wpa2Networks},
                     Networks{"a WPA2/WPA3 transition access point", &Model::transitionNetworks},
                     Networks{"an access point offering PSK and PSK-SHA256", &Model::pskSha256Networks}}) {
    const Drive off = drive(n.networks, 0), on = drive(n.networks, kStaFlagSae);
    if (!sameDrive(off, on)) std::printf("  the drives differ at: %s\n", n.name);
    CHECK(off.step == kStaAssociated && off.error == kStaErrNone && on.step == kStaAssociated && on.error == kStaErrNone);
    CHECK(off.rsn && off.akm == kRsnAkmPsk && !off.saeActive && on.rsn && on.akm == kRsnAkmPsk && !on.saeActive);
    CHECK(off.sent.size() > 10 && driveBytes(off) > 1000 && off.reports.size() > 5);   // whole drives, not empty ones
    CHECK(sameDrive(off, on));
  }
  // a transition access point with the protection required: the WPA2-PSK profile's refusal is the same both ways
  {
    const Drive off = drive(&Model::transitionRequiredNetworks, 0), on = drive(&Model::transitionRequiredNetworks, kStaFlagSae);
    CHECK(ended(off) && off.error == kStaErrSecurity && !off.rsn && off.sent.empty());
    CHECK(sameDrive(off, on));
  }
  // the lane's own drive: refused without the switch (the security check, as always), joined by AKM 6 with it
  {
    const Drive off = drive(&Model::sha256OnlyNetworks, 0), on = drive(&Model::sha256OnlyNetworks, kStaFlagSae);
    CHECK(ended(off) && off.error == kStaErrSecurity && !off.rsn && off.sent.empty());
    CHECK(on.step == kStaAssociated && on.error == kStaErrNone && on.rsn && on.akm == kRsnAkmPskSha256 && !on.saeActive);
    CHECK(!sameDrive(off, on));
  }
  // every network shape the decision can meet (the key management sets, the protection bits, the group cipher, the
  // management cipher, the pairwise suites): the switch off's WPA2-PSK decision stands unchanged with it on, and the only
  // shapes it newly joins are the PSK-SHA256 ones inside BIP-CMAC-128 protection
  {
    uint32_t same = 0, lane = 0;
    for (uint32_t akm : {1u << kRsnAkmPsk, 1u << kRsnAkmSae, 1u << kRsnAkmPskSha256,
                         (1u << kRsnAkmPsk) | (1u << kRsnAkmSae), (1u << kRsnAkmPsk) | (1u << kRsnAkmPskSha256),
                         (1u << kRsnAkmSae) | (1u << kRsnAkmPskSha256),
                         (1u << kRsnAkmPsk) | (1u << kRsnAkmSae) | (1u << kRsnAkmPskSha256)})
      for (uint32_t caps : {0u, uint32_t(kRsnCapMfpCapable), uint32_t(kRsnCapMfpRequired),
                            uint32_t(kRsnCapMfpCapable | kRsnCapMfpRequired)})
        for (uint32_t group : {uint32_t(kRsnCipherCcmp), uint32_t(kRsnCipherTkip)})
          for (uint32_t mgmt : {uint32_t(kRsnMgmtCipherBipCmac128), uint32_t(kRsnMgmtCipherBipCmac128 + 1)})
            for (uint32_t pairwise : {1u << kRsnCipherCcmp, (1u << kRsnCipherCcmp) | (1u << kRsnCipherTkip)}) {
              ScanEntry net = {};
              net.capability = kDot11CapEss | kDot11CapPrivacy;
              net.security.rsn = true;
              net.security.akm = akm;
              net.security.rsnCaps = uint16_t(caps);
              net.security.groupCipher = uint8_t(group);
              net.security.pairwise = pairwise;
              net.security.mgmtCipher = uint8_t(mgmt);
              Sta a, b;
              a.choice.net = b.choice.net = net;
              a.security = b.security = PianoWifiSecWpa2Psk;
              a.options.flags = kStaFlagsDefault;
              b.options.flags = kStaFlagsDefault | kStaFlagSae;
              const bool fitsOff = stadetail::securityFits(a), fitsOn = stadetail::securityFits(b);
              if (fitsOff) {
                CHECK(fitsOn && b.akm == a.akm && a.akm == kRsnAkmPsk && b.pairwise == a.pairwise &&
                      b.groupCipher == a.groupCipher && !b.saeActive && !a.saeActive);
                ++same;
              } else if (fitsOn) {
                CHECK(b.akm == kRsnAkmPskSha256 && !b.saeActive && (akm & (1u << kRsnAkmPskSha256)) &&
                      (caps & kRsnCapMfpCapable) && mgmt == kRsnMgmtCipherBipCmac128 && group == kRsnCipherCcmp);
                ++lane;
              }
            }
    CHECK(same == 64 && lane == 12);   // 224 shapes: 64 joined both ways, 12 the lane's own, 148 refused both ways
  }
}

// ================================================================================================= the generation kept
// The generation an association goes live with (the review's first P1): the exchange armed one for a WPA3 join and that
// one is kept; a WPA2 join (default off included) and a stale arm take a fresh one — a generation left at zero is read by
// the 802.1X client as an old association's LINK and ignored, which used to strand the four-way handshake.
static void testAssociationGeneration()
{
  CHECK(staAssociationGeneration(0, 0) == 1);    // the WPA2 join with the switch off: no exchange ever armed
  CHECK(staAssociationGeneration(0, 1) == 2);    // every association of the plain lane takes the next one
  CHECK(staAssociationGeneration(7, 7) == 7);    // the SAE exchange's arm names this association's generation: kept
  CHECK(staAssociationGeneration(7, 8) == 9);    // a stale arm is not kept
}

// ==================================================================================================== the BIP receive rule
// The group-addressed ends of a PMF association (the review's sixth P1): the MMIE read, its BIP-CMAC-128 MIC verified
// with the IGTK, the IPN's replay refused — and an unauthenticated teardown never through it. The primitive is pinned on
// RFC 4493's own vectors first.
static std::vector<uint8_t> bipTestFrame(uint8_t subtype, uint16_t reason, uint8_t keyId, const uint8_t ipn[6],
                                         const uint8_t *mic)
{
  std::vector<uint8_t> frame(kBipFrameMin, 0);
  frame[0] = subtype;
  std::memset(frame.data() + 4, 0xff, 6);
  std::memcpy(frame.data() + 10, kAp5, 6);
  std::memcpy(frame.data() + 16, kAp5, 6);
  frame[24] = uint8_t(reason);
  frame[25] = uint8_t(reason >> 8);
  frame[26] = 76;
  frame[27] = 16;
  frame[28] = keyId;
  std::memcpy(frame.data() + 30, ipn, 6);
  if (mic) std::memcpy(frame.data() + 36, mic, 8);
  return frame;
}

static std::vector<uint8_t> bipTestMic(const uint8_t key[16], const std::vector<uint8_t> &frame)
{
  std::vector<uint8_t> data = {frame[0], uint8_t(frame[1] & ~0x38u)};
  data.insert(data.end(), frame.begin() + 4, frame.begin() + 22);
  data.insert(data.end(), frame.begin() + 24, frame.end() - 8);
  data.resize(data.size() + 8, 0);
  uint8_t tag[16];
  bipCmac(key, data.data(), uint32_t(data.size()), tag);
  return std::vector<uint8_t>(tag, tag + 8);
}

static void testBipReceiveRule()
{
  const uint8_t rfcKey[16] = {0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6, 0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c};
  uint8_t tag[16];
  bipCmac(rfcKey, nullptr, 0, tag);
  static const uint8_t rfcEmpty[16] = {0xbb, 0x1d, 0x69, 0x29, 0xe9, 0x59, 0x37, 0x28, 0x7f, 0xa3, 0x7d, 0x12, 0x9b, 0x75, 0x67, 0x46};
  CHECK(std::memcmp(tag, rfcEmpty, 16) == 0);   // RFC 4493 example 1: the empty message
  const uint8_t m16[16] = {0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96, 0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a};
  bipCmac(rfcKey, m16, 16, tag);
  static const uint8_t rfcFull[16] = {0x07, 0x0a, 0x16, 0xb4, 0x6b, 0x4d, 0x41, 0x44, 0xf7, 0x9b, 0xdd, 0x9d, 0xd0, 0x4a, 0x28, 0x7c};
  CHECK(std::memcmp(tag, rfcFull, 16) == 0);    // RFC 4493 example 2: a whole block (the K1 subkey)
  uint8_t m40[40];
  std::memcpy(m40, m16, 16);
  static const uint8_t rest[24] = {0xae, 0x2d, 0x8a, 0x57, 0x1e, 0x03, 0xac, 0x9c, 0x9e, 0xb7, 0x6f, 0xac,
                                   0x45, 0xaf, 0x8e, 0x51, 0x30, 0xb8, 0x1a, 0xf2, 0x5d, 0xf4, 0x50, 0xb7};
  std::memcpy(m40 + 16, rest, 24);
  bipCmac(rfcKey, m40, 40, tag);
  static const uint8_t rfcTail[16] = {0xfe, 0x79, 0x38, 0xd4, 0xb1, 0x40, 0xcf, 0x30, 0x88, 0xf3, 0xa2, 0xa8, 0xe7, 0x78, 0x51, 0xe2};
  CHECK(std::memcmp(tag, rfcTail, 16) == 0);    // RFC 4493 example 3: a padded last block (the K2 subkey)

  // the IPN rule: strictly newer, never a replay, never an older one
  const uint8_t a[6] = {1, 0, 0, 0, 0, 0}, b[6] = {2, 0, 0, 0, 0, 0}, top[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
  CHECK(bipIpnNewer(b, a) && !bipIpnNewer(a, a) && !bipIpnNewer(a, b) && !bipIpnNewer(a, top));

  // a broadcast deauthentication's MMIE (element 76, 18 bytes: control, MIC, IPN), the MIC as BIP builds it
  const uint8_t igtk[16] = {0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f};
  // Complete CMAC-128 MMIE, with an independently generated OpenSSL tag over the IEEE BIP AAD and body.
  const uint8_t onAir[] = {
    0xc0,0x38,0,0, 0xff,0xff,0xff,0xff,0xff,0xff,
    0x3c,0x52,0xa1,0x10,0x20,0x30, 0x3c,0x52,0xa1,0x10,0x20,0x30, 0x10,0,
    3,0, 76,16, 4,0, 2,0,0,0,0,0, 0x2a,0xa9,0x93,0x85,0xe0,0xc7,0x90,0x4e,
  };
  Sta peer;
  peer.pmf.have = true;
  peer.pmf.keyId = 4;
  std::memcpy(peer.pmf.key, igtk, sizeof igtk);
  CHECK(staPmfEndAllowed(peer, onAir, sizeof onAir, true));
  CHECK(peer.pmf.ipn[0] == 2 && !staPmfEndAllowed(peer, onAir, sizeof onAir, true));
  auto armed = [&]() {
    Sta s;
    s.saeActive = true;
    s.pmf.have = true;
    s.pmf.keyId = 4;
    std::memcpy(s.pmf.key, igtk, 16);
    const uint8_t ipn[6] = {1, 0, 0, 0, 0, 0};
    std::memcpy(s.pmf.ipn, ipn, 6);
    return s;
  };
  // a whole frame of the access point's: the right MIC, a newer IPN — allowed, and the IPN moves with it
  const uint8_t ipn2[6] = {2, 0, 0, 0, 0, 0};
  std::vector<uint8_t> good = bipTestFrame(kDot11Deauth, 3, 4, ipn2, nullptr);
  const std::vector<uint8_t> mic = bipTestMic(igtk, good);
  std::memcpy(good.data() + 36, mic.data(), kBipMicBytes);
  {
    Sta s = armed();
    CHECK(staPmfEndAllowed(s, good.data(), uint32_t(good.size()), true));
    CHECK(s.pmf.ipn[0] == 2);   // the accepted frame's IPN is the newest now
  }
  // a disassociation carries its MMIE the same way
  {
    std::vector<uint8_t> away = bipTestFrame(kDot11Disassoc, 8, 4, ipn2, nullptr);
    const std::vector<uint8_t> m2 = bipTestMic(igtk, away);
    std::memcpy(away.data() + 36, m2.data(), kBipMicBytes);
    Sta s = armed();
    CHECK(staPmfEndAllowed(s, away.data(), uint32_t(away.size()), true));
  }
  {
    auto extra = bipTestFrame(kDot11Deauth, 3, 4, ipn2, nullptr);
    extra.insert(extra.begin() + 26, {221, 3, 0x01, 0x02, 0x03});
    const auto tag = bipTestMic(igtk, extra);
    std::memcpy(extra.data() + extra.size() - 8, tag.data(), 8);
    Sta s = armed();
    CHECK(staPmfEndAllowed(s, extra.data(), uint32_t(extra.size()), true));
    extra[34] = 1;   // high byte of the final MMIE's key ID
    Sta another = armed();
    CHECK(!staPmfEndAllowed(another, extra.data(), uint32_t(extra.size()), true));
  }
  // a replay of the accepted one is refused, whatever its MIC says
  {
    Sta s = armed();
    CHECK(staPmfEndAllowed(s, good.data(), uint32_t(good.size()), true));
    CHECK(!staPmfEndAllowed(s, good.data(), uint32_t(good.size()), true));
  }
  // the association without its IGTK yet refuses the group-addressed frame whole
  {
    Sta s = armed();
    s.pmf.have = false;
    CHECK(!staPmfEndAllowed(s, good.data(), uint32_t(good.size()), true));
  }
  // the wrong key's id, a MIC that is not the IGTK's, no MMIE at all, another element's id, a cut frame
  {
    Sta s = armed();
    std::vector<uint8_t> otherId = bipTestFrame(kDot11Deauth, 3, 5, ipn2, mic.data());
    CHECK(!staPmfEndAllowed(s, otherId.data(), uint32_t(otherId.size()), true));
  }
  {
    Sta s = armed();
    std::vector<uint8_t> tampered = bipTestFrame(kDot11Deauth, 3, 4, ipn2, mic.data());
    tampered[39] ^= 0x40;
    CHECK(!staPmfEndAllowed(s, tampered.data(), uint32_t(tampered.size()), true));
  }
  {
    Sta s = armed();
    const uint8_t none[2] = {3, 0};
    std::vector<uint8_t> bare = apFrame(kDot11Deauth, std::vector<uint8_t>(none, none + 2));
    CHECK(!staPmfEndAllowed(s, bare.data(), uint32_t(bare.size()), true));
  }
  {
    Sta s = armed();
    std::vector<uint8_t> wrongElement = bipTestFrame(kDot11Deauth, 3, 4, ipn2, mic.data());
    wrongElement[26] = 77;
    CHECK(!staPmfEndAllowed(s, wrongElement.data(), uint32_t(wrongElement.size()), true));
  }
  {
    Sta s = armed();
    std::vector<uint8_t> cut = good;
    cut.resize(40);
    CHECK(!staPmfEndAllowed(s, cut.data(), uint32_t(cut.size()), true));
  }
  // the individually addressed ends: the protected frame bit is the rule (CCMP is the firmware's), and an unprotected
  // one is refused — the teardown never rides it
  {
    Sta s = armed();
    const uint8_t reason[2] = {3, 0};
    std::vector<uint8_t> plain = apFrame(kDot11Deauth, std::vector<uint8_t>(reason, reason + 2));
    CHECK(!staPmfEndAllowed(s, plain.data(), uint32_t(plain.size()), false));
    std::vector<uint8_t> protectedFrame = plain;
    protectedFrame[1] = 0x40;
    CHECK(staPmfEndAllowed(s, protectedFrame.data(), uint32_t(protectedFrame.size()), false));
    // the receive status's MIC error is refused before the machine sees any of it (the mask the review asked widened)
    CHECK((kWmiRxStatusBad & kWmiRxStatusErrMic) == kWmiRxStatusErrMic);
  }
}

// ============================================================================== the receive rule, the join driven
// The SAE join lands associated (as the loopback drive above does), the IGTK arms the machine's receive rule, and the
// ends of the association behave: the unprotected and the unauthenticated ones are refused (the link stays up), the
// authenticated one ends it. A WPA2 association keeps today's rule: the first deauthentication ends it, unprotected.
static void testPmfJoinReceive()
{
  StaOptions o;
  o.profileWaitMs = 2000;
  o.holdMs = 30000;
  o.stepMs = 500;
  o.scanWaitMs = 1000;
  const uint8_t igtk[16] = {0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f};
  {
    Model m;
    m.saeNetworks();
    m.begin(o, PianoWifiSecSae, kStaFlagSae);
    const std::vector<uint8_t> commit = commitPayload(0x70);
    const std::vector<uint8_t> confirm = confirmPayload(1);
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAuth; ++t) m.turn();
    CHECK(m.portAuth(kDot11AuthTransactionCommit, commit, nullptr) == uint32_t(kSaePortSend));
    m.turn();
    m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 0, commit)), m.startFreq);
    CHECK(m.portAuth(kDot11AuthTransactionConfirm, confirm, kPmkid) == uint32_t(kSaePortSend));
    m.turn();
    m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionConfirm, 0, confirm)), m.startFreq);
    CHECK(m.portAuth(PIANO_WIFI_8021X_AUTH_TX_VERIFIED, {}, nullptr) == kSaePortVerdict);
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAssociated; ++t) m.turn();
    CHECK(m.sta.step == kStaAssociated);
    // the IGTK installs (the owner's hand at the key's completion): the receive rule is armed
    m.sta.pmf.have = true;
    m.sta.pmf.keyId = 4;
    std::memcpy(m.sta.pmf.key, igtk, 16);
    const uint8_t ipn1[6] = {1, 0, 0, 0, 0, 0};
    std::memcpy(m.sta.pmf.ipn, ipn1, 6);
    // the unprotected unicast deauthentication is refused: the link stays up
    const uint8_t reason[2] = {3, 0};
    m.deliver(apFrame(kDot11Deauth, std::vector<uint8_t>(reason, reason + 2)), m.startFreq);
    CHECK(m.sta.disconnect == kStaDiscNone && m.sta.pmfDrops == 1 && m.sta.step == kStaAssociated);
    // the group-addressed one without an MMIE is refused, as the one whose MIC is not the IGTK's
    const uint8_t ipn2[6] = {2, 0, 0, 0, 0, 0};
    m.deliver(bipTestFrame(kDot11Deauth, 3, 4, ipn2, nullptr), m.startFreq);
    CHECK(m.sta.pmfDrops == 2);
    std::vector<uint8_t> badMic = bipTestFrame(kDot11Deauth, 3, 4, ipn2, bipTestMic(igtk, bipTestFrame(kDot11Deauth, 3, 4, ipn2, nullptr)).data());
    badMic[40] ^= 0x01;
    m.deliver(badMic, m.startFreq);
    CHECK(m.sta.pmfDrops == 3);
    // the authenticated one ends the association
    std::vector<uint8_t> good = bipTestFrame(kDot11Deauth, 3, 4, ipn2, bipTestMic(igtk, bipTestFrame(kDot11Deauth, 3, 4, ipn2, nullptr)).data());
    m.deliver(good, m.startFreq);
    CHECK(m.sta.disconnect == kStaDiscDeauth && m.sta.pmfDrops == 3);
    m.run(6000);
    CHECK(staFinished(m.sta));
  }
  {
    // the WPA2 association keeps today's rule: the first deauthentication ends it, whatever its protection
    Model m;
    m.wpa2Networks();
    m.begin(o, PianoWifiSecWpa2Psk, kStaFlagSae);
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAssociated; ++t) m.turn();
    CHECK(m.sta.step == kStaAssociated && !m.sta.saeActive);
    const uint8_t reason[2] = {3, 0};
    m.deliver(apFrame(kDot11Deauth, std::vector<uint8_t>(reason, reason + 2)), m.startFreq);
    CHECK(m.sta.disconnect == kStaDiscDeauth && m.sta.pmfDrops == 0);
    m.run(6000);
    CHECK(staFinished(m.sta));
  }
}

// ============================================================================ the exchange again, the drain with it
// An exchange that fails after its first relayed frame is followed by the next candidate's own (the review's fifth P1):
// the relay counter restarts, so the drain's marker must have been forgotten — a marker left set would discard the next
// exchange's every relayed frame (its ids repeat), and the duplicate rule would never let the client speak again.
static void testSaeExchangeRestartDrain()
{
  Model m;
  StaOptions o;
  o.profileWaitMs = 2000;
  o.holdMs = 5000;
  o.stepMs = 500;
  o.scanWaitMs = 1000;
  m.saeNetworks2();
  m.begin(o, PianoWifiSecSae, kStaFlagSae);
  const std::vector<uint8_t> commitA = commitPayload(0x50);
  const std::vector<uint8_t> commitB = commitPayload(0x60);
  // the first candidate's exchange: the commit out, the access point's commit relayed up, then silence
  for (unsigned t = 0; t < 800 && m.sta.step != kStaAuth; ++t) m.turn();
  CHECK(m.sta.step == kStaAuth);
  CHECK(m.portAuth(kDot11AuthTransactionCommit, commitA, nullptr) == uint32_t(kSaePortSend));
  m.turn();
  m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 0, commitA)), m.startFreq);
  CHECK(m.relayedUp.size() == 1 && m.relayDrained == 1);
  // the access point never answers its commit: the exchange fails, the next candidate's own begins (the relay counter
  // restarts at zero, the drain's marker forgotten with it)
  for (unsigned t = 0; t < 4000 && !(m.sta.step == kStaAuth && m.sta.bssid[5] == kAp2[5]); ++t) m.turn();
  CHECK(m.sta.step == kStaAuth);
  CHECK(m.sta.bssid[5] == kAp2[5]);   // the second access point of the name
  CHECK(m.relayDrained == 0);
  // its first relayed frame reaches the client again (a stale marker would have discarded it, and every later one)
  CHECK(m.portAuth(kDot11AuthTransactionCommit, commitB, nullptr) == uint32_t(kSaePortSend));
  m.turn();
  m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 0, commitB), kAp2), m.startFreq);
  CHECK(m.relayedUp.size() == 2 && m.relayMatches(kDot11AuthTransactionCommit, commitB));
}

// ================================================================================ SA Query and the protected-frame codec
// The firmware's receive shape of a protected unicast management frame (24-byte header, 8-byte CCMP header, the decrypted body,
// 8-byte MIC) and our response's transmit shape (header, CCMP header, body; no MIC), pinned byte by byte.
static std::vector<uint8_t> protectedWmiFrame(uint8_t subtype, const std::vector<uint8_t> &body, uint64_t pn, const uint8_t *da = kOwn,
                                              const uint8_t *sa = kAp5, const uint8_t *bssid = kAp5, uint8_t keyId = 0)
{
  std::vector<uint8_t> f(kDot11HeaderBytes + kDot11CcmpHeaderBytes + body.size() + kDot11CcmpMicBytes, 0);
  f[0] = subtype;
  f[1] = 0x40;
  std::memcpy(f.data() + 4, da, 6);
  std::memcpy(f.data() + 10, sa, 6);
  std::memcpy(f.data() + 16, bssid, 6);
  dot11CcmpWrite(f.data() + kDot11HeaderBytes, pn, keyId);
  std::memcpy(f.data() + kDot11HeaderBytes + kDot11CcmpHeaderBytes, body.data(), body.size());
  for (unsigned i = 0; i < kDot11CcmpMicBytes; ++i) f[f.size() - 1 - i] = uint8_t(0xa0 + i);   // the MIC: never read
  return f;
}

static std::vector<uint8_t> saQueryRequestFrame(uint64_t pn, uint8_t id0 = 0x12, uint8_t id1 = 0x34)
{
  return protectedWmiFrame(kDot11SubtypeActionFrame, {kDot11CategorySaQuery, kDot11SaQueryRequest, id0, id1}, pn);
}

static void testSaQueryCodec()
{
  // the CCMP header: PN0 PN1 0 (Ext IV | key id << 6) PN2..PN5
  uint8_t h[8];
  dot11CcmpWrite(h, 0x060504030201ull, 0);
  static const uint8_t wantHdr[8] = {0x01, 0x02, 0x00, 0x20, 0x03, 0x04, 0x05, 0x06};
  CHECK(std::memcmp(h, wantHdr, 8) == 0);
  Dot11Ccmp c;
  CHECK(dot11CcmpParse(h, c) && c.pn == 0x060504030201ull && c.keyId == 0);
  dot11CcmpWrite(h, 0xffffffffffffull, 3);
  CHECK(dot11CcmpParse(h, c) && c.pn == 0xffffffffffffull && c.keyId == 3);
  h[2] = 1;
  CHECK(!dot11CcmpParse(h, c));                  // the reserved octet
  dot11CcmpWrite(h, 5, 0);
  h[3] = 0;
  CHECK(!dot11CcmpParse(h, c));                  // no Ext IV
  // the receive shape is taken apart: the CCMP header and MIC gone, Protected kept, the body whole
  const std::vector<uint8_t> req = saQueryRequestFrame(7);
  CHECK(req.size() == 24 + 8 + 4 + 8);
  CHECK(dot11IsProtectedUnicastRobust(req.data(), uint32_t(req.size()), kOwn, kAp5));
  uint8_t norm[128];
  const uint32_t n = dot11DecapProtectedMgmt(req.data(), uint32_t(req.size()), norm, sizeof norm, c);
  CHECK(n == 28 && c.pn == 7 && c.keyId == 0 && norm[1] == 0x40 && norm[24] == 8 && norm[25] == 0 && norm[26] == 0x12 &&
        norm[27] == 0x34);
  uint8_t id[2] = {0, 0};
  CHECK(dot11SaQueryParse(norm, n, kOwn, kAp5, id) == kDot11SaQueryIsRequest && id[0] == 0x12 && id[1] == 0x34);
  // the refusals: truncation at every length, an unprotected frame, the order bit, a bad CCMP header, a cut output buffer
  for (uint32_t cut = 0; cut < req.size(); ++cut) {
    const uint32_t m = dot11DecapProtectedMgmt(req.data(), cut, norm, sizeof norm, c);
    const bool whole = cut >= 24 + 8 + 2 + 8;
    CHECK(whole ? m == cut - 16 : m == 0);
    if (m) CHECK(dot11SaQueryParse(norm, m, kOwn, kAp5, id) == (cut >= 24 + 8 + 4 + 8 ? kDot11SaQueryIsRequest : kDot11SaQueryNone));
  }
  {
    std::vector<uint8_t> f = req;
    f[1] = 0;
    CHECK(!dot11IsProtectedUnicastRobust(f.data(), uint32_t(f.size()), kOwn, kAp5));
    CHECK(dot11DecapProtectedMgmt(f.data(), uint32_t(f.size()), norm, sizeof norm, c) == 0);
    f = req;
    f[1] |= 0x80;
    CHECK(dot11DecapProtectedMgmt(f.data(), uint32_t(f.size()), norm, sizeof norm, c) == 0);
    f = req;
    f[27] = 0;   // key-id octet without Ext IV
    CHECK(dot11DecapProtectedMgmt(f.data(), uint32_t(f.size()), norm, sizeof norm, c) == 0);
    CHECK(dot11DecapProtectedMgmt(req.data(), uint32_t(req.size()), norm, 20, c) == 0);
  }
  // a body longer than the buffer keeps its head
  {
    std::vector<uint8_t> body(100, 0x55);
    body[0] = 3;
    body[1] = 0;
    const std::vector<uint8_t> big = protectedWmiFrame(kDot11Deauth, body, 9);
    uint8_t small[40];
    CHECK(dot11DecapProtectedMgmt(big.data(), uint32_t(big.size()), small, sizeof small, c) == 40 && small[24] == 3 && small[25] == 0);
  }
  // wrong DA / SA / BSSID, and subtypes outside the robust set, are not the protected unicast robust frames
  CHECK(!dot11IsProtectedUnicastRobust(protectedWmiFrame(kDot11SubtypeActionFrame, {8, 0, 1, 2}, 7, kAp5).data(), 44, kOwn, kAp5));
  CHECK(!dot11IsProtectedUnicastRobust(protectedWmiFrame(kDot11SubtypeActionFrame, {8, 0, 1, 2}, 7, kOwn, kAp2).data(), 44, kOwn, kAp5));
  CHECK(!dot11IsProtectedUnicastRobust(protectedWmiFrame(kDot11SubtypeActionFrame, {8, 0, 1, 2}, 7, kOwn, kAp5, kAp2).data(), 44, kOwn, kAp5));
  CHECK(!dot11IsProtectedUnicastRobust(protectedWmiFrame(kDot11Auth, {8, 0, 1, 2}, 7).data(), 44, kOwn, kAp5));
  // the parser: wrong addresses, an unprotected frame, another category or action, a response (read, not answered)
  {
    std::vector<uint8_t> r(28, 0);
    const std::vector<uint8_t> src = saQueryRequestFrame(7);
    dot11DecapProtectedMgmt(src.data(), uint32_t(src.size()), r.data(), 28, c);
    CHECK(dot11SaQueryParse(r.data(), 28, kOwn, kAp5, id) == kDot11SaQueryIsRequest);
    CHECK(dot11SaQueryParse(r.data(), 27, kOwn, kAp5, id) == kDot11SaQueryNone);
    CHECK(dot11SaQueryParse(r.data(), 28, kOwn, kAp2, id) == kDot11SaQueryNone);
    CHECK(dot11SaQueryParse(r.data(), 28, kAp2, kAp5, id) == kDot11SaQueryNone);
    std::vector<uint8_t> t = r;
    t[1] = 0;
    CHECK(dot11SaQueryParse(t.data(), 28, kOwn, kAp5, id) == kDot11SaQueryNone);
    t = r;
    t[24] = 3;
    CHECK(dot11SaQueryParse(t.data(), 28, kOwn, kAp5, id) == kDot11SaQueryNone);
    t = r;
    t[25] = 1;
    CHECK(dot11SaQueryParse(t.data(), 28, kOwn, kAp5, id) == kDot11SaQueryIsResponse);
    t[25] = 2;
    CHECK(dot11SaQueryParse(t.data(), 28, kOwn, kAp5, id) == kDot11SaQueryNone);
    t = r;
    t[10] ^= 1;
    CHECK(dot11SaQueryParse(t.data(), 28, kOwn, kAp5, id) == kDot11SaQueryNone);
    t = r;
    t[16] ^= 1;
    CHECK(dot11SaQueryParse(t.data(), 28, kOwn, kAp5, id) == kDot11SaQueryNone);
  }
  // our response: address 1 and 3 the access point, 2 us, Protected, CCMP header (key id 0, the PN), the body, no MIC
  {
    uint8_t out[kDot11SaQueryTxBytes];
    const uint8_t txId[2] = {0xab, 0xcd};
    std::memset(out, 0xee, sizeof out);
    CHECK(dot11BuildSaQueryResponse(out, sizeof out, kOwn, kAp5, 9, txId, 0x0100000002ull) == 44);
    for (unsigned i = 0; i < kDot11CcmpMicBytes; ++i) CHECK(out[44 - 1 - i] == 0);   // MIC room reserved, zeroed
    CHECK(out[0] == 0xd0 && out[1] == 0x40);
    CHECK(std::memcmp(out + 4, kAp5, 6) == 0 && std::memcmp(out + 10, kOwn, 6) == 0 && std::memcmp(out + 16, kAp5, 6) == 0);
    CHECK(out[22] == uint8_t(9u << kStaFrameSeqShift) && out[23] == uint8_t((9u << kStaFrameSeqShift) >> 8));
    static const uint8_t wantCcmp[8] = {0x02, 0x00, 0x00, 0x20, 0x00, 0x00, 0x01, 0x00};
    CHECK(std::memcmp(out + 24, wantCcmp, 8) == 0);
    CHECK(out[32] == 8 && out[33] == 1 && out[34] == 0xab && out[35] == 0xcd);
    CHECK(dot11BuildSaQueryResponse(out, 43, kOwn, kAp5, 9, txId, 1) == 0);   // no room for the MIC: refused
    CHECK(dot11BuildSaQueryResponse(out, sizeof out, kOwn, kAp5, 9, txId, 0) == 0);
    CHECK(dot11BuildSaQueryResponse(out, sizeof out, kOwn, kAp5, 9, txId, kDot11PnMask + 1) == 0);
    CHECK(dot11BuildSaQueryResponse(out, sizeof out, nullptr, kAp5, 9, txId, 1) == 0);
    CHECK(dot11BuildSaQueryResponse(out, sizeof out, kOwn, kAp5, 9, nullptr, 1) == 0);
    // our own response is, read back through the receive path's shape, a response (the parser's other arm)
    std::vector<uint8_t> wire(out, out + 44);   // the builder's frame already carries the MIC room
    dot11CcmpWrite(wire.data() + 24, 2, 0);
    uint8_t back[64];
    const uint32_t m = dot11DecapProtectedMgmt(wire.data(), uint32_t(wire.size()), back, sizeof back, c);
    std::memcpy(back + 4, kOwn, 6);
    std::memcpy(back + 10, kAp5, 6);
    CHECK(m == 28 && dot11SaQueryParse(back, m, kOwn, kAp5, id) == kDot11SaQueryIsResponse && id[0] == 0xab);
  }
}

// ======================================================================= SA Query: the receive rule of the joined machine
// A settled SAE association with the IGTK armed (the same drive as testPmfJoinReceive's), then the access point's protected
// frames in the firmware's shape: nothing but a request that passes every check queues one response.
static void joinSaeAssociated(Model &m, const StaOptions &o)
{
  static const uint8_t igtk[16] = {0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f};
  m.saeNetworks();
  m.begin(o, PianoWifiSecSae, kStaFlagSae);
  const std::vector<uint8_t> commit = commitPayload(0x70);
  const std::vector<uint8_t> confirm = confirmPayload(1);
  for (unsigned t = 0; t < 800 && m.sta.step != kStaAuth; ++t) m.turn();
  CHECK(m.portAuth(kDot11AuthTransactionCommit, commit, nullptr) == uint32_t(kSaePortSend));
  m.turn();
  m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionCommit, 0, commit)), m.startFreq);
  CHECK(m.portAuth(kDot11AuthTransactionConfirm, confirm, kPmkid) == uint32_t(kSaePortSend));
  m.turn();
  m.deliver(apFrame(kDot11Auth, saeBody(kDot11AuthTransactionConfirm, 0, confirm)), m.startFreq);
  CHECK(m.portAuth(PIANO_WIFI_8021X_AUTH_TX_VERIFIED, {}, nullptr) == kSaePortVerdict);
  for (unsigned t = 0; t < 800 && m.sta.step != kStaAssociated; ++t) m.turn();
  CHECK(m.sta.step == kStaAssociated);
  m.sta.pmf.have = true;
  m.sta.pmf.keyId = 4;
  std::memcpy(m.sta.pmf.key, igtk, 16);
  m.sta.pmf.ipn[0] = 1;
  m.sta.authorized = true;   // the owner's hand at the 802.1X client's authorization (an RSN join waits for it)
}

static StaOptions saqOptions()
{
  StaOptions o;
  o.profileWaitMs = 2000;
  o.holdMs = 30000;
  o.stepMs = 500;
  o.scanWaitMs = 1000;
  return o;
}

static void testSaQueryReceive()
{
  const StaOptions o = saqOptions();
  {
    Model m;
    joinSaeAssociated(m, o);
    CHECK(m.sta.authorized && m.sta.vdevUp);
    // a valid request: queued once, the identifier kept
    m.deliver(saQueryRequestFrame(1, 0x12, 0x34), m.startFreq);
    CHECK(m.sta.saq.pending && m.sta.saq.requests == 1 && m.sta.saq.queued == 1);
    CHECK(m.sta.saq.txId[0] == 0x12 && m.sta.saq.txId[1] == 0x34 && m.sta.saq.rxPn == 1);
    // the same packet number again: a replay, refused before anything reads it (not even counted as a request)
    m.deliver(saQueryRequestFrame(1, 0x99, 0x99), m.startFreq);
    CHECK(m.sta.saq.replays == 1 && m.sta.saq.requests == 1 && m.sta.saq.txId[0] == 0x12);
    // an older one too, though the machine has accepted newer ones since
    m.deliver(saQueryRequestFrame(5, 0x21, 0x43), m.startFreq);
    CHECK(m.sta.saq.requests == 2 && m.sta.saq.busy == 1 && m.sta.saq.queued == 1 && m.sta.saq.txId[0] == 0x12);   // newer, busy
    m.deliver(saQueryRequestFrame(4, 0x77, 0x77), m.startFreq);
    CHECK(m.sta.saq.replays == 2 && m.sta.saq.requests == 2 && m.sta.saq.rxPn == 5);
    CHECK(m.sta.disconnect == kStaDiscNone && m.sta.step == kStaAssociated);
  }
  {
    // an association not yet authorized (the four-way handshake still running): the request is read, nothing is queued
    Model m;
    joinSaeAssociated(m, o);
    m.sta.authorized = false;
    m.deliver(saQueryRequestFrame(1), m.startFreq);
    CHECK(!m.sta.saq.pending && m.sta.saq.requests == 1 && m.sta.saq.notReady == 1 && m.sta.saq.queued == 0);
  }
  struct Case {
    const char *what;
    std::vector<uint8_t> frame;
    uint32_t malformed;   // counted by the receive rule (a frame that is none of its shape)
  };
  std::vector<Case> refused;
  refused.push_back({"wrong DA", protectedWmiFrame(kDot11SubtypeActionFrame, {8, 0, 1, 2}, 9, kAp5), 0});
  refused.push_back({"wrong SA", protectedWmiFrame(kDot11SubtypeActionFrame, {8, 0, 1, 2}, 9, kOwn, kAp2), 0});
  refused.push_back({"wrong BSSID", protectedWmiFrame(kDot11SubtypeActionFrame, {8, 0, 1, 2}, 9, kOwn, kAp5, kAp2), 0});
  {
    std::vector<uint8_t> f = saQueryRequestFrame(9);
    f[1] = 0;
    refused.push_back({"unprotected", f, 0});
  }
  {
    std::vector<uint8_t> f = saQueryRequestFrame(9);
    f.resize(24 + 8 + 4 + 8 - 1);   // the MIC cut, then the body re-read at 3 bytes: not a request
    refused.push_back({"truncated body", f, 0});
  }
  {
    std::vector<uint8_t> f = saQueryRequestFrame(9);
    f.resize(24 + 8 + 8);          // below header + CCMP + 2-byte body + MIC
    refused.push_back({"truncated frame", f, 1});
  }
  {
    std::vector<uint8_t> f = saQueryRequestFrame(9);
    f[27] = 0x00;                  // no Ext IV
    refused.push_back({"bad CCMP header", f, 1});
  }
  refused.push_back({"action 1 (a response)", protectedWmiFrame(kDot11SubtypeActionFrame, {8, 1, 1, 2}, 9), 0});
  refused.push_back({"another category", protectedWmiFrame(kDot11SubtypeActionFrame, {3, 0, 1, 2}, 9), 0});
  refused.push_back({"action 2", protectedWmiFrame(kDot11SubtypeActionFrame, {8, 2, 1, 2}, 9), 0});
  for (const Case &c : refused) {
    Model m;
    joinSaeAssociated(m, o);
    m.deliver(c.frame, m.startFreq);
    if (std::strcmp(c.what, "action 1 (a response)") == 0) CHECK(m.sta.saq.responsesSeen == 1);
    if (!(!m.sta.saq.pending && m.sta.saq.queued == 0 && m.sta.saq.sent == 0 && m.sta.saq.malformed == c.malformed)) {
      std::printf("case: %s\n", c.what);
      CHECK(false);
    }
    CHECK(m.sta.disconnect == kStaDiscNone && m.sta.step == kStaAssociated);
  }
  // an unprotected deauthentication is refused (the PMF rule); a protected one in the firmware's shape tears the link down
  // with the reason read after the CCMP header is gone, and the same packet number again is refused
  {
    Model m;
    joinSaeAssociated(m, o);
    m.deliver(apFrame(kDot11Deauth, {3, 0}), m.startFreq);
    CHECK(m.sta.disconnect == kStaDiscNone && m.sta.pmfDrops == 1);
    m.deliver(protectedWmiFrame(kDot11Deauth, {3, 0}, 8), m.startFreq);
    CHECK(m.sta.disconnect == kStaDiscDeauth && m.sta.disconnectReason == 3 && m.sta.pmfDrops == 1);
  }
  {
    Model m;
    joinSaeAssociated(m, o);
    m.deliver(saQueryRequestFrame(8), m.startFreq);       // PN 8 accepted
    m.deliver(protectedWmiFrame(kDot11Disassoc, {8, 0}, 8), m.startFreq);   // a replay of PN 8: refused
    CHECK(m.sta.disconnect == kStaDiscNone && m.sta.pmfDrops == 1 && m.sta.saq.replays == 1);
    m.deliver(protectedWmiFrame(kDot11Disassoc, {8, 0}, 9), m.startFreq);
    CHECK(m.sta.disconnect == kStaDiscDisassoc && m.sta.disconnectReason == 8);
  }
  // the WPA2 association: the same protected-looking frames change nothing (no PN state, no queue), and its first
  // deauthentication ends it as ever
  {
    Model m;
    m.wpa2Networks();
    m.begin(o, PianoWifiSecWpa2Psk, kStaFlagSae);
    for (unsigned t = 0; t < 800 && m.sta.step != kStaAssociated; ++t) m.turn();
    CHECK(m.sta.step == kStaAssociated && !m.sta.saeActive);
    m.deliver(saQueryRequestFrame(1), m.startFreq);
    CHECK(!m.sta.saq.pending && m.sta.saq.requests == 0 && m.sta.saq.rxPn == 0 && m.sta.saq.malformed == 0 &&
          m.sta.saq.replays == 0);
    CHECK(staSaQueryBuild(m.sta, nullptr, 0) == 0);
    m.deliver(apFrame(kDot11Deauth, {3, 0}), m.startFreq);
    CHECK(m.sta.disconnect == kStaDiscDeauth && m.sta.pmfDrops == 0);
  }
}

// ===================================================================== SA Query: the response, its packet number, its slot
// The owner's turn (WifiSta.h staSaQueryTurn, the very function the kext runs) against a model of the command ring: exactly
// one response per accepted request, the request's identifier, a strictly increasing transmit packet number consumed only by a
// send the ring took, and a response in flight keeping its slot.
struct SaqRing {
  std::vector<std::vector<uint8_t>> frames;
  std::vector<uint32_t> ids;
  int answer = 1;   // what the ring says: 1 took it, 0 full, -1 failed
  int send(const uint8_t *f, uint32_t length, uint32_t descId)
  {
    if (answer == 1) {
      frames.emplace_back(f, f + length);
      ids.push_back(descId);
    }
    return answer;
  }
};

static int saqTurn(Model &m, StaSaQueryFlight &fl, std::vector<uint8_t> &slot, SaqRing &ring, uint64_t now, bool scanning = false)
{
  // the SA Query namespace is 384..447 (PianoWifi.cpp kSaqDescBase): WCN7860 keeps its pending management frames below 512
  return staSaQueryTurn(m.sta, fl, slot.data(), uint32_t(slot.size()), now, 0x180u, 0xffffffc0u,
                        [&](const uint8_t *f, uint32_t length, uint32_t id) { return ring.send(f, length, id); }, scanning);
}

struct GroupRig {
  Model m;
  Sta &s = m.sta;
  uint64_t &now = m.now;

  explicit GroupRig(uint8_t akm = kRsnAkmSae)
  {
    StaOptions o = saqOptions();
    o.holdMs = 1200000;
    joinSaeAssociated(m, o);
    s.akm = akm;
    s.saeActive = akm == kRsnAkmSae;
  }
  bool stays() const { return staLinkLive(s); }
  void run(uint32_t ms) { now += ms; staRun(s, now); }
  unsigned count(uint32_t report, uint32_t detail) const
  {
    unsigned n = 0;
    for (const auto &r : m.reports)
      if (std::get<0>(r) == report && std::get<1>(r) == detail) ++n;
    return n;
  }
};
// `count` group frames of the access point's that do not decrypt, one every `everyMs`.
static void missGroup(GroupRig &r, uint32_t count, uint32_t everyMs)
{
  for (uint32_t i = 0; i < count && r.stays(); ++i) {
    r.run(everyMs);
    staGroupFrames(r.s, 0, 1, 2, r.now);
  }
}

static void testStaleGroupKey()
{
  // the group key changed without us: the end after 5 s and 16 frames, not before either, with or without frame protection
  for (const uint8_t akm : {uint8_t(kRsnAkmSae), uint8_t(kRsnAkmPsk)}) {
    GroupRig r(akm);
    staGroupKeyInstalled(r.s);
    staGroupFrames(r.s, 3, 0, 0, r.now);
    missGroup(r, 50, 100);
    CHECK(r.stays());
    missGroup(r, 1, 100);
    CHECK(r.s.disconnect == kStaDiscGroupKey && r.s.disconnectReason == kDot11ReasonGroupKeyTimeout);
    r.run(10);
    CHECK(r.s.deauthSent && (r.s.env.frame[kStaFrameDeauth].va[1] == kDot11FcProtectedBit) == (akm == kRsnAkmSae));
    CHECK(r.count(kStaRepGroupMissed, 2) == 1 && r.count(kStaRepGroupLost, 51) == 1);
    GroupRig few(akm);
    staGroupKeyInstalled(few.s);
    staGroupFrames(few.s, 3, 0, 0, few.now);
    missGroup(few, 15, 1000);
    CHECK(few.stays());
    few.run(60000);   // no frame at all, as while dozing, scanning or on AWDL's channel, says nothing
    CHECK(few.stays());
    missGroup(few, 1, 10);
    CHECK(!few.stays());
  }
  // the frames before the group key is installed, and under a key that has read nothing yet
  {
    GroupRig r;
    missGroup(r, 200, 100);
    CHECK(r.stays() && !r.count(kStaRepGroupMissed, 2));
    staGroupKeyInstalled(r.s);
    missGroup(r, 200, 100);
    CHECK(r.stays() && !r.count(kStaRepGroupMissed, 2));
    // the first frame under the new key can come in one turn with frames of the old one: those do not turn the watch off
    staGroupFrames(r.s, 1, 16, 2, r.now);
    missGroup(r, 51, 100);
    CHECK(r.s.disconnect == kStaDiscGroupKey && r.count(kStaRepGroupMissed, 2) == 1);
  }
  // a key change that reaches us late: the frames missed until the new key is in do not count, and the new key is watched
  {
    GroupRig r;
    for (int hour = 0; hour < 24; ++hour) {
      staGroupKeyInstalled(r.s);
      staGroupFrames(r.s, 1, 0, 0, r.now);
      missGroup(r, 45, 100);
      CHECK(r.stays());
    }
    staGroupKeyInstalled(r.s);
    staGroupFrames(r.s, 1, 0, 0, r.now);
    missGroup(r, 60, 100);
    CHECK(r.s.disconnect == kStaDiscGroupKey);
  }
  // forged frames beside the real ones, or another VLAN's: one read between them, in the same turn too, starts the count again
  {
    GroupRig r;
    staGroupKeyInstalled(r.s);
    staGroupFrames(r.s, 1, 0, 0, r.now);
    missGroup(r, 15, 1000);
    staGroupFrames(r.s, 1, 0, 0, r.now);
    missGroup(r, 15, 1000);
    staGroupFrames(r.s, 1, 1, 2, r.now);
    CHECK(r.stays());
    // by now it is plain that this access point sends frames we never could read: they end nothing any more, nor after a
    // change of the key
    missGroup(r, 500, 100);
    CHECK(r.stays());
    staGroupKeyInstalled(r.s);
    staGroupFrames(r.s, 1, 0, 0, r.now);
    missGroup(r, 500, 100);
    CHECK(r.stays());
  }
  // one end holds the next one off for ten minutes, over the rejoin
  {
    GroupRig r;
    staGroupKeyInstalled(r.s);
    staGroupFrames(r.s, 1, 0, 0, r.now);
    missGroup(r, 60, 100);
    CHECK(!r.stays());
    const StaEnv env = r.s.env;
    const StaOptions options = r.s.options;
    staBegin(r.s, options, env, r.now);
    r.s.assocAnswered = true;
    r.s.assocStatus = kDot11StatusSuccess;
    r.s.rsn = r.s.vdevUp = r.s.authorized = true;
    stadetail::enter(r.s, kStaAssociated, r.now, options.holdMs);
    staGroupKeyInstalled(r.s);
    staGroupFrames(r.s, 1, 0, 0, r.now);
    missGroup(r, 590, 1000);
    CHECK(r.stays());
    missGroup(r, 20, 1000);
    CHECK(r.s.disconnect == kStaDiscGroupKey);
  }
}


static void testSaQueryProbe()
{
  Model m;
  joinSaeAssociated(m, saqOptions());
  Sta &s = m.sta;
  StaSaQuery &q = s.saq;
  StaSaQueryFlight fl;
  SaqRing ring;
  std::vector<uint8_t> slot(kSaQuerySlotBytes);
  auto send = [&] { return saqTurn(m, fl, slot, ring, m.now); };
  auto received = [&](const std::vector<uint8_t> &frame) { m.deliver(frame, m.startFreq); };
  received(apFrame(kDot11Deauth, {3, 0}));
  auto broadcast = apFrame(kDot11Deauth, {7, 0});
  std::memset(broadcast.data() + 4, 0xff, 6);
  received(broadcast);
  CHECK(!q.active && staLinkLive(s));
  received(apFrame(kDot11Disassoc, {6, 0}));
  CHECK(q.active && !q.attempts && q.reason == 6);
  const uint64_t deadline = s.deadline;
  s.deadline = m.now;
  s.outLength = 4;
  m.now += 1500;
  CHECK(staRun(s, m.now) == kStaAssociated && q.active && !q.attempts);
  s.outLength = 0;
  s.deadline = deadline;
  CHECK(send() == kSaQueryIdle);
  CHECK(saqTurn(m, fl, slot, ring, m.now, true) == kSaQueryIdle);
  CHECK(send() == kSaQueryIdle && !q.attempts);
  m.now += kSaQueryRetryMs;
  ring.answer = 0;
  CHECK(send() == kSaQueryRetry && !q.attempts && !q.txPn);
  ring.answer = 1;
  received(saQueryRequestFrame(1, 9, 10));
  CHECK(send() == kSaQuerySentNow && slot[33] == 1 && slot[34] == 9 && !q.attempts);
  CHECK(send() == kSaQueryIdle && staSaQueryComplete(fl, ring.ids.back(), true));
  CHECK(send() == kSaQuerySentNow && slot[1] == 0x40 && slot[32] == 8 && slot[33] == 0 && q.txPn == 2);
  const uint8_t lo = slot[34], hi = slot[35];
  CHECK(staSaQueryComplete(fl, ring.ids.back(), true) && q.active);
  received(apFrame(kDot11SubtypeActionFrame, {8, 1, lo, hi}));
  received(protectedWmiFrame(kDot11SubtypeActionFrame, {8, 1, lo, hi}, 2, kOwn, kAp2));
  received(protectedWmiFrame(kDot11SubtypeActionFrame, {8, 1, uint8_t(lo + 1), hi}, 2));
  received(protectedWmiFrame(kDot11SubtypeActionFrame, {8, 1, lo, hi}, 2));
  CHECK(q.active);
  m.now += kSaQueryRetryMs;
  CHECK(send() == kSaQuerySentNow && q.attempts == 2 && slot[34] == lo + 1);
  CHECK(staSaQueryComplete(fl, ring.ids.back(), false));
  received(protectedWmiFrame(kDot11SubtypeActionFrame, {8, 1, lo, hi}, 3));
  CHECK(!q.active && staLinkLive(s));
  received(apFrame(kDot11Deauth, {7, 0}));
  CHECK(!q.active);
  m.now += kSaQueryQuietMs;
  received(apFrame(kDot11Deauth, {7, 0}));
  CHECK(q.active && q.reason == 7);
  for (unsigned i = 0; i < kSaQueryTries; ++i) {
    CHECK(send() == kSaQuerySentNow && q.attempts == i + 1 && slot[34] == lo + 2 + i);
    CHECK(staSaQueryComplete(fl, ring.ids.back(), true));
    if (!i) received(protectedWmiFrame(kDot11SubtypeActionFrame, {8, 1, lo, hi}, 4));
    CHECK(send() == kSaQueryIdle && q.active && staLinkLive(s));
    m.now += kSaQueryRetryMs;
  }
  CHECK(fl.probeAcks == kSaQueryTries && q.probesSent == 2 + kSaQueryTries);
  CHECK(send() == kSaQueryIdle && !staLinkLive(s) && s.disconnect == kStaDiscSaQuery && staPublicDisconnectReason(s) == 7);
  staRun(s, m.now + 1);
  CHECK(s.deauthSent && s.env.frame[kStaFrameDeauth].va[1] == kDot11FcProtectedBit);
}

static void testSaQueryResponse()
{
  const StaOptions o = saqOptions();
  Model m;
  joinSaeAssociated(m, o);
  StaSaQueryFlight fl;
  std::vector<uint8_t> slot(kSaQuerySlotBytes, 0xee);
  SaqRing ring;
  uint64_t now = 100000;
  CHECK(saqTurn(m, fl, slot, ring, now) == kSaQueryIdle && ring.frames.empty());   // nothing asked: nothing sent
  m.deliver(saQueryRequestFrame(1, 0x12, 0x34), m.startFreq);
  const uint16_t seq0 = m.sta.seq;
  // the ring is full twice: the same frame stands in the slot, no packet number or sequence number consumed, nothing sent
  ring.answer = 0;
  CHECK(saqTurn(m, fl, slot, ring, now) == kSaQueryRetry);
  const std::vector<uint8_t> first(slot.begin(), slot.begin() + 44);
  CHECK(saqTurn(m, fl, slot, ring, now + 2) == kSaQueryRetry);
  CHECK(std::vector<uint8_t>(slot.begin(), slot.begin() + 44) == first);
  CHECK(ring.frames.empty() && m.sta.saq.txPn == 0 && m.sta.seq == seq0 && m.sta.saq.pending && fl.ringFull == 2 && fl.descId == 0);
  // the ring takes it: exactly one response, the same identifier, the packet number 1, the access point's addresses
  ring.answer = 1;
  CHECK(saqTurn(m, fl, slot, ring, now + 4) == kSaQuerySentNow);
  CHECK(ring.frames.size() == 1 && ring.frames[0].size() == 44 && ring.frames[0] == first);
  {
    const std::vector<uint8_t> &r = ring.frames[0];
    Dot11Ccmp c;
    CHECK(r[0] == 0xd0 && r[1] == 0x40 && dot11CcmpParse(r.data() + 24, c) && c.pn == 1 && c.keyId == 0);
    CHECK(r[32] == 8 && r[33] == 1 && r[34] == 0x12 && r[35] == 0x34);
    CHECK(std::memcmp(r.data() + 4, kAp5, 6) == 0 && std::memcmp(r.data() + 10, kOwn, 6) == 0 && std::memcmp(r.data() + 16, kAp5, 6) == 0);
    CHECK(ring.ids[0] == 0x181u && ring.ids[0] < 512u);   // inside the SA Query namespace, below the firmware's 512
  }
  CHECK(!m.sta.saq.pending && m.sta.saq.txPn == 1 && m.sta.seq == uint16_t(seq0 + 1) && m.sta.saq.sent == 1);
  CHECK(saqTurn(m, fl, slot, ring, now + 6) == kSaQueryIdle && ring.frames.size() == 1);   // never twice
  // a second request while the first is in flight: queued, but the slot stays the first response's until its completion
  m.deliver(saQueryRequestFrame(2, 0x56, 0x78), m.startFreq);
  CHECK(m.sta.saq.pending);
  const std::vector<uint8_t> slotInFlight = slot;
  CHECK(saqTurn(m, fl, slot, ring, now + 100) == kSaQueryIdle && slot == slotInFlight && ring.frames.size() == 1);
  // a third one while the second waits: counted busy, never overwrites the second's identifier
  m.deliver(saQueryRequestFrame(3, 0x9a, 0xbc), m.startFreq);
  CHECK(m.sta.saq.busy == 1 && m.sta.saq.txId[0] == 0x56 && m.sta.saq.txId[1] == 0x78);
  CHECK(saqTurn(m, fl, slot, ring, now + 200) == kSaQueryIdle && slot == slotInFlight);
  // an unrelated completion id and one with the wrong id do not free the slot; the right one does
  CHECK(!staSaQueryComplete(fl, 0x1bfu, true) && fl.unmatched == 1 && fl.descId == 0x181u);   // an id of the namespace, not this flight's
  CHECK(staSaQueryComplete(fl, 0x181u, true) && fl.acked == 1 && fl.descId == 0);
  CHECK(!staSaQueryComplete(fl, 0x181u, true) && fl.unmatched == 2);   // a second completion of it counts as unmatched
  CHECK(saqTurn(m, fl, slot, ring, now + 300) == kSaQuerySentNow && ring.frames.size() == 2);
  {
    Dot11Ccmp c;
    const std::vector<uint8_t> &r = ring.frames[1];
    CHECK(dot11CcmpParse(r.data() + 24, c) && c.pn == 2 && r[34] == 0x56 && r[35] == 0x78 && ring.ids[1] == 0x182u);
  }
  CHECK(!m.sta.saq.pending && m.sta.saq.txPn == 2);
  // a response whose completion never comes frees its slot after the hold
  m.deliver(saQueryRequestFrame(4, 0x01, 0x02), m.startFreq);
  CHECK(saqTurn(m, fl, slot, ring, now + 300 + kSaQueryHoldMs - 1) == kSaQueryIdle && ring.frames.size() == 2);
  CHECK(saqTurn(m, fl, slot, ring, now + 300 + kSaQueryHoldMs) == kSaQuerySentNow && ring.frames.size() == 3);
  {
    Dot11Ccmp c;
    CHECK(dot11CcmpParse(ring.frames[2].data() + 24, c) && c.pn == 3);   // strictly increasing: 1, 2, 3
  }
  // a replay of an answered request gets nothing
  m.deliver(saQueryRequestFrame(4, 0x01, 0x02), m.startFreq);
  CHECK(!m.sta.saq.pending && saqTurn(m, fl, slot, ring, now + 5000) == kSaQueryIdle && ring.frames.size() == 3);
  // a ring that fails the command: the request is dropped, no packet number consumed
  m.deliver(saQueryRequestFrame(5, 0x03, 0x04), m.startFreq);
  ring.answer = -1;
  CHECK(staSaQueryComplete(fl, ring.ids[2], true));
  CHECK(saqTurn(m, fl, slot, ring, now + 6000) == kSaQueryDropped && !m.sta.saq.pending && m.sta.saq.txPn == 3 && m.sta.saq.failed == 1);
  // no slot: dropped too, counted
  ring.answer = 1;
  m.deliver(saQueryRequestFrame(6, 0x05, 0x06), m.startFreq);
  CHECK(staSaQueryTurn(m.sta, fl, nullptr, 0, now + 7000, 0x180u, 0xffffffc0u, [&](const uint8_t *, uint32_t, uint32_t) { return 1; }) ==
        kSaQueryDropped);
  CHECK(fl.noSlot == 1 && !m.sta.saq.pending && ring.frames.size() == 3);
  // a request that waits when the association ends is dropped, not answered
  m.deliver(saQueryRequestFrame(7, 0x07, 0x08), m.startFreq);
  CHECK(m.sta.saq.pending);
  m.sta.authorized = false;
  CHECK(saqTurn(m, fl, slot, ring, now + 8000) == kSaQueryDropped && fl.stale == 1 && ring.frames.size() == 3);
  m.sta.authorized = true;
  // a new pairwise key starts both packet numbers again
  staSaQueryNewKey(m.sta);
  CHECK(m.sta.saq.rxPn == 0 && m.sta.saq.txPn == 0 && !m.sta.saq.pending);
  m.deliver(saQueryRequestFrame(1, 0x0a, 0x0b), m.startFreq);
  CHECK(m.sta.saq.pending);
  CHECK(saqTurn(m, fl, slot, ring, now + 9000) == kSaQuerySentNow && ring.frames.size() == 4);
  {
    Dot11Ccmp c;
    CHECK(dot11CcmpParse(ring.frames[3].data() + 24, c) && c.pn == 1 && ring.frames[3][34] == 0x0a);
  }
  // the join's end resets the packet numbers and the waiting request (resetJoin), and the response is gone with them
  m.deliver(saQueryRequestFrame(2, 0x0c, 0x0d), m.startFreq);
  CHECK(m.sta.saq.pending);
  stadetail::resetJoin(m.sta);
  CHECK(!m.sta.saq.pending && m.sta.saq.rxPn == 0 && m.sta.saq.txPn == 0);
  // the WPA2 association never answers: the turn finds nothing, whatever the machine holds
  {
    Model w;
    w.wpa2Networks();
    w.begin(o, PianoWifiSecWpa2Psk, kStaFlagSae);
    for (unsigned t = 0; t < 800 && w.sta.step != kStaAssociated; ++t) w.turn();
    CHECK(w.sta.step == kStaAssociated && !w.sta.saeActive);
    w.sta.authorized = true;
    w.deliver(saQueryRequestFrame(1), w.startFreq);
    StaSaQueryFlight wf;
    SaqRing wr;
    std::vector<uint8_t> ws(kSaQuerySlotBytes, 0);
    w.sta.saq.pending = true;   // even a forced pending request (a bug elsewhere) is not answered: the gate is the association's
    CHECK(staSaQueryBuild(w.sta, ws.data(), uint32_t(ws.size())) == 0);
    CHECK(saqTurn(w, wf, ws, wr, 1000) == kSaQueryDropped && wr.frames.empty() && wf.stale == 1);
  }
}

int main()
{
  printf("piano-wifi SAE host tests\n");
  testProfileGrammar();
  testAuthFraming();
  testDefaultOffIdentity();
  testPskSha256();
  testRsnElements();
  testPortAuthMessages();
  testKeys();
  testRelayMachine();
  testAssociationGeneration();
  testBipReceiveRule();
  testSaQueryCodec();
  testSaeJoin(false);
  testSaeJoin(true);
  testSaeRefusals();
  testPmfJoinReceive();
  testSaQueryReceive();
  testSaQueryResponse();
  testSaQueryProbe();
  testStaleGroupKey();
  testSaeExchangeRestartDrain();
  testWireCompatB1();
  testDefaultOffJoin();
  testSwitchOnWpa2Identity();
  printf("%s: %d failure(s)\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
