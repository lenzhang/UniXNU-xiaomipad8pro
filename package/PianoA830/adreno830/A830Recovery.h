/* SPDX-License-Identifier: MIT */
#ifndef A830_RECOVERY_H
#define A830_RECOVERY_H
#include "A830PowerState.h"

/* Hang detection and recovery of the A830 (ARCHITECTURE 4.13.4). The faults that come here (RBBM_INT_0 HANG_DETECT and CP_HW_ERROR, the
 * software watchdog, a switch between rings that does not finish, a GMU fatal, a WPTR write dropped 200 times, a failed slumber or wake, a
 * closed program whose job never ends) go through:
 *   gate -> snapshot, RBBM_INT_0_MASK = 0 -> GBIF halt (Linux a8xx_bus_clear_pending_transactions) -> A830Gmu::forceOff -> plan ->
 *   [CX powered again only if it was off] -> S4/S5 (GMU firmware, cold boot) -> S6 (hw_init, CP_ME_INIT, the rings empty) ->
 *   S7 (CP_SET_SECURE_MODE 0) -> interrupt lines -> gate open.
 * The plan names the one job that hung; its queue goes with it and every other job runs again once the gate opens (Linux msm
 * recover_worker). Only a recovery whose own step fails loses the GPU, and a client exit or reviveTick tries again. How often the GPU hung
 * is no reason.
 *
 * report() may be called from any context, interrupt context included (two atomics and env.wake); the recovery itself runs on the service
 * thread (A830Dcvs owns it) or synchronously through recover() (S8 self-test timeout, tests). */

/* Global registers captured before the reset (GX only when it is powered), plus what A830RecoveryOps::snapshot adds. */
struct A830HangSnapshot {
    uint64_t whenNs;
    uint8_t cause;
    bool cxOn,gxOn;
    uint8_t reserved;
    uint32_t fence,lastSubmitted;
    /* GMU (CX) */
    uint32_t gfxPwrClkStatus,rpmhPowerState,cxBusyStatus,aoStatus,gmu2hostInfo,cm3InitResult,ahbFenceStatus,intUnmasked;
    /* GX */
    uint32_t rbbmStatus,rbbmStatus1,int0Status,cpRptr,cpWptr,cpIntGlobal,cpRlError[2];
    uint64_t ib1Base,ib2Base;
    uint32_t ib1Rem,ib2Rem;
    /* A830RecoveryOps::snapshot: BR and BV pipes, SMMU CB0 and CB2 */
    uint32_t pipeHwFault[2],pipeIntStatus[2],pipeStatus[2],pipeProtect[2];
    uint32_t smmuFsr[2];
    uint64_t smmuFar[2];
    uint64_t detail;
    uint32_t standing;                  /* the client's fence of the job the CP stands in, 0 without one (A830RecoveryOps::snapshot) */

    /* The job whose shaders still fault when a ClientExit snapshot finds a GPU translation fault, else 0. */
    uint32_t clientExitFaultFence() const;
};

/* One pipe's IB1 and IB2 (CP_IB1/IB2_BASE and _REM_SIZE through CP_APERTURE_CNTL_HOST): base and the dwords left. A830Recovery::readIbs
 * fills it, for the hang snapshot (BR) and the fault detail (UniXNU-piano, 2026-11-21: BR and BV at the poll that finds a CB0 fault). */
struct A830IbState {uint64_t ib1Base,ib2Base;uint32_t ib1Rem,ib2Rem;};

static inline bool A830ContextReset(uint8_t cause)
{
    return cause==A830FaultClientExit || cause==A830FaultPageFault;
}

/* The gate of the ABI shell (NativeAdrenoPublish/UserClient). */
enum A830Gate : uint8_t {A830GateOpen,A830GateRecovering,A830GateLost};

static inline const char *A830FaultCauseName(uint8_t cause)
{
    static constexpr const char *names[]={"none","hang detect","CP HW error","watchdog: no progress","GMU fault",
        "GMU watchdog","WPTR fence","self-test","slumber","wake","HFI","client exit","page fault","publishing"};
    static_assert(sizeof names/sizeof names[0]==A830FaultCount+1,"cover each fault and the publishing sentinel");
    return cause<=A830FaultCount?names[cause]:"unknown cause";
}

