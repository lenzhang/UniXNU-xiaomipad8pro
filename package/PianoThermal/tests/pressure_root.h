// SPDX-License-Identifier: GPL-2.0-or-later
// In-memory stand-ins for the power events and registry in thermal_stall_kernel.h.
#pragma once
constexpr auto kIOPMThermalLevelWarningKey = "ThermalWarning", kIOPMCPUPowerLimitsKey = "CPUPowerLimits";
constexpr auto kIOPMCPUPowerLimitProcessorSpeedKey = "Speed", kIOPMCPUPowerLimitProcessorCountKey = "Count";
constexpr auto kIOPMCPUPowerLimitSchedulerTimeKey = "Scheduler";
inline uint32_t gpuReported = UINT32_MAX;
inline bool pressureRecord, refuseLimits;
inline std::map<std::string, unsigned> pressureProperties;
// 0..3 state or -1 unknown. Distinct ranges for warning, speed, online and scheduler.
inline std::vector<int> pressureEvents;
struct IOPMrootDomain {
  IOReturn systemPowerEventOccurred(const OSSymbol *key, uint32_t warning)
  {
    if (!key->isEqualTo(kIOPMThermalLevelWarningKey)) std::abort();
    pressureEvents.push_back(1000 + int(warning));
    return kIOReturnSuccess;
  }
  IOReturn systemPowerEventOccurred(const OSSymbol *key, OSDictionary *limits)
  {
    if (!key->isEqualTo(kIOPMCPUPowerLimitsKey)) std::abort();
    if (refuseLimits) return kIOReturnNotReady;
    auto field = [&](const char *name) { return int(static_cast<OSNumber *>(limits->getObject(name))->v); };
    pressureEvents.push_back(2000 + field("Speed"));
    pressureEvents.push_back(3000 + field("Count"));
    pressureEvents.push_back(4000 + field("Scheduler"));
    return kIOReturnSuccess;
  }
};
inline IOPMrootDomain *getPMRootDomain()
{
  static IOPMrootDomain root;
  return pressureRecord ? &root : nullptr;
}
inline int32_t pressureDeci = 450, pressureBackground = 450, pressureQuiet = 34000;
inline unsigned pressureController, pressureSensor = 1;
