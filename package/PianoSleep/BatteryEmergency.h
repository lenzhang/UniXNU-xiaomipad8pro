// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: drivers/soc/power/PowerSource.cpp, emergency part of apply().
// Piano keeps the sleep attempt in IOPMrootDomain across wake, and retains
// its independent confirmed shutdown. See PianoPower/NOTICE-full-critical-1227.md.
#pragma once
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPrivate.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include "../PianoPower/BatteryReserve.h"
#include "../PianoPower/CriticalBattery.h"

namespace pianopower {

// The driver is serialized on PianoPower's worker. Withdraw BEFORE clearing
// the wake slot or delivering a shutdown. Only request AFTER arming it.
struct BatteryEmergency {
  bool request;
  bool supply;
  uint32_t period;

  BatteryEmergency(const BatteryValues *v, int mode, CritPhase phase, uint32_t ordinaryPeriod)
  {
    request = mode == 2 && v && batteryReserve().critical && phase != CritPhase::asked;
    // Rp during negotiation can stop entry. It cannot prove recovery while
    // the battery is still draining, nor can a gauge rebound on battery.
    // With a request, report physical attachment for the entry baseline.
    // On withdrawal, report whether the supply actually carries the load.
    const bool external = v && batteryReserve().external;
    supply = request ? v->external : external && v->instantMa >= 0;
    period = critCheckPeriod(mode >= 1, external, ordinaryPeriod);
    // Suspend stops gauge reads. At reserve use 0088's shortest battery
    // check, the existing confirmation interval, instead of waiting 30 min.
    if (request && period) period = CritLimits{}.confirmMs / 1000;
  }

  void notify() const
  {
    IOService *root = IOService::getPMRootDomain();
    if (!root) return;
    // Each critical poll reaches the root, even between powerd updates.
    // 0188 serializes kIOPMPowerEmergency with entry and wake on the PM side.
    const IOReturn result = root->callPlatformFunction("piano-battery-emergency", false,
        request ? reinterpret_cast<void *>(uintptr_t(kIOPMPowerEmergency)) : nullptr,
        supply ? reinterpret_cast<void *>(uintptr_t(kIOPMSetValue)) : nullptr, nullptr, nullptr);
    if (request && result == kIOReturnSuccess)
      IOLog("PianoPower: battery: requested emergency sleep\n");
  }
};
} // namespace pianopower
