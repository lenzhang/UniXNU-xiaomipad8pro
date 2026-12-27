// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi level 7: the menu's scan for names (PianoWifiNamedScanV1). A live SCAN_REQ or SCAN_REQ_MULTIPLE that names networks
// the scan list does not name (WifiApple80211.h scanAskProbes: "Join Other Network" with a network that hides its name, or
// airportd's auto-join of a saved hidden network) cannot be answered from the list: such an access point answers only a probe
// request that carries its name. Linux sends a scan that names networks as an active scan with the names in the start
// command's name list (ath12k mac.c ath12k_mac_initiate_hw_scan: num_ssids and ssid[]). Here the names go out as level 7's own
// directed scans do (WifiSta.h planDirected): the 5 GHz channels the station may transmit on, then the 2.4 GHz ones, each leg
// with its band's rates. The answers name the list's nameless entries (WifiWmi.h scanAdd); the owner publishes the list once
// the legs ended, and that ends the front end's ticket (WifiScanRefresh.h requestNamed).
// The names are the owner's environment: they are never logged and are wiped as soon as the scan is over.
// Ported from the upstream fork's 4763145 / 5b5d601 (BSD-2-Clause-Patent, itself derived from this package) onto this tree's
// own scan-refresh ticket. Portable: the owner (PianoWifi.cpp bgScanTurn) holds the pool under its scan lock, steps the legs
// on its radio thread and sends what they plan. Host tests: tests/sta_host.cpp.
#pragma once
#include "WifiSta.h"

namespace pianowifi {

// A periodic scan leaves an association's channel only once its port has been open this long: the handshake's and DHCP's frames
// come first, on a rejoin as on the first join.
constexpr uint32_t kBgScanAfterOpenMs = 10000;
inline bool stationMayScan(const Sta &sta, bool linkUp, uint64_t authorizedAt, uint64_t now)
{
  return linkUp && sta.step == kStaAssociated && sta.authorized && !sta.disconnect && now >= authorizedAt &&
         now - authorizedAt >= kBgScanAfterOpenMs;
}

// The association's own signal, from the firmware's beacon measurement. The radio's thread owns the edge to a weak signal; only
// the current reading crosses to other threads.
struct BeaconSignal {
  int32_t dbm = 0;     // 0: none measured for this association yet
  bool weak = false;

  int32_t read() const { return __atomic_load_n(&dbm, __ATOMIC_RELAXED); }
  void reset()
  {
    __atomic_store_n(&dbm, 0, __ATOMIC_RELAXED);
    weak = false;
  }
  // Returns true once when an open port's signal falls to the roam trigger. ath12k's invalid readings (core.h
  // ATH12K_INVALID_RSSI_EMPTY -128 and ATH12K_INVALID_RSSI_FULL -1) are not taken.
  bool update(int32_t sample, bool authorized)
  {
    if (sample <= -128 || sample >= -1) return false;
    __atomic_store_n(&dbm, sample, __ATOMIC_RELAXED);
    if (!authorized) return false;
    const bool wasWeak = weak;
    weak = sample <= kMacRoamTriggerDbm;
    return weak && !wasWeak;
  }
};

inline void scanNameWipe(WmiScanName &n)
{
  volatile uint8_t *raw = reinterpret_cast<volatile uint8_t *>(&n);
  for (uint32_t i = 0; i < sizeof n; ++i) raw[i] = 0;
}

// The names asked for and not yet taken by the radio (the owner's scan lock guards it): one pool for the pending scan, a name
// asked twice held once, at most kScanNamesMax (more are dropped: the framework never asks for more in one request).
struct ScanNames {
  WmiScanName names[kScanNamesMax];
  uint32_t count = 0;

