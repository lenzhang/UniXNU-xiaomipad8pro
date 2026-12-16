/* SPDX-License-Identifier: MIT
 * Copyright (c) 2026 Leo Zhang
 * Bounded engineering qualification only. Board NTCs are not a calibrated skin bound.
 * One 100 ms guard owns this state; consumers receive only the atomic packed snapshot.
 */
#ifndef A830_R3B_THERMAL_H
#define A830_R3B_THERMAL_H
#include "Sm8750Tsens.h"
#include "../../include/PianoBoardTemps.h"
struct A830R3bThermal {
    static constexpr uint64_t Lease=250000000,Period=100000000;
    /* gpu-hot-release (S44, 2026-12-16): after a GpuHot release on the android ladder the up-steps are capped at relTop
     * (the trip level minus one) until the filtered die has stayed at or below coolDeci for this long, so a workload that
     * resumes hot cannot pull the clock back to the trip level before the filter confirms the die is no longer rising. */
    static constexpr uint64_t RelTopHoldNs=3000000000ull;
    /* gpu/daily4: the ladder's top GMU level, the qualified ceiling (7 = 607 MHz; 8 = 660, 9 = 734 on the 660/734 step;
     * gpu/fullopp1: up to 14 = 1100 MHz). */
    uint8_t top=7;
    uint8_t step=3,entryRounds=0,releaseRounds=0,minValid=255;
    /* gpu-hot-release: the post-release up-step cap (0 = none) and the start of its cool-filter dwell. */
    uint8_t relTop=0;
    uint64_t relTopCoolSince=0;
    /* gpu-soft-floor (2026-12-15, the kernel lane's GB 7.1 second-half clock ladder): the android path's soft-ladder down-step stops
     * here. Default 3, the old floor (2026-12-16, session14 on pad2: stop 13 cost GB RAW -30 % twice, Fluid -6 %); 13 = 1050 MHz,
     * Android's held level, is the opt-in. machdep.piano_gpu_soft_floor_level sets it (1..14):
     * a step <= top < stop means no soft down-steps at all, the caps still come from skinCap/boardCap/hard (the exits are raw). */
    uint8_t stopLevel=3;
    uint8_t noBandTop=14;
    bool diePassive=false;
    bool externalPower=false;
    bool boardCap=false,ready=false,healthy=false,halt=false;
    bool gpuUsable=false,boardUsable=false,leaseOk=false;   /* gpu-thermal-latch: healthy's three inputs of the last round */
    int32_t raw=0,filter16=0,peakFilter16=0,trendRef=0,peaks[8]={};
    int8_t trend=0;
    uint32_t lastRound=0,reads=0,downs=0,ups=0,events=0;
    uint64_t sequence=0;
    uint64_t samples[2]={},last=0,freshAt=0,downAt=0,coolSince=0,trendAt=0,maxGap=0;
    bool filterValid=false;
    // Stock Android tj_cfg uses raw gpuss-0..7 at 95 C with 5 C hysteresis.
    // A raw 125 C trip is the software backstop while hardware reset arming is unknown.
    bool android=false;
    int32_t softDeci=800,coolDeci=750,hardDeci=850,haltDeci=1050;
    static constexpr uint8_t Skin25Level=13,Skin45Level=9;
    static constexpr int32_t Skin25On=25000,Skin25Off=23000,Skin45On=45000,Skin45Off=42000,XoOn=78000,XoOff=70000;
    static constexpr int32_t XoHard=90000;
    enum Cause : uint8_t {CauseNone,CauseLadder,CauseSkin25,CauseSkin45,CauseXo,CauseSkinUnknown,CauseHard,CauseSkinBand};
    // Legacy comfort tables and the default enclosure profile use the same XO limits.
    struct SkinBand {int32_t on,off;uint8_t level;};
    static constexpr unsigned DockedBands=7;
    static constexpr SkinBand Docked[DockedBands]={{35000,33000,13},{45000,43000,12},{47000,45000,11},{49000,47000,10},
                                                  {51000,49000,9},{53000,51000,7},{55000,53000,6}};
    /* The handheld envelope (skin table 2; the owner's 12-05 skin rule, 12-08): its own lower thresholds for a held pad. No cap under 44 C, then the docked rows' levels (13 / 11 / 9 / 7 / 3); each band clears 2 C under its
     * trigger. The 734 MHz ceiling (EnvelopeCeilingMilli) sits at 48 C; the skin fault, XO, the die ladder and the exits are the same in
     * every table. The battery lane (the pack ladder, BatteryGuard, the charge steps) is independent of this table and unchanged.
     * Under PianoThermal's envelope policy the guard does not use this table unless root asks for it (selectTable). */
    static constexpr unsigned EnvelopeBands=5;
    static constexpr SkinBand Envelope[EnvelopeBands]={{44000,42000,13},{46000,44000,11},{48000,46000,9},{51000,49000,7},{54000,52000,3}};
    // On battery the first two enclosure rungs move up 1 C and the hot
    // rungs keep their limits. With confirmed external power all rows move up 3 C.
    using EnvelopeRows=SkinBand[EnvelopeBands];
    static constexpr EnvelopeRows DockedEnvelope={{47000,45000,13},{49000,47000,11},{50000,48000,9},{53000,51000,7},{56000,54000,3}};
    static constexpr EnvelopeRows DockedAcEnvelope={{49000,47000,13},{51000,49000,11},{53000,51000,9},{56000,54000,7},{59000,57000,3}};
    const EnvelopeRows &dockedRows() const {return externalPower?DockedAcEnvelope:DockedEnvelope;}
    static constexpr uint8_t EnvelopeCeilingLevel=9,EnvelopeFaultLevel=9;
    static constexpr int32_t EnvelopeCeilingMilli=48000;   /* the trigger of the row whose level is the ceiling */
    uint8_t skinTable=0,band=0,envBand=0,dockedBand=0;
    uint8_t previousBand=0; // outstanding rungs of the departing envelope, can only cool
    bool envelopePolicy=false;
    bool dockedProfile=false;
    /* overrideMode is machdep.piano_gpu_skin_profile: 0 (automatic) and 2 select the docked envelope (table 3); 1, root's test
     * override, the handheld one (table 2). The keyboard cover is not read for this choice. */
    void selectTable(const piano_skin_temps *skin,uint32_t boardTable,uint32_t overrideMode=0,bool onAc=false) {
        externalPower=onAc;
        if(skin && skin->version==PIANO_SKIN_TEMPS_VERSION)envelopePolicy=skin->skin_policy==1;
        dockedProfile=overrideMode!=1;
        const uint8_t next=envelopePolicy?(dockedProfile?3:2):(boardTable==1?1:0);
        if(next!=skinTable) {
            previousBand=next>=2 && skinTable>=2?activeBand():0;
            skinTable=next;
        }
    }
    const char *tableName() const {
        return skinTable==3?"docked-envelope":skinTable==2?"envelope":skinTable==1?"docked":"android";
    }
    uint8_t activeBand() const {return skinTable==3?dockedBand:skinTable==2?envBand:band;}
    const SkinBand *previousRows() const {return skinTable==3?Envelope:dockedRows();}
    uint8_t bandLevel() const {
        const SkinBand *rows=skinTable==3?dockedRows():skinTable==2?Envelope:Docked;
        const uint8_t index=activeBand();
        const uint8_t cap=index?rows[index-1].level:noBandTop;
        return previousBand && previousRows()[previousBand-1].level<cap?previousRows()[previousBand-1].level:cap;
    }
    template<unsigned N>
    void walk(const SkinBand (&rows)[N],uint8_t &index,bool canRelease=true) const {
        while(index<N && skinMilli>=rows[index].on)++index;
        while(canRelease && index && skinMilli<rows[index-1].off)--index;
    }
    bool skinValid=false,skin25=false,skin45=false,xoHot=false,xoHard=false;
    int32_t skinMilli=0,xoMilli=0;
    uint8_t skinCap=14,cause=CauseNone;
    uint32_t skinChanges=0;
    // Published once after each complete guard round: cap, raw, filtered, validity and board hold.
    uint64_t snapshot=0;
    /* gpu/fullopp1: the skin side of the same round (deci-C of the virtual sensor | cause << 16 | valid << 24 | skinCap << 32). */
    uint64_t skinSnapshot=0;
    uint64_t published() const {return __atomic_load_n(&snapshot,__ATOMIC_ACQUIRE);}
    uint64_t publishedSkin() const {return __atomic_load_n(&skinSnapshot,__ATOMIC_ACQUIRE);}
    void useAndroid() {android=true;softDeci=950;coolDeci=900;hardDeci=haltDeci=1250;}
    /* The skin inputs of one round (android only); an absent or stale virtual reading is unknown, never cool. */
    void skinTick(const piano_skin_temps *skin) {
        const bool running=skin && skin->version==PIANO_SKIN_TEMPS_VERSION && skin->state==PIANO_BOARD_TEMPS_RUNNING;
        constexpr uint32_t required=(1u<<PIANO_SKIN_BATTERY)|(1u<<PIANO_SKIN_QUIET)|(1u<<PIANO_SKIN_WIFI)|(1u<<PIANO_SKIN_MSM);
        constexpr uint32_t allInputs=required|(1u<<PIANO_SKIN_CHARGER);
        const uint32_t valid=running?skin->valid&~skin->disabled:0;
        const bool virtualValid=running && skin->virtual_valid && skin->virtual_milli_c>=-40000 && skin->virtual_milli_c<=125000 &&
            (skin->virtual_used==required || skin->virtual_used==allInputs) && (valid&skin->virtual_used)==skin->virtual_used;
        const bool xoValid=(valid&(1u<<PIANO_SKIN_XO)) &&
            skin->milli_c[PIANO_SKIN_XO]>=-40000 && skin->milli_c[PIANO_SKIN_XO]<=125000;
        skinValid=virtualValid && xoValid;
        if(virtualValid) {
            skinMilli=skin->virtual_milli_c;
            if(skinMilli>=Skin25On)skin25=true;else if(skinMilli<Skin25Off)skin25=false;
            if(skinMilli>=Skin45On)skin45=true;else if(skinMilli<Skin45Off)skin45=false;
            walk(Docked,band);
            walk(Envelope,envBand,xoValid);
            walk(dockedRows(),dockedBand,xoValid);
            // A departing envelope can only release with valid skin and XO.
            if(xoValid)while(previousBand && skinMilli<previousRows()[previousBand-1].off)--previousBand;
        }
        if(xoValid) {
            xoMilli=skin->milli_c[PIANO_SKIN_XO];
            if(xoMilli>=XoOn)xoHot=true;else if(xoMilli<XoOff)xoHot=false;
            xoHard=xoMilli>=XoHard;
        }
        const uint8_t before=skinCap;
        if(skinTable>=1) {   /* the docked table or the envelope: the band's level, XO on top */
            skinCap=bandLevel();
            if(xoHot && skinCap>Skin45Level)skinCap=Skin45Level;
        } else skinCap=skin45 || xoHot?Skin45Level:skin25?(Skin25Level<noBandTop?Skin25Level:noBandTop):noBandTop;
        // Each valid input can tighten the cap. Release requires both inputs.
        if(!skinValid) {
            const uint8_t fault=skinTable==2?EnvelopeFaultLevel:Skin45Level;
            if(skinCap>fault)skinCap=fault;
            if(skinCap>before)skinCap=before;
        }
        if(skinCap!=before) {++skinChanges;events|=16;}
    }
    bool legacyBoardFreshness=false; // sampled by the guard once per tick
    bool observeBoard(uint64_t now,const piano_gpu_temps &b,bool ok,bool &fresh,bool legacyGuard=false) {
        const bool extended=b.version==PIANO_GPU_TEMPS_VERSION;
        const bool transition=extended && !legacyBoardFreshness && b.transition_period_ms && b.transition_period_ms>=b.period_ms;
        const bool periodOk=legacyBoardFreshness?b.period_ms==5000:b.period_ms!=0;
        const uint64_t twoPeriods=uint64_t(transition?b.transition_period_ms:b.period_ms)*2;
        const uint64_t ageLimit=twoPeriods+(transition?PIANO_GPU_TEMPS_TRANSITION_MARGIN_MS:0);
        const bool board=ok && (extended || b.version==PIANO_GPU_TEMPS_VERSION_1) && b.state==PIANO_BOARD_TEMPS_RUNNING &&
            b.valid==3 && !b.disabled && periodOk && b.age_ms[0]<=ageLimit && b.age_ms[1]<=ageLimit &&
            b.sample_us[0] && b.sample_us[1] && b.milli_c[0]>=-40000 && b.milli_c[0]<=125000 &&
            b.milli_c[1]>=-40000 && b.milli_c[1]<=125000;
        fresh=board && b.rounds!=lastRound && b.sample_us[0]>samples[0] && b.sample_us[1]>samples[1];
        if(fresh) {lastRound=b.rounds;samples[0]=b.sample_us[0];samples[1]=b.sample_us[1];freshAt=now;}
        if(legacyBoardFreshness && legacyGuard)return board;
        // A change in the wait can extend the window, and only a new sample can renew it.
        const uint64_t window=twoPeriods*1000000ull+(legacyBoardFreshness?0:Period);
        return board && freshAt && now>=freshAt && now-freshAt<=window;
    }
    void tick(uint64_t now,const Sm8750TsensSample &g,const piano_gpu_temps &b,bool ok,bool running,
              const piano_skin_temps *skin=nullptr) {
        events=0;halt=false;
        const uint64_t gap=last && now>=last?now-last:0;
        if(gap>maxGap)maxGap=gap;
        const int32_t previousRaw=raw;
        bool gpu=Sm8750TsensZonesUsable(&g)!=0;raw=-400;   // gpu-thermal-latch: excluded zones are "no data"
        for(unsigned i=0;i<8;++i) {
            if(g.deci[i]<-400 || g.deci[i]>1250)gpu=false;
            if(g.valid&(1u<<i)) {
                if(g.deci[i]>raw)raw=g.deci[i];
                if(g.deci[i]>=haltDeci)halt=true; // independent of filter, board API and recovery/HFI
            }
            if(!reads || g.deci[i]>peaks[i])peaks[i]=g.deci[i];
        }
        minValid&=g.valid;++reads;++sequence;
        bool fresh;
        const bool boardLive=observeBoard(now,b,ok,fresh);
        healthy=gpu && boardLive && (!last || (now>=last && gap<=Lease));
        gpuUsable=gpu;boardUsable=boardLive;leaseOk=!last || (now>=last && gap<=Lease);   // gpu-thermal-latch: why !healthy
        if(android)skinTick(skin);
        const bool entry=android?healthy && raw<softDeci && !xoHard:
                                 healthy && raw<800 && b.milli_c[0]<62000 && b.milli_c[1]<37000;
        if(!entry)entryRounds=0;
        else if(fresh && entryRounds<2)++entryRounds;
        ready=entry && entryRounds>=2;
        if(!android && boardLive && (b.milli_c[0]>=62000 || b.milli_c[1]>=37000)) {
            if(!boardCap)events|=4;
            boardCap=true;releaseRounds=0;
        }
        if(boardCap) {
            if(!healthy || b.milli_c[0]>60000 || b.milli_c[1]>35000)releaseRounds=0;
            else if(fresh && ++releaseRounds>=2) {boardCap=false;releaseRounds=0;events|=8;}
        }
        if(gpu && (!last || now-last>=Period)) {
            if(!filterValid) {filter16=raw*16;filterValid=true;trendRef=filter16;trendAt=now;}
            /* gpu-soft-ladder (2026-12-15, GB 7.1 Metal clock residency): the quarter-step rounds toward its target. The truncating
             * update froze 3/16 deci-C short of a sustained reading (15197 under 950*16 at 95.0 C, 14403 over 900*16 at 90.0 C), so
             * a steady 95.0 C never reached the ladder's line and a steady 90.0 C never released it. */
            else {const int32_t err=raw*16-filter16;filter16+=err>0?(err+3)/4:(err-3)/4;}
            if(now-trendAt>=500000000) {
                const int32_t delta=filter16-trendRef;
                trend=delta>32?1:delta<-32?-1:0;trendAt=now;trendRef=filter16;
            }
        }
        if(reads==1 || filter16>peakFilter16)peakFilter16=filter16;
        uint8_t effTop=top;
        if(relTop && relTop<top) {
            if(raw<=coolDeci) {
                if(!relTopCoolSince)relTopCoolSince=now;
                if(now-relTopCoolSince>=RelTopHoldNs) {relTop=0;relTopCoolSince=0;}
            } else relTopCoolSince=0;
            if(relTop)effTop=relTop;
        }
        if(android) {
            // Every gpuss zone has the same trip and hysteresis. The hottest usable
            // raw zone sets the shared GPU cap; the EMA is kept for telemetry.
            if(!running || !healthy || !skinValid || raw>coolDeci)coolSince=0;
            if(running && healthy) {
                const bool cooled=diePassive && raw<coolDeci && skinValid;
                if(cooled)diePassive=false;
                const bool entered=!diePassive && raw>=softDeci;
                diePassive|=entered;
                if(cooled && step<effTop) {
                    step=effTop;++ups;events|=1;
                } else if(!diePassive) {
                    // Initial admission and recovery from a sensor/board fault
                    // keep the existing staged ramp.
                    if(skinValid && raw<=coolDeci) {
                        if(!coolSince)coolSince=now;
                        else if(now-coolSince>=2000000000ull && step<effTop) {
                            ++step;++ups;events|=1;coolSince=now;
                        }
                    }
                } else if(entered || raw>previousRaw) {
                    if(step>stopLevel) {--step;++downs;events|=2;}
                } else if(skinValid && raw<previousRaw && step+1<effTop) {
                    ++step;++ups;events|=1;
                }
            }
        } else {
            if(!running || !healthy || boardCap || raw>=softDeci || filter16>coolDeci*16)coolSince=0;
            else if(!coolSince)coolSince=now;
            else if(now-coolSince>=2000000000ull && step<effTop) {++step;++ups;events|=1;coolSince=now;}
            const bool softHot=raw>=softDeci || filter16>=softDeci*16;
            if(running && healthy && softHot && (!downAt || now-downAt>=500000000)) {
                if(step>3) {--step;++downs;events|=2;}
                downAt=now;
            }
        }
        const bool hard=!healthy || raw>=hardDeci || (android?xoHard:boardLive && (b.milli_c[0]>=65000 || b.milli_c[1]>=40000));
        uint8_t cap=hard?1:boardCap?3:step;
        if(android && !hard && skinCap<cap)cap=skinCap;
        cause=hard?CauseHard:!android?(boardCap?CauseLadder:step<top?CauseLadder:CauseNone):
              skinCap<step && skinCap<top?(!skinValid?CauseSkinUnknown:skinTable>=1?(xoHot && skinCap==Skin45Level &&
                  bandLevel()>=Skin45Level?CauseXo:CauseSkinBand):
                  skin45?CauseSkin45:xoHot?CauseXo:CauseSkin25):
              step<top?CauseLadder:CauseNone;
        __atomic_store_n(&snapshot,uint64_t(cap)|uint64_t(uint16_t(raw))<<8|
            uint64_t(uint16_t(filter16/16))<<24|uint64_t(healthy)<<40|uint64_t(boardCap)<<41,__ATOMIC_RELEASE);
        __atomic_store_n(&skinSnapshot,uint64_t(uint16_t(int16_t(skinMilli/100)))|uint64_t(cause)<<16|uint64_t(skinValid)<<24|
            uint64_t(skinCap)<<32,__ATOMIC_RELEASE);
        last=now;
    }
    void resetPeaks() {reads=0;minValid=255;maxGap=0;}
    /* gpu-lease-resume (2026-11-30 c14-sleep-latch): a system sleep must not read as a stalled guard. Called by
     * A830Qualification::resumeAfter at GPU resume: this clock's own timestamps that predate the suspend advance by the
     * suspended duration, so every gap this struct measures (the tick gap, board liveness, the cooling dwell, the trend and
     * down windows) keeps measuring run time across the sleep. Timestamps taken after the suspend (a tick in the wake race)
     * are left where they are. */
    void resumeAfter(uint64_t now,uint64_t asleepNs) {
        if(!asleepNs)return;
        const uint64_t at=now-asleepNs;
        uint64_t *const stamps[]={&last,&freshAt,&downAt,&coolSince,&relTopCoolSince,&trendAt};
        for(uint64_t *s:stamps)if(*s && *s<=at)*s+=asleepNs;   // at itself: the whole gap since it is the sleep
    }
};
#endif
