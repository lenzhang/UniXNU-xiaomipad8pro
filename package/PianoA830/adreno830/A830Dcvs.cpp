/* SPDX-License-Identifier: MIT */
#include "A830Dcvs.h"
#include "A830Idle.h"
#include "A830Profile.h"
#include "A830Regs.h"
#include "Adreno830Status.h"
#ifdef ADRENO830_MACOS
#include "../../include/PianoGpuDisplayActivity.h"
#endif

extern "C" {
/* PaganiInput's touch frame counter. A weak zero definition here keeps the archive linkable without the input driver
 * (the statically linked kernel refuses undefined weak references); PaganiInput's own weak definition coalesces with it
 * into one word. */
__attribute__((weak)) volatile uint32_t pagani_input_touch_events;
/* The display's power as PaganiPanel publishes it from the display's power callback (bit 0: off; the count of changes above
 * it), read by the screen rule of A830PowerState (pagani-screenoff bit 1) only. Weak and zero (on) without the panel driver. */
__attribute__((weak)) volatile uint32_t pagani_screen_state;
}

namespace {
constexpr uint64_t NsPerMs=1000000,NsPerS=1000000000;
// Leave one 10 ms KGSL window beyond the 400 ms gaps seen between frames.
constexpr uint32_t FloorIdleMs=410;
A830Dcvs *gDcvs;
// Low bit is enabled; the remaining bits invalidate queued work across toggles.
uint64_t gDeadlineBoostGeneration=1;
// Sheng's A740 floor is GPU level 6 (550 MHz, about 10.7 GB/s). Find the first A830 OPP meeting both with its nominal bus vote.
constexpr uint32_t DisplayFloorKhz=550000,DisplayFloorDdrKbps=10687500;
bool gParkRequested;  // The critical park may arrive before S5 or before the DCVS starts.
#ifdef ADRENO830_MACOS
uint32_t gExternalCeilingKhz;   /* UniXNU-piano: adreno830_dcvs_set_ceiling's kHz (any thread), read by init and the service tick */
constexpr uint32_t DisplayBoundBusyPermille=30;
/* gDisplayBoundEnabledAtNs: the light floor's switch (machdep.piano_gpu_dcvs_display_bound, 0 off). gDisplayActivityNs: PianoDpu's last
 * input report or lit-burst swap, still recorded for that feed (adreno830_dcvs_display_activity) and read by no rule since
 * 2026-12-20, when the jump to the top it gated was removed (A830Dcvs::decide). */
uint64_t gDisplayBoundEnabledAtNs,gDisplayActivityNs;
#endif

constexpr uint32_t gmuReg(uint32_t dword) {return A830_GMU_REG_BYTE(dword);}
/* 19.2 MHz XO ticks to ns: 1e9 / 19.2e6 = 625 / 12. */
constexpr uint64_t ticksToNs(uint64_t ticks) {return ticks*625/12;}
static_assert(ticksToNs(A830_XO_HZ)==NsPerS,"XO tick length");

uint64_t ms(uint32_t value) {return uint64_t(value)*NsPerMs;}
uint8_t max8(uint8_t a,uint8_t b) {return a>b?a:b;}
uint8_t min8(uint8_t a,uint8_t b) {return a<b?a:b;}
bool fencePassed(uint32_t retired,uint32_t fence) {return uint32_t(retired-fence)<0x80000000u;}

void threadBody(void *argument) {static_cast<A830Dcvs *>(argument)->run();}
}

/* ---- set-up ------------------------------------------------------------------------------------------------------ */

IOReturn A830Dcvs::init(const A830DcvsConfig &config,const A830DcvsTable &table,const A830PowerIo &io,const A830PowerEnv &env,
                        const A830DcvsOps &ops,A830PowerState *power,A830Recovery *recovery,const Sm8750TsensIo *tsens)
{
    if(!power || !io.read32 || !env.nowNs || !env.wake || !env.lock || !env.unlock || !ops.perfVote)return kIOReturnBadArgument;
    if(!table.levels || !table.count || table.count>Adreno830LevelMax || !table.ddrKbps || !table.ddrLevels)
        return kIOReturnBadArgument;
    for(unsigned i=0;i<table.count;++i) {
        const Adreno830Level &level=table.levels[i];
        if(!level.khz || (i && level.khz<table.levels[i-1].khz) || level.bus>=table.ddrLevels ||
           level.bus_max>=table.ddrLevels || level.bus>level.bus_max)
            return kIOReturnBadArgument;
    }
    if(!config.windowMs || !config.targetBusyPermille || config.initialLevel<1 || config.initialLevel>table.count ||
       config.initialBus>=table.ddrLevels || config.underrunFloorLevel>=table.ddrLevels)
        return kIOReturnBadArgument;
    if(config.qualification607 && (!recovery || !adreno830_annibale()))return kIOReturnBadArgument;
    config_=config;table_=table;io_=io;env_=env;ops_=ops;power_=power;recovery_=recovery;tsens_=tsens;
    stats_={};forceVote_=false;highStreakNs_=l7StreakNs_=0;
    annibale_=adreno830_annibale();hot_=false;stopped_=false;stoppedAtNs_=0;
    parked_=false;   /* gpu-nolatch: a park is a reset transition - a fresh init holds the knob's own ceiling again
                     * (the pinned 1/1 would otherwise survive a re-init as a permanent 160 MHz cap) */
    stats_.annibale=annibale_;
    Sm8750ThermalInit(&thermal_);Sm8750TsensZonesInit(&zones_);
    level_=config.initialLevel;bus_=config.initialBus;
    floor_=levelAtLeast(config.minMhz*1000u);
    sustainLevel_=config.sustainKhz?levelAtMost(config.sustainKhz):table.count;
    setAcd(config.acd);
    /* Until a sensor reads valid the zone is Unknown: start under its cap; the first reading decides (design: the top at once
     * when it is at least 5 C below the target). The annibale rule starts cool, as the K90 port does; the first window's
     * reading decides (no usable reading: 160 MHz at once). */
    thermalFloor_=levelAtLeast(config.thermalFloorKhz);
    emergencyLevel_=levelAtMost(config.thermalEmergencyKhz);
    unreadableLevel_=levelAtMost(Sm8750ThermalUnreadableCapKhz);
    thermalCeiling_=annibale_?table_.count:unreadableLevel_;
    filtered16_=trendRef16_=0;filterValid_=emergency_=false;trend_=0;trendAt_=coolSince_=recoverAt_=0;lastRawValid_=false;
    __atomic_store_n(&published_,0u,__ATOMIC_RELEASE);
    policy_=level_;
    lastActiveLevel_=0;
    haveSample_=false;down_=saturated_=0;raisedLast_=false;idle_=false;
    touchUntil_=lateUntil_=retryAt_=0;lateLevel_=0;lastBusyPermille_=0;windowBusyNs_=burstBusyNs_=0;
    submits_=seenSubmits_=windowSubmits_=vsyncs_=windowVsyncs_=late_=seenLate_=underrunTotal_=seenUnderruns_=0;
    lastSubmitNs_=lastVsyncNs_=lastWindow_=0;touchPrimed_=false;
    inputFloorKhz_=config.inputFloorKhz;acFloorKhz_=0;acIdleHoldMs_=0;boostKhz_=0;boostUntilNs_=0;
    seenSeqno_=power->submittedSeqno();hookedSubmits_=0;
    nextStatus_=nextWatchdog_=0;residencyStart_=statusStart_=lastAccount_=0;statusBusyNs_=statusNs_=0;
    for(auto &ns:residencyNs_)ns=0;
    underrunStreak_=0;underrunAt_=0;busMax_=floorRaised_=false;
    for(auto &slot:deadlineInbox_)slot={};
    for(auto &entry:deadlines_)entry={};
    lastFrameDue_=0;frameEpoch_=power_->gmuEpoch();frameBase_=0;
    deadlineGeneration_=0;deadlineBoostUntil_=0;deadlineBoostLevel_=0;
    displayFloor_=0;
    for(uint8_t level=1;level<=table_.count;++level) {
        const Adreno830Level &opp=table_.levels[level-1];
        if(opp.khz>=DisplayFloorKhz && table_.ddrKbps[opp.bus]>=DisplayFloorDdrKbps) {
            displayFloor_=level;
            break;
        }
    }
#ifdef ADRENO830_MACOS
    windowsPaused_=false;quietDownAt_=0;
    gpuLoadHistory_.reset();
    __atomic_store_n(&gpuLoad_,0ull,__ATOMIC_RELAXED);
    lastLightNs_=0;
    activeIdleFloor_=config.activeIdleMin && config.governor && config.qualification607 && config.qualificationR3b &&
                     config.kgsl && floor_==2 && khz(1)==160000 && khz(2)==222000?floor_:0;
    if(activeIdleFloor_)power_->bindActiveIdleRestore([](void *argument) {
        return static_cast<A830Dcvs *>(argument)->restoreActiveIdle();
    },this);
    activeIdleQuietSince_=0;
    /* UniXNU-piano: a ceiling set before S10 holds from the first vote (pagani-gpu-dcvs=0's at start included). */
    {
        const uint32_t khz=__atomic_load_n(&gExternalCeilingKhz,__ATOMIC_ACQUIRE);
        externalCeiling_=khz?levelAtMost(khz):0;
        power_->setQualificationExternal(externalCeiling_,busOf(externalCeiling_));
    }
#endif
    power_->setTarget(level_,bus_);
    updateWakeTargets();
    initialized_=true;started_=false;
    return kIOReturnSuccess;
}

void A830Dcvs::setAcd(bool running)
{
    config_.acd=running;
    /* 4.16: 734 MHz while ACD is off, whatever pagani-gpu-dcvs-max says; with ACD on the knob, or the table top. */
    uint32_t maxKhz=config_.maxGiven || !running?config_.maxMhz*1000u:table_.levels[table_.count-1].khz;
    if(config_.maxLevel) {
        /* pagani-gpu-maxlevel=n: GMU level n (beyond the table: its top) replaces the default maximum and the annibale
         * 342 MHz; an explicit pagani-gpu-dcvs-max still lowers it, the ACD-off ceiling below still applies. */
        const uint32_t levelKhz=table_.levels[min8(config_.maxLevel,table_.count)-1].khz;
        maxKhz=config_.maxGiven && config_.maxMhz*1000u<levelKhz?config_.maxMhz*1000u:levelKhz;
    }
    if(!running && maxKhz>config_.acdOffMaxKhz)maxKhz=config_.acdOffMaxKhz;
    /* annibale: 342 MHz in the first round; only an explicit pagani-gpu-dcvs-max or pagani-gpu-maxlevel lifts it (section 14
     * row 38). */
    if(annibale_ && !config_.maxGiven && !config_.maxLevel && maxKhz>config_.annibaleMaxKhz)maxKhz=config_.annibaleMaxKhz;
    knobCeiling_=levelAtMost(maxKhz);
    if(floor_>knobCeiling_)floor_=knobCeiling_;
}

