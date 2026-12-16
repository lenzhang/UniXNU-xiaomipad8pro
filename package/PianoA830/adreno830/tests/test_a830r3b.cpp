/* SPDX-License-Identifier: MIT */
/* host-test: A830Dcvs.cpp A830PowerState.cpp A830Recovery.cpp platform/sm8750/Sm8750Tsens.c */
#include "../A830Bind.h"
#include <cstring>
#define main r3aRegressionMain
#include "test_a830qualification.cpp"
#undef main
static uint64_t snapshot(void *) {return qual.thermalSnapshot();}
static IOReturn lowVote(void *,bool drop) {
    CHECK(gEnv.locked && power.qualificationBlocked() && power.qualificationEffectiveCap()==1);
    return gOps.hit(drop?"dropLow":"confirmLow");
}
static IOReturn quiesce(void *) {CHECK(gEnv.locked);return gOps.hit("strictQuiesce");}
static void bootB(bool residency607=false) {
    A830RecoveryOps ops=gRecoveryOps;ops.qualificationLowVote=lowVote;ops.qualificationQuiesce=quiesce;
    ops.qualificationGxOff=[](void *) {return true;};
    dcvs=A830Dcvs{};boot(ops);qual=A830Qualification{};qual.init(&power,&recovery,true,halt,residency607);
    A830DcvsConfig c;c.qualification607=true;c.qualificationR3b=true;c.maxLevel=7;c.maxMhz=607;c.maxGiven=true;
    if(residency607)c.minMhz=607;
    c.initialLevel=1;c.initialBus=2;A830DcvsOps o=gDcvsOps;
    o.qualificationFault=voteFault;o.qualificationService=lease;o.qualificationSample=sample;o.qualificationThermal=snapshot;
    CHECK(dcvs.init(c,kTable,gIo,gPowerEnv,o,&power,&recovery,&tsens)==0);CHECK(dcvs.start()==0);
}
static void tickB(int deci=740,uint64_t dt=100000000,piano_gpu_temps b={}) {
    gEnv.now+=dt;raw=Sm8750TsensValidBit|uint32_t(deci);
    if(!b.version)b=board(uint32_t(gEnv.now/5000000000ull)+1);
    qual.tick(gEnv.now,gpu(),b,true);
}
static void openB(int deci=740) {
    tickB(deci);CHECK(!qual.ready() && !qual.arm());
    for(unsigned i=0;i<51;++i)tickB(deci);
    CHECK(qual.ready() && qual.arm());tickB(deci);CHECK(qual.high() && dcvs.ceiling()==3);
}
static void driveB(unsigned n=1,int deci=740) {
    for(unsigned i=0;i<n;++i) {
        tickB(deci);gHw.busyTicks+=A830_XO_HZ/10;dcvs.noteSubmit();dcvs.serviceTick(gEnv.now);
    }
}
/* gpu/daily4: the qualified ceiling at 660 (level 8) or 734 (level 9): the guard's ladder climbs to it when cool, its bus is
 * Sm8750's default (6 at 660, 8 at 734), a hot reading steps down from it one level per 500 ms, and no other top is accepted. */
static void bootTop(uint8_t top,uint32_t mhz) {
    A830RecoveryOps ops=gRecoveryOps;ops.qualificationLowVote=lowVote;ops.qualificationQuiesce=quiesce;
    ops.qualificationGxOff=[](void *) {return true;};
    dcvs=A830Dcvs{};boot(ops);qual=A830Qualification{};qual.init(&power,&recovery,true,halt,false);
    CHECK(qual.setTop(top) && qual.top()==top);
    A830DcvsConfig c;c.qualification607=true;c.qualificationR3b=true;c.maxLevel=top;c.maxMhz=mhz;c.maxGiven=true;
    c.initialLevel=1;c.initialBus=2;A830DcvsOps o=gDcvsOps;
    o.qualificationFault=voteFault;o.qualificationService=lease;o.qualificationSample=sample;o.qualificationThermal=snapshot;
    CHECK(dcvs.init(c,kTable,gIo,gPowerEnv,o,&power,&recovery,&tsens)==0);CHECK(dcvs.start()==0);
}
static void topLevels() {
    CHECK(A830Qualification::defaultBus(3)==3 && A830Qualification::defaultBus(7)==6 && A830Qualification::defaultBus(8)==6 &&
          A830Qualification::defaultBus(9)==8);
    {A830Qualification q;CHECK(q.top()==7 && !q.setTop(6) && !q.setTop(10) && q.top()==7);}
    const uint32_t mhz[2]={660,734};
    for(uint8_t top=8;top<=9;++top) {
        bootTop(top,mhz[top-8]);openB();
        driveB(130);
        CHECK(qual.thermal().step==top && dcvs.level()==top && power.qualificationCap()==top && !qual.reason());
        driveB(40);
        CHECK(qual.thermal().step==top && dcvs.level()==top);   /* never past it */
        tickB(849);CHECK(qual.thermal().step==top-1 && !qual.reason());
        driveB(5,849);CHECK(qual.thermal().step==top-2);
        driveB(80,740);CHECK(qual.thermal().step==top);        /* cool again (the filter first): back up, one level per 2 s */
    }
    /* the default stays 607 */
    bootB();openB();driveB(130);CHECK(qual.thermal().step==7 && dcvs.level()==7);
}
/* gpu/fullopp1 (private evidence notes 3.3): Android's thermal table in the guard and tops up to 14 on the
 * bin-2 table: the ladder climbs to 1100 MHz when cool; the virtual skin caps 1050 from 25 C (clear < 23) and 734 from 45 C (clear < 42);
 * no usable skin reading caps 734; XO caps 734 from 78 C (clear < 70) and exits at 90 C; silicon steps down from 95 C and exits at 100 C;
 * the board thermistors neither hold nor exit (gpu-daily3c latched at msm 65.4 C where Android caps at 1050). */
static const Adreno830Level kLevels14[14]={
    {160000,0x32,2,2,2,0,0},{222000,0x34,2,2,2,0,0},{342000,0x38,2,3,3,0,0},{389000,0x3c,2,4,6,0,0xc8285ffd},
    {443000,0x40,2,4,6,0,0xc02e5ffd},{525000,0x50,2,4,6,0,0xc02e5ffd},{607000,0x80,4,6,8,0,0xa82e5ffd},
    {660000,0x90,4,6,8,0,0x882c5ffd},{734000,0xc0,6,8,10,0,0xa82a5ffd},{832000,0xe0,7,10,10,0,0x882a5ffd},
    {900000,0x100,7,10,10,0,0x882a5ffd},{967000,0x140,11,11,11,0,0x882a5ffd},{1050000,0x1a0,11,11,11,0,0xa8295ffd},
    {1100000,0x1c0,11,11,11,0,0x88295ffd}};
static const A830DcvsTable kTable14={kLevels14,14,kDdr,12};
static piano_skin_temps skinOf(int32_t virtualMilli,int32_t xoMilli=40000) {
    piano_skin_temps k={};k.version=PIANO_SKIN_TEMPS_VERSION;k.state=PIANO_BOARD_TEMPS_RUNNING;k.period_ms=5000;k.rounds=1;
    k.valid=(1u<<PIANO_SKIN_COUNT)-1u;k.milli_c[PIANO_SKIN_XO]=xoMilli;k.virtual_milli_c=virtualMilli;k.virtual_valid=1;k.virtual_used=31;
    return k;
}
static void bootFull(uint8_t top=14,uint32_t mhz=1100) {
    A830RecoveryOps ops=gRecoveryOps;ops.qualificationLowVote=lowVote;ops.qualificationQuiesce=quiesce;
    ops.qualificationGxOff=[](void *) {return true;};
    dcvs=A830Dcvs{};boot(ops);qual=A830Qualification{};qual.init(&power,&recovery,true,halt,false);
    qual.fullopp();CHECK(qual.isFullopp() && qual.setTop(top) && qual.top()==top);
    /* The default stop is 3 (2026-12-16: stop 13 cost GB RAW -30 % on pad2); these cases were written for the 1050 MHz stop,
     * so they set it the way machdep.piano_gpu_soft_floor_level=13 would. */
    CHECK(qual.softFloorLevel()==3);qual.setSoftFloorLevel(13);
    /* gpu-gmu13 (2026-12-16): the default no-band top is 13 (1050 MHz, Android's max); these cases were written for the
     * 1100 MHz top, so they set it the way setNoBandTop(14) would. gmu13DefaultTop() pins the default. */
    CHECK(qual.noBandTop()==13);qual.setNoBandTop(14);
    A830DcvsConfig c;c.qualification607=true;c.qualificationR3b=true;c.maxLevel=top;c.maxMhz=mhz;c.maxGiven=true;c.acd=true;
    c.sustainKhz=0;c.initialLevel=1;c.initialBus=2;A830DcvsOps o=gDcvsOps;
    o.qualificationFault=voteFault;o.qualificationService=lease;o.qualificationSample=sample;o.qualificationThermal=snapshot;
    CHECK(dcvs.init(c,kTable14,gIo,gPowerEnv,o,&power,&recovery,&tsens)==0);CHECK(dcvs.start()==0);
}
static void tickF(int deci,const piano_skin_temps *k,piano_gpu_temps b={}) {
    gEnv.now+=100000000;raw=Sm8750TsensValidBit|uint32_t(deci);
    if(!b.version)b=board(uint32_t(gEnv.now/5000000000ull)+1);
    qual.tick(gEnv.now,gpu(),b,true,false,k);
}
static void driveF(unsigned n,int deci,const piano_skin_temps *k) {
    for(unsigned i=0;i<n;++i) {tickF(deci,k);gHw.busyTicks+=A830_XO_HZ/10;dcvs.noteSubmit();dcvs.serviceTick(gEnv.now);}
}
static void androidProfile() {
    {A830Qualification q;CHECK(!q.setTop(10) && !q.setTop(14));q.fullopp();CHECK(q.setTop(14) && !q.setTop(15) && !q.setTop(6));}
    CHECK(A830Qualification::defaultBus(10)==10 && A830Qualification::defaultBus(12)==11 && A830Qualification::defaultBus(14)==11);
    const piano_skin_temps cool=skinOf(20000);
    bootFull();openB();
    driveF(240,740,&cool);   /* cool: the ladder climbs one level per 2 s from 342 to the top */
    CHECK(qual.thermal().step==14 && dcvs.level()==14 && power.qualificationCap()==14 && !qual.reason());
    CHECK(qual.thermal().cause==A830R3bThermal::CauseNone && qual.thermal().skinValid && !qual.thermal().skin25);
    /* the virtual skin: 25 C -> 1050 (GMU 13), held until below 23 C */
    piano_skin_temps k=skinOf(25000);driveF(3,740,&k);
    CHECK(qual.thermal().skinCap==13 && qual.thermal().cause==A830R3bThermal::CauseSkin25 && dcvs.level()==13 && !qual.reason());
    k=skinOf(23000);driveF(3,740,&k);CHECK(dcvs.level()==13);
    k=skinOf(22999);driveF(3,740,&k);CHECK(qual.thermal().skinCap==14 && dcvs.level()==14);
    /* 45 C -> 734 (GMU 9) until below 42 C, then the 25 C cap again */
    k=skinOf(45000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==9 && qual.thermal().cause==A830R3bThermal::CauseSkin45 &&
                                           dcvs.level()==9 && !qual.reason());
    k=skinOf(42000);driveF(3,740,&k);CHECK(dcvs.level()==9);
    k=skinOf(41999);driveF(3,740,&k);CHECK(qual.thermal().skinCap==13 && dcvs.level()==13);
    /* no usable virtual reading: unknown, never cool -> 734 */
    driveF(3,740,nullptr);CHECK(qual.thermal().skinCap==9 && qual.thermal().cause==A830R3bThermal::CauseSkinUnknown && dcvs.level()==9);
    k=skinOf(20000);k.virtual_valid=0;driveF(3,740,&k);CHECK(qual.thermal().skinCap==9);
    k=skinOf(20000);k.version=PIANO_SKIN_TEMPS_VERSION+1;driveF(3,740,&k);CHECK(qual.thermal().skinCap==9 && !qual.reason());
    k=skinOf(20000);k.version=PIANO_SKIN_TEMPS_VERSION_1;driveF(3,740,&k);CHECK(qual.thermal().skinCap==9 && !qual.reason());
    /* XO: 78 C -> 734 until below 70 C */
    k=skinOf(20000,78000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==9 && qual.thermal().cause==A830R3bThermal::CauseXo);
    k=skinOf(20000,70000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==9);
    k=skinOf(20000,69999);driveF(3,740,&k);CHECK(qual.thermal().skinCap==14);
    driveF(30,740,&k);CHECK(dcvs.level()==14);
    /* the board thermistors alone: no hold, no exit (the R3b-607 line exits at msm 65 / quiet 40) */
    for(unsigned i=0;i<60;++i) {   /* 6 s of hot board rounds (fresh every 5 s, as PianoThermal's) */
        auto b=board(uint32_t((gEnv.now+100000000)/5000000000ull)+1);b.milli_c[0]=70000;b.milli_c[1]=45000;tickF(740,&cool,b);
    }
    CHECK(!qual.reason() && !qual.thermal().boardCap && power.qualificationCap()==14 && qual.ready());
    driveF(20,740,&cool);CHECK(dcvs.level()==14 && !qual.reason());
    /* silicon: below tj 95 C nothing; at 95 C one level down per 500 ms; up again once below 90 C. The ladder enters on the filtered
     * value (gpu-soft-ladder): from 74.0 C a sustained 94.9 C settles the filter at 949*16 (tick 26); 95.0 C then reaches 950*16
     * exactly at tick 8 (never the 15197 truncation stall) and the step lands on that tick. A stop level of 13 (gpu-soft-floor,
     * 1050 MHz, set by bootFull; the default is 3, the old floor) then holds it there; the 500 ms windows keep running without stepping */
    CHECK(qual.softFloorLevel()==13);   /* bootFull set the 1050 MHz stop (the default is 3) */
    driveF(40,949,&cool);CHECK(qual.thermal().step==14 && qual.thermal().filter16==949*16 && !qual.reason());
    driveF(7,950,&cool);CHECK(qual.thermal().step==14 && qual.thermal().filter16<950*16 && !qual.reason());
    driveF(1,950,&cool);CHECK(qual.thermal().step==13 && qual.thermal().filter16==950*16 && !qual.reason());
    driveF(4,950,&cool);CHECK(qual.thermal().step==13);
    driveF(1,950,&cool);CHECK(qual.thermal().step==13 && qual.thermal().downs==1 && dcvs.level()==13);
    driveF(4,950,&cool);CHECK(qual.thermal().step==13 && qual.thermal().downs==1);
    /* gpu-soft-floor: machdep.piano_gpu_soft_floor_level's write: 3 (the default) restores the old floor and the
     * walk continues one level per 500 ms from 13 */
    qual.setSoftFloorLevel(3);CHECK(qual.softFloorLevel()==3);
    driveF(5,950,&cool);CHECK(qual.thermal().step==12 && qual.thermal().downs==2 && dcvs.level()==12 && qual.thermal().cause==A830R3bThermal::CauseLadder);
    driveF(5,950,&cool);CHECK(qual.thermal().step==11 && qual.thermal().downs==3);   /* one level per 500 ms */
    driveF(5,950,&cool);CHECK(qual.thermal().step==10 && qual.thermal().downs==4 && dcvs.level()==10);
    qual.setSoftFloorLevel(10);CHECK(qual.softFloorLevel()==10);
    driveF(10,950,&cool);CHECK(qual.thermal().step==10 && qual.thermal().downs==4);   /* two more windows: the stop now holds 10 */
    qual.setSoftFloorLevel(13);CHECK(qual.softFloorLevel()==13);   /* back to the 1050 MHz stop */
    driveF(100,850,&cool);   /* four levels from 10: the filter under 90 C, then 2 s per level */
    CHECK(qual.thermal().step==14 && dcvs.level()==14);   /* the filter falls under 90 C, then 2 s per level */
    /* exits: GPU raw 100 C */
    tickF(1000,&cool);CHECK(qual.reason()==A830QualGpuHot && power.qualificationCap()==1);
    bootFull();openB();driveF(240,740,&cool);CHECK(dcvs.level()==14);
    raw=Sm8750TsensValidBit|999;qual.sample(gEnv.now,gpu());CHECK(!qual.reason());
    raw=Sm8750TsensValidBit|1000;qual.sample(gEnv.now,gpu());CHECK(qual.reason()==A830QualGpuHot);
    /* XO 90 C, Android's shutdown trip: the guard exit */
    bootFull();openB();driveF(240,740,&cool);
    k=skinOf(20000,90000);tickF(740,&k);CHECK(qual.reason()==A830QualBoardHot && power.qualificationCap()==1);
    /* a lower top (fullopp with maxlevel 12 = 967 MHz) stops there */
    bootFull(12,967);openB();driveF(240,740,&cool);CHECK(qual.thermal().step==12 && dcvs.level()==12);
    /* without fullopp the same readings keep the R3b-607 rules (the board hold and exit) */
    bootB();openB();auto b=board(100);b.milli_c[0]=65000;tickB(740,100000000,b);CHECK(qual.reason()==A830QualBoardHot);
}
/* gpu/throttle1 (private evidence notes): the docked skin table, one GMU level per 2 C band; XO, no reading,
 * the die ladder and the exits as in Android's table. */
