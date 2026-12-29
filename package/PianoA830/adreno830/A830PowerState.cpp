/* SPDX-License-Identifier: MIT */
#include "A830PowerState.h"
#include "A830Profile.h"
#include "A830Regs.h"
#include "Adreno830Status.h"
#include "Sm8750GpuPower.h"

namespace {
constexpr uint64_t NsPerUs=1000,NsPerMs=1000000,NsPerS=1000000000;
A830PowerState *gPower;

constexpr uint32_t gpuReg(uint32_t dword) {return A830_GPU_REG_BYTE(dword);}
constexpr uint32_t gmuReg(uint32_t dword) {return A830_GMU_REG_BYTE(dword);}
constexpr uint32_t rsccReg(uint32_t dword) {return A830_RSCC_REG_BYTE(dword);}
constexpr uint32_t cxReg(uint32_t dword) {return A830_CX_MISC_REG_BYTE(dword);}
static_assert(gmuReg(A8XX_GMUCX_CM3_SYSRESET)==0x47000 && gmuReg(A8XX_GMUAO_AHB_FENCE_STATUS)==0x57C4C,"GMU window offsets (0.3)");
static_assert(rsccReg(A8XX_RSCC_TCS0_DRV0_STATUS)==0xD28 && cxReg(A8XX_CX_MISC_INT_0_MASK)==0xCC,"RSCC/CX_MISC offsets");

/* Stage of the 8.3 numbering a bring-up step belongs to (for "GPU RECOVER <n> S<s>" and a final "GPU LOST S<s>"). */
uint8_t stageOf(uint16_t step)
{
    switch(step) {
    case A830WakeStepPowerOn: return A830SPower;
    case A830WakeStepSmmu: return A830SSmmu;
    case A830WakeStepTimer: return A830SFirmware;
    case A830WakeStepGmu: return A830SGmu;
    case A830WakeStepCp: return A830SCp;
    case A830WakeStepSecure: return A830SZap;
    case A830WakeStepIrq: return A830SFence;
    default: return A830SRunning;
    }
}
}

uint8_t A830PowerStepStage(uint16_t step) {return stageOf(step);}

extern "C" A830PowerState *adreno830_power_state(void) {return __atomic_load_n(&gPower,__ATOMIC_ACQUIRE);}

IOReturn A830PowerState::init(const A830PowerConfig &config,const A830PowerIo &io,const A830PowerEnv &env,const A830PowerOps &ops)
{
    if(!io.read32 || !io.write32 || !io.barrier)return kIOReturnBadArgument;
    if(!env.nowNs || !env.sleepUs || !env.delayUs || !env.lock || !env.unlock || !env.waitEvent || !env.wakeEvent)return kIOReturnBadArgument;
    if(!ops.lastSubmitted || !ops.retired)return kIOReturnBadArgument;
    if(config.slumber>A830SlumberCxKeep || !config.idleMs)return kIOReturnBadArgument;
    if(config.screenSlumber>A830SlumberCxKeep || (config.screenSlumber!=A830SlumberOff && !config.screenIdleMs))
        return kIOReturnBadArgument;
    /* Each slumber cycle needs the whole bring-up. IFPC alone needs only scoped OOB for direct GX access: without it a direct
     * GX reader could not keep GX up and would read a collapsed GX (an abort), so that binding is refused. */
    if(config.ifpc && (!ops.oobSet || !ops.oobClear))return kIOReturnBadArgument;
    const bool cycles=config.slumber!=A830SlumberOff || config.screenSlumber!=A830SlumberOff;
    if(cycles && (!ops.gmuStart || !ops.oobSet || !ops.oobClear || !ops.hfiSend || !ops.rsccSleep || !ops.cpStart ||
                  !ops.secureResume))
        return kIOReturnBadArgument;
    if((config.slumber==A830SlumberFull || config.screenSlumber==A830SlumberFull) &&
       (!ops.cxPowerOn || !ops.cxPowerOff || !ops.smmuRestore || !ops.cxTimerSeed))
        return kIOReturnBadArgument;
    config_=config;io_=io;env_=env;ops_=ops;stats_={};
    phase_=A830PowerDown;refs_=access_=gxAccess_=0;
    cxOn_=true;cxLost_=cxRestored_=false;rsccSlept_=false;ifpcActive_=false;touchPending_=false;gmuEpoch_=0;
    ifpcResidency_={};ifpcOffAt_=ifpcSampleEntries_=0;ifpcSampleEpoch_=0;ifpcSampled_=false;
    screenOff_=screenSlept_=screenEntering_=false;screenOffAt_=0;
#ifdef ADRENO830_MACOS
    suspended_=false;
    systemSleeping_=false;systemSleepAtNs_=0;   /* LEASE-FIX2: a boot starts awake */
    liveSlumberMs_=0;
    activeIdleVoted_=false;activeIdleRestore_=nullptr;activeIdleContext_=nullptr;
#endif
    targetLevel_=votedLevel_=config.defaultLevel;targetBus_=votedBus_=config.defaultBus;
    hold_.reset();holdOob_=holdOobFailed_=false;
    holdSets_=holdReleases_=holdRefused_=holdWakes_=holdOobTakes_=holdOobFailures_=0;
    qualificationCheck_=nullptr;qualificationContext_=nullptr;
    qualificationLimits_=0;
    qualificationLease_=0;
    guardLimit_=0;qualificationSticky_=false;qualificationParked_=false;qualificationBlocked_=false;qualificationLow_=false;qualificationLowAtWake_=false;
    submitLevel_=submitBus_=touchLevel_=touchBus_=0;
    initialized_=true;
    return kIOReturnSuccess;
}

void A830PowerState::start(uint8_t level,uint8_t bus)
{
    if(!initialized_)return;
    /* S5 has already negotiated the same boot idle level. */
    __atomic_store_n(&ifpcActive_,config_.ifpc,__ATOMIC_RELEASE);
    __atomic_add_fetch(&gmuEpoch_,1u,__ATOMIC_RELEASE);
    targetLevel_=votedLevel_=level;targetBus_=votedBus_=bus;
    __atomic_store_n(&lastActivity_,now(),__ATOMIC_RELEASE);
    idleSince_=0;
    seenSubmitted_=ops_.lastSubmitted(ops_.context);
    __atomic_store_n(&cxOn_,true,__ATOMIC_RELEASE);
    setPhase(A830PowerActive);
    __atomic_store_n(&gPower,this,__ATOMIC_RELEASE);
}

void A830PowerState::lock() {env_.lock(env_.context);}
void A830PowerState::unlock() {env_.unlock(env_.context);}

void A830PowerState::setFaultSink(void (*sink)(void *,uint8_t,uint64_t),void *context) {sink_=sink;sinkContext_=context;}

/* ---- holders ---------------------------------------------------------------------------------------------------- */

