// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Snapdragon8Elite-Hackintosh contributors
// Ported from Snapdragon8Elite-Hackintosh v0.7.5 (MIT), drivers/PianoUsbHost/XhciPeripheralPower.h: the Apple IOUSBHostFamily
// nub power budget for piano's single Type-C port. The values are the reference's: an OTG source is bounded by the SC8541
// reverse-boost cap (500/900/1500 mA), a dock that sources VBUS supplies the tablet's port, and SuperSpeed draws the 900 mA
// tier. Portable, no I/O.
#pragma once
#include <stdint.h>

namespace pianousbhost {

enum class UsbPowerSource : uint8_t {
  otgReverseBoost = 0,     // we source VBUS (SC8541 reverse 5 V boost, hardware capped 500..1500 mA)
  selfPoweredDock = 1,     // an external supply sources VBUS while we host
  busPoweredSinkHost = 2,  // sink-host without a confirmed PD supply
  diagnostic = 3,
};

struct UsbPowerInputs {
  int vbusDirection = 1;           // +1 we source, 0 we sink, -1 unknown
  bool sinkHost = false;           // host while sinking, without external power
  bool superSpeedActive = true;    // QMP SuperSpeed link (false: high speed only)
  uint16_t pdPartnerSourceMa = 0;  // PD source contract in mA
  uint16_t sc8541LimitMa = 1500;   // SC8541 OTG cap on piano (500..1500 mA)
  bool externalPowerPresent = false;
  bool diagnostic = false;
};

struct NubPowerProfile {
  UsbPowerSource source = UsbPowerSource::otgReverseBoost;
  uint32_t currentAvailableMa = 900;      // "AAPL,current-available"
  uint32_t currentExtraMa = 600;          // "AAPL,current-extra"
  uint32_t maxCurrentPerPortMa = 1500;    // "AAPL,max-port-current"
  uint32_t sleepCurrentAvailableMa = 0;   // "AAPL,current-in-sleep"
  uint32_t sleepMaxPortCurrentMa = 0;     // "AAPL,max-port-current-in-sleep"
  bool builtIn = false;                   // Type-C root port, not a soldered internal hub
  bool disableU1Init = true;              // "u1-init-disable" (hubs, HID and DACs on this port)
  bool disableU2Init = true;              // "u2-init-disable" (prevents U2 sleep drops)
};

constexpr uint32_t clampU32(uint32_t v, uint32_t lo, uint32_t hi) { return v < lo ? lo : (v > hi ? hi : v); }

constexpr NubPowerProfile selectNubPowerProfile(const UsbPowerInputs &in)
{
  NubPowerProfile out;
  out.sleepCurrentAvailableMa = 0;
  out.sleepMaxPortCurrentMa = 0;
  out.builtIn = false;
  out.disableU1Init = true;
  out.disableU2Init = true;

  if (in.diagnostic || in.vbusDirection < 0) {
    out.source = UsbPowerSource::diagnostic;
    out.currentAvailableMa = in.superSpeedActive ? 900u : 500u;
    out.currentExtraMa = 0u;
    out.maxCurrentPerPortMa = out.currentAvailableMa;
    return out;
  }

  if (in.vbusDirection == 1) {
    out.source = UsbPowerSource::otgReverseBoost;
    const uint32_t cap = clampU32(in.sc8541LimitMa, 500u, 1500u);
    const uint32_t base = in.superSpeedActive ? 900u : 500u;
    out.currentAvailableMa = base <= cap ? base : cap;
    out.currentExtraMa = cap - out.currentAvailableMa;
    out.maxCurrentPerPortMa = cap;
    return out;
  }

  // vbusDirection == 0: we sink VBUS (a dock, hub or monitor supplying bus power).
  if (in.externalPowerPresent || in.pdPartnerSourceMa >= 1500u) {
    out.source = UsbPowerSource::selfPoweredDock;
    const uint32_t ceiling = in.pdPartnerSourceMa >= 3000u ? 3000u : 2100u;
    out.currentAvailableMa = in.superSpeedActive ? 1500u : 900u;
    out.currentExtraMa = ceiling - out.currentAvailableMa;
    out.maxCurrentPerPortMa = ceiling;
    return out;
  }

  out.source = UsbPowerSource::busPoweredSinkHost;
  out.currentAvailableMa = in.superSpeedActive ? 900u : 500u;
  out.currentExtraMa = in.sinkHost ? (1500u - out.currentAvailableMa) : 0u;
  out.maxCurrentPerPortMa = in.sinkHost ? 1500u : out.currentAvailableMa;
  return out;
}

}   // namespace pianousbhost
