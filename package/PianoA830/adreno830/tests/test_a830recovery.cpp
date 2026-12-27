/* SPDX-License-Identifier: MIT */
/* host-test: A830PowerState.cpp A830Recovery.cpp A830Dcvs.cpp platform/sm8750/Sm8750Tsens.c
 * Recovery of ARCHITECTURE 4.13.4 against the register model: the gate closes, RBBM_INT_0_MASK goes to 0, the snapshot is taken
 * (GX registers only with GX up), the GBIF halts GX side -> client -> arbiter -> release, A830Gmu::forceOff runs after the halt, the
 * plan names the job that is given up, then S4/S5 (no CX timer re-seed and no SMMU restore while CX stayed up), S6, S7 resume only, the storm-guarded lines re-enabled, the gate opens. However often the GPU hangs
 * it starts again; only a recovery that fails loses it. Reports coalesce; the software watchdog fires once the CP stood still for
 * 500 ms with nothing busy behind it, and never without work. A shader that keeps the cores busy is waited for, by a switch between
 * rings, too. A fault during slumber or wake recovers through a full power-up. The design profile
 * throughout; the annibale profile runs the same restart (operations and register writes), and its next slumber releases
 * the OOB_GPU the restart kept. */
#include "A830PowerFakes.h"
#include "NativeAdrenoPublish.h"
#include <cstring>

static A830PowerState gPower;
static A830Recovery gRecovery;

static void boot(const A830RecoveryConfig &config=A830RecoveryConfig{},const A830PowerConfig &power=A830PowerConfig{},
                 const A830RecoveryOps &rops=gRecoveryOps,const A830PowerOps &ops=gPowerOps)
{
    resetAll();
    CHECK(gPower.init(power,gIo,gPowerEnv,ops)==kIOReturnSuccess);
    CHECK(gRecovery.init(config,gIo,gPowerEnv,ops,rops,&gPower)==kIOReturnSuccess);
    gPower.start(4,3);
    gOps.lastSubmitted=120;gOps.retired=117;gOps.jobs=3;
    gHw.at(A830PowerWinGpu,G(A8XX_RBBM_STATUS))=0x00800004u;
    gHw.at(A830PowerWinGpu,G(A8XX_RBBM_INT_0_STATUS))=A8XX_RBBM_INT_0_HANG_DETECT;
    gHw.at(A830PowerWinGpu,G(A8XX_CP_RB_RPTR))=0x140;
    gHw.at(A830PowerWinGpu,G(A8XX_CP_RB_WPTR))=0x1c0;
    gPipeRegs[A8XX_CP_IB1_BASE]=0x20004000;gPipeRegs[A8XX_CP_IB1_BASE_HI]=0;gPipeRegs[A8XX_CP_IB1_REM_SIZE]=0x30;
}

static void testInit()
{
    resetAll();
    A830PowerState power;
    CHECK(power.init(A830PowerConfig{},gIo,gPowerEnv,gPowerOps)==kIOReturnSuccess);
    A830Recovery r;
    CHECK(r.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,gRecoveryOps,nullptr)==kIOReturnBadArgument);
    A830PowerOps ops=gPowerOps;ops.gmuForceOff=nullptr;
    CHECK(r.init(A830RecoveryConfig{},gIo,gPowerEnv,ops,gRecoveryOps,&power)==kIOReturnBadArgument);
    A830RecoveryOps rops=gRecoveryOps;rops.gate=nullptr;
    CHECK(r.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,rops,&power)==kIOReturnBadArgument);
    rops=gRecoveryOps;rops.plan=nullptr;
    CHECK(r.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,rops,&power)==kIOReturnBadArgument);
    rops=gRecoveryOps;
    A830RecoveryConfig c;c.watchdogPeriodMs=0;
    CHECK(r.init(c,gIo,gPowerEnv,gPowerOps,gRecoveryOps,&power)==kIOReturnBadArgument);
    rops.readPipe=nullptr;rops.snapshot=nullptr;rops.irqRestore=nullptr;
    CHECK(r.init(A830RecoveryConfig{},gIo,gPowerEnv,gPowerOps,rops,&power)==kIOReturnSuccess);
}

static void testMinimalRecovery()
{
    boot();
    gOps.jobs=1;gOps.replayed=2;
    const size_t before=gHw.log.size();
    CHECK(gRecovery.recover(A830FaultHang,0x800000)==kIOReturnSuccess);
    /* Operation order. */
    const std::vector<std::string> expected={"gate:1","snapshot","gmuForceOff","plan","gmuStart","cpStart",
                                             "secureResume","irq:27:on","irqRestore","gate:0"};
    std::vector<std::string> ops;
    for(const auto &c:gOps.calls)if(c!="readPipe")ops.push_back(c);
    CHECK(ops==expected);
    CHECK(gOps.count("cxTimerSeed")==0 && gOps.count("smmuRestore")==0 && gOps.count("cxPowerOn")==0 &&
          gOps.count("cxPowerOff")==0);
    /* GMU started at the DCVS target (here the start level), after the RSCC sleep of forceOff; CX stayed up. */
    CHECK(gOps.lastArgs.level==4 && gOps.lastArgs.bus==3 && gOps.lastArgs.rsccWake && !gOps.lastArgs.cxLost);
    /* Registers: mask 0 before the GBIF halt, the halt order, RBBM_GBIF_HALT not released (hw_init does it). */
    const long mask=gHw.writeAt(A830PowerWinGpu,G(A8XX_RBBM_INT_0_MASK),0,before);
    const long gx=gHw.writeAt(A830PowerWinGpu,G(A8XX_RBBM_GBIF_HALT),A8XX_RBBM_GBIF_HALT_GX,before);
    const long client=gHw.writeAt(A830PowerWinGpu,G(A8XX_GBIF_HALT),A8XX_GBIF_HALT_CLIENT,before);
    const long arb=gHw.writeAt(A830PowerWinGpu,G(A8XX_GBIF_HALT),A8XX_GBIF_HALT_ARB,before);
    const long release=gHw.writeAt(A830PowerWinGpu,G(A8XX_GBIF_HALT),0,before);
    CHECK(mask>=0 && gx>mask && client>gx && arb>client && release>arb);
    CHECK(gHw.writeAt(A830PowerWinGpu,G(A8XX_RBBM_GBIF_HALT),0,before)<0);
    /* Snapshot. */
    const A830HangSnapshot &s=gRecovery.snapshot();
    CHECK(s.cause==A830FaultHang && s.detail==0x800000 && s.cxOn && s.gxOn && s.rbbmStatus==0x00800004u);
    CHECK(s.int0Status==A8XX_RBBM_INT_0_HANG_DETECT && s.cpRptr==0x140 && s.cpWptr==0x1c0 && s.ib1Base==0x20004000 &&
          s.ib1Rem==0x30 && s.fence==117 && s.lastSubmitted==120 && s.smmuFsr[0]==2);
    CHECK(adreno830_status.reg==A830_GPU_REG_PHYS(A8XX_RBBM_STATUS) && adreno830_status.expect==(uint64_t(120)<<32|117));
    /* A recoverable report never advertises a lost device. */
    CHECK(gStatus.lost.empty() && !gStatus.recovering.empty());
    bool s5=false,s6=false,s7=false;
    for(const auto &r:gStatus.recovering) {s5|=r[0]==A830SGmu;s6|=r[0]==A830SCp;s7|=r[0]==A830SZap;}
    CHECK(s5 && s6 && s7 && gStatus.running==1 && adreno830_status.state==A830Done);
    CHECK(adreno830_status.recoveries==1 && adreno830_status.hangs==1 && adreno830_status.faults==1);
    CHECK(gRecovery.stats().recoveries==1 && gRecovery.stats().jobsFailed==1 && gRecovery.stats().jobsReplayed==2 && !gRecovery.lost());
    CHECK(gPower.phase()==A830PowerActive && gPower.votedLevel()==4 && !gPower.rsccSlept() && gOps.oobDepth==0);
    CHECK(adreno830_recovery_gate()==A830GateOpen);
}