/* Whether a client's job can cause the fault: a GMU fault, an HFI exchange, the fenced WPTR write, a slumber or wake and the S8 self-test are
 * the driver's own. With the watchdog it is one that keeps the shader cores busy: a CP that stands still between them, or does not get to
 * another ring, can be the driver's fault as well, and the job is blamed when that happens to it twice. */
static inline bool A830FaultBlamesClient(uint8_t cause)
{
    return cause==A830FaultHang || cause==A830FaultCpHwError || cause==A830FaultWatchdog;
}

struct A830RecoveryOps {
    void *context;
    /* The device behind it: Open places submissions, Recovering keeps them, Lost refuses them for good and faults every connection. cause
     * is the A830FaultCause of the recovery or loss. */
    void (*gate)(void *context,uint8_t gate,uint8_t cause);
    void (*irqRestore)(void *context);                                /* A830Irq, A830Gmu: the storm-guarded lines on again */
    /* A830Cp: read a _PIPE register through CP_APERTURE_CNTL_HOST under the MMIO lock (aperture written back to 0). */
    IOReturn (*readPipe)(void *context,uint8_t pipe,uint32_t reg,uint32_t *value);
    /* A830Cp/A830Smmu: per-pipe CP fault registers, CB0/CB2 FSR/FAR into the snapshot (may be null). */
    void (*snapshot)(void *context,A830HangSnapshot *snapshot);
    /* The GPU stopped, no fence moves: which job is given up (blame: the job the GPU stood in can be at fault). Returns the jobs given
     * up; *replayed: those that run again after the gate opens. */
    uint32_t (*plan)(void *context,bool blame,uint32_t *replayed);
    /* R3b runs these under the power mutex. The vote must prove a new 160 MHz / bus 2 ACK. */
    IOReturn (*qualificationLowVote)(void *context,bool dropAck)=nullptr;
    IOReturn (*qualificationQuiesce)(void *context)=nullptr;
    bool (*qualificationGxOff)(void *context)=nullptr;
    void (*qualificationStage)(void *context,const char *stage,IOReturn result)=nullptr;
    /* Reap completed work before checking if any cancelled job still needs a restart. */
    bool (*cancelledJobs)(void *context)=nullptr;
    bool (*cxAccessible)(void *context)=nullptr;       // hardware preflight for CX-aperture access
    void (*retryResult)(void *context,IOReturn result)=nullptr;
    /* A switch between rings failed or is not done in time (A830Rings::failed, overdue). quiet: how long the CP has stood where it is,
     * for a job it cannot leave in the middle makes room only at its end. */
    bool (*overdue)(void *context,uint64_t quiet)=nullptr;
};

struct A830RecoveryConfig {
    bool enabled=true;              /* false: a loss is final at once (bring-up M7-M9) */
    uint32_t watchdogPeriodMs=250;  /* progress check while work is in flight: Linux msm_gpu.h DRM_MSM_HANGCHECK_DEFAULT_PERIOD, halved */
    uint32_t stuckMs=500;           /* the CP does not move and nothing behind it is busy: the same period */
    uint32_t gbifTimeoutUs=100000;  /* each GBIF halt acknowledgement */
};