IOReturn A830PowerState::acquire()
{
    checkQualification();
    if(qualificationBlocked())return A830ReturnNotResponding;
    /* Fast path: increment, then look at the phase (a transition stores its phase, then looks at the count). */
    __atomic_fetch_add(&refs_,1u,__ATOMIC_SEQ_CST);
#ifdef ADRENO830_MACOS
    /* UniXNU-piano (A830Suspend.h): the suspend gate is a second word of the same protocol (suspend() stores it, then looks at the
     * count): a holder either counts before the gate shut or sees it and backs off. */
    if(__atomic_load_n(&phase_,__ATOMIC_SEQ_CST)==A830PowerActive && !__atomic_load_n(&suspended_,__ATOMIC_SEQ_CST) &&
       !__atomic_load_n(&activeIdleVoted_,__ATOMIC_SEQ_CST) && !qualificationBlocked())
        return kIOReturnSuccess;
    __atomic_fetch_sub(&refs_,1u,__ATOMIC_SEQ_CST);
    changed();
    /* Shut: wait for the resume without the mutex (suspend() and resume() take it). */
    const auto resumed=[](void *self) {return !static_cast<A830PowerState *>(self)->suspended();};
    for(const uint64_t until=now()+uint64_t(config_.suspendWaitMs)*NsPerMs;suspended() && now()<until;)waitFor(resumed,until);
#else
    if(__atomic_load_n(&phase_,__ATOMIC_SEQ_CST)==A830PowerActive && !qualificationBlocked())return kIOReturnSuccess;
    __atomic_fetch_sub(&refs_,1u,__ATOMIC_SEQ_CST);
    changed();
#endif
    lock();
    IOReturn result=kIOReturnSuccess;
    switch(phase()) {
#ifdef ADRENO830_MACOS
    case A830PowerActive: if(suspended())result=A830ReturnNotResponding;break;   /* still shut: as a transition in progress */
#else
    case A830PowerActive: break;
#endif
    case A830PowerSlumber: result=wakeLocked(A830WakeSubmit);break;
    default: result=A830ReturnNotResponding;break;   /* down, recovering, lost (transitions hold the mutex) */
    }
    if(qualificationBlocked())result=A830ReturnNotResponding;
#ifdef ADRENO830_MACOS
    if(result==kIOReturnSuccess && __atomic_load_n(&activeIdleVoted_,__ATOMIC_SEQ_CST))
        result=activeIdleRestore_(activeIdleContext_);
#endif
    if(result==kIOReturnSuccess)__atomic_fetch_add(&refs_,1u,__ATOMIC_SEQ_CST);
    unlock();
    return result;
}

#ifdef ADRENO830_MACOS
bool A830PowerState::armActiveIdleVote(uint64_t latestActivity)
{
    /* Publish before checking refs. An acquire either counts before this check or sees the vote and takes the mutex. */
    const bool armed=__atomic_exchange_n(&activeIdleVoted_,true,__ATOMIC_SEQ_CST);
    if(!suspended() && !holders() && !inFlight() && lastActivityNs()<=latestActivity)return true;
    if(!armed)disarmActiveIdleVote();
    return false;
}
#endif

void A830PowerState::release()
{
    __atomic_store_n(&lastActivity_,now(),__ATOMIC_RELEASE);
    if(__atomic_load_n(&refs_,__ATOMIC_SEQ_CST) && __atomic_sub_fetch(&refs_,1u,__ATOMIC_SEQ_CST)==0)changed();
}

bool A830PowerState::accessBegin(bool gx)
{
    __atomic_fetch_add(&access_,1u,__ATOMIC_SEQ_CST);
    if(__atomic_load_n(&phase_,__ATOMIC_SEQ_CST)!=A830PowerActive) {
        accessEnd(false);
        return false;
    }
    /* P2: GX may be collapsed between submissions; OOB_GPU (reference counted in A830Gmu) keeps it up. */
    if(gx && ifpcActive()) {
        if(ops_.oobSet(ops_.context)!=kIOReturnSuccess) {
            accessEnd(false);
            return false;
        }
        __atomic_fetch_add(&gxAccess_,1u,__ATOMIC_SEQ_CST);
    }
    return true;
}

void A830PowerState::accessEnd(bool gx)
{
    if(gx && __atomic_load_n(&gxAccess_,__ATOMIC_SEQ_CST)) {
        __atomic_fetch_sub(&gxAccess_,1u,__ATOMIC_SEQ_CST);
        ops_.oobClear(ops_.context);
    }
    if(__atomic_load_n(&access_,__ATOMIC_SEQ_CST) && __atomic_sub_fetch(&access_,1u,__ATOMIC_SEQ_CST)==0)changed();
}

bool A830PowerState::drain(uint32_t us)
{
    /* The holders finish without the mutex (release/accessEnd are lock-free and wake it); give them up to `us`. */
    const auto idle=[](void *self) {
        const auto *p=static_cast<A830PowerState *>(self);
        return !__atomic_load_n(&p->refs_,__ATOMIC_SEQ_CST) && !__atomic_load_n(&p->access_,__ATOMIC_SEQ_CST);
    };
    const uint64_t deadline=now()+uint64_t(us)*NsPerUs;
    while(!idle(this) && now()<deadline)waitFor(idle,deadline);
    return idle(this);
}

void A830PowerState::waitFor(bool (*ready)(void *),uint64_t deadlineNs)
{
    __atomic_fetch_add(&waiters_,1u,__ATOMIC_SEQ_CST);
    if(!ready(this))env_.waitEvent(env_.context,&waiters_,ready,this,deadlineNs);
    __atomic_fetch_sub(&waiters_,1u,__ATOMIC_SEQ_CST);
}

void A830PowerState::waitSettled()
{
    const auto settled=[](void *self) {
        const A830PowerPhase p=static_cast<A830PowerState *>(self)->phase();
        return p==A830PowerActive || p==A830PowerLost;
    };
    while(!settled(this))waitFor(settled,0);
}

void A830PowerState::sampleIfpc(uint64_t now)
{
    if(!ifpcActive() || !ops_.readIfpcEntries)return;
    const uint32_t epoch=gmuEpoch();
    uint64_t first=0,last=0;
    const bool sampled=ops_.readIfpcEntries(ops_.context,&first)==kIOReturnSuccess;
    const uint32_t state=rd(A830PowerWinGmu,gmuReg(A8XX_GMUCX_RPMH_POWER_STATE));
    const uint32_t clocks=rd(A830PowerWinGmu,gmuReg(A8XX_GMUCX_GFX_PWR_CLK_STATUS));
    const bool off=state==A830_GMU_RPMH_POWER_STATE_IFPC && clocks!=UINT32_MAX &&
        (clocks&A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF)==A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF;
    const bool valid=sampled && clocks!=UINT32_MAX && state!=UINT32_MAX &&
        (!off || (ops_.readIfpcEntries(ops_.context,&last)==kIOReturnSuccess && first==last));
    const uint64_t previousOff=ifpcOffAt_;
    ifpcOffAt_=0;
    if(!valid)return;
    /* The counter restarts with every GMU boot: within one boot its growth, after a restart its whole value. */
    const bool sameBoot=ifpcSampled_ && ifpcSampleEpoch_==epoch;
    const uint64_t grown=!sameBoot?first:first>=ifpcSampleEntries_?first-ifpcSampleEntries_:0;
    if(grown)__atomic_add_fetch(&ifpcResidency_.entriesTotalMin,grown,__ATOMIC_RELAXED);
    __atomic_add_fetch(&ifpcResidency_.samples,1ull,__ATOMIC_RELAXED);
    if(off) {
        __atomic_add_fetch(&ifpcResidency_.offSamples,1ull,__ATOMIC_RELAXED);
        /* Two consecutive off samples with the same entry count in one GMU boot bracket one uninterrupted collapse: only that
         * interval counts, every unobserved one is left out (a lower bound). */
        if(sameBoot && !grown && previousOff && now>previousOff)
            __atomic_add_fetch(&ifpcResidency_.offNsMin,now-previousOff,__ATOMIC_RELAXED);
        ifpcOffAt_=now;
    }
    ifpcSampleEpoch_=epoch;ifpcSampleEntries_=first;ifpcSampled_=true;
}

