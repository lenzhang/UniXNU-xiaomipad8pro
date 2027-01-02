// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// PianoWifi level 7: the scan macOS asks for, part by part (W-645). One opening of the Wi-Fi menu makes airportd ask twice, for the
// 2.4 GHz channels and then for the 5 GHz ones, and it reads the list after each. So a part is one band: first the channels the
// station may transmit on, with a probe request and a short stay, then the radar channels, where it can only listen for a beacon.
// A station beside its access point hands out its answer before the radar channels, which would take longer than the asker waits
// (WifiScanRefresh.h kWaitMs); they follow as a part of their own. So do the 2.4 GHz channels other than 1, 6 and 11 when the access
// point is on 2.4 GHz itself: there the radio goes back to it after every channel. Portable. Host tests: tests/scan_leave_host.cpp.
#pragma once
#include "WifiScanRefresh.h"
#include "WifiSta.h"

namespace pianowifi {

// The stay on a channel after a probe request. The tablet's own driver: gActiveMaxChannelTime=40 in its settings file, and 40 ms in
// its code beside a connection (ath12k: 50).
constexpr uint32_t kScanPartDwellMs = 40;
// An active scan asks every network: one entry without a name, as Linux sends it.
inline constexpr WmiScanName kScanAnyName[1] = {};

// Where almost every 2.4 GHz access point is; airportd puts them first too.
constexpr ScanChannels kScanCommon24 = scanChannelOfFreq(2412) | scanChannelOfFreq(2437) | scanChannelOfFreq(2462);

struct ScanPart {
  ScanChannels now = 0, later = 0, owed = 0;   // WifiScanRefresh::startedPart
};

// Plans the next part of `want` into `req` (its identifiers are the caller's); `home`: the association's channel in MHz, 0 without
// one. The part's `now` is 0 when no channel of the radio's list is wanted.
inline ScanPart scanPlanPart(WmiScanRequest &req, const ChanList *list, bool regSnap, ScanChannels want, uint32_t home)
{
  constexpr uint32_t kinds[] = {2, 1, 3};   // planDirected's: 2.4 GHz and 5 GHz with probes, then whatever is left, passive
  ScanChannels part[3] = {}, before = 0;
  for (unsigned k = 0; k < 3; ++k) {
    renew(req);
    if (stadetail::planDirected(req, list, regSnap, kinds[k]) != kinds[k]) continue;   // no such channel
    for (uint32_t i = 0; i < req.channelCount; ++i) part[k] |= scanChannelOfFreq(req.channels[i]);
    part[k] &= want & ~before;
    before |= part[k];
  }
  const bool common = home && home < 4900 && before == part[0] && part[0] & kScanCommon24;   // asked for 2.4 GHz alone
  ScanPart out;
  for (unsigned k = 0; k < 3 && !out.now; ++k) {
    if (!part[k]) continue;
    out.now = common ? part[k] & kScanCommon24 : part[k];
    renew(req);
    stadetail::planDirected(req, list, regSnap, kinds[k]);
    uint32_t kept = 0;
    for (uint32_t i = 0; i < req.channelCount; ++i)
      if (scanChannelOfFreq(req.channels[i]) & out.now) req.channels[kept++] = req.channels[i];
    req.channelCount = kept;
    if (!req.passive) {
      req.ssids = kScanAnyName;
      req.ssidCount = 1;
      req.dwellActiveMs = kScanPartDwellMs;
    }
    if (home) {
      req.dwellPassiveMs = kScanDwellBesideMs;
      req.minRestMs = kScanRestBesideMs;
    }
    out.later = before & ~out.now;
    if (home && (common || !(out.later & ~part[2]))) {
      out.owed = out.later;
      out.later = 0;
    }
  }
  return out;
}

// A part is a round of the list (WifiWmi.h scanExpire) for its own channels only: an entry of another channel misses nothing.
inline void scanRoundOfPart(ScanList &list, ScanChannels visited)
{
  for (uint32_t i = 0; i < list.count; ++i) {
    ScanEntry &e = list.entries[i];
    if (e.heardRound < list.round && !(scanChannelOfFreq(e.freq) & visited)) ++e.heardRound;
  }
}

}  // namespace pianowifi
