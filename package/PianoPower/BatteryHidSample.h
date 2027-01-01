// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "PianoBattery.h"

namespace pianopower {
// One immutable registry value per bus sample. A policy update may reuse an old
// gauge reading, so only sampleGauges can restore this after a charger restart.
struct BatteryHidSample {
  int32_t tempDeciC, currentMa, voltageMv;   // tempDeciC: INT32_MIN when no sensor is believed
  uint32_t packs;
};

inline void publishBatteryHidSample(IOService *owner, const PackReading &p)
{
  BatteryHidSample sample{p.tempBad ? INT32_MIN : p.tempDeciC, p.currentMa, p.voltageMv, p.packs};
  if (!p.ok || !owner->setProperty(kBatteryHidKey, &sample, sizeof sample))
    owner->removeProperty(kBatteryHidKey);
}
}
