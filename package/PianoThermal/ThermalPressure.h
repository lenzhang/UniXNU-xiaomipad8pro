// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: lenzhang/UniXNU-xiaomipad8pro@2438556c77c90c22c7b76e57eb8b40c44b35f1af
// GPU ceiling ABI and SCMI/TSENS transport follow Sm8750Thermal, copyright 2026 Leo Zhang.
// Hardware reference: linux-sm8750 91cf63eb6f80c6dec942f7bdc95cb6b031677387 (erhai-v0.12.2),
// drivers/cpufreq/scmi-cpufreq.c, drivers/firmware/arm_scmi/{driver.c,perf.c,quirks.c},
// kernel/sched/cpufreq_schedutil.c, drivers/thermal/qcom/tsens-v2.c and arch/arm64/boot/dts/qcom/sm8750-erhai.dts.
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Adapted from Sm8750Thermal.cpp and ThermalEnvelope.h. See NOTICE-full-pressure-1227.md.
#pragma once
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include "Envelope.h"
#include "Policy.h"
#include "Trips.h"

namespace pianothermal::pressure {

enum class Stage : uint8_t { Nominal = 0, Fair = 1, Serious = 2, Critical = 3 };

// Thermal_Level_Warning (<IOKit/pwr_mgt/IOPM.h>: kIOPMThermalLevelNormal = 0, kIOPMThermalLevelDanger = 5,
// kIOPMThermalLevelCrisis = 10). Sending Danger (5) or Crisis (10) causes IOPMrootDomain / powerd to post
// com.apple.system.power.thermal_warning, spawn ThermalTrap.app (blanking the display), and latch powerd into
// Thermal Emergency Sleep ("Cannot sustain full wake due to emergency sleep"). Per UPSTREAM and docs/drivers/thermal.md
// section 5, root-domain thermal warnings and emergency sleep are never used; critical trips halt directly.
constexpr uint32_t iopmThermalWarningLevel(Stage)
{
    return 0u;
}

// kIOPMCPUPowerLimitProcessorSpeedKey, percent of the fastest level.
constexpr uint32_t cpuSpeedLimitPercent(uint32_t ceilingKhz, uint32_t maxKhz)
{
    if (!maxKhz || ceilingKhz >= maxKhz) return 100u;
    const uint32_t pct = uint32_t((uint64_t(ceilingKhz) * 100u + maxKhz / 2u) / maxKhz);
    return pct ? pct : 1u;
}

// Only cooling votes belong in the speed limit. Using Governor::ceiling
// would turn power source, user mode, firmware and demand into heat.
struct Reading {
    Stage stage = Stage::Nominal;
    uint32_t speed = 100;
    int32_t peak = INT32_MIN, gpuPeak = INT32_MIN;

    void raise(Stage value) { if (value > stage) stage = value; }

    void sample(const Monitor &m, const trips::State &tripsNow, State protection,
                const Governor *cpu, const bool *ready, const perf::EnvelopeCap *skin, bool envelope)
    {
        if (protection == State::critical) stage = Stage::Critical;
        if (protection == State::passive) raise(Stage::Serious);
        // A warm log alone has no cooling action. Use the existing hysteresis
        // bits, including the GPU guard's two thresholds and the CPU cut.
        for (unsigned c = 0; c < kControllers; ++c) {
            bool passive = false;
            for (unsigned s = 0; s < kMap[c].count; ++s) {
                const auto bits = tripsNow.reached(c, s);
                const auto hit = [bits](trips::Role r) { return bits & (1u << unsigned(r)); };
                if (trips::isGpuDie(c, s)) {
                    if (m.fresh(c, s) && m.deci(c, s) > gpuPeak) gpuPeak = m.deci(c, s);
                    if (hit(trips::Role::second)) raise(Stage::Serious);
                    else if (hit(trips::Role::limit)) raise(Stage::Fair);
                } else if (trips::isCpuZone(c, s)) {
                    if (m.fresh(c, s) && m.deci(c, s) > peak) peak = m.deci(c, s);
                    passive |= hit(trips::Role::limit);
                    if (hit(trips::Role::cut)) raise(Stage::Serious);
                }
            }
            if (!kMap[c].cpuFirst) continue;
            const auto &g = cpu[c];
            const auto &cap = skin[c];
            if (passive) raise(Stage::Fair);
            if (envelope && cap.step() >= 0)
                raise(cap.step() >= int(perf::kEnvelopeCeiling) ? Stage::Serious : Stage::Fair);
            if (!ready[c]) continue;
            unsigned level = protection == State::critical ? 0 : g.limit();
            if (!level && passive)
                raise(Stage::Serious);
            if (envelope && cap.khz() && !cap.fault() && cap.khz() < g.khz(level))
                level = g.fastestAtMost(cap.khz());
            const auto pct = cpuSpeedLimitPercent(g.khz(level), g.khz(g.count() - 1));
            if (pct < speed) speed = pct;
        }
    }
};

// Owned by the service. Only the poll thread publishes, after both clusters
// have taken the sweep and before a confirmed critical halt.
class Publisher {
    const OSSymbol *warningKey = nullptr, *limitsKey = nullptr;
    int state = -1, rootState = -1;
    uint32_t warning = UINT32_MAX, speed = 0;
    int32_t lastSkin = INT32_MIN, lastPeak = INT32_MIN, lastGpu = INT32_MIN;

