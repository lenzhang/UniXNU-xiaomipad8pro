/* SPDX-License-Identifier: MIT */
// Input event pre-wake and boost (noteInput, inputEvents, piano-gpu-boost param1 = 0 as input) adapt
// Snapdragon8Elite-Hackintosh drivers/PianoA830/adreno830/A830Dcvs.cpp at 7e83fa0 (commit ab5a122; MIT). See package/PianoA830/NOTICE.
#include "A830Dcvs.h"
#include "A830FrameTrace.h"
#include "A830Idle.h"
#include "A830Profile.h"
#include "A830Regs.h"
#include "Adreno830Status.h"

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
A830Dcvs *gDcvs;
bool gParkRequested;  // The critical park may arrive before S5 or before the DCVS starts.
#ifdef ADRENO830_MACOS
uint32_t gExternalCeilingKhz;   /* UniXNU-piano: adreno830_dcvs_set_ceiling's kHz (any thread), read by init and the service tick */
#endif

constexpr uint32_t gmuReg(uint32_t dword) {return A830_GMU_REG_BYTE(dword);}
/* 19.2 MHz XO ticks to ns: 1e9 / 19.2e6 = 625 / 12. */
constexpr uint64_t ticksToNs(uint64_t ticks) {return ticks*625/12;}
static_assert(ticksToNs(A830_XO_HZ)==NsPerS,"XO tick length");

uint64_t ms(uint32_t value) {return uint64_t(value)*NsPerMs;}
uint8_t max8(uint8_t a,uint8_t b) {return a>b?a:b;}
uint8_t min8(uint8_t a,uint8_t b) {return a<b?a:b;}

bool fencePassed(uint32_t done,uint32_t fence) {return int32_t(done-fence)>=0;}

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
    if(!config.windowMs || config.initialLevel<1 || config.initialLevel>table.count ||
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
    governor_=A830Governor{};
    policy_=level_;levelSince_=0;refusedLevel_=refusedBus_=0;refusedWindow_=0;
    haveSample_=false;lastBusyPermille_=0;khzNs_=0;idle_=waits_=false;
    touchUntil_=0;touchPrimed_=false;inputEvents_=inputSeen_=0;
    submits_=seenSubmits_=windowSubmits_=underrunTotal_=seenUnderruns_=0;
    lastSubmitNs_=frameDone_=0;reported_=0;
    for(FrameSlot &slot:frames_)slot={};
    boostKhz_=boostCapKhz_=0;boostUntilNs_=boostCapUntilNs_=0;
    seenSeqno_=power->submittedSeqno();hookedSubmits_=0;
    nextStatus_=nextWatchdog_=0;residencyStart_=lastAccount_=0;statusBusyNs_=statusNs_=0;
    for(auto &ns:residencyNs_)ns=0;
    underrunStreak_=0;underrunAt_=0;busMax_=floorRaised_=false;
#ifdef ADRENO830_MACOS
    gpuLoadHistory_.reset();
    __atomic_store_n(&gpuLoad_,0ull,__ATOMIC_RELAXED);
    activeIdleFloor_=config.activeIdleMin && config.governor && config.qualification607 && config.qualificationR3b &&
                     (floor_==2 || floor_==3) && khz(1)==160000 && khz(2)==222000 && khz(3)==342000?floor_:0;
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
    lastAccount_=residencyStart_=levelSince_=now;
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
        vote(now,fixedLevel(),0);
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
    const uint8_t submit=min8(max8(levelAtLeast(governor_.khz()),floor_),top);
    const uint8_t touch=min8(max8(levelAtLeast(config_.touchBoostKhz),floor_),top);
    power_->setWakeTargets(submit,busOf(submit),touch,busOf(touch));
}

/* ---- hooks -------------------------------------------------------------------------------------------------------- */