struct A830RecoveryStats {
    uint32_t reports,coalesced,recoveries,failures,watchdogHangs,jobsFailed;
    uint32_t lastMs,maxMs;
    uint8_t lastCause,lostCause;
    uint16_t lostStep;
    IOReturn lostResult;
    uint32_t gbifTimeouts;
    /* Recoveries that reached the plan and opened the gate, jobs run again, gate-to-open time of the last and the longest recovery in
     * microseconds. */
    uint32_t replayRecoveries,jobsReplayed,lastUs,maxUs;
    /* Attempts to restart a lost GPU. */
    uint32_t revives;
};
class A830Recovery {
public:
    IOReturn init(const A830RecoveryConfig &config,const A830PowerIo &io,const A830PowerEnv &env,const A830PowerOps &ops,
                  const A830RecoveryOps &recoveryOps,A830PowerState *power);
    /* Any context: remember the first cause and wake the service thread. Reports during a recovery are coalesced. */
    void report(uint8_t cause,uint64_t detail);
    bool faultPending() const {
        const auto cause=__atomic_load_n(&pendingCause_,__ATOMIC_ACQUIRE);
        return cause!=A830FaultNone && cause!=Publishing;
    }
    bool pending() const {return !shutdownRequested() && (faultPending() || __atomic_load_n(&lowRequest_,__ATOMIC_ACQUIRE));}
    void requestQualificationLow(uint32_t reason,uint64_t now,bool dropAck=false);
    uint64_t protectionAt() const {return __atomic_load_n(&protectionAt_,__ATOMIC_ACQUIRE);}
    bool qualificationLowConfirmed() const {return qualificationSafeLow();}
    /* Service thread: run the pending recovery, if any. */
    IOReturn runPending();
    /* Service thread: try a lost GPU again, ReviveDelayNs after the last attempt. */
    bool reviveTick(uint64_t now);
    static constexpr uint64_t ReviveDelayNs=60000000000ull;
    /* Thread context, without client or publish locks. The caller has stopped admission to the closed context. */
    IOReturn recoverClientExit();
    uint32_t recoverEvents() const {return __atomic_load_n(&recoverEvents_,__ATOMIC_RELAXED);}
    uint32_t recoveries() const {return __atomic_load_n(&stats_.recoveries,__ATOMIC_ACQUIRE);}
    uint32_t lostEvents() const {return __atomic_load_n(&lostEvents_,__ATOMIC_RELAXED);}
    /* Synchronous recovery of `cause` (takes the power mutex). */
    IOReturn recover(uint8_t cause,uint64_t detail);
    /* Final loss without a recovery attempt (also the M7-M9 path). Takes the power mutex. */
    void declareLost(uint8_t cause,uint64_t detail,IOReturn result);
    void shutdownWatchdog() { __atomic_store_n(&shutdown_,true,__ATOMIC_RELEASE); }
    bool shutdownRequested() const { return __atomic_load_n(&shutdown_,__ATOMIC_ACQUIRE); }
    /* Service thread, every watchdogPeriodMs while work is in flight (A830Dcvs calls it); returns true on a new hang. */
    bool watchdogTick(uint64_t now);
    /* Changes with every such look that found the GPU at work. */
    uint32_t progress() const {return __atomic_load_n(&wdProgress_,__ATOMIC_RELAXED);}
    static uint16_t reasonOf(uint8_t cause);
    bool lost() const {return __atomic_load_n(&lost_,__ATOMIC_ACQUIRE);}
    bool busy() const {return __atomic_load_n(&running_,__ATOMIC_ACQUIRE);}   /* a recovery is running */
    const A830HangSnapshot &snapshot() const {return snapshot_;}
    const A830RecoveryStats &stats() const {return stats_;}
    const A830RecoveryConfig &config() const {return config_;}
    void qualification(void (*unsafe)(void *,A830ExitOrigin),void *context) {qualification_=true;unsafe_=unsafe;unsafeContext_=context;}
    // No power or HFI mutex: the independent heartbeat may close the actual submit ring.
    void closeQualification(uint8_t cause=A830FaultHfi);
    void qualificationR3b() {qualificationR3b_=true;}
    /* Daily mode (pagani-gpu-daily=1, gpu-daily2 after gpu-daily1): recovery is the daily line's. A GPU hang/watchdog/CP error
     * keeps the guard open (no close, no latch) and restarts the GPU; no recovery uses the strict force-off. If the GMU cannot stop,
     * recovery can collapse CX before restarting. A failed recovery declares the GPU lost. The guard's own
     * thermal exits cap ordinary votes at 160 MHz; raw 105 C stays the only native unsafe exit. */
    void qualificationDaily() {daily_=true;}
    bool qualificationIsDaily() const {return daily_;}
    bool safeOff() const {return __atomic_load_n(&safeOff_,__ATOMIC_ACQUIRE);}
    bool qualificationSafeLow() const {return __atomic_load_n(&qualificationSafeLow_,__ATOMIC_ACQUIRE);}

