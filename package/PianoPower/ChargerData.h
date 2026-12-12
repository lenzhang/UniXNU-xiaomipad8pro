// SPDX-License-Identifier: BSD-2-Clause-Patent
// The ChargerData dictionary the battery publishes next to AdapterDetails (PianoBattery.cpp, piano-power-ps=1): whether the battery
// charges and, when a source is connected, why it does not or why slowly. Without it powerd and the menu bar can only say
// "AC attached; not charging" for every hold the policy takes (the 80 % limit, a thermal stop, the charging restart, the pause),
// which reads as a fault. Pure: no I/O, host-tested in tests/chargerdata_acsync_host.cpp.
//
// The reason values are this driver's own (no Apple header defines them), one value per reason, the highest-priority one
// published; 0 always means none:
//   NotChargingReason (a source is connected and the battery does not charge; 0 while charging or on battery)
//     0x8       kNotChargingPause     cfg.pause (machdep.piano_power_pause): the charger powers the system, the battery waits
//     0x400000  kNotChargingSocHold   the charge limit's SoC hold (ChargePolicy.c stop/resume, 80/75 or the user's limit): the
//                                     value of a charge-inhibit hold on the Macs whose ChargerData this mirrors
//     0x2       kNotChargingThermal   a temperature stop (battery hot/cold, the warm float hold) or a board thermistor holding the
//                                     input limit (connector >= 60 degC: 100 mA; charger >= 85 degC: 500 mA)
//     0x4       kNotChargingRestart   the charging restart (cfg.kick) has the enable at 0 for its stop/resume
//     0x1       kNotChargingGeneric   anything else (full, a fault, a stale gauge, the firmware's own stop, no policy at all)
//   SlowChargingReason (charging, with the input limit capped below what the source offers; 0 otherwise)
//     0x1       kSlowChargingThermal  a board thermistor caps the input limit (CONN_HOT_C / CHGR_HOT_C)
//     0x2       kSlowChargingPort     an SDP computer port: the 500 mA USB 2.0 row
#ifndef PIANO_POWER_CHARGER_DATA_H
#define PIANO_POWER_CHARGER_DATA_H
#include <stdint.h>
#include "BatteryMap.h"
#include "ChargePolicy.h"

namespace pianopower {

constexpr uint32_t kNotChargingNone = 0, kNotChargingGeneric = 0x1, kNotChargingThermal = 0x2, kNotChargingRestart = 0x4,
                   kNotChargingPause = 0x8, kNotChargingSocHold = 0x400000;
constexpr uint32_t kSlowChargingNone = 0, kSlowChargingThermal = 0x1, kSlowChargingPort = 0x2;

// What the policy's last decision says about a connected source (the publisher's BatteryValues hold flags).
inline void mapChargerHolds(BatteryValues &v, const PianoChargeState &s, const PianoChargePlan &p)
{
  const bool iclThermal = p.icl_why == PIANO_CHG_ICL_CONN || p.icl_why == PIANO_CHG_ICL_CHGR;
  v.holdPause = p.why_off == PIANO_CHG_OFF_PAUSE;
  v.holdSoc = p.why_off == PIANO_CHG_OFF_LIMIT || s.hold;
  v.holdThermal = p.why_off == PIANO_CHG_OFF_HOT || p.why_off == PIANO_CHG_OFF_COLD || p.why_off == PIANO_CHG_OFF_WARM_FV ||
                  iclThermal;
  v.holdRestart = p.kick_stage == PIANO_CHG_KICK_STOPPING || p.kick_stage == PIANO_CHG_KICK_RESUMING;
  v.slowThermal = iclThermal;
  v.slowPort = p.cls == PIANO_CHG_C_SDP;
}

struct ChargerDataPub {
  bool isCharging = false;
  uint32_t notChargingReason = kNotChargingNone, slowChargingReason = kSlowChargingNone;
};

inline ChargerDataPub chargerData(const BatteryValues &v)
{
  ChargerDataPub d;
  d.isCharging = v.external && v.charging;
  if (!v.external) return d;
  if (d.isCharging) {
    d.slowChargingReason = v.slowThermal ? kSlowChargingThermal : v.slowPort ? kSlowChargingPort : kSlowChargingNone;
    return d;
  }
  d.notChargingReason = v.holdPause ? kNotChargingPause : v.holdSoc ? kNotChargingSocHold : v.holdThermal ? kNotChargingThermal :
                        v.holdRestart ? kNotChargingRestart : kNotChargingGeneric;
  return d;
}

}  // namespace pianopower
#endif
