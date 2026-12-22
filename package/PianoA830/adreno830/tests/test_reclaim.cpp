/* SPDX-License-Identifier: MIT */
/* NativeAdrenoReclaim.h: the GPU's reclaim order (unified memory WP5; DESIGN-unified-memory.md 1.4 "Triggers and caps"), the pure
 * half of the publish shell's reclaim pass (NativeAdrenoPublish.cpp reclaimGpu, which needs IOKit): when a connection is quiet
 * (10 s at the normal level, 1 s from the warning level, never at the critical level or while a thread wiring memory is short of
 * pages), which passes discard Volatile BOs first, and in which order the connections lose their parked-eligible BOs (the quietest
 * first, the render server after every other connection). The pass's steps are the kernel's arbitration classes (k27 0136: the
 * shell registers one handler per class and each runs its step). The BO side (a busy connection, CPU and display leases, the Volatile
 * round trip, a failed parking sync) is test_p1vm.cpp connectionResidency and parkSyncFailure.
 * host-test: NativeAdrenoReclaim.h */
#include "NativeAdrenoReclaim.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)
using nativereclaim::Client;
static uint64_t randomState=0x5a17c9e3;
static uint64_t next() {randomState^=randomState<<13;randomState^=randomState>>7;randomState^=randomState<<17;return randomState;}
/* The reference: a stable sort by (render server last, last activity). */
static std::vector<Client> reference(std::vector<Client> clients)
{
    std::stable_sort(clients.begin(),clients.end(),[](const Client &a,const Client &b) {
        return a.render_server!=b.render_server?!a.render_server:a.last_activity_us<b.last_activity_us;
    });
    return clients;
}
static bool same(const Client *ordered,const std::vector<Client> &wanted)
{
    for(size_t i=0;i<wanted.size();++i)
        if(ordered[i].slot!=wanted[i].slot || ordered[i].id!=wanted[i].id ||
            ordered[i].last_activity_us!=wanted[i].last_activity_us || ordered[i].render_server!=wanted[i].render_server)return false;
    return true;
}
int main()
{
    unsigned checks=0,orders=0;
    constexpr uint64_t now=UINT64_C(3600)*1000000;   /* an hour of uptime, in us */
    constexpr uint64_t s=UINT64_C(1000000);
    /* Quiet: 10 s at the normal level, 1 s from the warning level, none at the critical level, none on a shortage. */
    for(uint32_t level=nativereclaim::LevelNormal;level<=nativereclaim::LevelCritical;++level) {
        const uint64_t want=level>=nativereclaim::LevelCritical?now:level>=nativereclaim::LevelWarning?now-1*s:now-10*s;
        CHECK(nativereclaim::quietBefore(now,false,level)==want);
        CHECK(nativereclaim::quietBefore(now,true,level)==now);
        ++checks;
    }
    CHECK(nativereclaim::quietBefore(3*s,false,nativereclaim::LevelNormal)==0);   /* a young uptime: never negative */
    CHECK(nativereclaim::quietBefore(10*s,false,nativereclaim::LevelNormal)==0 && nativereclaim::quietBefore(10*s+1,false,nativereclaim::LevelNormal)==1);
    /* Volatile first from the warning level, or at any level while a thread wiring memory is short of pages. */
    CHECK(!nativereclaim::volatileFirst(false,nativereclaim::LevelNormal));
    CHECK(nativereclaim::volatileFirst(false,nativereclaim::LevelWarning) && nativereclaim::volatileFirst(false,nativereclaim::LevelUrgent) &&
          nativereclaim::volatileFirst(false,nativereclaim::LevelCritical));
    for(uint32_t level=nativereclaim::LevelNormal;level<=nativereclaim::LevelCritical;++level)CHECK(nativereclaim::volatileFirst(true,level));
    checks+=3;
    /* A connection is quiet when its last call is at or before the instant. */
    const Client app{4,9,now-10*s,false},busy{5,10,now-10*s+1,false},server{0,1,now-3600*s,true};
    const uint64_t quiet=nativereclaim::quietBefore(now,false,nativereclaim::LevelNormal);
    CHECK(nativereclaim::parks(app,quiet) && !nativereclaim::parks(busy,quiet));
    CHECK(nativereclaim::parks(Client{1,1,0,false},0) && !nativereclaim::parks(Client{1,1,1,false},0));   /* the instant itself is quiet */
    CHECK(nativereclaim::parks(server,nativereclaim::quietBefore(now,true,nativereclaim::LevelNormal)));
    checks+=3;
    /* The steps are the kernel's arbitration classes (k27 0136; the pressure pass calls the shell once per class): a class handler's
     * pass runs its own step only, the synchronous reclaim and the tick run all of them. */
    CHECK(nativereclaim::StepCache==1 && nativereclaim::StepBackground==2 && nativereclaim::StepRenderServer==4 && nativereclaim::StepAll==7);
    CHECK(nativereclaim::discardsVolatile(nativereclaim::StepAll,false,nativereclaim::LevelWarning));         /* the whole pass, from the warning level */
    CHECK(!nativereclaim::discardsVolatile(nativereclaim::StepBackground,true,nativereclaim::LevelCritical));  /* not the cache step's pass */
    CHECK(!nativereclaim::discardsVolatile(nativereclaim::StepCache,false,nativereclaim::LevelNormal));        /* its step, but the level runs none yet */
    CHECK(nativereclaim::discardsVolatile(nativereclaim::StepCache,true,nativereclaim::LevelNormal));          /* a shortage runs the cache step at once */
    CHECK(nativereclaim::reclaims(0,nativereclaim::LevelWarning) && !nativereclaim::reclaims(0,nativereclaim::LevelNormal));
    CHECK(nativereclaim::reclaims(nativereclaim::ReasonShortage,nativereclaim::LevelNormal) && !nativereclaim::reclaims(0x1,nativereclaim::LevelNormal));
    CHECK(nativereclaim::parks(app,quiet,nativereclaim::StepBackground) && !nativereclaim::parks(app,quiet,nativereclaim::StepRenderServer) &&
          !nativereclaim::parks(app,quiet,nativereclaim::StepCache));                                         /* a quiet connection is the background step's */
    CHECK(nativereclaim::parks(server,now,nativereclaim::StepRenderServer) && !nativereclaim::parks(server,now,nativereclaim::StepBackground) &&
          nativereclaim::parks(server,now,nativereclaim::StepAll));                                            /* the render server the render-server step's */
    CHECK(!nativereclaim::parks(busy,quiet,nativereclaim::StepAll) && !nativereclaim::parks(busy,quiet,nativereclaim::StepBackground));   /* busy keeps its BOs whatever the step */
    checks+=10;
    /* The order: the quietest first; the render server after every other connection whatever its activity; a busy client keeps
     * its place and is simply not parked by the normal-level pass. */
    {
        Client clients[]={{3,30,now-20*s,false},{0,1,now-60*s,true},{1,10,now-2*s,false},{2,20,now-30*s,false}};
        nativereclaim::order(clients,4);
        const unsigned slots[]={2,3,1,0};
        for(unsigned i=0;i<4;++i)CHECK(clients[i].slot==slots[i] && clients[i].id==(slots[i]==2?20:slots[i]==3?30:slots[i]==1?10u:1u));
        CHECK(nativereclaim::parks(clients[0],quiet) && nativereclaim::parks(clients[1],quiet) && !nativereclaim::parks(clients[2],quiet) &&
              nativereclaim::parks(clients[3],quiet));
        /* the warning level: 1 s of quiet parks them all, in the same order */
        const uint64_t soon=nativereclaim::quietBefore(now,false,nativereclaim::LevelWarning);
        for(unsigned i=0;i<4;++i)CHECK(nativereclaim::parks(clients[i],soon));
        checks+=2;
    }
    {
        /* equal activities keep their list order (slot order as the shell lists them); one client, none, the render server alone */
        Client two[]={{2,20,500,false},{6,60,500,false},{7,70,500,false}};
        nativereclaim::order(two,3);
        CHECK(two[0].slot==2 && two[1].slot==6 && two[2].slot==7);
        CHECK(same(two,reference({{2,20,500,false},{6,60,500,false},{7,70,500,false}})));
        Client none[1]={};
        nativereclaim::order(none,0);
        CHECK(none[0].slot==0);
        Client one[]={{9,90,1,false}};
        nativereclaim::order(one,1);
        CHECK(one[0].slot==9);
        Client alone[]={{0,1,900,true}};
        nativereclaim::order(alone,1);
        CHECK(alone[0].render_server);
        CHECK(same(one,reference({{9,90,1,false}})) && same(alone,reference({{0,1,900,true}})));
        checks+=6;
    }
    /* Every random list, up to 512 connections (the kernel's list grows with the places) and with many equal activities: the header's order is the reference's; and
     * the kernel's two park calls (the background class, then the render-server class) park exactly the connections the whole pass
     * parks, in its order (the render server after every other connection, whichever class call parks it). */
    constexpr unsigned MostClients=512;
    for(unsigned round=0;round<20000;++round) {
        const unsigned count=1+unsigned(next()%(MostClients));
        std::vector<Client> clients;
        for(unsigned i=0;i<count;++i)
            clients.push_back({i,100u+i,next()%(count>8?4:1000)*s,(i==0 && (round&1)) || (!(round&3) && !(next()%count))});
        Client ordered[MostClients];
        for(unsigned i=0;i<count;++i)ordered[i]=clients[i];
        nativereclaim::order(ordered,count);
        CHECK(same(ordered,reference(clients)));
        const uint64_t soon=nativereclaim::quietBefore(now,false,nativereclaim::LevelWarning);
        unsigned whole[MostClients],split[MostClients],parked=0,by_class=0;
        for(unsigned i=0;i<count;++i)if(nativereclaim::parks(ordered[i],soon,nativereclaim::StepAll))whole[parked++]=ordered[i].slot;
        for(unsigned i=0;i<count;++i)if(nativereclaim::parks(ordered[i],soon,nativereclaim::StepBackground))split[by_class++]=ordered[i].slot;
        for(unsigned i=0;i<count;++i)if(nativereclaim::parks(ordered[i],soon,nativereclaim::StepRenderServer))split[by_class++]=ordered[i].slot;
        CHECK(parked==by_class && !std::memcmp(whole,split,parked*sizeof whole[0]));
        ++orders;
    }
    /* k27 0139: a handler returns what its step released, from the byte counters read either side of it: the bytes purged and the
     * bytes parked; nothing moving is 0, and a client resuming BOs during the pass (parked falling) is not a negative release. */
    CHECK(nativereclaim::released(100,200,100,200)==0);
    CHECK(nativereclaim::released(100,200,100+4096,200+8192)==4096+8192);
    CHECK(nativereclaim::released(100,200,100,64)==0);
    checks+=3;
    std::printf("PASS: reclaim order (unified memory WP5): %u checks: quiet before 10 s / 1 s / 0 s by level and 0 on a shortage; Volatile BOs "
        "first from the warning level or a shortage; the quietest connection first, equal activities stable, the render server after every "
        "other connection; the class steps (cache, background, render server) are the whole pass; %u random orders equal a stable sort and "
        "the two class calls park the whole pass's connections in its order; what a step released is the bytes purged plus the bytes "
        "parked, never below 0\n",checks,orders);
    return 0;
}
