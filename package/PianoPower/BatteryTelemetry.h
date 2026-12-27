// SPDX-License-Identifier: BSD-2-Clause-Patent
// From PowerValues.h and PowerSourceMap.h. See NOTICE.full-stats-1227.md.
#pragma once
#include <stdint.h>
#include "ChargeContract.h"
#include "ChargePolicy.h"
#include "PianoMca.h"

namespace pianopower {
// ErhaiPower #618: notifications on a weak supply can exceed 40 Hz. Bring
// the next scheduled sweep forward without postponing an earlier request.
inline void batteryRefreshOnNotification(uint64_t started, uint64_t &due) {
    constexpr uint64_t notifiedPeriodMs = 250;
    if (started + notifiedPeriodMs < due) due = started + notifiedPeriodMs;
}

// How the source is classified for macOS: Description in AdapterDetails and
// FamilyCode (IOPM.h kIOPSFamilyCode*) both come from this one value.
enum class AdapterKind : uint8_t {
    None, UsbHost, UsbCdp, Dedicated, QuickCharge, TypeC, UsbPd, UsbPdPps
};
struct UsbHvcEntry {
    uint32_t maxMv, maxMa;
};
static constexpr unsigned kMaxHvcEntries = 7;

// USB Power Delivery 3.0 specification section 6.4.1.2 (Source_Capabilities):
// decode fixed (00b), variable (10b) and PPS APDO (1100b) PDOs into HVC entries,
// mapping the 1-based RDO object position to the compressed output index.
inline unsigned decodeUsbHvcMenu(const uint32_t *pdos, unsigned count,
                                 UsbHvcEntry out[kMaxHvcEntries],
                                 uint32_t selectedObject = 0, uint32_t *selectedIndex = nullptr) {
    unsigned n = 0;
    if (selectedIndex) *selectedIndex = 0;
    if (!pdos) return 0;
    for (unsigned i = 0; i < count && i < kMaxHvcEntries; ++i) {
        const uint32_t pdo = pdos[i];
        uint32_t mv = 0, ma = 0;
        if ((pdo >> 30) == 0u) {
            mv = ((pdo >> 10) & 0x3ffu) * 50u;
            ma = (pdo & 0x3ffu) * 10u;
        } else if ((pdo >> 30) == 2u) {
            mv = ((pdo >> 20) & 0x3ffu) * 50u;
            ma = (pdo & 0x3ffu) * 10u;
        } else if ((pdo >> 28) == 0xcu) {
            mv = ((pdo >> 17) & 0xffu) * 100u;
            ma = (pdo & 0x7fu) * 50u;
        }
        if (mv && ma) {
            if (selectedIndex && selectedObject == i + 1u) *selectedIndex = n;
            out[n++] = {mv, ma};
        }
    }
    return n;
}

inline int64_t divRoundSigned(int64_t num, int64_t den) {
    return num >= 0 ? (num + den / 2) / den : (num - den / 2) / den;
}

inline const char *adapterDescription(AdapterKind k) {
    switch (k) {
        case AdapterKind::UsbPdPps: return "PD PPS";
        case AdapterKind::UsbPd: return "PD";
        case AdapterKind::QuickCharge: return "QC";
        case AdapterKind::Dedicated: return "USB DCP";
        case AdapterKind::UsbCdp: return "USB CDP";
        case AdapterKind::TypeC: return "USB-C";
        case AdapterKind::UsbHost: return "USB";
        case AdapterKind::None: default: return nullptr;
    }
}

// Display only. Use the path and the input type already chosen by Piano's policy.
// The numeric USB type codes in Xiaomi MCA differ from the OPLUS ones.
inline AdapterKind classifyAdapter(int path, int type, bool pd, bool pps, bool pump) {
    if (pump || path == PIANO_CHG_PATH_PPS_9V) return AdapterKind::UsbPdPps;
    if (path == PIANO_CHG_PATH_QC_9V) return AdapterKind::QuickCharge;
    if (path == PIANO_CHG_PATH_PD_9V) return AdapterKind::UsbPd;
    if (pd) return pps ? AdapterKind::UsbPdPps : AdapterKind::UsbPd;
    switch (type) {
        case PIANO_CHG_T_PPS: case PIANO_CHG_T_PD_VERIFY: return AdapterKind::UsbPdPps;
        case PIANO_CHG_T_PD: return AdapterKind::UsbPd;
        case PIANO_CHG_T_HVDCP: case PIANO_CHG_T_HVDCP3:
        case PIANO_CHG_T_HVDCP3_B: case PIANO_CHG_T_HVDCP3P5: return AdapterKind::QuickCharge;
        case PIANO_CHG_T_DCP: case PIANO_CHG_T_OCP: return AdapterKind::Dedicated;
        case PIANO_CHG_T_CDP: return AdapterKind::UsbCdp;
        case PIANO_CHG_T_SDP: return AdapterKind::UsbHost;
        default: return AdapterKind::TypeC;
    }
}

struct BatteryTelemetry {
    AdapterKind adapterKind = AdapterKind::None;
    unsigned hvcCount = 0;
    uint32_t hvcIndex = 0;
    UsbHvcEntry hvcMenu[kMaxHvcEntries]{};
    uint32_t systemVoltageInMv = 0, systemCurrentInMa = 0;
    uint64_t systemPowerInMw = 0, systemLoadMw = 0;
    int64_t batteryPowerMw = 0;

    void measureInput(int32_t mv, int32_t ma) {
        systemVoltageInMv = mv > 0 ? uint32_t(mv) : 0;
        systemCurrentInMa = ma > 0 ? uint32_t(ma) : 0;
        systemPowerInMw = (uint64_t(systemVoltageInMv) * systemCurrentInMa + 500ULL) / 1000ULL;
        const int64_t loadMw = int64_t(systemPowerInMw) - batteryPowerMw;
        systemLoadMw = loadMw > 0 ? uint64_t(loadMw) : 0;
    }
};

// Retains the last valid cycle count across transient gauge timeouts on the internal pack.
struct PackCycles {
    bool known = false;
    uint32_t count = 0;
    bool update(bool has, uint32_t value) {
        if (has) { count = value; known = true; }
        return known;
    }
};
}  // namespace pianopower
