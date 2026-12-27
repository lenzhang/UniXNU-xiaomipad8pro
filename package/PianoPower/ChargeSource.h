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
