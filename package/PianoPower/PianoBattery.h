// SPDX-License-Identifier: BSD-2-Clause-Patent
// The battery as macOS reads it (piano-power-ps=1): an IOPMPowerSource published under PianoPower and refreshed on each report
// cycle (PianoBattery.cpp). The values come from BatteryMap.h.
#ifndef PIANO_POWER_BATTERY_H
#define PIANO_POWER_BATTERY_H
#include <IOKit/IOService.h>
#include "BatteryMap.h"

// Publishes the power source on the first call with a reading (nothing before: 0 % would read as an empty battery) and updates it
// afterwards; a lost sample marks telemetry stale and clears what is live, retaining the last valid capacities.
// v.shown says what the gauges' half may show (GaugeOwner.h) and v.externalKnown whether the charger's half was seen;
// each is updated without the other, and a gauge value that is not known is taken out. owner: the service it is attached under.
// Returns true once published.
bool pianoBatteryUpdate(IOService *owner, const pianopower::BatteryValues &v);
inline constexpr char kBatteryHidKey[] = "BatteryHIDSample";
void pianoBatteryInvalidate(IOService *owner);

#endif
