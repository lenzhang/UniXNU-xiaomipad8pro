// SPDX-License-Identifier: BSD-2-Clause-Patent
// What is plugged in: one reading of the charger firmware's type, the port's advertisement and the partner's data role, for the
// policy (ChargeLink.h), for what macOS is shown and for whether the port's data lines may be touched.
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, drivers/soc/power/ChargeFacts.h (classify),
// ChargeSupply.h (portUA) and PowerSourceMap.h (classifyAdapter); see UPSTREAM-full-chargepc-1227.
// The type codes are Xiaomi's (ChargePolicy.h PIANO_CHG_T_*), not the donor's battery manager's. Portable, no I/O.
#ifndef PIANO_POWER_CHARGE_SOURCE_H
#define PIANO_POWER_CHARGE_SOURCE_H
#include <stdint.h>
#include "ChargePolicy.h"
#include "ChargeContract.h"
#include "BatteryTelemetry.h"   // AdapterKind and classifyAdapter: the one classification for what macOS is shown

namespace pianopower {

constexpr int32_t kSourceOnlineMv = 4000;     // ChargePolicy.c ONLINE_MV
constexpr uint32_t kDefaultRpMa = 500;        // the USB default: no current advertised beyond the data port's own

// The partner is a USB device to us: a hub or a dock, also one that powers the tablet. UCSI partner type: 2 a device (UFP),
// 4 a powered cable with one behind it.
inline bool peripheralPartner(const PianoChargeContract &c)
{
  const unsigned partner = c.status_raw[3] >> 5;
  return c.connected && (partner == 2 || partner == 4);
}

// A dock's D+/D- carry its USB devices, beside a display too, so what the firmware detected on them is neither a DCP nor a QC charger:
// the QC voltage request (0x2011) drives those lines. What a dock gives is its Type-C current or its PD contract.
inline int32_t sourceType(int32_t type, bool peripheral)
{
  return peripheral && piano_charge_class(type) == PIANO_CHG_C_DCP ? int32_t(PIANO_CHG_T_TYPEC) : type;
}

// The current the port advertises, kept while a reading of the port says nothing and VBUS is still there. It ends with the source:
// VBUS gone, the port empty or sourced by us, another cable.
class SourceOffer {
 public:
  void replaced() { ma_ = 0; }

  void settle(PianoChargeInput &x)
  {
    const bool bus = (x.valid & PIANO_CHG_IN_BUS) != 0, port = (x.valid & PIANO_CHG_IN_TYPEC) != 0;
    if (x.physical_detach || (x.valid & PIANO_CHG_IN_OWN_BUS) || (port && !x.typec_source) ||
        (bus && x.bus_mv < kSourceOnlineMv)) {
      ma_ = 0;
    } else if (port) {
      ma_ = x.rp_ma;
    } else if (ma_ && bus) {
      x.valid |= PIANO_CHG_IN_TYPEC;
      x.typec_source = 1;
      x.rp_ma = ma_;
    }
  }

 private:
  uint32_t ma_ = 0;
};

// The adapter's kind for p.adapterKind (BatteryTelemetry.h), from the decision's own facts after fill() has put the type right
// (a validated contract, a stale PD type, a dock) and the path the policy took. classifyAdapter is the one kind table; the family
// code (PianoBattery.cpp) and the Description in macOS's AdapterDetails both come from that value.
inline AdapterKind sourceKind(const PianoChargeInput &x, int path)
{
  if (x.physical_detach || (x.valid & PIANO_CHG_IN_OWN_BUS) || !(x.valid & PIANO_CHG_IN_BUS) || x.bus_mv < kSourceOnlineMv)
    return AdapterKind::None;
  if (x.valid & PIANO_CHG_IN_CONTRACT)
    return x.contract_protocol == PIANO_CONTRACT_PPS ? AdapterKind::UsbPdPps : AdapterKind::UsbPd;
  return classifyAdapter(path, (x.valid & PIANO_CHG_IN_TYPE) ? x.type : int32_t(PIANO_CHG_T_UNKNOWN), false, false, false);
}

// What a source without a PD contract is good for at 5 V: its advertisement above the USB default, else what its class gives. The
// battery's, the board's and the user's limits do not change it. 0: a contract says it.
inline uint32_t sourceMa(const PianoChargeInput &x, AdapterKind kind)
{
  if (kind == AdapterKind::None || kind == AdapterKind::UsbPd || kind == AdapterKind::UsbPdPps) return 0;
  if ((x.valid & PIANO_CHG_IN_TYPEC) && x.typec_source && x.rp_ma > kDefaultRpMa) return x.rp_ma;
  const uint32_t row = piano_charge_icl_5v_cap(piano_charge_class(x.type), 0, PIANO_CHG_ICL_5V_STOCK_MAX);
  return row ? row : kDefaultRpMa;   // a type the firmware has not named yet
}

}  // namespace pianopower
#endif