static void testGxOff()
{
    /* GX already collapsed: no GX register is touched (synchronous external abort), GBIF halt skips the GX side. */
    boot();
    gHw.at(A830PowerWinGmu,M(A8XX_GMUCX_GFX_PWR_CLK_STATUS))=A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF;
    const size_t before=gHw.log.size();
    bool gxTouched=false;
    gHw.readHook=[&](uint8_t window,uint32_t offset,uint32_t *) {
        if(window==A830PowerWinGpu && offset<G(0x3C00))gxTouched=true;   /* RBBM/CP (GX); GBIF (0x3C00+) is CX */
        return false;
    };
    gOps.during=[&](const std::string &name) {if(name=="gmuStart")gHw.readHook=nullptr;};
    CHECK(gRecovery.recover(A830FaultGmuWatchdog,0)==kIOReturnSuccess);
    CHECK(!gxTouched && !gRecovery.snapshot().gxOn && gRecovery.snapshot().rbbmStatus==0);
    CHECK(gHw.writeAt(A830PowerWinGpu,G(A8XX_RBBM_GBIF_HALT),A8XX_RBBM_GBIF_HALT_GX,before)<0);
    CHECK(gHw.writeAt(A830PowerWinGpu,G(A8XX_RBBM_INT_0_MASK),0,before)<0);
    CHECK(gStatus.lost.empty() && gRecovery.snapshot().cause==A830FaultGmuWatchdog && adreno830_status.hangs==0);
}

static void testIfpcDuringRecovery()
{
    A830PowerConfig power;power.ifpc=true;
    for(bool holdFailed:{false,true}) {
        boot(A830RecoveryConfig{},power);
        const size_t first=gHw.log.size();
        const uint32_t clocks=M(A8XX_GMUCX_GFX_PWR_CLK_STATUS);
        if(holdFailed)gOps.fail["oobSet"]=kIOReturnTimeout;
        gOps.during=[&](const std::string &op) {
            if(op=="oobSet" && holdFailed)
                gHw.at(A830PowerWinGmu,clocks)=A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF;
            if(op=="gmuForceOff")CHECK(gOps.oobDepth==0 && !gPower.accessBegin(true));
        };
        gHw.readHook=[&](uint8_t win,uint32_t reg,uint32_t *) {
            if(win==A830PowerWinGpu && reg<G(0x3c00))CHECK(gOps.oobDepth>0);
            return false;
        };
        CHECK(gRecovery.recover(A830FaultHang,0)==kIOReturnSuccess);
        CHECK(gRecovery.snapshot().gxOn==!holdFailed);
        CHECK((gHw.writeAt(A830PowerWinGpu,G(A8XX_RBBM_INT_0_MASK),0,first)>=0)==!holdFailed);
        CHECK((gHw.writeAt(A830PowerWinGpu,G(A8XX_RBBM_GBIF_HALT),1,first)>=0)==!holdFailed);
        CHECK(gPower.ifpcActive() && gPower.gmuEpoch()==2 && gOps.lastArgs.ifpc && gOps.oobDepth==0);
    }
    std::printf("PASS: recovery with IFPC keeps GX MMIO under OOB or skips it when GX collapses before the hold\n");
}

/* How often the GPU hangs, and whose fault it is, never loses it. */
static void testNoBudget()
{
    boot();
    for(unsigned i=0;i<4;++i)
        for(uint8_t cause=A830FaultHang;cause<A830FaultCount;++cause)CHECK(gRecovery.recover(cause,i)==kIOReturnSuccess);
    CHECK(gRecovery.stats().recoveries==4u*(A830FaultCount-1) && !gRecovery.lost() && gRecovery.stats().failures==0);
    CHECK(gOps.count("gate:2")==0 && adreno830_recovery_gate()==A830GateOpen);
    /* Lost is final for reports and recover(): only a restart that works opens it. */
    gRecovery.declareLost(A830FaultWptrFence,3,kIOReturnTimeout);
    CHECK(gRecovery.stats().lostCause==A830FaultWptrFence && adreno830_recovery_gate()==A830GateLost);
    gOps.calls.clear();
    gRecovery.report(A830FaultHang,4);
    CHECK(!gRecovery.pending() && gRecovery.recover(A830FaultHang,4)==A830ReturnNotResponding && gOps.calls.empty());
    CHECK(gPower.acquire()==A830ReturnNotResponding);
    /* Recovery disabled (M7-M9 behaviour): the first loss is final. */
    A830RecoveryConfig off;off.enabled=false;
    boot(off);
    CHECK(gRecovery.recover(A830FaultHang,0)==A830ReturnNotResponding && gRecovery.lost() && gOps.count("gmuForceOff")==0);
    CHECK(gOps.count("plan")==0 && adreno830_status.faults==1);
}