static void dockedProfile() {
    const piano_skin_temps cool=skinOf(20000);
    bootFull();qual.thermal().skinTable=1;openB();
    driveF(240,740,&cool);CHECK(qual.thermal().step==14 && dcvs.level()==14 && qual.thermal().band==0);
    /* 25..34.9 C: no cap (Android's normal scene caps 1050 from 25 C) */
    piano_skin_temps k=skinOf(34999);driveF(3,740,&k);CHECK(qual.thermal().skinCap==14 && dcvs.level()==14);
    struct Row {int32_t milli;uint8_t cap;};
    static const Row up[]={{35000,13},{44999,13},{45000,12},{46999,12},{47000,11},{49000,10},{51000,9},{53000,7},{55000,6},{70000,6}};
    for(const Row &r:up) {
        k=skinOf(r.milli);driveF(3,740,&k);
        CHECK(qual.thermal().skinCap==r.cap && power.qualificationCap()==r.cap && dcvs.level()==r.cap && !qual.reason());
        if(r.cap<14)CHECK(qual.thermal().cause==A830R3bThermal::CauseSkinBand);
    }
    /* down: each band leaves only under its own clear point (2 C below its trigger) */
    static const Row down[]={{53000,6},{52999,7},{51000,7},{50999,9},{49000,9},{48999,10},{45000,11},{44999,12},{43000,12},
                             {42999,13},{33000,13},{32999,14}};
    for(const Row &r:down) {k=skinOf(r.milli);driveF(3,740,&k);CHECK(qual.thermal().skinCap==r.cap && dcvs.level()==r.cap);}
    /* a jump: 20 -> 50 C goes straight to its band (832), never through the floor */
    k=skinOf(50000);driveF(1,740,&k);CHECK(qual.thermal().skinCap==10 && qual.thermal().band==4);
    k=skinOf(20000);driveF(1,740,&k);CHECK(qual.thermal().skinCap==14 && qual.thermal().band==0);
    /* no usable reading: 734 at most; XO 78 C: 734 at most, cause xo */
    driveF(3,740,nullptr);CHECK(qual.thermal().skinCap==9 && qual.thermal().cause==A830R3bThermal::CauseSkinUnknown);
    k=skinOf(36000,78000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==9 && qual.thermal().cause==A830R3bThermal::CauseXo);
    k=skinOf(54000,78000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==7 && qual.thermal().cause==A830R3bThermal::CauseSkinBand);
    k=skinOf(20000,69999);driveF(3,740,&k);CHECK(qual.thermal().skinCap==14);
    driveF(30,740,&k);CHECK(dcvs.level()==14);
    /* the die ladder stays on top of a band: 95 C steps down below 1050 once the filter reaches it (26 ticks of 95.0 C from 74.0 C,
     * the step on that tick); the stop level holds it there (gpu-soft-floor) */
    k=skinOf(40000);driveF(3,740,&k);CHECK(dcvs.level()==13);
    driveF(26,950,&k);CHECK(qual.thermal().step==13 && qual.thermal().filter16==950*16 && dcvs.level()==13);
    driveF(5,950,&k);CHECK(qual.thermal().step==13 && dcvs.level()==13 && qual.thermal().downs==1);   /* the one step to 13, then the stop holds */
    driveF(80,850,&k);CHECK(dcvs.level()==13);
    /* the exits are unchanged: GPU raw 100 C, XO 90 C */
    tickF(1000,&k);CHECK(qual.reason()==A830QualGpuHot && power.qualificationCap()==1);
    bootFull();qual.thermal().skinTable=1;openB();driveF(240,740,&cool);
    k=skinOf(20000,90000);tickF(740,&k);CHECK(qual.reason()==A830QualBoardHot && power.qualificationCap()==1);
    /* switching back at run time: Android's normal scene again (25 C -> 1050, 45 C -> 734) */
    bootFull();qual.thermal().skinTable=1;openB();driveF(240,740,&cool);
    k=skinOf(46000);driveF(3,740,&k);CHECK(dcvs.level()==12);
    qual.thermal().skinTable=0;driveF(3,740,&k);CHECK(qual.thermal().skinCap==9 && dcvs.level()==9 && qual.thermal().cause==A830R3bThermal::CauseSkin45);
    /* the effective-cap probe from the top shows 14 (it started at 7 and never showed more) */
    qual.thermal().skinTable=1;k=skinOf(20000);driveF(60,740,&k);
    CHECK(power.qualificationEffectiveCap(A830ExitContext::Guard,14)==14 && power.qualificationEffectiveCap(A830ExitContext::Guard)==7);
    k=skinOf(55000);driveF(3,740,&k);CHECK(dcvs.level()==6);
    qual.thermal().skinTable=0;
    driveF(3,740,nullptr);CHECK(dcvs.level()==6);
    k=skinOf(20000);k.valid&=~(1u<<PIANO_SKIN_XO);
    driveF(3,740,&k);CHECK(dcvs.level()==6);
    k=skinOf(20000);k.valid&=~(1u<<PIANO_SKIN_QUIET);
    qual.thermal().skinTable=1;
    driveF(3,740,&k);CHECK(dcvs.level()==6);
    qual.thermal().skinTable=0;
    k=skinOf(20000);driveF(60,740,&k);CHECK(dcvs.level()==14);
}
/* Handheld envelope (skin table 2, combined8; the owner's 12-05 skin rule, 12-08): the docked envelope's battery-driven rows 2 C lower:
 * no cap under 44 C, then 44 / 46 / 48 / 51 / 54 C (1050 / 900 / 734 / 607 / 342), each band clearing 2 C under its trigger
 * (42 / 44 / 46 / 49 / 52 C); no reading 734; XO, the die ladder and the exits as in the other tables; the table follows PianoThermal's
 * skin policy (piano_skin_temps version 2). PianoThermal's CPU curve keeps its own points (42 / 43 / 44 / 44.5 / 45 / 47 C). */
