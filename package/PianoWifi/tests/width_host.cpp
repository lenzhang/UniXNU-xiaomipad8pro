// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of 20261201-wifi-160: the VHT capability element's supported-channel-width set (WifiHtVht.h, WifiDot11.h), the
// firmware's 160 MHz peer flag (WifiHw.h, WifiHtVht.h), the scan channel list's allowances and centres (WifiAssoc.h), and
// the width and the real link rate reaching macOS (WifiAssocSnapshot.h v4, WifiApple80211.h) — with the A/B half: the same
// 160 MHz network joined as 80 MHz when machdep.piano_wifi_160mhz is off, the element unchanged in both.
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. width_host.cpp -o /tmp/width_host && /tmp/width_host
#include <cstdio>
#include <cstring>
#include "WifiApple80211.h"
#include "WifiAssoc.h"
#include "WifiDot11.h"
#include "WifiHtVht.h"

using namespace pianowifi;
using namespace pianowifi::a80211;
static int failures;
#define CHECK(x)                                                         \
  do {                                                                   \
    if (!(x)) {                                                          \
      ++failures;                                                        \
      std::printf("width_host: FAILED %s (line %d)\n", #x, __LINE__);    \
    }                                                                    \
  } while (0)

// The command id of a WMI message (assoc_host.cpp's helper, same reading).
static uint32_t commandOf(const uint8_t *message) { return wmiGet(message, 0) & kWmiCmdIdMask; }

static void wr16(uint8_t *at, uint32_t v) { at[0] = uint8_t(v); at[1] = uint8_t(v >> 8); }

// An access point of channel 36, 160 MHz (VHT operation width 2, centre segment 50: 5250 MHz), HT 40 above, WMM, two streams.
static ScanEntry wideAp()
{
  ScanEntry e;
  e.channel = 36;
  e.freq = 5180;
  e.htCapSeen = e.htOpSeen = e.vhtCapSeen = e.vhtOpSeen = e.wmm = true;
  const uint16_t htCap = kDot11HtCapLdpc | kDot11HtCap40 | kDot11HtCapSmPsDisabled | kDot11HtCapSgi20 | kDot11HtCapSgi40;
  e.htCap[0] = uint8_t(htCap);
  e.htCap[1] = uint8_t(htCap >> 8);
  e.htCap[2] = 0x17;
  e.htCap[3] = 0xff;
  e.htCap[4] = 0xff;
  e.htOp[0] = 36;
  e.htOp[1] = 0x05;               // secondary above
  const uint32_t vhtCap = 0x33ca79f6;   // the fixture AP's own caps (the console's, CON:5229)
  for (int i = 0; i < 4; ++i) e.vhtCap[i] = uint8_t(vhtCap >> (8 * i));
  e.vhtCap[4] = 0xea;
  e.vhtCap[5] = 0xff;
  e.vhtCap[8] = 0xea;
  e.vhtCap[9] = 0xff;
  e.vhtOp[0] = 2;                 // 160 MHz
  e.vhtOp[1] = 50;                // the 160 MHz's own centre segment: 5250 MHz
  return e;
}

// A domain much like CN's (the console's rules; merged width 200 MHz across 5150-5350, the domain's own maximum 160).
static RegDomain cnRules()
{
  RegDomain cn;
  cn.seen = true;
  cn.maxBw5 = 160;
  cn.rules24 = 1;
  cn.rules5 = 3;
  cn.rule[cn.ruleCount++] = RegRule{2412, 2472, 40, 20, 0};
  cn.rule[cn.ruleCount++] = RegRule{5150, 5250, 80, 23, 0};
  cn.rule[cn.ruleCount++] = RegRule{5250, 5350, 80, 20, kRegRuleFlagRadar};
  cn.rule[cn.ruleCount++] = RegRule{5735, 5835, 80, 33, 0};
  return cn;
}

int main()
{
  // The VHT request advertises 80 MHz at width set 0, adding contiguous 160 MHz with width set 1.
  {
    const uint32_t width = (kOwnVhtCap >> kDot11VhtCapWidthShift) & 3;
    CHECK(width == 0);
    CHECK((kOwnVhtCap & kDot11VhtCapSgi80) != 0);   // the 80 MHz short guard interval stands with 80 MHz advertised
    // the constant kOwnVhtCap, read as the element carries it: low half then high half
    CHECK((kOwnVhtCap & 0xffff) == 0x0130 && (kOwnVhtCap >> 16) == 0x0180);

    ScanEntry ap = wideAp();
    ap.capability = 0x0111;   // ESS, privacy, spectrum management
    ap.rates[0] = 0x8c;
    ap.rateCount = 1;
    const uint8_t own[6] = {0x02, 0x50, 0x49, 0x41, 0x4e, 0x04}, bssid[6] = {0x3c, 1, 2, 3, 4, 5};
    const uint8_t ssid[4] = {'w', 'i', 'd', 'e'};
    AssocRequest r;
    r.own = own;
    r.bssid = bssid;
    r.ssid = ssid;
    r.ssidLength = 4;
    r.band5 = true;
    r.net = &ap;
    r.rsn = true;
    r.ht = r.vht = r.wmm = true;
    uint8_t f[512] = {};
    const uint32_t len = dot11BuildAssocRequest(f, sizeof f, r);
    CHECK(len > 0);
    // find the VHT element: the elements start after the frame header and the fixed fields, after RSN and the HT capability
    const uint8_t *at = nullptr;
    for (uint32_t i = kDot11HeaderBytes + 4; i + 1 < len; ) {
      const uint8_t eid = f[i];
      if (eid == kDot11ElementVhtCap && f[i + 1] == kDot11VhtCapBytes) { at = f + i; break; }
      i += 2 + f[i + 1];
    }
    CHECK(at != nullptr);
    if (at) {
      const uint8_t *body = at + 2;
      CHECK(((body[0] >> 2) & 3) == 0);
      CHECK((body[0] | body[1] << 8) == uint16_t(kOwnVhtCap & 0xffff));
      CHECK((body[2] | body[3] << 8) == uint16_t(kOwnVhtCap >> 16));
    }
    uint8_t f2[512] = {};
    r.vht160 = true;
    const uint32_t len2 = dot11BuildAssocRequest(f2, sizeof f2, r);
    CHECK(len2 == len && at && (f2[at - f + 2] ^ f[at - f + 2]) == kDot11VhtCapWidth160);
  }
  // ---- the peer's 160 MHz flag: the firmware's own, not the 80 MHz one re-used (rank 3)
  {
    const RegDomain reg = cnRules();
    const PhyWish160 on = {true, &reg, false};
    ScanEntry ap = wideAp();
    const PhyChoice w160 = phyChoose(ap, kPhyVht, 2, true, 5180, on);
    CHECK(w160.bw160 && !w160.bw80 && w160.phyMode == kWmiModeVht160 && w160.centerFreq == 5250);
    CHECK((w160.peerFlags & kWmiPeerFlag160) && !(w160.peerFlags & kWmiPeerFlag80));
    CHECK(kWmiPeerFlag160 == 0x40000000);   // the firmware's WMI_PEER_160MHZ (reference ath12k wmi.h:1235)
    // the switch off (A/B): the same network joins as 80 MHz and keeps the 80 MHz flag only
    const PhyChoice off = phyChoose(ap, kPhyVht, 2, true, 5180);
    CHECK(off.bw80 && !off.bw160 && off.phyMode == kWmiModeVht80);
    CHECK((off.peerFlags & kWmiPeerFlag80) && !(off.peerFlags & kWmiPeerFlag160));
    // the peer's association command, read back the way the firmware reads it
    PeerAssoc a;
    a.vdevId = 0;
    a.aid = 20;
    a.qos = true;
    a.htFlags = w160.peerFlags;
    a.vht = true;
    a.phyMode = w160.phyMode;
    a.legacyRateCount = 1;
    for (uint32_t i = 0; i < 8; ++i) a.htRates[i] = uint8_t(i);   // the firmware refuses an HT peer without rates
    a.htRateCount = 8;
    uint8_t buf[1024] = {};
    WmiWriter w;
    const uint32_t n = assocBuildPeerAssoc(w, buf, sizeof buf, a);
    CHECK(n > 0);
    uint32_t size = 0;
    const uint8_t *cmd = wmiFind(buf + kWmiCmdHeaderBytes, n - kWmiCmdHeaderBytes, kWmiTagPeerAssocCmd, &size);
    CHECK(cmd && (wmiGet(cmd, 5) & kWmiPeerFlag160) && !(wmiGet(cmd, 5) & kWmiPeerFlag80));
    CHECK(cmd && wmiGet(cmd, 14) == kWmiModeVht160);
  }
  // ---- ledger 18 (2026-12-07): the HE join keeps this VHT lane's 80 MHz even when the chip's HE PHY capability 0 does
  // not name it — the firmware's own service-ready-ext word (the fixture's 0x2c32263b, byte 0 0x3b: 40 MHz in 2 GHz,
  // 160 and 80+80 in 5 GHz, the 40/80-in-5-GHz bit absent). The reference composes the 80 MHz chandef from the network's
  // VHT operation; the HE width words decide only 160 MHz and 80+80.
  {
    ScanEntry ap = wideAp();
    ap.vhtOp[0] = 1;              // an 80 MHz network: width 1 at its centre segment, channel 42 (5210 MHz)
    ap.vhtOp[1] = 42;
    uint8_t cap[25] = {};         // MAC 6 + PHY 11 + the 8-byte set (the network names 160)
    cap[0] = 0x06;
    cap[6] = uint8_t(kDot11HeWidth40In2G | kDot11HeWidth4080In5G | kDot11HeWidth160In5G);
    wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes, 0xffaa);
    wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 2, 0xfff4);
    wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 4, 0xffaa);
    wr16(cap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + 6, 0xfff4);
    ap.heCapSeen = true;
    ap.heCapLength = uint8_t(sizeof cap);
    for (uint32_t i = 0; i < sizeof cap; ++i) ap.heCap[i] = cap[i];
    uint8_t op[6] = {0x2d, 0x00, 0xff, 0xfb, 0x00, 0x00};   // its own width unnamed: the VHT operation carries it
    ap.heOpSeen = true;
    ap.heOpLength = uint8_t(sizeof op);
    for (uint32_t i = 0; i < sizeof op; ++i) ap.heOp[i] = op[i];
    WmiHeCaps own;
    own.seen = true;
    own.cap5g = 0x00030062u;      // the firmware's own words, as the service-ready-ext fixture sends them
    own.phy5g[0] = 0x2c32263bu;   // byte 0 0x3b: the intersection can never name 40/80 MHz in 5 GHz
    own.phy5g[1] = 0x0c1e1c0eu;
    own.phy5g[2] = 0x000000c1u;
    own.ppet5g.numssM1 = 1;
    own.ppet5g.ruMask = 0xf;
    const PhyChoice he = phyChoose(ap, kPhyVht, 2, true, 5180, PhyWish160{}, HeWish{true, false, false, &own, nullptr});
    CHECK(he.kind == pianowifi::kPhyHe && he.he && he.bw80 && !he.bw160);
    CHECK(he.phyMode == kWmiModeHe80 && kWmiModeHe80 == 18u);
    CHECK(he.centerFreq == 5210);
    CHECK(he.heAdvPhy[0] == kDot11HeWidth4080In5G && he.heAdvMcsBytes == 4);
    CHECK((he.peerFlags & kWmiPeerFlagHe) && (he.peerFlags & kWmiPeerFlag80) && (he.peerFlags & kWmiPeerFlagVht));
    // Revised signalling names both the primary 80 MHz segment and the full 160 MHz segment.
    ScanEntry wide = ap;
    wide.vhtOp[2] = 50;
    const RegDomain reg = cnRules();
    own.nssRatio160 = 1;  // enabled, half the 80 MHz stream count
    const HeWish heWish{true, false, true, &own, &reg};
    const PhyChoice he160 = phyChoose(wide, kPhyVht, 2, true, 5180, PhyWish160{true, &reg}, heWish);
    CHECK(he160.kind == pianowifi::kPhyHe && he160.bw160 && he160.phyMode == kWmiModeHe160);
    CHECK(he160.centerFreq == 5250 && he160.spanRadar);
    CHECK(he160.heAdvPhy[0] == (kDot11HeWidth4080In5G | kDot11HeWidth160In5G));
    CHECK(he160.heAdvMcsBytes == 8 && phydetail::get16(he160.heAdvMcs + 4) == 0xfffe);
    CHECK(he160.heMcsCount == 2 && he160.nss160 == 1);
    CHECK((he160.peerFlags & kWmiPeerFlag40) && (he160.rateCaps & kWmiRcCw40));
    CHECK(he160.heMcsRx[1] == 0xfffe && he160.heMcsTx[1] == 0xfffc);
    CHECK((he160.peerFlags & kWmiPeerFlag160) && !(he160.peerFlags & kWmiPeerFlag80));

    ScanEntry upperPrimary = wide;
    upperPrimary.vhtOp[1] = 58;
    const PhyChoice upper = phyChoose(upperPrimary, kPhyVht, 2, true, 5300, PhyWish160{true, &reg}, heWish);
    CHECK(upper.bw160 && upper.centerFreq == 5250);
    const PhyChoice upper80 = phyChoose(upperPrimary, kPhyVht, 2, true, 5300, PhyWish160{false, &reg});
    CHECK(upper80.bw80 && upper80.centerFreq == 5290 && upper80.spanRadar);
    const PhyChoice wrongPrimary = phyChoose(wide, kPhyVht, 2, true, 5300, PhyWish160{true, &reg}, heWish);
    CHECK(!wrongPrimary.bw160 && !wrongPrimary.bw80);

    ScanEntry empty160 = wide;
    wr16(empty160.heCap + kDot11HeCapMinBytes + 2, 0xffff);
    const PhyChoice noTxMap = phyChoose(empty160, kPhyVht, 2, true, 5180, PhyWish160{true, &reg}, heWish);
    CHECK(noTxMap.bw80 && !noTxMap.bw160 && noTxMap.heMcsCount == 1 && noTxMap.heAdvMcsBytes == 4);
    CHECK(noTxMap.heAdvPhy[0] == kDot11HeWidth4080In5G);
    CHECK(!(noTxMap.heAdvPhy[5] & kDot11HePhyCap5SndDimAbove80Mask));
    CHECK(!(noTxMap.heAdvPhy[7] & kDot11HePhyCap7StbcAbove80Mask));
    CHECK(!(noTxMap.heAdvPhy[8] & kDot11HePhyCap8PpduIn160Mask));
    CHECK((noTxMap.peerFlags & kWmiPeerFlag80) && !(noTxMap.peerFlags & kWmiPeerFlag160));
    CHECK((noTxMap.heCapPhy[0] & kDot11HeWidth160In5G) == 0);

    RegDomain primaryOnly = reg;
    primaryOnly.rule[1].endKhz = 5190;
    const PhyChoice narrow = phyChoose(wide, kPhyVht, 2, true, 5180, PhyWish160{true, &primaryOnly},
                                       HeWish{true, false, true, &own, &primaryOnly});
    CHECK(narrow.phyMode == kWmiModeHe20 && !narrow.bw40 && !narrow.bw80 && !narrow.bw160);
    CHECK(!(narrow.peerFlags & (kWmiPeerFlag40 | kWmiPeerFlag80 | kWmiPeerFlag160)));
    ScanEntry noName = wide;
    noName.heCap[6] = uint8_t(kDot11HeWidth40In2G | kDot11HeWidth4080In5G);   // the network names no 160
    const PhyChoice refused = phyChoose(noName, kPhyVht, 2, true, 5180, PhyWish160{}, HeWish{true, false, true, &own, &reg});
    CHECK(refused.kind == pianowifi::kPhyHe && !refused.bw160 && refused.bw80);
    CHECK(!(refused.peerFlags & kWmiPeerFlag160) && (refused.peerFlags & kWmiPeerFlag80));
    CHECK(refused.phyMode == kWmiModeHe80 && refused.centerFreq == 5210);
  }
  // ---- the scan channel list: the allowances and the centres (rank 4)
  {
    const RegDomain reg = cnRules();
    ChanList list;
    chanListBuild(list, reg, true);
    CHECK(list.count > 0);
    for (uint32_t i = 0; i < list.count; ++i) {
      CHECK((list.entry[i].info & kWmiChanInfoAllowHt) && (list.entry[i].info & kWmiChanInfoAllowVht));
      CHECK(list.entry[i].center1 == list.entry[i].freq);   // the reference's cfreq1: a 20 MHz channel is its own centre
      CHECK(list.entry[i].center2 == 0);
      CHECK((list.entry[i].info & kWmiChanInfoModeMask) == (list.entry[i].freq >= 4900 ? kWmiModeLegacy5 : kWmiModeLegacy24));
    }
    // the fallback list carries them too
    ChanList fallback;
    chanListFallback(fallback, true);
    CHECK(fallback.count == kAssocChannelCount);
    for (uint32_t i = 0; i < fallback.count; ++i)
      CHECK((fallback.entry[i].info & kWmiChanInfoAllowHt) && (fallback.entry[i].info & kWmiChanInfoAllowVht) &&
            fallback.entry[i].center1 == fallback.entry[i].freq);
    // the command on the wire
    uint8_t buffer[2048] = {};
    WmiWriter w;
    const uint32_t length = assocBuildChanList(w, buffer, sizeof buffer, list, false);
    CHECK(length && commandOf(buffer) == uint32_t(kWmiCmdScanChanList));
    uint32_t size = 0;
    const uint32_t stride = kWmiTlvHeaderBytes + kWmiChannelWords * 4;
    const uint8_t *array = wmiFind(buffer + kWmiCmdHeaderBytes, length - kWmiCmdHeaderBytes, kWmiTagArrayStruct, &size);
    CHECK(array && size == list.count * stride);
    if (array)
      for (uint32_t i = 0; i < list.count; ++i) {
        const uint8_t *fields = array + i * stride + kWmiTlvHeaderBytes;
        CHECK(wmiGet(fields, 0) == list.entry[i].freq && wmiGet(fields, 1) == list.entry[i].center1);
        CHECK(wmiGet(fields, 2) == list.entry[i].center2 && wmiGet(fields, 3) == list.entry[i].info);
        CHECK((wmiGet(fields, 3) & kWmiChanInfoAllowHt) && (wmiGet(fields, 3) & kWmiChanInfoAllowVht));
      }
  }
  // ---- the width and the real rate reaching macOS (rank 5): snapshot v4 -> Association -> the channel flags
  {
    piano_wifi_assoc_snapshot raw{};
    raw.version = PIANO_WIFI_ASSOC_SNAPSHOT_VERSION;
    raw.associated = raw.authorized = 1;
    raw.channel = 36;
    raw.frequency_mhz = 5180;
    raw.reserved = 2;   // the PHY kind: VHT
    raw.channel_width_mhz = 160;
    raw.rate_mbps = 866;   // the firmware's last transmit rate (the counters, published in Mbps)
    const Association a = associationFromSnapshot(raw);
    CHECK(a.vht && a.channelWidthMhz == 160 && a.rate == 866);
    // the channel flags the answer carries, by width
    Channel c{};
    fillChannel(c, 5180, 36, 160);
    CHECK(c.flags == (kChan160MHz | kChan5GHz) && c.channel == 36);
    fillChannel(c, 5180, 36, 80);
    CHECK(c.flags == (kChan80MHz | kChan5GHz));
    fillChannel(c, 5190, 38, 40);
    CHECK(c.flags == (kChan40MHz | kChan5GHz));
    fillChannel(c, 2437, 6, 0);   // not stated: 20 MHz (wdutil's /20 stays for a link that never said a width)
    CHECK(c.flags == (kChan20MHz | kChan2GHz));
    fillChannel(c, 5180, 36);     // the scan list's entries: 20 MHz channels, unchanged
    CHECK(c.flags == (kChan20MHz | kChan5GHz));
    // a legacy (2.4 GHz HT) association still reads 20 MHz
    piano_wifi_assoc_snapshot legacy{};
    legacy.version = PIANO_WIFI_ASSOC_SNAPSHOT_VERSION;
    legacy.associated = legacy.authorized = 1;
    legacy.channel = 6;
    legacy.frequency_mhz = 2437;
    legacy.reserved = 1;   // HT
    legacy.channel_width_mhz = 20;
    const Association l = associationFromSnapshot(legacy);
    CHECK(!l.vht && l.channelWidthMhz == 20);
    // A/B: the same join the switch sent to 80 MHz publishes width 80 for the comparison
    piano_wifi_assoc_snapshot ab = raw;
    ab.channel_width_mhz = 80;
    CHECK(associationFromSnapshot(ab).channelWidthMhz == 80);
  }
  std::printf(failures ? "width_host: %d check(s) failed\n" : "width_host: all passed\n", failures);
  return failures ? 1 : 0;
}