static void testCauseMatrix()
{
    /* Fault injection matrix (M13 b): each hang-class cause recovers with its 8.3 reason; hangs counts the hang ones. Every
     * gate carries the cause, and the plan blames a job only for what a client's job can produce (the hang detector, CP_HW_ERROR, the
     * software watchdog while the shader cores are busy): a GMU, HFI, fenced-write, slumber, wake or S8 self-test fault is the
     * driver's own, and so can be a CP that stands still between shaders. */
    struct Case {uint8_t cause;uint16_t reason;bool hang,blame;};
    const Case cases[]={{A830FaultHang,A830ReasonHang,true,true},{A830FaultCpHwError,A830ReasonCpFault,false,true},
                        {A830FaultWatchdog,A830ReasonHang,true,true},{A830FaultGmu,A830ReasonGmuFault,false,false},
                        {A830FaultGmuWatchdog,A830ReasonGmuFault,false,false},{A830FaultWptrFence,A830ReasonTimeout,false,false},
                        {A830FaultSelfTest,A830ReasonHang,true,false},{A830FaultSlumber,A830ReasonUnexpectedState,false,false},
                        {A830FaultWake,A830ReasonUnexpectedState,false,false},{A830FaultHfi,A830ReasonHfiStatus,false,false},
                        {A830FaultClientExit,A830ReasonUnexpectedState,false,false},
                        {A830FaultPageFault,A830ReasonSmmuFault,false,false}};
    static_assert(sizeof cases/sizeof cases[0]==A830FaultCount-1,"every cause");
    for(const Case &c:cases) {
        for(const bool shading:{false,true}) {
            boot();
            gHw.at(A830PowerWinGpu,G(A8XX_RBBM_STATUS))=shading?A8XX_RBBM_STATUS_GPU_BUSY_IGN_AHB_CP:0;
            CHECK(gRecovery.recover(c.cause,7)==kIOReturnSuccess && !gRecovery.lost());
            CHECK(gOps.blamed==std::vector<bool>{c.blame && (shading || c.cause!=A830FaultWatchdog)});
        }
        CHECK(gStatus.lost.empty() && gRecovery.snapshot().cause==c.cause);
        CHECK(adreno830_status.hangs==(c.hang?1u:0u) && adreno830_status.recoveries==1 && gStatus.running==1);
        CHECK(gOps.gates.front()==A830GateRecovering && gOps.gates.back()==A830GateOpen);
        CHECK(gOps.gateCauses==std::vector<uint8_t>(gOps.gates.size(),c.cause));
        CHECK(A830FaultBlamesClient(c.cause)==c.blame);
        gRecovery.declareLost(c.cause,8,kIOReturnIOError);
        CHECK(gStatus.lost.size()==1 && gStatus.lost[0][2]==c.reason);
    }
    CHECK(!A830FaultBlamesClient(A830FaultNone) && !A830FaultBlamesClient(A830FaultCount));
    boot();
    CHECK(gRecovery.recover(A830FaultNone,0)==kIOReturnBadArgument && gRecovery.recover(A830FaultCount,0)==kIOReturnBadArgument);
}

static void testCauseNames()
{
    for(unsigned cause=A830FaultNone;cause<=A830FaultCount;++cause) {
        const char *name=A830FaultCauseName(uint8_t(cause));
        CHECK(name && *name && !std::strchr(name,'?') && std::strcmp(name,"unknown cause"));
    }
    CHECK(!std::strcmp(A830FaultCauseName(A830FaultClientExit),"client exit"));
    CHECK(!std::strcmp(A830FaultCauseName(A830FaultPageFault),"page fault"));
    CHECK(!std::strcmp(A830FaultCauseName(A830FaultCount),"publishing"));
    CHECK(!std::strcmp(A830FaultCauseName(A830FaultCount+1),"unknown cause"));
    CHECK(!std::strcmp(A830FaultCauseName(UINT8_MAX),"unknown cause"));
}

static void testFailedRecovery()
{
    struct Case {const char *op;uint8_t stage;};
    const Case cases[]={{"gmuStart",A830SGmu},{"cpStart",A830SCp},{"secureResume",A830SZap}};
    for(const Case &c:cases) {
        boot();
        gOps.fail[c.op]=kIOReturnTimeout;
        gOps.failStep=0x41;
        CHECK(gRecovery.recover(A830FaultHang,0)==kIOReturnTimeout);
        CHECK(gRecovery.lost() && gPower.phase()==A830PowerLost && gOps.gates.back()==A830GateLost);
        CHECK(gStatus.lost.back()[0]==c.stage && gStatus.lost.back()[1]==0x41 && gStatus.lost.back()[3]==uint32_t(kIOReturnTimeout));
        CHECK(gOps.count("irqRestore")==0 && gOps.count("gate:0")==0 && gRecovery.stats().failures==1);
    }
    /* GBIF diagnostic timeouts are recorded. A failed force-off must gate
     * CP reset and replay, since the old ring may still belong to the GPU. */
    boot();
    gOps.fail["gmuForceOff"]=kIOReturnTimeout;
    gHw.gbifAck=false;gHw.rbbmGbifAck=false;
    CHECK(gRecovery.recover(A830FaultHang,0)==kIOReturnTimeout && gRecovery.stats().gbifTimeouts==3);
    CHECK(gRecovery.lost() && gOps.count("cpStart")==0 && gOps.count("plan")==0);
    boot();
    CHECK(gPower.accessBegin(false));
    CHECK(gRecovery.recover(A830FaultHang,0)==kIOReturnTimeout && gRecovery.lost());
    CHECK(gOps.count("gmuForceOff")==0 && gOps.count("cpStart")==0);
    gPower.accessEnd(false);
    boot();
    CHECK(gPower.acquire()==kIOReturnSuccess);   /* a submit waiting behind the connection lock */
    CHECK(gRecovery.recover(A830FaultHang,0)==kIOReturnSuccess && gOps.count("cpStart")==1);
    gPower.release();
}