static void envelopeProfile() {
    const piano_skin_temps cool=skinOf(20000);
    using T=A830R3bThermal;
    /* the new rows, and what the change must leave alone: the other three tables and the XO / die / exit constants */
    static_assert(T::EnvelopeBands==5 && T::Envelope[0].on==44000 && T::Envelope[1].on==46000 && T::Envelope[2].on==48000 &&
                  T::Envelope[3].on==51000 && T::Envelope[4].on==54000 && T::Envelope[0].off==42000 && T::Envelope[1].off==44000 &&
                  T::Envelope[2].off==46000 && T::Envelope[3].off==49000 && T::Envelope[4].off==52000 && T::Envelope[0].level==13 &&
                  T::Envelope[1].level==11 && T::Envelope[2].level==9 && T::Envelope[3].level==7 && T::Envelope[4].level==3 &&
                  T::EnvelopeCeilingMilli==48000 && T::EnvelopeCeilingLevel==9 && T::EnvelopeFaultLevel==9 &&
                  T::Envelope[2].level==T::EnvelopeCeilingLevel && T::Envelope[2].on==T::EnvelopeCeilingMilli);
    static_assert(T::DockedEnvelope[0].on==46000 && T::DockedEnvelope[1].on==48000 && T::DockedEnvelope[2].on==50000 &&
                  T::DockedEnvelope[3].on==53000 && T::DockedEnvelope[4].on==56000 && T::DockedEnvelope[0].off==44000 &&
                  T::DockedEnvelope[1].off==46000 && T::DockedEnvelope[2].off==48000 && T::DockedEnvelope[3].off==51000 &&
                  T::DockedEnvelope[4].off==54000 && T::DockedEnvelope[0].level==13 && T::DockedEnvelope[1].level==11 &&
                  T::DockedEnvelope[2].level==9 && T::DockedEnvelope[3].level==7 && T::DockedEnvelope[4].level==3);
    static_assert(T::DockedBands==7 && T::Docked[0].on==35000 && T::Docked[1].on==45000 && T::Docked[2].on==47000 && T::Docked[3].on==49000 &&
                  T::Docked[4].on==51000 && T::Docked[5].on==53000 && T::Docked[6].on==55000 && T::Docked[0].off==33000 && T::Docked[1].off==43000 &&
                  T::Docked[2].off==45000 && T::Docked[3].off==47000 && T::Docked[4].off==49000 && T::Docked[5].off==51000 && T::Docked[6].off==53000 &&
                  T::Docked[0].level==13 && T::Docked[1].level==12 && T::Docked[2].level==11 && T::Docked[3].level==10 && T::Docked[4].level==9 &&
                  T::Docked[5].level==7 && T::Docked[6].level==6);
    static_assert(T::Skin25On==25000 && T::Skin25Off==23000 && T::Skin45On==45000 && T::Skin45Off==42000 && T::Skin25Level==13 &&
                  T::Skin45Level==9 && T::XoOn==78000 && T::XoOff==70000 && T::XoHard==90000);
    bootFull();qual.thermal().skinTable=2;openB();
    driveF(240,740,&cool);CHECK(qual.thermal().step==14 && dcvs.level()==14 && qual.thermal().envBand==0);
    /* up to 43.999 C: the whole table (the docked table caps 1050 from 35 C, Android's normal scene from 25 C, the old rows from 42 C) */
    piano_skin_temps k=skinOf(43999);driveF(3,740,&k);CHECK(qual.thermal().skinCap==14 && dcvs.level()==14 && qual.thermal().cause==A830R3bThermal::CauseNone);
    struct Row {int32_t milli;uint8_t cap;};
    /* each trigger, then the milli-degree under the next one */
    static const Row up[]={{44000,13},{45999,13},{46000,11},{47999,11},{48000,9},{50999,9},{51000,7},{53999,7},{54000,3},{60000,3}};
    for(const Row &r:up) {
        k=skinOf(r.milli);driveF(3,740,&k);
        CHECK(qual.thermal().skinCap==r.cap && power.qualificationCap()==r.cap && dcvs.level()==r.cap && !qual.reason());
        CHECK(qual.thermal().cause==A830R3bThermal::CauseSkinBand && qual.thermal().bandLevel()==r.cap);
        CHECK(qual.thermal().activeBand()==qual.thermal().envBand);
    }
    /* down: each band leaves only under its own clear point (2 C below its trigger), not one milli-degree earlier */
    static const Row down[]={{54000,3},{52000,3},{51999,7},{51000,7},{50999,7},{49000,7},{48999,9},{48000,9},{47999,9},{46000,9},
                             {45999,11},{44000,11},{43999,13},{42000,13},{41999,14}};
    for(const Row &r:down) {
        k=skinOf(r.milli);driveF(3,740,&k);
        CHECK(qual.thermal().skinCap==r.cap && power.qualificationCap()==r.cap && dcvs.level()==r.cap && !qual.reason());
        CHECK(qual.thermal().cause==(r.cap<14?A830R3bThermal::CauseSkinBand:A830R3bThermal::CauseNone));
    }
    /* a jump: 20 -> 52 C goes straight to its band (607, band 4), never through the floor; back at once */
    k=skinOf(52000);driveF(1,740,&k);CHECK(qual.thermal().skinCap==7 && qual.thermal().envBand==4 && dcvs.level()==7);
    k=skinOf(20000);driveF(1,740,&k);CHECK(qual.thermal().skinCap==14 && qual.thermal().envBand==0);
    driveF(2,740,&k);CHECK(dcvs.level()==14);
    /* no usable reading: 734 at most (the ceiling rung), and never a release from a lower rung */
    driveF(3,740,nullptr);CHECK(qual.thermal().skinCap==9 && qual.thermal().cause==A830R3bThermal::CauseSkinUnknown && dcvs.level()==9);
    k=skinOf(20000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==14 && dcvs.level()==14);
    k=skinOf(52000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==7);
    driveF(3,740,nullptr);CHECK(qual.thermal().skinCap==7 && dcvs.level()==7);
    k=skinOf(20000);k.virtual_valid=0;driveF(3,740,&k);CHECK(qual.thermal().skinCap==7);
    k=skinOf(20000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==14 && dcvs.level()==14);
    /* XO 78 C: 734 at most (cause xo); a rung under it wins (cause skinband) */
    k=skinOf(36000,78000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==9 && qual.thermal().cause==A830R3bThermal::CauseXo);
    k=skinOf(47000,78000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==9 && qual.thermal().cause==A830R3bThermal::CauseXo);   /* the 46 C rung (900) under XO */
    k=skinOf(52500,78000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==7 && qual.thermal().cause==A830R3bThermal::CauseSkinBand);
    k=skinOf(20000,69999);driveF(3,740,&k);CHECK(qual.thermal().skinCap==14);
    driveF(30,740,&k);CHECK(dcvs.level()==14);
    /* the die ladder stays on top: 95 C steps down under the whole table once the filter reaches it (tick 26 from 74.0 C); the stop
     * level holds it at 13 (gpu-soft-floor) */
    k=skinOf(40000);driveF(3,740,&k);CHECK(dcvs.level()==14);
    driveF(26,950,&k);CHECK(qual.thermal().step==13 && qual.thermal().filter16==950*16 && dcvs.level()==13);
    driveF(10,950,&k);CHECK(qual.thermal().step==13 && dcvs.level()==13);
    driveF(80,850,&k);CHECK(dcvs.level()==14);
    /* and on top of a rung: at 48 C (734, the ceiling rung) the skin caps 734; the stop level keeps the ladder at 13 under it
     * (the filter crosses at tick 25 from the cooler filter the 740 ticks left) */
    k=skinOf(48000);driveF(3,740,&k);CHECK(dcvs.level()==9);
    driveF(25,950,&k);CHECK(qual.thermal().step==13 && qual.thermal().filter16==950*16 && dcvs.level()==9);
    driveF(25,950,&k);CHECK(qual.thermal().step==13 && dcvs.level()==9);
    driveF(140,850,&k);CHECK(qual.thermal().step==14 && dcvs.level()==9);
    /* the exits are unchanged: GPU raw 100 C, XO 90 C */
    tickF(1000,&k);CHECK(qual.reason()==A830QualGpuHot && power.qualificationCap()==1);
    bootFull();qual.thermal().skinTable=2;openB();driveF(240,740,&cool);
    k=skinOf(20000,90000);tickF(740,&k);CHECK(qual.reason()==A830QualBoardHot && power.qualificationCap()==1);
    /* the table follows PianoThermal's skin policy: 1 the envelope whatever the board's table, 0 the board's; a round without a
     * reading (a failed call zeroes the structure) keeps the last policy; before any reading, a version-1 reading or another value:
     * the board's table. Under the policy the envelope is the docked one (table 3) in the automatic profile (owner 2026-12-08: the GPU
     * skin policy does not consider handheld use); machdep.piano_gpu_skin_profile 1 (root, tests only) selects the handheld one (2) */
    {
        A830R3bThermal t;
        t.selectTable(nullptr,1);CHECK(t.skinTable==1);t.selectTable(nullptr,0);CHECK(t.skinTable==0);
        piano_skin_temps p=skinOf(20000);p.skin_policy=1;
        t.selectTable(&p,1);CHECK(t.skinTable==3 && t.dockedProfile);t.selectTable(&p,0);CHECK(t.skinTable==3);
        const piano_skin_temps none={};
        t.selectTable(&none,0);CHECK(t.skinTable==3);t.selectTable(nullptr,1);CHECK(t.skinTable==3);
        p.skin_policy=0;t.selectTable(&p,1);CHECK(t.skinTable==1);t.selectTable(&p,0);CHECK(t.skinTable==0);
        t.selectTable(&none,1);CHECK(t.skinTable==1);
        p.skin_policy=7;t.selectTable(&p,1);CHECK(t.skinTable==1);
        p.skin_policy=1;p.version=PIANO_SKIN_TEMPS_VERSION_1;t.selectTable(&p,1);CHECK(t.skinTable==1);
        p.version=PIANO_SKIN_TEMPS_VERSION;t.selectTable(&p,3);CHECK(t.skinTable==3);
        p.skin_policy=0;t.selectTable(&p,3);CHECK(t.skinTable==0);   /* an unknown board table is Android's normal scene, as before */
        /* the profile (machdep.piano_gpu_skin_profile): 2 docks like the automatic 0; 1 is the handheld envelope; policy 0 ignores it */
        p.skin_policy=1;t.selectTable(&p,1,2);CHECK(t.skinTable==3 && t.dockedProfile);
        t.selectTable(&p,1,1);CHECK(t.skinTable==2 && !t.dockedProfile);
        t.selectTable(&p,1,0);CHECK(t.skinTable==3 && t.dockedProfile);
        p.skin_policy=0;t.selectTable(&p,1,1);CHECK(t.skinTable==1);
    }
    /* switching at run time at 49 C (the docked envelope's 48 C rung 900, the docked table's 49 C rung 832, Android's 45 C rung 734):
     * the envelope, the docked table, Android's normal scene, the envelope again */
    bootFull();openB();driveF(240,740,&cool);
    k=skinOf(49000);k.skin_policy=1;
    auto drive=[&](unsigned n,uint32_t board) {for(unsigned i=0;i<n;++i){qual.thermal().selectTable(&k,board);driveF(1,740,&k);}};
    drive(3,1);CHECK(qual.thermal().skinTable==3 && qual.thermal().skinCap==11 && dcvs.level()==11);
    k.skin_policy=0;drive(3,1);CHECK(qual.thermal().skinTable==1 && qual.thermal().skinCap==10 && dcvs.level()==10);
    drive(3,0);CHECK(qual.thermal().skinTable==0 && qual.thermal().skinCap==9 && dcvs.level()==9);
    k.skin_policy=1;drive(3,0);CHECK(qual.thermal().skinTable==3 && qual.thermal().skinCap==11 && dcvs.level()==11);
    /* the envelopes' rungs are tracked whatever the table: a switch at 48.5 C starts from the docked envelope's own rung (the 48 C
     * one, 900), not from the bottom; the handheld walk is tracked too (its 48 C rung, 734) */
    k=skinOf(20000);k.skin_policy=0;drive(3,1);CHECK(qual.thermal().skinCap==14 && qual.thermal().dockedBand==0);
    k=skinOf(48500);k.skin_policy=0;drive(3,1);CHECK(qual.thermal().skinTable==1 && qual.thermal().skinCap==11 && qual.thermal().envBand==3 &&
                                               qual.thermal().dockedBand==2);
    k.skin_policy=1;drive(1,1);CHECK(qual.thermal().skinTable==3 && qual.thermal().skinCap==11 && qual.thermal().activeBand()==qual.thermal().dockedBand);
    /* the owner's 12-08 decision, from the automatic profile (no keyboard property anywhere in this chain): 1100 under 46 C, 1050 at
     * 46 C, and at 47 C the docked row (1050), not the handheld 900 */
    auto autoRow=[&](int32_t milli) {k=skinOf(milli);k.skin_policy=1;drive(3,1);};
    autoRow(20000);CHECK(qual.thermal().skinTable==3 && qual.thermal().skinCap==14 && qual.thermal().previousBand==0);
    autoRow(45999);CHECK(qual.thermal().skinTable==3 && qual.thermal().skinCap==14);
    autoRow(46000);CHECK(qual.thermal().skinTable==3 && qual.thermal().skinCap==13);
    autoRow(47000);CHECK(qual.thermal().skinTable==3 && qual.thermal().skinCap==13 && qual.thermal().dockedBand==1 && dcvs.level()==13);
    /* handheld <-> docked at run time by root's machdep.piano_gpu_skin_profile only (overrideMode 2 or 0 docks, 1 forces handheld; the
     * keyboard cover is not read). A handheld -> docked switch at 47 C keeps the handheld rung in force (the 46 C rung, 900) although the
     * docked table allows 1050 there, until the skin falls under its clear point (44 C); the 44 C rung (1050) until under 42 C. */
    /* (skinOf leaves skin_policy 0: every reading here sets PianoThermal's envelope policy back to 1) */
    auto select=[&](uint32_t mode) {k.skin_policy=1;for(unsigned i=0;i<3;++i) {qual.thermal().selectTable(&k,1,mode);driveF(1,740,&k);}};
    k=skinOf(20000);select(1);CHECK(qual.thermal().skinTable==2 && qual.thermal().skinCap==14 && qual.thermal().previousBand==0);
    k=skinOf(47000);select(1);CHECK(qual.thermal().skinTable==2 && qual.thermal().skinCap==11 && qual.thermal().envBand==2 && dcvs.level()==11);
    select(2);CHECK(qual.thermal().skinTable==3 && qual.thermal().dockedBand==1 && qual.thermal().previousBand==2);
    CHECK(qual.thermal().skinCap==11 && power.qualificationCap()==11 && dcvs.level()==11 && qual.thermal().cause==A830R3bThermal::CauseSkinBand);
    /* (milli-C, cap, the outstanding handheld rung, the docked table's own band); the automatic profile (0) hands over the same way */
    struct Hand {int32_t milli;uint8_t cap,band,docked;};
    static const Hand handoff[]={{44000,11,2,1},{43999,13,1,0},{42000,13,1,0},{41999,14,0,0}};
    for(const Hand &r:handoff) {
        k=skinOf(r.milli);select(0);
        CHECK(qual.thermal().skinTable==3 && qual.thermal().previousBand==r.band && qual.thermal().dockedBand==r.docked);
        CHECK(qual.thermal().skinCap==r.cap && dcvs.level()==r.cap);
    }
    /* a docked -> handheld switch at 56 C (root's override 2 -> 1) carries the docked 342 rung over (previousBand 5) and keeps it until
     * the skin falls under its clear point (54 C), then the next departing docked rung (53 / 50 / 48 / 46 C, clearing under 51 / 48 / 46 /
     * 44 C). The handheld rows are those rows 2 C lower, so its own row in hand is never looser than the departing one: the cap stays
     * 342 until the skin falls under 52 C (the handheld's own 54 C row), then 607 to 49 C, 734 to 46 C, 900 to 44 C and 1050 to 42 C. */
    /* (milli-C, cap, the outstanding docked rung, the handheld table's own band) */
    struct Inherit {int32_t milli;uint8_t cap,band,own;};
    k=skinOf(56000);select(2);
    CHECK(qual.thermal().skinTable==3 && qual.thermal().dockedBand==5 && qual.thermal().skinCap==3 && dcvs.level()==3);
    select(1);CHECK(qual.thermal().skinTable==2 && qual.thermal().envBand==5 && qual.thermal().previousBand==5);
    CHECK(qual.thermal().skinCap==3 && dcvs.level()==3);
    static const Inherit inherit[]={{54000,3,5,5},{53999,3,4,5},{52000,3,4,5},{51999,7,4,4},{51000,7,4,4},{50999,7,3,4},{49000,7,3,4},
                                    {48999,9,3,3},{48000,9,3,3},{47999,9,2,3},{46000,9,2,3},{45999,11,1,2},{44000,11,1,2},{43999,13,0,1},
                                    {42000,13,0,1},{41999,14,0,0}};
    for(const Inherit &r:inherit) {
        k=skinOf(r.milli);select(1);
        CHECK(qual.thermal().skinTable==2 && qual.thermal().previousBand==r.band && qual.thermal().envBand==r.own);
        CHECK(qual.thermal().skinCap==r.cap && power.qualificationCap()==r.cap && dcvs.level()==r.cap && !qual.reason());
        CHECK(qual.thermal().cause==(r.cap<14?A830R3bThermal::CauseSkinBand:A830R3bThermal::CauseNone));
    }
    /* and back: at 41.999 C nothing is outstanding, so the automatic profile again is the docked table alone (14) */
    select(0);CHECK(qual.thermal().skinTable==3 && qual.thermal().previousBand==0 && qual.thermal().skinCap==14 && dcvs.level()==14);
}
/* gpu-soft-ladder (2026-12-15, the GB 7.1 Metal clock-residency analysis, item #4): the fullopp soft die ladder enters on the
 * filtered value alone and the filter rounds toward its target. Across the four runs' 904 GS samples the filter never reached
 * 95.0 C (max 94.8 C), yet a 100-200 ms raw spike at 95-98 C dropped a level, and the 2 s filtered release then held it there.
 *   - a 1-tick or a 2-tick spike of 97.2 C from a settled 92.0 C peaks at 93.3 / 94.3 C in the filter: no step, no exit;
 *   - 3 consecutive ticks (300 ms) cross 95.0 C in the filter, and the step lands on that tick;
 *   - a sustained 95.0 C converges to 950*16 exactly (the truncating update froze at 15197) 8 ticks after a settled 94.9 C, and
 *     the step lands on that tick, then one level per 500 ms;
 *   - a sustained 90.0 C converges to 900*16 exactly (the old update froze at 14403, above the release line) and the ladder
 *     recovers after the 2 s dwell;
 *   - the hard exits stay raw: one sample of 100.0 C is the guard exit, one of 105.0 C the halt. */