IOReturn A830Dcvs::start()
{
    if(!initialized_)return kIOReturnNotReady;
    if(started_)return kIOReturnBusy;
    const uint64_t now=env_.nowNs(env_.context);
    lastWindow_=lastAccount_=residencyStart_=statusStart_=now;
    nextStatus_=now+ms(config_.statusMs);
    nextWatchdog_=now+(recovery_?ms(recovery_->config().watchdogPeriodMs):0);
    // Handoff with the exported park: either it sees this governor or startup sees the latched request.
    __atomic_store_n(&gDcvs,this,__ATOMIC_SEQ_CST);
#ifdef ADRENO830_MACOS
    if(activeIdleFloor_ && power_->phase()==A830PowerActive)activeIdleQuietSince_=now;
    noteCeiling(false);  // Also catch a slot update between init and the published governor.
    const uint32_t khz=__atomic_load_n(&gExternalCeilingKhz,__ATOMIC_ACQUIRE);
    externalCeiling_=khz?levelAtMost(khz):0;
#endif
    if(adreno830_dcvs_park_requested())park();
    /* pagani-gpu-dcvs=0: one vote of pagani-gpu-perf now (S10, M7), under the ceilings. */
    if(!config_.governor || __atomic_load_n(&parked_,__ATOMIC_ACQUIRE)) {
        const uint8_t level=fixedLevel();
        vote(now,level,level,0);
    }
    started_=true;
    if(!env_.startThread)return kIOReturnSuccess;   /* host tests drive serviceTick() themselves */
    const IOReturn result=env_.startThread(env_.context,threadBody,this);
    if(result!=kIOReturnSuccess)started_=false;
    return result;
}

void A830Dcvs::run()
{
    for(;;) {
        const uint64_t now=env_.nowNs(env_.context);
#ifdef ADRENO830_MACOS
        if(env_.wakeGeneration && env_.waitIfUnchanged) {
            const uint32_t generation=__atomic_load_n(env_.wakeGeneration,__ATOMIC_SEQ_CST);
            env_.waitIfUnchanged(env_.context,serviceTick(now),generation);
            continue;
        }
#endif
        env_.wait(env_.context,serviceTick(now));
    }
}

/* ---- level arithmetic ---------------------------------------------------------------------------------------------- */

uint8_t A830Dcvs::levelAtLeast(uint32_t khz) const
{
    for(uint8_t level=1;level<=table_.count;++level)
        if(table_.levels[level-1].khz>=khz)return level;
    return table_.count;
}

uint8_t A830Dcvs::levelAtMost(uint32_t khz) const
{
    uint8_t found=1;
    for(uint8_t level=1;level<=table_.count;++level)
        if(table_.levels[level-1].khz<=khz)found=level;
    return found;
}

uint8_t A830Dcvs::busOf(uint8_t level) const
{
    if(level<1 || level>table_.count)return 0;
    const Adreno830Level &entry=table_.levels[level-1];
    return busMax_?entry.bus_max:entry.bus;
}

uint8_t A830Dcvs::ceiling() const
{
#ifdef ADRENO830_MACOS
    /* UniXNU-piano: the external ceiling (adreno830_dcvs_set_ceiling) below the other two. */
    uint8_t ceiling=min8(knobCeiling_,thermalCeiling_);
    if(externalCeiling_)ceiling=min8(ceiling,externalCeiling_);
#else
    uint8_t ceiling=min8(knobCeiling_,thermalCeiling_);
#endif
    if(const uint32_t cap=boostCap(env_.nowNs(env_.context)))ceiling=min8(ceiling,levelAtMost(cap));   /* gpu/fullopp1: a boost's cap */
    uint8_t limited=ceiling,bus=busOf(ceiling);
    power_->limitQualification(limited,bus,A830ExitContext::Dcvs);
    return limited?limited:1;
}

uint8_t A830Dcvs::fixedLevel() const
{
    uint8_t level=config_.fixedLevel;
    if(level<1)level=1;
    if(level>table_.count)level=table_.count;
    return min8(level,ceiling());
}

uint32_t A830Dcvs::abQuantize(uint32_t abKbps,uint32_t topKbps)
{
    /* KGSL adreno_gmu_bus_ab_quantize: AB in 1/65536 of the DDR maximum (top level x 4 channels), at least 1 when
     * non-zero, at most 0xFFFE; [15:8] = 1 marks it valid. The caller ORs the IB bus level into [7:0]. */
    if(!topKbps)return A830_HFI_BW_NO_AB;
    const uint64_t maximum=uint64_t(topKbps)*A830_DDR_CHANNELS;
    uint64_t vote=uint64_t(abKbps)*65536u/maximum;
    if(vote>0xfffe)vote=0xfffe;
    if(abKbps && !vote)vote=1;
    return uint32_t(vote)<<16|1u<<8;
}

void A830Dcvs::updateWakeTargets()
{
    const uint8_t top=ceiling();
    const uint8_t submit=min8(max8(levelAtLeast(config_.wakeBoostKhz),floor_),top);
    const uint8_t touch=min8(max8(levelAtLeast(config_.touchBoostKhz),floor_),top);
    power_->setWakeTargets(submit,busOf(submit),touch,busOf(touch));
}

/* ---- hooks -------------------------------------------------------------------------------------------------------- */

void A830Dcvs::noteSubmit()
{
    const uint64_t now=env_.nowNs(env_.context);
    const uint64_t previous=__atomic_exchange_n(&lastSubmitNs_,now,__ATOMIC_ACQ_REL);
    __atomic_fetch_add(&submits_,1u,__ATOMIC_SEQ_CST);
    /* Keep the 80 ms burst boundary used by machdep.piano_gpu_busy. */
    const bool burst=now-previous>=ms(config_.burstGapMs);
    if(burst)__atomic_fetch_add(&stats_.burstStarts,1u,__ATOMIC_RELAXED);
    else {
#ifdef ADRENO830_MACOS
        // A submit-side restore can already have its ACK while the service thread still caches the idle vote.
        const uint8_t level=activeIdleFloor_?power_->votedLevel():__atomic_load_n(&level_,__ATOMIC_ACQUIRE);
#else
        const uint8_t level=__atomic_load_n(&level_,__ATOMIC_ACQUIRE);
#endif
        if(level<=1)__atomic_fetch_add(&stats_.lowSubmits,1u,__ATOMIC_RELAXED);
    }
    /* Wake the service thread on work after idle or at the start of a burst with a floor configured. */
#ifdef ADRENO830_MACOS
    const bool paused=__atomic_load_n(&windowsPaused_,__ATOMIC_SEQ_CST);
#else
    const bool paused=false;
#endif
    if(paused || __atomic_load_n(&idle_,__ATOMIC_ACQUIRE) || (burst && (__atomic_load_n(&inputFloorKhz_,__ATOMIC_ACQUIRE) || __atomic_load_n(&acFloorKhz_,__ATOMIC_ACQUIRE))))env_.wake(env_.context);
}

void A830Dcvs::noteVsync()
{
    __atomic_store_n(&lastVsyncNs_,env_.nowNs(env_.context),__ATOMIC_RELEASE);
    const uint32_t count=__atomic_add_fetch(&vsyncs_,1u,__ATOMIC_ACQ_REL);
    /* A window every two TEs, while the GPU is up (asleep, the thread keeps its own touch cadence). */
#ifdef ADRENO830_MACOS
    const bool paused=__atomic_load_n(&windowsPaused_,__ATOMIC_RELAXED);
#else
    const bool paused=false;
#endif
    if(!paused && !(count&1u) && power_->phase()==A830PowerActive)env_.wake(env_.context);
    /* Refresh ticks again while the GPU sleeps through a dark display (the display ticks only while it is on): the thread looks
     * at the screen at once and wakes the GPU before the first frame (A830PowerState screen rule). */
    else if(power_->screenSlept() && power_->phase()==A830PowerSlumber)env_.wake(env_.context);
}

void A830Dcvs::noteLateFrame(uint32_t) {__atomic_fetch_add(&late_,1u,__ATOMIC_RELAXED);}