static void testColdRecovery()
{
    A830PowerOps ops=gPowerOps;
    ops.prepareCxCollapse=[](void *) {return gOps.hit("prepareCxCollapse");};
    A830RecoveryOps rops=gRecoveryOps;
    rops.qualificationQuiesce=[](void *) {return gOps.hit("strictQuiesce");};
    for(bool revive:{false,true})for(bool fail:{false,true}) {
        boot({}, {},rops,ops);
        CHECK(gPower.cxOn());
        if(revive) {
            gRecovery.declareLost(A830FaultGmu,0,kIOReturnIOError);
            CHECK(NativeAdrenoOpenRefusal(gRecovery.lost(),0,0)==NativeAdrenoReturnNotResponding);
            gStatus.lost.clear();
            gEnv.now+=A830Recovery::ReviveDelayNs;
        }
        gOps.fail["gmuForceOff"]=kIOReturnNotReady;
        if(fail) {
            gOps.fail["gmuStart"]=kIOReturnIOError;
            gOps.failStep=0x41;
        }
        gOps.during=[](const std::string &name) {
            if(name=="cxPowerOn")CHECK(!gPower.cxOn() && gPower.cxLost() && adreno830_recovery_gate()!=A830GateOpen);
        };
        if(revive)CHECK(gRecovery.reviveTick(gEnv.now));
        else CHECK(gRecovery.recover(A830FaultGmu,0)==(fail?kIOReturnIOError:kIOReturnSuccess));
        CHECK(gOps.count("prepareCxCollapse")==1 && gOps.count("cxPowerOff")==1 && gOps.count("cxPowerOn")==1);
        CHECK(gOps.index("gmuForceOff")<gOps.index("prepareCxCollapse") &&
              gOps.index("prepareCxCollapse")<gOps.index("cxPowerOff") && gOps.index("cxPowerOff")<gOps.index("cxPowerOn"));
        CHECK(gOps.index("cxPowerOn")<gOps.index("smmuRestore") && gOps.index("smmuRestore")<gOps.index("cxTimerSeed") &&
              gOps.index("cxTimerSeed")<gOps.index("gmuStart") && gOps.lastArgs.cxLost && !gOps.lastArgs.rsccWake);
        CHECK(gOps.count("gmuStart")==1 && gRecovery.stats().revives==unsigned(revive));
        if(fail) {
            CHECK(gRecovery.lost() && adreno830_recovery_gate()==A830GateLost && gOps.count("cpStart")==0);
            CHECK(gRecovery.stats().failures==1 && gRecovery.stats().recoveries==0 && gStatus.lost.size()==1);
            CHECK(gStatus.lost.back()[0]==A830SGmu && gStatus.lost.back()[1]==0x41);
            CHECK(NativeAdrenoOpenRefusal(gRecovery.lost(),0,0)==NativeAdrenoReturnNotResponding);
            CHECK(!gRecovery.reviveTick(gEnv.now));
        } else {
            CHECK(!gRecovery.lost() && adreno830_recovery_gate()==A830GateOpen && gPower.phase()==A830PowerActive);
            CHECK(gOps.count("plan")==1 && gOps.index("cxPowerOff")<gOps.index("plan") &&
                  gOps.index("plan")<gOps.index("gmuStart"));
            CHECK(gRecovery.stats().failures==0 && gRecovery.stats().recoveries==1 && gStatus.lost.empty());
            CHECK(NativeAdrenoOpenRefusal(gRecovery.lost(),0,0)==kIOReturnSuccess);
        }
    }

    boot({}, {},rops,ops);
    gRecovery.qualificationR3b();
    gOps.fail["gmuForceOff"]=kIOReturnNotReady;
    CHECK(gRecovery.recover(A830FaultGmu,0)==kIOReturnSuccess && !gRecovery.lost());
    CHECK(gOps.index("strictQuiesce")<gOps.index("gmuForceOff") && gOps.count("cxPowerOff")==1 && gOps.lastArgs.cxLost);

    boot({}, {},rops,ops);
    gOps.fail["gmuForceOff"]=kIOReturnNotReady;
    gOps.warnings=Sm8750GpuOffCxStillOn;
    CHECK(gRecovery.recover(A830FaultGmu,0)==kIOReturnNotReady && gRecovery.lost() && !gPower.cxOn() && !gPower.cxLost());
    CHECK(gOps.count("cxPowerOff")==1 && !gOps.count("cxPowerOn") && !gOps.count("gmuStart"));

    rops.cxAccessible=[](void *) {return false;};
    boot({}, {},rops,ops);
    const size_t before=gHw.log.size();
    CHECK(gRecovery.recover(A830FaultGmu,0)==kIOReturnSuccess && !gRecovery.lost());
    CHECK(!gOps.count("gmuForceOff") && gHw.log.size()==before && gOps.count("cxPowerOff")==1 && gOps.lastArgs.cxLost);
}

