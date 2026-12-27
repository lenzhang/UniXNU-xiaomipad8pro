// SPDX-License-Identifier: BSD-2-Clause-Patent
// System metrics for ErhaiStatus: Mach CPU and VM counters, NET_RT_IFLIST2 throughput, AppleSmartBattery power, and
// the details the panel shows, from the system or from the device profile's sources.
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

enum { kErhaiMaxClusters = 4 };

// Cluster i is named by the panel model's clusterNames[i].
typedef struct {
    unsigned cores;
    BOOL freqValid;
    double mhz;
    double limitMhz;      // the ceiling, else the maximum; 0 when neither is set
} ErhaiClusterInfo;

// What a details sample reads; the panel asks only for what it shows.
typedef NS_OPTIONS(uint32_t, ErhaiDetail) {
    ErhaiDetailClusters = 1u << 0,
    ErhaiDetailCpuTemp = 1u << 1,
    ErhaiDetailMemory = 1u << 2,
    ErhaiDetailLoad = 1u << 3,
    ErhaiDetailAddresses = 1u << 4,
    ErhaiDetailSpeedLimit = 1u << 5,
    ErhaiDetailHardware = 1u << 6,
};

// Profile sources found on this machine; a configured source that is not found hides what it feeds.
typedef NS_OPTIONS(uint32_t, ErhaiAvailable) {
    ErhaiAvailableClusterFreq = 1u << 0,
    ErhaiAvailableCpuTemp = 1u << 1,
    ErhaiAvailableSpeedLimit = 1u << 2,
    ErhaiAvailableGpuFreq = 1u << 3,
};

// The panel's details, sampled while it shows them.
typedef struct {
    ErhaiAvailable available;
    unsigned clusterCount;
    ErhaiClusterInfo clusters[kErhaiMaxClusters];
    BOOL cpuTempValid;
    double cpuTempC;
    BOOL speedLimitValid;
    double speedLimitPct;
    BOOL loadValid;
    double load[3];
    BOOL swapValid;
    uint64_t swapUsedBytes;
    BOOL pressureValid;
    int pressureLevel;    // kern.memorystatus_vm_pressure_level: 1 normal, 2 warn, 4 critical

    // The primary interface's IPv4 address, else the first routable one.
    char addressInterface[16];
    char address[16];

    BOOL gpuIrqActive;
    BOOL gpuTempValid;
    double gpuTempC;
    BOOL skinTempValid;
    double skinTempC;
    BOOL gpuFreqValid;
    double gpuMaxMhz;
    double gpuLimitMhz;   // the clock the GPU may run at now; 0 when not limited

    BOOL displayValid;
    uint32_t displayWidthPx;
    uint32_t displayHeightPx;
    double displayRefreshHz;
    BOOL brightnessValid;
    double brightnessPct;

    BOOL storageValid;
    uint64_t storageTotalBytes;
    uint64_t storageUsedBytes;

    uint64_t uptimeSeconds;
} ErhaiPanelDetails;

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

// What does not change while the app runs.
@property (nonatomic, readonly, copy) NSString *machineName;
// Names of the CPU clusters, fastest first: the profile's, else the system's.
@property (nonatomic, readonly, copy) NSArray<NSString *> *clusterNames;
@property (nonatomic, readonly, copy, nullable) NSString *gpuName;
@property (nonatomic, readonly, copy, nullable) NSString *kernelRelease;

- (ErhaiCpuSample)sampleCpu;
- (ErhaiMemSample)sampleMemory;
- (ErhaiNetSample)sampleNetwork;
- (ErhaiPanelDetails)sampleDetails:(ErhaiDetail)what primaryInterface:(nullable const char *)primaryIf;
- (ErhaiPowerSample)readPowerFull:(BOOL)full;
// The display mode is read again after the screen parameters change.
- (void)displayChanged;

@end

NS_ASSUME_NONNULL_END