void A830Dcvs::noteSubmit()
{
    const uint64_t now=env_.nowNs(env_.context);
    /* Publish the time before the count. Otherwise a tick can consume the new count, find the old time
     * idle and ignore the wake because seenSubmits_ already includes this submission. */
    const uint64_t previous=__atomic_exchange_n(&lastSubmitNs_,now,__ATOMIC_ACQ_REL);
    __atomic_fetch_add(&submits_,1u,__ATOMIC_SEQ_CST);
    /* One inside a burst at the lowest level is a frame demand did not cover (machdep.piano_gpu_busy). */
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
    if(__atomic_load_n(&idle_,__ATOMIC_SEQ_CST) || __atomic_load_n(&waits_,__ATOMIC_SEQ_CST))env_.wake(env_.context);
}

bool A830Dcvs::inputAllowed() const
{
#ifdef ADRENO830_MACOS
    if(power_->suspended() || power_->systemSleeping())return false;
    /* The board knows the panel now. darkPark() is this thread's own state, which leaves only at its next look after the panel lit. */
    if(ops_.inputAllowed?!ops_.inputAllowed():darkPark())return false;
#endif
    return !power_->screenOff();
}

void A830Dcvs::noteInput()
{
    if(!inputAllowed())return;
    __atomic_fetch_add(&inputEvents_,1u,__ATOMIC_RELEASE);
    env_.wake(env_.context);
}

void A830Dcvs::noteFenceDeadline(uint32_t fence,uint64_t due,uint64_t period)
{
    /* A swap that shows no new work of the GPU's (a cursor, a repeated frame) asks nothing of its clock. */
    if(!fence || __atomic_exchange_n(&reported_,fence,__ATOMIC_ACQ_REL)==fence)return;
    for(FrameSlot &slot:frames_) {
        uint32_t expected=FrameFree;
        if(!__atomic_compare_exchange_n(&slot.state,&expected,uint32_t(FrameWriting),false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))continue;
        slot.fence=fence;slot.due=due;slot.period=period;
        __atomic_store_n(&slot.state,uint32_t(FrameWaiting),__ATOMIC_RELEASE);
        return;
    }
}

void A830Dcvs::takeFrames()
{
    for(;;) {
        FrameSlot *oldest=nullptr;
        for(FrameSlot &slot:frames_) {
            if(__atomic_load_n(&slot.state,__ATOMIC_ACQUIRE)!=FrameWaiting)continue;
            /* Asked after the slot was read: its fence was issued before the report. One that was not is no job's. */
            bool issued=false;
            const bool passed=ops_.fence && ops_.fence(ops_.context,slot.fence,&issued);
            if(!issued)__atomic_store_n(&slot.state,uint32_t(FrameFree),__ATOMIC_RELEASE);
            else if(passed && (!oldest || !fencePassed(slot.fence,oldest->fence)))oldest=&slot;
        }
        if(!oldest)return;
        const FrameSlot frame=*oldest;
        __atomic_store_n(&oldest->state,uint32_t(FrameFree),__ATOMIC_RELEASE);
        const uint32_t hz=frame.period || !ops_.panelHz?0:ops_.panelHz(ops_.context);
        const uint64_t period=hz?NsPerS/hz:frame.period;
        uint64_t since=0,done=0;
        if((!frame.due || period) && ops_.ran && ops_.ran(ops_.context,frame.fence,&since,&done))noteFrame(since,done,frame.due,period);
    }
}

void A830Dcvs::noteFrame(uint64_t since,uint64_t done,uint64_t due,uint64_t period)
{
    governor_.shown(done);
    if(!due)return;
    __atomic_fetch_add(&stats_.frames,1u,__ATOMIC_RELAXED);
    if(done>due)__atomic_fetch_add(&stats_.lateFrames,1u,__ATOMIC_RELAXED);
    /* The frame before this one was the GPU's work until then. */
    if(since<frameDone_)since=frameDone_;
    if(done>frameDone_)frameDone_=done;
    const bool two=since<levelSince_;
    const uint32_t ran=two?0:khz(level_);
    if(ran)A830_TRACE(kPianoTraceGpuFrame,ran/1000,done>since?uint32_t((done-since)/1000):0,due>since?uint32_t((due-since)/1000):0);
    governor_.frame(ran,khz(ceiling()),since,done,due,period);
}

