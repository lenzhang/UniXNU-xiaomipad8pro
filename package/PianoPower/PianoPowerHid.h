// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "BatteryHidSample.h"
#include <HidSensor.h>

namespace pianopower {
// Charge is positive. A single gauge still measures voltage and temperature,
// but cannot give the net current of the parallel packs.
enum BatteryField { Temperature, Current, Voltage };
inline bool readBatteryHid(const OSData *data, unsigned field, int32_t &raw)
{
  BatteryHidSample sample;
  const void *bytes = data->getBytesNoCopy(0, sizeof sample);
  if (!bytes) return false;
  __builtin_memcpy(&sample, bytes, sizeof sample);
  switch (field) {
    case Temperature: raw = sample.tempDeciC; return raw != INT32_MIN;
    case Current: raw = sample.currentMa; return sample.packs == 2;
    case Voltage: raw = sample.voltageMv; return true;
  }
  return false;
}

inline constexpr pianohid::Sensor kBatteryHidSensors[] = {
  {"gas gauge battery", Temperature, pianohid::kTemperature, 10},
  {"Battery Current", Current, pianohid::kCurrent, 1000},
  {"Battery Voltage", Voltage, pianohid::kVoltage, 1000},
};
}

PIANO_HID_SENSOR_SERVICE(PianoPowerHidService, kBatteryHidKey, pianopower::readBatteryHid)
