// SPDX-License-Identifier: BSD-2-Clause-Patent
// System metrics collector for ErhaiStatus.
// Mach host counters, 64-bit NET_RT_IFLIST2 byte counters and AppleSmartBattery.
#import "SystemMetrics.h"
#import "StatusFormat.h"
#include <IOKit/IOKitLib.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <SystemConfiguration/SystemConfiguration.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/route.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>

enum { kErhaiMaxTrackedIfs = 24 };

typedef struct {
    uint16_t index;
    char name[16];
    uint64_t ibytes;
    uint64_t obytes;
} ErhaiIfCounter;

typedef struct {
    uint16_t index;
    char name[16];
    ErhaiNetLinkKind kind;
} ErhaiIfKind;

static BOOL readSysctlU64(const char *name, uint64_t *out) {
    size_t sz = sizeof(*out);
    return sysctlbyname(name, out, &sz, NULL, 0) == 0 && sz == sizeof(*out);
}

static NSString *readSysctlString(const char *name) {
    char buf[64] = "";
    size_t sz = sizeof(buf) - 1;
    if (sysctlbyname(name, buf, &sz, NULL, 0) != 0 || buf[0] == '\0') return nil;
    return [NSString stringWithUTF8String:buf];
}

static BOOL regInt(io_service_t svc, NSString *key, int64_t *out) {
    return ErhaiRegInt(ErhaiRegProperty(svc, key), out);
}

static BOOL regBool(io_service_t svc, NSString *key, BOOL *out) {
    int64_t v = 0;
    if (!regInt(svc, key, &v)) return NO;
    *out = v != 0;
    return YES;
}

@implementation ErhaiMetricsCollector {
    ErhaiProfile *_profile;
    host_t _host;
    vm_size_t _pageSize;
    uint64_t _totalMemBytes;

    BOOL _havePrevCpu;
    uint64_t _prevUser;
    uint64_t _prevNice;
    uint64_t _prevSys;
    uint64_t _prevIdle;
    ErhaiCpuSample _lastCpuSample;

    uint8_t *_netBuf;
    size_t _netBufCap;
    BOOL _haveNetSample;
    uint64_t _prevNetNs;
    uint64_t _cumulativeRx;
    uint64_t _cumulativeTx;
    unsigned _prevIfCount;
    ErhaiIfCounter _prevIfs[kErhaiMaxTrackedIfs];
    ErhaiNetSample _lastNetSample;
    unsigned _ifKindCount;
    ErhaiIfKind _ifKinds[kErhaiMaxTrackedIfs];

    int64_t _designCapacity;

    ErhaiService *_battery;
}

- (instancetype)initWithProfile:(ErhaiProfile *)profile {
    self = [super init];
    if (!self) return nil;
    _profile = profile;
    _host = mach_host_self();
    _pageSize = 4096;
    (void)host_page_size(_host, &_pageSize);
    (void)readSysctlU64("hw.memsize", &_totalMemBytes);

    _battery = [[ErhaiService alloc] initWithClass:@"AppleSmartBattery"];
    _kernelRelease = readSysctlString("kern.osrelease");
    return self;
}

- (void)dealloc {
    if (_host) mach_port_deallocate(mach_task_self(), _host);
    free(_netBuf);
}

// The profile's controller classes first, then the System Configuration type; an Ethernet below a USB host is USB.
- (ErhaiNetLinkKind)classifyInterface:(const char *)name {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOBSDNameMatching(kIOMainPortDefault, 0, name));
    __block ErhaiNetLinkKind kind = ErhaiNetLinkNone;
    if (svc) {
        [_profile.networkClasses enumerateKeysAndObjectsUsingBlock:^(NSString *cls, NSNumber *k, BOOL *stop) {
            if (ErhaiRegConformsUpward(svc, cls.UTF8String)) {
                kind = (ErhaiNetLinkKind)k.integerValue;
                *stop = YES;
            }
        }];
    }
    if (kind == ErhaiNetLinkNone) {
        NSString *bsd = [NSString stringWithUTF8String:name];
        NSArray *all = CFBridgingRelease(SCNetworkInterfaceCopyAll());
        for (id obj in all) {
            SCNetworkInterfaceRef iface = (__bridge SCNetworkInterfaceRef)obj;
            if (![bsd isEqualToString:(__bridge NSString *)SCNetworkInterfaceGetBSDName(iface)]) continue;
            CFStringRef type = SCNetworkInterfaceGetInterfaceType(iface);
            if (CFEqual(type, kSCNetworkInterfaceTypeIEEE80211)) kind = ErhaiNetLinkWiFi;
            else if (CFEqual(type, kSCNetworkInterfaceTypeWWAN)) kind = ErhaiNetLinkCellular;
            break;
        }
    }
    if (kind == ErhaiNetLinkNone) {
        kind = svc && ErhaiRegConformsUpward(svc, "IOUSBHostDevice") ? ErhaiNetLinkUSB : ErhaiNetLinkEthernet;
    }
    if (svc) IOObjectRelease(svc);
    return kind;
}

