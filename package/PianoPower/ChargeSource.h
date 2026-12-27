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

namespace pianopower {

constexpr int32_t kSourceOnlineMv = 4000;     // ChargePolicy.c ONLINE_MV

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

}  // namespace pianopower
#endif