static void softLadderIgnoresTransientRawSpikeAndConverges() {
    const piano_skin_temps cool=skinOf(20000);
    const auto coolAt14=[&]() {return qual.thermal().step==14 && !qual.thermal().downs && !qual.reason() && dcvs.level()==14;};
    /* (1) a transient spike never steps the ladder */
    bootFull();openB();driveF(240,740,&cool);CHECK(coolAt14());
    driveF(40,920,&cool);CHECK(qual.thermal().filter16==920*16 && coolAt14());   /* settled: the filter converges to 920*16 */
    driveF(1,972,&cool);CHECK(qual.thermal().filter16==14928 && coolAt14());   /* 93.3 C in the filter */
    driveF(40,920,&cool);CHECK(qual.thermal().filter16==920*16 && coolAt14());
    driveF(2,972,&cool);CHECK(qual.thermal().filter16==15084 && coolAt14());   /* 94.3 C in the filter */
    driveF(40,920,&cool);CHECK(qual.thermal().filter16==920*16 && coolAt14());
    driveF(1,972,&cool);driveF(1,920,&cool);driveF(1,972,&cool);CHECK(qual.thermal().filter16==15045 && coolAt14());
    driveF(40,920,&cool);CHECK(qual.thermal().filter16==920*16 && coolAt14());
    /* (2) a sustained hotspot crosses the filter on its third tick and the step lands on it */
    driveF(2,972,&cool);CHECK(qual.thermal().filter16==15084 && qual.thermal().step==14 && !qual.thermal().downs && !qual.reason());
    driveF(1,972,&cool);CHECK(qual.thermal().filter16>=950*16 && qual.thermal().step==13 && qual.thermal().downs==1 && dcvs.level()==13 && !qual.reason());
    /* separately, from a settled 94.9 C: a sustained 95.0 C reaches 950*16 exactly at tick 8, the step on that tick; the stop
     * level (default 13 = 1050 MHz, gpu-soft-floor) then holds the ladder there */
    bootFull();openB();driveF(240,740,&cool);driveF(40,949,&cool);
    CHECK(qual.thermal().filter16==949*16 && coolAt14());
    driveF(7,950,&cool);CHECK(qual.thermal().filter16==15199 && coolAt14());
    driveF(1,950,&cool);CHECK(qual.thermal().filter16==950*16 && qual.thermal().step==13 && qual.thermal().downs==1 && !qual.reason());
    driveF(4,950,&cool);CHECK(qual.thermal().filter16==950*16 && qual.thermal().step==13 && qual.thermal().downs==1);
    driveF(1,950,&cool);CHECK(qual.thermal().step==13 && qual.thermal().downs==1 && dcvs.level()==13);
    /* (3) an exact 90.0 C converges to 900*16 exactly: the release line is reached (14403 never was), then the 2 s dwell */
    bootFull();openB();driveF(240,740,&cool);driveF(40,949,&cool);driveF(8,950,&cool);
    const uint32_t ups0=qual.thermal().ups;   /* the climb's own steps: the recovery below is exactly one more */
    CHECK(qual.thermal().filter16==950*16 && qual.thermal().step==13 && qual.thermal().downs==1 && qual.thermal().ups==ups0);
    driveF(20,900,&cool);CHECK(qual.thermal().filter16==14401 && qual.thermal().step==13 && !qual.thermal().coolSince && qual.thermal().ups==ups0);
    driveF(1,900,&cool);CHECK(qual.thermal().filter16==900*16 && qual.thermal().step==13 && qual.thermal().coolSince==gEnv.now);
    driveF(19,900,&cool);CHECK(qual.thermal().filter16==900*16 && qual.thermal().step==13 && qual.thermal().ups==ups0);
    driveF(1,900,&cool);CHECK(qual.thermal().step==14 && qual.thermal().ups==ups0+1 && qual.thermal().downs==1 && dcvs.level()==14 && !qual.reason());
    driveF(4,900,&cool);CHECK(qual.thermal().filter16==900*16 && qual.thermal().step==14 && qual.thermal().ups==ups0+1);   /* 45 ticks of 90.0 C in all */
    /* (4) the hard exits stay raw: one sample of 100.0 C is the guard exit, one of 105.0 C the halt */
    bootFull();openB();driveF(240,740,&cool);driveF(20,920,&cool);CHECK(coolAt14());
    tickF(1000,&cool);CHECK(qual.reason()==A830QualGpuHot && power.qualificationCap()==1);
    bootFull();openB();driveF(240,740,&cool);driveF(20,920,&cool);CHECK(coolAt14());
    tickF(1050,&cool);CHECK(qual.thermal().halt && unsafe==1);
}
/* gpu/throttle1: which limit holds the cap (the y12c consoles' "cause=skin25" under Low Power Mode's 342 MHz) */
static void bindNames() {
    auto eq=[](const char *a,const char *b) {return std::strcmp(a,b)==0;};
    A830BindIn in;in.top=14;in.opened=true;in.high=true;
    /* y12c: LPM's slot at 342 (level 3), the guard at 1050 (skin25), the governor at 222 */
    in.voted=2;in.cap=3;in.guardCap=13;in.guardStep=13;in.guardCause=A830R3bThermal::CauseSkin25;in.external=3;in.externalName="lpm";
    CHECK(eq(a830BindName(in),"lpm") && eq(a830BindWhy(in),"demand"));
    in.voted=3;CHECK(eq(a830BindWhy(in),"lpm"));
    /* LPM off: the guard's skin rule binds */
    in.external=0;in.cap=13;in.voted=13;CHECK(eq(a830BindName(in),"skin25") && eq(a830BindWhy(in),"skin25"));
    in.guardCause=A830R3bThermal::CauseSkinBand;in.cap=in.guardCap=in.guardStep=11;in.voted=11;CHECK(eq(a830BindWhy(in),"skinband"));
    in.guardCause=A830R3bThermal::CauseLadder;CHECK(eq(a830BindWhy(in),"ladder"));
    /* nothing binds: the top */
    in.guardCause=0;in.cap=in.guardCap=in.guardStep=14;in.voted=14;CHECK(eq(a830BindWhy(in),"top"));
    in.voted=5;CHECK(eq(a830BindWhy(in),"demand"));
    /* the first LV line of a boot: unhealthy before the first board round -> 160 MHz, "startup" (the gate read it as "hard") */
    A830BindIn st;st.voted=1;st.cap=1;st.guardCap=1;st.guardStep=1;st.guardCause=A830R3bThermal::CauseHard;
    CHECK(eq(a830BindWhy(st),"startup"));
    st.opened=true;CHECK(eq(a830BindWhy(st),"hard"));
    /* before the permit: the guard holds 342 while its own table would allow more */
    A830BindIn pm;pm.voted=3;pm.cap=3;pm.guardCap=3;pm.guardStep=14;CHECK(eq(a830BindWhy(pm),"permit"));
    /* the boot latch */
    pm.opened=true;pm.latched=true;CHECK(eq(a830BindWhy(pm),"hard"));
    /* PianoThermal's passive slot, the ACD-off knob, a boost's cap */
    A830BindIn o;o.opened=o.high=true;o.guardCap=o.guardStep=14;o.cap=1;o.voted=1;o.external=1;o.externalName="thermal";
    CHECK(eq(a830BindWhy(o),"thermal"));
    o.external=0;o.cap=9;o.voted=9;o.knob=9;CHECK(eq(a830BindWhy(o),"knob"));
    o.knob=14;o.boost=12;o.cap=12;o.voted=12;CHECK(eq(a830BindWhy(o),"boostcap"));
    A830BindIn z;CHECK(eq(a830BindName(z),"none"));
}
static void residencyBudget() {
    bootB(true);
    openB();
    const uint64_t opened=qual.openedAt();
    driveB(80);
    CHECK(dcvs.level()<=6 && !qual.reason());
    driveB(10);
    CHECK(dcvs.level()==7 && !qual.reason());
    driveB(6020);
    CHECK(qual.high() && dcvs.stats().residency607LongestNs>=600000000000ull);
    while(gEnv.now-opened<625000000000ull)driveB();
    CHECK(qual.reason()==A830QualExpired && !qual.high() && power.qualificationLatched());
    driveB(20);
    CHECK(dcvs.level()==3 && !recovery.lost());

    bootB(true);
    openB();
    driveB(90);
    auto hot=board(100);
    hot.milli_c[0]=65000;
    tickB(740,100000000,hot);
    CHECK(qual.reason()==A830QualBoardHot && power.qualificationCap()==1);
}
static void pureBoundaries() {
    for(int d:{799,800,849,850}) {
        bootB();openB();tickB(d);CHECK((qual.reason()==0)==(d<850));
        CHECK(qual.high()==(d<850));CHECK(qual.ready()==(d<800));
    }
    // The exact entry boundary is strict and hot samples between board rounds invalidate the two-round permit.
    bootB();tickB(800);for(unsigned i=0;i<60;++i)tickB(800);CHECK(!qual.ready() && !qual.arm());
    tickB(799);tickB(800);tickB(799);CHECK(!qual.ready());
    for(unsigned i=0;i<101;++i)tickB(799);CHECK(qual.ready());
    bootB();auto b=board(1);tickB(740,100000000,b);tickB(740,100000000,b);CHECK(!qual.ready());
    b=board(2);b.sample_us[1]=5000000;tickB(740,100000000,b);CHECK(!qual.ready());
    b=board(3);tickB(740,100000000,b);CHECK(qual.ready());
    b.age_ms[0]=b.age_ms[1]=10000;tickB(740,100000000,b);CHECK(qual.ready());
    b.age_ms[0]=10001;tickB(740,100000000,b);CHECK(!qual.ready());
    bootB();openB();auto s=gpu();s.valid=254;qual.tick(gEnv.now+100000000,s,board(4),true);
    CHECK(qual.reason()==A830QualSensor && !recovery.pending());
    for(int bad:{-401,1251}) {
        bootB();openB();auto s=gpu();s.deci[7]=bad;qual.tick(gEnv.now+100000000,s,board(4),true);
        CHECK(qual.reason() && !recovery.pending());if(bad==1251)CHECK(unsafe==1);
    }
    bootB();openB();gEnv.now+=250000000;qual.checkLease(gEnv.now);CHECK(!qual.reason());
    uint8_t l=7,bus=6;power.limitQualification(l,bus);CHECK(!qual.reason() && !power.qualificationLatched());
    ++gEnv.now;power.setTarget(11,10);CHECK(qual.reason()==A830QualSensor && !recovery.pending() && power.targetLevel()==1);
    CHECK(!power.qualificationBlocked() && gOps.gates.empty());
    bootB();openB();gEnv.now+=251000000;tickB();CHECK(qual.reason()==A830QualSensor && !qual.high());
    bootB();openB();gEnv.now+=251000000;CHECK(power.acquire()==0);power.release();CHECK(!recovery.pending());
    bootB();raw=Sm8750TsensValidBit|850;qual.sample(gEnv.now,gpu());
    CHECK(qual.reason()==A830QualGpuHot && !recovery.pending() && !power.qualificationBlocked());
    CHECK(recovery.runPending()==0);const auto recoveries=recovery.stats().recoveries;
    driveB(20,850);CHECK(recovery.stats().recoveries==recoveries && !recovery.lost() && dcvs.level()==1);
    bootB();openB();tickB(1050);CHECK(unsafe==1 && !recovery.pending());
    power.noteVoted(7,6);CHECK(qual.deadlineMissed(gEnv.now+5000000000ull));
    tickB(1050,100000000);CHECK(unsafe>=2); // independent of HFI/deadline/recovery state
}
static void stepsAndBoard() {
    bootB();openB();driveB(90);CHECK(qual.thermal().step==7 && dcvs.level()==7 && !qual.reason());
    // No 70/60 callback path remains in this explicit mode; 80..84.9 is soft only.
    raw=Sm8750TsensValidBit|800;qual.sample(gEnv.now,gpu());CHECK(!qual.reason());
    const uint64_t base=gEnv.now;tickB(849);CHECK(qual.thermal().step==6 && !qual.reason());
    driveB(3,849);CHECK(qual.thermal().step==6);driveB(2,849);CHECK(qual.thermal().step==5);
    driveB(20,849);CHECK(qual.thermal().step==3 && !qual.reason());
    // Lateness cannot catch up several downward windows; pure policy is used to avoid the separate lease exit.
    A830R3bThermal t;t.step=7;auto b=board(1);auto s=gpu();s.deci[0]=800;
    t.tick(base,s,b,true,true);CHECK(t.step==6);
    t.tick(base+2000000000,s,board(2),true,true);CHECK(t.step==6); // late => unhealthy
    t.tick(base+2100000000,s,board(3),true,true);CHECK(t.step==5);
    driveB(60,740);CHECK(qual.thermal().step>=4);
    // Cooling dwell must be continuous, including raw>=80 and board interruptions.
    bootB();openB();driveB(19);CHECK(qual.thermal().step==3);driveB(1,800);driveB(19);CHECK(qual.thermal().step==3);
    driveB(3);CHECK(qual.thermal().step==4);
    driveB(70);CHECK(qual.thermal().step==7);
    b=board(100);b.milli_c[1]=37000;tickB(740,100000000,b);CHECK(qual.thermal().boardCap && dcvs.ceiling()==3 && !qual.reason());
    power.setTarget(11,10);power.setWakeTargets(11,10,11,10);CHECK(power.targetLevel()==3);
    CHECK(power.enterSlumber(A830SlumberFull)==0 && power.wake(A830WakeTouch)==0 && power.votedLevel()<=3);
    b=board(101);b.milli_c[0]=60000;b.milli_c[1]=35000;tickB(740,100000000,b);CHECK(qual.thermal().boardCap);
    tickB(740,100000000,b);CHECK(qual.thermal().boardCap); // cached round cannot release
    b=board(102);b.milli_c[0]=60000;b.milli_c[1]=35000;tickB(740,100000000,b);CHECK(!qual.thermal().boardCap);
    b=board(103);b.milli_c[0]=62000;tickB(740,100000000,b);CHECK(qual.thermal().boardCap && dcvs.ceiling()==3);
    b=board(104);tickB(740,100000000,b);CHECK(qual.thermal().boardCap);
    b=board(105);b.milli_c[0]=60001;tickB(740,100000000,b);CHECK(qual.thermal().releaseRounds==0);
    b=board(106);tickB(740,100000000,b);CHECK(qual.thermal().boardCap);
    b=board(107);tickB(740,100000000,b);CHECK(!qual.thermal().boardCap);
#ifdef ADRENO830_MACOS
    adreno830_dcvs_set_ceiling(160000);power.setTarget(11,10);power.setWakeTargets(11,10,11,10);CHECK(power.targetLevel()==1);
    CHECK(power.enterSlumber(A830SlumberFull)==0 && power.wake(A830WakeTouch)==0 && power.votedLevel()==1);
    driveB();CHECK(dcvs.level()==1);adreno830_dcvs_set_ceiling(0);
#endif
    // Last-moment M9 capping reports the actually acknowledged level back through the real power bringUp handler.
    driveB(30);power.setTarget(11,10);
    CHECK(power.enterSlumber(A830SlumberFull)==0);
    gOps.during=[](const std::string &n) {if(n=="gmuStart") {
        CHECK(gOps.lastArgs.ackLevel && gOps.lastArgs.ackBus);
        *gOps.lastArgs.ackLevel=1;*gOps.lastArgs.ackBus=2;
    }};
    CHECK(power.wake(A830WakeTouch)==0 && power.votedLevel()==1 && power.votedBus()==2);
    gOps.during={};
    dcvs.park();power.setTarget(11,10);CHECK(power.targetLevel()==1);driveB();CHECK(dcvs.level()==1);
    // Board entry uses37/62, not the hard40/65 thresholds.
    for(unsigned ch=0;ch<2;++ch) {
        bootB();b=board(1);b.milli_c[ch]=ch?37000:62000;tickB(740,100000000,b);
        b.rounds=2;b.sample_us[0]+=5000000;b.sample_us[1]+=5000000;tickB(740,100000000,b);CHECK(!qual.ready());
        bootB();openB();b=board(100);b.milli_c[ch]=ch?40000:65000;tickB(740,100000000,b);
        CHECK(qual.reason()==A830QualBoardHot && power.qualificationLatched() && power.qualificationCap()==1);
    }
}
static void failuresB() {
    for(unsigned f=0;f<10;++f) {
        bootB();openB();auto b=board(100);auto s=gpu();
        if(f==0)b.valid=1;if(f==1)b.disabled=1;if(f==2)b.state=3;if(f==3)b.period_ms=0;
        if(f==4)b.age_ms[0]=10001;if(f==5)b.age_ms[1]=10001;if(f==6)b.sample_us[0]=0;
        if(f==7)b.milli_c[1]=-40001;if(f==8)b.milli_c[0]=125001;if(f==9)s.valid=0;
        gEnv.now+=100000000;qual.tick(gEnv.now,s,b,true);CHECK(qual.reason() && !recovery.pending());
    }
    // An absolute deadline cannot be extended by repeated healthy callbacks.
    bootB();openB();const uint64_t opened=qual.openedAt();
    while(gEnv.now-opened<602000000000ull)tickB();
    CHECK(qual.reason()==A830QualExpired && !qual.high() && !recovery.pending());

    bootB();openB();driveB(90);CHECK(dcvs.level()==7);
    gOps.fail["perfVote"]=kIOReturnTimeout;dcvs.forceQualificationVote();driveB();
    CHECK(qual.reason()==A830QualVote && power.qualificationLatched() && recovery.stats().recoveries==1 && !unsafe);
    CHECK(gOps.index("gate:1")<gOps.index("gmuForceOff") && gOps.index("gmuForceOff")<gOps.index("gmuStart"));
    CHECK(gOps.lastArgs.level==1 && gOps.lastArgs.bus==2 && !qual.arm());
    driveB(20);CHECK(dcvs.level()==3 && !dcvs.stats().votesStopped);
    tickB(850);CHECK(power.qualificationCap()==1);tickB(740);driveB(20);CHECK(dcvs.ceiling()==3);
    // A late successful vote while the independent guard already closed the gate cannot reopen high.
    bootB();openB();driveB(90);
    gOps.during=[](const std::string &n) {if(n=="perfVote")qual.fault(A830QualSensor,gEnv.now);};
    dcvs.forceQualificationVote();driveB();CHECK(power.qualificationLatched() && dcvs.ceiling()<=3);
    for(const char *fail:{"gmuForceOff","gmuStart","cpStart","secureResume"}) {
        bootB();openB();gOps.fail[fail]=kIOReturnIOError;qual.fault(A830QualVote,gEnv.now);
        CHECK(recovery.runPending()!=0 && recovery.lost());
        if(std::string(fail)=="gmuForceOff")CHECK(unsafe==1 && gOps.count("gmuStart")==0);
        else CHECK(recovery.safeOff());
    }
    bootB();openB();power.noteVoted(7,6);qual.fault(A830QualSensor,gEnv.now);gEnv.now+=5000000000ull;qual.tick(gEnv.now,gpu(),board(100),true);CHECK(unsafe==1);
}
/* gpu-nolatch (the private evidence notes + the owner's 12-01 directive: no sticky GPU locks, temperature
 * throttling with hysteresis is the only protection kept): EVERY latch reason releases after its cool-down dwell - the
 * hot reasons want the die strictly below 60 C and the exit's board source gone (the NTCs strictly under the 60/35 hold),
 * Sensor/Expired/Vote want only readings the live guard cannot immediately re-fault on; the release is gated on the low
 * transaction being confirmed and the recovery quiescent, needs 30 s of continuous cool rounds (one bad round restarts
 * it), and re-qualifies through the normal path (ladder restarted at 3, a fresh window, the permit re-opened the same
 * tick). A re-trip latches again from scratch (latchTrips counts the incidents). The lost GPU's revive (A830Recovery::
 * reviveTick, gpu-nolatch too) brings even a final loss back after its 60 s delay, and the qualification latch on top of
 * it releases through the same dwell. machdep.piano_gpu_limits' builder (A830Bind.h) names the limit, reason, since,
 * peak and next re-check. */
