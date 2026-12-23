// SPDX-License-Identifier: BSD-2-Clause-Patent
/* UniXNU-piano (2026-12-23, W-065): the IFPC idle counters one machdep.piano_gpu_ifpc read reports, so a RAM proof can judge
 * IFPC + HWCG from one boot. Everything is counted with relaxed atomics where it happens; the clock is read only at a
 * transition the host sees (a doorbell into a collapsed GX: NativeAdrenoRing::writeWptr) or reused from the DCVS tick that
 * already holds a timestamp (A830PowerState::sampleIfpc: every DCVS window, or the 1 s status tick while the macOS build
 * pauses quiet windows). No field wakes GX: the GMU registers read are CX-only.
 *
 * What the host can and cannot see (Linux and KGSL have no IFPC residency counter either: KGSL gen8 sums only the
 * XOCLK_4 entry count, adreno_gen8.c:3564-3576):
 *   - entries: the GMU's own IFPC entry counter (XOCLK_1 select 4, as Linux a8xx_gpu.c:679-681), reset by every GMU boot;
 *     entries_total_min adds its growth across GMU boots as the DCVS thread samples it (entries between a boot's last
 *     sample and its stop are missed: a lower bound);
 *   - exits_min: every collapse ends in an exit except one in progress, so entries_total_min less a collapse now in
 *     progress; the host-caused part of them is submit_wakes (a doorbell found GX collapsed and its fenced write was taken);
 *   - residency_ms_min: time between two consecutive samples that both found GX collapsed with the same entry count (one
 *     uninterrupted collapse), a lower bound; off_permille: the share of samples that found GX collapsed (a sampled estimate);
 *   - submit_wake_*: the doorbell-to-acceptance time of those wakes (the IFPC exit latency a submission pays): the
 *     typical value is the histogram's median bucket (p50_le: its upper bound), the worst is max. */
#ifndef A830_IFPC_STATS_H
#define A830_IFPC_STATS_H
#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

/* Upper bounds (us) of the exit-latency buckets; the last bucket has none. K2 measured 201 us typical, 4.9-10.2 ms worst. */
inline constexpr uint32_t A830IfpcWakeBucketUs[]={100,250,500,1000,2000,5000};
enum : uint32_t {A830IfpcWakeBuckets=sizeof A830IfpcWakeBucketUs/sizeof A830IfpcWakeBucketUs[0]+1};
inline constexpr uint32_t A830IfpcWakeBucket(uint64_t us)
{
    uint32_t i=0;
    while(i<A830IfpcWakeBuckets-1 && us>A830IfpcWakeBucketUs[i])++i;
    return i;
}

struct A830IfpcCounter {
    uint64_t entries,entriesTotalMin,offNsMin,samples,offSamples;
    uint64_t wakes,wakeFailures,wakeLastUs,wakeMaxUs,wakeSumUs,keepaliveTimeouts;
    uint64_t wakeHist[A830IfpcWakeBuckets];
    uint32_t boots,active,negotiated,fallbacks,gxOff;   /* gxOff: 0 on, 1 collapsed, 2 not read */
    uint32_t hwcgValid,hwcgGlobal,hwcgP2s; // cached after secure startup, not live GX reads
    uint32_t hwcgLoads,hwcgTimeouts;
};

/* The median bucket's upper bound in us (the last bucket reports the worst value); 0 before the first wake. */
inline uint64_t A830IfpcWakeP50Us(const A830IfpcCounter &c)
{
    uint64_t total=0,seen=0;
    for(uint32_t i=0;i<A830IfpcWakeBuckets;++i)total+=c.wakeHist[i];
    if(!total)return 0;
    for(uint32_t i=0;i<A830IfpcWakeBuckets;++i) {
        seen+=c.wakeHist[i];
        if(seen*2>=total)return i<A830IfpcWakeBuckets-1?A830IfpcWakeBucketUs[i]:c.wakeMaxUs;
    }
    return c.wakeMaxUs;
}

enum : size_t {A830IfpcLineBytes=1024};
/* machdep.piano_gpu_ifpc: one line, the fields in this order (docs/drivers/gpu.md, "Idle power: IFPC and clock gating").
 * Three snprintf calls of at most 14 arguments each keep the kext's frame under its 384-byte cap. Returns the characters
 * written (as snprintf: what would have been written), or a negative value on an encoding error. */
inline int A830IfpcLine(char *line,size_t bytes,int status,const A830IfpcCounter &c)
{
    typedef unsigned long long ull;
    const ull exits=c.entriesTotalMin-(c.gxOff==1 && c.entriesTotalMin?1u:0u);
    const unsigned permille=c.samples?unsigned(c.offSamples*1000/c.samples):0u;
    const ull mean=c.wakes?c.wakeSumUs/c.wakes:0;
    int n=snprintf(line,bytes,"status %d entries %llu boots %u ifpc_active %u ifpc_negotiated %u ifpc_fallbacks %u "
                   "startup_hwcg_valid %u startup_hwcg_global 0x%x startup_hwcg_p2s 0x%x hwcg_loads %u hwcg_timeouts %u gx_off %u ",
                   status,ull(c.entries),c.boots,c.active,c.negotiated,c.fallbacks,c.hwcgValid,c.hwcgGlobal,c.hwcgP2s,
                   c.hwcgLoads,c.hwcgTimeouts,c.gxOff);
    if(n<0)return n;
    size_t at=size_t(n)<bytes?size_t(n):bytes;
    int m=snprintf(line+at,bytes-at,"ifpc_off_ns_min %llu ifpc_samples %llu ifpc_off_samples %llu submit_wakes %llu "
                   "submit_wake_failures %llu submit_wake_last_us %llu submit_wake_max_us %llu keepalive_timeouts %llu "
                   "entries_total_min %llu exits_min %llu residency_ms_min %llu off_permille %u ",
                   ull(c.offNsMin),ull(c.samples),ull(c.offSamples),ull(c.wakes),ull(c.wakeFailures),ull(c.wakeLastUs),
                   ull(c.wakeMaxUs),ull(c.keepaliveTimeouts),ull(c.entriesTotalMin),exits,ull(c.offNsMin/1000000u),permille);
    if(m<0)return m;
    n+=m;at=size_t(n)<bytes?size_t(n):bytes;
    m=snprintf(line+at,bytes-at,"submit_wake_mean_us %llu submit_wake_p50_le_us %llu "
               "submit_wake_hist %llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
               mean,ull(A830IfpcWakeP50Us(c)),ull(c.wakeHist[0]),ull(c.wakeHist[1]),ull(c.wakeHist[2]),ull(c.wakeHist[3]),
               ull(c.wakeHist[4]),ull(c.wakeHist[5]),ull(c.wakeHist[6]));
    return m<0?m:n+m;
}
static_assert(A830IfpcWakeBuckets==7,"A830IfpcLine prints seven buckets");
#endif