void A830Dcvs::noteFenceDeadline(uint32_t fence,uint64_t deadlineNs)
{
    const uint64_t generation=__atomic_load_n(&gDeadlineBoostGeneration,__ATOMIC_ACQUIRE);
    const uint32_t epoch=power_->gmuEpoch();
    if(!fence || !(generation&1u) || deadlineNs<=env_.nowNs(env_.context))return;
    // Slot states: free, producer-owned, published. Only the service thread consumes published slots.
    for(auto &slot:deadlineInbox_) {
        uint32_t expected=0;
        if(__atomic_compare_exchange_n(&slot.state,&expected,1u,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) {
            slot.fence=fence;slot.epoch=epoch;
            slot.generation=generation;
            slot.deadlineNs=deadlineNs;
            __atomic_store_n(&slot.state,2u,__ATOMIC_RELEASE);
            env_.wake(env_.context);
            return;
        }
    }
    env_.wake(env_.context);
}

uint32_t A830Dcvs::boostCap(uint64_t now) const
{
    const uint32_t cap=__atomic_load_n(&boostCapKhz_,__ATOMIC_ACQUIRE);
    return cap && now<__atomic_load_n(&boostCapUntilNs_,__ATOMIC_ACQUIRE)?cap:0;
}

void A830Dcvs::requestBoost(uint32_t khz,uint32_t holdMs,uint32_t capKhz)
{
    if(!khz)khz=config_.touchBoostKhz;
    if(!holdMs)holdMs=config_.touchHoldMs;
    if(holdMs>5000)holdMs=5000;
    const uint64_t now=env_.nowNs(env_.context),until=now+ms(holdMs);
    if(capKhz) {
        /* gpu/fullopp1: the lowest cap of the caps in force, until the latest of their ends */
        const uint32_t held=boostCap(now);
        __atomic_store_n(&boostCapKhz_,held && held<capKhz?held:capKhz,__ATOMIC_RELEASE);
        if(until>__atomic_load_n(&boostCapUntilNs_,__ATOMIC_ACQUIRE))__atomic_store_n(&boostCapUntilNs_,until,__ATOMIC_RELEASE);
    }
    /* Racing callers are benign: at worst a request's floor is the other's for its hold. */
    const uint64_t end=__atomic_load_n(&boostUntilNs_,__ATOMIC_ACQUIRE);
    const uint32_t floor=__atomic_load_n(&boostKhz_,__ATOMIC_ACQUIRE);
    __atomic_store_n(&boostKhz_,now>=end?khz:(khz>floor?khz:floor),__ATOMIC_RELEASE);
    if(until>end)__atomic_store_n(&boostUntilNs_,until,__ATOMIC_RELEASE);
    __atomic_fetch_add(&stats_.boostRequests,1u,__ATOMIC_RELAXED);
    env_.wake(env_.context);
}

void A830Dcvs::noteUnderruns(uint32_t total)
{
#ifdef ADRENO830_MACOS
    const uint32_t before=__atomic_exchange_n(&underrunTotal_,total,__ATOMIC_ACQ_REL);
    if(before!=total && power_->phase()==A830PowerSlumber)env_.wake(env_.context);
#else
    __atomic_store_n(&underrunTotal_,total,__ATOMIC_RELAXED);
#endif
}

void A830Dcvs::park()
{
    power_->parkQualification();
    if(!__atomic_exchange_n(&parked_,1u,__ATOMIC_ACQ_REL))env_.wake(env_.context);
}

#ifdef ADRENO830_MACOS
void A830Dcvs::noteCeiling(bool wake) {
    uint32_t khz;
    do {
        khz=__atomic_load_n(&gExternalCeilingKhz,__ATOMIC_ACQUIRE);
        const uint8_t level=khz?levelAtMost(khz):0;
        power_->setQualificationExternal(level,level?table_.levels[level-1].bus:0);
    } while(khz!=__atomic_load_n(&gExternalCeilingKhz,__ATOMIC_ACQUIRE));
    if(wake)env_.wake(env_.context);
}
#endif

/* ---- service thread ------------------------------------------------------------------------------------------------ */

uint64_t A830Dcvs::serviceTick(uint64_t now)
{
    if(!initialized_ || (recovery_ && recovery_->shutdownRequested()))return now+ms(1000);
    if(ops_.qualificationService)ops_.qualificationService(ops_.context,now);
    if(config_.qualificationR3b)sampleThermal(now);
    /* 1. A pending recovery first: nothing else may touch the GPU meanwhile. */
    if(recovery_ && recovery_->pending()) {
        recovery_->runPending();
        haveSample_=false;   /* the GMU busy counter restarted with the GMU */
        now=env_.nowNs(env_.context);
    }
    if(recovery_ && recovery_->lost()) {
        /* A successful restart resets the GMU busy counter. */
        if(recovery_->reviveTick(now))haveSample_=false;
        if(recovery_->lost()) {
            publishThermal(false);
            if(now>=nextStatus_)nextStatus_=now+ms(config_.statusMs);
            return nextStatus_;
        }
        now=env_.nowNs(env_.context);
    }
    /* A reset is coming (park()): the knob ceiling and the floor go to the lowest level for the rest of the boot. */
    if(__atomic_load_n(&parked_,__ATOMIC_ACQUIRE) && (knobCeiling_!=1 || floor_!=1)) {
        knobCeiling_=1;floor_=1;
        updateWakeTargets();
    }
#ifdef ADRENO830_MACOS
    /* UniXNU-piano: the external ceiling as last set (adreno830_dcvs_set_ceiling); the steer below votes under it at once. */
    {
        const uint32_t khz=__atomic_load_n(&gExternalCeilingKhz,__ATOMIC_ACQUIRE);
        const uint8_t want=khz?levelAtMost(khz):0;
        if(want!=externalCeiling_) {externalCeiling_=want;updateWakeTargets();}
    }
#endif
    /* 2. The display's power (the screen rule, pagani-screenoff bit 1), then touches: boost, and the slumber pre-wake. */
    if(power_->config().screenSlumber!=A830SlumberOff) {
        const bool off=(__atomic_load_n(&pagani_screen_state,__ATOMIC_ACQUIRE)&1u)!=0;
        /* The display back: its first frames get the touch boost (a GPU woken for them starts at that level and keeps it). */
        if(!off && power_->screenOff())touchUntil_=now+ms(config_.touchHoldMs);
        power_->setScreenOff(off,now);
    }
    sampleTouch(now);
    /* 3. Slumber, pre-wake, IFPC switch. */
    uint64_t next=power_->tick(now);
    const bool active=power_->phase()==A830PowerActive;
#ifdef ADRENO830_MACOS
    if(activeIdleFloor_) {
        if(!active || power_->holders() || power_->inFlight())activeIdleQuietSince_=0;
        else if(!activeIdleQuietSince_)activeIdleQuietSince_=env_.nowNs(env_.context);
    }
#endif
    if(active) {
        /* A seqno written since the last look is a submission even without the adreno830_dcvs_submit() hook. */
        const uint32_t seqno=power_->submittedSeqno();
        if(seqno!=seenSeqno_) {
            seenSeqno_=seqno;
#ifdef ADRENO830_MACOS
            // If the dispatch and its retirement both fit between ticks, start counting from this observation.
            if(activeIdleFloor_ && activeIdleQuietSince_)activeIdleQuietSince_=env_.nowNs(env_.context);
#endif
            if(__atomic_load_n(&submits_,__ATOMIC_RELAXED)==hookedSubmits_) {
                __atomic_fetch_add(&submits_,1u,__ATOMIC_RELAXED);
                __atomic_store_n(&lastSubmitNs_,now,__ATOMIC_RELEASE);
            }
            hookedSubmits_=__atomic_load_n(&submits_,__ATOMIC_RELAXED);
        }
        /* After a wake, recovery, or submit-side restore, use the last acknowledged vote. */
        syncVoted(now);
        const uint32_t epoch=power_->gmuEpoch();
        if(frameEpoch_!=epoch) {
            frameEpoch_=epoch;lastBusyPermille_=0;
            frameBase_=0;lastFrameDue_=0;
            for(auto &entry:deadlines_)entry={};
        }
        /* 4. Window: two TEs when the display reports them, else the timer. */
        const bool teMode=!config_.kgsl && __atomic_load_n(&vsyncs_,__ATOMIC_ACQUIRE) &&
                          now-__atomic_load_n(&lastVsyncNs_,__ATOMIC_ACQUIRE)<ms(config_.teTimeoutMs);
        const uint32_t vsyncs=__atomic_load_n(&vsyncs_,__ATOMIC_ACQUIRE);
        bool sampling=true;
#ifdef ADRENO830_MACOS
        if(__atomic_load_n(&windowsPaused_,__ATOMIC_SEQ_CST)) {
            sampling=__atomic_load_n(&submits_,__ATOMIC_SEQ_CST)!=windowSubmits_ || power_->inFlight();
            // Account for the quiet down hysteresis with OPP deadlines, without reading an empty busy counter.
            const uint64_t downInterval=ms(config_.windowMs)*(config_.downWindows?config_.downWindows:1u);
            while(policy_>floor_ && now>=quietDownAt_) {
                --policy_;raisedLast_=false;down_=0;
                quietDownAt_+=downInterval;
            }
            if(sampling) {
                // The last quiet sample supplies the counter baseline. Exclude the parked time from the new window.
                lastSample_=lastWindow_=now;
                windowVsyncs_=vsyncs;
                __atomic_store_n(&windowsPaused_,false,__ATOMIC_SEQ_CST);
                if(!config_.qualificationR3b && (!config_.kgsl || !__atomic_load_n(&idle_,__ATOMIC_ACQUIRE)))
                    sampleThermal(now);
            } else {
                if(!__atomic_load_n(&idle_,__ATOMIC_ACQUIRE)) {
                    const uint64_t idleAt=idleDeadline();
                    if(now>=idleAt)enterIdle();
                    else if(idleAt<next)next=idleAt;
                }
                if(!config_.qualificationR3b && now>=nextStatus_)sampleThermal(now);
            }
        }
        if(activeIdleQuietSince_ && activeIdleFloor_) {
            const uint64_t quietSince=power_->lastActivityNs();
            const uint64_t lastSubmit=__atomic_load_n(&lastSubmitNs_,__ATOMIC_ACQUIRE);
            const uint64_t since=quietSince>activeIdleQuietSince_?quietSince:activeIdleQuietSince_;
            const uint64_t idleMinAt=(since>lastSubmit?since:lastSubmit)+ms(config_.idleMs);
            if(idleMinAt>now && idleMinAt<next)next=idleMinAt;
        }
#endif
        const uint64_t windowNs=ms(teMode?config_.teTimeoutMs:config_.windowMs);
        const bool due=(teMode && vsyncs-windowVsyncs_>=2u) || now-lastWindow_>=windowNs;
        const bool resumed=sampling && (due || !haveSample_) && window(now);
        uint64_t nextDeadlineTrigger=0;
        checkDeadlineBoost(now,&nextDeadlineTrigger);
        /* Boosts can start between windows (first submission after idle, a touch, fence deadline): apply them right away. */
        steer(now,resumed);
#ifdef ADRENO830_MACOS
        sampling=!__atomic_load_n(&windowsPaused_,__ATOMIC_SEQ_CST);
        if(!sampling && !__atomic_load_n(&idle_,__ATOMIC_ACQUIRE)) {
            const uint64_t idleAt=idleDeadline();
            if(idleAt<next)next=idleAt;
            if(policy_>floor_ && quietDownAt_<next)next=quietDownAt_;
        }
#endif
        if(sampling && lastWindow_+windowNs<next)next=lastWindow_+windowNs;
        if(nextDeadlineTrigger && nextDeadlineTrigger<next)next=nextDeadlineTrigger;
        if(deadlineBoostUntil_>now && deadlineBoostUntil_<next)next=deadlineBoostUntil_;
#ifdef ADRENO830_MACOS
        /* Service boost expiry and failed votes even when sampling is paused. */
        const uint64_t ends[]={touchUntil_,lateUntil_,retryAt_,__atomic_load_n(&boostUntilNs_,__ATOMIC_ACQUIRE),
                               __atomic_load_n(&boostCapUntilNs_,__ATOMIC_ACQUIRE)};
        for(uint64_t end:ends)if(end>now && end<next)next=end;
#endif
    } else {
        /* Asleep (or being recovered): no register, no vote. The GPU is idle, so the governor sits at the floor and
         * the next GMU start (HFI M9) gets the floor or a boost still running (A830PowerState adds its wake boosts). */
        haveSample_=false;
        frameBase_=0;lastFrameDue_=0;
        deadlineBoostLevel_=0;deadlineBoostUntil_=0;
        for(auto &entry:deadlines_)entry={};
        account(now);
        policy_=floor_;down_=saturated_=0;raisedLast_=false;
        publishThermal(false);   /* no sensor read while asleep: the CPU governor sees no GPU limit */
        __atomic_store_n(&idle_,true,__ATOMIC_RELEASE);
        const uint8_t level=wanted(now);
        power_->setTarget(level,busOf(level));
        /* Asleep: look at the touch counter every window so the pre-wake hides the wake in the finger's movement (not while the
         * display is off under the screen rule: touches do not wake the GPU then, and the display's ticks wake this thread). */
        if(power_->phase()==A830PowerSlumber && power_->config().touchPrewake && !power_->screenOff()) {
            const uint64_t touchNext=now+ms(config_.windowMs);
            if(touchNext<next)next=touchNext;
        }
    }
    /* 5. Hang watchdog (A830RecoveryConfig::watchdogPeriodMs) while work is in flight. */
    if(recovery_) {
        const uint64_t period=ms(recovery_->config().watchdogPeriodMs);
        if(now>=nextWatchdog_) {recovery_->watchdogTick(now);nextWatchdog_=now+period;}
        if(power_->inFlight() && nextWatchdog_<next)next=nextWatchdog_;
    }
    /* 6. Once a second: status rows, memory row, unwired fault lines, underruns. */
    if(now>=nextStatus_) {
#ifdef ADRENO830_MACOS
        /* W-065: with the windows paused (a quiet GPU, 95e50cefe) window() no longer samples IFPC; the status tick does, so
         * an idle desktop's collapse is still bounded (CX-only reads, no GX access, no extra wakeup of this thread). Not when
         * this tick's window() already sampled (it paused the windows at this `now`): one sample per instant. */
        if(active && __atomic_load_n(&windowsPaused_,__ATOMIC_SEQ_CST) && lastSample_!=now && power_->accessBegin(false)) {
            power_->sampleIfpc(now);
            power_->accessEnd(false);
        }
#endif
        periodic(now);nextStatus_=now+ms(config_.statusMs);
    }
    if(nextStatus_<next)next=nextStatus_;
#ifdef ADRENO830_MACOS
    /* 7. UniXNU-piano: the idle votes (A830Idle.h), on this thread, which owns the host votes after S10. */
    uint64_t idleNext=0;
    if(ops_.idleTick) {
        const A830PowerPhase phase=power_->phase();
        const bool quiet=(phase==A830PowerActive || phase==A830PowerSlumber) && !power_->inFlight() && !power_->holders();
        if(ops_.noteLevel) {
            ops_.noteLevel(ops_.context,phase==A830PowerActive?power_->votedLevel():uint8_t(0));
        }
        idleNext=ops_.idleTick(ops_.context,now,quiet,__atomic_load_n(&lastSubmitNs_,__ATOMIC_ACQUIRE));
        if(idleNext && idleNext<next)next=idleNext;
    }
    /* 8. Slumber has no periodic status work. Keep actual vote deadlines and sources that still require polling. */
    const bool slumbered=power_->phase()==A830PowerSlumber;
    const bool quiet=!power_->inFlight() && !power_->holders();
    const bool touchPoll=power_->config().touchPrewake && !power_->screenOff();
    const uint32_t underruns=__atomic_load_n(&underrunTotal_,__ATOMIC_ACQUIRE);
    if(env_.wakeGeneration && env_.waitIfUnchanged && slumbered && quiet && !touchPoll &&
       !underrunAt_ && !floorRaised_ && underruns==seenUnderruns_) {
        if(darkPark() && !idleNext)__atomic_fetch_add(&darkParks_,1u,__ATOMIC_RELAXED);
        if(!idleNext)return NoDeadline;
        next=idleNext;
    } else if(darkPark() && !env_.waitIfUnchanged) {
        const uint64_t parked=A830DarkParkDeadline(true,slumbered,quiet,now,next,idleNext);
        if(parked!=next) {next=parked;__atomic_fetch_add(&darkParks_,1u,__ATOMIC_RELAXED);}
    }
#endif
    return next>now?next:now+ms(1);
}

void A830Dcvs::sampleTouch(uint64_t now)
{
    const uint32_t touches=pagani_input_touch_events;
    if(!touchPrimed_) {touchSeen_=touches;touchPrimed_=true;return;}
    if(touches==touchSeen_)return;
    touchSeen_=touches;
    /* The screen rule: touches on the dark display neither boost nor pre-wake (A830PowerState::noteTouch ignores them too). */
    if(power_->config().screenSlumber!=A830SlumberOff && power_->screenOff())return;
    ++stats_.touches;
    if(now>=touchUntil_)++stats_.touchBoosts;
    touchUntil_=now+ms(config_.touchHoldMs);   /* held until 300 ms after the last touch */
    power_->noteTouch();
}

bool A830Dcvs::readBusy(uint64_t *ticks)
{
    /* High, low, high: a carry between the two halves shows as a changed high word; then the low word is re-read. */
    const uint32_t high=io_.read32(io_.context,A830PowerWinGmu,gmuReg(A8XX_GMUCX_POWER_COUNTER_XOCLK_H_0));
    uint32_t low=io_.read32(io_.context,A830PowerWinGmu,gmuReg(A8XX_GMUCX_POWER_COUNTER_XOCLK_L_0));
    const uint32_t high2=io_.read32(io_.context,A830PowerWinGmu,gmuReg(A8XX_GMUCX_POWER_COUNTER_XOCLK_H_0));
    if(high2!=high)low=io_.read32(io_.context,A830PowerWinGmu,gmuReg(A8XX_GMUCX_POWER_COUNTER_XOCLK_L_0));
    *ticks=uint64_t(high2)<<32|low;
    return true;
}

void A830Dcvs::account(uint64_t now)
{
    if(now<=lastAccount_) {lastAccount_=now;return;}
    const uint8_t at=power_->phase()==A830PowerActive?level_:0;
    residencyNs_[at<=Adreno830LevelMax?at:0]+=now-lastAccount_;
    stats_.residencyTotalNs[at<=Adreno830LevelMax?at:0]+=now-lastAccount_;
    highStreakNs_=at>3?highStreakNs_+now-lastAccount_:0;
    l7StreakNs_=at==7?l7StreakNs_+now-lastAccount_:0;
    if(highStreakNs_>stats_.residencyHighLongestNs)stats_.residencyHighLongestNs=highStreakNs_;
    if(l7StreakNs_>stats_.residency607LongestNs)stats_.residency607LongestNs=l7StreakNs_;
    lastAccount_=now;
}

bool A830Dcvs::window(uint64_t now)
{
    uint64_t ticks=0;
    if(!power_->accessBegin(false)) {haveSample_=false;return false;}
    const uint32_t epoch=power_->gmuEpoch();
    readBusy(&ticks);
    power_->sampleIfpc(now);
    power_->accessEnd(false);
    const uint32_t vsyncs=__atomic_load_n(&vsyncs_,__ATOMIC_ACQUIRE);
    // XOCLK0 survives IFPC. A GMU restart can go unnoticed between polls, even if the new counter has overtaken the old one.
    if(!haveSample_ || epoch!=lastGmuEpoch_ || now<=lastSample_ || ticks<lastTicks_) {
        lastBusyPermille_=0;
        lastGmuEpoch_=epoch;
        lastTicks_=ticks;lastSample_=lastWindow_=now;windowVsyncs_=vsyncs;haveSample_=true;
#ifdef ADRENO830_MACOS
        gpuLoadHistory_.reset();
        __atomic_store_n(&gpuLoad_,0ull,__ATOMIC_RELAXED);
#endif
        return false;
    }
    const uint64_t span=now-lastSample_;
    uint64_t busyNs=ticksToNs(ticks-lastTicks_);
    if(busyNs>span)busyNs=span;
    const uint32_t busy=uint32_t(busyNs*1000/span);
    lastTicks_=ticks;lastSample_=lastWindow_=now;windowVsyncs_=vsyncs;
    windowBusyNs_=busyNs;
    __atomic_store_n(&stats_.busyNs,stats_.busyNs+busyNs,__ATOMIC_RELAXED);
    if(level_<=1)__atomic_store_n(&stats_.lowBusyNs,stats_.lowBusyNs+busyNs,__ATOMIC_RELAXED);
    statusBusyNs_+=busyNs;statusNs_+=span;
    lastBusyPermille_=busy;
#ifdef ADRENO830_MACOS
    // Use the acknowledged clock before this window's governor decision.
    const auto load=gpuLoadHistory_.close(now,span,busyNs,khz(level_),khz(table_.count));
    __atomic_store_n(&gpuLoad_,load.pack(now),__ATOMIC_RELAXED);
#endif
    ++stats_.windows;
    account(now);
    sampleThermal(now);
    /* Late frame: the display missed a TE while this window was more than half busy. */
    const uint32_t late=__atomic_load_n(&late_,__ATOMIC_RELAXED);
    if(late!=seenLate_) {
        stats_.lateFrames+=late-seenLate_;
        seenLate_=late;
        if(busy>config_.lateBusyPermille) {
            /* From the governor's level, not the boosted one: late frames in a row must not walk up the table (most are the CPU's). */
            lateLevel_=min8(uint8_t(policy_+1),max8(policy_,sustainLevel_));
            lateUntil_=now+ms(config_.lateHoldMs);
            ++stats_.lateBoosts;
        }
    }
    const uint32_t submits=__atomic_load_n(&submits_,__ATOMIC_SEQ_CST);
    // The first busy sample can arrive without a new ring observation. Keep quiet windows on the existing idle rule.
    const bool active=submits!=windowSubmits_ || power_->inFlight() || (config_.kgsl && busy>=500);
    windowSubmits_=submits;
    if(config_.kgsl && active && resume(now)) {
        // Only one active window can contribute at onset, even if the sample spanned a stretched idle window.
        if(busy>=config_.targetBusyPermille)burstBusyNs_=span<=ms(config_.windowMs)?busyNs:ms(config_.windowMs)*busy/1000;
        return true;
    }
    if(active && busyNs && !__atomic_load_n(&idle_,__ATOMIC_ACQUIRE))lastActiveLevel_=min8(level_,policy_);
    policy_=decide(now,busy,active);
#ifdef ADRENO830_MACOS
    if(config_.governor && !active && !busyNs) {
        const uint16_t hysteresis=raisedLast_?config_.downWindowsAfterUp:config_.downWindows;
        quietDownAt_=now+ms(config_.windowMs)*(hysteresis>down_?hysteresis-down_:1u);
        // A racing submit sees the pause or this tick sees the submit counter.
        __atomic_store_n(&windowsPaused_,true,__ATOMIC_SEQ_CST);
        if(__atomic_load_n(&submits_,__ATOMIC_SEQ_CST)!=submits || power_->inFlight())
            __atomic_store_n(&windowsPaused_,false,__ATOMIC_SEQ_CST);
    }
#endif
    return false;
}

uint8_t A830Dcvs::decide(uint64_t now,uint32_t busyPermille,bool active)
{
    if(!config_.governor)return fixedLevel();
    /* Demand: the frequency that would have kept this window at the target busy (75 %). */
    // Exclude the transient frame floor from policy even when retirement
    // and window close share a tick. Residency still uses the actual ACK.
    const uint8_t workLevel=frameBase_?min8(frameBase_,level_):level_;
    const uint64_t current=khz(workLevel);
    const uint64_t demand=current*busyPermille/config_.targetBusyPermille;
    uint8_t policy=policy_;
    bool raised=false;
    /* Under thermal pressure (design: the filtered temperature within 5 C of the target or above it) the up rules step one
     * level per window at most: fewer bursts to levels the thermal loop then has to take back. */
    const uint8_t oneUp=min8(uint8_t(workLevel+1),table_.count);
    const bool pressure=thermalPressure();
    uint8_t activeFloor=floor_;
#ifdef ADRENO830_MACOS
    const uint64_t enabledAt=__atomic_load_n(&gDisplayBoundEnabledAtNs,__ATOMIC_ACQUIRE);
    const bool lightActive=enabledAt && busyPermille>=DisplayBoundBusyPermille;
    if(lightActive) {
        lastLightNs_=now;
        activeFloor=max8(floor_,displayFloor_);
        __atomic_store_n(&idle_,false,__ATOMIC_RELEASE);
    }
#endif
    /* The display-bound rule no longer enters this rule (2026-12-20, ANALYSIS-gpu-dvfs-top-1219.md). Until then a light window
     * (>= 3 % busy) within 250 ms of display activity jumped straight to the top level and lifted the sustain limit; no Android
     * or Linux governor has it, and it held the Apps grid of pad1 at 1,100 MHz between its bursts (17-20 % busy, `why=top`).
     * The rule keeps its light floor below (the 550 MHz display floor while the GPU is lightly busy); a load reaches the top
     * through the ordinary up rules: busy >= 90 % asks two levels and demand x 1.25 per window. */
    uint32_t downMargin=config_.downMarginPermille;
    bool upJump=false;
#ifdef ADRENO830_MACOS
    // If a display ramp overshoots, use the measured demand to leave the highest OPP.
    // The ordinary consecutive-window requirement still applies.
    if(lightActive && policy==table_.count)downMargin=1000;
#endif
    if(busyPermille>=config_.upBusyPermille) {
        const uint8_t jump=min8(uint8_t(workLevel+config_.upJump),table_.count);
        const uint8_t needed=levelAtLeast(uint32_t(demand*config_.upBoostPermille/1000));
        uint8_t up=max8(jump,needed);
        if(pressure && up>oneUp) {up=oneUp;++stats_.pressureSteps;}
        if(up>policy)upJump=true;
        policy=max8(up,policy);
        raised=true;
    } else if(demand>current) {
        uint8_t needed=levelAtLeast(uint32_t(demand*config_.upMarginPermille/1000));
        if(pressure && needed>oneUp) {needed=oneUp;++stats_.pressureSteps;}
        if(needed>policy) {policy=needed;raised=true;}
    } else if(policy<workLevel && demand>khz(policy)) {
        /* Under a boost: the governor level follows demand, so that the boost ends at the level the load needs, not at the floor. */
        policy=levelAtLeast(uint32_t(demand));down_=0;
    } else if(policy>activeFloor && demand*1000<=uint64_t(khz(uint8_t(policy-1)))*(policy>sustainLevel_?1000u:downMargin)) {
        /* Past the sustain level no margin: a level the load no longer needs goes as soon as the next one holds it at the target, or
         * 470 MHz of work, which 734 MHz holds at 64 %, would stay at 832 MHz after every burst (demand 627 > 0.85 x 734). */
        if(++down_>=(raisedLast_?config_.downWindowsAfterUp:config_.downWindows)) {
            --policy;down_=0;raisedLast_=false;
        }
    } else {
        down_=0;
    }
    /* gpu-boost342c, Android's race to the top (A830DcvsConfig::burstTopMs): with the input floor set, a burst whose busy time adds up
     * to 50 ms over windows at or above the target busy goes to the top level; the sustain limit below and every ceiling still win. */
    if(active && busyPermille>=config_.targetBusyPermille)burstBusyNs_+=windowBusyNs_;
    else burstBusyNs_=0;
    if(config_.burstTopMs && (config_.kgsl || __atomic_load_n(&inputFloorKhz_,__ATOMIC_ACQUIRE)) && burstBusyNs_>=ms(config_.burstTopMs)) {
        if(policy<table_.count) {policy=table_.count;raised=true;++stats_.burstTops;}
        burstBusyNs_=0;
    }
#ifdef ADRENO830_MACOS
    if(lightActive && policy<activeFloor) {
        const uint8_t up=pressure?min8(activeFloor,oneUp):activeFloor;
        if(up>policy) {policy=up;raised=true;}
    }
#endif
    if(raised) {raisedLast_=true;down_=0;}
    /* Sustain: a burst stops at sustainLevel_; beyond it, or beyond the level reached so far, one level per sustainWindows windows
     * saturated in a row. What is already reached stays for the down rule to take back. */
    if(busyPermille>=config_.upBusyPermille && workLevel>=sustainLevel_)++saturated_;
    else saturated_=0;
    uint8_t limit=max8(sustainLevel_,policy_);
    if(saturated_>=config_.sustainWindows) {limit=min8(uint8_t(limit+1),table_.count);saturated_=0;}
#ifdef ADRENO830_MACOS
    // The light floor can exceed the sustain level (the ceiling still bounds the final vote); a display-bound window no longer lifts the limit.
    if(lightActive)limit=max8(limit,activeFloor);
#endif
    if(upJump)++stats_.upJumps;
    if(policy>limit) {policy=limit;++stats_.sustainHolds;if(upJump)++stats_.upJumpsHeld;}
    if(!active && now>=idleDeadline()) {
        enterIdle();
        policy=floor_;
    }
    return min8(max8(policy,floor_),ceiling());
}

uint64_t A830Dcvs::idleDeadline() const
{
    /* The frequency floor can bridge a gap even when the busy-counter sampler has already stopped. */
    const uint64_t lastSubmit=__atomic_load_n(&lastSubmitNs_,__ATOMIC_ACQUIRE);
    uint32_t idleMs=config_.idleMs;
    const uint32_t ac=acFloor();
    if(lastSubmit && (inputFloor() || ac)) {
        const uint32_t hold=ac?acIdleHold():0;
        if(idleMs<FloorIdleMs)idleMs=FloorIdleMs;
        if(idleMs<hold)idleMs=hold;
    }
    uint64_t lastActive=lastSubmit;
#ifdef ADRENO830_MACOS
    const uint64_t enabledAt=__atomic_load_n(&gDisplayBoundEnabledAtNs,__ATOMIC_ACQUIRE);
    if(enabledAt && lastLightNs_>=enabledAt) {
        if(lastLightNs_>lastActive)lastActive=lastLightNs_;
        if(idleMs<FloorIdleMs)idleMs=FloorIdleMs;
    }
#endif
    return lastActive+ms(idleMs);
}

void A830Dcvs::enterIdle()
{
    if(!config_.governor)return;
    policy_=floor_;down_=saturated_=0;raisedLast_=false;burstBusyNs_=0;
    __atomic_store_n(&idle_,true,__ATOMIC_RELEASE);
}

bool A830Dcvs::deadlineBoostActive(uint64_t now) const
{
    return deadlineBoostLevel_ && now<deadlineBoostUntil_ &&
           deadlineGeneration_==__atomic_load_n(&gDeadlineBoostGeneration,__ATOMIC_ACQUIRE);
}

void A830Dcvs::checkDeadlineBoost(uint64_t now,uint64_t *nextTrigger)
{
    *nextTrigger=0;
    const uint64_t generation=__atomic_load_n(&gDeadlineBoostGeneration,__ATOMIC_ACQUIRE);
    if(generation!=deadlineGeneration_) {
        for(auto &entry:deadlines_)entry={};
        lastFrameDue_=0;
        deadlineGeneration_=generation;
    }
    deadlineBoostUntil_=0;deadlineBoostLevel_=0;
    const uint32_t retired=power_->retiredSeqno();
    for(auto &entry:deadlines_)
        if(entry.fence && (now>=entry.deadlineNs || fencePassed(retired,entry.fence)))entry={};
    for(auto &slot:deadlineInbox_) {
        if(__atomic_load_n(&slot.state,__ATOMIC_ACQUIRE)!=2u)continue;
        const uint32_t fence=slot.fence,epoch=slot.epoch;
        const uint64_t deadline=slot.deadlineNs,submittedGeneration=slot.generation;
        __atomic_store_n(&slot.state,0u,__ATOMIC_RELEASE);
        // A display notification cannot create GPU work. Read the issued
        // watermark after acquiring the notification, including at wrap.
        if(epoch!=frameEpoch_ || !(generation&1u) || submittedGeneration!=generation || deadline<=now ||
           fencePassed(retired,fence) || !fencePassed(power_->submittedSeqno(),fence))continue;
        DeadlineEntry *match=nullptr,*freeSlot=nullptr,*latest=nullptr;
        for(auto &entry:deadlines_) {
            if(entry.fence==fence) {match=&entry;break;}
            if(!entry.fence)freeSlot=&entry;
            else if(!latest || entry.deadlineNs>latest->deadlineNs)latest=&entry;
        }
        if(match) {
            if(deadline<match->deadlineNs) {
                match->deadlineNs=deadline;
                if(match->boostUntil>deadline)match->boostUntil=deadline;
            }
        } else if(freeSlot || (latest && deadline<latest->deadlineNs)) {
            // Only distinct forward deadlines advance cadence. A duplicate or
            // out-of-order producer cannot restart the first-frame allowance.
            const uint64_t spacing=!lastFrameDue_?UINT64_MAX:deadline>lastFrameDue_?deadline-lastFrameDue_:0;
            if(spacing)lastFrameDue_=deadline;
            *(freeSlot?freeSlot:latest)={fence,deadline,0,spacing,0};
        }
    }
    const uint64_t lead=ms(config_.deadlineLeadMs),hold=ms(config_.deadlineBoostHoldMs);
    for(auto &entry:deadlines_) {
        if(!entry.fence)continue;
        const bool first=entry.spacing>=ms(config_.burstGapMs);
        const uint64_t trigger=!first && entry.deadlineNs>lead?entry.deadlineNs-lead:0;
        uint64_t next=trigger;
        if(now>=trigger) {
            if(!entry.boostUntil && config_.governor && hold) {
                // The panel gives us deadlines, not render durations. At onset
                // use the existing display OPP. Then reserve the lead time
                // only if the last busy window would consume that headroom.
                uint8_t ask=0;
                if(first) {
                    ask=displayFloor_;
                } else if(entry.spacing>lead && haveSample_ && now>=lastSample_ &&
                          now-lastSample_<=ms(config_.windowMs) && lastBusyPermille_>config_.lateBusyPermille) {
                    // At most half the interval goes to headroom when
                    // adjacent callbacks land unusually close together.
                    const uint64_t reserve=lead<entry.spacing/2?lead:entry.spacing/2;
                    const uint64_t work=uint64_t(khz(policy_))*lastBusyPermille_/1000;
                    const uint64_t need=work*entry.spacing/(entry.spacing-reserve);
                    ask=levelAtLeast(uint32_t(need>khz(table_.count)?khz(table_.count):need));
                }
                entry.level=min8(ask,min8(ceiling(),sustainLevel_));
                if(entry.level<=wanted(now))entry.level=0;
                entry.boostUntil=entry.deadlineNs-now>hold?now+hold:entry.deadlineNs;
                if(entry.level)++stats_.deadlineBoosts;
            }
            if(entry.level && entry.boostUntil>now) {
                deadlineBoostLevel_=max8(deadlineBoostLevel_,entry.level);
                if(!deadlineBoostUntil_ || entry.boostUntil<deadlineBoostUntil_)deadlineBoostUntil_=entry.boostUntil;
            }
            next=entry.deadlineNs;
        }
        if(!*nextTrigger || next<*nextTrigger)*nextTrigger=next;
    }
}

bool A830Dcvs::resume(uint64_t now,bool betweenWindows)
{
    if(!config_.governor || !__atomic_load_n(&idle_,__ATOMIC_ACQUIRE))return false;
    // The R3b snapshot is refreshed every service tick. The other thermal loops normally sample in window().
    if(config_.kgsl && betweenWindows && !config_.qualificationR3b)sampleThermal(now);
    __atomic_store_n(&idle_,false,__ATOMIC_RELEASE);
    ++stats_.idleExits;
    if(config_.kgsl)burstBusyNs_=0;
    // Restore the last workload-driven level. Boosts and ordinary up/down rules apply independently.
    policy_=min8(max8(policy_,lastActiveLevel_),min8(sustainLevel_,ceiling()));
    return true;
}

void A830Dcvs::steer(uint64_t now,bool resumed)
{
    const uint32_t submits=__atomic_load_n(&submits_,__ATOMIC_RELAXED);
    const bool submitted=submits!=seenSubmits_;
    seenSubmits_=submits;
    if(!resumed && (submitted || (config_.kgsl && power_->inFlight())))resumed=resume(now,true);
    bool idleMin=false;
#ifdef ADRENO830_MACOS
    idleMin=activeIdleFloor_ && __atomic_load_n(&idle_,__ATOMIC_ACQUIRE) && activeIdleDue(now);
#endif
    const uint8_t base=wanted(now,idleMin);
    const uint8_t level=deadlineBoostActive(now)?min8(max8(base,deadlineBoostLevel_),ceiling()):base;
    if(resumed && lastActiveLevel_) {
        __atomic_store_n(&stats_.lastResumeLevel,level,__ATOMIC_RELAXED);
        __atomic_fetch_add(&stats_.resumes,1u,__ATOMIC_RELAXED);
    }
    vote(now,level,base,lastBusyPermille_,idleMin && level<floor_ && !power_->guardLimit());
    if(level_==level)frameBase_=level>base?base:0;
}

uint8_t A830Dcvs::wanted(uint64_t now,bool idleMin) const
{
    if(!config_.governor)return fixedLevel();
    uint8_t level=idleMin?1:policy_;
    if(now<touchUntil_)level=max8(level,levelAtLeast(config_.touchBoostKhz));
    if(now<lateUntil_)level=max8(level,lateLevel_);
    if(now<__atomic_load_n(&boostUntilNs_,__ATOMIC_ACQUIRE))level=max8(level,levelAtLeast(__atomic_load_n(&boostKhz_,__ATOMIC_ACQUIRE)));
    if(!idleMin)level=max8(level,floor_);
    if(!idleMin && !__atomic_load_n(&idle_,__ATOMIC_ACQUIRE) && __atomic_load_n(&lastSubmitNs_,__ATOMIC_ACQUIRE)) {
        const uint32_t input=__atomic_load_n(&inputFloorKhz_,__ATOMIC_ACQUIRE);
        const uint32_t ac=__atomic_load_n(&acFloorKhz_,__ATOMIC_ACQUIRE);
        if(input || ac)level=max8(level,levelAtLeast(input>ac?input:ac));
    }
    /* Clamp against one snapshot so a concurrent release cannot raise the request. */
    return min8(level,ceiling());
}

void A830Dcvs::syncVoted(uint64_t now)
{
    if(power_->votedLevel()!=level_ || power_->votedBus()!=bus_) {
        account(now);
        level_=power_->votedLevel();bus_=power_->votedBus();
    }
}

uint32_t A830Dcvs::voteBandwidth(uint8_t bus,uint32_t busyPermille) const
{
    /* KGSL no-AB mark (design), or bus alone (annibale, section 14 row 24). */
    if(!config_.abVote)return annibale_?uint32_t(bus):bus|A830_HFI_BW_NO_AB;
    const uint32_t ddr=bus<table_.ddrLevels?table_.ddrKbps[bus]:0;
    return abQuantize(uint32_t(uint64_t(ddr)*A830_DDR_CHANNELS*busyPermille/1000),table_.ddrKbps[table_.ddrLevels-1])|bus;
}

void A830Dcvs::acknowledgeVote(uint8_t &level,uint8_t &bus)
{
    if(config_.qualificationR3b && ops_.qualificationAck)ops_.qualificationAck(ops_.context,level,bus);
    power_->noteVoted(level,bus);
#ifdef ADRENO830_MACOS
    if(activeIdleFloor_ && level>=activeIdleFloor_)power_->disarmActiveIdleVote();
#endif
}

void A830Dcvs::reportQualificationVoteFault(uint8_t level,uint8_t bus,IOReturn result)
{
    power_->setTarget(1,2);
    if(ops_.qualificationFault)ops_.qualificationFault(ops_.context,level,bus,result);
    else {recovery_->closeQualification();recovery_->report(A830FaultHfi,uint32_t(result));}
}

#ifdef ADRENO830_MACOS
bool A830Dcvs::activeIdleDue(uint64_t now) const
{
    if(!activeIdleQuietSince_ || now<ms(config_.idleMs))return false;
    const uint64_t latest=now-ms(config_.idleMs);
    return activeIdleQuietSince_<=latest && power_->lastActivityNs()<=latest &&
           __atomic_load_n(&lastSubmitNs_,__ATOMIC_ACQUIRE)<=latest;
}

IOReturn A830Dcvs::restoreActiveIdle()
{
    if(recovery_->pending() || recovery_->lost())return A830ReturnNotResponding;
    const uint64_t thermal=ops_.qualificationThermal?ops_.qualificationThermal(ops_.context):0;
    uint8_t level=min8(activeIdleFloor_,(thermal&(1ull<<40))?max8(1,uint8_t(thermal)):1);
    if(const uint32_t cap=boostCap(env_.nowNs(env_.context)))level=min8(level,levelAtMost(cap));
    uint8_t bus=table_.levels[level-1].bus;
    power_->limitQualification(level,bus,A830ExitContext::Dcvs);
    if(power_->qualificationBlocked())return A830ReturnNotResponding;
    if(power_->votedLevel()>=level) {
        if(power_->votedLevel()>=activeIdleFloor_)power_->disarmActiveIdleVote();
        return kIOReturnSuccess;
    }
    const IOReturn result=ops_.perfVote(ops_.context,level,voteBandwidth(bus,0));
    if(result==kIOReturnSuccess) {
        acknowledgeVote(level,bus);
        __atomic_fetch_add(&stats_.votes,1u,__ATOMIC_RELAXED);
        adreno830_status_add32(&adreno830_status.votes,1);
        return power_->qualificationBlocked() || recovery_->pending()?A830ReturnNotResponding:kIOReturnSuccess;
    }
    __atomic_fetch_add(&stats_.voteFailures,1u,__ATOMIC_RELAXED);
    adreno830_status_add32(&adreno830_status.vote_failures,1);
    power_->blockQualification(true);
    power_->latchQualification();
    reportQualificationVoteFault(level,bus,result);
    return A830ReturnNotResponding;
}
#endif

void A830Dcvs::vote(uint64_t now,uint8_t level,uint8_t base,uint32_t busyPermille,bool idleMin)
{
    uint8_t bus=busOf(level);
    power_->limitQualification(level,bus,A830ExitContext::Dcvs);
    if(!level || level>table_.count)return;
    if(stopped_) {
        /* gpu-nolatch (the owner 12-01: no permanent GPU locks): annibale's stop is no longer for the boot. After
         * VoteStopRetryNs the vote path tries again: a GMU that acknowledges once more resumes the changes, one that
         * fails again re-stops for another delay (the same one-unacknowledged-vote cost the stop was introduced for). */
        if(now-stoppedAtNs_<VoteStopRetryNs)return;
        stopped_=false;
    }
    /* A restart may replay or accept work before another governor tick. Keep M9 at the capped demand floor during active idle. */
#ifdef ADRENO830_MACOS
    if(idleMin) {const uint8_t target=min8(floor_,ceiling());power_->setTarget(target,busOf(target));}
    else
#else
    (void)idleMin;
#endif
    // A frame belongs only to the active GMU. A restart can precede
    // our next tick, so never publish that transient floor as the M9 target.
    if(base<level)power_->setTarget(base,busOf(base));
    else power_->setTarget(level,bus);
    const bool force=config_.qualification607 && __atomic_exchange_n(&forceVote_,false,__ATOMIC_ACQ_REL);
#ifdef ADRENO830_MACOS
    if(!activeIdleFloor_ && level==level_ && bus==bus_ && !force)return;
#else
    if(level==level_ && bus==bus_ && !force)return;
#endif
    if(now<retryAt_)return;
    uint32_t bw=voteBandwidth(bus,busyPermille);
    power_->lock();
    IOReturn result=A830ReturnNotResponding;
    /* Under the mutex no power transition runs; only an Active GMU takes a vote (asleep: target recorded above). */
    const bool active=power_->phase()==A830PowerActive && !power_->qualificationBlocked();
    if(active) {
        // Recheck the independent heartbeat's cap after acquiring the mutex.
        uint8_t boundedBus=bus;
        power_->limitQualification(level,boundedBus,A830ExitContext::Dcvs);
        if(boundedBus!=bus) {bus=boundedBus;bw=annibale_?uint32_t(bus):bus|A830_HFI_BW_NO_AB;}
#ifdef ADRENO830_MACOS
        if(activeIdleFloor_) {
            syncVoted(now);
            if(idleMin && !power_->armActiveIdleVote(now-ms(config_.idleMs))) {power_->unlock();return;}
            if(level==level_ && bus==bus_ && !force) {
                if(level>=activeIdleFloor_)power_->disarmActiveIdleVote();
                power_->unlock();return;
            }
        }
#endif
        if(!power_->qualificationBlocked())result=ops_.perfVote(ops_.context,level,bw);
        else {power_->unlock();return;}
    }
    if(active && result==kIOReturnSuccess)acknowledgeVote(level,bus);
#ifdef ADRENO830_MACOS
    if(active && activeIdleFloor_ && result!=kIOReturnSuccess)power_->blockQualification(true);
#endif
    power_->unlock();
    if(!active)return;
    if(config_.qualification607 && result==kIOReturnSuccess && recovery_->pending()) {
        account(env_.nowNs(env_.context));level_=0;bus_=0;
        recovery_->runPending();haveSample_=false;
        if(!recovery_->lost()) {level_=power_->votedLevel();bus_=power_->votedBus();policy_=level_;}
        lastAccount_=env_.nowNs(env_.context);return;
    }
    if(result!=kIOReturnSuccess) {
        __atomic_fetch_add(&stats_.voteFailures,1u,__ATOMIC_RELAXED);
        adreno830_status_add32(&adreno830_status.vote_failures,1);
        if(config_.qualification607) {
            const uint64_t failed=env_.nowNs(env_.context);
            account(failed);level_=0;bus_=0; // hardware frequency is UNKNOWN until strict off + a fresh M9 succeeds
            power_->latchQualification();
            updateWakeTargets();
            reportQualificationVoteFault(level,bus,result);
            // HFI and power locks are both released. Do not wait for another service/status tick.
            recovery_->runPending();
            haveSample_=false;
            if(!recovery_->lost()) {level_=power_->votedLevel();bus_=power_->votedBus();policy_=level_;}
            lastAccount_=env_.nowNs(env_.context);
            return;
        }
        if(annibale_) {
            /* annibale (kernel-sequences 13): a vote the GMU did not acknowledge ends the frequency changes (gpu-nolatch:
             * for VoteStopRetryNs, then the path above retries); the GPU keeps the level it acknowledged last, and so does
             * the next GMU start (HFI M9 of the target). */
            stopped_=true;stoppedAtNs_=now;stats_.votesStopped=true;
            power_->setTarget(level_,bus_);
            return;
        }
        retryAt_=now+ms(config_.voteRetryMs);   /* keep the current level; try again later */
        return;
    }
    account(now);
    level_=level;bus_=bus;
    __atomic_fetch_add(&stats_.votes,1u,__ATOMIC_RELAXED);
    adreno830_status_add32(&adreno830_status.votes,1);
}

void A830Dcvs::sampleThermal(uint64_t now)
{
    if(config_.qualificationR3b) {
        const uint64_t s=ops_.qualificationThermal?ops_.qualificationThermal(ops_.context):0;
        thermalCeiling_=(s&(1ull<<40))?uint8_t(s):1;
        hot_=false;stats_.thermalHot=false;
        stats_.tempDeci=int16_t(s>>8);stats_.filteredDeci=int16_t(s>>24);
        stats_.thermalCeiling=thermalCeiling_;stats_.limiting=thermalCeiling_<knobCeiling_;
        thermal_.last_deci=stats_.tempDeci;thermal_.ever_valid=(s&(1ull<<40))!=0;
        thermal_.zone=thermal_.ever_valid?Sm8750ThermalNormal:Sm8750ThermalUnknown;
        if(stats_.tempDeci>thermal_.peak_deci)thermal_.peak_deci=stats_.tempDeci;
        stats_.zone=uint8_t(thermal_.zone);publishThermal(true);return;
    }
    Sm8750TsensSample sample;
    const int read=Sm8750TsensReadGpu(tsens_,&sample);
    /* gpu-thermal-latch: this thread's per-zone view (Sm8750TsensZonesFilter): a zone that stops reading keeps its last value
     * for the staleness bound, then is "no data" unless it was last seen at 60 C or more; the R3b raw exit and the rules
     * below take the filtered sample. Without the filter one dead gpuss zone held the annibale 160 MHz hold for the boot. */
    Sm8750TsensZonesFilter(&zones_,now,&sample,&sample);
    stats_.faultedZones=uint8_t(zones_.excluded);stats_.missingZones=uint8_t(zones_.missing);
    stats_.zoneEpisodes=zones_.episodes;stats_.zoneExclusions=zones_.exclusions;
    if(ops_.qualificationSample)ops_.qualificationSample(ops_.context,now,&sample);
    bool sensorFault=false;
#ifdef ADRENO830_MACOS
    sensorFault=!Sm8750TsensZonesUsable(&sample);
    for(unsigned i=0;i<Sm8750TsensGpuSensors;++i)
        if((sample.valid&(1u<<i)) && (sample.deci[i]<-400 || sample.deci[i]>1250))sensorFault=true;
#endif
    // Only a complete sample can update or release a previously hot zone.
    // A surviving VALID hotspot can still enter the critical zone on a fault.
    if(!sensorFault)Sm8750ThermalUpdate(&thermal_,read,&sample);
    else if(sample.valid && sample.max_deci>=Sm8750ThermalCriticalDeci)thermal_.zone=Sm8750ThermalCritical;
    if(thermal_.ever_valid)stats_.tempDeci=thermal_.last_deci;
    stats_.zone=sensorFault?uint8_t(Sm8750ThermalUnknown):uint8_t(thermal_.zone);
    const bool wasLimiting=thermalCeiling_<knobCeiling_;
    if(annibale_) {
        /* annibale (kernel-sequences 13, K90's processor rule applied to the GPU): hot at 70 C or without a usable reading
         * cool again only below 60 C; hot holds 160 MHz, down at once and back at once. */
        if(sensorFault || thermal_.zone==Sm8750ThermalUnknown || thermal_.last_deci>=config_.annibaleHotDeci)hot_=true;
        else if(thermal_.last_deci<config_.annibaleCoolDeci)hot_=false;
        stats_.thermalHot=hot_;
        thermalCeiling_=hot_?levelAtMost(config_.annibaleHotKhz):table_.count;
    } else if(sensorFault) {
        const bool critical=thermal_.zone==Sm8750ThermalCritical;
        thermalCeiling_=min8(thermalCeiling_,critical?emergencyLevel_:unreadableLevel_);
        coolSince_=0;
        if(critical) {
            if(!emergency_) {emergency_=true;++stats_.emergencies;}
            recoverAt_=now+ms(config_.thermalRecoverMs);
        }
    } else {
        thermalLoop(now);
    }
    if(!wasLimiting && thermalCeiling_<knobCeiling_)++stats_.thermalCaps;
    stats_.filteredDeci=filterValid_?filtered16_/16:0;stats_.trend=trend_;stats_.emergency=emergency_;
    stats_.limiting=!sensorFault && thermal_.zone!=Sm8750ThermalUnknown && thermalCeiling_<knobCeiling_;
    updateWakeTargets();
    publishThermal(!sensorFault);
}

void A830Dcvs::thermalLoop(uint64_t now)
{
    if(thermal_.zone==Sm8750ThermalUnknown) {
        /* No usable reading (never, or Sm8750ThermalInvalidLimit windows in a row): 607 MHz for as long as that lasts (down at
         * once, back up from an emergency one level per 500 ms); the loop starts over from the next reading. */
        if(thermalCeiling_>unreadableLevel_)thermalCeiling_=unreadableLevel_;
        else if(thermalCeiling_<unreadableLevel_ && now>=recoverAt_) {
            ++thermalCeiling_;recoverAt_=now+ms(config_.thermalRecoverMs);
        }
        filterValid_=emergency_=lastRawValid_=false;trend_=0;coolSince_=0;
        return;
    }
    const int32_t deci=thermal_.last_deci,target=config_.thermalTargetDeci,cool=target-config_.thermalBandDeci;
    const bool filterValidBefore=filterValid_;
    if(!filterValid_) {
        filtered16_=trendRef16_=deci*16;trendAt_=now;trend_=0;filterValid_=true;coolSince_=0;
        /* First reading: well below the target nothing has to be held back (the top at once); otherwise the loop works from
         * the ceiling in effect. */
        if(deci<=cool && thermal_.zone!=Sm8750ThermalCritical)thermalCeiling_=table_.count;
    } else {
        filtered16_+=(deci*16-filtered16_)/4;
    }
    const int32_t filtered16=filtered16_;
    bool decide=false;
    if(now-trendAt_>=ms(config_.thermalTrendMs)) {
        /* The trend of the filtered reading over the window that ends now; one down decision per window. */
        const int32_t delta=filtered16-trendRef16_,dead=config_.thermalTrendDeci*16;
        trend_=int8_t(delta>dead?1:delta<-dead?-1:0);
        trendRef16_=filtered16;trendAt_=now;
        decide=true;
    }
    /* Emergency: the critical zone (105 C on the hottest reading, left below 100 C) drops at once and holds. */
    if(thermal_.zone==Sm8750ThermalCritical) {
        if(!emergency_) {emergency_=true;++stats_.emergencies;}
        if(thermalCeiling_>emergencyLevel_)thermalCeiling_=emergencyLevel_;
        coolSince_=0;recoverAt_=now+ms(config_.thermalRecoverMs);
        lastRawDeci_=deci;lastRawValid_=true;
        return;
    }
    emergency_=false;
    /* Stock step_wise (smooth-1220 round 7; android-ref 05-live.dtb: gpuss-0..7 passive at 95 C / 5 C hysteresis, 4 ms passive
     * polling, the GPU cooling device over all its states; GKI 6.6 gov_step_wise): at or above the stock 95 C trip and rising on the
     * raw hottest reading, one level down per sample, down to the lowest level (the 525 MHz loop floor does not bind here); at or
     * above it and not rising, hold (no recovery). The trip is absolute: pagani-gpu-ttarget cannot move it up. The filtered 500 ms
     * rule on the target below stays as well. */
    const bool rawHot=deci>=A830StockGpuTripDeci,rawRising=lastRawValid_ && deci>lastRawDeci_;
    lastRawDeci_=deci;lastRawValid_=true;
    if(rawHot && (rawRising || !filterValidBefore)) {
        const uint8_t ceiling=min8(thermalCeiling_,knobCeiling_);
        if(ceiling>1) {thermalCeiling_=uint8_t(ceiling-1);++stats_.thermalDowns;}
        coolSince_=0;
        return;
    }
    if(thermalCeiling_<thermalFloor_ && !rawHot) {
        /* Back from an emergency: up to the floor one level per 500 ms; below it the desktop is not fluid. */
        if(now>=recoverAt_) {++thermalCeiling_;recoverAt_=now+ms(config_.thermalRecoverMs);++stats_.thermalUps;}
        coolSince_=0;
        return;
    }
    if(filtered16<=cool*16) {
        /* At least 5 C below the target: up one level per 2 s of it (beyond the knob/ACD ceiling the steps change nothing). */
        if(!coolSince_)coolSince_=now;
        else if(now-coolSince_>=ms(config_.thermalUpMs) && thermalCeiling_<table_.count) {
            ++thermalCeiling_;coolSince_=now;++stats_.thermalUps;
        }
        return;
    }
    coolSince_=0;
    if(decide && filtered16>target*16 && trend_>=0) {
        /* Above the target and not falling: one level down from the ceiling in effect, never below the floor. */
        const uint8_t ceiling=min8(thermalCeiling_,knobCeiling_);
        if(ceiling>thermalFloor_) {thermalCeiling_=uint8_t(ceiling-1);++stats_.thermalDowns;}
    }
}

bool A830Dcvs::thermalPressure() const
{
    return !annibale_ && filterValid_ && filtered16_>=(config_.thermalTargetDeci-config_.thermalBandDeci)*16;
}

void A830Dcvs::publishThermal(bool active)
{
    uint32_t flags=0;
    if(active && thermal_.zone!=Sm8750ThermalUnknown) {
        flags|=A830ThermalValid;
        if(thermalCeiling_<knobCeiling_)flags|=A830ThermalLimiting;
        if(thermal_.zone==Sm8750ThermalCritical)flags|=A830ThermalEmergency;
    }
    const int32_t deci=thermal_.ever_valid?thermal_.last_deci:0;
    __atomic_store_n(&published_,uint32_t(uint16_t(int16_t(deci)))|flags<<16,__ATOMIC_RELEASE);
}

int32_t A830Dcvs::thermalState(uint32_t *flags) const
{
    const uint32_t word=__atomic_load_n(&published_,__ATOMIC_ACQUIRE);
    if(flags)*flags=word>>16;
    return int16_t(uint16_t(word));
}

void A830Dcvs::periodic(uint64_t now)
{
    const bool active=power_->phase()==A830PowerActive;
    /* Residency of the last window (10 s) in permille, by GMU level. */
    account(now);
    if(now-residencyStart_>=ms(config_.residencyMs)) {
        uint64_t total=0;
        for(const uint64_t ns:residencyNs_)total+=ns;
        for(unsigned i=0;i<=Adreno830LevelMax;++i) {
            stats_.residency[i]=total?uint32_t(residencyNs_[i]*1000/total):0;
            residencyNs_[i]=0;
        }
        residencyStart_=now;
    }
    stats_.busyPermille=uint16_t(statusNs_?statusBusyNs_*1000/statusNs_:0);
    statusBusyNs_=statusNs_=0;
    stats_.level=level_;stats_.bus=bus_;stats_.floor=floor_;stats_.ceiling=ceiling();stats_.thermalCeiling=thermalCeiling_;
    /* Underruns (5.3.6): growth -> host DDR floor up to level 6 (when it is lower) and, when it keeps growing, bus-max. */
    const uint32_t total=__atomic_load_n(&underrunTotal_,__ATOMIC_RELAXED);
    if(total!=seenUnderruns_) {
        stats_.underruns=total;
        __atomic_store_n(&adreno830_status.underruns,total,__ATOMIC_RELAXED);
        seenUnderruns_=total;
        underrunAt_=now;
        ++underrunStreak_;
        const uint32_t raised=table_.ddrKbps[config_.underrunFloorLevel];
        if(ops_.hostDdr && !floorRaised_ && config_.hostFloorKbps<raised &&
           ops_.hostDdr(ops_.context,raised)==kIOReturnSuccess) {
            floorRaised_=true;
            ++stats_.floorRaises;
        }
        if(underrunStreak_>=2 && !busMax_) {busMax_=true;++stats_.busMaxEntries;}
    } else {
        underrunStreak_=0;
        if(underrunAt_ && now-underrunAt_>=ms(config_.underrunHoldMs)) {
            underrunAt_=0;
            busMax_=false;
            if(floorRaised_ && ops_.hostDdr && ops_.hostDdr(ops_.context,config_.hostFloorKbps)==kIOReturnSuccess)
                floorRaised_=false;
        }
    }
    if(ops_.memoryRow) {
        uint32_t pool=0,used=0,imports=0,coherent=0;
        ops_.memoryRow(ops_.context,&pool,&used,&imports,&coherent);
        adreno830_status_memory(pool,used,imports,coherent);
    }
    /* The ring's queue over this period (4.13.5): stored only, the DCVS row below (asleep: the next publish) shows it. */
    if(ops_.queueRow)ops_.queueRow(ops_.context);
    if(!active)return;   /* asleep: the SLP row is A830PowerState's; no CX register may be read */
    if(ops_.pollFaults && power_->accessBegin(false)) {
        ops_.pollFaults(ops_.context);
        power_->accessEnd(false);
    }
    uint16_t residency[Adreno830LevelMax];
    for(unsigned i=0;i<table_.count;++i)residency[i]=uint16_t(stats_.residency[i+1]);
    if(thermal_.ever_valid)adreno830_status_temperature(stats_.tempDeci);   /* " <t>C" at the end of the RUN row */
    if(!annibale_) {   /* the design loop on the DCVS row: " T<target><trend>", "!" in an emergency */
        const uint32_t trend=!filterValid_?A830StatusTrendNone:trend_>0?A830StatusTrendRising:trend_<0?A830StatusTrendFalling
                                                                                                      :A830StatusTrendSteady;
        adreno830_status_thermal(config_.thermalTargetDeci,trend,emergency_?A830StatusThermalEmergency:0u);
    }
    adreno830_status_dcvs(khz(level_)/1000,stats_.busyPermille,level_,bus_,khz(floor_)/1000,khz(ceiling())/1000,1,table_.count,
                          residency);
}

/* ---- C hooks ------------------------------------------------------------------------------------------------------ */

#ifdef ADRENO830_MACOS
extern "C" bool adreno830_dcvs_display_bound(void)
{
    return __atomic_load_n(&gDisplayBoundEnabledAtNs,__ATOMIC_ACQUIRE)!=0;
}

extern "C" void adreno830_dcvs_set_display_bound(uint64_t enabledAtNs)
{
    __atomic_store_n(&gDisplayBoundEnabledAtNs,enabledAtNs,__ATOMIC_RELEASE);
}

extern "C" void adreno830_dcvs_display_activity(uint64_t nowNs)
{
    __atomic_store_n(&gDisplayActivityNs,nowNs,__ATOMIC_RELEASE);
}
#endif

extern "C" void adreno830_dcvs_vsync(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteVsync();
}

extern "C" void adreno830_dcvs_late_frame(uint32_t late_us)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteLateFrame(late_us);
}

