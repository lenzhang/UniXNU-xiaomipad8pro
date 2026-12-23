/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_USAGE_H
#define NATIVE_ADRENO_USAGE_H
#include "NativeAdrenoStatus.h"
#include <stdint.h>

/* UniXNU-piano (2026-12-23, W-097; private 20261217-display/rea-1222/ANALYSIS-sweep-small-trio-1223.md, A22 and its W-097 section):
 * the registry figures Activity Monitor's GPU columns and its GPU History window read, as the 27.3 shared cache's SafeEjectGPU reads
 * them (the facts from its disassembly):
 *   - -[SafeEjectGPUSession getPercentUtilization]: the accelerator whose registryID is the MTLDevice's; its property
 *     "PerformanceStatistics" (one IORegistryEntryCreateCFProperty: a copyProperty) must be a dictionary; its "Device Utilization %"
 *     is read as floatValue: percent.
 *   - apps_under_service: every child of the accelerator in the IOService plane. One that conforms to "IOAccelSubmitter2" (neither
 *     IOGPUDeviceUserClient nor IOAccelDevice2): IOUserClientCreator "pid %lu, %[^\n]" (two fields, set by IOKit at the open; the
 *     reader's own pid skipped), then the whole property table (IORegistryEntryCreateCFProperties: serializeProperties):
 *     "accumulatedGPUTime" (unsignedIntegerValue, summed per pid) and "lastSubmittedTime" (unsignedIntegerValue taken as mach
 *     time with no conversion, the newest per pid). The IOGPUDeviceUserClient path (AppUsage array, lastSubmittedTime in ns) is
 *     Apple's own family's class, which a kext cannot conform to without deriving from it.
 *   - Activity Monitor 10.14 (-[SMGPUMonitor updateGPUStats], at most once a second): a process's GPU % = its accumulatedGPUTime
 *     delta / the sum of every process's delta x Device Utilization %; its GPU Time = accumulatedGPUTime / 1e9 seconds (so ns);
 *     lastSubmittedTime against mach_absolute_time() marks the processes submitting now.
 * Our sources (NativeAdrenoStatus: the connection's figures; A830Dcvs: the busy): accumulatedGPUTime is the sum of the start -> done
 * spans of the connection's retired jobs (A830CpTiming.h Busy, Linux msm's drm-engine-gpu); lastSubmittedTime the mach time of its
 * last accepted submission; Device Utilization % the governor's GPU busy (GMU XO busy ticks, Linux a6xx_gpu_busy's counter for devfreq;
 * adreno830_dcvs_busy out[0]) over the reader's own interval (Utilization below). Nothing is periodic: a reader's read refreshes
 * (at most every RefreshNs per entry, Due below), in the reader's thread, never an interrupt, with no driver lock held across the
 * registry calls. Renderer and Tiler Utilization % are left out: the A830 has no busy split we could report truthfully. */
namespace nativeadrenousage {

constexpr const char *kPerformanceStatistics="PerformanceStatistics";
constexpr const char *kDeviceUtilization="Device Utilization %";
constexpr const char *kAccumulatedGpuTime="accumulatedGPUTime";
constexpr const char *kLastSubmittedTime="lastSubmittedTime";
constexpr const char *kSubmitterClass="IOAccelSubmitter2";

constexpr uint64_t kMsNs=1000000;
/* A reader's refresh of one entry: at most every 100 ms (Activity Monitor asks once a second). */
constexpr uint64_t RefreshNs=100*kMsNs;

inline bool keyIs(const char *key,const char *name)
{
    if(!key)return false;
    while(*key && *key==*name) {++key;++name;}
    return *key==*name;
}
/* One of the client entry's two refreshed keys. */
inline bool clientKey(const char *key) {return keyIs(key,kAccumulatedGpuTime) || keyIs(key,kLastSubmittedTime);}

/* The reader that may refresh now: true for the one caller whose compare-exchange moves *last to now (the first ever, or RefreshNs
 * after the previous refresh); concurrent readers of the same entry read what is there. */
inline bool Due(uint64_t *last,uint64_t now,uint64_t interval=RefreshNs)
{
    uint64_t seen=__atomic_load_n(last,__ATOMIC_RELAXED);
    if(seen && now>=seen && now-seen<interval)return false;
    return __atomic_compare_exchange_n(last,&seen,now,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED);
}

/* The client entry's figures, in the order they are set (set(key, value): an unsigned 64-bit number). */
template<class Set> void ClientProperties(const NativeAdrenoStatus &status,Set set)
{
    set(kAccumulatedGpuTime,status.gpuNs());
    set(kLastSubmittedTime,status.submitted());
}

/* Device Utilization %: the governor's cumulative GPU busy over the reader's own interval. A read records (now, busy) at most every
 * StepNs in a ring of Checkpoints and compares with the newest checkpoint at least SpanNs old: a reader once a second (Activity
 * Monitor) gets exactly its own interval unless another reader's checkpoint lies between 0.9 s and its own interval back; any reader
 * gets at least the last 0.9 s (never a 100 ms glimpse that a second reader made). Without such a checkpoint (the first read,
 * the newest usable older than StaleNs, or the busy went back: the governor restarted) the governor's own last-100-ms busy is the
 * answer (recentPermille, PianoGpuLoad::recent of adreno830_dcvs_load) and the ring starts over. The busy advances at each governor
 * window (16 ms while the GPU works, nothing while it sleeps), so a 1 s figure is off by at most two windows' worth (3.2 points).
 * Not thread-safe: the caller serialises sample() (the board: an IOLock around this arithmetic only). */
class Utilization {
 public:
    static constexpr uint64_t StepNs=100*kMsNs,SpanNs=900*kMsNs,StaleNs=5000*kMsNs;
    static constexpr unsigned Checkpoints=16;
    uint32_t sample(uint64_t nowNs,uint64_t busyNs,uint32_t recentPermille)
    {
        uint32_t percent=Percent(recentPermille,1000);
        bool fromRing=false;
        if(count_ && (busyNs<at(0).busyNs || nowNs<at(0).nowNs)) count_=0;   /* the governor's figures restarted: so does the ring */
        for(unsigned i=0;i<count_;++i) {
            const Checkpoint &c=at(i);   /* newest first */
            if(nowNs-c.nowNs<SpanNs)continue;
            if(nowNs-c.nowNs<StaleNs) {percent=Percent(busyNs-c.busyNs,nowNs-c.nowNs);fromRing=true;}
            break;
        }
        if(!count_ || nowNs-at(0).nowNs>=StepNs) {
            head_=(head_+1)%Checkpoints;
            ring_[head_]={nowNs,busyNs};
            if(count_<Checkpoints)++count_;
        }
        lastFromRing_=fromRing;
        return percent;
    }
    /* Whether the last sample() was over a reader interval (else the governor's last 100 ms): for the host tests. */
    bool lastFromRing() const {return lastFromRing_;}
    static uint32_t Percent(uint64_t part,uint64_t whole)
    {
        if(!whole)return 0;
        if(part>=whole)return 100;
        /* part < whole < 2^64 / 200 for any span a boot has (2^64 ns / 200 is 2.9 years). */
        return uint32_t((part*200/whole+1)/2);
    }
 private:
    struct Checkpoint {uint64_t nowNs,busyNs;};
    const Checkpoint &at(unsigned age) const {return ring_[(head_+Checkpoints-age)%Checkpoints];}
    Checkpoint ring_[Checkpoints]{};
    unsigned head_=0,count_=0;
    bool lastFromRing_=false;
};

}   // namespace nativeadrenousage
#endif