    static void temperature(IOService &owner, const char *name, int32_t value, int32_t &last)
    {
        if (value == last) return;
        if (value == INT32_MIN) owner.removeProperty(name);
        else if (!owner.setProperty(name, uint64_t(uint32_t(value)), 32)) return;
        last = value;
    }

    [[gnu::noinline]] void sendLimits(IOPMrootDomain *root, const Reading &r, unsigned online)
    {
        OSDictionary *limits = OSDictionary::withCapacity(3);
        OSNumber *speedNum = OSNumber::withNumber(r.speed, 32);
        OSNumber *cpusNum = OSNumber::withNumber(online, 32);
        OSNumber *schedNum = OSNumber::withNumber(100ULL, 32);
        if (limits && speedNum && cpusNum && schedNum &&
            limits->setObject(kIOPMCPUPowerLimitProcessorSpeedKey, speedNum) &&
            limits->setObject(kIOPMCPUPowerLimitProcessorCountKey, cpusNum) &&
            limits->setObject(kIOPMCPUPowerLimitSchedulerTimeKey, schedNum) &&
            root->systemPowerEventOccurred(limitsKey, limits) == kIOReturnSuccess) {
            speed = r.speed;
            rootState = int(r.stage);
        }
        OSSafeReleaseNULL(schedNum);
        OSSafeReleaseNULL(cpusNum);
        OSSafeReleaseNULL(speedNum);
        OSSafeReleaseNULL(limits);
    }

 public:
    void start()
    {
        warningKey = OSSymbol::withCStringNoCopy(kIOPMThermalLevelWarningKey);
        limitsKey = OSSymbol::withCStringNoCopy(kIOPMCPUPowerLimitsKey);
    }

    void stop(IOService &owner)
    {
        owner.removeProperty("thermal-state");
        OSSafeReleaseNULL(warningKey);
        OSSafeReleaseNULL(limitsKey);
    }

    [[gnu::noinline]] void publish(IOService &owner, const Reading &r, bool valid, const perf::Skin &skin, unsigned online)
    {
        temperature(owner, "skin-mC", skin.valid ? skin.milliC : INT32_MIN, lastSkin);
        temperature(owner, "hottest-cpu-deci-c", r.peak, lastPeak);
        temperature(owner, "gpu-temp-deci-c", r.gpuPeak, lastGpu);
        const int next = valid ? int(r.stage) : -1;
        if (valid) {
            const auto warn = iopmThermalWarningLevel(r.stage);
            if (next == state && rootState == next && warning == warn && speed == r.speed) return;
            owner.setProperty("thermal-warning-level", warn, 32);
            owner.setProperty("cpu-speed-limit", r.speed, 32);
            if (next != state && !owner.setProperty("thermal-state", uint64_t(next), 32)) return;
            IOPMrootDomain *root = IOService::getPMRootDomain();
            if (root && warningKey && warn != warning &&
                root->systemPowerEventOccurred(warningKey, warn) == kIOReturnSuccess)
                warning = warn;
            if (root && limitsKey && (speed != r.speed || next != rootState))
                sendLimits(root, r, online);
        } else if (state >= 0) {
            owner.removeProperty("thermal-state");
            rootState = -1;
        }
        if (next != state) {
            state = next;
            owner.messageClients(kIOMessageServicePropertyChange, const_cast<char *>("thermal-state"));
        }
    }
};
} // namespace pianothermal::pressure