extern "C" void adreno830_dcvs_fence_deadline(uint32_t fence,uint64_t deadline_ns)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteFenceDeadline(fence,deadline_ns);
}

extern "C" void adreno830_dcvs_set_deadline_boost(uint32_t enabled)
{
    uint64_t previous=__atomic_load_n(&gDeadlineBoostGeneration,__ATOMIC_ACQUIRE);
    const uint64_t on=enabled?1u:0u;
    while((previous&1u)!=on &&
          !__atomic_compare_exchange_n(&gDeadlineBoostGeneration,&previous,(previous+1u),false,
                                       __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {}
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->deadlineBoostChanged();
}

extern "C" uint32_t adreno830_dcvs_deadline_boost_enabled(void)
{
    return uint32_t(__atomic_load_n(&gDeadlineBoostGeneration,__ATOMIC_ACQUIRE)&1u);
}

extern "C" int adreno830_dcvs_set_input_floor(uint32_t mhz)
{
    if(mhz && (mhz<160 || mhz>1100))return -2;
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    if(!dcvs)return -1;
    dcvs->setInputFloor(mhz*1000u);
    return 0;
}

extern "C" int adreno830_dcvs_boost(uint32_t mhz_or_level,uint32_t hold_ms)
{
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    if(!dcvs)return -1;
    uint32_t khz=0;
    if(mhz_or_level && mhz_or_level<=Adreno830LevelMax)khz=dcvs->khz(uint8_t(mhz_or_level));
    else if(mhz_or_level)khz=mhz_or_level*1000u;
    dcvs->requestBoost(khz,hold_ms);
    return 0;
}

extern "C" int adreno830_dcvs_boost_capped(uint32_t mhz_or_level,uint32_t hold_ms,uint32_t cap_mhz)
{
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    if(!dcvs)return -1;
    if(cap_mhz && (cap_mhz<160 || cap_mhz>1100))return -2;
    uint32_t khz=0;
    if(mhz_or_level && mhz_or_level<=Adreno830LevelMax)khz=dcvs->khz(uint8_t(mhz_or_level));
    else if(mhz_or_level)khz=mhz_or_level*1000u;
    dcvs->requestBoost(khz,hold_ms,cap_mhz*1000u);
    return 0;
}

extern "C" uint32_t adreno830_dcvs_boost_requests(void)
{
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    return dcvs?__atomic_load_n(&dcvs->stats().boostRequests,__ATOMIC_RELAXED):0;
}

extern "C" int adreno830_dcvs_busy(uint64_t out[6])
{
    for(unsigned i=0;i<6;++i)out[i]=0;
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    if(!dcvs)return -1;
    const A830DcvsStats &s=dcvs->stats();
    out[0]=__atomic_load_n(&s.busyNs,__ATOMIC_RELAXED);out[1]=__atomic_load_n(&s.lowBusyNs,__ATOMIC_RELAXED);
    out[2]=dcvs->submissions();out[3]=__atomic_load_n(&s.burstStarts,__ATOMIC_RELAXED);
    out[4]=__atomic_load_n(&s.lowSubmits,__ATOMIC_RELAXED);out[5]=__atomic_load_n(&s.burstTops,__ATOMIC_RELAXED);
    return 0;
}

extern "C" int adreno830_dcvs_boosts(uint64_t out[9])
{
    for(unsigned i=0;i<9;++i)out[i]=0;
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    if(!dcvs)return -1;
    const A830DcvsStats &s=dcvs->stats();
    out[0]=__atomic_load_n(&s.wakeBoosts,__ATOMIC_RELAXED);out[1]=__atomic_load_n(&s.touchBoosts,__ATOMIC_RELAXED);
    out[2]=__atomic_load_n(&s.lateBoosts,__ATOMIC_RELAXED);out[3]=__atomic_load_n(&s.deadlineBoosts,__ATOMIC_RELAXED);
    out[4]=__atomic_load_n(&s.sustainHolds,__ATOMIC_RELAXED);out[5]=__atomic_load_n(&s.resumes,__ATOMIC_RELAXED);
    out[6]=__atomic_load_n(&s.windows,__ATOMIC_RELAXED);
    out[7]=__atomic_load_n(&s.upJumps,__ATOMIC_RELAXED);out[8]=__atomic_load_n(&s.upJumpsHeld,__ATOMIC_RELAXED);
    return 0;
}

#ifdef ADRENO830_MACOS
/* PianoThermal reads one snapshot even if several DCVS windows closed since its last poll. */
extern "C" uint64_t adreno830_dcvs_load()
{
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    return dcvs?dcvs->gpuLoad():0;
}
#endif

extern "C" int adreno830_dcvs_set_ac_floor(uint32_t mhz)
{
    if(mhz && (mhz<222 || mhz>1100))return -2;
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    if(!dcvs)return -1;
    if(dcvs->acFloor()!=mhz*1000u)dcvs->setAcFloor(mhz*1000u);
    return 0;
}

extern "C" uint32_t adreno830_dcvs_ac_floor(void)
{
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    return dcvs?dcvs->acFloor()/1000u:0;
}

extern "C" int adreno830_dcvs_set_ac_idle_hold(uint32_t hold_ms)
{
    if(hold_ms>2000)return -2;
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    if(!dcvs)return -1;
    dcvs->setAcIdleHold(hold_ms);
    return 0;
}

extern "C" uint32_t adreno830_dcvs_ac_idle_hold(void)
{
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    return dcvs?dcvs->acIdleHold():0;
}

extern "C" uint32_t adreno830_dcvs_input_floor(void)
{
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    return dcvs?dcvs->inputFloor()/1000u:0;
}

extern "C" void adreno830_dcvs_underruns(uint32_t total)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteUnderruns(total);
}

extern "C" void adreno830_dcvs_submit(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteSubmit();
}

extern "C" void adreno830_dcvs_park(void)
{
    __atomic_store_n(&gParkRequested,true,__ATOMIC_SEQ_CST);
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_SEQ_CST))dcvs->park();
}