static unsigned gLatchNotes;
static void latchNoteB(void *,uint64_t nowNs,uint64_t firedNs,int32_t peakDeci,uint32_t trips,uint32_t reason) {
    ++gLatchNotes;CHECK(firedNs && nowNs>firedNs && peakDeci>=740 && trips>=1 && reason);
    CHECK(A830Qualification::reasonName(reason)!=nullptr);
}
static void coolB(unsigned n,int32_t msm=59999,int32_t quiet=34999) {
    for(unsigned i=0;i<n;++i) {
        auto b=board(uint32_t((gEnv.now+100000000)/5000000000ull)+1);
        b.milli_c[0]=msm;b.milli_c[1]=quiet;
        tickB(590,100000000,b);   // 59.0 C: under the 60 C release line (the 740 default is cool for the ladder, not for the dwell)
    }
}
static void limitsLineB() {
    char buf[320];
    A830LimitLineIn in;in.reason=A830QualGpuHot;in.bind.latched=true;in.bind.cap=3;in.capMhz=342;in.bind.voted=3;
    in.sinceUs=1000;in.peakDeci=850;in.rawDeci=590;in.boardDeci=45;in.recheckUs=31000;in.dwellUs=1000;in.trips=1;
    const size_t n=a830LimitLine(buf,sizeof buf,in);
    CHECK(n && n<sizeof buf);
    CHECK(strstr(buf,"limit=") && strstr(buf,"why=") && strstr(buf,"reason=gpuhot") && strstr(buf,"latched=1"));
    CHECK(strstr(buf,"cap=3") && strstr(buf,"cap_mhz=342") && strstr(buf,"voted=3"));
    CHECK(strstr(buf,"since_us=1000") && strstr(buf,"peak_dC=850") && strstr(buf,"raw_dC=590") && strstr(buf,"board_dC=45"));
    CHECK(strstr(buf,"recheck_us=31000") && strstr(buf,"dwell_us=1000") && strstr(buf,"trips=1"));
    A830LimitLineIn free0;free0.bind.cap=7;free0.bind.voted=7;free0.capMhz=607;free0.releasedUs=42000;
    a830LimitLine(buf,sizeof buf,free0);
    CHECK(strstr(buf,"reason=none") && strstr(buf,"latched=0") && strstr(buf,"cap_mhz=607") && strstr(buf,"released_us=42000"));
}
static void gpuhotRelease() {
    limitsLineB();
    // (1) heat -> latch (+ the low transaction) -> cool 30 s -> release -> the ladder re-qualifies -> re-heat -> latch again
    gLatchNotes=0;
    bootB();openB();driveB(10);qual.latchNote(latchNoteB,nullptr);
    tickB(850);
    CHECK(qual.reason()==A830QualGpuHot && power.qualificationLatched() && power.qualificationCap()==1 && !qual.high());
    CHECK(qual.latchTrips()==1);
    CHECK(!recovery.pending() && power.guardLimit()==1);
    driveB(299,590);   // 29.8 s below 60 C: the dwell is not done, the latch holds
    CHECK(power.qualificationLatched() && qual.reason()==A830QualGpuHot && dcvs.ceiling()==1);
    driveB(2,590);     // the dwell completes at 30.0 s; the release and the permit's re-open land on that tick
    CHECK(!power.qualificationLatched() && !qual.reason() && gLatchNotes==1 && qual.latchTrips()==1);
    CHECK(qual.high() && qual.openedAt() && qual.latchReleasedAt()<=gEnv.now);
    CHECK(qual.thermal().step==3 && dcvs.ceiling()==3);   // the ladder restarted at the floor
    driveB(120);
    CHECK(qual.thermal().step==7 && dcvs.level()==7 && dcvs.ceiling()==7);   // the ladder's own climb
    tickB(850);
    CHECK(qual.reason()==A830QualGpuHot && power.qualificationLatched() && qual.latchTrips()==2 && gLatchNotes==1);
    CHECK(recovery.runPending()==0);
    driveB(302,590);   // cool again: the second release, the second note, the permit back
    CHECK(!power.qualificationLatched() && !qual.reason() && gLatchNotes==2 && qual.high());
    // (2) flapping: a hot dip inside the dwell restarts it and cannot shorten the 30 s
    bootB();openB();driveB(10);qual.latchNote(latchNoteB,nullptr);   // bootB rebuilt the object: the note re-registers
    tickB(850);CHECK(qual.reason()==A830QualGpuHot && power.qualificationLatched() && qual.latchTrips()==1);
    CHECK(recovery.runPending()==0);
    driveB(295,590);   // 29.4 s in
    tickB(850);    // one hot round: the dwell restarts (no new fault: the incident is the same one)
    CHECK(power.qualificationLatched() && qual.reason()==A830QualGpuHot && qual.latchTrips()==1);
    driveB(299,590);CHECK(power.qualificationLatched());   // 29.8 s after the dip: no release
    driveB(2,590);CHECK(!power.qualificationLatched() && !qual.reason() && qual.latchTrips()==1 && gLatchNotes==3);
    // (3) the board exit releases on its own dwell (the NTCs strictly under the 60/35 hold) and latches again
    bootB();openB();driveB(10);qual.latchNote(latchNoteB,nullptr);   // bootB rebuilt the object: the note re-registers
    auto b=board(uint32_t((gEnv.now+100000000)/5000000000ull)+1);b.milli_c[0]=65000;tickB(740,100000000,b);   // the board clock stays on gEnv.now (a fixed round would run coolB's samples backwards)
    CHECK(qual.reason()==A830QualBoardHot && power.qualificationLatched() && power.qualificationCap()==1 && qual.latchTrips()==1);
    CHECK(recovery.runPending()==0);
    coolB(40,60000,35000);   // at the hold's release line, not under it: 4 s gone without dwell
    CHECK(power.qualificationLatched() && qual.reason()==A830QualBoardHot);
    coolB(306);              // 30.6 s under it: released
    CHECK(!power.qualificationLatched() && !qual.reason() && gLatchNotes==4 && qual.high());
    b=board(uint32_t((gEnv.now+100000000)/5000000000ull)+1);b.milli_c[0]=65000;tickB(740,100000000,b);
    CHECK(qual.reason()==A830QualBoardHot && power.qualificationLatched() && qual.latchTrips()==2);   // re-heat latches again
    // (4) Sensor releases: the low transaction holds the conservative cap while the readings are bad, the dwell runs
    // only on readings the guard cannot re-fault on, and a re-trip latches again
    bootB();openB();driveB(10);qual.latchNote(latchNoteB,nullptr);
    qual.fault(A830QualSensor,gEnv.now);
    CHECK(qual.reason()==A830QualSensor && power.qualificationLatched() && qual.latchTrips()==1);
    CHECK(!recovery.pending() && power.guardLimit());
    auto bad=gpu();bad.valid=254;
    for(unsigned i=0;i<31;++i) {gEnv.now+=100000000;qual.tick(gEnv.now,bad,board(uint32_t(gEnv.now/5000000000ull)+1),true);}
    CHECK(power.qualificationLatched() && qual.reason()==A830QualSensor && dcvs.ceiling()==1);   // 3.1 s of invalid: the conservative published cap, no dwell
    for(unsigned i=0;i<300;++i) {gEnv.now+=100000000;qual.tick(gEnv.now,bad,board(uint32_t(gEnv.now/5000000000ull)+1),true);}
    CHECK(power.qualificationLatched() && qual.reason()==A830QualSensor);   // persistently invalid: the cap stays, the guard keeps retrying
    driveB(299,590);
    CHECK(power.qualificationLatched() && qual.reason()==A830QualSensor);   // 29.8 s of valid cool: not yet
    driveB(2,590);
    CHECK(!power.qualificationLatched() && !qual.reason() && gLatchNotes==5 && qual.high());   // released, permit re-opened
    CHECK(qual.thermal().step==3);
    driveB(120);CHECK(qual.thermal().step==7 && dcvs.level()==7);   // the ladder's own climb
    qual.fault(A830QualSensor,gEnv.now);
    CHECK(qual.reason()==A830QualSensor && power.qualificationLatched() && qual.latchTrips()==2);   // re-trip latches again
    CHECK(recovery.runPending()==0);
    // (5) Expired releases: the soaked permit ends, the dwell runs, the armed permit re-opens with a fresh window
    bootB();openB();const uint64_t opened=qual.openedAt();
    while(gEnv.now-opened<602000000000ull)tickB();
    CHECK(qual.reason()==A830QualExpired && power.qualificationLatched());
    CHECK(!recovery.pending() && power.guardLimit());
    driveB(310,590);
    CHECK(!power.qualificationLatched() && !qual.reason() && qual.high() && qual.openedAt()>opened);   // a fresh window
    // (6) Vote releases: the unacknowledged vote's low transaction confirms, the dwell runs, the ladder climbs again
    bootB();openB();driveB(90);qual.latchNote(latchNoteB,nullptr);
    gOps.fail["perfVote"]=kIOReturnTimeout;dcvs.forceQualificationVote();driveB();
    CHECK(qual.reason()==A830QualVote && power.qualificationLatched() && qual.latchTrips()==1);
    gOps.fail.erase("perfVote");
    CHECK(recovery.qualificationSafeLow());   // the low transaction confirmed inside the vote path's runPending
    driveB(310,590);
    CHECK(!power.qualificationLatched() && !qual.reason() && qual.high());
    driveB(120);CHECK(dcvs.level()==7);   // the ladder's own climb back
    // (7) even the lost GPU revives (gpu-nolatch: the hang guard's cap is no longer final), and the qualification latch
    // the strict loss left on top releases through the same dwell
    bootB();openB();driveB(10);qual.latchNote(latchNoteB,nullptr);
    recovery.declareLost(A830FaultGmu,0,kIOReturnTimeout);
    CHECK(recovery.lost() && recovery.stats().revives==0);
    CHECK(!recovery.reviveTick(gEnv.now));   // the delay gates: nothing before 60 s of loss
    CHECK(!recovery.reviveTick(gEnv.now+A830Recovery::ReviveDelayNs-1));
    driveB(605,590);   // crosses the delay: the service tick revives, the restart runs, the guard ticks on
    CHECK(!recovery.lost() && recovery.stats().revives==1 && recovery.stats().recoveries>=1);
    CHECK(qual.reason()==A830QualVote && power.qualificationLatched() && recovery.qualificationSafeLow());   // the strict loss's latch, now named
    driveB(310,590);
    CHECK(!power.qualificationLatched() && !qual.reason() && qual.high());   // the full round trip: lost -> revived -> unlatched -> permit back
    driveB(120);CHECK(dcvs.level()==7);
}
/* gpu-hot-release (S44, 2026-12-16): the android GpuHot latch's fast release. The S43 100 C exits held the ladder at
 * GMU 1 for 35.9 / 38.0 s (the deep 60 C / 30 s dwell) and restarted it at the floor (3), losing ~518 / ~541
 * level-seconds per trip (REA-s43, the two logged bursts). The fitted first-order model (Ta=48.0 C, tau_c=3.0 s at
 * GMU 1, tau_h=4.7 s, full-load rise 62.0 C at GMU 14: 575 -> 100 C in ~7.8 s under full RAW) puts the die well
 * under 72 C within ~2.4 s of the exit, so the android GpuHot latch releases on the die under 72 C for 4 s and
 * restarts the ladder at 13, capping the post-release top there (relTop) until the filter confirms the cool for 3 s.
 * These cases pin the new timing on the android path; the non-android gpuhotRelease() above keeps the deep dwell,
 * BoardHot / Sensor / Vote / Expired keep their own dwells, and the hard exits stay raw. The fresh-board-round tick
 * below (as legacyLatchRelease's) lets the armed permit re-open on the release tick, as the logged runs did. */