    /* GBIF halt (4.13.4; KGSL gen8_halt_gbif / Linux a8xx_bus_clear_pending_transactions): returns the acknowledgements
     * that timed out (bit 0 GX, 1 client, 2 arbiter); halts are released in any case. */
    uint32_t haltGbif(bool gx);
    /* Capture the global registers (GX ones only when GFX_PWR_CLK_STATUS says GX is on). */
    void capture(uint8_t cause,uint64_t detail,A830HangSnapshot *out);
    /* Read a pipe's IB1/IB2 through the readPipe hook while the caller holds GX up. Returns true when all fields were read. */
    bool readIbs(uint8_t pipe,A830IbState *out) const;

private:
    static constexpr uint8_t Publishing=A830FaultCount;
    void stage(const char *name,IOReturn result=kIOReturnSuccess) {
        if(rops_.qualificationStage)rops_.qualificationStage(rops_.context,name,result);
    }
    IOReturn recoverLocked(uint8_t cause,uint64_t detail,bool revive=false);
    IOReturn recoverNowLocked(uint8_t cause,uint64_t detail,bool revive=false);
    bool qualificationAsleep() const {
        return power_->phase()==A830PowerSlumber && power_->rsccSlept() &&
            (!power_->cxOn() || (rops_.qualificationGxOff && rops_.qualificationGxOff(rops_.context)));
    }
    IOReturn strictOff(bool provenAsleep,bool *forceOffAttempted=nullptr);
    bool cxAccessible() const {return power_->cxOn() && (!rops_.cxAccessible || rops_.cxAccessible(rops_.context));}
    void minimalSnapshot(uint8_t cause,uint64_t detail);
    void loseLocked(uint8_t cause,uint8_t stage,uint16_t step,IOReturn result);
    uint32_t rd(uint8_t window,uint32_t offset) const {return io_.read32(io_.context,window,offset);}
    void wr(uint8_t window,uint32_t offset,uint32_t value) const {io_.write32(io_.context,window,offset,value);}
    bool pollGpu(uint32_t dword,uint32_t mask,uint32_t timeoutUs);

    A830RecoveryConfig config_{};
    A830PowerIo io_{};
    A830PowerEnv env_{};
    A830PowerOps ops_{};
    A830RecoveryOps rops_{};
    A830PowerState *power_=nullptr;
    A830HangSnapshot snapshot_{};
    A830RecoveryStats stats_{};
    uint8_t pendingCause_=A830FaultNone;
    uint64_t pendingDetail_=0;
    bool lost_=false,running_=false,initialized_=false;
    uint64_t retryAtNs_=0;   /* under the power mutex */
    bool clientReviveTried_=false;
    bool qualification_=false,qualificationClosed_=false,qualificationR3b_=false,daily_=false;
    bool strictMode() const {return qualificationR3b_ && !daily_;}
    bool closesQualification(uint8_t cause) const
    {return qualification_ && !(daily_ && (A830FaultBlamesClient(cause) || A830ContextReset(cause)));}
    uint64_t protectionAt_=0;
    uint32_t lowRequest_=0;
    bool safeOff_=false;
    bool qualificationSafeLow_=false;
    void (*unsafe_)(void *,A830ExitOrigin)=nullptr;
    void *unsafeContext_=nullptr;
    /* watchdog */
    uint64_t wdMoved_=0;                /* when the CP last moved, */
    uint64_t wdBusy_=0;                 /* or something behind it was busy */
    uint32_t wdFence_=0,wdRptr_=0,wdIb1Rem_=0;
    uint64_t wdIb1_=0;
    uint32_t wdProgress_=0;
    bool shutdown_=false;
    bool wdArmed_=false;
    uint32_t recoverEvents_=0,lostEvents_=0;
};

extern "C" {
/* Fault entry for the other modules (A830Irq fault_call, A830Gmu gmuWork/aoIrq, NativeAdrenoRing fenced write, the S8
 * self-test): forwards to the recovery of the running device; a no-op before S10. Interrupt-safe. */
void adreno830_recovery_report(uint8_t cause,uint64_t detail);
IOReturn adreno830_recovery_client_exit(void);
/* 0 open, 1 recovering, 2 lost (A830Gate): what the ABI shell checks before a submission or a new connection. */
uint8_t adreno830_recovery_gate(void);
/* Handoff to the ABI gate, from report publication until the worker has stopped admission. */
bool adreno830_recovery_report_pending(void);
/* A830Recovery::progress of the running device. */
uint32_t adreno830_recovery_progress(void);
/* The running device's recovery counters (false before init): machdep.piano_gpu_recovery. */
bool adreno830_recovery_stats(A830RecoveryStats *out);
#ifdef ADRENO830_MACOS
/* UniXNU-piano (macOS 27): the hang verdict's snapshot on the console (NativeAdrenoPublish.cpp; a weak no-op in A830Recovery.cpp),
 * called by the orchestrator's snapshot hook once the CP pipe and SMMU registers are in. Thread context (the recovery's). */
void native_adreno_note_hang_snapshot(const A830HangSnapshot *snapshot);
#endif
}

#endif
