// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Tsens.h"
#include <HidSensor.h>

namespace pianothermal {
// SensorsDeciC is PianoThermal::publish's [controller][sensor] snapshot.
// Only passive zones belong to the cluster or GPU. The GPU controller also
// measures the modem, cameras and video hardware.
inline bool readThermalHid(const OSData *data, unsigned controller, int32_t &raw)
{
  int16_t row[kMaxSensors];
  const void *bytes = data->getBytesNoCopy(controller * sizeof row, sizeof row);
  if (!bytes) return false;
  __builtin_memcpy(row, bytes, sizeof row);
  const auto &map = kMap[controller];
  raw = -32768;  // no usable reading
  for (unsigned i = 0; i < map.count; ++i)
    if (map.sensors[i].passiveDeci && row[i] > raw) raw = row[i];
  return raw != -32768;
}

inline constexpr pianohid::Sensor kThermalHidSensors[] = {
  {"eACC MTR Temp Sensor0", unsigned(Group::cpu0), pianohid::kTemperature, 10},
  {"pACC MTR Temp Sensor0", unsigned(Group::cpu1), pianohid::kTemperature, 10},
  {"GPU MTR Temp Sensor0", unsigned(Group::gpu), pianohid::kTemperature, 10},
};
}

PIANO_HID_SENSOR_SERVICE(PianoThermalHidService, "SensorsDeciC", pianothermal::readThermalHid)

namespace pianothermal {
inline void publishThermalHid(IOService *owner)
{
  pianohid::publish<PianoThermalHidService>(owner, kThermalHidSensors);
}
}