static void tickFf(int deci,const piano_skin_temps *k) {
    gEnv.now+=100000000;raw=Sm8750TsensValidBit|uint32_t(deci);
    auto b=board(uint32_t(gEnv.now/100000000ull)+1);   // a fresh round every tick: entryRounds rebuilds within 2 ticks
    qual.tick(gEnv.now,gpu(),b,true,false,k);
}
static void driveFf(unsigned n,int deci,const piano_skin_temps *k) {
    for(unsigned i=0;i<n;++i) {tickFf(deci,k);gHw.busyTicks+=A830_XO_HZ/10;dcvs.noteSubmit();dcvs.serviceTick(gEnv.now);}
}
static void gpuHotReleaseFast() {
    const piano_skin_temps cool=skinOf(20000);
    // (1) the android exit at 100 C releases on 4 s under 72 C - 710 C is above the deep 60 C line, so the old dwell
    // could never release here - and restarts the ladder at 13 with the post-release top capped there
    bootFull();openB();driveF(240,740,&cool);
    CHECK(qual.thermal().step==14 && !qual.reason());
    tickFf(1000,&cool);
    CHECK(qual.reason()==A830QualGpuHot && power.qualificationLatched() && power.qualificationCap()==1 && qual.latchTrips()==1);
    CHECK(!recovery.pending() && !recovery.lost());
    driveFf(40,710,&cool);   // 3.9 s of cool: the dwell is not done, the latch holds
    CHECK(power.qualificationLatched() && qual.reason()==A830QualGpuHot && dcvs.ceiling()<=1);
    driveFf(1,710,&cool);    // 4.0 s: the release and the permit's re-open land on that tick
    CHECK(!power.qualificationLatched() && !qual.reason() && qual.high());
    CHECK(qual.thermal().step==13 && qual.thermal().relTop==13 && !qual.thermal().relTopCoolSince);
    CHECK(qual.thermal().coolSince==0 && qual.latchTrips()==1);
    driveFf(3,710,&cool);
    CHECK(dcvs.ceiling()==13 && qual.thermal().step==13);   // the published cap follows the restart step
    // (2) the post-release top holds at 13 until the filter has stayed at or below 90 C for 3 s, then the ladder climbs
    driveFf(27,740,&cool);   // T+4..T+30 after the release: the relTop dwell (started at T+1) is at 2.9 s, held
    CHECK(qual.thermal().step==13 && qual.thermal().relTop==13 && qual.thermal().relTopCoolSince);
    driveFf(1,740,&cool);    // T+31: the filter confirmed for 3.0 s: relTop lifts and the 2 s cool dwell is past: step 14
    CHECK(qual.thermal().step==14 && !qual.thermal().relTop && dcvs.level()==14 && !qual.reason());
    driveFf(4,740,&cool);
    CHECK(qual.thermal().step==14 && dcvs.level()==14);
    // (3) a hot dip inside the dwell restarts it and cannot shorten the 4 s: 710 for 3 s, one round at 800 (above the
    // release line, below the exit - no new fault: the incident is the same one), then the full 4 s again
    bootFull();openB();driveF(240,740,&cool);
    tickFf(1000,&cool);
    CHECK(qual.reason()==A830QualGpuHot && power.qualificationLatched() && qual.latchTrips()==1);
    driveFf(30,710,&cool);   // 2.9 s of the dwell
    tickFf(800,&cool);       // the dip: the dwell restarts
    CHECK(power.qualificationLatched() && qual.reason()==A830QualGpuHot && qual.latchTrips()==1);
    driveFf(39,710,&cool);   // 3.8 s after the restart: held
    CHECK(power.qualificationLatched() && qual.reason()==A830QualGpuHot);
    driveFf(2,710,&cool);    // 3.9 s held, 4.0 s: released at the restart step
    CHECK(!power.qualificationLatched() && !qual.reason() && qual.latchTrips()==1);
    CHECK(qual.thermal().step==13 && qual.thermal().relTop==13);
    // (4) a die that stays hot never releases: 10 s above the 72 C line (below the 100 C exit) keeps the latch, and no
    // second fault is counted (the incident is the same one)
    bootFull();openB();driveF(240,740,&cool);
    tickFf(1000,&cool);
    CHECK(qual.reason()==A830QualGpuHot && power.qualificationLatched() && qual.latchTrips()==1);
    driveFf(100,900,&cool);   // 10 s at 90 C: the dwell never starts (900 >= 720)
    CHECK(power.qualificationLatched() && qual.reason()==A830QualGpuHot && qual.latchTrips()==1);
    CHECK(!qual.high() && dcvs.ceiling()<=1);
    driveFf(40,715,&cool);   // under the line: the dwell runs from here, not from the exit - 3.9 s: held
    CHECK(power.qualificationLatched());
    driveFf(1,715,&cool);
    CHECK(!power.qualificationLatched() && !qual.reason() && qual.latchTrips()==1);   // 4.0 s of cool: released
}
/* gpu-hot-release (S44): the two S43 bursts closed-loop - the fitted first-order die model drives the real android
 * guard, and the guard's effective GMU level drives the model back. The logged runs (REA-s43): GB1 exits at raw 1004
 * from a 575 C cold start under full RAW, GB2 at raw 1027 from ~598; each holds the ladder at GMU 1 for 35.9 / 38.0 s
 * (the deep dwell), restarts at the floor, and climbs back over ~22 s - ~518 / ~541 level-seconds lost. The logged
 * post-exit regime is a light workload (die 494-660 C at GMU 1-3) with hot episodes whose raw peaks reach 957-977
 * without a second exit; the stress arm resumes the full RAW workload at the guard's ladder. Requirements per burst:
 * one exit, no second exit for the rest of the run, and fewer level-seconds than today. The model feeds the die mean
 * as raw (the logged raw is a max-of-peaks envelope that runs hotter); the logged runs' own margin (raw peak 977)
 * is the real-world bound, and the release assertions carry the fit's slack (the logged post-exit cooling, 1004 ->
 * ~580 in ~10 s, is slower than the single-pole tau_c=3.0 s). */