uint32_t A830Dcvs::boostCap(uint64_t now) const
{
    const uint32_t cap=__atomic_load_n(&boostCapKhz_,__ATOMIC_ACQUIRE);
    return cap && now<__atomic_load_n(&boostCapUntilNs_,__ATOMIC_ACQUIRE)?cap:0;
}

void A830Dcvs::requestBoost(uint32_t khz,uint32_t holdMs,uint32_t capKhz)
{
    const bool isInput=(khz==0 && capKhz==0);
#ifdef ADRENO830_MACOS
    /* The ordinary contact has its own deadline (sampleTouch). Merging it into the launch floor would
     * extend it to the longer hold and publish it even if the panel went dark before this thread ran. */
    if(isInput && !holdMs) {
        if(!inputAllowed())return;
        __atomic_fetch_add(&stats_.boostRequests,1u,__ATOMIC_RELAXED);
        noteInput();
        return;
    }
#endif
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
    if(isInput)__atomic_fetch_add(&inputEvents_,1u,__ATOMIC_RELEASE);
    __atomic_fetch_add(&stats_.boostRequests,1u,__ATOMIC_RELAXED);
    env_.wake(env_.context);
}

IOReturn A830Dcvs::computeHold(uint64_t owner,uint32_t mhzOrLevel,uint32_t holdMs)
{
    if(holdMs>A830ComputeHoldMaxMs)return kIOReturnBadArgument;
    if(!mhzOrLevel || !holdMs) {releaseComputeHold(owner);return kIOReturnSuccess;}
    /* A GMU level of a longer table than this bin's is its top; MHz above every level too (levelAtLeast). */
    const uint8_t level=mhzOrLevel<=Adreno830LevelMax?min8(uint8_t(mhzOrLevel),table_.count)
                                                     :levelAtLeast(mhzOrLevel>UINT32_MAX/1000u?UINT32_MAX:mhzOrLevel*1000u);
    const IOReturn result=power_->setComputeHold(owner,level,holdMs);
    /* The service thread votes the floor now and looks again when the lease ends (serviceTick). */
    if(result==kIOReturnSuccess)env_.wake(env_.context);
    return result;
}

void A830Dcvs::releaseComputeHold(uint64_t owner)
{
    /* The OOB_GPU reference went back in the call; the floor and the idle votes follow on the service thread, now. */
    if(power_->releaseComputeHold(owner))env_.wake(env_.context);
}