- (ErhaiNetLinkKind)kindOfInterface:(const char *)name index:(uint16_t)index {
    for (unsigned i = 0; i < _ifKindCount; ++i) {
        if (_ifKinds[i].index == index && strcmp(_ifKinds[i].name, name) == 0) return _ifKinds[i].kind;
    }
    ErhaiNetLinkKind kind = [self classifyInterface:name];
    ErhaiIfKind *slot = &_ifKinds[_ifKindCount < kErhaiMaxTrackedIfs ? _ifKindCount++ : kErhaiMaxTrackedIfs - 1];
    slot->index = index;
    snprintf(slot->name, sizeof(slot->name), "%s", name);
    slot->kind = kind;
    return kind;
}

- (ErhaiCpuSample)sampleCpu {
    ErhaiCpuSample out = {0};
    natural_t cpuCount = 0;
    processor_info_array_t cpuInfo = NULL;
    mach_msg_type_number_t numCpuInfo = 0;
    kern_return_t kr = host_processor_info(_host, PROCESSOR_CPU_LOAD_INFO, &cpuCount, &cpuInfo, &numCpuInfo);
    if (kr != KERN_SUCCESS || !cpuInfo || cpuCount == 0) return out;

    uint64_t user = 0, nice = 0, sys = 0, idle = 0;
    for (natural_t i = 0; i < cpuCount; ++i) {
        const integer_t *ticks = &cpuInfo[(size_t)i * CPU_STATE_MAX];
        user += (uint32_t)ticks[CPU_STATE_USER];
        nice += (uint32_t)ticks[CPU_STATE_NICE];
        sys  += (uint32_t)ticks[CPU_STATE_SYSTEM];
        idle += (uint32_t)ticks[CPU_STATE_IDLE];
    }
    vm_deallocate(mach_task_self(), (vm_address_t)cpuInfo, (vm_size_t)numCpuInfo * sizeof(integer_t));

    if (_havePrevCpu) {
        uint64_t dUser = (user - _prevUser) + (nice - _prevNice);
        uint64_t dSys  = sys - _prevSys;
        uint64_t dIdle = idle - _prevIdle;
        uint64_t dTot  = dUser + dSys + dIdle;
        if (dTot == 0) {
            return _lastCpuSample;
        }
        out.userPercent   = 100.0 * (double)dUser / (double)dTot;
        out.systemPercent = 100.0 * (double)dSys / (double)dTot;
        out.totalPercent  = 100.0 * (double)(dUser + dSys) / (double)dTot;
        out.valid = YES;
        _lastCpuSample = out;
    }
    _prevUser = user;
    _prevNice = nice;
    _prevSys  = sys;
    _prevIdle = idle;
    _havePrevCpu = YES;
    return out;
}

- (ErhaiMemSample)sampleMemory {
    ErhaiMemSample out = {0};
    out.totalBytes = _totalMemBytes;
    vm_statistics64_data_t vm = {0};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    kern_return_t kr = host_statistics64(_host, HOST_VM_INFO64, (host_info64_t)&vm, &count);
    if (kr != KERN_SUCCESS) return out;

    uint64_t appPages = vm.internal_page_count > vm.purgeable_count
        ? (vm.internal_page_count - vm.purgeable_count) : 0;
    uint64_t wiredPages = vm.wire_count;
    uint64_t compPages = vm.compressor_page_count;

    out.appBytes = appPages * (uint64_t)_pageSize;
    out.wiredBytes = wiredPages * (uint64_t)_pageSize;
    out.compressedBytes = compPages * (uint64_t)_pageSize;
    out.usedBytes = (appPages + wiredPages + compPages) * (uint64_t)_pageSize;
    if (out.totalBytes > 0) {
        double pct = 100.0 * (double)out.usedBytes / (double)out.totalBytes;
        out.usedPercent = erhai_clamp_percent(pct);
    }
    out.valid = YES;
    return out;
}