static void closedLoopS43() {
    static const double mhz[15]={0,160,222,342,403,464,535,607,665,734,812,900,967,1050,1100};
    const double ta=480.0,tauH=4.7,tauC=3.0,rise14=620.0;   // the fitted constants, stated in the brief
    auto evolve=[&](double &T,int lvl,double w) {
        const double r=mhz[lvl]/mhz[14],teq=ta+w*rise14*r*r;
        T+=(teq-T)*0.1/(teq>T?tauH:tauC);
    };
    struct Run {
        double T=0;int exitTick=-1,exitRaw=0,releaseAt=-1,exits=0;bool wasLatched=false,reTrip=false;
        double levelSec=0,stressSec=0,peak=0;
    };
    const piano_skin_temps cool=skinOf(20000);
    auto run=[&](double start,double limit,const char *name) {
        Run r;r.T=start;
        bootFull();qual.setSoftFloorLevel(3);   // the S43 build ran the default floor (its logged down-steps reach 11)
        openB();driveF(240,740,&cool);          // the ladder climbs to 14 before the burst, as the logged run had
        CHECK(qual.thermal().step==14 && !qual.reason());
        // phase 1: the full-RAW burst at GMU 14 from the logged cold start until the guard exits on the raw reading
        for(int i=0;i<200;++i) {
            evolve(r.T,14,1.0);
            const int deci=int(r.T+0.5);
            driveFf(1,deci,&cool);
            if(qual.reason()==A830QualGpuHot && power.qualificationLatched()) {
                r.exits=1;r.exitTick=i;r.exitRaw=deci;r.wasLatched=true;
                CHECK(deci>=1000 && deci<1050);   // the raw exit, not the halt
                break;
            }
            CHECK(!qual.reason());
        }
        CHECK(r.exitTick>=0);
        // phase 2: 120 s post-exit under the logged light workload: GMU 1 (w 0.4) under the latch, then the guard's
        // ladder level at w 0.55. Level-seconds count from the tick after the exit: top minus the effective level.
        for(int i=1;i<=1200;++i) {
            evolve(r.T,r.wasLatched?1:qual.thermal().step,r.wasLatched?0.4:0.55);
            const int deci=int(r.T+0.5);
            driveFf(1,deci,&cool);
            const bool hot=qual.reason()==A830QualGpuHot && power.qualificationLatched();
            if(hot && !r.wasLatched) {++r.exits;r.reTrip=true;break;}   // a second exit: must not happen
            r.levelSec+=(14-(hot?1:qual.thermal().step))*0.1;
            r.peak=r.peak>deci?r.peak:deci;
            if(!hot && r.releaseAt<0)r.releaseAt=i;
            r.wasLatched=hot;
        }
        CHECK(r.exits==1 && !r.reTrip);
        CHECK(r.releaseAt>0 && r.releaseAt*0.1<12.0);   // releaseAt counts phase-2 ticks: the fast release (the deep dwell held 30 s+)
        CHECK(r.levelSec<limit);
        // phase 3: the stress arm - the full RAW workload resumes at the guard's ladder for 60 s: the soft ladder
        // collapses toward the floor (filter >= 95 C steps down one level per 500 ms) and the die must not re-exit
        for(int i=0;i<600;++i) {
            evolve(r.T,qual.thermal().step,1.0);
            const int deci=int(r.T+0.5);
            driveFf(1,deci,&cool);
            const bool hot=qual.reason()==A830QualGpuHot && power.qualificationLatched();
            if(hot && !r.wasLatched) {r.reTrip=true;break;}
            r.wasLatched=hot;
            r.stressSec+=(14-(hot?1:qual.thermal().step))*0.1;
            r.peak=r.peak>deci?r.peak:deci;
        }
        CHECK(!r.reTrip && r.exits==1);
        std::printf("  S43 %s: exit@%.1fs raw=%d, release@%.1fs after exit, level-sec %.0f (today: %.0f), peak %.0f, stress level-sec %.0f\n",
                    name,(r.exitTick+1)*0.1,r.exitRaw,r.releaseAt*0.1,r.levelSec,limit,r.peak,r.stressSec);
    };
    run(575.0,518.0,"GB1");
    run(598.0,541.0,"GB2");
}
/* gpu-gmu13 (2026-12-16, REA-gmu14-android-ramp): the default no-band top is GMU 13 = 1050 MHz, Android's devfreq max on
 * this unit. (1) A cool climb still steps through every intermediate level (the daily gate's stepped curve) and settles at
 * 13, never 14, on every skin table. (2) Skin bands below 13 and the fault cap are unchanged. (3) Both S43 cool-die bursts
 * (575 / 598 deci start, full RAW) through the hot-exit model at the 13 top: no 100 C exit. */
static void gmu13DefaultTop() {
    const piano_skin_temps cool=skinOf(20000);
    bootFull();qual.setNoBandTop(13);   // the production default (bootFull pins it before the legacy cases raise it)
    openB();
    bool seen[15]={};
    for(int i=0;i<300;++i) {driveF(1,740,&cool);seen[dcvs.level()<15?dcvs.level():0]=true;}
    for(int l=4;l<=13;++l)CHECK(seen[l]);   // the stepped curve: every level from 389 to 1050 MHz
    // the ladder's own step still tops at the qualified top (14); the skin side caps the effective level at 13
    CHECK(!seen[14] && dcvs.level()==13 && dcvs.ceiling()==13 && qual.thermal().skinCap==13 && !qual.reason());
    CHECK(power.qualificationCap()==13);
    for(uint8_t t=1;t<=3;++t) {
        qual.thermal().skinTable=t;driveF(30,740,&cool);
        CHECK(qual.thermal().skinCap==13 && dcvs.level()==13);
    }
    qual.thermal().skinTable=0;
    piano_skin_temps k=skinOf(45000);driveF(3,740,&k);CHECK(qual.thermal().skinCap==9 && dcvs.level()==9);
    k=skinOf(20000);driveF(60,740,&k);CHECK(qual.thermal().skinCap==13 && dcvs.level()==13);
    driveF(3,740,nullptr);CHECK(qual.thermal().skinCap==9 && qual.thermal().cause==A830R3bThermal::CauseSkinUnknown);
    qual.setNoBandTop(15);CHECK(qual.noBandTop()==14);qual.setNoBandTop(0);CHECK(qual.noBandTop()==1);
    // (3) the S43 bursts closed-loop at the 13 top (the hot-exit model: Ta 48.0 C, tau_h 4.7 s, tau_c 3.0 s, rise 62.0 C at
    // 1100 MHz scaled by (MHz/1100)^2) - full RAW for 90 s from each logged cold start: no exit, the soft ladder holds it
    static const double mhz[15]={0,160,222,342,403,464,535,607,665,734,812,900,967,1050,1100};
    const double ta=480.0,tauH=4.7,tauC=3.0,rise14=620.0;
    for(const double start:{575.0,598.0}) {
        bootFull();qual.setNoBandTop(13);qual.setSoftFloorLevel(3);openB();driveF(240,740,&cool);
        CHECK(dcvs.level()==13 && !qual.reason());
        double T=start,peak=0;int exits=0;
        for(int i=0;i<900;++i) {
            const int lvl=dcvs.level();
            const double r=mhz[lvl]/mhz[14],teq=ta+1.0*rise14*r*r;
            T+=(teq-T)*0.1/(teq>T?tauH:tauC);
            const int deci=int(T+0.5);peak=peak>deci?peak:deci;
            driveFf(1,deci,&cool);
            if(qual.reason()==A830QualGpuHot) {++exits;break;}
        }
        std::printf("  gmu13 S43 burst from %.0f: peak %.0f deci, exits %d\n",start,peak,exits);
        CHECK(exits==0 && peak<1000);
    }
}
/* gpu-hot-release: the sensor exit keeps its own deep dwell on the android path too - no shortening for a sensor fault:
 * 30 s of healthy cool readings (under every hard exit), one invalid round restarts it, and the release restarts the
 * ladder at the floor (3) with no relTop cap (the fast release is the GpuHot reason's alone). */
static void gpuHotSensorRelease() {
    const piano_skin_temps cool=skinOf(20000);
    bootFull();openB();driveF(50,740,&cool);
    CHECK(qual.thermal().step>=4 && !qual.reason());   // the ladder is climbing when the sensor incident lands
    qual.fault(A830QualSensor,gEnv.now);
    CHECK(qual.reason()==A830QualSensor && power.qualificationLatched() && qual.latchTrips()==1);
    CHECK(!recovery.pending() && !recovery.lost());
    driveFf(299,710,&cool);   // 29.8 s of valid cool readings under 72 C: the GPU's 4 s line does not apply
    CHECK(power.qualificationLatched() && qual.reason()==A830QualSensor && dcvs.ceiling()<=1);
    raw=Sm8750TsensValidBit|710;auto bad=gpu();bad.valid=254;   // one invalid round: the dwell restarts
    gEnv.now+=100000000;
    qual.tick(gEnv.now,bad,board(uint32_t(gEnv.now/100000000ull)+1),true,false,&cool);
    CHECK(power.qualificationLatched() && qual.reason()==A830QualSensor && qual.latchTrips()==1);
    driveFf(299,710,&cool);
    CHECK(power.qualificationLatched() && qual.reason()==A830QualSensor);   // 29.8 s after the invalid round: held
    driveFf(2,710,&cool);    // 29.9 s held, 30.0 s: released
    CHECK(!power.qualificationLatched() && !qual.reason() && qual.latchTrips()==1 && qual.high());
    CHECK(qual.thermal().step==3 && !qual.thermal().relTop);   // the sensor release restarts at the floor, no cap
}
/* gpu-lease-resume (2026-11-30 c14-sleep-latch): a system sleep must not trip the qualification's one-way latch. The 250 ms
 * guard lease measures guard-thread liveness while the system RUNS: the GPU resume refreshes the heartbeat and the guard lease
 * before the gate opens (so no DCVS/wake/HFI path judges them stale), the permit window extends by the suspended duration, the
 * thermal rounds' timestamps shift, and a guard that stalls beyond the lease AFTER the wake still faults. */