/* ---- service thread --------------------------------------------------------------------------------------------- */

void A830PowerState::noteTouch()
{
    /* The screen rule: a touch on the dark display (a pocket, a sleeve) is no activity and no reason to wake the GPU. */
    if(config_.screenSlumber!=A830SlumberOff && screenOff())return;
    __atomic_store_n(&lastActivity_,now(),__ATOMIC_RELEASE);
    touchPending_=true;
}

void A830PowerState::setScreenOff(bool off,uint64_t now)
{
    if(config_.screenSlumber==A830SlumberOff || off==screenOff())return;
    if(off) {screenOffAt_=now;touchPending_=false;}
    __atomic_store_n(&screenOff_,off,__ATOMIC_RELEASE);
}

uint64_t A830PowerState::tick(uint64_t now)
{
#ifdef ADRENO830_MACOS
    /* UniXNU-piano: the system suspend owns the GPU until resume(): no slumber, no pre-wake, no IFPC cycle. */
    if(suspended()) {touchPending_=false;return now+NsPerS;}
#endif
    const uint64_t idleNs=uint64_t(config_.idleMs)*NsPerMs;
    switch(phase()) {
    case A830PowerSlumber:
        /* The display came back while the GPU slept through it being off: wake now, before its first frame waits for it. */
        if(screenSlept() && !screenOff()) {
            touchPending_=false;
            wake(A830WakeScreen);
            return now+idleNs;
        }
        if(touchPending_ && config_.touchPrewake) {
            touchPending_=false;
            wake(A830WakeTouch);
            return now+idleNs;
        }
        touchPending_=false;
        if(now>=nextSlumberRow_) {publishSlumber(now);nextSlumberRow_=now+NsPerS;}
        return nextSlumberRow_;
    case A830PowerActive: break;
    default: touchPending_=false;return now+NsPerS;
    }
    touchPending_=false;
    /* A seqno written since the last look is activity even if the writer did not stamp it (release()). */
    const uint32_t submitted=ops_.lastSubmitted(ops_.context);
    if(submitted!=seenSubmitted_) {seenSubmitted_=submitted;__atomic_store_n(&lastActivity_,now,__ATOMIC_RELEASE);}
    /* The compute hold (A830ComputeHold.h): its OOB_GPU reference as the leases stand now (a lease that ended gives it back here),
     * and no slumber of this thread's while one applies. The quiet time starts over when the last lease ends, as after work. */
    uint64_t holdNext=0;
    const bool held=computeHoldLevel(now,&holdNext)!=0;
    if(computeHoldOobWanted(now)!=__atomic_load_n(&holdOob_,__ATOMIC_SEQ_CST)) {lock();syncComputeHold(now);unlock();}
    const bool quiet=!holders() && ops_.retired(ops_.context)==submitted;
    if(!quiet || held) {
        idleSince_=0;
        return held && holdNext<now+idleNs?holdNext:now+idleNs;
    }
    if(!idleSince_)idleSince_=now;
    const uint64_t last=lastActivityNs();
    const uint64_t since=last>idleSince_?last:idleSince_;
    /* The screen rule (config.screenSlumber) where P1 is not configured: its mode once the display has been off and the GPU
     * quiet for screenIdleMs, counted from the later of the two. */
    uint8_t mode=config_.slumber;
    uint64_t from=since,wait=idleNs;
#ifdef ADRENO830_MACOS
    /* UniXNU-piano (gpu-slumber, A830Idle.h): no P1 from the boot, the run-time switch on: the full slumber after its own quiet time
     * (only with every operation a power cycle and the CX restore need: init checked them only for a configured P1). */
    if(mode==A830SlumberOff) {
        const uint32_t live=liveSlumberMs();
        if(live && ops_.gmuStart && ops_.oobSet && ops_.oobClear && ops_.hfiSend && ops_.rsccSleep && ops_.cpStart &&
           ops_.secureResume && ops_.cxPowerOn && ops_.cxPowerOff && ops_.smmuRestore && ops_.cxTimerSeed) {
            mode=A830SlumberFull;
            wait=uint64_t(live)*NsPerMs;
        }
    }
    if(stats_.slumberBlocked)mode=A830SlumberOff;   /* UniXNU-piano: a P1 failure ended P1 for the boot */
#endif
    const bool screen=mode==A830SlumberOff && config_.screenSlumber!=A830SlumberOff && screenOff() && !stats_.screenBlocked;
    if(screen) {
        mode=config_.screenSlumber;
        wait=uint64_t(config_.screenIdleMs)*NsPerMs;
        if(screenOffAt_>from)from=screenOffAt_;
    }
    if(mode==A830SlumberOff)return now+NsPerS;
    /* `now` is the service thread's reading from before this tick: a holder that released (or a wake that ended) since then
     * stamped its activity later. The quiet time counts from that stamp; an unsigned now - from would wrap and slumber at once. */
    if(from>now || now-from<wait)return from+wait;
    screenEntering_=screen;
    /* A lease taken since the look above keeps the GPU up: its call holds the mutex, so the look under it is the last word. */
    lock();
    const IOReturn entered=computeHoldLevel(this->now())?kIOReturnBusy:enterLocked(mode,this->now());
    unlock();
    if(entered==kIOReturnSuccess && screen)++stats_.screenEntries;
    screenEntering_=false;
    return now+idleNs;
}

IOReturn A830PowerState::wake(A830WakeReason reason)
{
    checkQualification();
    if(qualificationBlocked())return A830ReturnNotResponding;
    lock();
    const IOReturn result=wakeLocked(reason);
    unlock();
    return result;
}

IOReturn A830PowerState::enterSlumber(uint8_t mode)
{
    lock();
    const IOReturn result=enterLocked(mode,now());
    unlock();
    return result;
}


void A830PowerState::setTarget(uint8_t level,uint8_t bus)
{
    limitQualification(level,bus);
    if(!level)return;   /* GMU level 0 is off (KGSL gen8_gmu_dcvs_set refuses it) */
    __atomic_store_n(&targetLevel_,level,__ATOMIC_RELAXED);
    __atomic_store_n(&targetBus_,bus,__ATOMIC_RELAXED);
}

void A830PowerState::setWakeTargets(uint8_t submitLevel,uint8_t submitBus,uint8_t touchLevel,uint8_t touchBus)
{
    limitQualification(submitLevel,submitBus);limitQualification(touchLevel,touchBus);
    submitLevel_=submitLevel;submitBus_=submitBus;touchLevel_=touchLevel;touchBus_=touchBus;
}

void A830PowerState::noteVoted(uint8_t level,uint8_t bus)
{
    __atomic_store_n(&votedLevel_,level,__ATOMIC_RELAXED);
    __atomic_store_n(&votedBus_,bus,__ATOMIC_RELAXED);
}

/* ---- compute hold (A830ComputeHold.h) ---------------------------------------------------------------------------- */