static void testReports()
{
    boot();
    gRecovery.report(A830FaultNone,0);
    gRecovery.report(A830FaultCount,0);
    CHECK(!gRecovery.pending() && gEnv.wakes==0);
    adreno830_recovery_report(A830FaultCpHwError,0x200);
    CHECK(gRecovery.pending() && gEnv.wakes==1 && adreno830_recovery_gate()==A830GateRecovering);
    gRecovery.report(A830FaultHang,0x800000);
    CHECK(gRecovery.stats().coalesced==1 && gEnv.wakes==1);
    CHECK(gRecovery.runPending()==kIOReturnSuccess && !gRecovery.pending());
    CHECK(gRecovery.snapshot().cause==A830FaultCpHwError && gRecovery.snapshot().detail==0x200 && gStatus.lost.empty());
    CHECK(gRecovery.runPending()==kIOReturnSuccess && gRecovery.stats().recoveries==1);
    /* A report from inside a running recovery is coalesced into it. */
    gOps.during=[&](const std::string &name) {if(name=="cpStart")gRecovery.report(A830FaultWptrFence,0);};
    gEnv.now+=61ull*1000000000;
    CHECK(gRecovery.recover(A830FaultHang,0)==kIOReturnSuccess && !gRecovery.pending() && gRecovery.stats().coalesced==2);
    gOps.during=nullptr;
    /* declareLost: final without an attempt. */
    boot();
    gRecovery.declareLost(A830FaultWptrFence,0,kIOReturnTimeout);
    CHECK(gRecovery.lost() && gOps.count("gmuStart")==0 && gOps.count("plan")==0 && gOps.gates.back()==A830GateLost);
    CHECK(gStatus.lost.back()[2]==A830ReasonTimeout && gStatus.lost.back()[3]==uint32_t(kIOReturnTimeout));
    /* Both of its gates name the fenced write, which charges nobody. */
    CHECK((gOps.gates==std::vector<uint8_t>{A830GateRecovering,A830GateLost}) &&
          (gOps.gateCauses==std::vector<uint8_t>{A830FaultWptrFence,A830FaultWptrFence}) && !A830FaultBlamesClient(A830FaultWptrFence));
}

static void testWatchdog()
{
    boot();
    /* Nothing in flight: never fires. */
    gOps.retired=gOps.lastSubmitted;
    for(unsigned i=0;i<20;++i) {CHECK(!gRecovery.watchdogTick(gEnv.now));gEnv.now+=500000000ull;}
    /* In flight with progress every check: never fires. */
    gOps.retired=110;
    for(unsigned i=0;i<20;++i) {
        gHw.at(A830PowerWinGpu,G(A8XX_CP_RB_RPTR))=0x100+i*4;
        CHECK(!gRecovery.watchdogTick(gEnv.now));
        gEnv.now+=500000000ull;
    }
    /* Progress only in IB1_REM: still progress. */
    for(unsigned i=0;i<10;++i) {
        gPipeRegs[A8XX_CP_IB1_REM_SIZE]=0x400-i;
        CHECK(!gRecovery.watchdogTick(gEnv.now));
        gEnv.now+=500000000ull;
    }
    /* Stuck: 500 ms without any change and nothing busy -> one report, pending. */
    const uint32_t progress=gRecovery.progress();
    gEnv.now-=250000000ull;                            /* 250 ms after the last progress */
    unsigned fired=0;
    for(unsigned i=0;i<6;++i) {
        CHECK(!gRecovery.pending() || i>=2);
        fired+=gRecovery.watchdogTick(gEnv.now);
        gEnv.now+=250000000ull;
    }
    CHECK(fired==1 && gRecovery.pending() && gRecovery.progress()==progress);
    CHECK(gRecovery.runPending()==kIOReturnSuccess && gRecovery.stats().watchdogHangs==1 && adreno830_status.hangs==1);
    /* Not active (slumber or recovering): no register is read. */
    A830PowerConfig full;full.slumber=A830SlumberFull;
    boot(A830RecoveryConfig{},full);
    gPower.markLost();
    const size_t logged=gHw.log.size();
    CHECK(!gRecovery.watchdogTick(gEnv.now) && gHw.log.size()==logged);
}

/* The CP stands at one word while a long shader runs: work, however long. When the cores go idle the 500 ms begin. */
static void testWatchdogShader()
{
    boot();
    gHw.at(A830PowerWinGpu,G(A8XX_RBBM_STATUS))=A8XX_RBBM_STATUS_GPU_BUSY_IGN_AHB_CP;
    for(unsigned i=0;i<120;++i) {
        const uint32_t progress=gRecovery.progress();
        CHECK(!gRecovery.watchdogTick(gEnv.now) && gRecovery.progress()!=progress);
        gEnv.now+=250000000ull;
    }
    gHw.at(A830PowerWinGpu,G(A8XX_RBBM_STATUS))=0;
    CHECK(!gRecovery.watchdogTick(gEnv.now));
    gEnv.now+=250000000ull;
    CHECK(gRecovery.watchdogTick(gEnv.now) && gRecovery.pending());
}

/* A switch between rings that is not done in time ends the wait at once, but only when nothing works: a CP that gets on with a job it cannot
 * leave in the middle, a render pass of Direct's, makes room at its end, and so does one that stands at one word behind a long shader. */
static void testWatchdogSwitch()
{
    static bool overdue;
    A830RecoveryOps ops=gRecoveryOps;
    ops.overdue=[](void *,uint64_t quiet) {return overdue && quiet>=UINT64_C(5000000000);};   /* A830Rings::SwitchNs, as the shell has it */
    overdue=false;
    A830RecoveryConfig config;
    boot(config,A830PowerConfig{},ops);
    gHw.at(A830PowerWinGpu,G(A8XX_RBBM_STATUS))=A8XX_RBBM_STATUS_GPU_BUSY_IGN_AHB_CP;
    CHECK(!gRecovery.watchdogTick(gEnv.now) && !gRecovery.pending());
    overdue=true;
    for(unsigned i=1;i<=40;++i) {
        gPipeRegs[A8XX_CP_IB1_REM_SIZE]=0x400-i;
        gEnv.now+=250000000ull;
        CHECK(!gRecovery.watchdogTick(gEnv.now) && !gRecovery.pending());
    }
    /* The same word from here on, and the cores at work for 30 s: a healthy job. */
    for(unsigned i=0;i<120;++i) {
        const uint32_t progress=gRecovery.progress();
        gEnv.now+=250000000ull;
        CHECK(!gRecovery.watchdogTick(gEnv.now) && !gRecovery.pending() && gRecovery.progress()!=progress);
    }
    CHECK(!gOps.count("plan") && !gRecovery.stats().reports);
    /* The switch is judged from the end of that work: a CP that stands still with idle cores, after longer than any job may take. */
    config.stuckMs=60000;
    boot(config,A830PowerConfig{},ops);
    gHw.at(A830PowerWinGpu,G(A8XX_RBBM_STATUS))=A8XX_RBBM_STATUS_GPU_BUSY_IGN_AHB_CP;
    for(unsigned i=0;i<=40;++i) {gEnv.now+=250000000ull;CHECK(!gRecovery.watchdogTick(gEnv.now));}
    gHw.at(A830PowerWinGpu,G(A8XX_RBBM_STATUS))=0;
    CHECK(!gRecovery.watchdogTick(gEnv.now+4999999999ull) && gRecovery.watchdogTick(gEnv.now+5000000000ull) && gRecovery.pending());
    overdue=false;
    CHECK(gRecovery.runPending()==kIOReturnSuccess && gOps.blamed==std::vector<bool>{false});
    CHECK(!gRecovery.watchdogTick(gEnv.now) && !gRecovery.pending());
    /* Nothing in flight: no switch is anybody's. */
    overdue=true;gOps.retired=gOps.lastSubmitted;
    CHECK(!gRecovery.watchdogTick(gEnv.now) && !gRecovery.pending());
}