- (ErhaiNetSample)sampleNetwork {
    uint64_t nowNs = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    if (_haveNetSample && nowNs >= _prevNetNs && (nowNs - _prevNetNs) < 50000000ULL) {
        return _lastNetSample;
    }

    ErhaiNetSample out = {0};

    int mib[6] = { CTL_NET, PF_ROUTE, 0, 0, NET_RT_IFLIST2, 0 };
    size_t len = 0;
    BOOL sysctlOk = NO;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        size_t needed = 0;
        if (sysctl(mib, 6, NULL, &needed, NULL, 0) != 0 || needed == 0) {
            return _haveNetSample ? _lastNetSample : out;
        }
        size_t targetCap = needed + (needed >> 2) + 2048;
        if (attempt > 0 && _netBufCap * 2 > targetCap) {
            targetCap = _netBufCap * 2;
        }
        if (targetCap > _netBufCap) {
            uint8_t *nb = (uint8_t *)realloc(_netBuf, targetCap);
            if (!nb) return _haveNetSample ? _lastNetSample : out;
            _netBuf = nb;
            _netBufCap = targetCap;
        }
        len = _netBufCap;
        if (sysctl(mib, 6, _netBuf, &len, NULL, 0) == 0 && len > 0) {
            sysctlOk = YES;
            break;
        }
        if (errno != ENOMEM) {
            return _haveNetSample ? _lastNetSample : out;
        }
    }
    if (!sysctlOk) {
        return _haveNetSample ? _lastNetSample : out;
    }

    ErhaiIfCounter curIfs[kErhaiMaxTrackedIfs];
    unsigned curIfCount = 0;
    uint64_t tickDeltaRx = 0;
    uint64_t tickDeltaTx = 0;
    uint64_t totalRxPkts = 0;
    uint64_t totalTxPkts = 0;
    uint64_t totalErrs = 0;

    int bestRank = 0;
    uint64_t bestTraffic = 0;
    ErhaiNetLinkKind bestKind = ErhaiNetLinkNone;
    char bestName[16] = {0};

    size_t off = 0;
    const size_t minDlOffset = sizeof(struct if_msghdr2) + offsetof(struct sockaddr_dl, sdl_data);
    ErhaiRtMsgView view;
    while (erhai_rtmsg_next(_netBuf, len, &off, &view)) {
        if (view.type == RTM_IFINFO2 && view.msglen >= minDlOffset) {
            struct if_msghdr2 ifm2;
            memcpy(&ifm2, view.payload, sizeof(ifm2));
            const int reqFlags = IFF_UP | IFF_RUNNING;
            if ((ifm2.ifm_flags & reqFlags) == reqFlags && !(ifm2.ifm_flags & IFF_LOOPBACK)) {
                char ifname[16];
                if (erhai_extract_rt_ifname(view.payload, view.msglen,
                                            sizeof(struct if_msghdr2),
                                            offsetof(struct sockaddr_dl, sdl_family),
                                            offsetof(struct sockaddr_dl, sdl_nlen),
                                            offsetof(struct sockaddr_dl, sdl_data),
                                            AF_LINK, ifname, sizeof(ifname)) &&
                    erhai_is_counted_net_interface(ifname)) {
                    uint64_t ib = ifm2.ifm_data.ifi_ibytes;
                    uint64_t ob = ifm2.ifm_data.ifi_obytes;
                    totalRxPkts += ifm2.ifm_data.ifi_ipackets;
                    totalTxPkts += ifm2.ifm_data.ifi_opackets;
                    totalErrs += ifm2.ifm_data.ifi_ierrors + ifm2.ifm_data.ifi_oerrors;
                    uint64_t ifDelta = 0;

                    if (_haveNetSample) {
                        for (unsigned p = 0; p < _prevIfCount; ++p) {
                            if (_prevIfs[p].index == ifm2.ifm_index &&
                                strcmp(_prevIfs[p].name, ifname) == 0) {
                                uint64_t dRx = ib >= _prevIfs[p].ibytes ? (ib - _prevIfs[p].ibytes) : 0;
                                uint64_t dTx = ob >= _prevIfs[p].obytes ? (ob - _prevIfs[p].obytes) : 0;
                                tickDeltaRx += dRx;
                                tickDeltaTx += dTx;
                                ifDelta = dRx + dTx;
                                break;
                            }
                        }
                    }

                    if (curIfCount < kErhaiMaxTrackedIfs) {
                        ErhaiIfCounter *slot = &curIfs[curIfCount++];
                        slot->index = ifm2.ifm_index;
                        memcpy(slot->name, ifname, sizeof(slot->name));
                        slot->ibytes = ib;
                        slot->obytes = ob;
                    }

                    ErhaiNetLinkKind kind = [self kindOfInterface:ifname index:ifm2.ifm_index];
                    // Prefer an interface carrying live packets or real received frames over an empty stub en0.
                    int rank = (ifDelta > 0) ? 4 : ((ib > 0) ? (kind == ErhaiNetLinkWiFi ? 3 : 2) : 1);
                    if (rank > bestRank || (rank == bestRank && ifDelta > bestTraffic)) {
                        bestRank = rank;
                        bestTraffic = ifDelta;
                        bestKind = kind;
                        memcpy(bestName, ifname, sizeof(bestName));
                    }
                }
            }
        }
    }

    uint64_t prevCumRx = _cumulativeRx;
    uint64_t prevCumTx = _cumulativeTx;
    _cumulativeRx += tickDeltaRx;
    _cumulativeTx += tickDeltaTx;

    double dtSec = (_haveNetSample && nowNs > _prevNetNs) ? (double)(nowNs - _prevNetNs) / 1e9 : 0.0;
    out.valid = YES;
    out.activeLink = curIfCount > 0;
    out.primaryKind = out.activeLink ? bestKind : ErhaiNetLinkNone;
    memcpy(out.primaryInterface, bestName, sizeof(out.primaryInterface));
    if (_haveNetSample && dtSec <= 15.0) {
        out.rxBytesPerSec = erhai_compute_net_rate(prevCumRx, _cumulativeRx, dtSec);
        out.txBytesPerSec = erhai_compute_net_rate(prevCumTx, _cumulativeTx, dtSec);
    } else {
        out.rxBytesPerSec = 0;
        out.txBytesPerSec = 0;
    }
    out.sessionRxBytes = _cumulativeRx;
    out.sessionTxBytes = _cumulativeTx;
    out.totalRxPackets = totalRxPkts;
    out.totalTxPackets = totalTxPkts;
    out.totalErrors = totalErrs;

    _prevIfCount = curIfCount;
    if (curIfCount > 0) {
        memcpy(_prevIfs, curIfs, (size_t)curIfCount * sizeof(ErhaiIfCounter));
    }
    _prevNetNs = nowNs;
    _haveNetSample = YES;
    _lastNetSample = out;
    return out;
}