IOReturn A830PowerState::setComputeHold(uint64_t owner,uint8_t level,uint32_t holdMs)
{
    if(!initialized_)return kIOReturnNotReady;
    if(!owner || !level || !holdMs || holdMs>A830ComputeHoldMaxMs)return kIOReturnBadArgument;
    checkQualification();   /* as wake() does before its mutex */
    lock();
    uint64_t at=now();
    const bool taken=hold_.set(owner,level,at+uint64_t(holdMs)*NsPerMs,at);
    if(taken) {
        __atomic_fetch_add(&holdSets_,1u,__ATOMIC_RELAXED);
        __atomic_store_n(&holdOobFailed_,false,__ATOMIC_RELEASE);   /* a new lease asks the GMU again */
        /* Asleep in a slumber of the service thread's (during the system's the lease is not in force): up now, as the first
         * submission would find it, so that the hold starts with the lease and not with the work. A failed wake went to the
         * recovery (fail); the lease stands for when the GPU is back. */
        if(phase()==A830PowerSlumber && computeHoldLevel(at)) {
            if(wakeLocked(A830WakeExplicit)==kIOReturnSuccess)__atomic_fetch_add(&holdWakes_,1u,__ATOMIC_RELAXED);
            at=now();
        }
        syncComputeHold(at);
    } else {
        __atomic_fetch_add(&holdRefused_,1u,__ATOMIC_RELAXED);
    }
    unlock();
    return taken?kIOReturnSuccess:kIOReturnNoResources;
}

bool A830PowerState::releaseComputeHold(uint64_t owner)
{
    /* Every connection's close asks: without a slot of this owner's there is nothing to serialize. */
    if(!initialized_ || !owner || !hold_.has(owner))return false;
    lock();
    const bool released=hold_.release(owner);
    if(released)__atomic_fetch_add(&holdReleases_,1u,__ATOMIC_RELAXED);
    syncComputeHold(now());
    unlock();
    return released;
}

void A830PowerState::syncComputeHold(uint64_t now)
{
    /* Only an Active GPU has a GMU to ask, and the reference is held in no other phase: every way out of Active gave it back
     * (enterLocked, beginRecovery) or forgot it with the GPU (markLost). */
    if(phase()!=A830PowerActive)return;
    const bool want=computeHoldOobWanted(now);
    if(want==__atomic_load_n(&holdOob_,__ATOMIC_SEQ_CST))return;
    if(!want) {dropComputeHoldOob();return;}
    if(ops_.oobSet(ops_.context)!=kIOReturnSuccess) {
        /* The GMU did not take it (A830Gmu recorded why): GX collapses between the bursts as without a hold. Not asked again on
         * every tick: the next lease call does. */
        __atomic_store_n(&holdOobFailed_,true,__ATOMIC_RELEASE);
        __atomic_fetch_add(&holdOobFailures_,1u,__ATOMIC_RELAXED);
        return;
    }
    __atomic_store_n(&holdOob_,true,__ATOMIC_SEQ_CST);
    __atomic_fetch_add(&holdOobTakes_,1u,__ATOMIC_RELAXED);
    /* systemSleep() sets its marker, then looks at holdOob_ without the mutex: stored above first, so one of the two sees the other. */
    if(!computeHoldLevel(now))dropComputeHoldOob();
}

void A830PowerState::dropComputeHoldOob()
{
    if(__atomic_exchange_n(&holdOob_,false,__ATOMIC_SEQ_CST))ops_.oobClear(ops_.context);
}

void A830PowerState::computeHoldState(A830ComputeHoldState *out) const
{
    *out={};
    const uint64_t at=now();
    uint64_t last=0;
    out->level=hold_.level(at,nullptr,&last,&out->leases);
    out->remainingMs=last>at?uint32_t((last-at+NsPerMs-1)/NsPerMs):0;
    out->inForce=computeHoldLevel(at)?1u:0u;
    out->oob=__atomic_load_n(&holdOob_,__ATOMIC_SEQ_CST)?1u:0u;
    out->sets=__atomic_load_n(&holdSets_,__ATOMIC_RELAXED);
    out->releases=__atomic_load_n(&holdReleases_,__ATOMIC_RELAXED);
    out->refused=__atomic_load_n(&holdRefused_,__ATOMIC_RELAXED);
    out->wakes=__atomic_load_n(&holdWakes_,__ATOMIC_RELAXED);
    out->oobTakes=__atomic_load_n(&holdOobTakes_,__ATOMIC_RELAXED);
    out->oobFailures=__atomic_load_n(&holdOobFailures_,__ATOMIC_RELAXED);
}

/* ---- slumber (4.17 P1: S1..S10) ---------------------------------------------------------------------------------- */

bool A830PowerState::poll(uint8_t window,uint32_t offset,uint32_t mask,uint32_t value,uint32_t timeoutUs,uint32_t stepUs)
{
    for(uint32_t waited=0;;waited+=stepUs) {
        if((rd(window,offset)&mask)==value)return true;
        if(waited>=timeoutUs)return false;
        env_.sleepUs(env_.context,stepUs);
    }
}

void A830PowerState::fail(uint16_t step,IOReturn result,uint8_t cause)
{
    ++stats_.failures;stats_.lastStep=step;stats_.lastError=result;
    /* A slumber the screen rule began, or the wake from one taken while the display was off: the rule ends for the boot. */
    if(screenEntering_ || screenSlept())stats_.screenBlocked=true;
#ifdef ADRENO830_MACOS
    else if(config_.slumber!=A830SlumberOff || liveSlumberMs())stats_.slumberBlocked=true;   /* UniXNU-piano: P1 off for the boot (A830PowerStats); also the run-time switch's */
#endif
    /* The GPU is in an unknown state: nobody may use it until the recovery has run (or for good without one). */
    setPhase(sink_?A830PowerRecovering:A830PowerLost);
    __atomic_store_n(&holdOob_,false,__ATOMIC_SEQ_CST);   /* a compute hold's OOB_GPU: as beginRecovery forgets it */
    if(sink_)sink_(sinkContext_,cause,uint64_t(step)<<32|uint32_t(result));
}