/* An idle GPU: no pending interrupt, RBBM_STATUS idle, everything retired. */
static void quiet()
{
    gHw.at(A830PowerWinGpu,G(A8XX_RBBM_INT_0_STATUS))=0;
    gHw.at(A830PowerWinGpu,G(A8XX_RBBM_STATUS))=0;
    gOps.retired=gOps.lastSubmitted;
}

static void testIfpcFallbackMode()
{
    adreno830_profile_value=A830ProfileAnnibale;
    A830PowerOps ops=gPowerOps;
    ops.gmuStart=[](void *,const A830GmuStartArgs *args,uint16_t *step) {
        const IOReturn result=opGmuStart(nullptr,args,step);
        if(result==kIOReturnSuccess) {
            CHECK(args->negotiatedIfpc);
            *args->negotiatedIfpc=false;
            gOps.oobDepth=1;   /* ACTIVE retains the startup hold in annibale */
            gHw.at(A830PowerWinGmu,M(A8XX_GMUCX_RPMH_POWER_STATE))=A830_GMU_RPMH_POWER_STATE_ACTIVE;
            gHw.at(A830PowerWinGmu,M(A8XX_GMUCX_GFX_PWR_CLK_STATUS))=0;
        }
        return result;
    };
    ops.gmuForceOff=[](void *) {gOps.oobDepth=0;return opForceOff(nullptr);};
    for(const bool initiallyEnabled:{false,true}) {
        A830PowerConfig config;
        config.ifpc=initiallyEnabled;config.slumber=A830SlumberCxKeep;
        boot(A830RecoveryConfig{},config,gRecoveryOps,ops);
        quiet();
        if(initiallyEnabled) {
            gHw.at(A830PowerWinGmu,M(A8XX_GMUCX_RPMH_POWER_STATE))=A830_GMU_RPMH_POWER_STATE_IFPC;
            gHw.at(A830PowerWinGmu,M(A8XX_GMUCX_GFX_PWR_CLK_STATUS))=A8XX_GMUCX_GFX_PWR_CLK_STATUS_GX_OFF;
        } else gOps.oobDepth=1;
        CHECK(gPower.enterSlumber(A830SlumberCxKeep)==kIOReturnSuccess && gOps.oobDepth==0);
        CHECK(gPower.acquire()==kIOReturnSuccess && gOps.lastArgs.ifpc==initiallyEnabled && !gPower.ifpcActive() &&
              gPower.gmuEpoch()==2 && gOps.oobDepth==1);
        gPower.release();
        CHECK(gRecovery.recover(A830FaultHang,0)==kIOReturnSuccess && gPower.phase()==A830PowerActive &&
              !gOps.lastArgs.ifpc && !gPower.ifpcActive() && gPower.gmuEpoch()==3 && gOps.oobDepth==1);
        CHECK(gPower.acquire()==kIOReturnSuccess);
        gPower.release();
        CHECK(gOps.count("cpStart")==2 && gOps.count("secureResume")==2);
    }
    adreno830_profile_value=A830ProfileDesign;
    std::printf("PASS: P1 wake and recovery continue in ACTIVE after boot or wake negotiates IFPC off\n");
}

static void testSlumberInteraction()
{
    /* A wake failure goes to the recovery through the fault sink; CX is off, so the recovery powers it up, restores
     * the SMMU and re-seeds the CX timer before the GMU, and starts at the DCVS target. */
    A830PowerConfig full;full.slumber=A830SlumberFull;
    boot(A830RecoveryConfig{},full);
    quiet();
    CHECK(gPower.enterSlumber(A830SlumberFull)==kIOReturnSuccess && !gPower.cxOn() && gPower.cxLost());
    gPower.setTarget(1,2);
    gOps.fail["gmuStart"]=kIOReturnTimeout;
    CHECK(gPower.acquire()==A830ReturnNotResponding && gRecovery.pending() && gPower.phase()==A830PowerRecovering);
    /* The wake had powered CX up before the GMU failed: the recovery sees CX on and does the minimal path. */
    gOps.calls.clear();
    CHECK(gRecovery.runPending()==kIOReturnSuccess && gPower.phase()==A830PowerActive);
    CHECK(gOps.count("gmuForceOff")==1 && gOps.lastArgs.level==1 && gRecovery.snapshot().cause==A830FaultWake);
    CHECK(gOps.count("smmuRestore")==0 && gOps.count("cxTimerSeed")==0 && gOps.count("cxPowerOn")==0);   /* done by the wake */
    CHECK(gOps.lastArgs.cxLost);   /* but the GMU start after the collapse still reloads the whole firmware */
    CHECK(gStatus.lost.empty());
    CHECK(gPower.acquire()==kIOReturnSuccess);
    gPower.release();
    /* The failed off callback may already have stopped the clocks. Recovery must reopen CX before restoring it. */
    boot(A830RecoveryConfig{},full);
    quiet();
    gOps.fail["cxPowerOff"]=kIOReturnIOError;
    CHECK(gPower.enterSlumber(A830SlumberFull)==kIOReturnIOError && gRecovery.pending() && !gPower.cxOn() && gPower.cxLost());
    gOps.calls.clear();
    CHECK(gRecovery.runPending()==kIOReturnSuccess && !gRecovery.lost());
    CHECK(!gOps.count("gmuForceOff") && gOps.index("cxPowerOn")<gOps.index("smmuRestore") &&
          gOps.index("smmuRestore")<gOps.index("gmuStart"));

    /* CX power-up itself failed during the wake: the recovery powers up, restores SMMU and timer (CX was lost). */
    boot(A830RecoveryConfig{},full);
    quiet();
    CHECK(gPower.enterSlumber(A830SlumberFull)==kIOReturnSuccess);
    gOps.fail["cxPowerOn"]=kIOReturnTimeout;
    CHECK(gPower.acquire()==A830ReturnNotResponding && gRecovery.pending());
    gOps.calls.clear();
    CHECK(gRecovery.runPending()==kIOReturnSuccess);
    const size_t on=gOps.index("cxPowerOn"),smmu=gOps.index("smmuRestore"),timer=gOps.index("cxTimerSeed"),gmu=gOps.index("gmuStart");
    CHECK(on<smmu && smmu<timer && timer<gmu && gOps.count("gmuForceOff")==0 && gOps.lastArgs.cxLost);
    CHECK(gPower.cxOn() && !gPower.cxLost());
    /* A slumber entry failure (S6) also recovers. */
    boot(A830RecoveryConfig{},full);
    quiet();
    gHw.at(A830PowerWinGmu,M(A8XX_GMUAO_GPU_CX_BUSY_STATUS))=A830_GMU_CX_BUSY_KGSL;
    CHECK(gPower.enterSlumber(A830SlumberFull)==kIOReturnTimeout && gRecovery.pending());
    gHw.at(A830PowerWinGmu,M(A8XX_GMUAO_GPU_CX_BUSY_STATUS))=0;
    CHECK(gRecovery.runPending()==kIOReturnSuccess && gPower.phase()==A830PowerActive && gRecovery.snapshot().cause==A830FaultSlumber);
}

