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
 * XNU gives after a pass. */
namespace nativereclaim {
enum : uint32_t {LevelNormal=0,LevelWarning=1,LevelUrgent=2,LevelCritical=3};
enum : uint64_t {QuietNormalUs=UINT64_C(10000000),QuietWarningUs=UINT64_C(1000000)};
enum : unsigned {MaxClients=64};   /* the publish shell's NativeAdrenoMaxClients */
struct Client {unsigned slot,id;uint64_t last_activity_us;bool render_server;};

/* The instant a connection's last call must not be later than, for it to be quiet. */
inline uint64_t quietBefore(uint64_t now_us,bool shortage,uint32_t level)
{
    const uint64_t decay=shortage || level>=LevelCritical?0:level>=LevelWarning?QuietWarningUs:QuietNormalUs;
    return now_us>decay?now_us-decay:0;
}
/* Whether a pass discards Volatile BOs before it parks anything. */
inline bool volatileFirst(bool shortage,uint32_t level) {return shortage || level>=LevelWarning;}
/* Whether a connection's parked-eligible BOs are parked by this pass. The render server is one too, last in the order. */
inline bool parks(const Client &client,uint64_t quiet_before) {return client.last_activity_us<=quiet_before;}

/* In place: by last activity, the quietest first (equal activities keep their order); the render server after every other
 * connection whatever its activity. */
inline void order(Client *clients,unsigned count)
{
    for(unsigned i=1;i<count;++i) {
        const Client candidate=clients[i];
        unsigned at=i;
        while(at) {
            const Client &before=clients[at-1];
            if(before.render_server==candidate.render_server?before.last_activity_us<=candidate.last_activity_us:!before.render_server)
                break;
            clients[at]=before;
            --at;
        }
        clients[at]=candidate;
    }
}
}
#endif