IOReturn A830PowerState::enterLocked(uint8_t mode,uint64_t now)
{
    if(phase()!=A830PowerActive)return kIOReturnNotReady;
    if(mode!=A830SlumberFull && mode!=A830SlumberCxKeep)return kIOReturnBadArgument;
    /* S1: no holder, every submitted seqno retired, no short reader left. */
    setPhase(A830PowerEntering);
    if(holders() || ops_.retired(ops_.context)!=ops_.lastSubmitted(ops_.context) || !drain(config_.drainUs)) {
        ++stats_.aborts;
        setPhase(A830PowerActive);
        return kIOReturnBusy;
    }
    /* A compute hold's OOB_GPU reference would keep the GMU from its idle level (S3): it goes back for every entry, the system
     * suspend's too, which therefore never waits for a lease. After an entry that gives up the service thread takes it again
     * (syncComputeHold). */
    dropComputeHoldOob();
    const uint64_t begin=env_.nowNs(env_.context);
    /* S2: GX up under OOB_GPU; give up if an enabled interrupt is pending or the GPU is still busy. */
    IOReturn result=ops_.oobSet(ops_.context);
    if(result!=kIOReturnSuccess) {fail(A830SlumberStepOob,result,A830FaultSlumber);return result;}
    const uint32_t pending=rd(A830PowerWinGpu,gpuReg(A8XX_RBBM_INT_0_STATUS))&A8XX_INT_MASK;
    const uint32_t busy=rd(A830PowerWinGpu,gpuReg(A8XX_RBBM_STATUS))&A8XX_RBBM_STATUS_BUSY_MASK;
    if(pending || busy) {
        ops_.oobClear(ops_.context);
        ++stats_.aborts;
        setPhase(A830PowerActive);
        return kIOReturnBusy;
    }
    wr(A830PowerWinGpu,gpuReg(A8XX_RBBM_INT_0_MASK),0);
    io_.barrier(io_.context);
    if(ops_.irqEnable)ops_.irqEnable(ops_.context,A830PowerIrqGpu,false);
    if(ops_.drainGpuIrq) {
        result=ops_.drainGpuIrq(ops_.context);
        if(result!=kIOReturnSuccess) {
            ops_.oobClear(ops_.context);
            fail(A830SlumberStepGmuIrq,result,A830FaultSlumber);
            return result;
        }
        /* A handler already in flight could have rearmed the device mask. Post the final mask while GX is still held. */
        wr(A830PowerWinGpu,gpuReg(A8XX_RBBM_INT_0_MASK),0);
        io_.barrier(io_.context);
    }
    ops_.oobClear(ops_.context);
    /* The annibale profile holds the OOB_GPU of the last bring-up while the GPU is up (secureResume leaves it set,
     * kernel-sequences section 14 row 28); the GMU cannot idle under it, so slumber drops that reference too. The next
     * gmuStart sets it again. */
    if(adreno830_annibale() && !ifpcActive())ops_.oobClear(ops_.context);
    /* S3: the GMU reached the requested idle level (ACTIVE with IFPC off, IFPC with GX clocks off in P2). */
    const bool ifpc=ifpcActive();
    const uint32_t idleLevel=ifpc?A830_GMU_RPMH_POWER_STATE_IFPC:A830_GMU_RPMH_POWER_STATE_ACTIVE;
    bool reached=false;
    for(uint32_t waited=0;;waited+=A830_POLL_STEP_US) {
        const uint32_t state=rd(A830PowerWinGmu,gmuReg(A8XX_GMUCX_RPMH_POWER_STATE));
        const uint32_t clocks=rd(A830PowerWinGmu,gmuReg(A8XX_GMUCX_GFX_PWR_CLK_STATUS));
        if(state==idleLevel && (!ifpc || (clocks!=UINT32_MAX &&
           (clocks&A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF)==A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF))) {reached=true;break;}
        if(waited>=A830_T_LOWEST_IDLE_US)break;
        env_.sleepUs(env_.context,A830_POLL_STEP_US);
    }
    if(!reached) {fail(A830SlumberStepLowestIdle,kIOReturnTimeout,A830FaultSlumber);return kIOReturnTimeout;}
    /* S4: no RPMh vote of the GPU RSC outstanding (TCS0..9 idle, 2 ms each). */
    for(uint32_t tcs=0;tcs<A8XX_RSCC_TCS_COUNT;++tcs)
        if(!poll(A830PowerWinRscc,rsccReg(A8XX_RSCC_TCS_DRV0_STATUS(tcs)),A8XX_RSCC_TCS_IDLE,A8XX_RSCC_TCS_IDLE,
                 A830_T_RSCC_TCS_SLUMBER_US,10)) {
            fail(A830SlumberStepRpmh,kIOReturnTimeout,A830FaultSlumber);
            return kIOReturnTimeout;
        }
    /* S5: stop the busy counter, PREPARE_SLUMBER with a zero vote (Linux drivers/gpu/drm/msm/adreno/a6xx_hfi.c
     * a6xx_hfi_send_prep_slumber sends bw=0, freq=0), fence to ALLOW, keep GEMNOC out of collapse. */
    wr(A830PowerWinGmu,gmuReg(A8XX_GMUCX_POWER_COUNTER_ENABLE),0);
    const uint32_t prepare[2]={0,0};
    result=ops_.hfiSend(ops_.context,A830_HFI_H2F_PREPARE_SLUMBER,prepare,2);
    wr(A830PowerWinGmu,gmuReg(A8XX_GMUAO_AHB_FENCE_CTRL),A830_AHB_FENCE_CTRL_ALLOW);
    wr(A830PowerWinGmu,gmuReg(A8XX_GMUCX_CX_FALNEXT_INTF),A830_GMU_CX_FAL_VETO);
    io_.barrier(io_.context);
    if(result!=kIOReturnSuccess) {fail(A830SlumberStepPrepare,result,A830FaultSlumber);return result;}
    /* S6: the GMU went idle (CXGXCPUBUSYIGNAHB, KGSL gen8 bit 30). */
    if(!poll(A830PowerWinGmu,gmuReg(A8XX_GMUAO_GPU_CX_BUSY_STATUS),A830_GMU_CX_BUSY_KGSL,0,A830_T_CX_IDLE_US,A830_POLL_STEP_US)) {
        fail(A830SlumberStepCxIdle,kIOReturnTimeout,A830FaultSlumber);
        return kIOReturnTimeout;
    }
    /* S7: RSCC sleep (CM3 reset, GENERAL_9 saved, sleep request, bit 16 of RSC_STATUS0_DRV0). */
    result=ops_.rsccSleep(ops_.context);
    if(result!=kIOReturnSuccess) {fail(A830SlumberStepRscc,result,A830FaultSlumber);return result;}
    rsccSlept_=true;
    /* S8: GBIF halt, client then arbiter, then released (KGSL gen8_halt_gbif). */
    wr(A830PowerWinGpu,gpuReg(A8XX_GBIF_HALT),A8XX_GBIF_HALT_CLIENT);
    io_.barrier(io_.context);
    const bool client=poll(A830PowerWinGpu,gpuReg(A8XX_GBIF_HALT_ACK),A8XX_GBIF_HALT_CLIENT,A8XX_GBIF_HALT_CLIENT,
                           A830_T_GBIF_HALT_US,10);
    wr(A830PowerWinGpu,gpuReg(A8XX_GBIF_HALT),A8XX_GBIF_HALT_ARB);
    io_.barrier(io_.context);
    const bool arbiter=poll(A830PowerWinGpu,gpuReg(A8XX_GBIF_HALT_ACK),A8XX_GBIF_HALT_ARB,A8XX_GBIF_HALT_ARB,
                            A830_T_GBIF_HALT_US,10);
    wr(A830PowerWinGpu,gpuReg(A8XX_GBIF_HALT),0);
    io_.barrier(io_.context);
    if(!client || !arbiter) {fail(A830SlumberStepGbif,kIOReturnTimeout,A830FaultSlumber);return kIOReturnTimeout;}
    /* S9: GMU and CX_MISC interrupts masked and cleared; the GPU/GMU GIC lines disabled. The CX-off operation owns the SMMU lines.
     * The GMU2HOST and AO mask registers are 1=masked, CX_MISC_INT_0_MASK is 1=enabled (0 masks, as A830Irq::maskCx and KGSL
     * gen8_gmu_irq_enable have it): all-ones there unmasked all 32 CX_MISC lines across slumber. */
    wr(A830PowerWinGmu,gmuReg(A8XX_GMUCX_GMU2HOST_INTR_MASK),0xffffffffu);
    wr(A830PowerWinGmu,gmuReg(A8XX_GMUAO_AO_HOST_INTERRUPT_MASK),0xffffffffu);
    wr(A830PowerWinGmu,gmuReg(A8XX_GMUCX_GMU2HOST_INTR_CLR),0xffffffffu);
    wr(A830PowerWinGmu,gmuReg(A8XX_GMUAO_AO_HOST_INTERRUPT_CLR),0xffffffffu);
    wr(A830PowerWinCxMisc,cxReg(A8XX_CX_MISC_INT_0_MASK),0u);
    wr(A830PowerWinCxMisc,cxReg(A8XX_CX_MISC_INT_CLEAR_CMD),0xffffffffu);
    io_.barrier(io_.context);
    if(ops_.irqEnable)
        ops_.irqEnable(ops_.context,A830PowerIrqGpuDomain,false);
#ifdef ADRENO830_MACOS
    /* UniXNU-piano (gpu-slumber): record only: did the GMU's slumber leave GX off (GDSC and clock bits, the GMU CX register the
     * recovery's force-off reads at the same point)? GX still on means the slumber saves little: the state line says so. */
    if((rd(A830PowerWinGmu,gmuReg(A8XX_GMUCX_GFX_PWR_CLK_STATUS))&A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF)==
       A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF)++stats_.gxOffSeen;
    else ++stats_.gxStillOn;
#endif
    /* S10 (full slumber): the CX power-down of 4.2.3; the host votes stay. CX may stay up if the GMU still votes it. */
    if(mode==A830SlumberFull) {
        uint32_t warnings=0;
        result=ops_.cxPowerOff(ops_.context,&warnings);
        stats_.warnings=warnings;
        // Even a partial power-off may have gated the CX clocks. Recovery must power on before it uses them.
        setCxState(false,result!=kIOReturnSuccess || !(warnings&Sm8750GpuOffCxStillOn));
        if(result==kIOReturnSuccess && ops_.gxSupply)result=ops_.gxSupply(ops_.context,false);
        if(result!=kIOReturnSuccess) {fail(A830SlumberStepPowerOff,result,A830FaultSlumber);return result;}
    }
    slumberMode_=mode;
    sleptAt_=now;nextSlumberRow_=0;
    ++stats_.entries;
    /* Asleep with the display off (screen rule on): the display coming back wakes the GPU (tick). */
    __atomic_store_n(&screenSlept_,config_.screenSlumber!=A830SlumberOff && screenOff(),__ATOMIC_RELEASE);
    stats_.lastEntryUs=uint32_t((env_.nowNs(env_.context)-begin)/NsPerUs);
    setPhase(A830PowerSlumber);
    publishSlumber(now);
    return kIOReturnSuccess;
}