static void testDisplayWakeRecovery()
{
    A830PowerConfig screen;
    screen.screenSlumber=A830SlumberCxKeep;
    boot(A830RecoveryConfig{},screen);
    quiet();
    gPower.setScreenOff(true,gEnv.now);
    gPower.tick(gEnv.now);
    gEnv.now+=uint64_t(screen.screenIdleMs)*1000000;
    gPower.tick(gEnv.now);
    CHECK(gPower.phase()==A830PowerSlumber && gPower.screenSlept());

    gOps.fail["gmuStart"]=kIOReturnTimeout;
    gPower.setScreenOff(false,gEnv.now);
    gPower.tick(gEnv.now);
    CHECK(gPower.phase()==A830PowerRecovering && gPower.stats().screenBlocked && gRecovery.pending());
    CHECK(gRecovery.runPending()==kIOReturnSuccess && !gRecovery.lost());
    CHECK(gRecovery.snapshot().cause==A830FaultWake && gPower.phase()==A830PowerActive);
    CHECK(gOps.gates.back()==A830GateOpen && !gPower.screenSlept());
    CHECK(gPower.acquire()==kIOReturnSuccess);
    gPower.release();
}

/* The bring-up profile: A830Recovery runs the same steps in both (what the annibale profile changes lives in the
 * operations it calls: secureResume keeps OOB_GPU set, cxPowerOn writes the AHB timeouts again). After an annibale
 * restart that kept OOB_GPU, the next slumber releases it with its own reference; the design profile has nothing held. */
static void testProfiles()
{
    std::vector<std::string> seen[A830ProfileCount];
    std::vector<Access> writes[A830ProfileCount];
    for(const uint32_t profile:{uint32_t(A830ProfileDesign),uint32_t(A830ProfileAnnibale)}) {
        adreno830_profile_value=profile;
        boot();
        CHECK(gRecovery.recover(A830FaultHang,0x800000)==kIOReturnSuccess && gPower.phase()==A830PowerActive);
        for(const auto &c:gOps.calls)if(c!="readPipe")seen[profile].push_back(c);
        for(const auto &a:gHw.log)if(a.write)writes[profile].push_back(a);
        CHECK(gOps.count("oobClear")==0 && gOps.count("cxPowerOn")==0);
    }
    CHECK(seen[A830ProfileDesign]==seen[A830ProfileAnnibale] && seen[A830ProfileDesign].size()==10);
    CHECK(writes[A830ProfileDesign].size()==writes[A830ProfileAnnibale].size());
    for(size_t i=0;i<writes[A830ProfileDesign].size();++i) {
        const Access &d=writes[A830ProfileDesign][i],&a=writes[A830ProfileAnnibale][i];
        CHECK(d.window==a.window && d.offset==a.offset && d.value==a.value);
    }
    /* P1 after the restart: annibale drops the kept reference (two clears), design one. */
    for(const uint32_t profile:{uint32_t(A830ProfileDesign),uint32_t(A830ProfileAnnibale)}) {
        adreno830_profile_value=profile;
        A830PowerConfig full;full.slumber=A830SlumberFull;
        boot(A830RecoveryConfig{},full);
        CHECK(gRecovery.recover(A830FaultHang,0)==kIOReturnSuccess);
        gOps.oobDepth=profile==A830ProfileAnnibale?1:0;   /* what gmuStart set and secureResume kept (annibale) */
        quiet();
        gOps.calls.clear();
        CHECK(gPower.enterSlumber(A830SlumberFull)==kIOReturnSuccess && gOps.oobDepth==0 &&
              gOps.count("oobClear")==(profile==A830ProfileAnnibale?2u:1u));
    }
    adreno830_profile_value=A830ProfileDesign;
}