void A830Dcvs::computeHoldState(A830ComputeHoldState *out) const
{
    power_->computeHoldState(out);
    out->mhz=khz(min8(uint8_t(out->level),table_.count))/1000;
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
    /* A compute hold in force (A830ComputeHold.h): its floor is in wanted(); here it counts as work for the idle states below,
     * which see none between a client's bursts. Only while the GPU is up: a lease does not keep an idle vote of a GPU asleep. */
    uint64_t holdUntil=0;
    const bool held=active && power_->computeHoldLevel(now,&holdUntil)!=0;
#ifdef ADRENO830_MACOS
    if(activeIdleFloor_) {
        if(!active || held || power_->holders() || power_->inFlight())activeIdleQuietSince_=0;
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
        /* 4. The window: while idle only with the status rows (IFPC and the sensors), the first submission wakes this thread. */
        const uint32_t submits=__atomic_load_n(&submits_,__ATOMIC_ACQUIRE);
        const bool resumed=idle_ && submits!=seenSubmits_;
        if(resumed) {
            uint32_t clock;
            measure(now,&clock);                       /* the pause is no part of the first window */
            windowSubmits_=submits;
            if(!config_.qualificationR3b)sampleThermal(now);
            __atomic_store_n(&idle_,false,__ATOMIC_RELEASE);
        }
        if(!haveSample_ || now>=windowDue())window(now);
        if(waits_ && submits!=windowSubmits_) {        /* the second frame of a burst: the resume clock again, from its start */
            governor_.resume();
            __atomic_store_n(&waits_,false,__ATOMIC_RELEASE);
        }
        __atomic_store_n(&policy_,asked(),__ATOMIC_RELEASE);
        bool idleMin=false;
#ifdef ADRENO830_MACOS
        idleMin=activeIdleFloor_ && idle_ && activeIdleDue(now);
#endif
        const uint8_t level=wanted(now,idleMin);
        if(resumed) {
            __atomic_store_n(&stats_.lastResumeLevel,level,__ATOMIC_RELAXED);
            __atomic_fetch_add(&stats_.resumes,1u,__ATOMIC_RELAXED);
        }
        vote(now,level,lastBusyPermille_,idleMin && level<floor_ && !power_->guardLimit());
        seenSubmits_=submits;
        const auto lookAt=[&](uint64_t when) {if(when>now && when<next)next=when;};
        lookAt(windowDue());
        lookAt(touchUntil_);
        lookAt(__atomic_load_n(&boostUntilNs_,__ATOMIC_ACQUIRE));
        lookAt(__atomic_load_n(&boostCapUntilNs_,__ATOMIC_ACQUIRE));
        if(held)lookAt(holdUntil);   /* the first lease's end: the floor falls back, the idle states count again */
#ifdef ADRENO830_MACOS
        if(activeIdleQuietSince_ && activeIdleFloor_) {
            const uint64_t quietSince=power_->lastActivityNs();
            const uint64_t lastSubmit=__atomic_load_n(&lastSubmitNs_,__ATOMIC_ACQUIRE);
            const uint64_t since=quietSince>activeIdleQuietSince_?quietSince:activeIdleQuietSince_;
            lookAt((since>lastSubmit?since:lastSubmit)+ms(config_.idleMs));
        }
#endif
        /* A submission that still saw the GPU busy woke nobody. */
        if((idle_ || waits_) && __atomic_load_n(&submits_,__ATOMIC_SEQ_CST)!=submits)next=now;
    } else {
        /* Asleep, or being recovered: no register, no vote. The next GMU start gets the floor or a boost still running (HFI M9;
         * A830PowerState raises it for the submission or the touch that wakes the GPU). */
        haveSample_=false;
        account(now);
        publishThermal(false);   /* no sensor read while asleep: the CPU governor sees no GPU limit */
        governor_.pause();
        __atomic_store_n(&waits_,false,__ATOMIC_RELEASE);
        __atomic_store_n(&idle_,true,__ATOMIC_RELEASE);
        __atomic_store_n(&policy_,asked(),__ATOMIC_RELEASE);
        const uint8_t level=wanted(now);
        power_->setTarget(level,busOf(level));
#ifndef ADRENO830_MACOS
        /* Asleep: look at the touch counter every window so the pre-wake hides the wake in the finger's movement (not while the
         * display is off under the screen rule: touches do not wake the GPU then, and the display's ticks wake this thread).
         * The native path is event-driven: the input request wakes this thread (piano-gpu-boost param1 = 0, noteInput). */
        if(power_->phase()==A830PowerSlumber && power_->config().touchPrewake && !power_->screenOff()) {
            const uint64_t touchNext=now+ms(config_.windowMs);
            if(touchNext<next)next=touchNext;
        }
#endif
    }
    /* 5. Hang watchdog (A830RecoveryConfig::watchdogPeriodMs) while work is in flight. */
    if(recovery_) {
        const uint64_t period=ms(recovery_->config().watchdogPeriodMs);
        if(now>=nextWatchdog_) {recovery_->watchdogTick(now);nextWatchdog_=now+period;}
        if(power_->inFlight() && nextWatchdog_<next)next=nextWatchdog_;
    }
    /* 6. Once a second: status rows, memory row, unwired fault lines, underruns. */
    if(now>=nextStatus_) {periodic(now);nextStatus_=now+ms(config_.statusMs);}
    if(nextStatus_<next)next=nextStatus_;
#ifdef ADRENO830_MACOS
    /* 7. UniXNU-piano: the idle votes (A830Idle.h), on this thread, which owns the host votes after S10. */
    uint64_t idleNext=0;
    if(ops_.idleTick) {
        const A830PowerPhase phase=power_->phase();
        const bool quiet=(phase==A830PowerActive || phase==A830PowerSlumber) && !power_->inFlight() && !power_->holders() && !held;
        if(ops_.noteLevel) {
            const bool active=phase==A830PowerActive;
            ops_.noteLevel(ops_.context,active?power_->votedLevel():uint8_t(0),active?workBandwidth():0u);
        }
        const uint32_t slumberMs=power_->liveSlumberMs();
        idleNext=ops_.idleTick(ops_.context,now,quiet,__atomic_load_n(&lastSubmitNs_,__ATOMIC_ACQUIRE));
        if(idleNext && idleNext<next)next=idleNext;
        /* The dark turn just changed the quiet time (5 s lit, 100 ms dark): step 3's deadline is the old one's. */
        if(power_->liveSlumberMs()!=slumberMs)next=now;
    }
    /* 8. Slumber has no periodic status work. Keep actual vote deadlines and sources that still require polling. */
    const bool slumbered=power_->phase()==A830PowerSlumber;
    const bool quiet=!power_->inFlight() && !power_->holders();
    /* Native input signals env_.wake, so pre-wake needs no timer even on a lit panel. */
    const uint32_t underruns=__atomic_load_n(&underrunTotal_,__ATOMIC_ACQUIRE);
    if(env_.wakeGeneration && env_.waitIfUnchanged && slumbered && quiet &&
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
    const uint32_t inputs=__atomic_load_n(&inputEvents_,__ATOMIC_ACQUIRE);
    bool changed=false;
    if(!touchPrimed_) {touchSeen_=touches;touchPrimed_=true;}
    else if(touches!=touchSeen_) {touchSeen_=touches;changed=true;}
    if(inputs!=inputSeen_) {inputSeen_=inputs;changed=true;}
    if(!changed && now>=touchUntil_)return;
    /* Recheck after dequeue: the panel may have gone dark before darkTurn runs later this tick. */
    if(!inputAllowed()) {touchUntil_=0;return;}
    if(!changed)return;
    ++stats_.touches;
    if(now>=touchUntil_)++stats_.touchBoosts;
    touchUntil_=now+ms(config_.touchHoldMs);
#ifdef ADRENO830_MACOS
    if(power_->phase()==A830PowerSlumber && power_->config().touchPrewake) {
        /* Cap both the saved GMU target and the touch target before the first wake vote. */
        updateWakeTargets();
        const uint8_t level=wanted(now);
        power_->setTarget(level,busOf(level));
    }
#endif
    power_->noteTouch();
}

uint64_t A830Dcvs::readBusy()
{
    /* High, low, high: a carry between the two halves shows as a changed high word; then the low word is re-read. */
    const uint32_t high=io_.read32(io_.context,A830PowerWinGmu,gmuReg(A8XX_GMUCX_POWER_COUNTER_XOCLK_H_0));
    uint32_t low=io_.read32(io_.context,A830PowerWinGmu,gmuReg(A8XX_GMUCX_POWER_COUNTER_XOCLK_L_0));
    const uint32_t high2=io_.read32(io_.context,A830PowerWinGmu,gmuReg(A8XX_GMUCX_POWER_COUNTER_XOCLK_H_0));
    if(high2!=high)low=io_.read32(io_.context,A830PowerWinGmu,gmuReg(A8XX_GMUCX_POWER_COUNTER_XOCLK_L_0));
    return uint64_t(high2)<<32|low;
}

void A830Dcvs::account(uint64_t now)
{
    if(now<=lastAccount_) {lastAccount_=now;return;}
    const uint8_t at=power_->phase()==A830PowerActive?level_:0;
    residencyNs_[at<=Adreno830LevelMax?at:0]+=now-lastAccount_;
    khzNs_+=khz(level_)*(now-lastAccount_);
    stats_.residencyTotalNs[at<=Adreno830LevelMax?at:0]+=now-lastAccount_;
    highStreakNs_=at>3?highStreakNs_+now-lastAccount_:0;
    l7StreakNs_=at==7?l7StreakNs_+now-lastAccount_:0;
    if(highStreakNs_>stats_.residencyHighLongestNs)stats_.residencyHighLongestNs=highStreakNs_;
    if(l7StreakNs_>stats_.residency607LongestNs)stats_.residency607LongestNs=l7StreakNs_;
    lastAccount_=now;
}

bool A830Dcvs::measure(uint64_t now,uint32_t *clock)
{
    account(now);
    const uint64_t khzNs=khzNs_,ticks=lastTicks_,from=lastSample_;
    const uint32_t epoch=lastGmuEpoch_;
    const bool had=haveSample_;
    khzNs_=0;
    haveSample_=power_->accessBegin(false);
    if(!haveSample_)return false;
    lastGmuEpoch_=power_->gmuEpoch();
    lastTicks_=readBusy();
    power_->sampleIfpc(now);
    power_->accessEnd(false);
    lastSample_=now;
    // XOCLK0 survives IFPC. A GMU restart can go unnoticed between polls, even if the new counter has overtaken the old one.
    if(!had || epoch!=lastGmuEpoch_ || now<=from || lastTicks_<ticks) {
        lastBusyPermille_=0;
#ifdef ADRENO830_MACOS
        gpuLoadHistory_.reset();
        __atomic_store_n(&gpuLoad_,0ull,__ATOMIC_RELAXED);
#endif
        return false;
    }
    const uint64_t span=now-from;
    uint64_t busyNs=ticksToNs(lastTicks_-ticks);
    if(busyNs>span)busyNs=span;
    __atomic_store_n(&stats_.busyNs,stats_.busyNs+busyNs,__ATOMIC_RELAXED);
    if(level_<=1)__atomic_store_n(&stats_.lowBusyNs,stats_.lowBusyNs+busyNs,__ATOMIC_RELAXED);
    statusBusyNs_+=busyNs;statusNs_+=span;
    lastBusyPermille_=uint32_t(busyNs*1000/span);windowBus_=bus_;
    *clock=uint32_t(khzNs/span);
#ifdef ADRENO830_MACOS
    const auto load=gpuLoadHistory_.close(now,span,busyNs,*clock,khz(table_.count));
    __atomic_store_n(&gpuLoad_,load.pack(now),__ATOMIC_RELAXED);
#endif
    return true;
}

uint64_t A830Dcvs::windowDue() const {return idle_?nextStatus_:lastSample_+ms(config_.windowMs);}

void A830Dcvs::window(uint64_t now)
{
    uint32_t clock;
    if(!measure(now,&clock))return;
    ++stats_.windows;
    sampleThermal(now);
    if(idle_)return;
    const uint64_t submitted=__atomic_load_n(&lastSubmitNs_,__ATOMIC_ACQUIRE);
    const bool flying=power_->inFlight();
    if(!flying && now>submitted && now-submitted>=ms(config_.idleMs)) {
        governor_.pause();
        __atomic_store_n(&waits_,false,__ATOMIC_RELEASE);
        updateWakeTargets();
        __atomic_store_n(&idle_,true,__ATOMIC_SEQ_CST);
        return;
    }
    takeFrames();
    const uint32_t submits=__atomic_load_n(&submits_,__ATOMIC_ACQUIRE);
    governor_.window(now,clock,lastBusyPermille_,submits!=windowSubmits_,!flying);
    windowSubmits_=submits;
    __atomic_store_n(&waits_,governor_.waits(),__ATOMIC_SEQ_CST);
}

uint8_t A830Dcvs::asked() const {return idle_?floor_:max8(levelAtLeast(governor_.khz()),floor_);}

uint8_t A830Dcvs::wanted(uint64_t now,bool idleMin) const
{
    if(!config_.governor)return fixedLevel();
    uint8_t level=idleMin?1:asked();
    if(now<touchUntil_)level=max8(level,levelAtLeast(config_.touchBoostKhz));
    if(now<__atomic_load_n(&boostUntilNs_,__ATOMIC_ACQUIRE))level=max8(level,levelAtLeast(__atomic_load_n(&boostKhz_,__ATOMIC_ACQUIRE)));
    /* A compute hold's floor (A830ComputeHold.h): a floor as the boosts are, so every ceiling below still wins. */
    if(const uint8_t hold=power_->computeHoldLevel(now))level=max8(level,min8(hold,table_.count));
    /* Clamp against one snapshot so a concurrent release cannot raise the request. */
    return min8(level,ceiling());
}

void A830Dcvs::syncVoted(uint64_t now)
{
    if(power_->votedLevel()!=level_ || power_->votedBus()!=bus_) {
        account(now);
        bus_=power_->votedBus();
        __atomic_store_n(&level_,power_->votedLevel(),__ATOMIC_RELEASE);
        levelSince_=now;
    }
}

uint32_t A830Dcvs::voteBandwidth(uint8_t bus,uint32_t busyPermille) const
{
    /* KGSL no-AB mark (design), or bus alone (annibale, section 14 row 24). */
    if(!config_.abVote)return annibale_?uint32_t(bus):bus|A830_HFI_BW_NO_AB;
    const uint32_t ddr=bus<table_.ddrLevels?table_.ddrKbps[bus]:0;
    return abQuantize(uint32_t(uint64_t(ddr)*A830_DDR_CHANNELS*busyPermille/1000),table_.ddrKbps[table_.ddrLevels-1])|bus;
}

/* The DRAM average of the last window's work, kBps over all channels, for the host's vote; 0 where the GMU's own vote carries it. */
uint32_t A830Dcvs::workBandwidth() const
{
    if(config_.abVote || windowBus_>=table_.ddrLevels)return 0;
    return uint32_t(uint64_t(table_.ddrKbps[windowBus_])*A830_DDR_CHANNELS*A830GpuDdrAvgPercent/100*lastBusyPermille_/1000);
}

void A830Dcvs::acknowledgeVote(uint8_t &level,uint8_t &bus)
{
    if(config_.qualificationR3b && ops_.qualificationAck)ops_.qualificationAck(ops_.context,level,bus);
    power_->noteVoted(level,bus);
    A830_TRACE(kPianoTraceGpuFreq,khz(level)/1000,0,level|uint32_t(bus)<<8|1u<<16);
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

void A830Dcvs::vote(uint64_t now,uint8_t level,uint32_t busyPermille,bool idleMin)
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
    power_->setTarget(level,bus);    /* sent as HFI M9 if the GMU starts before this vote goes out */
    const bool force=config_.qualification607 && __atomic_exchange_n(&forceVote_,false,__ATOMIC_ACQ_REL);
#ifdef ADRENO830_MACOS
    if(!activeIdleFloor_ && level==level_ && bus==bus_ && !force)return;
#else
    if(level==level_ && bus==bus_ && !force)return;
#endif
    /* The GMU refused this very vote: it goes again with the next window's decision, not on every tick before it. */
    if(level==refusedLevel_ && bus==refusedBus_ && stats_.windows==refusedWindow_)return;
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
        if(!recovery_->lost()) {level_=power_->votedLevel();bus_=power_->votedBus();levelSince_=env_.nowNs(env_.context);}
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
            if(!recovery_->lost()) {level_=power_->votedLevel();bus_=power_->votedBus();levelSince_=env_.nowNs(env_.context);}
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
        /* The GPU stays at the level the GMU acknowledged last (Linux a6xx_gmu_set_freq: dev_err, gmu->freq unchanged). No answer
         * at all (no ACK, a GMU fault: A830ReturnNotResponding from the perfVote op) is a GMU failure: the recovery's. An error
         * answer is logged by the op; the next window's decision votes again. */
        if(result==A830ReturnNotResponding && recovery_) {
            ++stats_.voteTimeouts;
            recovery_->report(A830FaultHfi,uint32_t(result));
            return;
        }
        refusedLevel_=level;refusedBus_=bus;refusedWindow_=stats_.windows;
        return;
    }
    refusedLevel_=refusedBus_=0;
    account(now);
    bus_=bus;
    __atomic_store_n(&level_,level,__ATOMIC_RELEASE);
    levelSince_=env_.nowNs(env_.context);   /* the GMU has it now */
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
    if(active)A830_TRACE(kPianoTraceGpuFreq,khz(level_)/1000,stats_.busyPermille,level_|uint32_t(bus_)<<8);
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

extern "C" void adreno830_dcvs_fence_deadline(uint32_t fence,uint64_t deadline_ns,uint64_t period_ns)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteFenceDeadline(fence,deadline_ns,period_ns);
}