/* ---- wake ---------------------------------------------------------------------------------------------------------- */

IOReturn A830PowerState::bringUp(uint8_t &level,uint8_t &bus,bool powerOn,uint16_t *step,uint16_t *subStep,
                                 void (*progress)(void *,uint16_t),void *progressContext)
{
    limitQualification(level,bus);
    uint16_t local=0,sub=0;
    if(!step)step=&local;
    if(!subStep)subStep=&sub;
    *subStep=0;
    auto at=[&](uint16_t value) {*step=value;if(progress)progress(progressContext,value);};
    IOReturn result=kIOReturnSuccess;
    if(powerOn) {
        at(A830WakeStepPowerOn);
        if(!ops_.cxPowerOn)return kIOReturnUnsupported;
        if(ops_.gxSupply && (result=ops_.gxSupply(ops_.context,true))!=kIOReturnSuccess)return result;
        result=ops_.cxPowerOn(ops_.context);
        if(result!=kIOReturnSuccess)return result;
        __atomic_store_n(&cxOn_,true,__ATOMIC_RELEASE);
        if(config_.ahbTimeout)armAhbTimeout();
        /* Asked at every power-up (the answer is also the wake's reading); it can only turn the wake cold. */
        if(ops_.cxLostFound && ops_.cxLostFound(ops_.context) && !cxLost_) {
            cxLost_=true;cxRestored_=false;
            ++stats_.coldFound;
        }
    }
    /* cxPowerOn checks retained routes. CX-kept slumber and CX-on recovery
     * skip it, including retries after a successful restore but failed GMU
     * start. A lost PRR needs verified replay before either processor runs. */
    if(!powerOn && (!cxLost_ || cxRestored_) && ops_.discardIntact && !ops_.discardIntact(ops_.context))
        setCxState(true,true);
    if(cxLost_ && !cxRestored_) {
        /* CX collapsed: the SMMU contexts and the CX timer are gone (4.4.2: re-seed only before the GMU reload, with
         * the GMU in reset). Done once per collapse: a retry of the bring-up does not repeat them. */
        at(A830WakeStepSmmu);
        if(!ops_.smmuRestore || !ops_.cxTimerSeed)return kIOReturnUnsupported;
        result=ops_.smmuRestore(ops_.context);
        if(result!=kIOReturnSuccess)return result;
        at(A830WakeStepTimer);
        ops_.cxTimerSeed(ops_.context);
        cxRestored_=true;
    }
    at(A830WakeStepGmu);
    if(!ops_.gmuStart || !ops_.cpStart || !ops_.secureResume)return kIOReturnUnsupported;
    /* cxLost stays set until a GMU start succeeds: every attempt after a collapse reloads the whole firmware. */
    limitQualification(level,bus);
    const bool requireLow=__atomic_load_n(&qualificationLow_,__ATOMIC_ACQUIRE) && level==1 && bus==2;
    bool ifpc=config_.ifpc;
    const A830GmuStartArgs args={level,bus,ifpc,rsccSlept_,cxLost_,&level,&bus,&ifpc};
    result=ops_.gmuStart(ops_.context,&args,subStep);
    if(result!=kIOReturnSuccess)return result;
    config_.ifpc=ifpc;
    __atomic_store_n(&ifpcActive_,ifpc,__ATOMIC_RELEASE);
    __atomic_add_fetch(&gmuEpoch_,1u,__ATOMIC_RELEASE);
    if(requireLow && (level!=1 || bus!=2))return kIOReturnIOError;
    if(qualificationLowAtWake_ && level==1 && bus==2) {
        qualificationLowAtWake_=false;
        holdQualificationLow(false);
    }
    rsccSlept_=false;cxLost_=false;cxRestored_=false;
    /* The GMU's RSC votes gfx and gmxc itself from here on (its wake TCS): APPS takes its own back, as Linux's hierarchy does once
     * the domains are idle. */
    if(ops_.gxSupply && (result=ops_.gxSupply(ops_.context,false))!=kIOReturnSuccess)return result;
    at(A830WakeStepCp);
    result=ops_.cpStart(ops_.context,subStep);
    if(result!=kIOReturnSuccess)return result;
    at(A830WakeStepSecure);
    result=ops_.secureResume(ops_.context,subStep);
    if(result!=kIOReturnSuccess)return result;
    at(A830WakeStepIrq);
    if(ops_.irqEnable)ops_.irqEnable(ops_.context,A830PowerIrqGpuDomain,true);
    if(ifpcActive())ops_.oobClear(ops_.context);
    noteVoted(level,bus);
    return kIOReturnSuccess;
}

void A830PowerState::armAhbTimeout()
{
    static constexpr uint32_t controls[]={A8XX_CX_MISC_CX_AHB_AON_CNTL,A8XX_CX_MISC_CX_AHB_GMU_CNTL,A8XX_CX_MISC_CX_AHB_CP_CNTL,
                                          A8XX_CX_MISC_CX_AHB_VBIF_SMMU_CNTL,A8XX_CX_MISC_CX_AHB_HOST_CNTL};
    for(const uint32_t control:controls)wr(A830PowerWinCxMisc,cxReg(control),A830_CX_AHB_CNTL_VALUE);
    io_.barrier(io_.context);
}