/* The loss persists until the full restart succeeds. A failed attempt restarts the 60-second delay. */
static void testRevive()
{
    boot();
    const unsigned recoveries0=gRecovery.stats().recoveries;
    gRecovery.declareLost(A830FaultWptrFence,0,kIOReturnTimeout);
    CHECK(gRecovery.lost() && gRecovery.stats().revives==0);
    CHECK(!gRecovery.reviveTick(gEnv.now));   // the delay gates: nothing before 60 s of loss
    CHECK(!gRecovery.reviveTick(gEnv.now+1));
    CHECK(!gRecovery.reviveTick(gEnv.now+A830Recovery::ReviveDelayNs-1));
    gEnv.now+=A830Recovery::ReviveDelayNs;
    CHECK(gRecovery.reviveTick(gEnv.now));
    CHECK(!gRecovery.lost() && gRecovery.stats().revives==1 && !gRecovery.pending());
    CHECK(gRecovery.stats().recoveries==recoveries0+1 && gRecovery.snapshot().cause==A830FaultWptrFence);
    CHECK(gOps.gates.back()==A830GateOpen && adreno830_recovery_gate()==A830GateOpen);
    /* a new fault whose restart fails loses the GPU again; the next attempt follows a delay later */
    gOps.fail["gmuStart"]=kIOReturnTimeout;
    gRecovery.report(A830FaultHang,0);
    CHECK(gRecovery.runPending()!=kIOReturnSuccess && gRecovery.lost());
    gOps.fail.erase("gmuStart");
    CHECK(!gRecovery.reviveTick(gEnv.now));
    gEnv.now+=A830Recovery::ReviveDelayNs;
    CHECK(gRecovery.reviveTick(gEnv.now) && gRecovery.stats().revives==2);
    CHECK(gRecovery.runPending()==kIOReturnSuccess && !gRecovery.lost());
    /* A failed timed attempt leaves the same loss open and waits a full window before trying again. */
    boot();
    gRecovery.declareLost(A830FaultWake,0,kIOReturnTimeout);
    gOps.fail["gmuStart"]=kIOReturnTimeout;
    gEnv.now+=A830Recovery::ReviveDelayNs;
    CHECK(gRecovery.reviveTick(gEnv.now) && gRecovery.lost());
    CHECK(gRecovery.stats().revives==1 && gRecovery.lostEvents()==1 && gRecovery.recoveries()==0);
    gOps.fail.erase("gmuStart");
    CHECK(!gRecovery.reviveTick(gEnv.now+A830Recovery::ReviveDelayNs-1));
    gEnv.now+=A830Recovery::ReviveDelayNs;
    CHECK(gRecovery.reviveTick(gEnv.now) && !gRecovery.lost() && gRecovery.lostEvents()==1);
    /* the M7-M9 line (enabled=false) never revives: its loss is final by design (a fresh init's counters start at 0) */
    A830RecoveryConfig off;off.enabled=false;
    boot(off);
    gRecovery.declareLost(A830FaultGmu,0,kIOReturnTimeout);
    gEnv.now+=2*A830Recovery::ReviveDelayNs;
    CHECK(gRecovery.lost() && !gRecovery.reviveTick(gEnv.now) && gRecovery.stats().revives==0);
}

static void testClientExitRevive()
{
    const A830RecoveryConfig config;
    A830RecoveryOps ops=gRecoveryOps;
    bool cancelled=false;
    ops.context=&cancelled;
    ops.cancelledJobs=[](void *context) {return *static_cast<bool *>(context);};
    boot(config,A830PowerConfig{},ops);
    CHECK(gRecovery.recoverClientExit()==kIOReturnSuccess && gOps.count("gmuForceOff")==0);
    cancelled=true;
    CHECK(gRecovery.recoverClientExit()==kIOReturnSuccess && !gRecovery.lost());
    CHECK(gOps.gates==std::vector<uint8_t>({A830GateRecovering,A830GateOpen}) && gRecovery.stats().revives==0);

    boot(config,A830PowerConfig{},ops);
    gRecovery.declareLost(A830FaultGmu,0,kIOReturnIOError);
    CHECK(gRecovery.lost());
    CHECK(NativeAdrenoOpenRefusal(gRecovery.lost(),0,0)==NativeAdrenoReturnNotResponding);
    CHECK(adreno830_recovery_client_exit()==kIOReturnSuccess && !gRecovery.lost());
    CHECK(gRecovery.stats().revives==1 && gRecovery.stats().recoveries==1 && gOps.count("gmuForceOff")==1);
    CHECK(gOps.gates.back()==A830GateOpen && gPower.phase()==A830PowerActive);
    CHECK(gRecovery.stats().lastCause==A830FaultClientExit && NativeAdrenoOpenRefusal(gRecovery.lost(),0,0)==kIOReturnSuccess);

    boot();
    gRecovery.declareLost(A830FaultWake,0,kIOReturnTimeout);
    gOps.fail["gmuStart"]=kIOReturnTimeout;
    CHECK(gRecovery.recoverClientExit()==kIOReturnTimeout && gRecovery.lost());
    CHECK(gRecovery.recoverClientExit()==A830ReturnNotResponding && gRecovery.stats().revives==1);
    CHECK(NativeAdrenoOpenRefusal(gRecovery.lost(),0,0)==NativeAdrenoReturnNotResponding);
    gEnv.now+=A830Recovery::ReviveDelayNs;
    CHECK(gRecovery.reviveTick(gEnv.now) && !gRecovery.lost() && gRecovery.stats().revives==2);
}

int main()
{
    /* The design profile for the cases written for it; testProfiles compares the annibale one (the boot default). */
    adreno830_profile_value=A830ProfileDesign;
    testInit();
    testMinimalRecovery();
    testGxOff();
    testIfpcDuringRecovery();
    testIfpcFallbackMode();
    testNoBudget();
    testCauseMatrix();
    testCauseNames();
    testFailedRecovery();
    testColdRecovery();
    testReports();
    testRevive();
    testClientExitRevive();
    testWatchdog();
    testWatchdogShader();
    testWatchdogSwitch();
    testSlumberInteraction();
    testDisplayWakeRecovery();
    testProfiles();
    std::printf("PASS: A830 recovery: gate, mask, snapshot, GBIF halt GX/client/arbiter, forceOff, plan, S4-S7 "
                "without timer re-seed or SMMU while CX stayed up, irq restore; no number of faults loses the GPU, a failed "
                "restart does; successful client-exit or 60 s restart permits opens again (disabled never retries); "
                "reports coalesce; the watchdog waits for shaders, not for a CP that stands or a switch that is overdue; slumber/wake faults recover; the same restart in the "
                "annibale and design profiles, the annibale slumber after it releasing the kept OOB_GPU (%u checks)\n",gChecks);
    return 0;
}