extern "C" void adreno830_dcvs_frame(uint64_t since,uint64_t done,uint64_t due,uint64_t period)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteFrame(since,done,due,period);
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

extern "C" IOReturn adreno830_compute_hold(uint64_t owner,uint32_t mhz_or_level,uint32_t hold_ms)
{
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    return dcvs?dcvs->computeHold(owner,mhz_or_level,hold_ms):kIOReturnNotReady;
}

extern "C" void adreno830_compute_hold_release(uint64_t owner)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->releaseComputeHold(owner);
}

extern "C" int adreno830_compute_hold_state(A830ComputeHoldState *out)
{
    *out={};
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    if(!dcvs)return -1;
    dcvs->computeHoldState(out);
    return 0;
}

extern "C" uint32_t adreno830_dcvs_boost_requests(void)
{
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    return dcvs?__atomic_load_n(&dcvs->stats().boostRequests,__ATOMIC_RELAXED):0;
}

extern "C" int adreno830_dcvs_busy(uint64_t out[5])
{
    for(unsigned i=0;i<5;++i)out[i]=0;
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    if(!dcvs)return -1;
    const A830DcvsStats &s=dcvs->stats();
    out[0]=__atomic_load_n(&s.busyNs,__ATOMIC_RELAXED);out[1]=__atomic_load_n(&s.lowBusyNs,__ATOMIC_RELAXED);
    out[2]=dcvs->submissions();out[3]=__atomic_load_n(&s.burstStarts,__ATOMIC_RELAXED);
    out[4]=__atomic_load_n(&s.lowSubmits,__ATOMIC_RELAXED);
    return 0;
}