IOReturn A830PowerState::wakeLocked(A830WakeReason reason)
{
    const A830PowerPhase current=phase();
    if(current==A830PowerActive)return kIOReturnSuccess;
    if(current!=A830PowerSlumber || qualificationBlocked())return A830ReturnNotResponding;
#ifdef ADRENO830_MACOS
    if(suspended() && reason!=A830WakeSuspend)return A830ReturnNotResponding;   /* UniXNU-piano: the suspend gate */
#endif
    setPhase(A830PowerWaking);
    const uint64_t begin=env_.nowNs(env_.context);
    uint8_t level=targetLevel(),bus=targetBus();
    if(reason==A830WakeSubmit && submitLevel_>level) {level=submitLevel_;bus=submitBus_;}
    /* A touch, or the display coming back (its first frames follow), starts the GMU at the touch boost level. */
    if((reason==A830WakeTouch || reason==A830WakeScreen) && touchLevel_>level) {level=touchLevel_;bus=touchBus_;}
    limitQualification(level,bus);
    uint16_t step=0,sub=0;
    const IOReturn result=bringUp(level,bus,slumberMode_==A830SlumberFull,&step,&sub,nullptr,nullptr);
    if(result!=kIOReturnSuccess) {
        stats_.lastSubStep=sub;
        fail(step,result,A830FaultWake);
        return A830ReturnNotResponding;
    }
    const uint64_t end=env_.nowNs(env_.context);
    ++stats_.wakes;
    if(reason==A830WakeTouch)++stats_.touchWakes;
    if(reason==A830WakeScreen)++stats_.screenWakes;
    __atomic_store_n(&screenSlept_,false,__ATOMIC_RELEASE);
    stats_.lastWakeUs=uint32_t((end-begin)/NsPerUs);
    if(stats_.lastWakeUs>stats_.maxWakeUs)stats_.maxWakeUs=stats_.lastWakeUs;
    stats_.sleptNs+=begin>sleptAt_?begin-sleptAt_:0;
    __atomic_store_n(&lastActivity_,end,__ATOMIC_RELEASE);
    idleSince_=0;
    setPhase(A830PowerActive);
    adreno830_status_running();
#ifdef ADRENO830_MACOS
    if(env_.waitIfUnchanged)env_.wake(env_.context);
#endif
    return kIOReturnSuccess;
}

#ifdef ADRENO830_MACOS
/* ---- UniXNU-piano: the system suspend (A830Suspend.h) ---------------------------------------------------------------------- */

IOReturn A830PowerState::suspendLocked(SuspendInfo *info)
{
    switch(phase()) {
    case A830PowerSlumber:
        if(slumberMode_==A830SlumberFull) {info->alreadyAsleep=true;return kIOReturnSuccess;}
        /* CX kept (P1's CX-keeping mode, or the screen rule's): up, then down again with CX. */
        if(wakeLocked(A830WakeSuspend)!=kIOReturnSuccess)return kIOReturnIOError;
        break;
    case A830PowerActive: break;
    default: return kIOReturnBusy;   /* a transition or a recovery: the caller looks again */
    }
    const uint64_t begin=env_.nowNs(env_.context);
    const IOReturn result=enterLocked(A830SlumberFull,now());
    if(result==kIOReturnSuccess) {
        info->entryUs=uint32_t((env_.nowNs(env_.context)-begin)/NsPerUs);
        info->warnings=stats_.warnings;
        return kIOReturnSuccess;
    }
    /* enterLocked aborts with Busy (a holder, work, a pending interrupt, a busy GPU: nothing changed); every other result came
     * through fail(), which gave the GPU to the recovery. */
    return result==kIOReturnBusy || result==kIOReturnNotReady?kIOReturnBusy:kIOReturnIOError;
}

IOReturn A830PowerState::suspend(uint32_t waitUs,SuspendInfo *info)
{
    SuspendInfo local{};
    if(!info)info=&local;
    *info=SuspendInfo{};
    if(!initialized_)return A830ReturnNotResponding;
    __atomic_store_n(&suspended_,true,__ATOMIC_SEQ_CST);
    suspendedAtNs_=env_.nowNs(env_.context);   /* gpu-lease-resume: the gate's shut window, for the guard's refresh */
    const uint64_t begin=env_.nowNs(env_.context),limit=begin+uint64_t(waitUs)*NsPerUs;
    /* Woken by a phase change, the last holder leaving and every fence interrupt (noteRetired). */
    const auto ready=[](void *self) {
        const auto *s=static_cast<A830PowerState *>(self);
        const A830PowerPhase p=s->phase();
        return p==A830PowerLost || p==A830PowerDown ||
            ((p==A830PowerActive || p==A830PowerSlumber) && !s->holders() && !s->inFlight());
    };
    IOReturn result=kIOReturnBusy;
    for(;;) {
        const A830PowerPhase p=phase();
        uint64_t again=0;
        if(p==A830PowerLost || p==A830PowerDown) {result=A830ReturnNotResponding;break;}
        if(ready(this)) {
            lock();
            result=suspendLocked(info);
            unlock();
            if(result!=kIOReturnBusy)break;
            /* The hardware was not quiet (a pending interrupt, a busy GPU): look again after one drain window. */
            again=now()+uint64_t(config_.drainUs)*NsPerUs;
        }
        if(now()>=limit) {
            result=phase()==A830PowerRecovering?A830ReturnNotResponding:kIOReturnBusy;
            break;
        }
        bool (*const look)(void *)=ready;
        bool (*const never)(void *)=[](void *) {return false;};
        waitFor(again?never:look,again && again<limit?again:limit);
    }
    info->waitedUs=uint32_t((env_.nowNs(env_.context)-begin)/NsPerUs);
    if(result!=kIOReturnSuccess) {
        /* gpu-lease-resume: the gate reopens without a resume() (the entry failed; the sleep goes on without the GPU's share):
         * the guard's gate window ends here, judged as if the GPU had slept it (the qualification idled through it). */
        qualificationResumed(env_.nowNs(env_.context));
        __atomic_store_n(&suspended_,false,__ATOMIC_SEQ_CST);
        changed();
    }
    return result;
}

IOReturn A830PowerState::resume(bool wakeNow,uint32_t *wakeUs)
{
    if(wakeUs)*wakeUs=0;
    if(!suspended())return kIOReturnSuccess;
    lock();
    /* gpu-lease-resume: before the gate opens and before any DCVS/wake/HFI path can run checkLease against the stale
     * heartbeat: the guard republishes its liveness and extends its window by the time the gate was shut. */
    qualificationResumed(env_.nowNs(env_.context));
    __atomic_store_n(&suspended_,false,__ATOMIC_SEQ_CST);
    changed();
    IOReturn result=kIOReturnSuccess;
    if(wakeNow && phase()==A830PowerSlumber) {
        const uint64_t begin=env_.nowNs(env_.context);
        result=wakeLocked(A830WakeExplicit);
        if(wakeUs)*wakeUs=uint32_t((env_.nowNs(env_.context)-begin)/NsPerUs);
    } else if(phase()==A830PowerSlumber) {
        /* Left asleep: the quiet time counts from now (the first submission wakes it). */
        __atomic_store_n(&lastActivity_,now(),__ATOMIC_RELEASE);
    }
    /* A compute hold's lease that outlived the sleep is in force again: the service thread looks now (its floor, and its OOB_GPU
     * once the GPU is up; left asleep: with the next wake). No GMU request is made here, in the system's wake. */
    if(hold_.level(now()))env_.wake(env_.context);
    unlock();
    return result;
}
#endif