- (ErhaiPowerSample)readPowerFull:(BOOL)full {
    ErhaiPowerSample out = {0};
    io_service_t batt = _battery.service;
    if (!batt) return out;

    BOOL rawExt = NO, ext = NO;
    BOOL hasRawExt = regBool(batt, @"AppleRawExternalConnected", &rawExt);
    BOOL hasExt = regBool(batt, @kIOPMPSExternalConnectedKey, &ext);
    out.online = hasRawExt ? rawExt : ext;
    regBool(batt, @kIOPMPSIsChargingKey, &out.charging);
    regBool(batt, @"FullyCharged", &out.fullyCharged);
    BOOL installed = YES;
    out.batteryInstalled = regBool(batt, @kIOPMPSBatteryInstalledKey, &installed) ? installed : YES;

    NSDictionary *tel = ErhaiRegProperty(batt, @"PowerTelemetryData");
    int64_t vin = 0, iin = 0, pin = 0, pbatt = 0, load = 0;
    BOOL telemetry = NO;
    if ([tel isKindOfClass:[NSDictionary class]]) {
        if (ErhaiRegInt(tel[@"SystemVoltageIn"], &vin) && vin > 0) out.inputMv = (uint32_t)vin;
        if (ErhaiRegInt(tel[@"SystemCurrentIn"], &iin) && iin > 0) out.inputMa = (uint32_t)iin;
        BOOL hasPin = ErhaiRegInt(tel[@"SystemPowerIn"], &pin);
        BOOL hasBatt = ErhaiRegInt(tel[@"BatteryPower"], &pbatt);
        BOOL hasLoad = ErhaiRegInt(tel[@"SystemLoad"], &load);
        telemetry = hasPin || hasBatt || hasLoad;
    }
    out.valid = hasRawExt || hasExt || telemetry;

    int64_t adapterWatts = 0;
    if (full) {
        int64_t cur = 0, max = 100, volt = 0, amp = 0, temp = 0, ttf = 0, tte = 0, fullCap = 0, cycles = 0;
        if (out.batteryInstalled && regInt(batt, @kIOPMPSCurrentCapacityKey, &cur)) {
            out.percent = (int)(regInt(batt, @kIOPMPSMaxCapacityKey, &max) && max > 0 && max != 100
                                ? (cur * 100 + max / 2) / max : cur);
            out.percent = MAX(0, MIN(100, out.percent));
            out.valid = YES;
        }
        if (regInt(batt, @kIOPMPSVoltageKey, &volt) && volt > 0) out.voltageMv = (int)volt;
        if (regInt(batt, @"InstantAmperage", &amp) || regInt(batt, @kIOPMPSAmperageKey, &amp)) out.amperageMa = (int)amp;
        if (regInt(batt, @"Temperature", &temp)) {
            out.temperatureC = (double)temp / 100.0;
            out.temperatureValid = out.temperatureC > -40.0 && out.temperatureC < 120.0;
        }
        // 65535 is the gauge's "not known".
        if (regInt(batt, @"AvgTimeToFull", &ttf) && ttf > 0 && ttf < 65535) out.timeToFullMin = (unsigned)ttf;
        if (regInt(batt, @"AvgTimeToEmpty", &tte) && tte > 0 && tte < 65535) out.timeToEmptyMin = (unsigned)tte;
        // Health: the full charge capacity over the design capacity, in mAh. Apple silicon publishes MaxCapacity as
        // a percentage, so the mAh is NominalChargeCapacity or AppleRawMaxCapacity there.
        if (out.batteryInstalled && !_designCapacity) regInt(batt, @kIOPMPSDesignCapacityKey, &_designCapacity);
        if (_designCapacity > 0 &&
            (regInt(batt, @"NominalChargeCapacity", &fullCap) || regInt(batt, @"AppleRawMaxCapacity", &fullCap) ||
             (regInt(batt, @kIOPMPSMaxCapacityKey, &fullCap) && fullCap > 100)) && fullCap > 0) {
            out.healthValid = YES;
            out.healthPct = MIN(100.0, 100.0 * (double)fullCap / (double)_designCapacity);
        }
        if (out.batteryInstalled && regInt(batt, @kIOPMPSCycleCountKey, &cycles) && cycles >= 0) {
            out.cyclesValid = YES;
            out.cycleCount = (unsigned)cycles;
        }
    }
    // Every read, so the menu bar and the panel judge fast charging alike.
    NSDictionary *adapter = out.online ? ErhaiRegProperty(batt, @kIOPMPSAdapterDetailsKey) : nil;
    if ([adapter isKindOfClass:[NSDictionary class]]) {
        ErhaiRegInt(adapter[@kIOPMPSAdapterDetailsWattsKey], &adapterWatts);
        NSString *desc = ErhaiRegString(adapter[@kIOPMPSAdapterDetailsDescriptionKey]);
        if (desc) snprintf(out.adapterDescription, sizeof(out.adapterDescription), "%s", desc.UTF8String);
    }

    out.batteryW = pbatt ? (double)pbatt / 1000.0 : (double)out.voltageMv * out.amperageMa / 1e6;
    if (out.online) out.inputW = pin > 0 ? (double)pin / 1000.0 : (double)MAX(adapterWatts, 0);
    out.loadW = load > 0 ? (double)load / 1000.0 : (!out.online && out.batteryW < 0 ? -out.batteryW : 0.0);
    NSString *marker = _profile.fastChargeMarker;
    out.fastCharging = out.online && out.batteryInstalled &&
                       (out.inputW >= 18.0 || adapterWatts >= 18 ||
                        (marker.length > 0 && strcasestr(out.adapterDescription, marker.UTF8String)));
    return out;
}

@end