extern "C" bool adreno830_dcvs_park_requested(void)
{
    return __atomic_load_n(&gParkRequested,__ATOMIC_SEQ_CST);
}

#ifdef ADRENO830_MACOS
/* UniXNU-piano (A830Dcvs.h): stored for the service tick, which this wakes once the DCVS runs. */
extern "C" void adreno830_dcvs_set_ceiling(uint32_t khz)
{
    if(__atomic_exchange_n(&gExternalCeilingKhz,khz,__ATOMIC_ACQ_REL)==khz)return;
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteCeiling();
}
#endif

/* PaganiArmCpu's governor (pagani-cpufreq=2) reads these from its own thread every 20 ms; ArmCpu.cpp has weak defaults. */
extern "C" int32_t adreno830_thermal_state(uint32_t *flags)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))return dcvs->thermalState(flags);
    if(flags)*flags=0;
    return 0;
}

extern "C" uint32_t adreno830_cpu_hint(void)
{
    return uint32_t(__atomic_load_n(&adreno830_status.submits,__ATOMIC_RELAXED));
}

extern "C" void pagani_display_vsync(uint64_t,uint64_t)
{
    adreno830_dcvs_vsync();
}

extern "C" void pagani_display_late(uint64_t late_ns)
{
    const uint64_t late_us=late_ns/1000;
    adreno830_dcvs_late_frame(late_us>0xFFFFFFFFull?0xFFFFFFFFu:uint32_t(late_us));
}

extern "C" void pagani_display_underrun(uint32_t total)
{
    adreno830_dcvs_underruns(total);
}