void A830PowerState::publishSlumber(uint64_t now)
{
    const uint64_t asleep=now>sleptAt_?now-sleptAt_:0;
    adreno830_status_slumber(uint32_t(asleep/NsPerS),stats_.wakes,(stats_.lastWakeUs+999)/1000);
}

/* ---- recovery ------------------------------------------------------------------------------------------------------ */

IOReturn A830PowerState::beginRecovery()
{
    setPhase(A830PowerRecovering);
    /* A compute hold's OOB_GPU reference is forgotten, not given back: the GMU may be the fault, and no register is written for it
     * here. A830Gmu forgets its references with every force-off and every start, the only ways from here back to Active; a lease
     * still live takes a new one then (syncComputeHold). */
    __atomic_store_n(&holdOob_,false,__ATOMIC_SEQ_CST);
    /* A caller with an unfinished MMIO/table operation still owns access. */
    return drain(config_.drainUs)?kIOReturnSuccess:kIOReturnTimeout;
}

IOReturn A830PowerState::collapseCxForRecovery()
{
    if(!ops_.prepareCxCollapse || !ops_.cxPowerOff || !ops_.cxPowerOn)return kIOReturnUnsupported;
    IOReturn result=ops_.prepareCxCollapse(ops_.context);
    if(result!=kIOReturnSuccess)return result;
    uint32_t warnings=0;
    result=ops_.cxPowerOff(ops_.context,&warnings);
    setCxState(false,result!=kIOReturnSuccess || !(warnings&Sm8750GpuOffCxStillOn));
    if(result==kIOReturnSuccess && ops_.gxSupply)result=ops_.gxSupply(ops_.context,false);
    if(result!=kIOReturnSuccess)return result;
    if(warnings&Sm8750GpuOffCxStillOn)return kIOReturnNotReady;
    rsccSlept_=false;
    __atomic_store_n(&ifpcActive_,false,__ATOMIC_RELEASE);
    return kIOReturnSuccess;
}

void A830PowerState::endRecovery(bool ok,uint8_t level,uint8_t bus)
{
    __atomic_store_n(&screenSlept_,false,__ATOMIC_RELEASE);   /* recovered or lost, the GPU no longer sleeps */
    if(!ok) {markLost();return;}
    noteVoted(level,bus);
    __atomic_store_n(&lastActivity_,now(),__ATOMIC_RELEASE);
    idleSince_=0;
    __atomic_store_n(&cxOn_,true,__ATOMIC_RELEASE);
    setPhase(A830PowerActive);
}

void A830PowerState::markLost()
{
    setPhase(A830PowerLost);
    /* No GMU to give a compute hold's OOB_GPU reference back to: forgotten, as A830Gmu forgets it at its next start. */
    __atomic_store_n(&holdOob_,false,__ATOMIC_SEQ_CST);
}

/* ---- kernel services ---------------------------------------------------------------------------------------------- */

#ifndef ADRENO830_HOST_TEST
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>

namespace {
struct KernelPowerEnv {
    IOLock *lock;
    uint32_t woken;            /* a wake arrived since the last wait */
    uint32_t channel;          /* the wait event */
    void (*body)(void *);
    void *argument;
};
KernelPowerEnv gKernelEnv;
A830PowerEnv gKernelPowerEnv;

uint64_t kernelNow(void *)
{
    uint64_t nanoseconds=0;
    absolutetime_to_nanoseconds(mach_absolute_time(),&nanoseconds);
    return nanoseconds;
}
void kernelSleep(void *,uint32_t us)
{
    if(us>=1000)IOSleep(us/1000);
    if(us%1000)IODelay(us%1000);
}
void kernelDelay(void *,uint32_t us) {IODelay(us);}
void kernelLock(void *context) {IOLockLock(static_cast<KernelPowerEnv *>(context)->lock);}
void kernelUnlock(void *context) {IOLockUnlock(static_cast<KernelPowerEnv *>(context)->lock);}
void kernelWait(void *context,uint64_t deadlineNs)
{
    auto *env=static_cast<KernelPowerEnv *>(context);
    if(__atomic_exchange_n(&env->woken,0u,__ATOMIC_ACQ_REL))return;
    uint64_t deadline=0;
    nanoseconds_to_absolutetime(deadlineNs,&deadline);
    assert_wait_deadline(reinterpret_cast<event_t>(&env->channel),THREAD_UNINT,deadline);
    /* A wake between the check above and assert_wait set the flag: do not block on it. */
    if(__atomic_exchange_n(&env->woken,0u,__ATOMIC_ACQ_REL)) {
        clear_wait(current_thread(),THREAD_AWAKENED);
        return;
    }
    thread_block(THREAD_CONTINUE_NULL);
    __atomic_store_n(&env->woken,0u,__ATOMIC_RELEASE);
}
void kernelWake(void *context)
{
    auto *env=static_cast<KernelPowerEnv *>(context);
    __atomic_store_n(&env->woken,1u,__ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(&env->channel));
}
void kernelWaitEvent(void *,const void *event,bool (*ready)(void *),void *argument,uint64_t deadlineNs)
{
    uint64_t deadline=0;
    if(deadlineNs)nanoseconds_to_absolutetime(deadlineNs,&deadline);
    if(assert_wait_deadline(event_t(const_cast<void *>(event)),THREAD_UNINT,deadline)!=THREAD_WAITING)return;
    if(ready(argument)) {clear_wait(current_thread(),THREAD_AWAKENED);return;}
    thread_block(THREAD_CONTINUE_NULL);
}
void kernelWakeEvent(void *,const void *event) {thread_wakeup(event_t(const_cast<void *>(event)));}
void kernelThreadMain(void *parameter,wait_result_t)
{
    auto *env=static_cast<KernelPowerEnv *>(parameter);
    env->body(env->argument);
}
IOReturn kernelStartThread(void *context,void (*body)(void *),void *argument)
{
    auto *env=static_cast<KernelPowerEnv *>(context);
    if(env->body)return kIOReturnBusy;   /* one service thread per boot */
    env->body=body;env->argument=argument;
    thread_t thread=nullptr;
    if(kernel_thread_start(kernelThreadMain,env,&thread)!=KERN_SUCCESS) {env->body=nullptr;return kIOReturnNoResources;}
    thread_deallocate(thread);
    return kIOReturnSuccess;
}
}

extern "C" const A830PowerEnv *a830_kernel_power_env(void)
{
    if(!gKernelEnv.lock) {
        IOLock *lock=IOLockAlloc();
        if(!lock)return nullptr;
        gKernelEnv.lock=lock;
        gKernelPowerEnv={&gKernelEnv,kernelNow,kernelSleep,kernelDelay,kernelLock,kernelUnlock,kernelWait,kernelWake,
                         kernelStartThread,kernelWaitEvent,kernelWakeEvent};
    }
    return &gKernelPowerEnv;
}
#endif
