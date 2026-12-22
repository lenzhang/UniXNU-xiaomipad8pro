// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "WifiWmi.h"

namespace pianowifi {

// ath12k WMI TLV layouts at 7f8d6bedde47. The configuration value for
// pausing interfaces is zero. Wake-event bit numbers and wake reasons differ.
constexpr uint32_t kWowService = 13, kWowKeepaliveService = 29;
constexpr uint32_t kWowWakeEventCmd = 0x13003, kWowEnableCmd = 0x13004, kWowHostWakeCmd = 0x13005;
constexpr uint32_t kWowHostWakeEvent = 0x13001, kWowKeepaliveCmd = 0x1c005;
constexpr uint32_t kWowEventTag = 49, kWowEnableTag = 123, kWowHostWakeTag = 124;
constexpr uint32_t kWowKeepaliveTag = 131, kWowArpTag = 132, kWowWakeEventTag = 141;
constexpr uint32_t kWowWakeBits[] = {0, 2, 4, 5, 6, 8, 10};  // miss, deauth, rekey/EAPOL, disassoc, CSA
constexpr uint32_t kWowWakeUnspecified = 0xffffffffu;
constexpr uint32_t kWowWakePageFault = 0x3a;

inline uint32_t wowWakeEvent(uint8_t *out, uint32_t cap, uint32_t vdev, uint32_t bit, bool arm)
{
  if (bit >= 32) return 0;
  WmiWriter w;
  wmiBegin(w, out, cap, kWowWakeEventCmd);
  auto *p = wmiStruct(w, kWowWakeEventTag, 3);
  wmiPut(p, 0, vdev);
  wmiPut(p, 1, arm);
  wmiPut(p, 2, 1u << bit);
  return wmiEnd(w);
}

inline uint32_t wowKeepalive(uint8_t *out, uint32_t cap, uint32_t vdev, bool arm)
{
  WmiWriter w;
  wmiBegin(w, out, cap, kWowKeepaliveCmd);
  auto *p = wmiStruct(w, kWowKeepaliveTag, 4);
  wmiPut(p, 0, vdev);
  wmiPut(p, 1, 1);                  // enable the configuration, including interval zero on cleanup
  wmiPut(p, 2, 1);                  // null frame
  wmiPut(p, 3, arm ? 30 : 0);       // seconds
  wmiStruct(w, kWowArpTag, 4);      // unused ARP fields are zero
  return wmiEnd(w);
}

inline uint32_t wowEnable(uint8_t *out, uint32_t cap)
{
  WmiWriter w;
  wmiBegin(w, out, cap, kWowEnableCmd);
  wmiPut(wmiStruct(w, kWowEnableTag, 3), 0, 1);
  return wmiEnd(w);
}

inline uint32_t wowHostWake(uint8_t *out, uint32_t cap)
{
  WmiWriter w;
  wmiBegin(w, out, cap, kWowHostWakeCmd);
  wmiStruct(w, kWowHostWakeTag, 1);
  return wmiEnd(w);
}

inline bool wowParseWake(const uint8_t *data, uint32_t len, uint32_t &reason)
{
  reason = kWowWakeUnspecified;
  WmiTlvRef tlv;
  while (wmiNext(data, len, tlv)) {
    if (tlv.tag != kWowEventTag) continue;
    if (tlv.length < 3 * 4) return false;
    reason = wmiGet(tlv.value, 2);
  }
  return len == 0;
}

inline bool wowWakeLostLink(uint32_t reason)
{
  switch (reason) {
  case 1:   // AP association lost (includes beacon miss)
  case 3:   // deauth
  case 4:   // disassoc
  case 27:  // station kickout
    return true;
  default:
    return false;
  }
}

inline bool wowWakeNeedsKeys(uint32_t reason)
{
  return reason == 5 || reason == 6 || reason == 7;  // GTK error, EAP request, four-way request
}

struct WowReply {
  enum Suspend { None, Waiting, Complete, Nack };
  Suspend suspend = None;
  bool waitingForWake = false, woke = false;
  uint32_t reason = kWowWakeUnspecified;
};

}  // namespace pianowifi