extern "C" int adreno830_dcvs_frames(uint64_t out[7])
{
    for(unsigned i=0;i<7;++i)out[i]=0;
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    if(!dcvs)return -1;
    const A830DcvsStats &s=dcvs->stats();
    const uint32_t *const from[7]={&s.frames,&s.lateFrames,&s.windows,&s.votes,&s.voteFailures,&s.resumes,&s.touchBoosts};
    for(unsigned i=0;i<7;++i)out[i]=__atomic_load_n(from[i],__ATOMIC_RELAXED);
    return 0;
}

extern "C" int adreno830_dcvs_levels(uint64_t ms[Adreno830LevelMax],uint32_t mhz[Adreno830LevelMax])
{
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    if(!dcvs)return -1;
    int levels=0;
    for(;levels<int(Adreno830LevelMax) && dcvs->khz(uint8_t(levels+1));++levels) {
        ms[levels]=__atomic_load_n(&dcvs->stats().residencyTotalNs[levels+1],__ATOMIC_RELAXED)/1000000;
        mhz[levels]=dcvs->khz(uint8_t(levels+1))/1000;
    }
    return levels;
}

#ifdef ADRENO830_MACOS
/* PianoThermal reads one snapshot even if several DCVS windows closed since its last poll. */
extern "C" uint64_t adreno830_dcvs_load()
{
    A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE);
    return dcvs?dcvs->gpuLoad():0;
}
#endif

extern "C" void adreno830_dcvs_underruns(uint32_t total)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteUnderruns(total);
}

extern "C" void adreno830_dcvs_submit(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteSubmit();
}

extern "C" void adreno830_dcvs_input_boost(void)
{
    if(A830Dcvs *dcvs=__atomic_load_n(&gDcvs,__ATOMIC_ACQUIRE))dcvs->noteInput();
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

extern "C" void pagani_display_underrun(uint32_t total)
{
    adreno830_dcvs_underruns(total);
}
