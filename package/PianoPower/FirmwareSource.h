// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The USB host source-lease permit from piano's firmware-sourced VBUS (portable, no I/O; host tests in tests/fw_source_host.cpp).
//
// On piano the ADSP charger firmware sources VBUS to a UFP partner on its own (the PMIC boost, both OTG source selectors 0 in the
// board's OTG configuration: Linux xiaomi_mca.c:89-92, :3608). It never reports the stock OTG boost/gate status (0x200d/0x200e) for
// ordinary OTG: both read 0 in every sample of three plug sessions on two units while the bus measured 5.08 V
// (the 12-06 pad2 USB host gap audit, docs/drivers/usb-host.md). So the source lease a USB host loan needs is granted from what the
// firmware and the PMIC measure, not from the SC8541 reverse gate (ReverseVbus.h, behind piano-power-reverse-vbus, which this
// permit never needs and never writes):
//   - the PMIC's Type-C block: attached, the partner presents Rd (we present Rp), no Rp from the partner, no VBUS error;
//   - the firmware: plug-in (0x21020) 1, sink/source (0x21022) 2 (source), a Type-C mode (0x21015) seen with a UFP partner
//     (5: Rd only, pad2 12-06; 0: Rd + Ra, a powered adapter cable, pad1 11-30 and 12-06), the bus (0x20002) at 4.75-5.5 V and
//     its current (0x20004) at most 1500 mA (the Rp 1.5 A the port advertises), LPD (0x2000a) dry and no wet notification;
//   - the board: the hotter connector thermistor below 60 C (released below 55 C), as Linux's connector trip
//     (xiaomi_mca.c:3571-3594: 60 C contact, 55 C release; a missing reading is never cool);
//   - PianoPower: the gauges fresh with no alert, charging settled and not forward, the own-bus guard, the board configuration
//     ACKed and a fresh UCSI contract that says connected and not sink.
// The PMIC's Type-C misc bit 7 (Linux's TYPEC_WATER_DETECTION_STATUS) is not a witness: it reads set in every source sample on
// both units (misc 0xc9/0xcb) and in sink and empty samples too, while the firmware's LPD reads dry. Moisture comes from LPD.
// Admission needs every firmware reading at most 2.5 s old; a granted permit tolerates readings up to 6 s old (one slow codec
// cycle must not end a loan), but any reading that says out of range, wet, hot or faulted drops it at once.
#pragma once
#include <stdint.h>

namespace pianopower {

constexpr uint32_t kFwSourceAdmitMs = 2500, kFwSourceHoldMs = 6000;
constexpr int32_t kFwSourceMinMv = 4750, kFwSourceMaxMv = 5500, kFwSourceMaxMa = 1500;
constexpr int32_t kFwSourceHotMilliC = 60000, kFwSourceCoolMilliC = 55000;
constexpr uint8_t kTypecMiscVbusError = 0x10;   // Type-C +0x0b bit 4 (Linux TYPEC_VBUS_ERROR_STATUS)

enum class FwSourceWhy : uint8_t {
  ok, noRequest, pmicUnread, detached, partnerSource, noRd, vbusError, contract, ownBus, board, unsettled, forward,
  gauges, alert, lostNotification, plugin, snkSrc, typecMode, vbusLow, vbusHigh, overCurrent, wet, noTemperature, hot,
};

inline const char *fwSourceWhyName(FwSourceWhy w)
{
  switch (w) {
  case FwSourceWhy::ok: return "ok";
  case FwSourceWhy::noRequest: return "no live ticket";
  case FwSourceWhy::pmicUnread: return "the PMIC's Type-C block unread";
  case FwSourceWhy::detached: return "nothing attached (PMIC)";
  case FwSourceWhy::partnerSource: return "the partner presents Rp (a charger or host: not ours to source)";
  case FwSourceWhy::noRd: return "no Rd from the partner (PMIC)";
  case FwSourceWhy::vbusError: return "the PMIC reports a VBUS error";
  case FwSourceWhy::contract: return "the UCSI contract is not a fresh connected source";
  case FwSourceWhy::ownBus: return "the own-bus guard is off";
  case FwSourceWhy::board: return "the OTG board configuration is not ACKed";
  case FwSourceWhy::unsettled: return "charging not settled";
  case FwSourceWhy::forward: return "the charge pump holds the source (forward)";
  case FwSourceWhy::gauges: return "the gauges are not fresh";
  case FwSourceWhy::alert: return "a gauge alert";
  case FwSourceWhy::lostNotification: return "a charger notification was lost";
  case FwSourceWhy::plugin: return "plug-in (0x21020) not 1 or stale";
  case FwSourceWhy::snkSrc: return "sink/source (0x21022) not 2 or stale";
  case FwSourceWhy::typecMode: return "Type-C mode (0x21015) not a UFP partner's or stale";
  case FwSourceWhy::vbusLow: return "VBUS below 4.75 V or stale";
  case FwSourceWhy::vbusHigh: return "VBUS above 5.5 V";
  case FwSourceWhy::overCurrent: return "IBUS above 1500 mA or stale";
  case FwSourceWhy::wet: return "liquid detected (LPD) or LPD stale";
  case FwSourceWhy::noTemperature: return "no connector temperature";
  case FwSourceWhy::hot: return "connector over temperature";
  }
  return "?";
}

// One firmware reading: valid (the codec holds a value) and how old its last answer is (UINT32_MAX: never answered).
struct FwReading {
  bool has = false;
  uint32_t ageMs = UINT32_MAX;
  int32_t value = 0;
};

struct FwSourceSample {
  bool wanted = false;                       // a live, not revoked, not sleeping ticket of this generation
  // the PMIC's Type-C block, this pass (ChargerPmic.h readPort)
  bool portOk = false, attached = false, sinkSeen = false, sourceSeen = false;
  uint8_t typecMisc = 0;                     // +0x0b
  // PianoPower's own state
  bool contract = false, ownBus = false, boardAcked = false, settled = false, forward = false;
  bool gaugesFresh = false, alert = false, lostNotification = false, wetNotified = false;
  // the firmware (MCA)
  FwReading plugin, snkSrc, typecMode, busUv, ibusUa, lpd;
  // the board's connector thermistors (PianoThermal): bit i of valid = connector i reads
  uint32_t connValid = 0;
  int32_t connMilliC[2] = {0, 0};
};

class FirmwareSource {
 public:
  // A new ticket: admission starts over (the hot latch stays: only cooling releases it).
  void reset() { granted_ = false; }
  bool granted() const { return granted_; }
  bool hot() const { return hot_; }

