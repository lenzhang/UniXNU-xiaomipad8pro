/* SPDX-License-Identifier: MIT */
#ifndef NATIVE_ADRENO_RECLAIM_H
#define NATIVE_ADRENO_RECLAIM_H
#include <stddef.h>
#include <stdint.h>
/* UniXNU-piano (2026-12-08, unified memory WP5; DESIGN-unified-memory.md 1.4 "Triggers and caps"): the GPU's reclaim order as pure
 * functions, so the host tests see what the publish shell does (NativeAdrenoPublish.cpp reclaimGpu; the shell itself needs IOKit).
 *  - a connection is quiet when its last call is at or before quietBefore(now, shortage, level): 10 s of quiet at the normal level,
 *    1 s from the warning level, none at the critical level and none while a thread wiring memory waits for pages (a shortage);
 *  - from the warning level, or on a shortage, a pass first discards the Volatile BOs of every connection, busy or not (XNU drops
 *    their pages without compressing them; a BO with a CPU or display lease is never volatile);
 *  - then the quiet connections' parked-eligible BOs, the quietest first, the render server after every other connection.
 * The levels are the WP1 KPI's, which are XNU's memorystatus levels 0..3. No constant caps a client's bytes: admission is what
 * XNU gives after a pass.
 * The steps of a pass are the kernel's arbitration classes (k27 0136 calls a pressure pass's handlers by class: the caches, the
 * background clients, the foreground, the render server; UniXNU-piano ADDENDUM-arbitration.md 2). The shell registers one handler
 * per class and each runs its step: the Volatile BO discard is the cache step, the quiet connections' park the background step,
 * the render server's park the render-server step; the kernel's class order and the header's step order are the same. A caller
 * that runs the whole pass itself (the once-a-second tick) names every step. A handler returns what its step released to the
 * pool (k27 0139: released(), from the shell's byte counters): the kernel's ledger and a driver's synchronous reclaim
 * (piano_vm_pressure_reclaim) read it. */
namespace nativereclaim {
enum : uint32_t {LevelNormal=0,LevelWarning=1,LevelUrgent=2,LevelCritical=3};
enum : uint64_t {QuietNormalUs=UINT64_C(10000000),QuietWarningUs=UINT64_C(1000000)};
enum : uint32_t {ReasonShortage=0x2};   /* the KPI's PIANO_VM_PRESSURE_WIRED_SHORTAGE (the shell checks the two agree) */
enum : uint8_t {StepCache=1,StepBackground=2,StepRenderServer=4,StepAll=7};   /* a pass names the steps it runs */
struct Client {unsigned slot,id;uint64_t last_activity_us;bool render_server;};

/* The instant a connection's last call must not be later than, for it to be quiet. */
inline uint64_t quietBefore(uint64_t now_us,bool shortage,uint32_t level)
{
    const uint64_t decay=shortage || level>=LevelCritical?0:level>=LevelWarning?QuietWarningUs:QuietNormalUs;
    return now_us>decay?now_us-decay:0;
}
/* Whether a pass discards Volatile BOs before it parks anything. */
inline bool volatileFirst(bool shortage,uint32_t level) {return shortage || level>=LevelWarning;}
/* Whether a pass runs its Volatile BO discard: it names the cache step, and the discard comes first from the warning level or
 * on a shortage. */
inline bool discardsVolatile(uint8_t steps,bool shortage,uint32_t level) {return (steps&StepCache) && volatileFirst(shortage,level);}
/* Whether a pressure call makes the shell run a pass: from the warning level, or whenever a thread wiring memory is short of
 * pages (a change back to the normal level runs none). */
inline bool reclaims(uint32_t reasons,uint32_t level) {return (reasons&ReasonShortage)!=0 || level>=LevelWarning;}
/* What a pass released to the pool, from the shell's byte counters read either side of it: the bytes XNU emptied (purged: the
 * pages are the pool's again) and the bytes parked (unwired: the VM may take them and the client refaults them). A client that
 * resumed BOs during the pass lowers parked: that is not a negative release. */
inline uint64_t released(uint64_t purged_before,uint64_t parked_before,uint64_t purged_after,uint64_t parked_after)
{return purged_after-purged_before+(parked_after>parked_before?parked_after-parked_before:0);}
/* Whether a connection's parked-eligible BOs are parked by this pass: it is quiet, and its step is one the pass runs (a quiet
 * connection is the background step, the render server the render-server step, last in the order). */
inline bool parks(const Client &client,uint64_t quiet_before,uint8_t steps=StepAll)
{return client.last_activity_us<=quiet_before && (client.render_server?(steps&StepRenderServer)!=0:(steps&StepBackground)!=0);}

/* Whether a comes before b: by last activity, the quietest first (equal activities by place); the render server after every other
 * connection whatever its activity. */
inline bool before(const Client &a,const Client &b)
{
    if(a.render_server!=b.render_server)return b.render_server;
    if(a.last_activity_us!=b.last_activity_us)return a.last_activity_us<b.last_activity_us;
    return a.slot<b.slot;
}
/* In place, into that order; clients is anything indexed by a number (an array, the shell's growing table). A heap sort: the pressure
 * pass runs this, so it needs no memory and its time stays small with thousands of connections. */
template<class Clients> inline void order(Clients &&clients,unsigned count)
{
    const auto sink=[&](unsigned at,unsigned end) {
        const Client moving=clients[at];
        for(unsigned child;(child=2*at+1)<end;at=child) {
            if(child+1<end && before(clients[child],clients[child+1]))++child;
            if(!before(moving,clients[child]))break;
            clients[at]=clients[child];
        }
        clients[at]=moving;
    };
    for(unsigned at=count/2;at;)sink(--at,count);
    for(unsigned end=count;end>1;) {
        --end;
        const Client last=clients[0];
        clients[0]=clients[end];clients[end]=last;
        sink(0,end);
    }
}
}
#endif
