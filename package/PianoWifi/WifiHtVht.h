// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi station PHY choice and capabilities. The BSS operation elements, regulatory
// rules and firmware capabilities select the channel, WMI peer fields and association IEs.
#pragma once
#include <stdint.h>
#include "WifiHw.h"
#include "WifiWmi.h"
#include "WifiAssoc.h"   // the regulatory event the 160 MHz wish is checked against (WifiAssoc.h has none of this header)

namespace pianowifi {

// Station capabilities for the association request. VHT width set 0 already includes 80 MHz;
// width set 1 adds contiguous 160 MHz.
constexpr uint16_t kOwnHtCap = kDot11HtCapLdpc | kDot11HtCap40 | kDot11HtCapSmPsDisabled | kDot11HtCapSgi20 | kDot11HtCapSgi40 |
                               (1u << kDot11HtCapRxStbcShift);
constexpr uint8_t kOwnAmpduParams = 0x03;   // the largest A-MPDU 2^(13+3)-1 bytes, no minimum spacing
constexpr uint32_t kOwnVhtCap = kDot11VhtCapRxLdpc | kDot11VhtCapSgi80 | kDot11VhtCapRxStbc1 | (3u << kDot11VhtCapAmpduShift);
// The same from the chip's own word: how long an MPDU (so an A-MSDU, in HE too) and an A-MPDU it takes, and the receive
// features this station has a use for. The access point aggregates up to what is said here.
inline uint32_t ownVhtCap(uint32_t firmware)
{
  if (!firmware) return kOwnVhtCap;
  uint32_t cap = firmware & (kDot11VhtCapMaxMpduMask | kDot11VhtCapRxLdpc | kDot11VhtCapSgi80 | kDot11VhtCapAmpduMask);
  if ((cap & kDot11VhtCapMaxMpduMask) == 3) --cap;   // 3 is reserved
  if (firmware & kDot11VhtCapRxStbcMask) cap |= kDot11VhtCapRxStbc1;
  return cap;
}
constexpr uint16_t kOwnVhtMcsMap = 0xfffa;  // streams 1 and 2: MCS 0-9; 3-8: none

enum PhyKind : uint32_t { kPhyLegacy = 0, kPhyHt = 1, kPhyVht = 2, kPhyHe = 3 };   // wifi6-he: 3 is HE

struct PhyChoice {
  uint32_t kind = kPhyLegacy;       // what is used (the wish limited by the network and the band)
  bool qos = false, bw40 = false, bw80 = false, bw160 = false, ht40Above = false;
  bool spanRadar = false;           // the wide span has a radar or other passive-only subchannel
  uint32_t phyMode = kWmiModeLegacy5;
  uint32_t centerFreq = 0;          // the operating width's centre (0: the channel's own)
  uint32_t peerFlags = 0, htCaps = 0, maxMpdu = 0, mpduDensity = 0, rateCaps = 0, nss = 1, vhtCaps = 0;
  uint8_t htRates[16] = {};
  uint32_t htRateCount = 0;
  // the VHT rate set as the firmware reads it (its "receive" is the peer's transmit: the field names are the wire's)
  uint32_t vhtRxMaxRate = 0, vhtRxMcs = 0, vhtTxMaxRate = 0, vhtTxMcs = 0;
  const char *why = "";             // why the wish was cut down (the log says it)
  // wifi6-he: the HE association's pieces. `he` set: the peer association carries the words below (WifiAssoc.h PeerAssoc), the
  // association request carries the advertised capability (element 255, extension 35, the width set masked as the reference
  // masks it for a station), and the network's HE operation's low 24 bits go out as the peer's heOps.
  bool he = false;
  uint32_t heCapInfo = 0, heCapInfoExt = 0, heCapInfoInternal = 0;
  uint32_t heCapPhy[3] = {};
  uint32_t heOps = 0;
  uint32_t nss160 = 0, heMcsCount = 0;                                  // the HE rate-set entries (1: 80 MHz, 2: 160 behind it)
  uint32_t heMcsRx[kWmiHeRateSetsMax] = {}, heMcsTx[kWmiHeRateSetsMax] = {};
  WmiHePpe hePeerPpe;                                       // the network's PPE thresholds, from its capability element
  // our own capability, read for the association request: MAC 6 bytes, PHY 11, the MCS-NSS set 4, PPE when present
  uint8_t heAdvMac[kDot11HeCapMacBytes] = {}, heAdvPhy[kDot11HeCapPhyBytes] = {}, heAdvMcs[kDot11HeAdvMcsMaxBytes] = {};
  uint32_t heAdvMcsBytes = 0;                     // 4, or 8 when the masked width set keeps 160 (the set is variable)
  uint8_t heAdvPpe[kDot11HePpeMaxBytes] = {};
  uint32_t heAdvPpeBytes = 0;
};

// Enable HE with the radio's WMI capabilities. HE160 shares the VHT160 switch and domain.
struct HeWish {
  bool enabled = false, validated = false, he160 = false;
  const WmiHeCaps *own = nullptr;
  const RegDomain *reg = nullptr;
};

// Permit contiguous 160 MHz where the regulatory domain allows the full channel.
struct PhyWish160 {
  bool enabled = false;
  const RegDomain *reg = nullptr;
  bool validated = false;           // read the rules the way the validated snapshot does (band and flag checks)
};

namespace phydetail {
inline uint16_t get16(const uint8_t *p) { return uint16_t(p[0] | p[1] << 8); }
inline uint32_t get32(const uint8_t *p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
// The HT minimum MPDU spacing code (0-7) in microseconds, as the firmware takes it.
inline uint32_t densityUs(uint32_t code)
{
  static const uint8_t kUs[8] = {0, 1, 1, 1, 2, 4, 8, 16};
  return kUs[code & 7];
}
// A VHT MCS map limited to this station's (the lower of the two per stream; 3 is "none").
inline uint16_t vhtLimit(uint16_t theirs, uint16_t ours)
{
  uint16_t out = 0;
  for (unsigned s = 0; s < 8; ++s) {
    const unsigned a = (theirs >> (2 * s)) & 3, b = (ours >> (2 * s)) & 3;
    const unsigned v = (a == 3 || b == 3) ? 3 : (a < b ? a : b);
    out = uint16_t(out | v << (2 * s));
  }
  return out;
}
inline unsigned mapStreams(uint16_t map)
{
  for (unsigned n = 8; n; --n)
    if (((map >> (2 * (n - 1))) & 3u) != 3u) return n;
  return 0;
}

struct WideChannel {
  uint32_t primary80 = 0, contiguous160 = 0;
};

inline WideChannel wideChannel(const uint8_t *op, uint32_t primary)
{
  if (!op || !op[1]) return {};
  const uint32_t seg0 = 5000 + 5u * op[1], seg1 = 5000 + 5u * op[2];
  WideChannel width;
  if (op[0] == 2) {  // Original VHT encoding: segment 0 is the 160 MHz centre.
    width.contiguous160 = seg0;
    width.primary80 = primary < seg0 ? seg0 - 40 : seg0 + 40;
  } else if (op[0] == 1 || op[0] == 3) {
    width.primary80 = seg0;
    // Revised VHT encoding: segment 0 is the primary 80; an adjacent segment 1 is the 160 MHz centre.
    if (op[0] == 1 && (seg0 + 40 == seg1 || seg1 + 40 == seg0) && op[2])
      width.contiguous160 = seg1;
  }
  if (!widePrimary(primary, width.primary80, 80)) return {};
  return width;
}

struct OperatingChannel {
  uint32_t center = 0, mhz = 20;
  bool passive = false;
};

inline OperatingChannel pickWide(WideChannel wide, uint32_t freq, bool allow160, bool allow80,
                                 const RegDomain *reg, bool validated)
{
  bool passive = false;
  if (allow160 && wide.contiguous160 && reg &&
      vht160Allowed(*reg, freq, wide.contiguous160, validated, passive))
    return {wide.contiguous160, 160, passive};
  if (allow80 && wide.primary80 &&
      (!reg || !reg->seen || wideAllowed(*reg, freq, wide.primary80, 80, validated, passive)))
    return {wide.primary80, 80, passive};
  return {};
}

inline void setWide(PhyChoice &choice, OperatingChannel wide, uint32_t primary, bool ht40Passive)
{
  choice.bw80 = wide.mhz == 80;
  choice.bw160 = wide.mhz == 160;
  choice.spanRadar = wide.center ? wide.passive : choice.bw40 && ht40Passive;
  choice.peerFlags &= ~(kWmiPeerFlag40 | kWmiPeerFlag80 | kWmiPeerFlag160);
  choice.peerFlags |= choice.bw160 ? kWmiPeerFlag160 : choice.bw80 ? kWmiPeerFlag80 : 0u;
  if (choice.bw40 || choice.bw80 || choice.bw160) {
    choice.peerFlags |= kWmiPeerFlag40;
    choice.rateCaps |= kWmiRcCw40;
  } else {
    choice.rateCaps &= ~kWmiRcCw40;
  }
  choice.centerFreq = wide.center ? wide.center : choice.bw40 ? (choice.ht40Above ? primary + 10 : primary - 10) : 0;
}

// The MCS-NSS set's length from the width bits of PHY capability 0 and the PPE thresholds' length from their header byte
// (the standard's rules): heMcsNssSetBytes and hePpeFieldBytes of WifiWmi.h, shared with the beacon parse's completeness
// check — one copy of each formula, so the read side and the write side can never drift.
// wifi6-he: the HE MCS-NSS maps are the same two-bits-per-stream discipline (0 0-7, 1 0-9, 2 0-11, 3 none), so the intersection
// is the same function's.
constexpr uint16_t heOwnMap(unsigned chains)
{
  // this station's own advertised map: MCS 0-11 on every chain it has, "none" beyond (the reference builds exactly this from
  // its chain count)
  uint16_t out = 0;
  for (unsigned s = 0; s < 8; ++s) out = uint16_t(out | (s < chains ? kDot11HeMcsSupport0_11 : kDot11HeMcsNotSupported) << (2 * s));
  return out;
}
inline uint8_t hePpeBytes(const uint8_t *ppe)   // the IE's PPE length from its header byte (the standard's rule)
{
  unsigned ru = 0;
  for (unsigned i = 0; i < 4; ++i) ru += ((ppe[0] & kDot11HePpeRuMask) >> kDot11HePpeRuShift) >> i & 1u;
  const unsigned nss = (ppe[0] & kDot11HePpeNssMask) + 1;
  return uint8_t((4 + ru * nss * 6 + 7) >> 3);
}
// The chip's PPE words into the IE's bit-packed bytes, as the reference's own conversion writes it: the header byte, then each
// set RU's 6 bits per stream, every group's halves swapped (the standard's bit order).
inline uint32_t hePpePack(const WmiHePpe &in, uint8_t *out)
{
  for (uint32_t i = 0; i < kDot11HePpeMaxBytes; ++i) out[i] = 0;
  out[0] = uint8_t(in.numssM1 & kDot11HePpeNssMask) | uint8_t((in.ruMask << kDot11HePpeRuShift) & kDot11HePpeRuMask);
  uint32_t bit = 7;
  for (uint32_t nss = 0; nss <= (in.numssM1 & kDot11HePpeNssMask); ++nss) {
    for (uint32_t ru = 0; ru < 4; ++ru) {
      if (!(in.ruMask & (1u << ru))) continue;
      const uint32_t val = ((in.word[nss] >> (ru * 6)) & 0x3f);
      const uint32_t swapped = ((val >> 3) & 0x7) | ((val & 0x7) << 3);
      for (int i = 5; i >= 0; --i) {
        if (bit / 8 >= kDot11HePpeMaxBytes) return kDot11HePpeMaxBytes;
        out[bit / 8] |= uint8_t(((swapped >> i) & 0x1) << (bit % 8));
        ++bit;
      }
    }
  }
  return uint8_t(hePpeFieldBytes(out[0]));
}
// The IE's PPE bytes back into the words the peer association carries (the reference's inverse of the above).
inline WmiHePpe hePpeUnpack(const uint8_t *in, uint32_t bytes)
{
  WmiHePpe out;
  if (!bytes) return out;
  out.numssM1 = in[0] & kDot11HePpeNssMask;
  out.ruMask = (in[0] & kDot11HePpeRuMask) >> kDot11HePpeRuShift;
  uint32_t bit = 7;
  for (uint32_t nss = 0; nss <= out.numssM1; ++nss) {
    for (uint32_t ru = 0; ru < 4; ++ru) {
      if (!(out.ruMask & (1u << ru))) continue;
      uint32_t val = 0;
      for (uint32_t i = 0; i < 6; ++i) {
        if (bit / 8 >= bytes) return out;
        val >>= 1;
        val |= uint32_t((in[bit / 8] >> (bit % 8)) & 0x1) << 5;
        ++bit;
      }
      out.word[nss] |= val << (ru * 6);
    }
  }
  return out;
}
}  // namespace phydetail

inline uint32_t vhtAmpduBytes(uint32_t cap)
{
  const uint32_t exponent = (cap & kDot11VhtCapAmpduMask) >> kDot11VhtCapAmpduShift;
  return (1u << (13 + exponent)) - 1;
}

// The choice: `wish` the most wanted (kPhyLegacy, kPhyHt, kPhyVht), `chains` this radio's (1 or 2), `band5` and `freq` the
// channel's. HT needs the network's HT capability and operation elements and WMM; VHT needs 5 GHz and its VHT capability and
// operation elements as well. 40 MHz needs the network's HT operation to name a secondary channel and its HT capability to allow
// 40 MHz; 80 MHz needs its VHT operation's width 1 and a centre segment. HE (wifi6-he) needs the switch, the chip's own HE
// words and the network's HE capability and operation elements, and replaces the VHT lane's width and mode with the HE ones
// when all of that holds.
inline PhyChoice phyChoose(const ScanEntry &net, uint32_t wish, uint32_t chains, bool band5, uint32_t freq,
                           const PhyWish160 &w160 = PhyWish160{}, const HeWish &whe = HeWish{})
{
  using namespace phydetail;
  PhyChoice c;
  c.phyMode = band5 ? kWmiModeLegacy5 : kWmiModeLegacy24;
  if (wish == kPhyLegacy) return c;
  if (!net.htCapSeen || !net.htOpSeen) {
    c.why = "the network sends no HT capability or operation element";
    return c;
  }
  if (!net.wmm) {
    c.why = "the network does not speak WMM (HT needs QoS)";
    return c;
  }
  const uint32_t streams = chains >= 2 ? 2 : 1;
  // ---- HT: the network's capability masked by ours
  const uint16_t apHt = get16(net.htCap);
  const uint8_t apAmpdu = net.htCap[2];
  const uint8_t *apRx = net.htCap + 3;   // the supported MCS set: the receive bitmask first
  c.kind = kPhyHt;
  c.qos = true;
  c.htCaps = apHt & uint16_t(kOwnHtCap | kDot11HtCapSmPsMask | kDot11HtCapTxStbc | kDot11HtCapRxStbcMask);
  c.maxMpdu = (1u << (13 + (apAmpdu & 3))) - 1;
  c.mpduDensity = densityUs((apAmpdu >> 2) & 7);
  c.peerFlags = kWmiPeerFlagHt;
  c.rateCaps = kWmiRcHt;
  if (apHt & kOwnHtCap & kDot11HtCapLdpc) c.peerFlags |= kWmiPeerFlagLdpc;
  if (apHt & (kDot11HtCapSgi20 | kDot11HtCapSgi40)) c.rateCaps |= kWmiRcSgi;
  if (apHt & kDot11HtCapTxStbc) {
    c.rateCaps |= kWmiRcTxStbc;
    c.peerFlags |= kWmiPeerFlagStbc;
  }
  if (apHt & kDot11HtCapRxStbcMask) {
    const uint32_t rxStbc = (uint32_t(apHt) & kDot11HtCapRxStbcMask) >> kDot11HtCapRxStbcShift;
    c.rateCaps |= rxStbc << kWmiRcRxStbcShift;
    c.peerFlags |= kWmiPeerFlagStbc;
  }
  switch (apHt & kDot11HtCapSmPsMask) {
  case kDot11HtCapSmPsStatic: c.peerFlags |= kWmiPeerFlagStaticMimoPs; break;
  case kDot11HtCapSmPsDynamic: c.peerFlags |= kWmiPeerFlagDynMimoPs; break;
  case kDot11HtCapSmPsDisabled: c.peerFlags |= kWmiPeerFlagSpatialMux; break;
  default: break;
  }
  uint32_t maxStream = 0;
  for (uint32_t i = 0; i < 8 * streams; ++i)
    if (apRx[i / 8] & (1u << (i % 8))) {
      c.htRates[c.htRateCount++] = uint8_t(i);
      maxStream = i / 8 + 1;
    }
  if (!c.htRateCount) {   // MCS 0-7 are every HT station's (the firmware refuses an HT peer without rates)
    for (uint32_t i = 0; i < 8; ++i) c.htRates[c.htRateCount++] = uint8_t(i);
    maxStream = 1;
  }
  c.nss = maxStream;
  if (apRx[1]) c.rateCaps |= kWmiRcDs;
  // 40 MHz: a secondary channel above (1) or below (3) in the HT operation, 40 MHz in the network's capability
  const uint32_t secondary = net.htOp[1] & 3;
  if ((apHt & kDot11HtCap40) && (net.htOp[1] & 0x04) && (secondary == 1 || secondary == 3)) {
    c.bw40 = true;
    c.ht40Above = secondary == 1;
  }
  bool ht40Passive = false;
  const RegDomain *reg = w160.reg ? w160.reg : whe.reg;
  if (c.bw40 && band5 && reg && reg->seen &&
      !wideAllowed(*reg, freq, c.ht40Above ? freq + 10 : freq - 10, 40,
                   w160.reg ? w160.validated : whe.validated, ht40Passive))
    c.bw40 = false;
  setWide(c, {}, freq, ht40Passive);
  c.phyMode = band5 ? (c.bw40 ? kWmiModeHt40 : kWmiModeHt20) : (c.bw40 ? kWmiModeHt40G : kWmiModeHt20G);
  if (wish < kPhyVht) return c;
  if (band5 && net.vhtCapSeen && net.vhtOpSeen) {
    // ---- VHT
    const uint32_t apVht = get32(net.vhtCap);
    const uint16_t apRxMap = get16(net.vhtCap + 4), apRxHighest = get16(net.vhtCap + 6) & 0x1fff;
    const uint16_t apTxMap = get16(net.vhtCap + 8), apTxHighest = get16(net.vhtCap + 10) & 0x1fff;
    c.kind = kPhyVht;
    c.peerFlags |= kWmiPeerFlagVht;
    c.vhtCaps = apVht;
    const uint32_t vhtMax = vhtAmpduBytes(apVht);
    if (vhtMax > c.maxMpdu) c.maxMpdu = vhtMax;
    const uint16_t rxLimited = vhtLimit(apRxMap, kOwnVhtMcsMap);
    const unsigned vhtStreams = mapStreams(rxLimited);
    if (vhtStreams) c.nss = vhtStreams;
    // the wire's fields: its receive pair is the peer's transmit capability, its transmit pair the peer's receive one
    c.vhtRxMaxRate = apTxHighest;
    c.vhtRxMcs = vhtLimit(apTxMap, kOwnVhtMcsMap);
    c.vhtTxMaxRate = apRxHighest;
    c.vhtTxMcs = rxLimited;
    const WideChannel wide = wideChannel(net.vhtOp, freq);
    const auto operating = pickWide(wide, freq, w160.enabled, true, w160.reg, w160.validated);
    setWide(c, operating, freq, ht40Passive);
    if (wide.contiguous160 && w160.enabled && !c.bw160) c.why = "the domain does not allow this 160 MHz span";
    c.phyMode = c.bw160 ? kWmiModeVht160 : c.bw80 ? kWmiModeVht80 : c.bw40 ? kWmiModeVht40 : kWmiModeVht20;
  } else {
    // what the VHT lane always said when it did not apply (the HT choice above stands)
    c.why = band5 ? "the network sends no VHT capability or operation element" : "VHT is 5 GHz's";
  }
  // HE upgrades a VHT request when both ends supply HE capabilities.
  if (!whe.enabled || !whe.own || !whe.own->seen) return c;
  if (!net.heCapSeen || !net.heOpSeen || net.heCapLength < kDot11HeCapMinBytes) {
    c.why = c.why[0] ? c.why : "the network sends no HE capability or operation element";
    return c;
  }
  // The chip's own words of this band, as the reference takes its band's: the two MAC words (one per 24 bits) and the PHY
  // words. A band the chip did not give HE words for stays VHT.
  const bool five = band5;
  const uint32_t macA = five ? whe.own->cap5g : whe.own->cap2g, macB = five ? whe.own->cap5gExt : whe.own->cap2gExt;
  const uint32_t *phy = five ? whe.own->phy5g : whe.own->phy2g;
  const WmiHePpe &ppet = five ? whe.own->ppet5g : whe.own->ppet2g;
  if (!macA && !macB) {
    c.why = "the chip's own HE words are silent on this band";
    return c;
  }
  const unsigned ownStreams = chains >= 2 ? 2 : 1;
  const uint16_t ownMap = heOwnMap(ownStreams);
  unsigned ownStreams160 = ownStreams;
  if (whe.own->nssRatio160 & 1u) {
    const unsigned ratio = (whe.own->nssRatio160 >> 1) & 0xfu;
    if (ratio == 0) ownStreams160 /= 2;
    if (ratio == 1) ownStreams160 = ownStreams * 3 / 4;
  }
  const uint16_t ownMap160 = heOwnMap(ownStreams160);
  const uint8_t *apMcs = net.heCap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes;
  const uint8_t apWidths = net.heCap[kDot11HeCapMacBytes];
  const uint16_t rx80 = vhtLimit(get16(apMcs), ownMap), tx80 = vhtLimit(get16(apMcs + 2), ownMap);
  const unsigned heStreams = mapStreams(rx80);
  if (!heStreams || tx80 == 0xffffu) {
    c.why = "the network and this station share no HE MCS";
    return c;
  }
  const bool own160 = five && whe.he160 && (phy[0] & kDot11HeWidth160In5G) && ownStreams160;
  const bool ap160 = (apWidths & kDot11HeWidth160In5G) && net.heCapLength >= kDot11HeCapMinBytes + 4;
  const uint16_t rx160 = ap160 ? vhtLimit(get16(apMcs + 4), ownMap160) : uint16_t(0xffffu);
  const uint16_t tx160 = ap160 ? vhtLimit(get16(apMcs + 6), ownMap160) : uint16_t(0xffffu);

  // Both VHT Operation and the optional HE Operation subfield carry the same channel encoding.
  const uint8_t *operation = net.vhtOpSeen && net.vhtOp[1] ? net.vhtOp : nullptr;
  if (!operation && net.heOpLength >= kDot11HeOpVhtInfoBytes && (get32(net.heOp) & (1u << 14)))
    operation = net.heOp + 6;
  c.why = "";
  const WideChannel wide = five ? wideChannel(operation, freq) : WideChannel{};
  // The WCN7850 firmware can omit 40/80 from its HE word. A valid operating channel
  // and the AP's HE 40/80 or 160 capability establish the usable primary 80 MHz.
  const bool ap80 = apWidths & (kDot11HeWidth4080In5G | kDot11HeWidth160In5G | kDot11HeWidth80p80In5G);
  const OperatingChannel operating = pickWide(wide, freq, own160 && rx160 != 0xffffu && tx160 != 0xffffu,
                                             ap80, whe.reg, whe.validated);
  if (five && !operation) c.why = "the network names no operating width";
  else if (wide.contiguous160 && whe.he160 && operating.mhz < 160)
    c.why = "160 MHz unavailable for this HE peer or domain";
  if (!five && c.bw40 && !(phy[0] & apWidths & kDot11HeWidth40In2G)) c.bw40 = false;
  setWide(c, operating, freq, ht40Passive);
  c.kind = kPhyHe;
  c.he = true;
  c.peerFlags |= kWmiPeerFlagHe;
  // HE MAC capability byte 3, bits 4:3. Zero uses the legacy capability,
  // including VHT when the HE Operation element supplies the channel width.
  const uint32_t ampduExtension = (net.heCap[3] >> 3) & 3;
  const bool vhtCap = five && net.vhtCapSeen;
  if (ampduExtension) {
    const uint32_t base = vhtCap ? 20 : 16;
    c.maxMpdu = (1u << (base + ampduExtension)) - 1;
  } else if (vhtCap) {
    const uint32_t vhtMax = vhtAmpduBytes(get32(net.vhtCap));
    if (vhtMax > c.maxMpdu) c.maxMpdu = vhtMax;
  }
  c.phyMode = !five ? (c.bw40 ? kWmiModeHe40G : kWmiModeHe20G)
                    : c.bw160 ? kWmiModeHe160 : c.bw80 ? kWmiModeHe80 : c.bw40 ? kWmiModeHe40 : kWmiModeHe20;
  // Peer capabilities and the HE Operation parameters, with rate maps in WMI's 80/160 order.
  c.nss = heStreams;
  c.heCapInfo = get32(net.heCap);
  // P1 review: the MAC capability is **six** bytes (0..5), so its extension is the 16 bits at +4 — a get32 here read the
  // first two PHY bytes into the upper half of the word the firmware takes as `peer_he_cap_info_ext`.
  c.heCapInfoExt = get16(net.heCap + 4);
  for (unsigned i = 0; i < 3; ++i) c.heCapPhy[i] = get32(net.heCap + 6 + 4 * i) & (i == 2 ? 0x00ffffffu : 0xffffffffu);
  // The peer's effective HE width set matches the MCS arrays sent to WMI.
  c.heCapPhy[0] &= ~(kDot11HeWidth160In5G | kDot11HeWidth80p80In5G);
  if (c.bw160) c.heCapPhy[0] |= kDot11HeWidth160In5G;
  c.heOps = get32(net.heOp) & 0xffffffu;
  c.heMcsCount = 1;
  c.heMcsRx[0] = rx80;
  c.heMcsTx[0] = tx80;
  if (c.bw160) {
    c.heMcsCount = 2;
    c.heMcsRx[1] = rx160;
    c.heMcsTx[1] = tx160;
    c.nss160 = mapStreams(rx160);
  }
  const uint32_t apMcsBytes = heMcsNssSetBytes(apWidths);
  if ((net.heCap[kDot11HeCapMacBytes + 6] & kDot11HePhyCap6PpePresent) &&
      net.heCapLength > kDot11HeCapMacBytes + kDot11HeCapPhyBytes + apMcsBytes)
    c.hePeerPpe = hePpeUnpack(net.heCap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes + apMcsBytes,
                              net.heCapLength - kDot11HeCapMacBytes - kDot11HeCapPhyBytes - apMcsBytes);
  // ---- our own capability, masked for the association request as the reference masks a station's: TWT ask, the width set
  // without 80+80, the beamformee sound dimensions to this radio's chains
  for (unsigned i = 0; i < 4; ++i) c.heAdvMac[i] = uint8_t(macA >> (8 * i));
  c.heAdvMac[4] = uint8_t(macB);
  c.heAdvMac[5] = uint8_t(macB >> 8);
  c.heAdvMac[0] = uint8_t((c.heAdvMac[0] & ~kDot11HeMacCap0TwtRes) | kDot11HeMacCap0TwtReq);
  uint32_t phyWords[3] = {phy[0], phy[1], phy[2]};
  for (unsigned i = 0; i < 11; ++i) c.heAdvPhy[i] = uint8_t(phyWords[i / 4] >> (8 * (i % 4)));
  c.heAdvPhy[0] = five ? uint8_t(kDot11HeWidth4080In5G | (c.bw160 ? kDot11HeWidth160In5G : 0u))
                        : uint8_t(c.heAdvPhy[0] & kDot11HeWidth40In2G);
  c.heAdvPhy[5] = uint8_t((c.heAdvPhy[5] & ~kDot11HePhyCap5SndDimMask) | (ownStreams - 1));
  if (!c.bw160) {
    c.heAdvPhy[5] &= ~kDot11HePhyCap5SndDimAbove80Mask;
    c.heAdvPhy[7] &= ~kDot11HePhyCap7StbcAbove80Mask;
    c.heAdvPhy[8] &= ~kDot11HePhyCap8PpduIn160Mask;
  }
  // this station's own MCS-NSS set (its own maps, as the reference builds its advertisement from its chains): the pair under
  // 80 MHz, then the 160 pair only when the masked width set kept the 160 bit — the set is 4 or 8 bytes with it.
  c.heAdvMcsBytes = heMcsNssSetBytes(c.heAdvPhy[0]);
  for (unsigned i = 0; i < 2; ++i) {
    c.heAdvMcs[i] = uint8_t(ownMap >> (8 * i));
    c.heAdvMcs[2 + i] = uint8_t(ownMap >> (8 * i));
    c.heAdvMcs[4 + i] = uint8_t(ownMap160 >> (8 * i));
    c.heAdvMcs[6 + i] = uint8_t(ownMap160 >> (8 * i));
  }
  if (c.heAdvPhy[6] & kDot11HePhyCap6PpePresent) c.heAdvPpeBytes = hePpePack(ppet, c.heAdvPpe);
  return c;
}

inline const char *phyKindName(uint32_t kind) { return kind == kPhyHe ? "HE" : kind == kPhyVht ? "VHT" : kind == kPhyHt ? "HT" : "legacy"; }

// The association's short-GI capability. Firmware still selects the GI for each transmission.
inline bool assocShortGuardInterval(const PhyChoice &phy)
{
  if (phy.he) {
    // The optional 0.8 us GI modes for 1x HE-LTF (PHY byte 1) and 4x HE-LTF (PHY byte 7).
    const uint8_t peer1 = uint8_t(phy.heCapPhy[0] >> 8);
    const uint8_t peer7 = uint8_t(phy.heCapPhy[1] >> 24);
    return (peer1 & phy.heAdvPhy[1] & 0x40) || (peer7 & phy.heAdvPhy[7] & 0x04);
  }
  if (phy.bw160) return false; // The station's VHT IE advertises short GI at 80 MHz only.
  if (phy.bw80) return (phy.vhtCaps & kOwnVhtCap & kDot11VhtCapSgi80) != 0;
  return (phy.htCaps & (phy.bw40 ? kDot11HtCapSgi40 : kDot11HtCapSgi20)) != 0;
}

// Read the selected AP's RX map at the operating width, before the station's NSS limit.
inline unsigned assocPeerRxStreams(const PhyChoice &phy, const ScanEntry &net)
{
  using namespace phydetail;
  switch (phy.kind) {
  case kPhyHe: {
    const uint8_t *rx = net.heCap + kDot11HeCapMacBytes + kDot11HeCapPhyBytes;
    return mapStreams(get16(rx + (phy.bw160 ? kDot11HeMcsNssBytes : 0)));
  }
  case kPhyVht:
    return mapStreams(get16(net.vhtCap + 4));
  case kPhyHt: {
    const uint8_t *rx = net.htCap + 3;
    // Equal-modulation MCS 0-31 use eight bits per stream. Unequal modulation
    // uses MCS 33-38 for two, 39-52 for three and 53-76 for four streams.
    if (rx[3] || (rx[6] & 0xe0) || rx[7] || rx[8] || (rx[9] & 0x1f)) return 4;
    if (rx[2] || (rx[4] & 0x80) || rx[5] || (rx[6] & 0x1f)) return 3;
    if (rx[1] || (rx[4] & 0x7e)) return 2;
    return 1;
  }
  default:
    return 1;
  }
}

}  // namespace pianowifi