  // One pass. Returns ok when the permit may be published now; anything else is the first reason it may not.
  FwSourceWhy step(const FwSourceSample &in)
  {
    const FwSourceWhy why = judge(in);
    granted_ = why == FwSourceWhy::ok;
    return why;
  }

 private:
  static bool fresh(const FwReading &r, uint32_t window) { return r.has && r.ageMs <= window; }

  FwSourceWhy judge(const FwSourceSample &in)
  {
    // The connector temperature latch runs on every pass, wanted or not, so a hot port stays refused across tickets.
    bool anyTemp = false;
    int32_t hottest = INT32_MIN;
    for (unsigned i = 0; i < 2; ++i) {
      if (!(in.connValid & (1u << i))) continue;
      anyTemp = true;
      if (in.connMilliC[i] > hottest) hottest = in.connMilliC[i];
    }
    if (anyTemp) hot_ = hot_ ? hottest >= kFwSourceCoolMilliC : hottest >= kFwSourceHotMilliC;
    if (!in.wanted) return FwSourceWhy::noRequest;
    if (!in.portOk) return FwSourceWhy::pmicUnread;
    if (!in.attached) return FwSourceWhy::detached;
    if (in.sourceSeen) return FwSourceWhy::partnerSource;
    if (!in.sinkSeen) return FwSourceWhy::noRd;
    if (in.typecMisc & kTypecMiscVbusError) return FwSourceWhy::vbusError;
    if (!in.contract) return FwSourceWhy::contract;
    if (!in.ownBus) return FwSourceWhy::ownBus;
    if (!in.boardAcked) return FwSourceWhy::board;
    if (!in.settled) return FwSourceWhy::unsettled;
    if (in.forward) return FwSourceWhy::forward;
    if (!in.gaugesFresh) return FwSourceWhy::gauges;
    if (in.alert) return FwSourceWhy::alert;
    if (in.lostNotification) return FwSourceWhy::lostNotification;
    const uint32_t window = granted_ ? kFwSourceHoldMs : kFwSourceAdmitMs;
    if (!fresh(in.plugin, window) || (in.plugin.value & 0xff) != 1) return FwSourceWhy::plugin;
    if (!fresh(in.snkSrc, window) || in.snkSrc.value != 2) return FwSourceWhy::snkSrc;
    if (!fresh(in.typecMode, window) || (in.typecMode.value != 5 && in.typecMode.value != 0)) return FwSourceWhy::typecMode;
    if (!fresh(in.busUv, window) || in.busUv.value / 1000 < kFwSourceMinMv) return FwSourceWhy::vbusLow;
    if (in.busUv.value / 1000 > kFwSourceMaxMv) return FwSourceWhy::vbusHigh;
    const int32_t ma = in.ibusUa.value < 0 ? -(in.ibusUa.value / 1000) : in.ibusUa.value / 1000;
    if (!fresh(in.ibusUa, window) || ma > kFwSourceMaxMa) return FwSourceWhy::overCurrent;
    if (in.wetNotified || !fresh(in.lpd, window) || in.lpd.value != 0) return FwSourceWhy::wet;
    if (!anyTemp) return FwSourceWhy::noTemperature;
    if (hot_) return FwSourceWhy::hot;
    return FwSourceWhy::ok;
  }

  bool granted_ = false, hot_ = false;
};

}  // namespace pianopower
