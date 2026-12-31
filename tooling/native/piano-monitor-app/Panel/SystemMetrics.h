// SPDX-License-Identifier: BSD-2-Clause-Patent
// System metrics: Mach CPU and VM counters, NET_RT_IFLIST2 throughput and AppleSmartBattery power.
#import <Foundation/Foundation.h>
#import "Profile.h"

typedef struct {
    BOOL valid;
    double totalPercent;
    double userPercent;
    double systemPercent;
} ErhaiCpuSample;

typedef struct {
    BOOL valid;
    uint64_t totalBytes;
    uint64_t usedBytes;
    uint64_t appBytes;
    uint64_t wiredBytes;
    uint64_t compressedBytes;
    uint64_t availableBytes;
    double usedPercent;
} ErhaiMemSample;

typedef struct {
    BOOL valid;
    BOOL activeLink;
    ErhaiNetLinkKind primaryKind;
    char primaryInterface[16];
    uint64_t rxBytesPerSec;
    uint64_t txBytesPerSec;
    uint64_t sessionRxBytes;
    uint64_t sessionTxBytes;
    uint64_t totalRxPackets;
    uint64_t totalTxPackets;
    uint64_t totalErrors;
} ErhaiNetSample;

typedef struct {
    BOOL valid;
    BOOL batteryInstalled;
    BOOL online;          // AppleRawExternalConnected (fallback: ExternalConnected)
    BOOL charging;
    BOOL fullyCharged;
    int percent;
    int voltageMv;        // the cell
    int amperageMa;
    BOOL temperatureValid;
    double temperatureC;
    unsigned timeToFullMin;   // 0: unknown
    unsigned timeToEmptyMin;
    char adapterDescription[64];
    BOOL healthValid;
    double healthPct;     // full charge capacity over design capacity
    BOOL cyclesValid;
    unsigned cycleCount;
    uint32_t inputMv;
    uint32_t inputMa;
    // Watts: from the charger (its rating where nothing measures it), drawn by the system and into the battery
    // (negative while it discharges); 0 when unknown.
    double inputW;
    double loadW;
    double batteryW;
    // Charging at 18 W or more, or from an adapter the profile names fast.
    BOOL fastCharging;
} ErhaiPowerSample;

NS_ASSUME_NONNULL_BEGIN

@interface ErhaiMetricsCollector : NSObject

- (instancetype)initWithProfile:(ErhaiProfile *)profile;

@property (nonatomic, readonly, copy, nullable) NSString *kernelRelease;

- (ErhaiCpuSample)sampleCpu;
- (ErhaiMemSample)sampleMemory;
- (ErhaiNetSample)sampleNetwork;
- (ErhaiPowerSample)readPowerFull:(BOOL)full;
@end

NS_ASSUME_NONNULL_END