  bool holds(const uint8_t *bytes, uint32_t length) const
  {
    for (uint32_t k = 0; k < count; ++k) {
      if (names[k].length != length) continue;
      bool same = true;
      for (uint32_t i = 0; i < length && same; ++i) same = names[k].bytes[i] == bytes[i];
      if (same) return true;
    }
    return false;
  }
  // `n` names of `lengths[k]` bytes at `bytes + k * kSsidMax`; a name of 0 or more than 32 bytes is skipped. Returns the count.
  uint32_t add(const uint8_t *bytes, const uint8_t *lengths, uint32_t n)
  {
    for (uint32_t k = 0; bytes && lengths && k < n && count < kScanNamesMax; ++k) {
      const uint32_t length = lengths[k];
      const uint8_t *name = bytes + k * kSsidMax;
      if (!length || length > kSsidMax || holds(name, length)) continue;
      names[count].length = length;
      for (uint32_t i = 0; i < kSsidMax; ++i) names[count].bytes[i] = i < length ? name[i] : 0;
      ++count;
    }
    return count;
  }
  void wipe()
  {
    for (WmiScanName &n : names) scanNameWipe(n);
    count = 0;
  }
};

// The radio thread's scan for names: its names (taken from the pool when its first leg went out), the running or next leg's
// kind (1: the 5 GHz channels, 2: the 2.4 GHz ones; 3: none left; 0: no scan for names), whether a leg is on the air, what its
// legs did, and whether a periodic scan was armed when it began (the owner arms it again at the end: a scan for names does not
// sweep the passive channels).
struct NameScan {
  WmiScanName names[kScanNamesMax];
  uint32_t count = 0;
  uint32_t kind = 0;
  bool inFlight = false;
  uint32_t legs = 0, ran = 0, refused = 0;
  uint64_t began = 0;
  bool wasArmed = false;
};

inline bool nameScanActive(const NameScan &n) { return n.kind != 0; }

// The leg of kind `kind` (1 or 2; a band with no channel the station may transmit on is skipped, `kind` then names the leg
// planned) into `req`, its identifiers set and its probes naming `names` (the request points at them: they must outlive the
// command's build). False when no leg is left.
inline bool nameScanPlanLeg(uint32_t &kind, const WmiScanName *names, uint32_t count, WmiScanRequest &req,
                            const ChanList *chanList, bool regSnap, uint32_t scanId, uint32_t vdevId, uint32_t maxScanTimeMs,
                            bool associated)
{
  for (; count && (kind == 1 || kind == 2); ++kind) {
    renew(req);
    if (stadetail::planDirected(req, chanList, regSnap, kind) != kind) continue;   // no channel of that band
    req.scanId = scanId;
    req.requestorId = kWmiScanRequestorId;
    req.vdevId = vdevId;
    req.ssids = names;
    req.ssidCount = count <= kScanNamesMax ? count : kScanNamesMax;
    if (associated) req.minRestMs = 200;   // as a refresh beside an association: the home channel keeps its traffic
    if (maxScanTimeMs && req.maxScanTimeMs > maxScanTimeMs) req.maxScanTimeMs = maxScanTimeMs;
    return true;
  }
  return false;
}

// The first leg (of kind `kind`) went out: the pool's names are taken (the pool is wiped) and the leg is on the air.
inline void nameScanBegin(NameScan &n, ScanNames &pool, uint32_t kind, uint64_t nowMs, bool wasArmed)
{
  n.count = pool.count;
  for (uint32_t k = 0; k < kScanNamesMax; ++k) n.names[k] = pool.names[k];
  pool.wipe();
  n.kind = kind;
  n.inFlight = true;
  n.legs = 1;
  n.ran = n.refused = 0;
  n.began = nowMs;
  n.wasArmed = wasArmed;
}

// A later leg went out; or the transport refused it (that band counts as refused, the next one follows).
inline void nameScanSent(NameScan &n)
{
  n.inFlight = true;
  ++n.legs;
}
inline void nameScanNotSent(NameScan &n)
{
  ++n.refused;
  ++n.kind;
}

// The leg on the air ended: completed (it ran its channels) or not (refused at its start, dequeued, stopped). The next leg's
// kind follows. Nothing when no leg was on the air.
inline void nameScanLegEnded(NameScan &n, bool completed)
{
  if (!n.inFlight) return;
  n.inFlight = false;
  if (completed) ++n.ran;
  else ++n.refused;
  ++n.kind;
}

// Over: the names do not stay.
inline void nameScanEnd(NameScan &n)
{
  for (WmiScanName &name : n.names) scanNameWipe(name);
  n.count = 0;
  n.kind = 0;
  n.inFlight = false;
}

}  // namespace pianowifi