#ifdef ADRENO830_MACOS
static void leaseAcrossSuspend() {
    A830PowerState::SuspendInfo info{};uint32_t wakeUs=0;
    // (1) permit open -> ticks -> suspend 30 s with no ticks -> resume -> a DCVS checkLease right after the resume: no fault, permit high
    bootB();openB();driveB(10);
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    const uint64_t shutAt=gEnv.now;
    CHECK(power.suspend(1000000,&info)==kIOReturnSuccess && info.alreadyAsleep==false);
    gEnv.now+=30000000000ull;   // 30 s asleep: the guard cannot tick
    CHECK(power.resume(false,&wakeUs)==kIOReturnSuccess);   // the gate open (piano-gpu-suspend-wake=0): the clock did not move
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    CHECK(qual.resumeRefreshes()==1 && qual.lastResumeAsleepNs()==gEnv.now-shutAt);
    lease(nullptr,gEnv.now);   // the DCVS service's checkLease, first thing after the resume
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    uint8_t l=7,bus=6;power.limitQualification(l,bus);   // a capped vote on the republished lease cannot latch either
    CHECK(!qual.reason() && !power.qualificationLatched() && l<=7);
    // (2) after the resume, a stall beyond the lease still faults Sensor as before - through checkLease and through a tick
    gEnv.now+=251000000;
    qual.checkLease(gEnv.now);
    CHECK(qual.reason()==A830QualSensor && !qual.high() && power.qualificationLatched());
    bootB();openB();driveB(10);
    CHECK(power.suspend(1000000,&info)==kIOReturnSuccess);
    gEnv.now+=30000000000ull;
    CHECK(power.resume(true,&wakeUs)==kIOReturnSuccess);
    gEnv.now+=251000000;tickB();
    CHECK(qual.reason()==A830QualSensor && !qual.high() && power.qualificationLatched());
    // (3) after the resume an invalid sensor faults at once
    bootB();openB();driveB(10);
    CHECK(power.suspend(1000000,&info)==kIOReturnSuccess);
    gEnv.now+=30000000000ull;
    CHECK(power.resume(true,&wakeUs)==kIOReturnSuccess);
    CHECK(!qual.reason());
    auto bad=gpu();bad.valid=254;
    qual.tick(gEnv.now+100000000,bad,board(4),true);   // within the lease of the refreshed heartbeat: the invalid sensor exits
    CHECK(qual.reason()==A830QualSensor && !qual.high() && power.qualificationLatched());
    // (4) a 625 s residency window: suspend time does not count toward expiry, run time does
    bootB(true);openB();
    const uint64_t opened=qual.openedAt();
    driveB(3000);   // 300 s of run time under the open permit
    CHECK(qual.high() && !qual.reason());
    const uint64_t shut2=gEnv.now;
    CHECK(power.suspend(1000000,&info)==kIOReturnSuccess);
    gEnv.now+=1800000000000ull;   // 30 min asleep: without the refresh this alone would fault the window
    CHECK(power.resume(false,&wakeUs)==kIOReturnSuccess);   // gate open, the clock did not move: exact arithmetic below
    CHECK(qual.high() && !qual.reason());
    CHECK(qual.openedAt()==opened+(gEnv.now-shut2));   // the window extended by exactly the gate's shut duration
    CHECK(qual.resumeRefreshes()==1);
    driveB(10);CHECK(qual.high() && !qual.reason());   // only ~300 s of RUN time used of the 625 s
    while(gEnv.now-qual.openedAt()<625000000000ull)driveB();
    CHECK(qual.reason()==A830QualExpired && !qual.high() && power.qualificationLatched());   // run time expires it as before
}
/* LEASE-FIX2 (2026-11-30 c16t2): the daily line has no GPU suspend gate (piano-gpu-suspend absent), so fix 1's GPU resume refresh
 * never ran and the first post-wake checkLease read the stale heartbeat as a dead guard (qual607 7 -> 1035, frametime 19.66 Hz).
 * PianoA830 now joins the power tree whatever piano-gpu-suspend says: setPowerState(kOff) marks the system sleep (systemSleep),
 * setPowerState(kOn) refreshes the guard (systemWake, the resumeAfter hook) before the marker clears. The marker covers staleness,
 * expiry and the capped vote's lease exactly like a shut gate; with the gate too, the gate's own refresh consumes the sleep. */
static void leaseAcrossSystemSleep() {
    A830PowerState::SuspendInfo info{};uint32_t wakeUs=0;
    // (1) the daily case, no gate: permit open -> mark -> 30 s no ticks -> a DCVS checkLease and a tick BEFORE the wake: no fault;
    // the wake refreshes (one refresh, the marker's full duration), and everything after it sees a fresh heartbeat
    bootB();openB();driveB(10);
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    const uint64_t sleptAt=gEnv.now;
    power.systemSleep();   // the board's kOff (PianoA830::setPowerState, before anything else)
    gEnv.now+=30000000000ull;
    lease(nullptr,gEnv.now);   // the DCVS service's checkLease, thawed before the board's kOn ran
    tickB();                   // the guard tick, same window: waits at its raw exit
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    power.systemWake();        // the board's kOn: the refresh first, then the marker clears
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    CHECK(qual.resumeRefreshes()==1 && qual.lastResumeAsleepNs()==gEnv.now-sleptAt);
    lease(nullptr,gEnv.now);   // the first check after the refresh
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    uint8_t l=7,bus=6;power.limitQualification(l,bus);   // a capped vote against the republished lease cannot latch either
    CHECK(!qual.reason() && !power.qualificationLatched() && l<=7);
    // (2) the race window: checks at increasing now between the mark and the wake all decline; after the wake a stall beyond the
    // lease of RUN time still faults Sensor - the latch stays real
    bootB();openB();driveB(10);
    power.systemSleep();
    gEnv.now+=30000000000ull;
    qual.checkLease(gEnv.now);qual.checkLease(gEnv.now+250000000);qual.checkLease(gEnv.now+2500000000ull);
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    power.systemWake();
    CHECK(qual.high() && !qual.reason() && qual.resumeRefreshes()==1);
    gEnv.now+=251000000;
    qual.checkLease(gEnv.now);
    CHECK(qual.reason()==A830QualSensor && !qual.high() && power.qualificationLatched());
    // (3) a 625 s residency window: 30 min asleep does not count toward expiry (extended by exactly the asleep duration), run time does
    bootB(true);openB();
    const uint64_t opened=qual.openedAt();
    driveB(3000);   // 300 s of run time under the open permit
    CHECK(qual.high() && !qual.reason());
    const uint64_t slept2=gEnv.now;
    power.systemSleep();
    gEnv.now+=1800000000000ull;
    power.systemWake();
    CHECK(qual.high() && !qual.reason());
    CHECK(qual.openedAt()==opened+(gEnv.now-slept2));   // the window extended by exactly the asleep duration
    CHECK(qual.resumeRefreshes()==1);
    driveB(10);
    CHECK(qual.high() && !qual.reason());
    while(gEnv.now-qual.openedAt()<625000000000ull)driveB();
    CHECK(qual.reason()==A830QualExpired && !qual.high() && power.qualificationLatched());
    // (4) gate coexistence (the l2s2 line): the board marks at kOff before the gate shuts, the gate's own refresh (resume()) consumes
    // the sleep, the marker adds nothing: one refresh per sleep, one "qual: resume after" line, the marker still covers the wake route
    bootB(true);openB();
    const uint64_t opened3=qual.openedAt();
    driveB(3000);CHECK(qual.high() && !qual.reason());
    power.systemSleep();   // PianoA830's kOff, before suspendGpu() runs
    const uint64_t shut3=gEnv.now;
    CHECK(power.suspend(1000000,&info)==kIOReturnSuccess);   // the gate shuts a moment later
    gEnv.now+=1800000000000ull;   // 30 min asleep
    CHECK(power.resume(false,&wakeUs)==kIOReturnSuccess);   // the gate's refresh, before the gate opens
    CHECK(qual.resumeRefreshes()==1 && qual.lastResumeAsleepNs()==gEnv.now-shut3);   // the gate's window, exactly once
    CHECK(power.systemSleeping());   // the marker still set: the wake route's checks between the gate open and the board's kOn decline
    lease(nullptr,gEnv.now);
    CHECK(qual.high() && !qual.reason());
    power.systemWake();              // the board's kOn: the marker clears; its pass heals nothing (the gate consumed the sleep)
    CHECK(!power.systemSleeping());
    CHECK(qual.resumeRefreshes()==1);   // one refresh per sleep, one "qual: resume after" line
    CHECK(qual.openedAt()==opened3+(gEnv.now-shut3));
    lease(nullptr,gEnv.now);
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    // (5) gpu-lease3 (private evidence notes): the tablet sequence. PianoThermal parks across the sleep, so its
    // board record is still the pre-sleep round at the guard's first post-wake tick (valid=0, the age counting the sleep,
    // 32417 ms observed on c17t-2315, which latched Sensor on exactly that). With the grace: no latch, the permit stays high,
    // the ceiling is the reversible published cap (1), and PianoThermal's first fresh round hands the verdict back to the contract.
    bootB();openB();driveB(10);
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    power.systemSleep();
    gEnv.now+=30000000000ull;
    power.systemWake();
    CHECK(qual.resumeRefreshes()==1 && qual.lastResumeAsleepNs()==30000000000ull);
    auto stale=board(uint32_t(gEnv.now/5000000000ull)+1);
    stale.valid=0;stale.age_ms[0]=stale.age_ms[1]=32417;   // the pre-sleep round, the age clock never stopped
    tickB(740,100000000,stale);                            // the guard's first post-wake tick (+13 ms on the tablet)
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    CHECK(!qual.thermal().healthy && power.qualificationCap()==1);   // the published cap's reversible drop, not the latch's
    tickB(740,100000000,stale);
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    tickB();   // PianoThermal's first fresh post-wake round
    CHECK(qual.thermal().healthy && qual.high() && !qual.reason() && !power.qualificationLatched());
    // (6) gpu-lease3: the bound stays real. The same wake with a board record that never goes fresh: the grace suppresses only
    // the Sensor fault inside 15 s, and the tick past the bound latches exactly as before (reason 4, sticky).
    bootB();openB();driveB(10);
    power.systemSleep();
    gEnv.now+=30000000000ull;
    power.systemWake();
    auto dead=board(uint32_t(gEnv.now/5000000000ull)+1);
    dead.valid=0;dead.age_ms[0]=dead.age_ms[1]=32417;
    for(unsigned i=0;i<149;++i) {gEnv.now+=100000000;qual.tick(gEnv.now,gpu(),dead,true);}   // ticks to 14.9 s after the wake, inside the bound
    CHECK(qual.high() && !qual.reason() && !power.qualificationLatched());
    gEnv.now+=100000000;qual.tick(gEnv.now,gpu(),dead,true);   // the bound expired: the dead poller latches
    CHECK(qual.reason()==A830QualSensor && !qual.high() && power.qualificationLatched());
}
#endif   /* ADRENO830_MACOS */
#ifndef A830_R3B_ENTRY
#define A830_R3B_ENTRY main
#endif
int A830_R3B_ENTRY() {
    bootB();openB();qual.thermal().legacyBoardFreshness=true;
    auto slow=board(10);slow.period_ms=10000;
    tickB(450,100000000,slow);
    CHECK(qual.reason()==A830QualSensor && !power.qualificationBlocked());
    pureBoundaries();topLevels();androidProfile();dockedProfile();envelopeProfile();softLadderIgnoresTransientRawSpikeAndConverges();bindNames();stepsAndBoard();failuresB();gpuhotRelease();gpuHotReleaseFast();gpuHotSensorRelease();closedLoopS43();gmu13DefaultTop();residencyBudget();
#ifdef ADRENO830_MACOS
    leaseAcrossSuspend();
    leaseAcrossSystemSleep();
#endif
    std::printf("PASS: R3b real policy/DCVS/power/recovery boundaries, thermal/board dwell, stale250/251, strict off/low M9/late ACK, independent105 halt, external/boost/wake/park, lease across suspend and across the board's sleep marker, the post-wake board grace and its 15 s bound, gpu-nolatch: every latch reason's cool-down release (the legacy 30 s deep dwell: re-latch, dwell restarts, the limits line), the lost GPU's revive and the fullopp soft ladder entering on the filtered value (a transient raw spike ignored, exact convergence at 95.0 / 90.0 C, the raw hard exits), gpu-hot-release: the android GpuHot latch's fast release (under 72 C for 4 s, restart 13, the relTop hold until the filter confirms the cool for 3 s, a hot dip restarting the dwell, a stays-hot die never releasing, the sensor exit keeping its 30 s deep dwell and the floor restart) and both S43 bursts closed-loop through the fitted die model (one exit each, no re-trip even with the full RAW workload resuming, level-seconds below today's) (%u checks)\n",gChecks);
    return 0;
}
