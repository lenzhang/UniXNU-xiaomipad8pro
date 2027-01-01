/* SPDX-License-Identifier: MIT */
/* The A830 orchestrator (ARCHITECTURE 3.4, IMPLEMENTATION_PLAN 2.1 test_start): S0..S10 over link-level doubles of every
 * module the stages call (the modules have their own host tests), with the real Adreno830Status, NativeAdrenoFirmware and
 * NativeAdrenoSha256. Checked: the stage order and the module calls of each stage; pagani-gpu-stop at every stage; one
 * injected failure per module call of every stage fails that stage once with the module's step and reason, nothing is
 * retried (except the S5 cold boot: at most 3 attempts, a forced power-off between them, none after a host-resource request
 * or the GX check), nothing is published, and a failure after S3 puts the claimed streams back to FAULT; residual sGFSR/FSR
 * and CP pointer values decide nothing; the CX timer is seeded once, first in S4, and never by a recovery restart; S8 runs
 * V9b/V9c by default and stops with reason 18 on unrecovered timeout; S9 never leaves half a service; S10 with
 * pagani-gpu-dcvs=0 fixes pagani-gpu-perf; the power/recovery operations re-run the stage bodies. Plus the S0 board checks
 * and the boot-argument parser. The bring-up profile: the design-era cases above run pagani-gpu-profile=0; the annibale
 * profile (the boot default) gets its own full run, stops, failure matrix and power hooks: the profile set in S0 before the
 * vote tables (p1 on row 0), the checked S1 AHB timeouts (again after a CX power-up), the 160 MHz first vote, OOB_GPU never
 * cleared, S8 without 332 on polled fences, the polled retire, the S4 DDR read-back failure, and the S0 refusal of pagani-gpu-profile=2. Those counts print on a line of their own.
 * host-test: Adreno830Start.cpp Adreno830Status.cpp NativeAdrenoFirmware.cpp NativeAdrenoSha256.cpp */
/* The doubles define every out-of-line member of some module classes, so clang sees whole classes here and would flag the
 * private fields only the real implementations use. */
#pragma clang diagnostic ignored "-Wunused-private-field"
#include <mach/boolean.h>   /* the PE_parse_boot_argn double's boolean_t (Adreno830Start.cpp declares it) */
#include "XnuMemoryFixture.h"
#include "Adreno830Start.h"
#include "Adreno830Status.h"
#include "A830Regs.h"
#include "A830Votes.h"
#include "A830Smmu.h"
#include "A830GmuFirmware.h"
#include "A830Gmu.h"
#include "A830Hfi.h"
#include "A830Cp.h"
#include "A830Zap.h"
#include "A830Irq.h"
#include "A830Fence.h"
#include "A830SelfTest.h"
#include "A830PowerState.h"
#include "A830Recovery.h"
#include "A830Dcvs.h"
#include "A830QualificationTop.h"
#include "../../../include/PianoGpuAndroidPreset.h"
#ifdef ADRENO830_MACOS
#include "A830Idle.h"   /* UniXNU-piano */
#include "A830Suspend.h"
#endif
#include "NativeAdrenoABI.h"
#include "NativeAdrenoGmuContext.h"
#include "NativeAdrenoGmuMemory.h"
#include "NativeAdrenoGpuContext.h"
#include "NativeAdrenoPublish.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoStatus.h"
#include "NativeAdrenoSubmit.h"
#include "NativeAdrenoTimer.h"
#include "A830Clock.h"
#include "NativeAdrenoSha256.h"
#include "Sm8750AossQmp.h"
#include "Sm8750Tsens.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

#define CHECK(x) do {if(!(x)){std::fprintf(stderr,"line %d: %s\n  status: %s\n",__LINE__,#x,adreno830_status.rows[0]);\
    std::exit(1);}}while(0)

/* ---- The script every double follows ------------------------------------------------------------------------------ */
struct Injected {IOReturn result;uint16_t step,reason;uint32_t times;};   /* times 0: every call */
uint64_t a830AbsToNs(uint64_t abs) {return abs;}
uint64_t a830NsToAbs(uint64_t ns) {return ns;}
/* This file's mach time: nanoseconds, a microsecond on at each look. */
uint64_t a830Now() {static uint64_t now=1000000000;return now+=1000;}
static std::vector<std::string> trace;               /* every module call, in order */
static std::map<std::string,unsigned> counts;
static std::map<std::string,Injected> faults;
static uint64_t sgfsrResidue,fsrResidue;              /* survey residue that must decide nothing */
static A830SelfTestEnv lastEnv;
static A830DcvsConfig lastDcvs;
static A830DcvsOps lastDcvsOps;
static A830PowerOps powerOps;
static A830PowerConfig powerConfig;                   /* what bindPower handed A830PowerState::init (the screen rule) */
static A830RecoveryOps recoveryOps;
static A830GmuHooks gmuHooks;
static uint32_t gmuIdleLevel,gmuFenceRange;
static bool powerStarted;
static uint8_t recoveredCause;
/* What the doubles saw of the bring-up profile: the profile when S0 built the vote tables, the first vote (HFI M9) and the
 * level the power state machine started at. */
static uint32_t profileAtVotes=0xff;
static uint32_t speedBin=0xbe;
static uint8_t startLevel,startBus,powerLevel,powerBus;
static bool loadMismatch;
/* The wiring of the annibale open items: the CP health hooks S6 installs, what a late HFI drain finds (per drain), whether a
 * failed HFI start drains itself, the GMU's cold-boot facts of the S5 page and a fatal bit taken after a boot. */
static A830CpHealth cpHealth;
static A830HfiStats lateFound;
static bool lateOnStart,gmuFatalAfterBoot;
static uint32_t bootGeneral11,bootRsc=0x00010000,bootTcm=139;
static unsigned sgfsrStores;

static IOReturn hit(const char *name,uint16_t *step=nullptr,uint16_t *reason=nullptr)
{
    trace.emplace_back(name);
    const unsigned n=++counts[name];
    auto at=faults.find(name);
    if(at==faults.end() || (at->second.times && n>at->second.times))return kIOReturnSuccess;
    if(step)*step=at->second.step;
    if(reason)*reason=at->second.reason;
    return at->second.result;
}
static unsigned called(const char *name) {auto at=counts.find(name);return at==counts.end()?0:at->second;}
/* Register traffic for tests/test_a830trace.cpp, which builds this file with main renamed: when a hook is set, the double
 * of that module call first makes its accesses through the table the orchestrator handed it (a working GMU io over the
 * windows, the DRV-2 and power io, the SMMU io, the SCM). Null here: test_start checks module calls and touches no register
 * through them. */
struct IoScript {
    void (*qmp)(Sm8750AossQmp *qmp,int val);                                  /* Sm8750AossQmpSendAcdState */
    void (*rails)(const Sm8750RpmhIo *drv2);                                  /* Sm8750RpmhHostRails */
    void (*cn0)(const Sm8750RpmhIo *drv2);                                    /* Sm8750RpmhHostCn0 */
    void (*ddr)(const Sm8750RpmhIo *drv2,uint32_t kbps);                      /* Sm8750RpmhHostDdr */
    void (*power)(const Sm8750GpuPowerIo *io,Sm8750GpuPowerTrace *trace,bool on);   /* Sm8750GpuPowerOn/Off */
    void (*scm)(Sm8750Scm *scm,uint32_t function,uint64_t argument);          /* the SCM entry points of S2 and the aperture */
    void (*smmu)(const ArmSmmu4KIo *io,const char *call,unsigned bank);       /* the A830Smmu and context doubles of S3 */
    void (*ahb)(A830CxMisc &cx);                                              /* a830CxAhbTimeout */
    void (*seed)(A830CxMisc &cx);                                             /* a830CxTimerSeed (not yet seeded) */
    void (*gmuBind)(A830GmuMmio *mmio,A830GmuIo *io);                         /* A830GmuBindMmio: a working io */
};
static IoScript ioScript;
static const ArmSmmu4KIo *smmuIoSeen;   /* the io A830Smmu::init got, for the context doubles */
static long position(const char *name,size_t from=0)
{
    for(size_t i=from;i<trace.size();++i)if(trace[i]==name)return long(i);
    return -1;
}

/* ---- Host kernel services --------------------------------------------------------------------------------------- */
static uint64_t clockUs;
static std::map<uint64_t,std::vector<uint8_t>> windows;
static uint64_t hostNow() {clockUs+=100;return clockUs;}
extern "C" void adreno830_shutdown_watchdogs(void);
extern "C" bool piano_log_verbose(void) {return false;}
extern "C" void piano_gpu_archive_status(const char *) {}
static bool stopQualOnSleep;
static void (*lastThreadFn)(void *);
static void hostDelay(uint32_t us)
{
    clockUs+=us;
    if(stopQualOnSleep && us>=100000)adreno830_shutdown_watchdogs();
}
static volatile void *hostMap(uint64_t phys,uint64_t bytes,uint32_t)
{
    auto &memory=windows[phys];
    if(memory.size()<bytes)memory.assign(size_t(bytes),0);
    return memory.data();
}
static void hostUnmap(volatile void *,uint64_t) {}
static int hostSmc(void *,uint64_t regs[8]) {regs[0]=0;return 0;}
static int mutexes;
#ifdef ADRENO830_MACOS
static bool checkHostVotesLock, hostVotesLocked;
static int hostVotesMutex;
static unsigned checkedMutexAllocs;
#endif
static void *hostMutex()
{
#ifdef ADRENO830_MACOS
    if(checkHostVotesLock && !checkedMutexAllocs++) {
        CHECK(adreno830_pcie_ddr_floor(9000000)==kIOReturnNotReady);
        return &hostVotesMutex;
    }
#endif
    return &mutexes;
}
static void hostLock(void *mutex)
{
#ifdef ADRENO830_MACOS
    if(mutex==&hostVotesMutex) {CHECK(!hostVotesLocked);hostVotesLocked=true;}
#else
    (void)mutex;
#endif
}
static void hostUnlock(void *mutex)
{
#ifdef ADRENO830_MACOS
    if(mutex==&hostVotesMutex) {CHECK(hostVotesLocked);hostVotesLocked=false;}
#else
    (void)mutex;
#endif
}
static void hostWait(const void *,uint32_t us) {clockUs+=us;}
static unsigned hostWakes;
static void hostWake(const void *) {++hostWakes;}
static void hostWaitUntil(const void *,bool (*ready)(void *),void *argument,uint64_t deadline)
{
    if(!ready(argument) && deadline>clockUs)clockUs=deadline;
}
static IOReturn hostThread(void (*fn)(void *),void *) {lastThreadFn=fn;return kIOReturnSuccess;}
/* Thread calls: each allocation is a record of its own and never runs by itself; the one entered last is kept for a test to run. */
struct HostCall {void (*function)(void *);void *argument;};
static std::deque<HostCall> hostCalls;
static HostCall *hostEntered;
static void *hostCall(void (*function)(void *),void *argument) {hostCalls.push_back({function,argument});return &hostCalls.back();}
static void hostEnter(void *call) {hostEntered=static_cast<HostCall *>(call);}
static IOReturn hostAttach(uint32_t intid,bool edge,void (*)(void *),void *,uint32_t *readback,uint64_t *router)
{
    if(intid==710 || intid==712) {
        CHECK(!edge);
        hit(intid==710?"smmu-attach-710":"smmu-attach-712");
    }
    if(readback)*readback=edge?A830IrqReadbackEdge:A830IrqReadbackLevel;
    if(router)*router=0;
    return kIOReturnSuccess;
}
static IOReturn hostDisable(uint32_t) {return kIOReturnSuccess;}
static uint64_t hostCount(uint32_t) {return 0;}
static uint64_t hostCounter() {return clockUs*192/10;}
static uintptr_t hostIrqOff() {return 0;}
static void hostIrqOn(uintptr_t) {}
static IOReturn metalPrepare(Adreno830MetalReport *report)
{
    *report={};report->step=4;report->parent_bytes=136;report->instance_bytes=136;
    const IOReturn r=hit("metal_prepare");
    if(r)report->step=1;
    return r;
}
static IOReturn metalCommit(Adreno830MetalReport *report)
{
    const IOReturn r=hit("metal_commit");
    if(!r)report->step=5;
    return r;
}
static void metalDiscard() {hit("metal_discard");}
static const Adreno830Os hostOs={hostNow,hostDelay,hostDelay,hostMap,hostUnmap,hostSmc,hostMutex,hostLock,hostUnlock,hostWait,
    hostWake,hostWaitUntil,hostThread,hostCall,hostEnter,hostAttach,hostDisable,hostDisable,hostCount,hostCounter,hostIrqOff,hostIrqOn,
    metalPrepare,metalCommit,metalDiscard};
/* The device repository's board check (scripts/test-gpu-inputs.py) builds this file with main renamed and runs the real board
 * glue through these doubles. */
const Adreno830Os *test_start_host_os(void);
const Adreno830Os *test_start_host_os(void) {return &hostOs;}

/* ---- Overlay hooks (BootProgress and the publish shell) ------------------------------------------------------------ */
static std::vector<std::vector<std::string>> overlay;
static std::vector<std::string> history;
extern "C" void boot_progress_gpu_rows(const char (*rows)[Adreno830StatusRowBytes],unsigned count)
{
    std::vector<std::string> copy;
    for(unsigned i=0;i<count;++i)copy.emplace_back(rows[i]);
    overlay.push_back(copy);
}
extern "C" void boot_progress_display_status(const char *detail,uint64_t) {history.emplace_back(detail);}
extern "C" void native_adreno_publish_status(const Adreno830Status *) {}
extern "C" unsigned native_adreno_report_rows(char (*)[Adreno830StatusRowBytes]) {return 0;}
/* kMetalPrepare's VM path parses piano-gpu-gl (the CGL publication's A/B switch, the board's bootArg default 1); the host
 * double answers absent, so the IOGLBundleName/IOGLESBundleName pair is published, the boot default. */
static uint32_t ddrMax;   /* piano-ddr-max, 0: absent */
extern "C" boolean_t PE_parse_boot_argn(const char *name,void *value,int size)
{
    if(!ddrMax || std::strcmp(name,"piano-ddr-max"))return false;
    CHECK(size==int(sizeof ddrMax));
    std::memcpy(value,&ddrMax,sizeof ddrMax);
    return true;
}

/* ---- Platform layer doubles (C) --------------------------------------------------------------------------------- */
extern "C" {
int Sm8750CmdDbCopy(const Sm8750RpmhIo *,Sm8750CmdDb *out)
{
    if(IOReturn r=hit("Sm8750CmdDbCopy"))return int(r)>0?-5:int(r);
    out->bytes=Sm8750CmdDbBytes;
    return Sm8750RpmhOk;
}
int Sm8750RpmhResourcesParse(const Sm8750CmdDb *,Sm8750RpmhResources *out)
{
    *out={};
    if(hit("Sm8750RpmhResourcesParse")) {out->failed=Sm8750RpmhResAcv;return Sm8750RpmhNotFound;}
    out->gfx.present=out->mx.present=out->cx.present=1;out->gfx.count=16;out->mx.count=out->cx.count=15;
    const uint16_t vlvls[15]={0,0x10,0x30,0x40,0x80,0xc0,0x100,0x140,0x150,0x180,0x1a0,0x1c0,0x1d0,0x1e0,0x1f0};
    for(unsigned i=0;i<15;++i)out->mx.vlvl[i]=out->cx.vlvl[i]=vlvls[i];
    out->sh0.present=out->mc0.present=out->acv.present=out->cn0.present=1;
    out->mc0.addr=0x50000;out->mc0.unit=4800000;out->mc0.width=16;
    return Sm8750RpmhOk;
}
#ifdef ADRENO830_MACOS
void Sm8750RpmhDdrLeaveOut(uint32_t addr,uint32_t unit,uint16_t width,uint32_t *skip_mhz,uint32_t *max_mhz)
{
    CHECK(addr==0x50000 && unit==4800000 && width==16 && !*skip_mhz && *max_mhz==ddrMax);
    hit("Sm8750RpmhDdrLeaveOut");
}
#endif
Sm8750SocInfoStatus Sm8750SocInfoRead(const Sm8750SocInfoIo *,Sm8750SocInfo *info)
{
    *info={};
    if(hit("Sm8750SocInfoRead")) {info->last_offset=0x1ff000;return Sm8750SocInfoNoTable;}
    info->id=counts["soc639"]?639:618;info->fmt=0x10013;info->feature_code=0;info->soc_code=0;
    return Sm8750SocInfoOk;
}
Sm8750SocInfoStatus Sm8750SpeedBinRead(const Sm8750SocInfoIo *,uint32_t,unsigned,unsigned,uint32_t *bin)
{
    if(hit("Sm8750SpeedBinRead"))return Sm8750SocInfoIoError;
    *bin=speedBin;
    return Sm8750SocInfoOk;
}
Sm8750SocInfoStatus Sm8750GpuLevelsSelect(const Sm8750GpuBin *bins,unsigned count,uint32_t speed_bin,uint32_t,int fused,
                                          Sm8750GpuLevelTable *out)
{
    *out={};
    if(hit("Sm8750GpuLevelsSelect"))return Sm8750SocInfoArgument;
    CHECK(count==6 && bins[0].count==11);
    const unsigned bin=fused && speed_bin==0xe8?2:0;
    out->count=bins[bin].count;out->initial=bin==2?0:1;out->bin=speed_bin==0xbe?0:bin==2?2:-1;out->fused=uint8_t(fused);
    for(unsigned i=0;i<out->count;++i)out->levels[i]=bins[bin].levels[i];
    return Sm8750SocInfoOk;
}
void Sm8750RpmhHostInit(Sm8750RpmhHost *host,const Sm8750RpmhIo *drv2,const Sm8750RpmhResources *res)
{
#ifdef ADRENO830_MACOS
    if(checkHostVotesLock)CHECK(hostVotesLocked);
#endif
    *host={};host->drv2=drv2;host->res=res;
    hit("Sm8750RpmhHostInit");
}
int Sm8750RpmhHostRails(Sm8750RpmhHost *host,int highest)
{
    if(ioScript.rails)ioScript.rails(host->drv2);
    if(hit("Sm8750RpmhHostRails"))return Sm8750RpmhTimeout;
    host->held|=Sm8750RpmhHeldRails;host->last.tcs=0;host->last.status=1;host->last.command[0]=host->last.command[1]=0x10100;
    host->mx_hlvl=host->cx_hlvl=highest?14:3;
    counts[highest?"rails-top":"rails-lowsvs"]++;
    return Sm8750RpmhOk;
}
/* As the real one: nothing sent when the state is held already. */
int Sm8750RpmhHostGx(Sm8750RpmhHost *host,int on)
{
    if(host->gx_on==uint32_t(on))return Sm8750RpmhOk;
    if(hit(on?"Sm8750RpmhHostGx(on)":"Sm8750RpmhHostGx(off)"))return Sm8750RpmhTimeout;
    host->gx_on=uint32_t(on);host->gfx_hlvl=host->gmxc_hlvl=on?1:0;
    return Sm8750RpmhOk;
}
int Sm8750RpmhHostCn0(Sm8750RpmhHost *host)
{
    if(ioScript.cn0)ioScript.cn0(host->drv2);
    if(hit("Sm8750RpmhHostCn0"))return Sm8750RpmhTimeout;
    host->held|=Sm8750RpmhHeldCn0;
    return Sm8750RpmhOk;
}
#ifdef ADRENO830_MACOS
int Sm8750RpmhHostRailsIdle(Sm8750RpmhHost *host,uint32_t vlvl)
{
    if(checkHostVotesLock)CHECK(hostVotesLocked);
    if(hit("Sm8750RpmhHostRailsIdle"))return Sm8750RpmhTimeout;
    if(vlvl) {
        counts["rails-idle"]++;
        while(host->mx_hlvl && host->res->mx.vlvl[host->mx_hlvl-1]>=vlvl)--host->mx_hlvl;
        while(host->cx_hlvl && host->res->cx.vlvl[host->cx_hlvl-1]>=vlvl)--host->cx_hlvl;
    }
    return Sm8750RpmhOk;
}
int Sm8750RpmhHostCxProxy(Sm8750RpmhHost *,int) {return Sm8750RpmhOk;}
/* UniXNU-piano (A830Suspend.h): the suspend's rails, recorded as {mx, cx}. */
static std::vector<std::pair<uint32_t,uint32_t>> railSets;
int Sm8750RpmhHostRailsSet(Sm8750RpmhHost *host,uint32_t mx_hlvl,uint32_t cx_hlvl)
{
    if(hit("Sm8750RpmhHostRailsSet"))return Sm8750RpmhTimeout;
    if(!(host->held&Sm8750RpmhHeldRails) || (host->mx_hlvl==mx_hlvl && host->cx_hlvl==cx_hlvl))return Sm8750RpmhOk;
    railSets.emplace_back(mx_hlvl,cx_hlvl);host->mx_hlvl=mx_hlvl;host->cx_hlvl=cx_hlvl;
    return Sm8750RpmhOk;
}
}
/* UniXNU-piano: the board's idle hooks (A830Idle.h): what the case sets, mode 0 (the weak defaults' answer) unless a case says. */
static A830IdleConfig testIdle;
static std::vector<A830IdleEvent> idleEvents;
extern "C" void adreno830_board_idle(A830IdleConfig *config) {*config=testIdle;}
extern "C" void adreno830_board_idle_event(const A830IdleEvent *event) {idleEvents.push_back(*event);}
/* gpu-votes-follow: the CPU input (PianoThermal through the board on the tablet) and how often the orchestrator asked */
static uint32_t testCpuMhz;
static bool testCpuIcc;
static unsigned cpuAsks;
extern "C" uint32_t adreno830_board_cpu_mhz(bool *icc) {++cpuAsks;*icc=testCpuIcc;return testCpuMhz;}
/* UniXNU-piano (piano-dark-idle bit 1, A830Idle.h): the board's slot as the case sets it: the op and the scan-out rate the next look reads,
 * whether the slot's EnterEnd succeeds, the steps and reports seen; the scan-out's floor: level 1 at 10 Hz, the lit level 5 above. */
static uint8_t darkOp;
static uint32_t darkHz;
static bool darkEndOk=true;
static std::vector<uint8_t> darkSteps;
static std::vector<A830DarkReport> darkReports;
extern "C" uint8_t adreno830_board_dark_op(uint32_t *scanoutHz)
{
    if(scanoutHz)*scanoutHz=darkHz;
    const uint8_t op=darkOp;
    darkOp=A830DarkNone;   /* one transition per op, as the slot's phase does */
    return op;
}
extern "C" bool adreno830_board_dark_step(uint8_t step) {darkSteps.push_back(step);return step!=A830DarkEnterEnd || darkEndOk;}
static bool testDisplayDdr;
extern "C" Sm8750RpmhBandwidth adreno830_board_display_ddr(uint32_t hz)
{
    if(!hz || !testDisplayDdr)return {};
    return {hz==60?1640448u:3280896u,4257792u};
}
extern "C" void adreno830_board_dark_report(const A830DarkReport *r) {darkReports.push_back(*r);}
extern "C" {
#endif
static std::vector<uint32_t> ddrVotes;
#ifdef ADRENO830_MACOS
static uint32_t ddrFailKbps;   /* UniXNU-piano: a vote of exactly this rate fails (the S10 floor drop of piano-gpu-idle=2) */
#endif
/* The host model follows the driver's requested/applied vote contract. test_sm8750_rpmh covers the real send. */
static int test_host_ddr(Sm8750RpmhHost *host)
{
    const Sm8750RpmhBandwidth need=Sm8750RpmhBandwidthJoin({host->gpu_avg_kbps,host->ddr_want_kbps},
                                                           Sm8750RpmhBandwidthJoin(host->display_ddr,host->clients_ddr));
    if(!host->ddr_retry && (host->held&Sm8750RpmhHeldDdr) && host->ddr_avg_kbps==need.avg_kbps && host->ddr_kbps==need.peak_kbps)
        return Sm8750RpmhOk;
    if(ioScript.ddr)ioScript.ddr(host->drv2,need.peak_kbps);
    ++host->sent;
    bool failed=hit("Sm8750RpmhHostDdr")!=0;
#ifdef ADRENO830_MACOS
    failed=failed || (ddrFailKbps && need.peak_kbps==ddrFailKbps);
#endif
    host->ddr_retry=failed;
    if(failed)return Sm8750RpmhTimeout;
    host->ddr_avg_kbps=need.avg_kbps;host->ddr_kbps=need.peak_kbps;host->held|=Sm8750RpmhHeldDdr;
    ddrVotes.push_back(need.peak_kbps);
    return Sm8750RpmhOk;
}
int Sm8750RpmhHostDdr(Sm8750RpmhHost *host,uint32_t kbps)
{
    host->ddr_want_kbps=kbps;
    return test_host_ddr(host);
}
#ifdef ADRENO830_MACOS
/* The host model follows the driver's requested/applied vote contract. test_sm8750_rpmh covers the real send. */
int Sm8750RpmhHostDisplayDdr(Sm8750RpmhHost *host,Sm8750RpmhBandwidth display)
{
    if(checkHostVotesLock)CHECK(hostVotesLocked);
    host->display_ddr=display;
    return (host->held&Sm8750RpmhHeldDdr)?test_host_ddr(host):Sm8750RpmhOk;
}
#endif
int Sm8750RpmhHostClientsDdr(Sm8750RpmhHost *host,Sm8750RpmhBandwidth clients)
{
#ifdef ADRENO830_MACOS
    if(checkHostVotesLock)CHECK(hostVotesLocked);
#endif
    host->clients_ddr=clients;
    return (host->held&Sm8750RpmhHeldDdr)?test_host_ddr(host):Sm8750RpmhOk;
}
Sm8750GpuPowerStatus Sm8750GpuPowerOn(const Sm8750GpuPowerIo *io,Sm8750GpuPowerTrace *trace)
{
    if(ioScript.power)ioScript.power(io,trace,true);
    if(hit("Sm8750GpuPowerOn")) {
        trace->step=Sm8750GpuStepPll0;trace->block=Sm8750GpuGpuCc;trace->offset=0;trace->value=0x2;
        return Sm8750GpuPowerTimeout;
    }
    trace->step=Sm8750GpuStepDone;trace->block=Sm8750GpuGpuCc;trace->offset=0x93e8;trace->value=0x80000000;
    return Sm8750GpuPowerOk;
}
Sm8750GpuPowerStatus Sm8750GpuPowerOff(const Sm8750GpuPowerIo *io,Sm8750GpuPowerTrace *trace)
{
    if(ioScript.power)ioScript.power(io,trace,false);
    trace->warnings=0;
    return hit("Sm8750GpuPowerOff")?Sm8750GpuPowerIoError:Sm8750GpuPowerOk;
}
/* GPU_CC's kept words as the hardware has them (Sm8750GpuPowerReadKept); test_sm8750_power and test_a830coldwake test the real one. */
static uint32_t gpuCcKept[Sm8750GpuKeptWords]={0x440034,0x1555,0x19660387,0x98060a0,0xb416cb20,2,0x228800};
Sm8750GpuPowerStatus Sm8750GpuPowerReadKept(const Sm8750GpuPowerIo *,uint32_t words[Sm8750GpuKeptWords])
{
    std::memcpy(words,gpuCcKept,sizeof gpuCcKept);
    return Sm8750GpuPowerOk;
}
Sm8750GpuPowerStatus Sm8750GpuPowerReadGdsc(const Sm8750GpuPowerIo *,uint32_t words[Sm8750GpuGdscWords])
{
    for(unsigned i=0;i<Sm8750GpuGdscWords;++i)words[i]=0x9080+i;
    return Sm8750GpuPowerOk;
}
Sm8750GpuPowerStatus Sm8750GpuPowerReadDiag(const Sm8750GpuPowerIo *,Sm8750GpuPowerDiag *diag) {*diag={};return Sm8750GpuPowerOk;}
void Sm8750ScmInit(Sm8750Scm *scm,const Sm8750ScmOps *ops) {*scm={};scm->ops=ops;hit("Sm8750ScmInit");}
void Sm8750ScmSetIrqAttached(Sm8750Scm *scm,int attached) {scm->irq_attached=uint32_t(attached);}
Sm8750ScmStatus Sm8750ScmWaitqInfo(Sm8750Scm *scm,uint32_t *queues,uint32_t *intid,Sm8750SmcResult *)
{
    if(ioScript.scm)ioScript.scm(scm,SM8750_SCM_WAITQ_GET_INFO,0);
    *queues=2;*intid=994;
    return hit("Sm8750ScmWaitqInfo")?Sm8750ScmError:Sm8750ScmOk;
}
Sm8750ScmStatus Sm8750ScmProbeGpu(Sm8750Scm *scm,uint32_t *mask)
{
    if(ioScript.scm)
        for(const uint32_t function:{SM8750_SCM_GPU_INIT_REGS,SM8750_SCM_CP_SMMU_APERTURE,SM8750_SCM_PAS_IS_SUPPORTED})
            ioScript.scm(scm,SM8750_SCM_IS_CALL_AVAIL,function);
    hit("Sm8750ScmProbeGpu");
    *mask=scm->available=7|Sm8750ScmProbed;
    return Sm8750ScmOk;
}
Sm8750ScmStatus Sm8750ScmGpuInitRegs(Sm8750Scm *scm,uint32_t gpu_req,Sm8750SmcResult *out)
{
    CHECK(gpu_req==0x9);
    if(ioScript.scm)ioScript.scm(scm,SM8750_SCM_GPU_INIT_REGS,gpu_req);
    *out={};out->calls=1;
    if(hit("Sm8750ScmGpuInitRegs")) {out->x0=-1;return Sm8750ScmError;}
    return Sm8750ScmOk;
}
Sm8750ScmStatus Sm8750ScmSetGpuSmmuAperture(Sm8750Scm *scm,uint32_t bank,Sm8750SmcResult *out)
{
    if(ioScript.scm)ioScript.scm(scm,SM8750_SCM_CP_SMMU_APERTURE,bank);
    *out={};
    return hit("Sm8750ScmSetGpuSmmuAperture")?Sm8750ScmError:Sm8750ScmOk;
}
void Sm8750ScmWaitqIrq(void *) {}
void Sm8750AossQmpInit(Sm8750AossQmp *qmp,const Sm8750AossQmpIo *msgram,uint32_t bytes,const Sm8750AossQmpIo *ipcc)
{
    *qmp={};qmp->msgram=msgram;qmp->ipcc=ipcc;qmp->msgram_bytes=bytes;
}
int Sm8750AossQmpSendAcdState(Sm8750AossQmp *qmp,int val)
{
    if(ioScript.qmp)ioScript.qmp(qmp,val);
    counts[val?"qmp-acd-on":"qmp-acd-off"]++;
    return hit("Sm8750AossQmpSendAcdState")?Sm8750AossQmpTimeout:Sm8750AossQmpOk;
}
unsigned Sm8750AossQmpStatusCode(int rc) {return rc==0?1:rc==Sm8750AossQmpTimeout?2:3;}
}

/* ---- Driver module doubles (C++) -------------------------------------------------------------------------------- */
unsigned A830Votes::boardBins(const Adreno830Board &board,Sm8750GpuBin bins[Adreno830BinCount])
{
    hit("A830Votes::boardBins");
    for(unsigned i=0;i<Adreno830BinCount;++i) {
        bins[i]={};bins[i].count=board.level_count[i];bins[i].levels=reinterpret_cast<const Sm8750GpuLevel *>(board.levels[i]);
    }
    return Adreno830BinCount;
}
IOReturn A830Votes::build(const Sm8750RpmhResources &,const Adreno830Board &,const Sm8750GpuLevelTable &levels,uint32_t options,
                          A830VoteTables *out)
{
    *out={};
    profileAtVotes=adreno830_profile();   /* S0 sets the profile before any module may read it */
    if(IOReturn r=hit("A830Votes::build")) {out->error_step=A830VotesStepGx;out->error_value=3;out->error_resource=0x34;return r;}
    out->levels=levels.count;out->initial=uint8_t(levels.initial+1);out->options=options;out->ddr_levels=12;
    out->gx_count=levels.count+1;out->cx_count=3;out->perf_dwords=13+3*out->gx_count;
    out->bw[A830BwLevelNum]=out->ddr_levels;
    if(adreno830_annibale())out->initial=1;
    for(unsigned i=0;i<levels.count;++i) {
        const Sm8750GpuLevel &l=levels.levels[i];
        out->level[i]={l.khz,l.vlvl,l.bus_min,l.bus,l.bus_max,0,l.acd};
    }
    out->acd_levels=8;out->acd_mask=0x0ff0;
    counts[options&A830VotesLinuxDependency?"votes-linux":"votes-kgsl"]++;
    if(options&A830VotesFullTable)counts["votes-full"]++;   /* pagani-gpu-maxlevel: no annibale narrowing */
    return kIOReturnSuccess;
}
uint8_t A830Votes::levelAtOrAbove(const A830VoteTables &t,uint32_t mhz)
{
    for(unsigned i=0;i<t.levels;++i)if(t.level[i].khz>=mhz*1000)return uint8_t(i+1);
    return 0;
}
uint8_t A830Votes::levelAtOrBelow(const A830VoteTables &t,uint32_t mhz)
{
    uint8_t found=0;
    for(unsigned i=0;i<t.levels;++i)if(t.level[i].khz<=mhz*1000)found=uint8_t(i+1);
    return found;
}
uint64_t A830Votes::statusAux(const Sm8750RpmhResources &,uint64_t aux[6])
{
    aux[1]=0xff0f0f10;aux[2]=1000|uint64_t(16)<<32;aux[3]=1000|uint64_t(4)<<32;aux[4]=0x0200;
    return A830S0Arc|A830S0Bcm;
}

IOReturn A830GmuFirmware::parse(const uint8_t *image,size_t bytes,A830GmuBlocks *out)
{
    *out={};
    if(IOReturn r=hit("A830GmuFirmware::parse"))return r;
    out->image=image;out->bytes=bytes;out->count=15;out->metadata=11;out->data=4;out->requests=11;
    out->block[11]={0,0x1ec,0,0,0,A830GmuTargetItcm};out->block[12]={0x4000,0x15824,0,0,0,A830GmuTargetDdr};
    out->block[13]={0x10007f98,0x28,0,0,0,A830GmuTargetDtcm};out->block[14]={0x10007fdc,0x18,0,0,0,A830GmuTargetDtcm};
    return kIOReturnSuccess;
}
IOReturn A830GmuFirmware::plan(const A830GmuBlocks &,size_t table_bytes,NativeAdrenoGmuPlan *out)
{
    *out={};out->count=7;out->cache_bytes=0x76000;out->table_bytes=table_bytes;
    return hit("A830GmuFirmware::plan");
}
IOReturn A830GmuFirmware::load(const A830GmuBlocks &,A830GmuIo &,NativeAdrenoGmuMemory &,unsigned what,A830GmuLoadCheck *check)
{
    counts[what==A830GmuLoadDdr?"load-ddr":"load-other"]++;
    const IOReturn r=hit("A830GmuFirmware::load");
    /* loadMismatch: what the annibale profile's DDR comparison reports for a word that differed. */
    if(r && check && loadMismatch) {*check={};check->mismatch=true;check->addr=0x60001234;check->read=0x11;check->expect=0x22;}
    return r;
}

/* NativeAdrenoMemory and the GMU memory: host buffers. */
IOReturn NativeAdrenoMemory::allocate(size_t bytes,unsigned,bool,size_t)
{
    if(IOReturn r=hit("NativeAdrenoMemory::allocate"))return r;
    mapping_=std::calloc(1,bytes);bytes_=bytes;prepared_=true;
    static NativeAdrenoPhysicalSpan span{0,0x9a0000000ull,0x1000};
    spans_=&span;span_count_=1;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMemory::release()
{
    hit("NativeAdrenoMemory::release");
    std::free(mapping_);mapping_=nullptr;bytes_=0;prepared_=false;spans_=nullptr;span_count_=0;
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoMaintainOwnedPages(void *,size_t,NativeAdrenoCacheOperation) {return kIOReturnSuccess;}
static uint32_t lastKopt=0xdead;   /* what S0 stored (pagani-gpu-kopt) */
void NativeAdrenoMemory::setKopt(uint32_t bits) {lastKopt=bits;}
/* The MEM row's pool usage: no pool is reserved in this double, so nothing is in use. */
void NativeAdrenoMemory::usage(uint32_t *pool_mib,uint32_t *used_mib,uint32_t *imports)
{
    if(pool_mib)*pool_mib=0;
    if(used_mib)*used_mib=0;
    if(imports)*imports=0;
}
IOReturn NativeAdrenoGmuMemory::allocate(const NativeAdrenoGmuPlan &plan,unsigned bits)
{
    if(IOReturn r=hit("NativeAdrenoGmuMemory::allocate"))return r;
    CHECK(bits==36 && plan.count==7);
    plan_=plan;plan_.region[0]={NativeAdrenoGmuHfiIova,NativeAdrenoGmuHfiBytes,NativeAdrenoGmuRegionHfi,11};
    region_[0].allocate(NativeAdrenoGmuHfiBytes,bits,true,NativeAdrenoGmuHfiBytes);
    layout_.cache_bytes=plan.cache_bytes;layout_.hfi_iova=NativeAdrenoGmuHfiIova;
    ready_=true;
    return kIOReturnSuccess;
}
int NativeAdrenoGmuMemory::indexOf(uint32_t kind) const {return kind==NativeAdrenoGmuRegionHfi && ready_?0:-1;}
IOReturn NativeAdrenoGmuMemory::clear(uint32_t) {hit("NativeAdrenoGmuMemory::clear");return kIOReturnSuccess;}

/* SMMU: a register model for the few reads the orchestrator makes itself (the LPAC route, CB FSR/FAR). */
static uint32_t smmuRegs[0x40000/4];
static int smmuRd(void *,size_t offset,uint32_t *value) {*value=smmuRegs[offset/4];return 0;}
static int smmuWr(void *,size_t offset,uint32_t value)
{
    if(offset==A830_SMMU_GR0_SGFSR)++sgfsrStores;   /* the annibale CP health hook must never write sGFSR back */
    smmuRegs[offset/4]=value;
    return 0;
}
static int smmuRd64(void *,size_t,uint64_t *value) {*value=0;return 0;}
static int smmuWr64(void *,size_t,uint64_t) {return 0;}
static int smmuBarrier(void *) {return 0;}
IOReturn A830SmmuBindMmio(A830SmmuMmio *mmio,ArmSmmu4KIo *io)
{
    CHECK(mmio->base && mmio->bytes==0x40000);
    *io={};io->register_bytes=0x40000;io->read32=smmuRd;io->write32=smmuWr;io->read64=smmuRd64;io->write64=smmuWr64;
    io->barrier=smmuBarrier;
    return hit("A830SmmuBindMmio");
}
static void smmuFail(A830SmmuFailure &failure,const char *name,IOReturn *r)
{
    uint16_t step=0,reason=0;
    *r=hit(name,&step,&reason);
    if(*r)failure={step,reason,0x3da0000ull+step,0x55,0x66};
}
static A830SmmuConfig smmuConfigSeen;   /* the configuration S3 gave A830Smmu::init: its platform hooks */
IOReturn A830Smmu::init(const A830SmmuConfig &config)
{
    CHECK(config.actlr && config.cb_gmu==2 && config.cb_gpu==0 && config.status==&adreno830_status);
    config_=config;smmuIoSeen=config.io;smmuConfigSeen=config;
    for(auto &bank:banks_)bank.faults=0;
    return hit("A830Smmu::init");
}
IOReturn A830Smmu::survey(A830SmmuSurvey *out)
{
    if(ioScript.smmu)ioScript.smmu(config_.io,"survey",0);
    IOReturn r;smmuFail(failure_,"A830Smmu::survey",&r);
    survey_={};survey_.idr0=0x4c017e18;survey_.idr1=0x40000015;survey_.idr2=0x5511;survey_.scr0=0x002e0406;
    survey_.sgfsr=uint32_t(sgfsrResidue);survey_.global_pages=32;survey_.output_bits=36;
    survey_.slot_gpu=config_.slot_gpu;survey_.slot_lpac=config_.slot_lpac;survey_.slot_gmu=config_.slot_gmu;
    survey_.cb_fsr[0]=uint32_t(fsrResidue);survey_.cb_fsr[2]=uint32_t(fsrResidue);
    if(out)*out=survey_;
    smmuRegs[A830_SMMU_GR0_S2CR(config_.slot_lpac)/4]=0x300;   /* the LPAC route as S3 leaves it */
    return r;
}
IOReturn A830Smmu::releaseCacheLock()
{
    if(ioScript.smmu)ioScript.smmu(config_.io,"releaseCacheLock",0);
    return hit("A830Smmu::releaseCacheLock");
}
IOReturn A830Smmu::clearGlobalFault()
{
    if(ioScript.smmu)ioScript.smmu(config_.io,"clearGlobalFault",0);
    return hit("A830Smmu::clearGlobalFault");
}
IOReturn A830Smmu::resetBank(unsigned cb)
{
    if(ioScript.smmu)ioScript.smmu(config_.io,"resetBank",cb);
    IOReturn r;smmuFail(failure_,cb==2?"A830Smmu::resetBank(2)":"A830Smmu::resetBank(0)",&r);
    return r;
}
unsigned A830Smmu::attachIrqs()
{
    hit("A830Smmu::attachIrqs");
    CHECK(config_.platform.spi_attach && config_.platform.spi_set_enabled);
    for(unsigned cb:{config_.cb_gpu,config_.cb_gmu}) {
        uint32_t readback=0;
        CHECK(!config_.platform.spi_attach(config_.irq_cb[cb],false,[](void *) {},nullptr,&readback,nullptr));
        CHECK(readback==A830IrqReadbackLevel);
    }
    return 2;
}
IOReturn A830Smmu::grantAperture(unsigned cb)
{
    aperture_state_=0;aperture_x0_=0;
    if(ioScript.smmu && config_.platform.aperture) {   /* the real one asks TZ through the orchestrator's SCM, and records */
        int64_t x0=0;
        const int status=config_.platform.aperture(config_.platform.cookie,cb,&x0);
        aperture_x0_=x0;aperture_state_=!status && !x0?1:2;
    }
    hit("A830Smmu::grantAperture");
    return kIOReturnSuccess;
}
IOReturn A830Smmu::releaseAll() {return hit("A830Smmu::releaseAll");}
IOReturn A830Smmu::restore() {return hit("A830Smmu::restore");}
IOReturn A830Smmu::discardPage(uint64_t) {return hit("A830Smmu::discardPage");}
void A830Smmu::watchdog() {hit("A830Smmu::watchdog");}
void A830Smmu::suspendFaults() {hit("A830Smmu::suspendFaults");}
bool A830Smmu::resumeRetainedFaults() {return !hit("A830Smmu::resumeRetainedFaults");}
bool A830Smmu::discardIntact() const {return !hit("A830Smmu::discardIntact");}
void A830Smmu::snapshot(unsigned cb,uint32_t *fsr,uint64_t *far,bool)
{
    const uint32_t off=uint32_t(contextOffset(cb));
    uint32_t lo=0,hi=0;
    const auto &io=*config_.io;
    CHECK(!io.read32(io.cookie,off+A830_SMMU_CB_FSR,fsr));
    CHECK(!io.read32(io.cookie,off+A830_SMMU_CB_FAR,&lo));
    CHECK(!io.read32(io.cookie,off+A830_SMMU_CB_FAR_HI,&hi));
    *far=uint64_t(hi)<<32|lo;
}
uint32_t A830Smmu::probeFault(uint64_t *) {return 0;}
/* The fault ring as a test fills it: drained in order into the bottom half's sink. */
static std::vector<A830SmmuFault> faultsToDrain;
unsigned A830Smmu::drainFaults(void (*sink)(void *,const A830SmmuFault &),void *context)
{
    const unsigned drained=unsigned(faultsToDrain.size());
    for(const A830SmmuFault &fault:faultsToDrain) {
        ++banks_[fault.cb].faults;
        if(fault.terminated)++banks_[fault.cb].terminated;
        sink(context,fault);
    }
    faultsToDrain.clear();
    return drained;
}
const A830Smmu::Bank *A830Smmu::bankState(unsigned cb) const {return cb<MaxBanks?&banks_[cb]:nullptr;}
const NativeAdrenoSmmuProgrammer *A830Smmu::programmer() {return &programmer_;}
void A830Smmu::fillStatus(Adreno830Status *status) const
{
    status->aux[0]=survey_.idr0|uint64_t(survey_.idr1)<<32;status->aux[1]=survey_.idr2|uint64_t(survey_.scr0)<<32;
    status->aux[2]=uint64_t(survey_.sgfsr)<<32;
    status->aux[3]=0x300|uint64_t(survey_.slot_gpu|survey_.slot_lpac<<8|survey_.slot_gmu<<16)<<32;
    status->aux[4]=0x167|uint64_t(0x303)<<32;status->aux[5]=(adreno830_annibale()?0x67u:0x167u)|uint64_t(0x303)<<32;
    adreno830_status_sticky(A830StickySmmuGfsr,survey_.sgfsr);
    adreno830_status_sticky(A830StickyCb0Fsr,survey_.cb_fsr[0]);
}
IOReturn NativeAdrenoGmuContext::bringUp(const NativeAdrenoGmuContextConfig &config,void (*)(uint32_t),
                                         NativeAdrenoGmuContextReport *report)
{
    CHECK(config.bank==2 && config.asid==3 && config.slot==1 && config.sid==5 && config.map && config.programmer);
    if(ioScript.smmu)ioScript.smmu(smmuIoSeen,"context",config.bank);
    *report={};report->step=Ready;
    uint16_t step=0,reason=0;
    if(IOReturn r=hit("NativeAdrenoGmuContext::bringUp",&step,&reason)) {report->step=step;return r;}
    ready_=true;used_=true;
    return config.map(config.map_cookie,&vm_);
}
alignas(uint64_t) static uint8_t buffers[GpuBufferCount][0x1c000];
/* pagani-gpu-va=16 as the real context answers on an SMMU without a 34-bit UBS or the 32 MiB of tables: the 4 GiB aperture.
 * UniXNU-piano (2026-12-23, W-091): macOS runs paged and has no aperture to ask for: the SMMU's whole input, 48 bits on SM8750
 * (wideFallback: an SMMU of 32). */
static bool wideFallback;
#ifdef ADRENO830_MACOS
static constexpr uint64_t kDefaultVaSize=(UINT64_C(1)<<48)-0x20000000ull;static constexpr uint32_t kDefaultInputBits=48;
#else
static constexpr uint64_t kDefaultVaSize=0x3E0000000ull;static constexpr uint32_t kDefaultInputBits=34;
#endif
IOReturn NativeAdrenoGpuContext::bringUp(const NativeAdrenoGpuContextConfig &config,void (*)(uint32_t),
                                         NativeAdrenoGmuContextReport *report)
{
    CHECK(config.bank==0 && config.asid==1 && config.slot==0 && config.lpac_slot==3 && config.sid==0 && config.lpac_sid==1);
#ifdef ADRENO830_MACOS
    CHECK(config.paged);
#else
    CHECK(!config.paged && (config.aperture_gib==4 || config.aperture_gib==2 || config.aperture_gib==16));
#endif
    if(ioScript.smmu)ioScript.smmu(smmuIoSeen,"context",config.bank);
    *report={};report->step=Ready;
    uint16_t step=0,reason=0;
    if(IOReturn r=hit("NativeAdrenoGpuContext::bringUp",&step,&reason)) {report->step=step;return r;}
    ready_=true;used_=true;output_bits_=36;
    if(config.paged) {
        input_bits_=wideFallback?32:48;aperture_=UINT64_C(1)<<input_bits_;report->table_pages=1;
        return kIOReturnSuccess;
    }
    aperture_=uint64_t(config.aperture_gib==16 && wideFallback?4:config.aperture_gib)<<30;input_bits_=aperture_>GpuApertureBytes?34:32;
    report->table_pages=aperture_>GpuApertureBytes?uint32_t(TablePages16G):aperture_<GpuApertureBytes?uint32_t(TablePages2G):uint32_t(TablePages);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoGpuContext::buffers(NativeAdrenoGpuBuffer out[GpuBufferCount]) const
{
    uint64_t iova[GpuBufferCount]={GpuSqeIova,GpuAqeIova,GpuPwrupIova,GpuScratchIova,GpuSmmuInfoIova,GpuPostambleIova};
    uint64_t bytes[GpuBufferCount]={GpuSqeBytes,GpuAqeBytes,GpuPageBytes,GpuPageBytes,GpuPageBytes,GpuPageBytes};
    for(unsigned ring=0;ring<GpuRings;++ring) {
        iova[GpuBufferRing+ring]=GpuRingIova+ring*GpuRingBytes;bytes[GpuBufferRing+ring]=GpuRingBytes;
        iova[GpuBufferMemptrs+ring]=GpuMemptrsIova+ring*GpuPageBytes;bytes[GpuBufferMemptrs+ring]=GpuPageBytes;
        iova[GpuBufferRecord+ring]=GpuRecordIova+ring*GpuRecordStride;bytes[GpuBufferRecord+ring]=GpuPageBytes;   /* none of these doubles looks at more */
    }
    for(unsigned i=0;i<GpuBufferCount;++i)out[i]={0x9b0000000ull+i*0x100000ull,bytes[i],iova[i],::buffers[i]};
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoVm::map(NativeAdrenoMemory *,unsigned,uint64_t,unsigned,unsigned,unsigned,uint64_t *handle)
{
    *handle=1;
    return hit("NativeAdrenoVm::map");
}
IOReturn NativeAdrenoVm::unmap(uint64_t) {return kIOReturnSuccess;}
void NativeAdrenoVm::setCoherence(unsigned level) {counts[level==2?"coherence-2":level==1?"coherence-1":"coherence-0"]++;}
IOReturn NativeAdrenoVm::setTableWalkCoherent(bool coherent) {coherent_walk_=coherent;return kIOReturnSuccess;}
/* The VM's CPU view as a test maps it (noteFaultDetail's FBF descriptor readback): the dwords
 * of one mapped range per iova, clipped to the range as the real peekWords clips to the BO,
 * and the kIOReturnBadArgument the real one answers for an address no mapping covers. */
static std::vector<std::pair<uint64_t,std::vector<uint32_t>>> peekWordsMaps;
IOReturn NativeAdrenoVm::peekWords(uint64_t iova,uint32_t *out,size_t count) const
{
    if(!out || !count)return kIOReturnBadArgument;
    for(size_t k=0;k<count;++k)out[k]=0;
    for(const auto &m:peekWordsMaps) {
        if(iova<m.first || iova-m.first>=m.second.size()*4)continue;
        const size_t at=size_t(iova-m.first)/4;
        for(size_t k=0;k<count && at+k<m.second.size();++k)out[k]=m.second[at+k];
        return kIOReturnSuccess;
    }
    return kIOReturnBadArgument;
}

/* GMU, CX timer, HFI. */
static volatile uint32_t *cm3ResetReg;
IOReturn A830GmuBindMmio(A830GmuMmio *mmio,A830GmuIo *io)
{
    CHECK(mmio->base[A830GmuWindowGmu] && mmio->base[A830GmuWindowCxMisc] && mmio->base[A830GmuWindowGpu]);
    cm3ResetReg=reinterpret_cast<volatile uint32_t *>(mmio->base[A830GmuWindowGmu]+A830_GMU_REG_BYTE(A8XX_GMUCX_CM3_SYSRESET));
    *io={};
    if(ioScript.gmuBind)ioScript.gmuBind(mmio,io);
    return kIOReturnSuccess;
}
void A830GmuDefaultConfig(A830GmuConfig *config) {*config={};config->chip_id=0x08000100;}
static int gxVoteResult;
int A830GmuGxVote(void *,int) {return gxVoteResult;}
IOReturn a830CxTimerSeed(A830CxMisc &cx)
{
    CHECK(cx.io && cx.os && cx.os->counter && cx.os->irq_disable);
    if(cx.seeded) {counts["timer-noop"]++;return kIOReturnSuccess;}
    if(ioScript.seed)ioScript.seed(cx);
    if(IOReturn r=hit("a830CxTimerSeed"))return r;
    cx.seeded=true;cx.seed=0x1234;cx.skew=7;++cx.seeds;
    return kIOReturnSuccess;
}
void a830CxTimerLost(A830CxMisc &cx) {hit("a830CxTimerLost");cx.seeded=false;}
IOReturn a830CxAhbTimeout(A830CxMisc &cx,uint32_t value)
{
    CHECK(cx.io && value==0x1B12);
    if(ioScript.ahb)ioScript.ahb(cx);
    const IOReturn r=hit("a830CxAhbTimeout");
    if(r) {cx.ahb_reg=0x3d9e048;cx.ahb_read=0xffffffff;}   /* the third register did not answer */
    return r;
}
IOReturn A830Gmu::bind(const A830GmuIo &io,const A830GmuOs &os,const A830GmuConfig &config,const A830GmuBlocks *firmware,
                       NativeAdrenoGmuMemory *memory,const A830GmuHooks *hooks)
{
    CHECK(firmware && memory && hooks && hooks->reset_queues && hooks->lock && hooks->drain_debug && hooks->fault && hooks->gx_vote);
    CHECK(config.hfi_irq==336 && config.gmu_irq==337 && os.sleep_us && os.counter);
    io_=io;os_=os;config_=config;firmware_=firmware;memory_=memory;hooks_=*hooks;gmuHooks=*hooks;
    bound_=true;
    return hit("A830Gmu::bind");
}
static uint16_t gmuStep(const char *name,A830GmuFailure &failure,IOReturn *r)
{
    uint16_t step=0,reason=0;
    *r=hit(name,&step,&reason);
    if(*r)failure={step,reason,0x3d7e070,0,0x100};
    return step;
}
IOReturn A830Gmu::coldBoot(uint32_t *init_result)
{
    IOReturn r;gmuStep("A830Gmu::coldBoot",failure_,&r);
    if(hooks_.reset_queues)hooks_.reset_queues(hooks_.cookie);
    report_.boot_attempts++;
    if(r)return r;
    *cm3ResetReg=A830_GMU_CM3_SYSRESET_RELEASE;
    gmuIdleLevel=config_.idle_level;gmuFenceRange=config_.ahb_fence_range;
    *init_result=0x100;report_.init_result=0x100;report_.core=0x50010019;report_.hfi=0x20070001;report_.init_us=37000;
    if(adreno830_annibale()) {   /* what the annibale cold boot records: B3 RSC status, the B4 read-back, GENERAL_11 */
        report_.rsc_status=bootRsc;report_.tcm_verified=bootTcm;report_.ddr_verified=0x15824;report_.general11=bootGeneral11;
    }
    booted_=true;
    if(gmuFatalAfterBoot)__atomic_store_n(&fatal_,1u,__ATOMIC_RELEASE);   /* a top half or a poll took a fatal bit since */
    return kIOReturnSuccess;
}
IOReturn A830Gmu::forceOff(bool strict)
{
    if(strict)hit("force-off-strict");
    const IOReturn result=hit("A830Gmu::forceOff");
    if(!result) {
        booted_=false;
        if(!faults.contains("cm3-reset-stuck"))*cm3ResetReg=A830_GMU_CM3_SYSRESET_ASSERT;
    }
    return result;
}
IOReturn A830Gmu::collapseGxForCxOff() {return hit("A830Gmu::collapseGxForCxOff");}
IOReturn A830Gmu::oobSet(uint32_t *ack_us,uint32_t)
{
    IOReturn r;gmuStep("A830Gmu::oobSet",failure_,&r);
    if(!r) {if(ack_us)*ack_us=150;report_.oob_us=150;++oob_refs_[0];}
    return r;
}
void A830Gmu::oobClear(uint32_t) {hit("A830Gmu::oobClear");if(oob_refs_[0])--oob_refs_[0];}
IOReturn A830Gmu::waitGxOn(uint32_t timeout_us)
{
    CHECK(timeout_us==1000);
    IOReturn r;gmuStep("A830Gmu::waitGxOn",failure_,&r);
    return r;
}
IOReturn A830Gmu::waitFenceAllow(uint32_t) {return hit("A830Gmu::waitFenceAllow");}
IOReturn A830Gmu::writeCounters() {IOReturn r;gmuStep("A830Gmu::writeCounters",failure_,&r);return r;}
IOReturn A830Gmu::readIfpc(uint64_t *ticks) {*ticks=123456;return hit("A830Gmu::readIfpc");}
IOReturn A830Gmu::attachInterrupts(const A830GmuIrqOps &ops)
{
    CHECK(ops.attach && ops.work_allocate && ops.work_kick);
    irq_wired_=3;
    return hit("A830Gmu::attachInterrupts");
}
IOReturn A830Gmu::reenableInterrupts() {return hit("A830Gmu::reenableInterrupts");}
bool A830Gmu::gxOffProven() {return !hit("A830Gmu::gxOffProven");}
int A830GmuGxVoteStrict(void *,int) {return 0;}
IOReturn A830Gmu::forceOffStrict(int (*)(void *,int),void *) {return hit("A830Gmu::forceOffStrict");}
IOReturn A830Gmu::rsccSleep(bool) {return hit("A830Gmu::rsccSleep");}
IOReturn A830Gmu::pollFatal() {return hit("A830Gmu::pollFatal");}
bool A830Gmu::hfiSeq(uint32_t *) const {return false;}   /* the HFI double never waits */
bool A830Gmu::hfiWait(uint32_t,uint64_t) {return false;}
bool A830Gmu::hfiSilent() {return false;}
void A830Gmu::quiesceInterrupts() {hit("A830Gmu::quiesceInterrupts");}
void A830Gmu::gmuWork() {}
void A830Hfi::setIo(const A830HfiIo &io) {CHECK(io.read && io.write && io.sleep && io.now && io.lock && io.unlock);io_=io;}
IOReturn A830Hfi::init(volatile uint32_t *shared,uint64_t iova,A830HfiLayout layout)
{
    CHECK(shared && iova==NativeAdrenoGmuHfiIova);
    layout_=layout;ready_=true;started_=false;
    counts[layout==A830HfiLayoutKgsl?"hfi-kgsl":"hfi-linux"]++;
    return hit("A830Hfi::init");
}
IOReturn A830Hfi::resetQueues() {hit("A830Hfi::resetQueues");return kIOReturnSuccess;}
void A830Hfi::stop() {hit("A830Hfi::stop");started_=false;}
IOReturn A830Hfi::start(const A830VoteTables &tables,const A830HfiStartOptions &options)
{
    CHECK(options.level>=1 && options.level<=tables.levels && options.hfi_version==0x20070001);
    hit(tables.options&A830VotesLinuxDependency?"start-linux-votes":"start-kgsl-votes");
    startLevel=options.level;startBus=options.bus;
    if(options.flags&A830HfiStartIfpc) {
        CHECK(options.ifpc_hysteresis==0x1680);
        hit("start-ifpc");
    }
    counts[options.flags&A830HfiStartDeferStart?"start-deferred":"start-before-oob"]++;
    if(options.flags&A830HfiStartAcd)counts["start-acd"]++;
    uint16_t step=0,reason=0;
    const IOReturn r=hit("A830Hfi::start",&step,&reason);
    if(options.ifpc_failure) {
        const bool m5Rejection=r && options.flags&A830HfiStartIfpc && step==0x15 &&
                               (reason==A830ReasonHfiStatus || reason==A830ReasonTimeout);
        *options.ifpc_failure=m5Rejection?reason:0;
    }
    if(r) {
        failure_={};failure_.step=step;failure_.reason=reason;failure_.ior=r;failure_.hdr=0x0010310F;
        first_ack_=counts["first-ack"]>0 || reason==A830ReasonHfiStatus || step>A830S5StepM1;
        /* annibale: a command that reached the queue and failed drains the late messages itself (A830Hfi::transact). */
        if(lateOnStart && adreno830_annibale()) {
            ++stats_.late_drains;stats_.late_messages+=lateFound.late_messages;stats_.late_acks+=lateFound.late_acks;
            stats_.late_errors+=lateFound.late_errors;
        }
        return r;
    }
    for(auto &status:status_)status=0;
    status_[A830HfiM8Start]=options.flags&A830HfiStartDeferStart?A830HfiStatusNone:0;
    first_ack_=true;started_=true;level_=options.level;bus_=options.bus;
    return kIOReturnSuccess;
}
IOReturn A830Hfi::sendStart() {status_[A830HfiM8Start]=0;return hit("A830Hfi::sendStart");}
IOReturn A830Hfi::send(uint8_t,const uint32_t *,uint8_t,A830HfiAck *) {return hit("A830Hfi::send");}
IOReturn A830Hfi::confirmThermalExit(bool) {return hit("A830Hfi::confirmThermalExit");}
IOReturn A830Hfi::perfVote(uint8_t level,uint8_t bus) {level_=level;bus_=bus;return hit("A830Hfi::perfVote");}
IOReturn A830Hfi::perfVote(uint8_t level,uint8_t bus,uint32_t) {level_=level;bus_=bus;return hit("A830Hfi::perfVote(ab)");}
IOReturn A830Hfi::drainDebug() {return hit("A830Hfi::drainDebug");}
/* The late drain: the design profile drains nothing (the real one returns at once); annibale finds lateFound. */
uint32_t A830Hfi::drainLate(uint32_t microseconds)
{
    CHECK(microseconds==A830HfiLateDrainUs);
    hit("A830Hfi::drainLate");
    if(!adreno830_annibale())return 0;
    ++stats_.late_drains;stats_.late_messages+=lateFound.late_messages;stats_.late_acks+=lateFound.late_acks;
    stats_.late_errors+=lateFound.late_errors;
    return lateFound.late_messages;
}

/* Ring, CP, ZAP. */
/* The CP-side timing's binding (UniXNU-piano 2026-12-13, A830CpTiming.h): what S8 handed the ring and the fence, for the cases below. */
uint64_t ringTimingIova;
const volatile uint32_t *fenceTimingSlots;
static uint32_t ringDroppedAtAttach;   /* fenced WPTR writes the ring reports as dropped after its retries (the doorbell fallback) */
IOReturn NativeAdrenoRing::attach(const NativeAdrenoRingIo *io,const NativeAdrenoRingCache *,void *ring,size_t ring_bytes,
                                  uint64_t ring_iova,void *fence,size_t,uint64_t fence_iova,const NativeAdrenoRingRegs *,
                                  const NativeAdrenoRingSwitch &)
{
    CHECK(io && io->fence_status && ring && ring_bytes==GpuRingBytes && ring_iova>=GpuRingIova && fence_iova>=GpuMemptrsIova);
    ring_=static_cast<volatile uint32_t *>(ring);fence_=static_cast<volatile uint32_t *>(fence);attached_=true;
    wptr_={};wptr_.failures=ringDroppedAtAttach;
    /* UniXNU-piano (2026-12-13): a run that stops before S8 leaves the CP-side timing (A830CpTiming.h) unbound */
    ringTimingIova=0;fenceTimingSlots=nullptr;
    return kIOReturnSuccess;
}
/* The four rings: Start only takes them up, stops and starts them, and has them look. */
IOReturn A830Rings::attach(const NativeAdrenoRingIo &io,const NativeAdrenoRingCache &cache,const NativeAdrenoGpuBuffer *all,uint64_t)
{
    if(IOReturn r=hit("A830Rings::attach"))return r;
    for(unsigned ring=0;ring<Count;++ring) {
        const auto &words=all[GpuBufferRing+ring],&memptrs=all[GpuBufferMemptrs+ring];
        CHECK(words.iova==GpuRingIova+ring*GpuRingBytes && memptrs.iova==GpuMemptrsIova+ring*GpuPageBytes);
        CHECK(!ring_[ring].attach(&io,&cache,const_cast<void *>(words.cpu),size_t(words.bytes),words.iova,const_cast<void *>(memptrs.cpu),
                                  size_t(memptrs.bytes),memptrs.iova));
    }
    return kIOReturnSuccess;
}
void A830Rings::restart() {stopped_=false;hit("A830Rings::restart");}
void A830Rings::wipe() {CHECK(stopped_);hit("A830Rings::wipe");}
void A830Rings::look() {hit("A830Rings::look");}
IOReturn NativeAdrenoRing::setTiming(uint64_t slots_iova)
{
    CHECK(!ringTimingIova || ringTimingIova==slots_iova);   /* one set of slots for all rings */
    ringTimingIova=slots_iova;
    return hit("NativeAdrenoRing::setTiming");
}
void NativeAdrenoRing::setWaiter(const NativeAdrenoRingWaiter *waiter)
{
    CHECK(waiter && waiter->wait && waiter->stamp==A830Fence::ringStamp);   /* the queue meter stamps every fenced submission */
    hit("NativeAdrenoRing::setWaiter");
}
static bool ringRested=true;   /* the desktop's ring ends in a yield: the CP can leave it */
/* The CP's counter runs at 19.2 MHz from its own zero, written where CP_REG_TO_MEM says. */
static uint64_t cpZero=1000000,rawIova=0;
static bool cpSilent=false;
IOReturn NativeAdrenoRing::submitRaw(const uint32_t *words,size_t count,uint32_t *wptr)
{
    if(IOReturn r=hit("NativeAdrenoRing::submitRaw"))return r;
    CHECK(words && count==8 && wptr && words[3]==(0x8e7u|2u<<18|1u<<30) && words[7]==A8XX_CP_THREAD_BOTH);
    rawIova=words[4]|uint64_t(words[5])<<32;
    CHECK(rawIova>=GpuScratchIova && rawIova+8<=GpuScratchIova+uint64_t(a830cptiming::OffsetInScratch));
    const uint64_t ticks=(a830Now()-cpZero)*12/625;
    ringRested=false;
    if(!cpSilent)std::memcpy(buffers[GpuBufferScratch]+(rawIova-GpuScratchIova),&ticks,8);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoRing::submit(const uint32_t *,size_t,uint32_t *fence)
{*fence=uint32_t(++issued_);ringRested=false;return kIOReturnSuccess;}
IOReturn NativeAdrenoRing::rest() {ringRested=true;return kIOReturnSuccess;}
A830HwInitConfig A830HwInitDefaults() {A830HwInitConfig c={};c.ubwc_mode=5;c.highest_bank_bit=16;c.min_access_length=32;return c;}
static A830HwInitConfig lastHwInit;
static void cpFail(A830CpFailure &failure,const char *name,IOReturn *r)
{
    uint16_t step=0,reason=0;
    *r=hit(name,&step,&reason);
    if(*r)failure={step,reason?reason:uint16_t(A830ReasonCpFault),0x3d00000ull+4u*0x806u,9,10};
}
IOReturn A830Cp::attach(const A830CpIo *io,NativeAdrenoRing *ring,const A830CpSmmu *smmu)
{
    CHECK(io && io->lock && ring && smmu && smmu->lpacRoute);
    io_=*io;smmu_=*smmu;ring_=ring;attached_=true;
    return hit("A830Cp::attach");
}
void A830Cp::setHealth(const A830CpHealth *health)
{
    CHECK(attached_ && health && health->global_fault && health->gmu_fault);
    health_=*health;cpHealth=*health;
    hit("A830Cp::setHealth");
}
IOReturn A830Cp::hwInit(const A830HwInitConfig &config) {lastHwInit=config;IOReturn r;cpFail(failure_,"A830Cp::hwInit",&r);return r;}
IOReturn A830Cp::loadMicrocode(uint64_t sqe,uint64_t aqe)
{
    CHECK(sqe==0x100000 && aqe==0x180000);
    IOReturn r;cpFail(failure_,"A830Cp::loadMicrocode",&r);return r;
}
IOReturn A830Cp::startRing(uint64_t ring,uint64_t bytes,uint64_t memptrs)
{
    CHECK(ring==0x200000 && bytes==0x8000 && memptrs==0x310000);
    IOReturn r;cpFail(failure_,"A830Cp::startRing",&r);return r;
}
IOReturn A830Cp::startCp(uint64_t pwrup,uint32_t *fence)
{
    CHECK(pwrup==0x301000);
    uint32_t route=0;
    CHECK(smmu_.lpacRoute(smmu_.cookie,&route)==kIOReturnSuccess && route==0x300);   /* the S6 gate the orchestrator supplies */
    IOReturn r;cpFail(failure_,"A830Cp::startCp",&r);
    *fence=10;
    return r;
}
IOReturn A830Cp::stageMicrocode(const uint8_t *fw,uint64_t fw_bytes,void *dst,size_t dst_bytes,size_t *copied)
{
    CHECK(fw && dst && fw_bytes>4 && fw_bytes-4<=dst_bytes);
    *copied=size_t(fw_bytes-4);
    return hit("A830Cp::stageMicrocode");
}
void A830Cp::dumpStall(Adreno830Status *status)
{
    hit("A830Cp::dumpStall");
    if(status) {status->aux[0]=10|uint64_t(10)<<32;status->aux[2]=0xe3|uint64_t(0x4a)<<32;}
}
IOReturn A830Cp::finishSecure(void *pwrup_page,uint32_t timeout_us)
{
    CHECK(timeout_us==2000000);
    counts[pwrup_page?"finish-with-pwrup":"finish-resume"]++;
    IOReturn r;cpFail(failure_,"A830Cp::finishSecure",&r);return r;
}
IOReturn A830Cp::readPipe(uint8_t,uint32_t,uint32_t *value) {*value=0;return kIOReturnSuccess;}
/* Client performance counters: the orchestrator re-applies at every CP start (hit) and the method's glue hands A830Cp the
 * image and the writes (recorded). */
extern "C" IOReturn adreno830_perfctr_call(uint64_t,const uint32_t *,const NativeAdrenoAbiPerfCounters *,NativeAdrenoAbiPerfCountersReply *);
extern "C" void adreno830_perfctr_release(uint64_t);
extern "C" size_t adreno830_perfctr_line(char *,size_t);
static uint32_t perfImageCount,perfWriteCount,perfSetCalls;
static IOReturn perfSetResult=kIOReturnSuccess;
IOReturn A830Cp::reapplyPerfctr() {return hit("A830Cp::reapplyPerfctr");}
IOReturn A830Cp::setPerfctr(const uint32_t *image,uint32_t count,const uint32_t *writes,uint32_t n)
{
    CHECK(count<=PerfTriplets && n<=PerfTriplets && (!count || image) && (!n || writes));
    ++perfSetCalls;
    if(perfSetResult)return perfSetResult;
    perfImageCount=count;perfWriteCount=n;perf_count_=count;
    return kIOReturnSuccess;
}
IOReturn A830Zap::init(Sm8750Scm *scm,const A830ZapMemoryOps *) {CHECK(scm && scm->ops);scm_=scm;return hit("A830Zap::init");}
IOReturn A830Zap::load(const uint8_t *image,size_t length,uint64_t region,uint64_t bytes)
{
    CHECK(image && length==12088 && region==0x9b09a000 && bytes==0x2000);
    uint16_t step=0,reason=0;
    if(IOReturn r=hit("A830Zap::load",&step,&reason)) {
        failed_reason_=reason;failed_reg_=0x42000205;failed_value_=uint64_t(int64_t(-1));report_.step=step;
        return r;
    }
    loaded_=true;report_.step=A830ZapStepRelease;report_.loads=1;
    return kIOReturnSuccess;
}
void A830Zap::failure(A830ZapFailure *out) const {*out={report_.step,failed_reason_,failed_reg_,failed_value_,0};}
void A830Zap::noteStatus() const {adreno830_status.aux[4]=0;adreno830_status.aux[5]=uint64_t(report_.step)<<32;}
IOReturn A830Zap::resume(A830ZapResume mode) {CHECK(mode==A830ZapResumeSecureMode);return hit("A830Zap::resume");}

/* Interrupts, fences, self-test, timer. */
A830Mmio a830MmioDirect(volatile void *base) {A830Mmio m={};m.cookie=const_cast<void *>(base);return m;}
void a830Wakeup(void *) {}
/* 332 as A830SelfTest::run attaches it (design profile); the annibale profile calls it only with pagani-gpu-irq=1 (S8
 * attaches first, keeps it only when the fence interrupt works). An injected refusal leaves the line off, unattached. */
IOReturn A830IrqGuard::attach(const A830IrqPlatform *,uint32_t intid,bool edge,uint32_t,uint32_t,void (*)(void *),void *,
                              void (*)(void *),void *,bool)
{
    intid_=intid;edge_=edge;attached_=true;
    return kIOReturnSuccess;
}
void A830IrqGuard::trip()
{
    __atomic_store_n(&off_,true,__ATOMIC_RELEASE);
    adreno830_status_irq_off(A830IrqOffGpu);   /* the only guard these doubles trip is 332's */
    hit("A830IrqGuard::trip");
}
static uint32_t irqOwnMask=0xdead;   /* A830IrqConfig::own_mask as S8 handed it over */
static A830Irq *irqSeen;             /* the device's A830Irq (S8 started it): attached(), off(), polled() */
IOReturn A830Irq::attach(uint32_t intid)
{
    CHECK(intid==332);
    if(IOReturn r=hit("A830Irq::attach")) {gpu_guard_.trip();return r;}
    return gpu_guard_.attach(nullptr,intid,false,0,0,nullptr,nullptr,nullptr,nullptr,false);
}
void A830Irq::fallBack() {__atomic_store_n(&polled_,true,__ATOMIC_RELEASE);gpu_guard_.trip();hit("A830Irq::fallBack");}
IOReturn A830Irq::start(const A830IrqConfig &config)
{
    CHECK(config.gpu.cookie && config.gmu.cookie && config.fence && config.hooks.reportFault && config.hooks.retire);
    config_=config;irqOwnMask=config.own_mask;irqSeen=this;
    return hit("A830Irq::start");
}
IOReturn A830Irq::attachCxHost(uint32_t intid) {CHECK(intid==112);hit("A830Irq::attachCxHost");return kIOReturnSuccess;}
IOReturn A830Irq::quiesceForRecovery(bool) {return hit("A830Irq::quiesceForRecovery");}
IOReturn A830Irq::quiesce(bool) {return hit("A830Irq::quiesce");}
IOReturn A830Irq::restore() {return hit("A830Irq::restore");}
static A830IrqStats irqStats;
A830IrqStats A830Irq::stats() const {return irqStats;}
IOReturn A830IrqGuard::resume() {return kIOReturnSuccess;}
IOReturn A830IrqGuard::suspend() {return kIOReturnSuccess;}
static A830Fence *testFence;
A830Fence *A830Fence::instance() { return testFence; }
void A830Fence::wakeAll() {}  // The orchestrator double has no blocked waiters.
void A830Fence::shutdownWatchdog() { shutdown_=true; }
IOReturn A830Fence::start(const A830FenceConfig &config)
{
    CHECK(config.memptrs && config.irq);
    testFence=this;config_=config;started_=true;
    fenceTimingSlots=config.timing;
    return hit("A830Fence::start");
}
IOReturn A830Fence::ringWaiter(void *,uint32_t,uint32_t,uint32_t *) {return kIOReturnSuccess;}
/* The queue meter (ARCHITECTURE 4.13.5): the ring's stamp hook, the recovery's skip and the DCVS thread's take. */
void A830Fence::ringStamp(void *,uint32_t,uint32_t) {}
static Adreno830StatusQueue queueToTake;
bool A830Fence::ran(uint32_t,A830Run *) {return false;}
void A830Fence::takeQueue(Adreno830StatusQueue *out) {hit("A830Fence::takeQueue");*out=queueToTake;}
A830SelfTest::A830SelfTest(const A830SelfTestEnv &env):env_(env) {lastEnv=env;}
A830SelfTestReport a830_selftest_last;
IOReturn A830SelfTest::run(uint32_t gpu_intid,A830SelfTestReport *report,A830SelfTestFailure *failure)
{
    CHECK(gpu_intid==332 && env_.irq && env_.fence && env_.ring && env_.submit && env_.scratch && env_.scratch_iova==0x302000);
    CHECK(env_.vm.allocate && env_.vm.map && env_.vm.policy && env_.recover && env_.ao_counter);
    CHECK(!adreno830_annibale());   /* run() attaches 332: the design profile's S8 only */
    if(!env_.irq->attached())env_.irq->attach(gpu_intid);
    *report={};report->readback=0xa003;report->scratch=0x08750830;
    report->coherence.v4=report->coherence.v9a=A830CohPass;
    report->coherence.v9b=report->coherence.v9c=env_.cohtest?A830CohPass:A830CohNotRun;
    report->coherence.limit=report->coherence.level=env_.cohtest?2:1;
    uint16_t step=0,reason=0;
    if(IOReturn r=hit("A830SelfTest::run",&step,&reason)) {
        *failure={step,reason,0x302000,0,0x08750830};
        record(*report);a830_selftest_last=*report;   /* the real run() records whatever the outcome */
        return r;
    }
    /* What run() does with a VM: one probe page through the orchestrator's VM hooks, then the policy. The probe pages
     * follow the four memptrs pages (GpuMemptrsIova .. +GpuRings*GpuPageBytes), never overlap them. */
    A830SelfTestPage page={};
    CHECK(env_.vm.allocate(env_.vm.cookie,&page)==kIOReturnSuccess && page.cpu);
    CHECK(env_.vm.map(env_.vm.cookie,&page,A830SelfTestMapCoherentRo)==kIOReturnSuccess &&
          page.iova==uint64_t(GpuProbeIova)+uint64_t(GpuPageBytes));
    CHECK(env_.vm.unmap(env_.vm.cookie,&page)==kIOReturnSuccess);
    env_.vm.release(env_.vm.cookie,&page);
    env_.vm.policy(env_.vm.cookie,&report->coherence);
    record(*report);a830_selftest_last=*report;
    return kIOReturnSuccess;
}
/* The pieces the annibale profile's S8 calls instead of run(): 332 is attached only with pagani-gpu-irq=1. */
IOReturn A830SelfTest::memWrite(uint64_t iova,volatile uint32_t *cpu,uint32_t value,A830SelfTestReport *report,
                                A830SelfTestFailure *failure)
{
    CHECK(adreno830_annibale() && env_.irq && (!env_.irq->attached() || adreno830_board()->knobs.irq) && env_.fence &&
          env_.submit);
    counts[env_.irq->attached() && !env_.irq->off()?"memwrite-irq":"memwrite-polled"]++;
    CHECK(iova==0x302000 && cpu==env_.scratch && value==A830SelfTestScratchValue && report && failure);
    report->scratch=value;report->fence=1;report->fence_irqs=0;report->irq_count=0;
    uint16_t step=0,reason=0;
    const IOReturn r=hit("A830SelfTest::memWrite",&step,&reason);
    if(r)*failure={step,reason,iova,0,value};
    return r;
}
IOReturn A830SelfTest::coherence(bool cohtest,A830CoherenceResult *result,A830SelfTestFailure *failure,bool *recovered)
{
    CHECK(result && failure && cohtest==env_.cohtest);
    if(recovered)*recovered=false;
    *result={};result->v4=result->v9a=A830CohPass;
    result->v9b=result->v9c=cohtest?A830CohPass:A830CohNotRun;
    result->limit=result->level=cohtest?2:1;
    uint16_t step=0,reason=0;
    if(IOReturn r=hit("A830SelfTest::coherence",&step,&reason)) {
        *failure={step,reason,0x302000,0,0};
        return r;
    }
    env_.vm.policy(env_.vm.cookie,result);
    return kIOReturnSuccess;
}
void A830SelfTest::timestamps(uint64_t *cp,uint64_t *ao) {hit("A830SelfTest::timestamps");*cp=7;*ao=9;}
void A830SelfTest::record(const A830SelfTestReport &report)
{
    hit("A830SelfTest::record");
    Adreno830Status &s=adreno830_status;
    s.aux[0]=report.readback|uint64_t(report.wake_us)<<32;
    s.aux[1]=report.irq_count;
    s.aux[2]=uint64_t(report.coherence.v4&3)|uint64_t(report.coherence.v9a&3)<<2|uint64_t(report.coherence.v9b&3)<<4|
              uint64_t(report.coherence.v9c&3)<<6;
    s.aux[3]=report.cp_counter;
    s.aux[4]=report.ao_counter;
    s.aux[5]=report.scratch|uint64_t(report.fence)<<32;
    s.coh_limit=report.coherence.limit;
    /* The real record publishes the verdict page (before S9's switch clears aux); the double mirrors it so the
     * overlay sees the S8 row exactly where production puts it. */
    adreno830_status_publish();
}
IOReturn NativeAdrenoTimer::attach(const NativeAdrenoTimeIo *io,uint32_t source)
{
    CHECK(io && io->read32 && source==NativeAdrenoTimeGmu);
    io_=*io;attached_=true;
    return hit("NativeAdrenoTimer::attach");
}
IOReturn NativeAdrenoTimer::read(uint64_t *ticks) const {*ticks=0x100000003ull;return kIOReturnSuccess;}
uint32_t NativeAdrenoTimer::gmuLowOffset() {return 0x47100;}

/* Publication, power state, recovery, DCVS. */
NativeAdrenoSubmit::~NativeAdrenoSubmit()=default; // The attach double never allocates recovery history.
IOReturn NativeAdrenoSubmit::attach(NativeAdrenoVm *vm,A830Rings *rings) {CHECK(vm && rings);return hit("NativeAdrenoSubmit::attach");}
bool NativeAdrenoSubmit::hasCancelledJobs() {return false;}
uint32_t NativeAdrenoSubmit::standing() {return 77;}
/* W-097: the scratch page's CP timing slots, bound right after attach; not a step of its own (no hit). */
void NativeAdrenoSubmit::attachTiming(const volatile uint32_t *slots) {CHECK(slots);}
static NativeAdrenoAbiDeviceInfo publishedInfo;
static const A830GpuClock *publishedClock;
static uint32_t publishedOutputBits,publishedInputBits;
extern "C" IOReturn native_adreno_publish(NativeAdrenoVm *vm,NativeAdrenoSubmit *submit,A830Rings *rings,
    const NativeAdrenoRingClock *clock,const A830GpuClock *gpu_clock,const NativeAdrenoAbiDeviceInfo *info,uint32_t input_bits,
    uint32_t output_bits)
{
    /* The input size follows the aperture the context built: 34 bits for the 16 GiB one, else 32 (macOS: the SMMU's, 48). */
    CHECK(vm && submit && rings && clock && clock->now_us && gpu_clock && info &&
          input_bits==(info->va_start+info->va_size>0x400000000ull?48u:info->va_start+info->va_size>0x100000000ull?34u:32u));
    /* A program may ask for the time as soon as it can open the device. */
    CHECK(gpu_clock->paired());publishedClock=gpu_clock;
    publishedInfo=*info;publishedOutputBits=output_bits;publishedInputBits=input_bits;
    return hit("native_adreno_publish");
}
extern "C" void native_adreno_device_lost(uint32_t reason) {CHECK(reason==A830ReasonPublish);hit("native_adreno_device_lost");}
extern "C" void native_adreno_recovery_begin(void) {hit("native_adreno_recovery_begin");}
extern "C" void native_adreno_recovery_end(bool recovered,uint8_t,const A830HangSnapshot *) {hit(recovered?"native_adreno_recovery_end(ok)":"native_adreno_recovery_end(lost)");}
extern "C" uint32_t native_adreno_recovery_plan(bool,uint32_t *,uint32_t) {hit("native_adreno_recovery_plan");return 0;}
extern "C" void native_adreno_retire_completed(void) {hit("native_adreno_retire_completed");}
/* The CB0 faults the publish shell got: far, completed, issued and sampled as passed. */
static std::vector<A830SmmuFault> faultsNoted;
/* The persistent log: off, as without BootProgress, until a test turns it on. test_a830trace.cpp, which includes this file without running its main, has its own. */
static int logOn;
static std::vector<std::string> logLines;
#ifndef main
extern "C" int boot_progress_trace_enabled(void) {return logOn;}
extern "C" void boot_progress_trace(const char *text) {logLines.push_back(text);}
#endif
extern "C" void native_adreno_note_page_fault(const A830SmmuFault &fault)
{
    faultsNoted.push_back(fault);
}
extern "C" uint32_t native_adreno_coherent_imports(void) {return 1;}
#ifdef ADRENO830_MACOS
/* UniXNU-piano (2026-11-21): the GPU bank's fault lines go to the event lines (boot_progress_gpu_event) whatever the diagnostic mode, each
 * with its detail (native_adreno_note_fault_detail, the publish shell's). */
static std::vector<std::string> eventLines;
static std::vector<NativeAdrenoFaultDetail> detailsNoted;
extern "C" void boot_progress_gpu_event(const char *text) {eventLines.push_back(text);}
extern "C" void native_adreno_note_fault_detail(const NativeAdrenoFaultDetail *detail) {detailsNoted.push_back(*detail);}
#endif
static A830PowerState *powerStateSeen;
IOReturn A830PowerState::init(const A830PowerConfig &config,const A830PowerIo &io,const A830PowerEnv &env,const A830PowerOps &ops)
{
#ifdef ADRENO830_MACOS
    CHECK((config.slumber==A830SlumberOff || testIdle.mode>=2) && io.read32 && env.lock && env.startThread);
#else
    CHECK(config.slumber==A830SlumberOff && io.read32 && env.lock && env.startThread);
#endif
    CHECK(ops.cxPowerOn && ops.cxPowerOff && ops.smmuRestore && ops.cxTimerSeed && ops.gmuStart && ops.gmuForceOff &&
          ops.rsccSleep && ops.oobSet && ops.oobClear && ops.hfiSend && ops.cpStart && ops.secureResume && ops.irqEnable &&
          ops.lastSubmitted && ops.retired);
    env_=env;powerOps=ops;powerConfig=config;powerStateSeen=this;
    return hit("A830PowerState::init");
}
void A830PowerState::start(uint8_t level,uint8_t bus)
{
    powerLevel=level;powerBus=bus;powerStarted=true;
    __atomic_store_n(&ifpcActive_,powerConfig.ifpc,__ATOMIC_RELEASE);
    hit("A830PowerState::start");
}
static void (*powerSink)(void *,uint8_t,uint64_t);   /* UniXNU-piano: the orchestrator's fault sink, for the suspend's cases */
void A830PowerState::setFaultSink(void (*sink)(void *,uint8_t,uint64_t),void *) {CHECK(sink);powerSink=sink;}
/* The GMU AO counter read (timeRead) holds the GPU awake through the power state, which the S0-S10 doubles never start. */
/* UniXNU-piano (2026-12-09, UCHE client of a fault): the fault detail's GX window. No power state unless a case asks (fakeGx), and then
 * accessBegin is granted or refused (gxRefused) as the case says. */
static bool fakeGx,gxRefused;
static unsigned gxBegins,cxEnds,powerAcquires;
static A830PowerState fakePowerState;
extern "C" A830PowerState *adreno830_power_state(void) {return fakeGx?&fakePowerState:nullptr;}
IOReturn A830PowerState::acquire() {++powerAcquires;return kIOReturnSuccess;}
IOReturn A830PowerState::wake(A830WakeReason) {hit("A830PowerState::wake");return kIOReturnSuccess;}   /* piano-dark-idle's lit wake */
void A830PowerState::release() {}
#ifdef ADRENO830_MACOS
/* UniXNU-piano (A830Suspend.h): the gate of the real class (its own test: test_a830suspend), as each case asks. */
static IOReturn suspendResult,resumeResult;
static A830PowerState::SuspendInfo suspendInfo;
static uint32_t suspendWaitUs;
IOReturn A830PowerState::suspend(uint32_t waitUs,SuspendInfo *info)
{
    suspendWaitUs=waitUs;
    if(info)*info=suspendInfo;
    hit("A830PowerState::suspend");
    if(suspendResult==kIOReturnSuccess)__atomic_store_n(&suspended_,true,__ATOMIC_SEQ_CST);
    return suspendResult;
}
IOReturn A830PowerState::resume(bool wakeNow,uint32_t *wakeUs)
{
    hit(wakeNow?"A830PowerState::resume(wake)":"A830PowerState::resume");
    __atomic_store_n(&suspended_,false,__ATOMIC_SEQ_CST);
    if(wakeUs)*wakeUs=wakeNow?2345:0;
    return resumeResult;
}
#endif
bool A830PowerState::accessBegin(bool) {++gxBegins;return !gxRefused;}
void A830PowerState::accessEnd(bool gx) {if(!gx)++cxEnds;}
IOReturn A830Recovery::init(const A830RecoveryConfig &config,const A830PowerIo &,const A830PowerEnv &,const A830PowerOps &,
                            const A830RecoveryOps &ops,A830PowerState *power)
{
    CHECK(config.enabled && power && ops.gate && ops.irqRestore && ops.readPipe && ops.snapshot && ops.plan && ops.cancelledJobs && ops.overdue);
    recoveryOps=ops;
    return hit("A830Recovery::init");
}
void A830Recovery::closeQualification(uint8_t) {}
void A830Recovery::requestQualificationLow(uint32_t,uint64_t,bool) {}
uint32_t A830HangSnapshot::clientExitFaultFence() const {return 0;}
int Sm8750TsensReadGpu(const Sm8750TsensIo *,Sm8750TsensSample *out) {*out={};return Sm8750TsensNoData;}
void Sm8750TsensZonesFilter(Sm8750TsensZones *,uint64_t,const Sm8750TsensSample *in,Sm8750TsensSample *out) {*out=*in;out->excluded=0;}   // gpu-thermal-latch: pass-through double
static bool reportPends;   /* UniXNU-piano: a report leaves the recovery pending (A830Recovery::pending), as the real one does */
void A830Recovery::report(uint8_t cause,uint64_t)
{
    recoveredCause=cause;hit("A830Recovery::report");
    if(reportPends)__atomic_store_n(&pendingCause_,cause,__ATOMIC_RELEASE);
}
IOReturn A830Recovery::recover(uint8_t cause,uint64_t) {recoveredCause=cause;return hit("A830Recovery::recover");}
bool A830Recovery::readIbs(uint8_t,A830IbState *out) const {if(out)*out={};return !hit("A830Recovery::readIbs");}
IOReturn A830Dcvs::init(const A830DcvsConfig &config,const A830DcvsTable &table,const A830PowerIo &,const A830PowerEnv &,
                        const A830DcvsOps &ops,A830PowerState *power,A830Recovery *recovery,const Sm8750TsensIo *)
{
    CHECK(table.levels && table.count && table.ddrLevels==12 && ops.perfVote && ops.hostDdr && power && recovery);
    floor_=1;
    while(floor_<table.count && table.levels[floor_-1].khz<config.minMhz*1000u)++floor_;
    lastDcvs=config;lastDcvsOps=ops;
    return hit("A830Dcvs::init");
}
IOReturn A830Dcvs::start() {return hit("A830Dcvs::start");}
static bool parkRequested;
extern "C" bool adreno830_dcvs_park_requested() {return parkRequested;}
extern "C" size_t adreno830_gpu_state(char *out,size_t size);

/* ---- The board ------------------------------------------------------------------------------------------------- */
static std::vector<uint8_t> images[4];
static void pin(Adreno830Firmware &firmware,const std::vector<uint8_t> &bytes)
{
    firmware.bytes=bytes.data();firmware.length=bytes.size();
    NativeAdrenoSha256::hash(bytes.data(),bytes.size(),firmware.sha256);
}
static const Adreno830Level common[11]={
    {160000,0x32,2,2,2,0,0},{222000,0x34,2,2,2,0,0},{342000,0x38,2,3,3,0,0},{389000,0x3c,2,4,6,0,0xc8285ffd},
    {443000,0x40,2,4,6,0,0xc02e5ffd},{525000,0x50,2,4,6,0,0xc02e5ffd},{607000,0x80,4,6,8,0,0xa82e5ffd},
    {660000,0x90,4,6,8,0,0x882c5ffd},{734000,0xc0,6,8,10,0,0xa82a5ffd},{832000,0xe0,7,10,10,0,0x882a5ffd},
    {900000,0x100,7,10,10,0,0x882a5ffd}};
static const uint32_t ddr[12]={0,781250,2136718,5285156,6074218,6671875,8171875,10687500,12449218,14398437,16500000,18597656};
/* The 13T board of ARCHITECTURE 3.2 / 3.5 (all six bins carry the common table here; S0 only checks their shape). The
 * checks written for the design run the design profile (pagani-gpu-profile=0); the annibale ones (the boot default) ask
 * for it. */
static Adreno830Board board13t(uint32_t profile=A830ProfileDesign)
{
    Adreno830Board b={};
    b.magic=Adreno830BoardMagic;b.version=Adreno830BoardVersion;
    b.gpu={0x3d00000,0x40000};b.rscc={0x3d50000,0x10000};b.cx_dbgc={0x3d61000,0x3000};b.cx_misc={0x3d9e000,0x2000};
    b.gmu={0x3d37000,0x68000};b.gmu_ao={0x3d40000,0x10000};b.gpucc={0x3d90000,0x9800};b.gcc={0x100000,0x1f4200};
    b.smmu={0x3da0000,0x40000};b.cmd_db={0x81c60000,0x20000};b.smem={0x81d00000,0x200000};b.zap={0x9b09a000,0x2000};
    b.qfprom={0x221c8000,0x1000};b.rsc_drv2={0x16520000,0x10000};
    b.aoss_msgram={0xc300000,0x400};b.ipcc={0x406000,0x1000};b.tsens_tm={0xc22a000,0x1ff};
    b.chip_id=0x44050001;b.soc_id=618;
    b.irq_gpu=332;b.irq_cx_host=112;b.irq_hfi=336;b.irq_gmu=337;b.irq_smmu_global=706;
    for(unsigned i=0;i<4;++i)b.irq_smmu_cb[i]=710+i;
    b.irq_scm_waitq=994;
    b.sid_gpu=0;b.sid_lpac=1;b.sid_gmu=5;b.slot_gpu=0;b.slot_lpac=3;b.slot_gmu=1;b.cb_gpu=0;b.cb_gmu=2;
    b.smmu_actlr=0x303;b.qfprom_speedbin_offset=0x138;b.speedbin_bits=9;
    for(unsigned i=0;i<6;++i) {b.levels[i]=common;b.level_count[i]=11;b.initial_level[i]=9;}
    b.bin_speed[0]=0xbe;b.common_level_count=11;
    b.ddr_kbps=ddr;b.ddr_levels=12;b.cnoc_levels[1]=100;b.gmu_khz[0]=500000;b.gmu_khz[1]=650000;b.gmu_vlvl[0]=0x40;b.gmu_vlvl[1]=0x80;
    b.ubwc_mode=5;b.highest_bank_bit=16;b.min_access_length=32;
    pin(b.gmu_fw,images[0]);pin(b.sqe_fw,images[1]);pin(b.aqe_fw,images[2]);pin(b.zap_fw,images[3]);
    Adreno830KnobDefaults(&b.knobs);
    b.knobs.actlr=b.smmu_actlr;
    b.knobs.profile=profile;
    return b;
}

static IOReturn run(const Adreno830Board *board)
{
    adreno830_start_reset();
    adreno830_set_os(&hostOs);
    overlay.clear();history.clear();trace.clear();counts.clear();ddrVotes.clear();windows.clear();
    std::memset(smmuRegs,0,sizeof smmuRegs);
    powerStarted=false;powerOps={};powerConfig=A830PowerConfig();recoveryOps={};lastEnv={};lastDcvs=A830DcvsConfig();lastDcvsOps={};publishedInfo={};
    recoveredCause=0;profileAtVotes=0xff;startLevel=startBus=powerLevel=powerBus=0;a830_selftest_last={};cpHealth={};
    irqOwnMask=0xdead;irqSeen=nullptr;
    smmuConfigSeen={};faultsToDrain.clear();faultsNoted.clear();hostEntered=nullptr;
    return adreno830_start(board);
}
#ifdef ADRENO830_MACOS
static void test_ddr_needs_during_host_bringup()
{
    Adreno830Board board=board13t();
    testIdle=A830IdleConfig{};
    testIdle.mode=2;
    board.knobs.ddr_floor=7;   /* exercise S5 as well as S10 */
    checkedMutexAllocs=0;
    checkHostVotesLock=true;
    ioScript.rails=[](const Sm8750RpmhIo *) {CHECK(hostVotesLocked);};
    ioScript.cn0=[](const Sm8750RpmhIo *) {CHECK(hostVotesLocked);};
    ioScript.ddr=[](const Sm8750RpmhIo *,uint32_t) {CHECK(hostVotesLocked);};
    ioScript.power=[](const Sm8750GpuPowerIo *,Sm8750GpuPowerTrace *,bool on) {
        if(on) {
            CHECK(!hostVotesLocked);
            /* S1 initialized the host, but S2 has yet to send the first DDR vote. */
            CHECK(adreno830_pcie_ddr_floor(9000000)==kIOReturnNotReady);
            CHECK(adreno830_rpmh_host()->clients_ddr.peak_kbps==9000000);
        }
    };
    ioScript.smmu=[](const ArmSmmu4KIo *,const char *call,unsigned) {
        if(!std::strcmp(call,"survey")) {
            /* S2's boot vote is already applied, while S8 has yet to bind the power state. */
            CHECK(adreno830_pcie_ddr_floor(9500000)==kIOReturnSuccess);
            CHECK(adreno830_rpmh_host()->clients_ddr.peak_kbps==9500000);
        }
    };
    CHECK(run(&board)==kIOReturnSuccess);
    CHECK(!hostVotesLocked && adreno830_rpmh_host()->clients_ddr.peak_kbps==9500000 &&
          adreno830_rpmh_host()->ddr_kbps==9500000 && ddrVotes.size()==3);
    CHECK(adreno830_pcie_ddr_floor(9500000)==kIOReturnSuccess && !hostVotesLocked);
    ioScript={};
    checkHostVotesLock=false;
    testIdle=A830IdleConfig{};
    std::printf("test_ddr_needs_during_host_bringup: passed\n");
}

static void test_ddr_needs_beside_the_gpu()
{
    testIdle=A830IdleConfig{};testIdle.mode=1;testIdle.liveVotes=A830IdleVotesDdr;
    testDisplayDdr=true;
    Adreno830Board board=board13t();
    board.knobs.ddr_floor=5;
    CHECK(run(&board)==kIOReturnSuccess);
    const uint32_t gpu=adreno830_ddr_kbps(5),wlan=9000000,video=6030000,display=4257792;
    Sm8750RpmhHost *host=adreno830_rpmh_host();
    auto tick=lastDcvsOps.idleTick;
    constexpr uint64_t start=1000000000ull,second=1000000000ull;
    CHECK(tick && host->ddr_want_kbps==gpu);
    CHECK(adreno830_display_scanout(120)==0 && host->display_ddr.avg_kbps==3280896);
    CHECK(adreno830_pcie_ddr_floor(wlan)==0 && host->ddr_kbps==wlan);
    CHECK(host->ddr_avg_kbps==3280896+A830PcieDdrAvgKbps);
    CHECK(adreno830_video_ddr_floor(video)==0 && host->ddr_kbps==wlan && host->ddr_avg_kbps==3280896+A830PcieDdrAvgKbps+video);
    CHECK(adreno830_display_scanout(0)==0 && !host->display_ddr.peak_kbps && host->ddr_kbps==wlan &&
          host->ddr_avg_kbps==A830PcieDdrAvgKbps+video);
    CHECK(adreno830_pcie_ddr_floor(0)==0 && host->clients_ddr.peak_kbps==video && host->ddr_kbps==gpu &&
          host->ddr_avg_kbps==video);
    CHECK(adreno830_pcie_ddr_floor(wlan)==0 && adreno830_video_ddr_floor(0)==0 && host->ddr_kbps==wlan);
    tick(nullptr,start,true,start);
    tick(nullptr,start+second,true,start);
    CHECK(host->ddr_want_kbps==0 && host->ddr_kbps==wlan);
    CHECK(adreno830_display_scanout(60)==0 && host->display_ddr.avg_kbps==1640448 && host->ddr_kbps==wlan);
    adreno830_initial_display_scanout(120);  /* A startup snapshot must not supersede a direct report. */
    CHECK(host->display_ddr.avg_kbps==1640448);
    CHECK(adreno830_pcie_ddr_floor(0)==0 && host->ddr_kbps==display && host->ddr_want_kbps==0);
    A830IdleVotesState state{};
    adreno830_idle_votes_state(&state);
    CHECK(state.ddrLevel==3 && state.displayAvgKbps==1640448 && state.displayPeakKbps==display);
    CHECK(adreno830_display_scanout(0)==0 && host->ddr_kbps==0);
    ddrFailKbps=display;
    CHECK(adreno830_display_scanout(120)==-1 && host->ddr_retry && host->ddr_kbps==0);
    ddrFailKbps=0;
    CHECK(tick(nullptr,start+2*second,true,start)==0 && host->ddr_kbps==display && !host->ddr_retry);
    CHECK(host->display_ddr.avg_kbps==3280896 && host->ddr_want_kbps==0);
    /* A need the DRAM did not take is the sender's error and stays: the DCVS thread sends it. */
    ddrFailKbps=wlan;
    CHECK(adreno830_pcie_ddr_floor(wlan)==kIOReturnIOError && host->ddr_kbps==display && host->ddr_retry);
    CHECK(tick(nullptr,start+2*second+1,true,start)==start+2*second+1+200000000u && host->ddr_kbps==display);
    ddrFailKbps=0;
    CHECK(tick(nullptr,start+3*second,true,start)==0 && host->ddr_kbps==wlan && host->display_ddr.avg_kbps==3280896 &&
          host->clients_ddr.avg_kbps==A830PcieDdrAvgKbps);
    /* So does the end of one. */
    ddrFailKbps=display;
    CHECK(adreno830_pcie_ddr_floor(0)==kIOReturnIOError && host->ddr_kbps==wlan);
    ddrFailKbps=0;
    CHECK(tick(nullptr,start+3*second+1,true,start)==0 && host->ddr_kbps==display && host->display_ddr.avg_kbps==3280896);
    CHECK(adreno830_pcie_ddr_floor(gpu)==0);
    tick(nullptr,start+3*second+2,false,start+3*second+2);
    CHECK(host->ddr_want_kbps==gpu && host->ddr_kbps==gpu);
    CHECK(adreno830_pcie_ddr_floor(0)==0 && host->ddr_kbps==gpu);

    CHECK(adreno830_votes_follow_cpu_set(0)==0 && adreno830_votes_follow_set(1)==0);
    lastDcvsOps.noteLevel(nullptr,0,0);
    tick(nullptr,start+4*second,true,start);
    adreno830_idle_votes_state(&state);
    CHECK(host->ddr_want_kbps==0 && state.ddrKbps==display && state.followReason==A830FollowDisplay && state.followDdrLevel==3);
    CHECK(adreno830_display_scanout(0)==0 && host->ddr_kbps==0);
    testDisplayDdr=false;
    testIdle=A830IdleConfig{};
    std::printf("test_ddr_needs_beside_the_gpu: passed\n");
}

/* Storage's need, a rate and no average (Linux ufs-qcom): its end takes nothing from Wi-Fi's, video's or the GPU's, theirs nothing from storage's. */
static void test_storage_ddr_need()
{
    constexpr uint32_t storage=5836800,wlan=2188800,video=6030000;
    testIdle=A830IdleConfig{};testIdle.mode=1;testIdle.liveVotes=A830IdleVotesDdr;
    Adreno830Board board=board13t();
    board.knobs.ddr_floor=5;
    CHECK(run(&board)==kIOReturnSuccess);
    Sm8750RpmhHost *host=adreno830_rpmh_host();
    const uint32_t gpu=adreno830_ddr_kbps(5);
    auto tick=lastDcvsOps.idleTick;
    constexpr uint64_t start=1000000000ull,second=1000000000ull;
    CHECK(host->ddr_want_kbps==gpu && gpu>storage);
    CHECK(adreno830_storage_ddr_floor(storage)==0 && host->ddr_kbps==gpu);
    const size_t sent=ddrVotes.size();
    CHECK(adreno830_storage_ddr_floor(0)==0 && adreno830_storage_ddr_floor(storage)==0 && ddrVotes.size()==sent);  /* under the GPU's: the same words */
    tick(nullptr,start,true,start);
    tick(nullptr,start+second,true,start);
    CHECK(!host->ddr_want_kbps && host->ddr_kbps==storage && !host->ddr_avg_kbps);   /* the GPU rests: storage's peak alone */
    CHECK(adreno830_pcie_ddr_floor(wlan)==0 && adreno830_storage_ddr_floor(storage)==0 && host->ddr_kbps==storage &&
          host->ddr_avg_kbps==A830PcieDdrAvgKbps);
    CHECK(adreno830_storage_ddr_floor(0)==0 && host->ddr_kbps==wlan);       /* storage's end leaves Wi-Fi's */
    CHECK(adreno830_storage_ddr_floor(storage)==0 && adreno830_pcie_ddr_floor(0)==0 && host->ddr_kbps==storage);
    CHECK(adreno830_video_ddr_floor(video)==0 && host->ddr_kbps==video);
    CHECK(adreno830_storage_ddr_floor(0)==0 && host->ddr_kbps==video);
    CHECK(adreno830_storage_ddr_floor(storage)==0 && adreno830_video_ddr_floor(0)==0 && host->ddr_kbps==storage);
    CHECK(adreno830_storage_ddr_floor(0)==0 && !host->clients_ddr.peak_kbps && !host->ddr_kbps && !host->ddr_avg_kbps);
    testIdle=A830IdleConfig{};
    std::printf("test_storage_ddr_need: passed\n");
}

/* Video closes and the write that takes its need away does not complete: video asks nothing more, so the DCVS thread sends it. */
static void test_failed_client_release()
{
    testIdle=A830IdleConfig{};testIdle.mode=1;testIdle.follow=1;testIdle.followCpuMhz=0;
    testDisplayDdr=true;
    Adreno830Board board=board13t();
    CHECK(run(&board)==kIOReturnSuccess);
    Sm8750RpmhHost *host=adreno830_rpmh_host();
    auto tick=lastDcvsOps.idleTick;
    constexpr uint64_t ms=1000000ull,t=5000*ms;
    constexpr uint32_t video=6030000,display=4257792;
    CHECK(adreno830_display_scanout(120)==0 && tick(nullptr,t,true,t)==0 && host->ddr_kbps==display);
    CHECK(adreno830_video_ddr_floor(video)==0 && host->ddr_kbps==video);
    ddrFailKbps=display;
    const unsigned wakes=hostWakes;
    CHECK(adreno830_video_ddr_floor(0)==kIOReturnIOError && host->ddr_kbps==video && host->ddr_retry);
    CHECK(hostWakes==wakes+1);                       /* the thread may sleep with the GPU */
    ddrFailKbps=0;
    CHECK(tick(nullptr,t+10*ms,true,t)==0 && host->ddr_kbps==display && host->ddr_avg_kbps==3280896 && !host->ddr_retry);
    /* A rise by another owner in between carries everything asked: nothing of the failed write is left. */
    CHECK(adreno830_video_ddr_floor(video)==0);
    ddrFailKbps=display;
    CHECK(adreno830_video_ddr_floor(0)==kIOReturnIOError);
    ddrFailKbps=0;
    CHECK(adreno830_storage_ddr_floor(5836800)==0 && host->ddr_kbps==5836800 && host->ddr_avg_kbps==3280896 && !host->ddr_retry);
    CHECK(adreno830_storage_ddr_floor(0)==0 && host->ddr_kbps==display);
    testDisplayDdr=false;
    testIdle=A830IdleConfig{};
    std::printf("test_failed_client_release: passed\n");
}

/* The GPU's work in the host's word (gpu-votes-follow): its average beside the display's, video's and storage's; the GMU votes its peak.
 * A higher DDR level is asked at once, a lower one or no work after 64 ms; a suspend takes it away and the first window brings it back. */
static void test_gpu_average()
{
    testIdle=A830IdleConfig{};testIdle.mode=1;testIdle.follow=1;testIdle.followCpuMhz=0;
    testDisplayDdr=true;
    Adreno830Board board=board13t();
    CHECK(run(&board)==kIOReturnSuccess);
    Sm8750RpmhHost *host=adreno830_rpmh_host();
    auto tick=lastDcvsOps.idleTick;auto note=lastDcvsOps.noteLevel;
    constexpr uint64_t ms=1000000ull;
    uint64_t t=5000*ms;
    auto window=[&] {t+=10*ms;return tick(nullptr,t,false,t);};       /* the DCVS thread's next look */
    constexpr uint32_t full=18597656,display=3280896,video=6030000;     /* the top bus level's rate, a quarter of it on four channels */
    CHECK(adreno830_display_scanout(0)==0);
    note(nullptr,11,0);
    CHECK(tick(nullptr,t,false,t)==0 && !host->ddr_kbps && !host->ddr_avg_kbps);
    note(nullptr,11,full);
    CHECK(window()==0 && !host->ddr_kbps && host->ddr_avg_kbps==full);
    A830IdleVotesState state{};
    adreno830_idle_votes_state(&state);
    CHECK(state.gpuAvgKbps==full && state.avgKbps==full && state.followReason==A830FollowGpu && state.followDdrLevel==3);
    unsigned sent=called("Sm8750RpmhHostDdr");
    for(const uint32_t work : {18000000u,17000000u,18500000u}) {        /* the same DDR level: no write per window */
        note(nullptr,11,work);
        CHECK(window()==0 && called("Sm8750RpmhHostDdr")==sent);
    }
    /* Video and the display at once: together they need more of a channel than any of them states as its peak. */
    note(nullptr,11,full);
    CHECK(adreno830_display_scanout(120)==0 && adreno830_video_ddr_floor(video)==0 && window()==0);
    CHECK(host->ddr_avg_kbps==full+display+video && host->ddr_kbps==video && host->ddr_avg_kbps/4>host->ddr_kbps);
    CHECK(adreno830_storage_ddr_floor(5836800)==0 && host->ddr_avg_kbps==full+display+video);
    CHECK(adreno830_storage_ddr_floor(0)==0 && host->ddr_avg_kbps==full+display+video);
    /* The thermal ceiling: less is asked once it has held for 64 ms, and a busy window in between starts that again. */
    sent=called("Sm8750RpmhHostDdr");
    note(nullptr,1,2136718);
    t+=10*ms;
    CHECK(tick(nullptr,t,false,t)==t+64*ms && tick(nullptr,t+40*ms,false,t)==t+64*ms);
    note(nullptr,11,full);
    CHECK(tick(nullptr,t+50*ms,false,t)==0);
    note(nullptr,1,2136718);
    t+=60*ms;
    CHECK(tick(nullptr,t,false,t)==t+64*ms && tick(nullptr,t+63*ms,false,t)==t+64*ms && called("Sm8750RpmhHostDdr")==sent);
    CHECK(tick(nullptr,t+64*ms,false,t)==0 && host->ddr_avg_kbps==2136718+display+video);
    /* No work leaves nothing behind, also under a peak that hides it. */
    note(nullptr,0,0);
    t+=100*ms;
    CHECK(tick(nullptr,t,true,t)==t+64*ms && tick(nullptr,t+64*ms,true,t)==0 && host->ddr_avg_kbps==display+video);
    CHECK(adreno830_video_ddr_floor(0)==0 && host->ddr_avg_kbps==display);
    /* Suspend and resume. */
    note(nullptr,11,full+4*4257792);
    t+=100*ms;
    CHECK(tick(nullptr,t,false,t)==0 && host->gpu_avg_kbps==full+4*4257792);
    A830SuspendConfig config;config.enabled=true;
    A830SuspendReport report{};
    CHECK(adreno830_suspend_gpu(100,&report)==kIOReturnSuccess && adreno830_suspend_votes(A830ScanoutRunning,&config,&report)==kIOReturnSuccess);
    CHECK(!host->gpu_avg_kbps && host->ddr_avg_kbps==display);
    CHECK(adreno830_resume_votes(&report)==kIOReturnSuccess && host->ddr_avg_kbps==display);
    CHECK(adreno830_resume_gpu(false,&report,nullptr)==kIOReturnSuccess);
    CHECK(window()==0 && host->ddr_avg_kbps==full+4*4257792+display);
    /* The switch off: the boot's vote, without the average. */
    CHECK(adreno830_votes_follow_set(0)==0);
    (void)window();
    CHECK(!host->gpu_avg_kbps && host->ddr_avg_kbps==display);
    CHECK(adreno830_display_scanout(0)==0);
    testDisplayDdr=false;
    testIdle=A830IdleConfig{};
    std::printf("test_gpu_average: passed\n");
}

static void test_ddr_needs_across_suspend()
{
    Adreno830Board board=board13t();
    CHECK(run(&board)==kIOReturnSuccess);
    const uint32_t lit=adreno830_ddr_kbps(5),wlan=9000000;
    Sm8750RpmhHost *host=adreno830_rpmh_host();
    CHECK(lastDcvsOps.hostDdr(nullptr,lit)==kIOReturnSuccess && adreno830_pcie_ddr_floor(wlan)==0);
    A830SuspendConfig config;config.enabled=true;
    A830SuspendReport report{};
    CHECK(adreno830_suspend_gpu(100,&report)==kIOReturnSuccess);
    ddrVotes.clear();
    CHECK(adreno830_suspend_votes(A830ScanoutStopped,&config,&report)==kIOReturnSuccess);
    CHECK(!host->ddr_want_kbps && report.ddrAfter==wlan && ddrVotes.empty());
    CHECK(adreno830_resume_votes(&report)==kIOReturnSuccess && host->ddr_want_kbps==lit && ddrVotes.empty());
    CHECK(adreno830_resume_gpu(false,&report,nullptr)==kIOReturnSuccess);
    CHECK(adreno830_pcie_ddr_floor(0)==0 && ddrVotes==std::vector<uint32_t>({lit}));
    std::printf("test_ddr_needs_across_suspend: passed\n");
}

static void test_display_wake_after_presleep_snapshot()
{
    testDisplayDdr=true;
    Adreno830Board board=board13t();
    CHECK(run(&board)==kIOReturnSuccess);
    Sm8750RpmhHost *host=adreno830_rpmh_host();
    CHECK(lastDcvsOps.hostDdr(nullptr,0)==kIOReturnSuccess);
    A830SuspendConfig config;config.enabled=true;
    A830SuspendReport report{};
    CHECK(adreno830_suspend_gpu(100,&report)==kIOReturnSuccess);
    CHECK(adreno830_display_scanout(0)==0 && host->ddr_kbps==0);

    // PreSleep has observed stopped INTFs. The slice worker unwinds a late sleep before PreSleep takes HostVotes.
    const uint8_t snapshot=A830ScanoutStopped;
    CHECK(adreno830_display_scanout(120)==0 && host->ddr_kbps==4257792);
    CHECK(adreno830_suspend_votes(snapshot,&config,&report)==kIOReturnSuccess);
    CHECK(report.ddrAfter==4257792 && host->display_ddr.avg_kbps==3280896);
    CHECK(adreno830_resume_votes(&report)==kIOReturnSuccess && report.ddrAfter==4257792);
    CHECK(adreno830_resume_gpu(false,&report,nullptr)==kIOReturnSuccess);
    CHECK(adreno830_display_scanout(0)==0 && host->ddr_kbps==0);
    testDisplayDdr=false;
    std::printf("test_display_wake_after_presleep_snapshot: passed\n");
}
#endif
static bool getter(void *cookie,const char *name,uint32_t *value)
{
    auto *table=static_cast<std::map<std::string,uint32_t> *>(cookie);
    auto at=table->find(name);
    if(at==table->end())return false;
    *value=at->second;return true;
}

static Adreno830Board androidCurveBoard(Adreno830Level (&full)[14])
{
    Adreno830Board board=board13t();
    for(unsigned i=0;i<14;++i) {
        full[i]=common[i<11?i:10];
        full[i].khz=Adreno830FulloppMhz[i+1]*1000u;
    }
    board.levels[2]=full;board.level_count[2]=14;board.bin_speed[2]=0xe8;
    std::map<std::string,uint32_t> args;
    for(const auto &entry:pianogpu::kAndroidCurve) {
        std::string name=entry.name;
        name.replace(0,5,"pagani");
        args.emplace(name,entry.value);
    }
    Adreno830ParseKnobs(&board,getter,&args);
    return board;
}

static void testQualifiedHfi()
{
    Adreno830Level full[14];
    Adreno830Board board=androidCurveBoard(full);
    speedBin=0xe8;
#ifdef ADRENO830_MACOS
    const A830IdleConfig savedIdle=testIdle;
    testIdle.mode=1;testIdle.activeMin=true;
#endif
    CHECK(adreno830_qualification_top(&board)==14);
    CHECK(run(&board)==kIOReturnSuccess && adreno830_running() && called("start-linux-votes")==1 && called("start-before-oob")==1);
    CHECK(lastDcvs.qualificationR3b && lastDcvs.minMhz==342 && lastDcvs.maxMhz==1100 && lastDcvs.acd);
#ifdef ADRENO830_MACOS
    CHECK(lastDcvs.activeIdleMin);
#endif
    char state[768];
    adreno830_gpu_state(state,sizeof state);
    CHECK(std::strstr(state,"hfi_dep=linux hfi_fallbacks=0"));
    CHECK(std::strstr(state,"thermal_hold=0 hold_reason=none faulted_zones=00 missing_zones=00 zone_episodes=0"));   // gpu-thermal-latch
    CHECK(std::strstr(state,"smmu_faults=0 recover_events=0 faults_terminated=0 recoveries=0 lost_events=0"));
    CHECK(lastThreadFn!=nullptr);
    stopQualOnSleep=true;clockUs+=2000000;lastThreadFn(nullptr);stopQualOnSleep=false;
    adreno830_gpu_state(state,sizeof state);
    CHECK(std::strstr(state,"floor=3 dcvs_floor=3 "));

    faults["A830Hfi::start"]={kIOReturnIOError,A830S5StepM1,A830ReasonHfiStatus,1};
    CHECK(run(&board)==kIOReturnSuccess && adreno830_running() && called("A830Gmu::coldBoot")==2 &&
          called("start-linux-votes")==1 && called("start-kgsl-votes")==1 && called("votes-full")==2);
    CHECK(position("start-linux-votes")<position("force-off-strict") &&
          position("force-off-strict")<position("A830Gmu::gxOffProven") &&
          position("A830Gmu::gxOffProven")<position("start-kgsl-votes") &&
          position("start-kgsl-votes")<position("A830Cp::startRing"));
    CHECK(lastDcvs.qualificationR3b && lastDcvs.minMhz==342 && lastDcvs.maxMhz==1100 && lastDcvs.acd);
    adreno830_gpu_state(state,sizeof state);
    CHECK(std::strstr(state,"hfi_dep=kgsl hfi_fallbacks=1"));
    uint16_t step=0;
    A830GmuStartArgs restart={};
    restart.level=1;restart.bus=2;
    CHECK(powerOps.gmuStart(powerOps.context,&restart,&step)==kIOReturnSuccess &&
          called("start-linux-votes")==1 && called("start-kgsl-votes")==2);

    faults["A830Gmu::gxOffProven"]={kIOReturnNotReady,0,0,0};
    CHECK(run(&board)==kIOReturnIOError && adreno830_status.step==A830GmuStepForceOff &&
          called("A830Gmu::coldBoot")==1 && !called("start-kgsl-votes") && !called("A830Cp::startRing"));
    adreno830_gpu_state(state,sizeof state);
    CHECK(std::strstr(state,"hfi_dep=none hfi_fallbacks=0"));
    faults.clear();

    faults["A830Hfi::start"]={kIOReturnTimeout,A830S5StepM1,A830ReasonTimeout,2};
    CHECK(run(&board)==kIOReturnSuccess && called("A830Gmu::coldBoot")==3 && called("hfi-linux")==1 && called("hfi-kgsl")==2 &&
          called("start-linux-votes")==2 && called("start-kgsl-votes")==1);
    faults["A830Hfi::start"]={kIOReturnIOError,A830S5StepM9,A830ReasonF2hError,1};
    CHECK(run(&board)==kIOReturnSuccess && called("A830Gmu::coldBoot")==2 && called("start-kgsl-votes")==1);
    faults["A830Hfi::start"]={kIOReturnIOError,A830S5StepM1,A830ReasonGmuHostResource,1};
    CHECK(run(&board)==kIOReturnIOError && adreno830_status.reason==A830ReasonGmuHostResource &&
          called("A830Gmu::coldBoot")==1 && !called("A830Gmu::forceOff") && !called("A830Cp::startRing"));
    faults.clear();
    faults["A830Hfi::init"]={kIOReturnNotReady,0,0,1};
    CHECK(run(&board)==kIOReturnNotReady && adreno830_status.step==A830S5StepHfiInit &&
          !called("A830Gmu::coldBoot") && !called("A830Cp::startRing"));
    faults.clear();

    board.knobs.hfi=2;
    CHECK(run(&board)==kIOReturnBadArgument && adreno830_status.step==A830S0StepVotes);

    // Explicit dcvs_min_mhz=222 on fullopp daily remains accepted with activeIdleMin and reports floor=3 (soft) vs dcvs_floor=2.
    board.knobs.hfi=1;board.knobs.dcvs_min_mhz=222;
    CHECK(run(&board)==kIOReturnSuccess && lastDcvs.minMhz==222);
#ifdef ADRENO830_MACOS
    CHECK(lastDcvs.activeIdleMin);
#endif
    stopQualOnSleep=true;clockUs+=2000000;lastThreadFn(nullptr);stopQualOnSleep=false;
    adreno830_gpu_state(state,sizeof state);
    CHECK(std::strstr(state,"floor=3 dcvs_floor=2 "));

    // On fullopp daily any other floor becomes the next level of the curve, 607 included (no residency qualification there).
    for(const auto &[asked,level]:{std::pair<uint32_t,uint8_t>{0,1},{1,1},{161,2},{223,3},{300,3},{343,4},{389,4},{390,5},{443,5},
                                   {500,6},{607,7},{608,8},{900,11},{1051,14},{1100,14}}) {
        board.knobs.dcvs_min_mhz=asked;
        CHECK(run(&board)==kIOReturnSuccess && adreno830_running() && lastDcvs.minMhz==Adreno830FulloppMhz[level]);
#ifdef ADRENO830_MACOS
        CHECK(lastDcvs.activeIdleMin==(level==2 || level==3));
#endif
        stopQualOnSleep=true;clockUs+=2000000;lastThreadFn(nullptr);stopQualOnSleep=false;
        adreno830_gpu_state(state,sizeof state);
        CHECK(std::strstr(state,(" dcvs_floor="+std::to_string(level)+" ").c_str()));
    }
    board.knobs.dcvs_min_mhz=1101;   // above the maximum: no level to round to
    CHECK(run(&board)==kIOReturnBadArgument && adreno830_status.step==A830S0StepKnobs);

    board.qualification_fullopp=0;
    board.knobs.speedbin=0;board.knobs.acd=0;board.knobs.maxlevel=7;
    board.knobs.dcvs_min_mhz=160;board.knobs.dcvs_max_mhz=607;
    board.knobs.hfi=1;
    CHECK(adreno830_qualification_top(&board)==7);
    CHECK(run(&board)==kIOReturnSuccess && called("start-linux-votes")==1 && called("start-before-oob")==1);
    board.knobs.hfi=3;
    CHECK(run(&board)==kIOReturnBadArgument && adreno830_status.step==A830S0StepVotes);
#ifdef ADRENO830_MACOS
    testIdle=savedIdle;
#endif
    speedBin=0xbe;
    std::printf("PASS: qualified HFI votes, legacy fallback and restart, GX proof, queue fallback, fatal refusal and START order\n");
}

static void testIfpcFallback()
{
    for(const uint32_t profile:{uint32_t(A830ProfileDesign),uint32_t(A830ProfileAnnibale)}) {
        Adreno830Board board=board13t(profile);
        A830IfpcCounter counter{};
        for(const bool timeout:{false,true}) {
            faults["A830Hfi::start"]=timeout?
                Injected{kIOReturnTimeout,0x15,A830ReasonTimeout,1}:Injected{kIOReturnIOError,0x15,A830ReasonHfiStatus,1};
            CHECK(run(&board)==kIOReturnSuccess && adreno830_running() && called("native_adreno_publish")==1);
            CHECK(called("A830Gmu::coldBoot")==2 && called("A830Hfi::init")==2 && called("start-ifpc")==1);
            const long stop=position("A830Hfi::stop"),off=position("A830Gmu::forceOff");
            const long proof=position("A830Gmu::gxOffProven");
            const long rebuild=position("A830Hfi::init",proof+1);
            const long boot=position("A830Gmu::coldBoot",rebuild+1);
            CHECK(position("start-ifpc")<stop && stop<off && off<proof && proof<rebuild && rebuild<boot &&
                  boot<position("A830Gmu::oobSet"));
            CHECK(gmuIdleLevel==A830_GMU_RPMH_POWER_STATE_ACTIVE &&
                  gmuFenceRange==(profile==A830ProfileAnnibale?A830_AHB_FENCE_RANGE_LINUX:A830_AHB_FENCE_RANGE_KGSL));
            CHECK(!powerConfig.ifpc && !irqSeen->ifpc() && adreno830_ifpc_counter(&counter)==0 &&
                  !counter.active && !counter.negotiated && counter.fallbacks==1);
            CHECK(called("A830Gmu::oobSet")==1 && called("A830Gmu::oobClear")==unsigned(profile==A830ProfileDesign));
            faults.clear();
            uint16_t step=0;
            bool negotiated=true;
            A830GmuStartArgs args={2,2,powerConfig.ifpc,true,false,nullptr,nullptr,&negotiated};
            CHECK(powerOps.gmuStart(powerOps.context,&args,&step)==kIOReturnSuccess && !negotiated);
            CHECK(powerOps.cpStart(powerOps.context,&step)==kIOReturnSuccess &&
                  powerOps.secureResume(powerOps.context,&step)==kIOReturnSuccess && !irqSeen->ifpc());
            CHECK(powerOps.gmuForceOff(powerOps.context)==kIOReturnSuccess);
            args.rsccWake=false;
            CHECK(powerOps.gmuStart(powerOps.context,&args,&step)==kIOReturnSuccess && !negotiated);
            CHECK(powerOps.cpStart(powerOps.context,&step)==kIOReturnSuccess &&
                  powerOps.secureResume(powerOps.context,&step)==kIOReturnSuccess && !irqSeen->ifpc());
            CHECK(called("start-ifpc")==1 && adreno830_ifpc_counter(&counter)==0 && !counter.negotiated && counter.fallbacks==1);
        }
        faults["A830Hfi::start"]={kIOReturnTimeout,A830S5StepM1,A830ReasonTimeout,1};
        CHECK(run(&board)==kIOReturnSuccess && called("A830Gmu::forceOff")==1 && called("hfi-kgsl")==1 &&
              called("start-ifpc")==2 && powerConfig.ifpc && irqSeen->ifpc());
        CHECK(adreno830_ifpc_counter(&counter)==0 && counter.active && counter.negotiated && !counter.fallbacks);
        faults.clear();

        /* After an enabled boot, an unrelated restart failure leaves the mode intact. A subsequent M5 failure can fall back. */
        trace.clear();counts.clear();
        faults["A830Hfi::start"]={kIOReturnIOError,0x15,A830ReasonF2hError,1};
        uint16_t step=0;
        bool negotiated=true;
        A830GmuStartArgs args={2,2,true,true,false,nullptr,nullptr,&negotiated};
        CHECK(powerOps.gmuStart(powerOps.context,&args,&step)==kIOReturnIOError && step==0x15 &&
              negotiated && irqSeen->ifpc() && !called("A830Gmu::forceOff"));
        CHECK(adreno830_ifpc_counter(&counter)==0 && counter.negotiated && !counter.fallbacks);
        trace.clear();counts.clear();
        faults["A830Hfi::start"]={kIOReturnTimeout,0x15,A830ReasonTimeout,1};
        CHECK(powerOps.gmuStart(powerOps.context,&args,&step)==kIOReturnSuccess && !negotiated && !irqSeen->ifpc());
        CHECK(called("A830Gmu::coldBoot")==2 && called("start-ifpc")==1 &&
              adreno830_ifpc_counter(&counter)==0 && !counter.negotiated && counter.fallbacks==1);
        faults.clear();
    }

    Adreno830Board board=board13t(A830ProfileAnnibale);
    faults["A830Hfi::start"]={kIOReturnTimeout,0x15,A830ReasonTimeout,1};
    for(const char *block:{"cm3-reset-stuck","A830Gmu::gxOffProven"}) {
        faults[block]={kIOReturnNotReady,0,0,0};
        CHECK(run(&board)==kIOReturnIOError && adreno830_last_failure()->step==A830GmuStepForceOff &&
              called("A830Hfi::init")==1 && !called("native_adreno_publish"));
        faults.erase(block);
    }
    faults.clear();
    /* A GMU that does not answer a doorbell: a dropped fenced WPTR write while IFPC is negotiated makes the next start (the
     * recovery's) and every later one go without IFPC, counted as the boot's one fallback. A drop before IFPC was negotiated
     * changes nothing (there is no IFPC to leave). */
    {
        ringDroppedAtAttach=1;
        Adreno830Board doorbell=board13t(A830ProfileAnnibale);
        A830IfpcCounter counter{};
        CHECK(run(&doorbell)==kIOReturnSuccess && called("start-ifpc")==1 && powerConfig.ifpc && irqSeen->ifpc());
        CHECK(adreno830_ifpc_counter(&counter)==0 && counter.negotiated && !counter.fallbacks);
        for(unsigned start=0;start<2;++start) {
            trace.clear();counts.clear();
            uint16_t step=0;
            bool negotiated=true;
            A830GmuStartArgs args={2,2,true,true,false,nullptr,nullptr,&negotiated};
            CHECK(powerOps.gmuStart(powerOps.context,&args,&step)==kIOReturnSuccess && !negotiated && !called("start-ifpc") &&
                  called("A830Gmu::coldBoot")==1 && !irqSeen->ifpc());
            CHECK(adreno830_ifpc_counter(&counter)==0 && !counter.negotiated && counter.fallbacks==1);
        }
        ringDroppedAtAttach=0;
    }
    std::printf("PASS: IFPC M5 rejection and timeout fall back before publication, P1 and recovery starts retain off, "
                "unrelated HFI errors preserve IFPC, unsafe reset leaves HFI untouched, a dropped doorbell falls back once\n");
}

/* The module calls of each stage, in order, that a run must make (the injection points of the fault matrix). */
struct Point {const char *name;uint8_t stage;uint16_t step,reason;};
static const Point points[]={
    {"Sm8750CmdDbCopy",A830SInputs,A830S0StepCmdDb,A830ReasonCmdDb},
    {"Sm8750RpmhResourcesParse",A830SInputs,A830S0StepCmdDb,A830ReasonCmdDb},
    {"Sm8750SocInfoRead",A830SInputs,A830S0StepSocInfo,A830ReasonSocInfo},
    {"Sm8750GpuLevelsSelect",A830SInputs,A830S0StepLevelTable,A830ReasonArgument},
    {"A830Votes::build",A830SInputs,A830S0StepVotes,A830ReasonCmdDb},
    {"A830GmuFirmware::parse",A830SInputs,A830S0StepGmuImage,A830ReasonFirmware},
    {"Sm8750RpmhHostRails",A830SPower,A830S1StepRails,A830ReasonRpmh},
    {"Sm8750RpmhHostGx(on)",A830SPower,A830S1StepRails,A830ReasonRpmh},
    {"Sm8750GpuPowerOn",A830SPower,Sm8750GpuStepPll0,A830ReasonTimeout},
    {"Sm8750ScmGpuInitRegs",A830SSecureCx,A830S2StepInitRegs,A830ReasonSmc},
    {"Sm8750RpmhHostCn0",A830SSecureCx,A830S2StepCn0,A830ReasonRpmh},
    {"Sm8750RpmhHostDdr",A830SSecureCx,A830S2StepDdr,A830ReasonRpmh},
    {"A830SmmuBindMmio",A830SSmmu,A830S3StepIds,A830ReasonArgument},
    {"A830Smmu::init",A830SSmmu,A830S3StepIds,A830ReasonArgument},
    {"A830Smmu::survey",A830SSmmu,A830SmmuStepSlots,A830ReasonSmmuRoute},
    {"A830Smmu::resetBank(2)",A830SSmmu,A830SmmuStepReset|A830SmmuStepGmu,A830ReasonReadback},
    {"A830Smmu::resetBank(0)",A830SSmmu,A830SmmuStepReset|A830SmmuStepGpu,A830ReasonReadback},
    {"A830GmuFirmware::plan",A830SSmmu,A830S3StepContext+A830S3Cb2,A830ReasonFirmware},
    {"NativeAdrenoGmuMemory::allocate",A830SSmmu,A830S3StepContext+A830S3Cb2,A830ReasonNoMemory},
    {"NativeAdrenoGmuContext::bringUp",A830SSmmu,A830S3StepContext+A830S3Cb2,A830ReasonSmmuRoute},
    {"NativeAdrenoGpuContext::bringUp",A830SSmmu,A830S3StepContext+A830S3Cb0,A830ReasonSmmuRoute},
    {"a830CxTimerSeed",A830SFirmware,A830S4StepTimer,A830ReasonUnexpectedState},
    {"A830GmuFirmware::load",A830SFirmware,A830S4StepGmuFirmware,A830ReasonReadback},
    {"A830Cp::stageMicrocode",A830SFirmware,A830S4StepSqe,A830ReasonFirmware},
    {"A830Rings::attach",A830SFirmware,A830S4StepBuffers,A830ReasonArgument},
    {"A830Gmu::bind",A830SGmu,A830S5StepBind,A830ReasonArgument},
    {"A830Hfi::init",A830SGmu,A830S5StepHfiInit,A830ReasonArgument},
    {"Sm8750RpmhHostGx(off)",A830SGmu,A830S5StepGxSupply,A830ReasonRpmh},
    {"A830Cp::attach",A830SCp,A830S6StepAttach,A830ReasonArgument},
    {"A830Cp::hwInit",A830SCp,A830CpStepNonctxt,A830ReasonCpFault},
    {"A830Cp::loadMicrocode",A830SCp,A830CpStepMicrocode,A830ReasonCpFault},
    {"A830Cp::startRing",A830SCp,A830CpStepRing,A830ReasonCpFault},
    {"A830Cp::startCp",A830SCp,A830CpStepMeInit,A830ReasonTimeout},
    {"A830Zap::init",A830SZap,A830S7StepZapInit,A830ReasonArgument},
    {"A830Zap::load",A830SZap,A830ZapStepAuthReset,A830ReasonSmc},
    {"A830Cp::finishSecure",A830SZap,A830CpStepSecureMode,A830ReasonTimeout},
    {"A830Irq::start",A830SFence,A830S8StepStart,A830ReasonNoMemory},
    {"A830Fence::start",A830SFence,A830S8StepStart,A830ReasonNoMemory},
    {"NativeAdrenoTimer::attach",A830SFence,A830S8StepTimer,A830ReasonArgument},
    {"A830SelfTest::run",A830SFence,A830S8StepAttach,A830ReasonIrqWiring},
    {"NativeAdrenoSubmit::attach",A830SMetal,A830S9StepSubmit,A830ReasonPublish},
    {"metal_prepare",A830SMetal,A830S9StepPrepare+1,A830ReasonPublish},
    {"NativeAdrenoRing::submitRaw",A830SMetal,A830S8StepTimer,A830ReasonTimeout},
    {"native_adreno_publish",A830SMetal,A830S9StepPublish,A830ReasonPublish},
    {"metal_commit",A830SMetal,A830S9StepCommit+4,A830ReasonPublish},
    {"A830Dcvs::init",A830SDcvs,A830S10StepDcvs,A830ReasonArgument},
    {"A830Dcvs::start",A830SDcvs,A830S10StepDcvs,A830ReasonHfiStatus},
};

int main()
{
    CHECK(std::string(NATIVE_ADRENO_PLUGIN_NAME)==
          (NativeAdrenoAbiVersion>=6?"NativeAdrenoMetal"+std::to_string(NativeAdrenoAbiVersion):"NativeAdrenoMetal") &&
          std::string(NATIVE_ADRENO_PLUGIN_CLASS_NAME)=="NativeAdrenoMetalDevice" &&
          std::string(NativeAdrenoAbiMarker)=="piano-a830-uc-abi="+std::to_string(NativeAdrenoAbiVersion));
    const size_t sizes[4]={88896,111892,25340,12088};   /* the gen80000 lengths, filled with a counter pattern */
    for(unsigned i=0;i<4;++i) {
        images[i].resize(sizes[i]);
        for(size_t b=0;b<sizes[i];++b)images[i][b]=uint8_t(b*(i+3)+i);
    }
#ifdef ADRENO830_MACOS
    test_ddr_needs_during_host_bringup();
    test_ddr_needs_beside_the_gpu();
    test_storage_ddr_need();
    test_failed_client_release();
    test_gpu_average();
    test_ddr_needs_across_suspend();
    test_display_wake_after_presleep_snapshot();
#endif
    unsigned stops=0,injected=0,boardFaults=0,knobCases=0,runs=0,hooks=0;
    /* The bring-up profile's own cases, on their own PASS line (the pinned line keeps its design-era counts). */
    unsigned profileRuns=0,profileStops=0,profileInjected=0,profileFaults=0,profileHooks=0,profileKnobs=0;

    /* ---- A full run: every stage in order, Running, published once, the S10 bindings ------------------------------ */
    Adreno830Board b=board13t();
    b.knobs.status=2;
    std::memset(buffers[GpuBufferScratch]+a830cptiming::OffsetInScratch,0xff,a830cptiming::RingBytes);
#ifdef ADRENO830_MACOS
    CHECK(run(&b)==kIOReturnSuccess && position("Sm8750RpmhDdrLeaveOut")<0);
    /* A gear of the DRAM that the boot line leaves out is known before the GMU's table and the first vote. */
    std::memset(buffers[GpuBufferScratch]+a830cptiming::OffsetInScratch,0xff,a830cptiming::RingBytes);
    ddrMax=4224;
#endif
    CHECK(run(&b)==kIOReturnSuccess);
#ifdef ADRENO830_MACOS
    ddrMax=0;
    CHECK(position("Sm8750RpmhDdrLeaveOut")>position("Sm8750RpmhResourcesParse") && position("Sm8750RpmhDdrLeaveOut")<position("A830Votes::build"));
#endif
    CHECK(adreno830_status.stage==A830SRunning && adreno830_status.state==A830Done && adreno830_running());
    CHECK(overlay.back()[0].rfind("GPU RUN ",0)==0 && history.empty());
    const char *order[]={"Sm8750CmdDbCopy","Sm8750SocInfoRead","Sm8750SpeedBinRead","Sm8750GpuLevelsSelect","A830Votes::build",
        "A830GmuFirmware::parse","Sm8750RpmhHostRails","Sm8750RpmhHostGx(on)","Sm8750GpuPowerOn","Sm8750ScmInit","Sm8750ScmGpuInitRegs",
        "Sm8750RpmhHostCn0","Sm8750RpmhHostDdr","A830Smmu::survey","A830Smmu::releaseCacheLock","A830Smmu::clearGlobalFault",
        "A830Smmu::resetBank(2)","A830Smmu::resetBank(0)","A830Smmu::attachIrqs",
        "NativeAdrenoGmuMemory::allocate",
        "NativeAdrenoGmuContext::bringUp","NativeAdrenoGpuContext::bringUp","A830Smmu::grantAperture","a830CxTimerSeed",
        "A830GmuFirmware::load","A830Cp::stageMicrocode","A830Rings::attach","A830Gmu::bind","A830Hfi::init",
        "A830Gmu::coldBoot","A830Gmu::attachInterrupts","A830Hfi::start","A830Gmu::oobSet","A830Gmu::waitGxOn",
        "A830Gmu::writeCounters","Sm8750RpmhHostGx(off)","A830Cp::attach","A830Cp::hwInit","A830Cp::reapplyPerfctr","A830Cp::loadMicrocode","A830Cp::startRing","A830Cp::startCp",
        "A830Zap::init","A830Zap::load","A830Cp::finishSecure","A830Irq::start","A830Fence::start",
        "NativeAdrenoRing::setWaiter","NativeAdrenoTimer::attach","A830PowerState::init","A830Recovery::init",
        "A830PowerState::start","A830SelfTest::run","A830Irq::attachCxHost",
        /* IFPC (the default): the start's OOB_GPU spans S8's GX checks and goes after them (Linux a8xx_gpu.c:843-850) */
        "A830Gmu::oobClear","NativeAdrenoSubmit::attach","metal_prepare",
        "NativeAdrenoRing::submitRaw","native_adreno_publish","metal_commit","A830Dcvs::init","A830Dcvs::start"};
    long last=-1;
    for(const char *name:order) {
        const long at=position(name);
        if(at<=last) {std::fprintf(stderr,"%s at %ld, expected after %ld\n",name,at,last);return 1;}
        last=at;
    }
    /* UniXNU-piano (2026-12-13): the CP-side timing is bound at S8: the fence gets the scratch page's slots (cleared), the ring
     * their IOVA, after the fence started and before the timer; machdep.piano_gpu_cp_timing reads the window through it. */
    CHECK(ringTimingIova==GpuScratchIova+0x800 && fenceTimingSlots==reinterpret_cast<const volatile uint32_t *>(buffers[GpuBufferScratch])+0x200 &&
          position("A830Fence::start")<position("NativeAdrenoRing::setTiming") && position("NativeAdrenoRing::setTiming")<position("NativeAdrenoTimer::attach"));
    for(size_t i=a830cptiming::OffsetInScratch;i<a830cptiming::OffsetInScratch+a830cptiming::RingBytes;++i)CHECK(buffers[GpuBufferScratch][i]==0);
    char line[1024];   /* the orchestrator's double has an empty window: the line says so (the window itself: test_a830fence) */
    const size_t lineBytes=adreno830_cp_timing_line(line,sizeof line);
    CHECK(lineBytes>0 && line[lineBytes]==0 && !std::strncmp(line,"cp-timing samples=0 seen=0 untimed=0 ",37) &&
          adreno830_cp_timing_line(line,8)==0 && adreno830_cp_timing_line(line,lineBytes)==0);
    adreno830_cp_timing_reset();
    /* Client performance counters (NativeAdrenoMethodPerfCounters): re-applied at the CP start between hw_init and the
     * microcode; the method's glue validates the record, reserves through A830Perfctr, hands A830Cp the image and, with
     * GX up, the new selects; a refused CP step undoes the reservation; a connection's release empties the image. */
    CHECK(called("A830Cp::reapplyPerfctr")==1);
    {
        NativeAdrenoAbiPerfCounters request{};NativeAdrenoAbiPerfCountersReply reply{};
        request.op=NativeAdrenoPerfGet;request.count=2;request.entries[0]={10,5};request.entries[1]={9,10};
        CHECK(adreno830_perfctr_call(0,nullptr,&request,&reply)==kIOReturnBadArgument);
        NativeAdrenoAbiPerfCounters bad=request;bad.op=3;
        CHECK(adreno830_perfctr_call(1,nullptr,&bad,&reply)==kIOReturnBadArgument);
        bad=request;bad.count=17;
        CHECK(adreno830_perfctr_call(1,nullptr,&bad,&reply)==kIOReturnBadArgument);
        bad=request;bad.reserved[1]=1;
        CHECK(adreno830_perfctr_call(1,nullptr,&bad,&reply)==kIOReturnBadArgument && perfSetCalls==0);
        bad=request;bad.entries[1]={1,1};   /* RBBM: not allowed; nothing reserved, A830Cp not called */
        CHECK(adreno830_perfctr_call(1,nullptr,&bad,&reply)==kIOReturnNotPermitted && reply.slots[1].status==2 && perfSetCalls==0);
        CHECK(adreno830_perfctr_call(1,nullptr,&request,&reply)==kIOReturnSuccess && reply.count==2 && reply.active==2 && !reply.flags);
        CHECK(reply.slots[0].lo==0x26e && reply.slots[0].hi==0x26f && reply.slots[1].lo==0x256 && reply.slots[1].status==0);
        CHECK(perfImageCount==4 && perfWriteCount==4 && perfSetCalls==1);   /* SP, TP, the two controls */
        /* a second connection shares SP:5: the image is unchanged and nothing is written */
        request.count=1;
        CHECK(adreno830_perfctr_call(2,nullptr,&request,&reply)==kIOReturnSuccess && reply.slots[0].lo==0x26e && perfWriteCount==0);
        /* GX not up: kept for the next CP start, the reply says so */
        gxRefused=true;request.entries[0]={10,6};
        CHECK(adreno830_perfctr_call(2,nullptr,&request,&reply)==kIOReturnSuccess && (reply.flags&NativeAdrenoPerfDeferred) &&
              perfImageCount==5 && perfWriteCount==0);
        gxRefused=false;
        /* A830Cp refuses (the CP semaphore): the reservation is undone */
        perfSetResult=kIOReturnBusy;request.entries[0]={10,7};
        CHECK(adreno830_perfctr_call(2,nullptr,&request,&reply)==kIOReturnBusy && perfSetCalls==5);
        perfSetResult=kIOReturnSuccess;
        char perfLine[384];
        CHECK(adreno830_perfctr_line(perfLine,sizeof perfLine)>0 && std::strstr(perfLine,"groups=TP:1,SP:2 active=3 owners=2 refs=4"));
        adreno830_perfctr_release(1);adreno830_perfctr_release(2);
        CHECK(perfImageCount==0 && adreno830_perfctr_line(perfLine,sizeof perfLine)>0 && std::strstr(perfLine,"groups=none active=0"));
        request.op=NativeAdrenoPerfPut;
        CHECK(adreno830_perfctr_call(2,nullptr,&request,&reply)==kIOReturnNotFound && reply.slots[0].status==5);
    }
    /* A close against a Get of the same connection (review P1-2): clientClose sets the connection's closing flag, then
     * releases under perf_mutex; a Get re-reads the flag under perf_mutex, so it either completes before the release (which
     * drops it) or is refused (kIOReturnAborted) with nothing reserved. Both orders, forced: */
    {
        NativeAdrenoAbiPerfCounters request{};NativeAdrenoAbiPerfCountersReply reply{};
        request.op=NativeAdrenoPerfGet;request.count=1;request.entries[0]={10,5};
        char perfLine[384];
        /* the Get first, then the close: the close's release drops it */
        uint32_t closing=0;
        CHECK(adreno830_perfctr_call(7,&closing,&request,&reply)==kIOReturnSuccess && reply.active==1);
        closing=1;adreno830_perfctr_release(7);
        CHECK(adreno830_perfctr_line(perfLine,sizeof perfLine)>0 && std::strstr(perfLine,"groups=none active=0 owners=0"));
        /* the Get passed the connection's own closing check, then the close ran (flag, release) before it took perf_mutex */
        uint32_t closed=0;
        const uint32_t calls=perfSetCalls;
        closed=1;adreno830_perfctr_release(8);
        CHECK(adreno830_perfctr_call(8,&closed,&request,&reply)==NativeAdrenoReturnAborted && reply.active==0 && reply.count==0 &&
              perfSetCalls==calls);
        CHECK(adreno830_perfctr_line(perfLine,sizeof perfLine)>0 && std::strstr(perfLine,"groups=none active=0 owners=0"));
        /* the flag set, the release not yet run: refused as well (the release then finds nothing) */
        uint32_t closingNow=1;
        CHECK(adreno830_perfctr_call(9,&closingNow,&request,&reply)==NativeAdrenoReturnAborted);
        adreno830_perfctr_release(9);
        CHECK(adreno830_perfctr_line(perfLine,sizeof perfLine)>0 && std::strstr(perfLine,"groups=none active=0 owners=0"));
    }
    /* The once-per-boot rules and the defaults: the CX timer before the GMU firmware; rails at the table top, DDR level 11
     * at S2 and no floor vote (floor = boot level); START before OOB; KGSL dependency votes; QMP off by default. */
    CHECK(called("a830CxTimerSeed")==1 && position("a830CxTimerSeed")<position("A830GmuFirmware::load"));
    CHECK(called("rails-top")==1 && ddrVotes.size()==1 && ddrVotes[0]==18597656 && called("start-before-oob")==1 &&
          called("votes-kgsl")==1 && !called("Sm8750AossQmpSendAcdState"));
    CHECK(called("A830Gmu::coldBoot")==1 && !called("A830Gmu::forceOff") && called("A830Hfi::start")==1);
    CHECK(called("finish-with-pwrup")==1 && called("A830Gmu::oobClear")==1 && called("A830SelfTest::run")==1 &&
          lastEnv.cohtest && called("coherence-2")==1);
    CHECK(publishedInfo.chip_id==0x44050001 && publishedInfo.gmem_bytes==0xc00000 && publishedInfo.gmem_base==0x4000000 &&
          publishedInfo.uche_trap_base==0x1fffffffff000ull && publishedInfo.va_start==0x20000000 &&
          publishedInfo.va_size==kDefaultVaSize && publishedInfo.highest_bank_bit==16 && publishedInfo.ubwc_swizzle==6 &&
          publishedInfo.macrotile_mode==1 && publishedInfo.ubwc_version==5 && publishedInfo.flags==(NativeAdrenoDeviceClientIova|NativeAdrenoDeviceCachedCoherent) &&
          publishedOutputBits==36);
    CHECK(lastDcvs.governor && lastDcvs.minMhz==160 && lastDcvs.maxMhz==734 && lastDcvs.fixedLevel==2 && lastDcvs.initialLevel==2 &&
          lastDcvs.initialBus==2 && lastDcvs.hostBootKbps==18597656 && lastDcvs.hostFloorKbps==18597656 && powerStarted);
    CHECK(lastHwInit.ubwc_mode==5 && lastHwInit.highest_bank_bit==16 && lastHwInit.gmem_base==0x4000000);
    CHECK(!called("A830Smmu::releaseAll") && !called("metal_discard") && !called("native_adreno_device_lost"));
    CHECK(adreno830_status.stage_us[A830SInputs] && adreno830_status.stage_us[A830SDcvs] && adreno830_board()==&b &&
          adreno830_levels() && adreno830_levels()->count==11 && adreno830_ddr_kbps(11)==18597656 && adreno830_ddr_kbps(12)==0 &&
          adreno830_rpmh_host() && adreno830_scm() && adreno830_power_io() && adreno830_window(A830WinGpu)->base &&
          adreno830_last_failure()->reason==0);
    /* The design profile (pagani-gpu-profile=0): set in S0 before the vote tables and shown as p0; the first vote at the
     * board's initial level 2; no AHB timeouts without pagani-gpu-ahbto; OOB_GPU cleared in S7 (above); 332 attached by the
     * self-test, so the DCVS thread's fault poll leaves the retiring to the fence interrupt. */
    CHECK(adreno830_profile()==A830ProfileDesign && profileAtVotes==A830ProfileDesign && adreno830_status.profile_set==1 &&
          adreno830_status.profile==0 && overlay.back()[0]=="GPU RUN 0M b0 g0/b0 s0 f0 h0 p0");
    CHECK(startLevel==2 && startBus==2 && powerLevel==2 && powerBus==2 && !called("a830CxAhbTimeout") &&
          called("A830Irq::attach")==1 && lastDcvsOps.pollFaults);
    lastDcvsOps.pollFaults(lastDcvsOps.context);
    CHECK(!called("native_adreno_retire_completed"));
    /* The DCVS thread's queue op takes the fence's period and stores it for the IRQ row (pagani-gpu-status=2 here). */
    CHECK(lastDcvsOps.queueRow && overlay.back().size()==4 && overlay.back()[3].find(" | q")==std::string::npos);
    queueToTake={};
    queueToTake.submitted=120;queueToTake.completed=120;queueToTake.avg_us=4200;queueToTake.max_us=37200;queueToTake.slow=3;
    queueToTake.depth=5;
    lastDcvsOps.queueRow(lastDcvsOps.context);
    adreno830_status_publish();
    CHECK(called("A830Fence::takeQueue")==1 && overlay.back()[3]=="IRQ 0 wait 0 to 0 late 0 | q 4/38ms d5 s3");
    queueToTake={};
    /* M14 P0, the CB0 fault path: S3 gives the SMMU a fences hook for the 710 top half that reads the completed fence (memptrs + 4)
     * into its first output and the ring's last issued fence into its second; the bottom half (the call fault_notify enters) passes a
     * CB0 fault's FAR, fences and sampled flag to the publish shell as they are, a polled one without fences, a CB2 one not at all. */
    {
        CHECK(smmuConfigSeen.platform.fences && smmuConfigSeen.platform.fault_notify && lastEnv.ring && lastEnv.submit);
        const NativeAdrenoRing *ring=static_cast<const NativeAdrenoRing *>(lastEnv.ring);
        const uint32_t nop[1]={0};
        uint32_t issued=0,completed=0,sampledIssued=0;
        for(unsigned i=0;i<5;++i)CHECK(lastEnv.submit(lastEnv.ring,nop,1,&issued)==kIOReturnSuccess && ringRested);
        volatile uint32_t *memptrs=reinterpret_cast<volatile uint32_t *>(buffers[GpuBufferMemptrs]);
        const uint32_t kept=memptrs[1],last=ring->lastSubmitted();
        uint8_t current=9;
        memptrs[1]=last-2;
        smmuConfigSeen.platform.fences(smmuConfigSeen.platform.cookie,&current,&completed,&sampledIssued);
        CHECK(issued>=5 && current==A830Rings::Desktop && completed==last-2 && sampledIssued==last);
        memptrs[1]=kept;
        A830SmmuFault cb0={};
        cb0.far=0x20001000;cb0.cb=0;cb0.sampled=1;cb0.completed=7;cb0.issued=9;
        A830SmmuFault cb2=cb0;
        cb2.cb=2;cb2.far=0x60000000;
        A830SmmuFault polled=cb0;
        polled.polled=1;polled.far=0x20002000;
        faultsToDrain={cb0,cb2,polled};faultsNoted.clear();hostEntered=nullptr;
        smmuConfigSeen.platform.fault_notify(smmuConfigSeen.platform.cookie);
        CHECK(hostEntered && hostEntered->function);
        hostEntered->function(hostEntered->argument);
        CHECK(faultsToDrain.empty() && faultsNoted.size()==2 && faultsNoted[0].far==0x20001000 && faultsNoted[0].completed==7 &&
              faultsNoted[0].issued==9 && faultsNoted[0].sampled==1 && faultsNoted[1].far==0x20002000 && faultsNoted[1].polled &&
              faultsNoted[1].sampled && faultsNoted[1].completed==7 && faultsNoted[1].issued==9);
        char state[768];
        adreno830_gpu_state(state,sizeof state);
        CHECK(std::strstr(state,"smmu_faults=2 recover_events=0"));
        faultsNoted.clear();
        /* Their log lines (A830SmmuFaultLine): none without pagani-diag and the log, then the first A830SmmuFaultLines of the boot of the GPU's bank
         * and of the others': another bank's faults leave the GPU's lines alone. */
        const auto faultLines=[] {
            unsigned lines=0;
            for(const std::string &line:logLines)lines+=line.rfind("gpu fault cb",0)==0;
            return lines;
        };
#ifdef ADRENO830_MACOS
        /* UniXNU-piano (2026-11-21): the GPU bank's first A830SmmuFaultLines faults of the boot are event lines without pagani-diag or
         * the log (the two above among them), each with its detail (fences now; no power state in these doubles: no IBs read); the
         * other banks' keep the diagnostic rule. */
        const auto faultEvents=[] {
            unsigned lines=0;
            for(const std::string &line:eventLines)lines+=line.rfind("fault cb0 far 0x2000",0)==0;
            return lines;
        };
        CHECK(faultEvents()==2 && detailsNoted.size()==2 && detailsNoted[0].far==0x20001000 && detailsNoted[0].index==1 &&
              detailsNoted[1].far==0x20002000 && detailsNoted[1].index==2 && detailsNoted[1].lines==A830SmmuFaultLines &&
              !detailsNoted[1].ibs && !called("A830Recovery::readIbs"));
#endif
        logOn=1;adreno830_status_mode(2);logLines.clear();
        A830SmmuFault ucheFault=cb0,ucheFaultPolled=polled;   /* mid 3: UCHE, BR/BV clients */
        ucheFault.fsynr1=ucheFaultPolled.fsynr1=0x3;
#ifdef ADRENO830_MACOS
        /* UniXNU-piano (2026-12-09, 20261208-gm-lane REA F1): the detail names the UCHE client. (a) GX granted: A8XX_UCHE_CLIENT_PF is read
         * inside the IBs' window (the fake GPU window holds 0x81: BIT(7) | index 1) and a mid 3 fault names BR_SP. */
        CHECK(adreno830_window(A830WinGpu)->base);
        volatile uint32_t *const ucheReg=reinterpret_cast<volatile uint32_t *>(
            const_cast<uint8_t *>(const_cast<const Adreno830Mmio *>(adreno830_window(A830WinGpu))->base)+4u*A8XX_UCHE_CLIENT_PF);
        /* Decider (b) part 2: the fault-time descriptor readback. The fake GPU window holds the
         * SP_PS_TEXMEMOBJ_BASE qword the faulting draw had bound (a6xx.xml reg64 offset 0xa9e4,
         * two dwords at +4*0xa9e4 and +4*0xa9e5 as the kext splits reg64s), and the test maps
         * that heap's first slot through the peekWords double with the pair the engine logged
         * at encode (REA2: d0=0x3e80e000 with the high word 0x7d in d1). */
        volatile uint32_t *const texmemReg=reinterpret_cast<volatile uint32_t *>(
            const_cast<uint8_t *>(const_cast<const Adreno830Mmio *>(adreno830_window(A830WinGpu))->base)+4u*0xa9e4u);
        peekWordsMaps={{0x40010000ull,{0x3e80e000u,0x0012007du,0x1c04e000u,0x41300086u,0u,0u,0x2000u,0x40u}}};
        *texmemReg=0x40010000u;texmemReg[1]=0;
        fakeGx=true;gxRefused=false;gxBegins=0;*ucheReg=0x81;
        faultsToDrain={ucheFault};
#else
        faultsToDrain={cb0};
#endif
        smmuConfigSeen.platform.fault_notify(smmuConfigSeen.platform.cookie);
        hostEntered->function(hostEntered->argument);
        CHECK(!faultLines());
#ifdef ADRENO830_MACOS
        CHECK(detailsNoted.size()==3 && gxBegins==1 && detailsNoted[2].ibs && detailsNoted[2].uche && detailsNoted[2].uche_pf==0x81 &&
              detailsNoted[2].mid==3);
        /* Decider (b): the fault-time readback line of this capture (the engine's fbf-desc line is the encode-side half). */
        unsigned fbf=0;
        for(const std::string &line:eventLines)fbf+=line.rfind("fbf-readback far=0x20001000 mid=3 uche_pf=0x81",0)==0;
        CHECK(fbf==1);
        char ucheText[NativeAdrenoUcheClientBytes];
        NativeAdrenoUcheClientText(ucheText,detailsNoted[2]);
        CHECK(!strcmp(ucheText,"uche_client_pf 0x81 (BR_SP)"));
        /* The label fix (d.ib1 is per pipe: the printed words are BR's and BV's IB1 bases, the
         * earlier line labelled the second one "ib2") and the heap readback: the mapped heap
         * prints its 8 dwords exactly, as the peekWords double holds them. */
        unsigned labels=0,heapLines=0;
        for(const std::string &line:eventLines) {
            labels+=line=="fbf-readback far=0x20001000 mid=3 uche_pf=0x81 rptr=0 ib1_br=0 ib1_bv=0";
            heapLines+=line=="fbf-readback heap=0x40010000 dw=3e80e000 0012007d 1c04e000 41300086 00000000 00000000 00002000 00000040";
        }
        CHECK(labels==1 && heapLines==1);
        /* A heap the VM has no mapping for logs "unmapped" and the capture continues: the far
         * line and the shell note run as they did with the mapped heap. */
        *texmemReg=0x40020000u;texmemReg[1]=0;
        faultsToDrain={ucheFault};
        smmuConfigSeen.platform.fault_notify(smmuConfigSeen.platform.cookie);
        hostEntered->function(hostEntered->argument);
        unsigned unmapped=0,fbfBoth=0;
        for(const std::string &line:eventLines) {
            unmapped+=line=="fbf-readback heap=0x40020000 dw=unmapped";
            fbfBoth+=line.rfind("fbf-readback far=0x20001000 mid=3 uche_pf=0x81",0)==0;
        }
        CHECK(unmapped==1 && fbfBoth==2 && gxBegins==2 && detailsNoted.size()==4 &&
              detailsNoted[3].ibs && detailsNoted[3].uche && detailsNoted[3].uche_pf==0x81 && detailsNoted[3].mid==3);
        /* (b) GX refused: no read at all (the register holds a value that would show), the line prints "?". */
        gxRefused=true;gxBegins=0;*ucheReg=0x85;
        faultsToDrain={ucheFault,cb2,ucheFaultPolled};
#else
        faultsToDrain={cb0,cb2,polled};
#endif
        adreno830_status_diag(true);
        smmuConfigSeen.platform.fault_notify(smmuConfigSeen.platform.cookie);
        hostEntered->function(hostEntered->argument);
#ifdef ADRENO830_MACOS
        CHECK(gxBegins==2 && detailsNoted.size()==6);
        for(unsigned i=4;i<6;++i)
            CHECK(!detailsNoted[i].ibs && !detailsNoted[i].uche && detailsNoted[i].uche_pf==0 && detailsNoted[i].mid==3);
        NativeAdrenoUcheClientText(ucheText,detailsNoted[4]);
        CHECK(!strcmp(ucheText,"uche_client_pf ?"));
        /* GX refused left no heap readback behind: the only heap lines are the mapped one and
         * the "unmapped" one from the granted drains above. */
        unsigned heapAll=0;
        for(const std::string &line:eventLines)heapAll+=line.rfind("fbf-readback heap=",0)==0;
        CHECK(heapAll==2);
        fakeGx=false;gxRefused=false;*ucheReg=0;texmemReg[0]=0;texmemReg[1]=0;peekWordsMaps.clear();
        /* (c) The text of every value stays inside its buffer: both mid tables, the holes, an index past a table, a full register. */
        for(unsigned mid=0;mid<256;++mid)
            for(unsigned pf=0;pf<0x200;++pf) {
                NativeAdrenoFaultDetail t{};
                t.uche=true;t.mid=uint8_t(mid);t.uche_pf=pf?pf:0xffffffffu;
                char guard[NativeAdrenoUcheClientBytes+8];
                memset(guard,0x5a,sizeof guard);
                NativeAdrenoUcheClientText(guard,t);
                const size_t n=strlen(guard);
                CHECK(n>16 && n<NativeAdrenoUcheClientBytes && guard[NativeAdrenoUcheClientBytes]==0x5a &&
                      guard[NativeAdrenoUcheClientBytes+7]==0x5a);
            }
        NativeAdrenoFaultDetail names{};
        names.uche=true;names.mid=3;names.uche_pf=0x80|16;
        NativeAdrenoUcheClientText(ucheText,names);
        CHECK(!strcmp(ucheText,"uche_client_pf 0x90 (STCHE)"));
        names.uche_pf=0x80|17;
        NativeAdrenoUcheClientText(ucheText,names);
        CHECK(!strcmp(ucheText,"uche_client_pf 0x91 (idx 17)"));
        names.mid=8;names.uche_pf=7;
        NativeAdrenoUcheClientText(ucheText,names);
        CHECK(!strcmp(ucheText,"uche_client_pf 0x7 (TP_LPAC)"));
        names.uche_pf=2;
        NativeAdrenoUcheClientText(ucheText,names);
        CHECK(!strcmp(ucheText,"uche_client_pf 0x2 (idx 2)"));
        names.mid=1;names.uche_pf=0;
        NativeAdrenoUcheClientText(ucheText,names);
        CHECK(!strcmp(ucheText,"uche_client_pf 0x0 (idx 0)"));
        /* drain B (the granted unmapped-heap fault) put one more cb0 event line through the
         * event path, so the event count is one higher than before the readback test existed. */
        CHECK(faultLines()==1 && faultEvents()==6);
#else
        CHECK(faultLines()==3);
#endif
        faultsToDrain.assign(A830SmmuFaultLines,polled);
        smmuConfigSeen.platform.fault_notify(smmuConfigSeen.platform.cookie);
        hostEntered->function(hostEntered->argument);
#ifdef ADRENO830_MACOS
        /* drain B's event path also ran native_adreno_note_page_fault once, so the granted
         * faults are 1+3 rather than 1+2 before the A830SmmuFaultLines polled batch. */
        CHECK(faultLines()==1 && faultEvents()==A830SmmuFaultLines && detailsNoted.size()==A830SmmuFaultLines &&
              detailsNoted.back().index==A830SmmuFaultLines && faultsNoted.size()==1+3+A830SmmuFaultLines);
#else
        CHECK(faultLines()==A830SmmuFaultLines+1);
#endif
        faultsToDrain.assign(A830SmmuFaultLines,cb2);
        smmuConfigSeen.platform.fault_notify(smmuConfigSeen.platform.cookie);
        hostEntered->function(hostEntered->argument);
#ifdef ADRENO830_MACOS
        CHECK(faultLines()==A830SmmuFaultLines && faultEvents()==A830SmmuFaultLines);
        eventLines.clear();detailsNoted.clear();
#else
        CHECK(faultLines()==2*A830SmmuFaultLines);
#endif
        A830SmmuFault terminated=polled;
        terminated.terminated=true;
        faultsToDrain={terminated};
        faultsNoted.clear();
        const unsigned reports=called("A830Recovery::report");
        smmuConfigSeen.platform.fault_notify(smmuConfigSeen.platform.cookie);
        hostEntered->function(hostEntered->argument);
        CHECK(faultsNoted.size()==1 && faultsNoted.back().terminated && called("A830Recovery::report")==reports);
        adreno830_gpu_state(state,sizeof state);
        CHECK(std::strstr(state,"faults_terminated=1 recoveries=0 lost_events=0"));
        adreno830_status_diag(false);adreno830_status_mode(0);logOn=0;logLines.clear();faultsNoted.clear();
    }
    /* A second start in the same boot is refused and changes nothing. */
    const uint32_t seq=adreno830_status.seq;
    CHECK(adreno830_start(&b)==kIOReturnBusy && adreno830_status.seq==seq);
    ++runs;

    /* ---- The power and recovery operations re-run the stage bodies ------------------------------------------------- */
    trace.clear();counts.clear();
    A830GmuStartArgs args={2,2,false,false,false};
    uint16_t step=0;
    CHECK(powerOps.gmuStart(powerOps.context,&args,&step)==kIOReturnSuccess);
    CHECK(called("A830Gmu::coldBoot")==1 && called("A830Hfi::start")==1 && called("A830Gmu::oobSet")==1 &&
          called("A830Gmu::waitGxOn")==1 && !called("load-ddr") && !called("a830CxTimerSeed") && !called("Sm8750RpmhHostDdr"));
    args.cxLost=true;
    /* B4 of coldBoot loads TCM and DDR together; opGmuStart does not copy and verify the DDR image a second time on a cold wake. */
    CHECK(powerOps.gmuStart(powerOps.context,&args,&step)==kIOReturnSuccess && !called("load-ddr"));
    powerOps.cxTimerSeed(powerOps.context);   /* only after a CX collapse: lost, then seeded again */
    CHECK(called("a830CxTimerLost")==1 && called("a830CxTimerSeed")==1);
    /* The rings begin anew, empty, before the CP does. */
    CHECK(powerOps.cpStart(powerOps.context,&step)==kIOReturnSuccess && called("A830Rings::restart")==1 && called("A830Cp::startCp")==1 &&
          position("A830Rings::restart")<position("A830Cp::startRing"));
    /* The counter started over in the sleep: the clocks are paired again before a job can follow, and GetTimestamp is right at once. */
    cpZero=a830Now()-1000;
    CHECK(powerOps.secureResume(powerOps.context,&step)==kIOReturnSuccess && called("A830Zap::resume")==1 &&
          called("finish-resume")==1 && called("A830Gmu::oobClear")==1 && !called("A830Zap::load"));
    uint64_t gpuTicks=0;
    CHECK(called("NativeAdrenoRing::submitRaw")==A830ClockTries && position("NativeAdrenoRing::submitRaw")<position("A830Gmu::oobClear") &&
          publishedClock->read(&gpuTicks)==kIOReturnSuccess && gpuTicks<19200000 && ringRested);
    /* Without IFPC too: 332 goes off at the controller before GX is forced off. */
    CHECK(powerOps.gmuForceOff(powerOps.context)==kIOReturnSuccess && called("A830Gmu::forceOff")==1 && called("A830Hfi::stop")==2 &&
          called("A830Irq::quiesceForRecovery")==1 && position("A830Irq::quiesceForRecovery")<position("A830Gmu::forceOff"));
    CHECK(powerOps.cxPowerOn(powerOps.context)==kIOReturnSuccess && powerOps.smmuRestore(powerOps.context)==kIOReturnSuccess &&
          !called("a830CxAhbTimeout"));
    uint32_t warnings=9;
    CHECK(powerOps.cxPowerOff(powerOps.context,&warnings)==kIOReturnSuccess && warnings==0);
    CHECK(called("A830Smmu::suspendFaults")==1 &&
          position("A830Smmu::suspendFaults")<position("Sm8750GpuPowerOff"));
    CHECK(called("A830Smmu::resumeRetainedFaults")==1 &&
          position("Sm8750GpuPowerOn")<position("A830Smmu::resumeRetainedFaults"));
    CHECK(powerOps.discardIntact && powerOps.discardIntact(powerOps.context));
    faults["A830Smmu::discardIntact"]={kIOReturnIOError,0,0,0};
    CHECK(!powerOps.discardIntact(powerOps.context));
    faults.erase("A830Smmu::discardIntact");
    CHECK(powerStateSeen);
    powerStateSeen->setCxState(false,true);
    CHECK(powerOps.cxPowerOn(powerOps.context)==kIOReturnSuccess && called("A830Smmu::resumeRetainedFaults")==1);
    CHECK(powerOps.smmuRestore(powerOps.context)==kIOReturnSuccess && called("A830Smmu::restore")==2);
    powerStateSeen->setCxState(true,false);
    faults["A830Smmu::resumeRetainedFaults"]={kIOReturnNotReady,0,0,0};
    CHECK(powerOps.cxPowerOn(powerOps.context)==kIOReturnSuccess && powerStateSeen->cxLost());
    faults.erase("A830Smmu::resumeRetainedFaults");
    powerStateSeen->setCxState(true,false);
    /* gxSupply: sent on a change only. The GMU's force-off votes the same rails through its own voter: after its 0 the next power-up
     * must send again (a skipped send would leave the CX GDSC without its supplies), after a failed vote the next one either way. */
    {
        const unsigned on=called("Sm8750RpmhHostGx(on)"),off=called("Sm8750RpmhHostGx(off)");
        CHECK(powerOps.gxSupply(powerOps.context,false)==kIOReturnSuccess && called("Sm8750RpmhHostGx(off)")==off);
        CHECK(powerOps.gxSupply(powerOps.context,true)==kIOReturnSuccess && powerOps.gxSupply(powerOps.context,true)==kIOReturnSuccess &&
              called("Sm8750RpmhHostGx(on)")==on+1);
        CHECK(gmuHooks.gx_vote(gmuHooks.gx_cookie,1)==0 && gmuHooks.gx_vote(gmuHooks.gx_cookie,0)==0);
        CHECK(powerOps.gxSupply(powerOps.context,true)==kIOReturnSuccess && called("Sm8750RpmhHostGx(on)")==on+2);
        gxVoteResult=Sm8750RpmhTimeout;
        CHECK(gmuHooks.gx_vote(gmuHooks.gx_cookie,0)==Sm8750RpmhTimeout);
        gxVoteResult=0;
        CHECK(powerOps.gxSupply(powerOps.context,false)==kIOReturnSuccess && called("Sm8750RpmhHostGx(off)")==off+1);
        faults["Sm8750RpmhHostGx(on)"]={kIOReturnTimeout,0,0,0};
        CHECK(powerOps.gxSupply(powerOps.context,true)==kIOReturnIOError);
        faults.erase("Sm8750RpmhHostGx(on)");
        CHECK(powerOps.gxSupply(powerOps.context,true)==kIOReturnSuccess && powerOps.gxSupply(powerOps.context,false)==kIOReturnSuccess);
    }
    powerOps.irqEnable(powerOps.context,A830PowerIrqGpu|A830PowerIrqHfi,true);
    CHECK(called("A830Irq::restore")==1 && called("A830Gmu::reenableInterrupts")==1);
    CHECK(!called("A830Smmu::watchdog"));
    powerOps.irqEnable(powerOps.context,A830PowerIrqGpu,false);
    CHECK(!called("A830Smmu::watchdog") && !called("A830Gmu::quiesceInterrupts"));
    powerOps.irqEnable(powerOps.context,A830PowerIrqGpuDomain,false);
    CHECK(called("A830Smmu::watchdog")==1 && called("A830Gmu::quiesceInterrupts")==1);

    faults["A830Gmu::coldBoot"]={kIOReturnTimeout,7,A830ReasonTimeout,0};
    CHECK(powerOps.gmuStart(powerOps.context,&args,&step)==kIOReturnTimeout && step==7 &&
          adreno830_last_failure()->stage==A830SGmu);
    faults.clear();
    const unsigned boots=called("A830Gmu::coldBoot");
    faults["A830Hfi::init"]={kIOReturnIOError,0,A830ReasonArgument,0};
    CHECK(powerOps.gmuStart(powerOps.context,&args,&step)==kIOReturnIOError && called("A830Gmu::coldBoot")==boots);
    faults.clear();
    /* The gate halts the shell and stops the rings, whatever the cause. Once the GPU stopped the plan takes what it was doing out of the
     * records before it looks at the jobs. */
    for(uint8_t cause=A830FaultHang;cause<A830FaultCount;++cause) {
        const unsigned begun=called("native_adreno_recovery_begin"),wiped=called("A830Rings::wipe");
        recoveryOps.gate(recoveryOps.context,A830GateRecovering,cause);
        uint32_t again=0;
        (void)recoveryOps.plan(recoveryOps.context,A830FaultBlamesClient(cause),&again);
        CHECK(called("native_adreno_recovery_begin")==begun+1 && called("A830Rings::wipe")==wiped+1 &&
              position("A830Rings::wipe")<position("native_adreno_recovery_plan"));
        recoveryOps.gate(recoveryOps.context,A830GateOpen,cause);
    }
    recoveryOps.gate(recoveryOps.context,A830GateLost,A830FaultGmu);
    CHECK(called("native_adreno_recovery_end(ok)")==A830FaultCount-1u && called("native_adreno_recovery_end(lost)")==1);
    A830HangSnapshot snapshot={};
    recoveryOps.snapshot(recoveryOps.context,&snapshot);
    CHECK(snapshot.standing==77 && !recoveryOps.overdue(recoveryOps.context,UINT64_MAX));   /* the job the CP stands in; no switch is open */
    gmuHooks.fault(gmuHooks.cookie,A830ReasonGmuFault,1u<<15,1);   /* a watchdog bite goes to the recovery */
    CHECK(called("A830Recovery::report")==1 && recoveredCause==A830FaultGmuWatchdog);
    hooks+=12;

    /* Prepare GX shutdown with CM3 in reset, including when the GMU clock will not answer. */
    auto powerWord=[](uint64_t phys,uint32_t offset)->uint32_t & {
        auto &window=windows.at(phys);
        CHECK(offset+sizeof(uint32_t)<=window.size());
        return *reinterpret_cast<uint32_t *>(window.data()+offset);
    };
    auto &cxGdsc=powerWord(A830_GPUCC_PHYS,SM8750_GPUCC_CX_CFG_GDSCR);
    /* The wake asks the hardware whether CX lost power after the entry looked: GPU_CC's kept words against the last power-up's, and
     * CX_MISC's TCM retention. The fault lines go back on over contexts that survived, never over ones shown lost. */
    {
        auto &tcm=powerWord(A830_CX_MISC_PHYS,A830_CX_MISC_REG_BYTE(A8XX_CX_MISC_TCM_RET_CNTL));
        const auto cycle=[&] {
            uint32_t w=0;
            powerStateSeen->setCxState(true,false);
            CHECK(powerOps.cxPowerOff(powerOps.context,&w)==kIOReturnSuccess);
        };
        tcm=1;
        cycle();
        unsigned resumed=called("A830Smmu::resumeRetainedFaults");
        CHECK(powerOps.cxPowerOn(powerOps.context)==kIOReturnSuccess && !powerOps.cxLostFound(powerOps.context) &&
              called("A830Smmu::resumeRetainedFaults")==resumed+1);
        cycle();
        resumed=called("A830Smmu::resumeRetainedFaults");
        gpuCcKept[1]^=0x10;
        CHECK(powerOps.cxPowerOn(powerOps.context)==kIOReturnSuccess && powerOps.cxLostFound(powerOps.context) &&
              called("A830Smmu::resumeRetainedFaults")==resumed);
        cycle();                                   /* the words are the last power-up's now: kept again */
        CHECK(powerOps.cxPowerOn(powerOps.context)==kIOReturnSuccess && !powerOps.cxLostFound(powerOps.context));
        cycle();
        tcm=0;
        CHECK(powerOps.cxPowerOn(powerOps.context)==kIOReturnSuccess && powerOps.cxLostFound(powerOps.context));
        tcm=1;
        powerStateSeen->setCxState(true,false);
    }
    auto &cxClock=powerWord(A830_GPUCC_PHYS,SM8750_GPUCC_CX_GMU_CBCR);
    auto &gmuReset=powerWord(A830_GPUCC_PHYS,SM8750_GPUCC_GMU_BCR);
    auto &cm3Reset=powerWord(A830_GMU_PHYS,A830_GMU_REG_BYTE(A8XX_GMUCX_CM3_SYSRESET));
    cxGdsc=SM8750_GDSC_CFG_POWER_UP_COMPLETE;
    cxClock=0;
    cm3Reset=gmuReset=0;
    CHECK(recoveryOps.cxAccessible(recoveryOps.context));
    CHECK(powerOps.prepareCxCollapse(powerOps.context)==kIOReturnSuccess && cm3Reset==1 && gmuReset==0);
    CHECK(called("A830Gmu::collapseGxForCxOff")==1);
    cxClock=SM8750_CBCR_CLK_OFF;
    cm3Reset=0;
    CHECK(!recoveryOps.cxAccessible(recoveryOps.context));
    const unsigned linesOff=called("A830Gmu::quiesceInterrupts");
    CHECK(powerOps.prepareCxCollapse(powerOps.context)==kIOReturnSuccess && cm3Reset==0 && gmuReset==1);
    CHECK(called("A830Gmu::collapseGxForCxOff")==2);
    /* 336/337 too where no force-off can mask them (CX unreachable). */
    CHECK(called("A830Gmu::quiesceInterrupts")==linesOff+1 &&
          position("A830Gmu::quiesceInterrupts")<position("A830Gmu::collapseGxForCxOff"));
    cxGdsc=0;
    CHECK(powerOps.prepareCxCollapse(powerOps.context)==kIOReturnSuccess && called("A830Gmu::collapseGxForCxOff")==2);

    /* ---- The annibale profile (pagani-gpu-profile=1, the boot default; kernel-sequences sections 14 and 15) ------------- */
    b=board13t(A830ProfileAnnibale);b.knobs.status=2;
    CHECK(run(&b)==kIOReturnSuccess && adreno830_running() && adreno830_status.stage==A830SRunning);
    const char *annibaleOrder[]={"Sm8750CmdDbCopy","A830Votes::build","Sm8750RpmhHostRails","Sm8750GpuPowerOn","a830CxAhbTimeout",
        "Sm8750ScmInit","Sm8750ScmGpuInitRegs","A830Smmu::survey","A830Smmu::attachIrqs","a830CxTimerSeed",
        "A830GmuFirmware::load","A830Gmu::bind","A830Gmu::coldBoot","A830Gmu::attachInterrupts","A830Hfi::start",
        "A830Gmu::oobSet","A830Gmu::waitGxOn","A830Cp::startCp","A830Zap::load","A830Cp::finishSecure","A830Irq::start",
        "A830Fence::start","NativeAdrenoTimer::attach","A830PowerState::start","A830SelfTest::memWrite",
        "A830SelfTest::timestamps","A830SelfTest::coherence","A830SelfTest::record","A830Irq::attachCxHost",
        "A830Gmu::oobClear","native_adreno_publish","metal_commit","A830Dcvs::start"};
    last=-1;
    for(const char *name:annibaleOrder) {
        const long at=position(name);
        if(at<=last) {std::fprintf(stderr,"annibale: %s at %ld, expected after %ld\n",name,at,last);return 1;}
        last=at;
    }
    /* S0 set the profile before the vote tables (row 0: p1); S1 wrote the AHB timeouts once; the first vote is the 160 MHz
     * level 1 with its DDR level 2, and the power state and the DCVS start from it; OOB_GPU set once and, with IFPC
     * negotiated (the default), cleared once after S8 so the GMU may collapse GX (before IFPC the profile held it until slumber);
     * 332 never attached and S8 ran on polled fences; the DCVS ceiling is A830Dcvs's (no explicit maximum here). */
    CHECK(adreno830_profile()==A830ProfileAnnibale && profileAtVotes==A830ProfileAnnibale && adreno830_status.profile==1 &&
          adreno830_status.profile_set==1 && overlay.back()[0]=="GPU RUN 0M b0 g0/b0 s0 f0 h0 p1");
    CHECK(called("a830CxAhbTimeout")==1 && startLevel==1 && startBus==2 && powerLevel==1 && powerBus==2 &&
          lastDcvs.initialLevel==1 && lastDcvs.initialBus==2 && lastDcvs.maxMhz==734 && !lastDcvs.maxGiven);
    CHECK(called("A830Gmu::oobSet")==1 && called("A830Gmu::oobClear")==1 && !called("A830SelfTest::run") &&
          !called("A830Irq::attach") && called("A830SelfTest::record")==1 && called("coherence-2")==1);
    CHECK(a830_selftest_last.scratch==0x08750830 && a830_selftest_last.fence==1 && a830_selftest_last.cp_counter==7 &&
          a830_selftest_last.coherence.limit==2 && adreno830_status.coh_limit==2 && lastEnv.cohtest && lastEnv.recover);
    /* Without 332 the DCVS thread's fault poll retires completed jobs. */
    lastDcvsOps.pollFaults(lastDcvsOps.context);
    CHECK(called("native_adreno_retire_completed")==1);
    ++profileRuns;
    /* Its power operations: a GMU start sets OOB_GPU, the resume keeps it; a CX power-up writes the AHB timeouts again
     * after Sm8750GpuPowerOn, read back (a failure fails the power-up). */
    trace.clear();counts.clear();
    A830GmuStartArgs firstArgs={1,2,false,false,false};
    CHECK(powerOps.gmuStart(powerOps.context,&firstArgs,&step)==kIOReturnSuccess && called("A830Gmu::oobSet")==1 &&
          startLevel==1 && startBus==2);
    CHECK(powerOps.secureResume(powerOps.context,&step)==kIOReturnSuccess && called("finish-resume")==1 &&
          !called("A830Gmu::oobClear"));
    CHECK(powerOps.cxPowerOn(powerOps.context)==kIOReturnSuccess && called("a830CxAhbTimeout")==1 &&
          position("a830CxAhbTimeout")>position("Sm8750GpuPowerOn"));
    faults["a830CxAhbTimeout"]={kIOReturnIOError,0,0,0};
    CHECK(powerOps.cxPowerOn(powerOps.context)==kIOReturnIOError && called("a830CxAhbTimeout")==2);
    faults.clear();
    profileHooks+=4;
    /* pagani-gpu-stop at every stage: p1 on row 0 from S0 on; the AHB timeouts from S1; the OOB_GPU clear only once S8 ran
     * (IFPC negotiated: the start's OOB spans S8's GX checks). */
    for(uint8_t stage=0;stage<A830StageCount;++stage) {
        b=board13t(A830ProfileAnnibale);b.knobs.stop=stage;b.knobs.status=2;
        CHECK(run(&b)==kIOReturnSuccess && adreno830_status.stage==stage && adreno830_status.state==A830Stopped);
        char want[48];std::snprintf(want,sizeof want,"GPU S%u %s STOP ok ",stage,adreno830_stage_name(stage));
        const std::string &row=overlay.back()[0];
        CHECK(row.rfind(want,0)==0 && row.size()>3 && row.compare(row.size()-3,3," p1")==0 && overlay.back().size()==4);
        CHECK((stage>=A830SPower)==(called("a830CxAhbTimeout")==1) && (stage>=A830SZap)==(called("A830Zap::load")==1) &&
              (stage>=A830SFence)==(called("A830Gmu::oobClear")==1) && !called("A830Irq::attach"));
        ++profileStops;
    }
    /* The design profile writes the AHB timeouts in S1 only with pagani-gpu-ahbto=1 (M13 c), after the power-up. */
    b=board13t();b.knobs.ahbto=1;
    CHECK(run(&b)==kIOReturnSuccess && called("a830CxAhbTimeout")==1 &&
          position("a830CxAhbTimeout")>position("Sm8750GpuPowerOn") && position("a830CxAhbTimeout")<position("Sm8750ScmInit"));
    ++profileRuns;
    /* An explicit pagani-gpu-dcvs-max reaches the DCVS as given (it lifts the annibale 342 MHz ceiling, A830Dcvs). */
    b=board13t(A830ProfileAnnibale);b.flags|=1u<<Adreno830KnobDcvsMax;b.knobs.dcvs_max_mhz=607;
    CHECK(run(&b)==kIOReturnSuccess && lastDcvs.maxGiven && lastDcvs.maxMhz==607);
    ++profileRuns;

    /* ---- pagani-gpu-stop at every stage: stopped there, nothing of the later stages called -------------------------- */
    const char *firstOf[A830StageCount+1]={"Sm8750CmdDbCopy","Sm8750RpmhHostRails","Sm8750ScmInit","A830Smmu::survey",
        "a830CxTimerSeed","A830Gmu::bind","A830Cp::attach","A830Zap::init","A830Irq::start","NativeAdrenoSubmit::attach",
        "A830Dcvs::init",nullptr};
    for(uint8_t stage=0;stage<A830StageCount;++stage) {
        b=board13t();b.knobs.stop=stage;b.knobs.status=2;
        CHECK(run(&b)==kIOReturnSuccess);
        CHECK(adreno830_status.stage==stage && adreno830_status.state==A830Stopped && adreno830_status.reason==A830ReasonStopped);
        CHECK(called(firstOf[stage])>=1 && (!firstOf[stage+1] || !called(firstOf[stage+1])));
        CHECK((stage>=A830SMetal)==(called("native_adreno_publish")==1) && !adreno830_running());
        char want[40];std::snprintf(want,sizeof want,"GPU S%u %s STOP ok ",stage,adreno830_stage_name(stage));
        CHECK(overlay.back()[0].rfind(want,0)==0 && overlay.back().size()==4);
        ++stops;
    }
    /* stop=0 with status=2 keeps the M0 page shape: one publish of four rows. */
    b=board13t();b.knobs.stop=0;b.knobs.status=2;
    const uint32_t seq0=adreno830_status.seq;
    CHECK(run(&b)==kIOReturnSuccess && adreno830_status.seq==seq0+1 && overlay.size()==1 &&
          overlay[0][1]=="SOC 618 FC 0 BIN 190 FW ok" && overlay[0][2]=="ARC gfx 16 mx 15 cx 15 gmxc -");
    ++stops;

    /* ---- One injected failure per module call: that stage fails once, nothing retried or published ------------------ */
    auto inject=[&](const Point &point,uint32_t profile) {
        b=board13t(profile);
        faults.clear();
        faults[point.name]={kIOReturnIOError,point.step,point.reason,0};
        const IOReturn result=run(&b);
        faults.clear();
        if(result==kIOReturnSuccess || adreno830_status.state!=A830Failed || adreno830_status.stage!=point.stage ||
           adreno830_status.step!=point.step || adreno830_status.reason!=point.reason || called(point.name)!=1) {
            std::fprintf(stderr,"%s (profile %u): result %#x state %u stage %u step %#x reason %u calls %u\n",point.name,profile,
                         unsigned(result),adreno830_status.state,adreno830_status.stage,adreno830_status.step,
                         adreno830_status.reason,called(point.name));
            std::exit(1);
        }
        /* After S3 claimed the streams they go back to FAULT on a failure, until S9 published the services. */
        const bool published=!std::strcmp(point.name,"metal_commit") || point.stage==A830SDcvs;
        const bool claimed=(point.stage==A830SSmmu && position("A830Smmu::attachIrqs")>=0) || (point.stage>A830SSmmu && !published);
        CHECK(called("A830Smmu::releaseAll")==(claimed?1u:0u));
        CHECK(called("native_adreno_publish")==(published || !std::strcmp(point.name,"native_adreno_publish")?1u:0u));
        CHECK(!called("A830Dcvs::start") || !std::strcmp(point.name,"A830Dcvs::start"));
        CHECK(history.size()==1 && history[0]==adreno830_stage_title(point.stage) && !adreno830_running());
        /* A failure in S0 comes before the profile is in effect only when validation refused it: here S0 got that far. */
        CHECK(adreno830_status.profile_set==1 && adreno830_status.profile==profile);
    };
    for(const Point &point:points) {inject(point,A830ProfileDesign);++injected;}
    /* The annibale profile: the same calls but A830SelfTest::run (332), plus its own (S1 AHB timeouts, the polled S8). */
    std::vector<Point> annibalePoints;
    for(const Point &point:points)if(std::strcmp(point.name,"A830SelfTest::run"))annibalePoints.push_back(point);
    annibalePoints.push_back({"a830CxAhbTimeout",A830SPower,A830S1StepAhbTimeout,A830ReasonReadback});
    annibalePoints.push_back({"A830SelfTest::memWrite",A830SFence,A830S8StepReadback,A830ReasonUnexpectedState});
    annibalePoints.push_back({"A830SelfTest::coherence",A830SFence,A830S8StepV9a,A830ReasonHang});
    for(const Point &point:annibalePoints) {inject(point,A830ProfileAnnibale);++profileInjected;}
    /* S1: the AHB register that failed and what it read; S4: the DDR word the annibale comparison found different; S8: a
     * CP_MEM_WRITE that only missed its interrupt criteria (count + 1, woken by 332) does not stop the boot; V9c timeout. */
    b=board13t(A830ProfileAnnibale);faults["a830CxAhbTimeout"]={kIOReturnIOError,0,0,0};
    CHECK(run(&b)==kIOReturnIOError && adreno830_status.stage==A830SPower && adreno830_status.step==A830S1StepAhbTimeout &&
          adreno830_status.reason==A830ReasonReadback && adreno830_status.reg==0x3d9e048 && adreno830_status.value==0xffffffff &&
          adreno830_status.expect==0x1b12 && !called("Sm8750ScmInit"));
    {
        char want[80];std::snprintf(want,sizeof want,"GPU S1.30 POWER FAIL %08X 3D9E048=FFFFFFFF r7 p1",unsigned(kIOReturnIOError));
        CHECK(overlay.back()[0]==want);
    }
    faults.clear();
    b=board13t(A830ProfileAnnibale);loadMismatch=true;faults["A830GmuFirmware::load"]={kIOReturnIOError,0,0,0};
    CHECK(run(&b)==kIOReturnIOError && adreno830_status.stage==A830SFirmware && adreno830_status.step==A830S4StepGmuFirmware &&
          adreno830_status.reason==A830ReasonReadback && adreno830_status.reg==0x60001234 && adreno830_status.value==0x11 &&
          adreno830_status.expect==0x22);
    loadMismatch=false;faults.clear();
    for(const uint16_t irqStep:{uint16_t(A830S8StepIrq),uint16_t(A830S8StepWake)}) {
        b=board13t(A830ProfileAnnibale);faults["A830SelfTest::memWrite"]={kIOReturnIOError,irqStep,A830ReasonIrqWiring,0};
        CHECK(run(&b)==kIOReturnSuccess && adreno830_running() && called("A830SelfTest::coherence")==1 &&
              called("native_adreno_publish")==1 && a830_selftest_last.scratch==0x08750830);
        faults.clear();
    }
    b=board13t(A830ProfileAnnibale);b.knobs.cohtest=1;
    faults["A830SelfTest::coherence"]={kIOReturnTimeout,A830S8StepV9c,A830ReasonHang,0};
    CHECK(run(&b)==kIOReturnTimeout && adreno830_status.stage==A830SFence && adreno830_status.step==A830S8StepV9c &&
          adreno830_status.reason==A830ReasonHang && !called("native_adreno_publish") && called("A830Smmu::releaseAll")==1);
    faults.clear();
    profileInjected+=5;
    /* S9: a failed prepare or publish discards the prepared accelerator; a failed commit marks the direct service lost. */
    b=board13t();faults["metal_prepare"]={kIOReturnUnsupported,1,0,0};
    CHECK(run(&b)==kIOReturnUnsupported && called("metal_discard")==1 && !called("native_adreno_publish"));
    b=board13t();faults.clear();faults["native_adreno_publish"]={kIOReturnNoMemory,0,0,0};
    CHECK(run(&b)==kIOReturnNoMemory && called("metal_discard")==1 && !called("metal_commit"));
    b=board13t();faults.clear();faults["metal_commit"]={kIOReturnNoResources,0,0,0};
    CHECK(run(&b)==kIOReturnNoResources && called("native_adreno_device_lost")==1 && !called("A830Smmu::releaseAll"));
    faults.clear();
    injected+=3;

    /* ---- S5: three cold boots at most, a forced power-off between them, none after reason 22 or the GX check ---------- */
    b=board13t();faults["A830Gmu::coldBoot"]={kIOReturnTimeout,7,A830ReasonTimeout,2};
    CHECK(run(&b)==kIOReturnSuccess && called("A830Gmu::coldBoot")==3 && called("A830Gmu::forceOff")==2 &&
          adreno830_status.attempts==3 && adreno830_status.state==A830Done);
    b=board13t();faults.clear();faults["A830Gmu::coldBoot"]={kIOReturnTimeout,7,A830ReasonTimeout,0};
    CHECK(run(&b)==kIOReturnTimeout && called("A830Gmu::coldBoot")==3 && called("A830Gmu::forceOff")==2 &&
          adreno830_status.stage==A830SGmu && adreno830_status.step==7 && adreno830_status.reason==A830ReasonTimeout &&
          adreno830_status.attempts==3 && called("A830Smmu::releaseAll")==1 && ringTimingIova==0 && !fenceTimingSlots);
    b=board13t();faults.clear();faults["A830Hfi::start"]={kIOReturnIOError,0x18,A830ReasonGmuHostResource,0};
    CHECK(run(&b)==kIOReturnIOError && called("A830Gmu::coldBoot")==1 && !called("A830Gmu::forceOff") &&
          adreno830_status.reason==A830ReasonGmuHostResource && adreno830_status.step==0x18);
    b=board13t();faults.clear();faults["A830Gmu::waitGxOn"]={kIOReturnNotReady,0x21,A830ReasonUnexpectedState,0};
    CHECK(run(&b)==kIOReturnNotReady && called("A830Gmu::coldBoot")==1 && !called("A830Gmu::forceOff") &&
          adreno830_status.step==0x21 && adreno830_status.reason==A830ReasonUnexpectedState && !called("A830Cp::attach"));
    /* No first acknowledgement in the Linux queue layout: the retry uses the KGSL one. */
    b=board13t();faults.clear();faults["A830Hfi::start"]={kIOReturnTimeout,0x11,A830ReasonTimeout,1};
    CHECK(run(&b)==kIOReturnSuccess && called("hfi-linux")==1 && called("hfi-kgsl")==1 && called("A830Gmu::forceOff")==1);
    b=board13t();faults.clear();faults["A830Gmu::oobSet"]={kIOReturnTimeout,0x20,A830ReasonTimeout,1};
    CHECK(run(&b)==kIOReturnSuccess && called("A830Gmu::coldBoot")==2 && called("A830Gmu::forceOff")==1);
    faults.clear();
    injected+=6;
    testQualifiedHfi();

    /* ---- Residues decide nothing; the optional pieces only record ----------------------------------------------------- */
    b=board13t();sgfsrResidue=2;fsrResidue=0x402;
    faults["Sm8750SpeedBinRead"]={kIOReturnIOError,0,0,0};faults["A830Smmu::clearGlobalFault"]={kIOReturnIOError,0,0,0};
    faults["Sm8750ScmWaitqInfo"]={kIOReturnIOError,0,0,0};faults["A830Gmu::attachInterrupts"]={kIOReturnIOError,0,0,0};
    CHECK(run(&b)==kIOReturnSuccess && adreno830_running() && adreno830_status.sticky[A830StickySmmuGfsr]==2 &&
          adreno830_status.sticky[A830StickyCb0Fsr]==0x402);
    sgfsrResidue=fsrResidue=0;faults.clear();
    /* QMP (pagani-gpu-qmp=1): its result is recorded, a timeout does not stop S1. */
    b=board13t();b.knobs.qmp=1;faults["Sm8750AossQmpSendAcdState"]={kIOReturnTimeout,0,0,0};
    CHECK(run(&b)==kIOReturnSuccess && adreno830_status.qmp==A830QmpTimeout);
    faults.clear();
    b=board13t();b.knobs.qmp=1;
    CHECK(run(&b)==kIOReturnSuccess && adreno830_status.qmp==A830QmpDone && called("qmp-acd-off")==1 && !lastDcvs.acd &&
          position("Sm8750AossQmpSendAcdState")<position("Sm8750GpuPowerOn"));
    /* ACD (pagani-gpu-acd=1, P3): QMP val 1 first, then the ACD table in the HFI start and the DCVS ceiling for ACD; without
     * the AOP's answer ACD stays off and the boot goes on. */
    b=board13t();b.knobs.acd=1;
    CHECK(run(&b)==kIOReturnSuccess && called("qmp-acd-on")==1 && called("start-acd")==1 && lastDcvs.acd);
    b=board13t();b.knobs.acd=1;faults["Sm8750AossQmpSendAcdState"]={kIOReturnTimeout,0,0,0};
    CHECK(run(&b)==kIOReturnSuccess && !called("start-acd") && !lastDcvs.acd && adreno830_status.qmp==A830QmpTimeout);
    faults.clear();
    /* The system cache's slices are the kernel's: no window of the driver reaches its registers. */
    b=board13t();
    CHECK(run(&b)==kIOReturnSuccess);
    for(const auto &window:windows)CHECK(window.first<0x24000000 || window.first>=0x28000000);
    /* The host votes of the experiments (M11): LOW_SVS rails, DDR boot level 2, floor 0 after the first M9 answer. */
    b=board13t();b.knobs.rails=0;b.knobs.ddr_boot=2;b.knobs.ddr_floor=0;
    CHECK(run(&b)==kIOReturnSuccess && called("rails-lowsvs")==1 && ddrVotes.size()==2 && ddrVotes[0]==2136718 && ddrVotes[1]==0);
    /* pagani-gpu-hfi: Linux dependency votes (bit0), START after the OOB (bit1). */
    b=board13t();b.knobs.hfi=3;
    CHECK(run(&b)==kIOReturnSuccess && called("votes-linux")==1 && called("start-deferred")==1 && called("A830Hfi::sendStart")==1 &&
          position("A830Hfi::sendStart")>position("A830Gmu::oobSet"));
    /* pagani-gpu-dcvs=0 / perf=7. */
    b=board13t();b.knobs.dcvs=0;b.knobs.perf=7;
    CHECK(run(&b)==kIOReturnSuccess && !lastDcvs.governor && lastDcvs.fixedLevel==7);
    /* The DeviceInfo and the publish shell's input size follow the aperture the GPU context built: 16 GiB with a 34-bit input, or the
     * 4 GiB it fell back to; pagani-gpu-va=4 and =2 ask for less. macOS: 48 bits, nothing to ask for. */
    b=board13t();
    CHECK(run(&b)==kIOReturnSuccess && publishedInfo.va_start==0x20000000 && publishedInfo.va_size==kDefaultVaSize &&
          publishedInputBits==kDefaultInputBits);
    b=board13t();wideFallback=true;
    CHECK(run(&b)==kIOReturnSuccess && publishedInfo.va_size==0xE0000000ull && publishedInputBits==32);
    wideFallback=false;
#ifndef ADRENO830_MACOS
    b=board13t();b.knobs.va=2;
    CHECK(run(&b)==kIOReturnSuccess && publishedInfo.va_size==0x60000000 && publishedInputBits==32);
    b=board13t();b.knobs.va=4;
    CHECK(run(&b)==kIOReturnSuccess && publishedInfo.va_start==0x20000000 && publishedInfo.va_size==0xE0000000ull &&
          publishedInputBits==32);
    for(uint32_t none:{64u,128u,256u,512u}) {   /* not an aperture: S0 refuses it */
        b=board13t();b.knobs.va=none;
        CHECK(run(&b)!=kIOReturnSuccess);
    }
#endif
    /* An explicit opt-out restores the read-only profile. A failed recovery still stops S8. */
    b=board13t();
    std::map<std::string,uint32_t> optOut={{"pagani-gpu-cohtest",0}};
    Adreno830ParseKnobs(&b,getter,&optOut);
    CHECK((b.flags&(1u<<Adreno830KnobCohtest)) && run(&b)==kIOReturnSuccess && !lastEnv.cohtest &&
          called("coherence-1")==1 && publishedInfo.flags==NativeAdrenoDeviceClientIova);
    b=board13t();b.knobs.cohtest=1;faults["A830SelfTest::run"]={kIOReturnTimeout,A830S8StepV9c,A830ReasonHang,0};
    CHECK(run(&b)==kIOReturnTimeout && adreno830_status.stage==A830SFence && adreno830_status.step==A830S8StepV9c &&
          adreno830_status.reason==A830ReasonHang && !called("native_adreno_publish") && called("A830Smmu::releaseAll")==1);
    faults.clear();
    /* A SoC id that is not the board's stops S0 (ARCHITECTURE 4.1.2). */
    b=board13t();counts.clear();
    adreno830_start_reset();adreno830_set_os(&hostOs);trace.clear();counts["soc639"]=1;history.clear();
    CHECK(adreno830_start(&b)==kIOReturnUnsupported && adreno830_status.step==A830S0StepSocId && adreno830_status.value==639);
    runs+=16;

    /* ---- S0 board structure: every fault fails S0 once with its step and reason, before any hardware --------------- */
    auto expectFault=[&](const Adreno830Board *board,uint16_t step,uint16_t reason,IOReturn result,unsigned *counter=nullptr) {
        const IOReturn got=run(board);
        if(got!=result || adreno830_status.state!=A830Failed || adreno830_status.stage!=A830SInputs ||
           adreno830_status.step!=step || adreno830_status.reason!=reason || called("Sm8750CmdDbCopy") ||
           history.size()!=1 || history[0]!="GPU board inputs" || adreno830_status.profile_set) {
            std::fprintf(stderr,"board fault step %#x: result %d state %u step %#x reason %u\n",step,got,adreno830_status.state,
                         adreno830_status.step,adreno830_status.reason);
            std::exit(1);
        }
        ++(counter?*counter:boardFaults);
    };
    expectFault(nullptr,A830S0StepBoard,A830ReasonArgument,kIOReturnBadArgument);
    CHECK(overlay[0][0]=="GPU S0.01 INPUTS FAIL 00000001 0=00000000 r1");
    b=board13t();b.magic=0x41383341;expectFault(&b,A830S0StepBoard,A830ReasonArgument,kIOReturnBadArgument);
    b=board13t();b.version=2;expectFault(&b,A830S0StepBoard,A830ReasonArgument,kIOReturnBadArgument);
    const unsigned windowCount=sizeof Adreno830BoardWindows/sizeof Adreno830BoardWindows[0];
    CHECK(windowCount==14);
    for(unsigned i=0;i<windowCount;++i) {
        const uint16_t s=uint16_t(A830S0StepWindow+i);
        b=board13t();(b.*Adreno830BoardWindows[i]).phys=0;expectFault(&b,s,A830ReasonArgument,kIOReturnBadArgument);
        b=board13t();(b.*Adreno830BoardWindows[i]).bytes=0;expectFault(&b,s,A830ReasonArgument,kIOReturnBadArgument);
        b=board13t();(b.*Adreno830BoardWindows[i]).phys+=0x800;expectFault(&b,s,A830ReasonArgument,kIOReturnBadArgument);
        b=board13t();(b.*Adreno830BoardWindows[i]).bytes=~0ULL;expectFault(&b,s,A830ReasonArgument,kIOReturnBadArgument);
    }
    for(unsigned i=0;i<3;++i) {   /* optional windows: absent is fine, a malformed one is refused */
        b=board13t();(b.*Adreno830BoardOptionalWindows[i]).phys+=4;
        expectFault(&b,uint16_t(A830S0StepOptionalWindow+i),A830ReasonArgument,kIOReturnBadArgument);
    }
    b=board13t();b.chip_id=0;expectFault(&b,A830S0StepIdentity,A830ReasonArgument,kIOReturnBadArgument);
    b=board13t();b.soc_id=0;expectFault(&b,A830S0StepIdentity,A830ReasonArgument,kIOReturnBadArgument);
    uint32_t Adreno830Board::*irqs[]={&Adreno830Board::irq_gpu,&Adreno830Board::irq_cx_host,&Adreno830Board::irq_hfi,
        &Adreno830Board::irq_gmu,&Adreno830Board::irq_smmu_global};
    for(unsigned i=0;i<5;++i) {
        b=board13t();b.*irqs[i]=31;expectFault(&b,uint16_t(A830S0StepIrq+i),A830ReasonArgument,kIOReturnBadArgument);
    }
    b=board13t();b.irq_scm_waitq=5000;expectFault(&b,uint16_t(A830S0StepIrq+9),A830ReasonArgument,kIOReturnBadArgument);
    b=board13t();b.sid_lpac=b.sid_gpu;expectFault(&b,A830S0StepStreams,A830ReasonArgument,kIOReturnBadArgument);
    b=board13t();b.cb_gmu=b.cb_gpu;expectFault(&b,A830S0StepStreams,A830ReasonArgument,kIOReturnBadArgument);
    b=board13t();b.smmu_actlr=0;expectFault(&b,A830S0StepActlr,A830ReasonArgument,kIOReturnBadArgument);
    b=board13t();b.level_count[2]=17;expectFault(&b,A830S0StepLevels,A830ReasonArgument,kIOReturnBadArgument);
    b=board13t();b.initial_level[1]=11;expectFault(&b,A830S0StepLevels,A830ReasonArgument,kIOReturnBadArgument);
    b=board13t();b.common_level_count=12;expectFault(&b,A830S0StepLevels,A830ReasonArgument,kIOReturnBadArgument);
    b=board13t();b.ddr_kbps=nullptr;expectFault(&b,A830S0StepLevels,A830ReasonArgument,kIOReturnBadArgument);
    const struct {uint32_t Adreno830Board::Adreno830Knobs::*field;uint32_t bad;} knobs[]={
        {&Adreno830Board::Adreno830Knobs::status,4},{&Adreno830Board::Adreno830Knobs::rails,2},
        {&Adreno830Board::Adreno830Knobs::coherent,3},
        {&Adreno830Board::Adreno830Knobs::dcvs,2},
        {&Adreno830Board::Adreno830Knobs::speedbin,2},{&Adreno830Board::Adreno830Knobs::acd,2},
        {&Adreno830Board::Adreno830Knobs::diag,2},{&Adreno830Board::Adreno830Knobs::stop,11},
        {&Adreno830Board::Adreno830Knobs::dcvs_min_mhz,800},{&Adreno830Board::Adreno830Knobs::ddr_boot,12},
        {&Adreno830Board::Adreno830Knobs::ddr_floor,12},{&Adreno830Board::Adreno830Knobs::qmp,2},
        {&Adreno830Board::Adreno830Knobs::cohtest,2},
#ifdef ADRENO830_MACOS
        {&Adreno830Board::Adreno830Knobs::trace,3},
#else
        {&Adreno830Board::Adreno830Knobs::va,3},
#endif
        {&Adreno830Board::Adreno830Knobs::hfi,4},{&Adreno830Board::Adreno830Knobs::perf,0},
        {&Adreno830Board::Adreno830Knobs::actlr,0},{&Adreno830Board::Adreno830Knobs::slumber,3},
        {&Adreno830Board::Adreno830Knobs::ahbto,2}};
    for(const auto &knob:knobs) {
        b=board13t();b.knobs.*knob.field=knob.bad;expectFault(&b,A830S0StepKnobs,A830ReasonArgument,kIOReturnBadArgument);
    }
    b=board13t();b.knobs.profile=2;
    expectFault(&b,A830S0StepKnobs,A830ReasonArgument,kIOReturnBadArgument,&profileFaults);
    CHECK(adreno830_status.reg==Adreno830KnobProfile && adreno830_status.value==2 && adreno830_status.expect==1);
    /* perf above the selected table (11 levels) fails the level-table step, after the hardware reads. */
    b=board13t();b.knobs.perf=12;
    CHECK(run(&b)==kIOReturnBadArgument && adreno830_status.step==A830S0StepLevelTable && called("Sm8750GpuLevelsSelect")==1);
    ++boardFaults;
    for(unsigned i=0;i<4;++i) {   /* firmware: missing (weak default), short, corrupted */
        const uint16_t s=uint16_t(A830S0StepFirmware+i);
        b=board13t();(b.*Adreno830BoardFirmware[i]).length=0;expectFault(&b,s,A830ReasonFirmware,kIOReturnBadArgument);
        CHECK((adreno830_status.aux[0]&(A830S0FirmwareChecked|A830S0FirmwareOk))==A830S0FirmwareChecked);
        b=board13t();(b.*Adreno830BoardFirmware[i]).length-=1;expectFault(&b,s,A830ReasonFirmware,kIOReturnIOError);
        std::vector<uint8_t> corrupt=images[i];corrupt[corrupt.size()/2]^=1;
        b=board13t();(b.*Adreno830BoardFirmware[i]).bytes=corrupt.data();expectFault(&b,s,A830ReasonFirmware,kIOReturnIOError);
        CHECK(adreno830_status.reg==i && adreno830_status.value==images[i].size());
    }
    /* Without kernel services nothing runs (host builds must install them). */
    adreno830_start_reset();adreno830_set_os(nullptr);overlay.clear();
    b=board13t();
    CHECK(adreno830_start(&b)==kIOReturnNotReady && adreno830_status.state==A830Failed);
    ++boardFaults;

    /* ---- Boot arguments: defaults, explicit values and their flag bits, the pool and the board's ACTLR default ---------- */
    b=board13t();b.flags=~0u;
    std::map<std::string,uint32_t> none;
    Adreno830ParseKnobs(&b,getter,&none);
    CHECK(b.flags==(~0u&~((1u<<Adreno830KnobCount)-1u)) && b.knobs.stop==Adreno830StopNever &&
          b.knobs.status==1 && b.knobs.rails==1 && b.knobs.ddr_boot==11 && b.knobs.ddr_floor==11 && b.knobs.actlr==0x303 &&
          b.knobs.dcvs==1 && b.knobs.dcvs_min_mhz==160 && b.knobs.dcvs_max_mhz==734 && b.knobs.perf==2 &&
          b.knobs.coherent==0 && b.knobs.qmp==0 && b.knobs.cohtest==1 &&
          b.knobs.speedbin==0 && b.knobs.acd==0 && b.knobs.hfi==0 && b.knobs.diag==0 &&
          b.knobs.profile==A830ProfileAnnibale && b.knobs.trace==1);
#ifndef ADRENO830_MACOS
    CHECK(b.knobs.va==16);
#else
    {   /* the aperture a boot argument chose until W-091: given or not, nothing reads it and the whole input is opened */
        std::map<std::string,uint32_t> old={{"pagani-gpu-va",512}};
        Adreno830Board d=board13t();d.flags=0;
        Adreno830ParseKnobs(&d,getter,&old);
        CHECK(!d.flags);
        CHECK(run(&d)==kIOReturnSuccess && publishedInfo.va_size==kDefaultVaSize && publishedInputBits==48);
        ++knobCases;
    }
#endif
    ++knobCases;
    b=board13t();b.flags=0;b.smmu_actlr=0x32b;
    std::map<std::string,uint32_t> given={{"pagani-gpu-stop",0},{"pagani-gpu-status",2},{"pagani-gpu-rails",1},
        {"pagani-gpu-ddr",11},{"pagani-gpu-coherent",0},{"pagani-gpu-pool",256},{"pagani-gpu-diag",1},{"pagani-gpu",1}};
    Adreno830ParseKnobs(&b,getter,&given);
    CHECK(b.knobs.stop==0 && b.knobs.status==2 && b.knobs.rails==1 && b.knobs.ddr_boot==11 && b.knobs.coherent==0 &&
          b.knobs.diag==1 && b.knobs.actlr==0x32b && b.knobs.ddr_floor==11);
    CHECK(b.flags==((1u<<Adreno830KnobStop)|(1u<<Adreno830KnobStatus)|(1u<<Adreno830KnobRails)|(1u<<Adreno830KnobDdrBoot)|
                    (1u<<Adreno830KnobCoherent)|(1u<<Adreno830KnobDiag)));
    ++knobCases;
    {   /* the DDR floor follows an explicit boot level unless it is given itself */
        Adreno830Board d=board13t();
        std::map<std::string,uint32_t> ddrArgs={{"pagani-gpu-ddr",2}};
        Adreno830ParseKnobs(&d,getter,&ddrArgs);
        CHECK(d.knobs.ddr_boot==2 && d.knobs.ddr_floor==2);
        ddrArgs["pagani-gpu-ddr-floor"]=0;
        Adreno830ParseKnobs(&d,getter,&ddrArgs);
        CHECK(d.knobs.ddr_boot==2 && d.knobs.ddr_floor==0);
        ++knobCases;
    }
    for(unsigned i=0;i<Adreno830KnobCount;++i) {   /* each name reaches exactly its own field */
        b=board13t();b.flags=0;
        std::map<std::string,uint32_t> one={{Adreno830KnobTable[i].name,0x5a5a}};
        Adreno830ParseKnobs(&b,getter,&one);
        CHECK(b.flags==(1u<<i) && b.knobs.*Adreno830KnobTable[i].field==0x5a5a);
        for(unsigned j=0;j<Adreno830KnobCount;++j)
            if(j!=i && !(i==Adreno830KnobDdrBoot && j==Adreno830KnobDdrFloor))CHECK(b.knobs.*Adreno830KnobTable[j].field!=0x5a5a);
        /* the names after the design-era ones (profile, trace and performance controls) count on the profile line */
        ++(i<Adreno830KnobProfile?knobCases:profileKnobs);
    }
    {   /* the profile by name and its flag bit */
        Adreno830Board p=board13t();p.flags=0;
        std::map<std::string,uint32_t> args={{"pagani-gpu-profile",0}};
        Adreno830ParseKnobs(&p,getter,&args);
        CHECK(p.knobs.profile==A830ProfileDesign && p.flags==(1u<<Adreno830KnobProfile));
#ifdef ADRENO830_MACOS   /* one less: no pagani-gpu-va (and none in either pass for IFPC, which has no switch) */
        constexpr unsigned first=19;
#else
        constexpr unsigned first=20;
#endif
        CHECK(Adreno830KnobProfile==first && Adreno830KnobTrace==first+1 && Adreno830KnobMaxLevel==first+2 &&
              Adreno830KnobIrq==first+3 && Adreno830KnobTtarget==first+4 && Adreno830KnobScreenOff==first+5 && Adreno830KnobKopt==first+6 &&
              Adreno830KnobCount==first+7 &&
              !std::strcmp(Adreno830KnobTable[Adreno830KnobScreenOff].name,"pagani-screenoff") &&
              !std::strcmp(Adreno830KnobTable[Adreno830KnobKopt].name,"pagani-gpu-kopt") &&
              !std::strcmp(Adreno830KnobTable[Adreno830KnobProfile].name,"pagani-gpu-profile") &&
              !std::strcmp(Adreno830KnobTable[Adreno830KnobTrace].name,"pagani-gpu-trace"));
        ++profileKnobs;
    }

    /* ---- The annibale open items wired in (kernel-sequences 9.7, field-notes 9-1, section 14 rows 16, 19, 20): S6 hands the
     * CP its health hooks, failures of S6-S8 and hang verdicts drain the late HFI messages before the streams FAULT and the
     * status block is written, the S5 page shows the cold boot's TCM read-back, GENERAL_11 and RSC status. On a line of its
     * own, before the profile line. ----------------------------------------------------------------------------------- */
    unsigned wiringHooks=0,wiringDrains=0,wiringPages=0;
    auto gmuWord=[](uint32_t dword)->uint32_t & {
        std::vector<uint8_t> &window=windows[0x3d37000];
        CHECK(window.size()==0x68000);
        return *reinterpret_cast<uint32_t *>(window.data()+(4u*dword-A830_GMU_WIN_DELTA));
    };
    auto endsWith=[](const std::string &text,const char *tail) {
        const size_t n=std::strlen(tail);
        return text.size()>=n && text.compare(text.size()-n,n,tail)==0;
    };
    for(const uint32_t profile:{uint32_t(A830ProfileDesign),uint32_t(A830ProfileAnnibale)}) {
        b=board13t(profile);
        CHECK(run(&b)==kIOReturnSuccess && called("A830Cp::setHealth")==1 && cpHealth.global_fault && cpHealth.gmu_fault &&
              position("A830Cp::setHealth")>position("A830Cp::attach") && position("A830Cp::setHealth")<position("A830Cp::hwInit"));
        /* global_fault: sGFSR through the SMMU window, read only (a stale value under Gunyah stays as it was). */
        smmuRegs[A830_SMMU_GR0_SGFSR/4]=0x2;sgfsrStores=0;
        uint32_t sgfsr=0;
        CHECK(cpHealth.global_fault(cpHealth.cookie,&sgfsr)==0 && sgfsr==2 && !sgfsrStores && smmuRegs[A830_SMMU_GR0_SGFSR/4]==2);
        /* gmu_fault: one read-only poll of GMU2HOST bit 15 and the CM3_FW_INIT_RESULT NMI bits, else an earlier fatal. */
        uint32_t &info=gmuWord(A8XX_GMUCX_GMU2HOST_INTR_INFO),&init=gmuWord(A8XX_GMUCX_CM3_FW_INIT_RESULT);
        uint32_t &clear=gmuWord(A8XX_GMUCX_GMU2HOST_INTR_CLR);
        info=0x00800006;init=0x100;clear=0;
        CHECK(cpHealth.gmu_fault(cpHealth.cookie)==0);   /* queue bits and the Linux bit 23 are no fault */
        info=0x00008002;
        CHECK(uint32_t(cpHealth.gmu_fault(cpHealth.cookie))==0x00008002 && info==0x00008002 && !clear);   /* nothing cleared */
        info=0xffffffff;
        CHECK(cpHealth.gmu_fault(cpHealth.cookie)==0);   /* no answer is not a fault (A830Gmu reads it the same way) */
        info=0;init=0x500;
        CHECK(uint32_t(cpHealth.gmu_fault(cpHealth.cookie))==0x500 && init==0x500);
        init=0x100;
        A830GmuStartArgs restart={uint8_t(profile==A830ProfileAnnibale?1:2),2,false,false,false};
        gmuFatalAfterBoot=true;
        CHECK(powerOps.gmuStart(powerOps.context,&restart,&step)==kIOReturnSuccess);
        gmuFatalAfterBoot=false;
        CHECK(cpHealth.gmu_fault(cpHealth.cookie)==1);   /* a fatal bit a top half or pollFatal took */
        wiringHooks+=7;
    }
    /* S6-S8 failures drain once the module failed, before the streams FAULT, and the published FAIL page shows what was found
     * (the design profile's drain finds nothing: no L). */
    lateFound={};lateFound.late_messages=2;lateFound.late_acks=1;lateFound.late_errors=1;
    const struct {const char *name;uint8_t stage;uint16_t step,reason;unsigned row;bool annibale,design;} failing[]={
        {"A830Cp::startCp",A830SCp,A830CpStepMeInit,A830ReasonTimeout,3,true,true},
        {"A830Cp::finishSecure",A830SZap,A830CpStepSecureMode,A830ReasonTimeout,3,true,true},
        {"A830SelfTest::memWrite",A830SFence,A830S8StepReadback,A830ReasonUnexpectedState,2,true,false},
        {"A830SelfTest::run",A830SFence,A830S8StepAttach,A830ReasonIrqWiring,2,false,true}};
    for(const auto &point:failing)
        for(const uint32_t profile:{uint32_t(A830ProfileDesign),uint32_t(A830ProfileAnnibale)}) {
            if(!(profile==A830ProfileAnnibale?point.annibale:point.design))continue;
            b=board13t(profile);b.knobs.status=2;
            faults.clear();faults[point.name]={kIOReturnIOError,point.step,point.reason,0};
            CHECK(run(&b)==kIOReturnIOError && adreno830_status.stage==point.stage && adreno830_status.state==A830Failed &&
                  adreno830_status.step==point.step);
            faults.clear();
            CHECK(called("A830Hfi::drainLate")==1 && position("A830Hfi::drainLate")>position(point.name) &&
                  position("A830Hfi::drainLate")<position("A830Smmu::releaseAll"));
            const std::string &row=overlay.back()[point.row];
            if(profile==A830ProfileAnnibale)CHECK(adreno830_status.hfi_late==A830StatusLate(1,2,1,1) && endsWith(row," L2/1/1"));
            else CHECK(!adreno830_status.hfi_late && row.find(" L")==std::string::npos);
            ++wiringDrains;
        }
    /* No drain of the orchestrator's own for S5 (a failed HFI command drains itself, A830Hfi::transact) or S9. */
    for(const char *name:{"A830Gmu::waitGxOn","native_adreno_publish"}) {
        b=board13t(A830ProfileAnnibale);faults.clear();faults[name]={kIOReturnIOError,0x21,A830ReasonUnexpectedState,0};
        CHECK(run(&b)==kIOReturnIOError && !called("A830Hfi::drainLate") && !adreno830_status.hfi_late);
        ++wiringDrains;
    }
    b=board13t(A830ProfileAnnibale);b.knobs.status=2;lateOnStart=true;
    faults.clear();faults["A830Hfi::start"]={kIOReturnIOError,0x18,A830ReasonGmuHostResource,0};
    CHECK(run(&b)==kIOReturnIOError && adreno830_status.stage==A830SGmu && !called("A830Hfi::drainLate") &&
          adreno830_status.hfi_late==A830StatusLate(1,2,1,1) && endsWith(overlay.back()[2]," L2/1/1 G11 00000000"));
    lateOnStart=false;faults.clear();
    ++wiringDrains;
    /* The hang verdict (A830RecoveryOps::snapshot, before A830Recovery writes the status block): only with CX up and the GMU
     * running. */
    b=board13t(A830ProfileAnnibale);
    CHECK(run(&b)==kIOReturnSuccess && !adreno830_status.hfi_late);
    trace.clear();counts.clear();
    A830HangSnapshot hang={};
    recoveryOps.snapshot(recoveryOps.context,&hang);   /* CX down: no GMU register is read */
    CHECK(!called("A830Hfi::drainLate") && !adreno830_status.hfi_late);
    hang.cxOn=true;
    recoveryOps.snapshot(recoveryOps.context,&hang);
    CHECK(called("A830Hfi::drainLate")==1 && adreno830_status.hfi_late==A830StatusLate(1,2,1,1));
    /* Client-owned faults skip the 3 s late drain. A GMU watchdog bite still drains. */
    for(const uint8_t client:{A830FaultHang,A830FaultCpHwError,A830FaultWatchdog,A830FaultPageFault}) {
        hang.cause=client;
        recoveryOps.snapshot(recoveryOps.context,&hang);
    }
    CHECK(called("A830Hfi::drainLate")==1);
    hang.cause=A830FaultGmuWatchdog;
    recoveryOps.snapshot(recoveryOps.context,&hang);
    CHECK(called("A830Hfi::drainLate")==2);
    hang.cause=A830FaultNone;
    CHECK(powerOps.gmuForceOff(powerOps.context)==kIOReturnSuccess);
    recoveryOps.snapshot(recoveryOps.context,&hang);   /* a GMU forced off sends nothing */
    CHECK(called("A830Hfi::drainLate")==2);
    wiringDrains+=3;
    lateFound={};
    /* The S5 page of an S5 stop: the annibale cold boot's TCM words, GENERAL_11 and RSC status; the design reads none. */
    b=board13t(A830ProfileAnnibale);b.knobs.stop=A830SGmu;b.knobs.status=2;bootGeneral11=0x1234;
    CHECK(run(&b)==kIOReturnSuccess && adreno830_status.state==A830Stopped && adreno830_status.gmu_general11==0x1234);
    CHECK(overlay.back()[1]=="GMU FW 50010019 HFI 20070001 INIT 00000100 37ms TCM 139" &&
          overlay.back()[2]=="HFI M1 0 M2 0 M6 0 M8 0 M9 0 G11 00001234" &&
          overlay.back()[3]=="OOB 150us GX 00000000 RPMH 0 AO 00000000 RSC 00010000");
    bootGeneral11=0;
    b=board13t();b.knobs.stop=A830SGmu;b.knobs.status=2;
    CHECK(run(&b)==kIOReturnSuccess && !adreno830_status.gmu_general11);
    CHECK(overlay.back()[1]=="GMU FW 50010019 HFI 20070001 INIT 00000100 37ms" && overlay.back()[2]=="HFI M1 0 M2 0 M6 0 M8 0 M9 0" &&
          overlay.back()[3]=="OOB 150us GX 00000000 RPMH 0 AO 00000000");
    wiringPages+=2;

    /* ---- The performance switches (2026-10-30): pagani-gpu-maxlevel and pagani-gpu-irq, both 0 by default ----------------
     * Counted on a line of their own, so the pinned line keeps its counts. The RUN row gets the run page's knobs through the
     * real status block: adreno830_status_dcvs is what the DCVS thread calls once a second. */
    unsigned perfRuns=0,perfRows=0,perfFaults=0,perfKnobs=0;
    {
        const uint16_t residency[11]={0,0,0,0,0,0,0,0,1000,0,0};
        /* Defaults: the first round unchanged (no full table, no ceiling level, 332 untouched, no mask of A830Irq's own). */
        b=board13t(A830ProfileAnnibale);b.knobs.status=2;
        CHECK(b.knobs.maxlevel==0 && b.knobs.irq==0);
        CHECK(run(&b)==kIOReturnSuccess && !called("votes-full") && lastDcvs.maxLevel==0 && !called("A830Irq::attach") &&
              irqOwnMask==0 && called("memwrite-polled")==1 && irqSeen && !irqSeen->attached());
        CHECK(called("smmu-attach-710")==1 && called("smmu-attach-712")==1 &&
              !(adreno830_status.irq_off&(A830SmmuIrqOffGpu|A830SmmuIrqOffGmu)));
        adreno830_status_dcvs(342,990,3,3,160,342,1,3,residency);
        CHECK(overlay.back()[0]=="GPU RUN 342M b99 g3/b3 s0 f0 h0 p1" && overlay.back()[1]=="DCVS 160-342 t0/0/0");
        ++perfRuns;++perfRows;
        /* pagani-gpu-maxlevel=9: the whole table to the GMU (A830VotesFullTable), the first vote still the 160 MHz level 1
         * with DDR level 2, the DCVS ceiling at level 9; the RUN row ends with m9 and the DCVS row lists the 11 levels. */
        b=board13t(A830ProfileAnnibale);b.knobs.status=2;b.knobs.maxlevel=9;
        CHECK(run(&b)==kIOReturnSuccess && adreno830_running() && called("votes-full")==1 && lastDcvs.maxLevel==9 &&
              startLevel==1 && startBus==2 && lastDcvs.initialLevel==1 && lastDcvs.initialBus==2 && !lastDcvs.maxGiven &&
              powerLevel==1 && powerBus==2 && !called("A830Irq::attach"));
        adreno830_status_dcvs(734,990,9,8,160,734,1,11,residency);
        CHECK(overlay.back()[0]=="GPU RUN 734M b99 g9/b8 s0 f0 h0 p1 m9" &&
              overlay.back()[1]=="DCVS 160-734 t0/0/0/0/0/0/0/0/1000/0/0");
        ++perfRuns;++perfRows;
        /* Beyond the table (16 > 11 levels): accepted, the top is A830Dcvs's to pick. The design profile: its table is whole
         * already, n is only the DCVS ceiling, the first vote stays the board's initial level. */
        b=board13t(A830ProfileAnnibale);b.knobs.maxlevel=16;
        CHECK(run(&b)==kIOReturnSuccess && called("votes-full")==1 && lastDcvs.maxLevel==16);
        b=board13t();b.knobs.maxlevel=7;
        CHECK(run(&b)==kIOReturnSuccess && called("votes-full")==1 && lastDcvs.maxLevel==7 && startLevel==2);
        perfRuns+=2;
        /* pagani-gpu-irq=1: S8 attaches 332 before the CP_MEM_WRITE check with A830Irq owning the mask of the rings' two interrupts, the check
         * runs with the line live, and the DCVS fault poll leaves the retiring to the fence interrupt. */
        b=board13t(A830ProfileAnnibale);b.knobs.status=2;b.knobs.irq=1;
        CHECK(run(&b)==kIOReturnSuccess && adreno830_running() && called("A830Irq::attach")==1 &&
              irqOwnMask==A830_INT_MASK_RINGS && position("A830Irq::attach")>position("A830PowerState::start") &&
              position("A830Irq::attach")<position("A830SelfTest::memWrite") && called("memwrite-irq")==1 &&
              !called("A830Irq::fallBack") && irqSeen->attached() && !irqSeen->off() && !called("A830SelfTest::run") &&
              a830_selftest_last.attach_result==uint32_t(kIOReturnSuccess));
        lastDcvsOps.pollFaults(lastDcvsOps.context);
        CHECK(!called("native_adreno_retire_completed"));
        adreno830_status_dcvs(342,990,3,3,160,342,1,3,residency);
        CHECK(overlay.back()[0]=="GPU RUN 342M b99 g3/b3 s0 f0 h0 p1 i1");
        ++perfRuns;++perfRows;
        /* A refused attach is recorded (irq_off bit 0) and S8 goes on polled; the DCVS thread retires; the row says i0. */
        b=board13t(A830ProfileAnnibale);b.knobs.status=2;b.knobs.irq=1;
        faults["A830Irq::attach"]={kIOReturnNoResources,0,0,0};
        CHECK(run(&b)==kIOReturnSuccess && adreno830_running() && called("A830Irq::attach")==1 && called("memwrite-polled")==1 &&
              !called("A830Irq::fallBack") && irqSeen->off() && !irqSeen->attached() &&
              a830_selftest_last.attach_result==uint32_t(kIOReturnNoResources) && (adreno830_status.irq_off&A830IrqOffGpu));
        faults.clear();
        lastDcvsOps.pollFaults(lastDcvsOps.context);
        CHECK(called("native_adreno_retire_completed")==1);
        adreno830_status_dcvs(342,990,3,3,160,342,1,3,residency);
        CHECK(overlay.back()[0]=="GPU RUN 342M b99 g3/b3 s0 f0 h0 r23 p1 i0");
        ++perfRuns;++perfRows;
        /* Attached, but the fence interrupt did not come (count) or did not wake the waiter: 332 off for the boot
         * (A830Irq::fallBack), S8 goes on polled, the DCVS thread retires. */
        for(const uint16_t irqStep:{uint16_t(A830S8StepIrq),uint16_t(A830S8StepWake)}) {
            b=board13t(A830ProfileAnnibale);b.knobs.irq=1;
            faults["A830SelfTest::memWrite"]={kIOReturnIOError,irqStep,A830ReasonIrqWiring,0};
            CHECK(run(&b)==kIOReturnSuccess && adreno830_running() && called("memwrite-irq")==1 &&
                  called("A830Irq::fallBack")==1 && irqSeen->attached() && irqSeen->off() && irqSeen->polled() &&
                  called("A830SelfTest::coherence")==1 && called("native_adreno_publish")==1);
            faults.clear();
            lastDcvsOps.pollFaults(lastDcvsOps.context);
            CHECK(called("native_adreno_retire_completed")==1);
            ++perfRuns;
        }
        /* A CP_MEM_WRITE that really failed (read-back) still fails S8, as it does without the switch. */
        b=board13t(A830ProfileAnnibale);b.knobs.irq=1;
        faults["A830SelfTest::memWrite"]={kIOReturnIOError,A830S8StepReadback,A830ReasonUnexpectedState,0};
        CHECK(run(&b)==kIOReturnIOError && adreno830_status.stage==A830SFence && adreno830_status.step==A830S8StepReadback &&
              !called("A830Irq::fallBack") && !called("native_adreno_publish"));
        faults.clear();
        ++perfRuns;
        /* Both switches together. */
        b=board13t(A830ProfileAnnibale);b.knobs.status=2;b.knobs.maxlevel=11;b.knobs.irq=1;
        CHECK(run(&b)==kIOReturnSuccess && called("votes-full")==1 && lastDcvs.maxLevel==11 && called("memwrite-irq")==1 &&
              irqOwnMask==A830_INT_MASK_RINGS);
        adreno830_status_dcvs(734,990,9,8,160,734,1,11,residency);
        CHECK(overlay.back()[0]=="GPU RUN 734M b99 g9/b8 s0 f0 h0 p1 m11 i1");
        ++perfRuns;++perfRows;
        /* The design profile: 332 is the self-test's (attached by run()), the mask stays A830Cp's (own_mask 0). */
        b=board13t();b.knobs.irq=1;
        CHECK(run(&b)==kIOReturnSuccess && irqOwnMask==0 && called("A830SelfTest::run")==1 && called("A830Irq::attach")==1 &&
              !called("A830SelfTest::memWrite"));
        ++perfRuns;
        /* S0 refuses maxlevel above Adreno830LevelMax (16) and irq above 1 before anything runs (step 0x49, reason 1). */
        b=board13t(A830ProfileAnnibale);b.knobs.maxlevel=17;
        expectFault(&b,A830S0StepKnobs,A830ReasonArgument,kIOReturnBadArgument,&perfFaults);
        CHECK(adreno830_status.reg==Adreno830KnobMaxLevel && adreno830_status.value==17 && adreno830_status.expect==16);
        b=board13t(A830ProfileAnnibale);b.knobs.irq=2;
        expectFault(&b,A830S0StepKnobs,A830ReasonArgument,kIOReturnBadArgument,&perfFaults);
        CHECK(adreno830_status.reg==Adreno830KnobIrq && adreno830_status.value==2 && adreno830_status.expect==1);
        /* The boot arguments by name: 0 when absent, the given values and their flag bits. */
        Adreno830Board p=board13t();p.flags=0;
        std::map<std::string,uint32_t> absent;
        Adreno830ParseKnobs(&p,getter,&absent);
        CHECK(p.knobs.maxlevel==0 && p.knobs.irq==0 && !(p.flags&((1u<<Adreno830KnobMaxLevel)|(1u<<Adreno830KnobIrq))));
        std::map<std::string,uint32_t> args={{"pagani-gpu-maxlevel",9},{"pagani-gpu-irq",1}};
        Adreno830ParseKnobs(&p,getter,&args);
        CHECK(p.knobs.maxlevel==9 && p.knobs.irq==1 && p.flags==((1u<<Adreno830KnobMaxLevel)|(1u<<Adreno830KnobIrq)) &&
              !std::strcmp(Adreno830KnobTable[Adreno830KnobMaxLevel].name,"pagani-gpu-maxlevel") &&
              !std::strcmp(Adreno830KnobTable[Adreno830KnobIrq].name,"pagani-gpu-irq"));
        perfKnobs+=2;
        /* pagani-gpu-ttarget (2026-10-30): the design thermal loop's target, 95 C when absent, handed to the DCVS in deci-C;
         * S0 refuses it outside 50..100 C (step 0x49, reason 1). */
        Adreno830Board t=board13t();t.flags=0;
        Adreno830ParseKnobs(&t,getter,&absent);
        CHECK(t.knobs.ttarget==95 && !(t.flags&(1u<<Adreno830KnobTtarget)));
        std::map<std::string,uint32_t> target={{"pagani-gpu-ttarget",75}};
        Adreno830ParseKnobs(&t,getter,&target);
        CHECK(t.knobs.ttarget==75 && t.flags==(1u<<Adreno830KnobTtarget) &&
              !std::strcmp(Adreno830KnobTable[Adreno830KnobTtarget].name,"pagani-gpu-ttarget"));
        perfKnobs+=2;
        b=board13t();
        CHECK(run(&b)==kIOReturnSuccess && lastDcvs.thermalTargetDeci==950);
        b=board13t();b.knobs.ttarget=75;
        CHECK(run(&b)==kIOReturnSuccess && lastDcvs.thermalTargetDeci==750);
        b=board13t(A830ProfileAnnibale);b.knobs.ttarget=100;
        CHECK(run(&b)==kIOReturnSuccess && lastDcvs.thermalTargetDeci==1000);
        perfRuns+=3;
        b=board13t();b.knobs.ttarget=101;
        expectFault(&b,A830S0StepKnobs,A830ReasonArgument,kIOReturnBadArgument,&perfFaults);
        CHECK(adreno830_status.reg==Adreno830KnobTtarget && adreno830_status.value==101 && adreno830_status.expect==100);
        b=board13t();b.knobs.ttarget=49;
        expectFault(&b,A830S0StepKnobs,A830ReasonArgument,kIOReturnBadArgument,&perfFaults);
        CHECK(adreno830_status.reg==Adreno830KnobTtarget && adreno830_status.value==49 && adreno830_status.expect==50);
    }

    /* ---- pagani-screenoff (bits 1 and 3 are the GPU's; the others belong to the CPU governor and the panel): the screen rule of
     * the power state machine, CX kept by default, the full collapse with bit 3; no value is refused (S0 checks no range), and
     * without bit 1 nothing changes (P0 as before). ---------------------------------------------------------------------- */
    unsigned screenRuns=0;
    {
        const struct {uint32_t bits;uint8_t mode;} cases[]={{0,A830SlumberOff},{1,A830SlumberOff},{4,A830SlumberOff},
            {5,A830SlumberOff},{8,A830SlumberOff},{2,A830SlumberCxKeep},{3,A830SlumberCxKeep},{7,A830SlumberCxKeep},
            {10,A830SlumberFull},{15,A830SlumberFull},{0xfffffff5u,A830SlumberOff},{0xffffffffu,A830SlumberFull}};
        for(const auto &c:cases)
            for(const uint32_t profile:{uint32_t(A830ProfileDesign),uint32_t(A830ProfileAnnibale)}) {
                b=board13t(profile);b.knobs.screenoff=c.bits;
                CHECK(run(&b)==kIOReturnSuccess && powerStarted && powerConfig.screenSlumber==c.mode &&
                      powerConfig.screenIdleMs==1000 && powerConfig.slumber==A830SlumberOff && powerConfig.ifpc);   /* IFPC: always */
                ++screenRuns;
            }
        Adreno830Board k=board13t();k.flags=0;
        std::map<std::string,uint32_t> args={{"pagani-screenoff",7}};
        Adreno830ParseKnobs(&k,getter,&args);
        CHECK(k.knobs.screenoff==7 && k.flags==(1u<<Adreno830KnobScreenOff));
        Adreno830ParseKnobs(&k,getter,&none);
        CHECK(k.knobs.screenoff==0 && !(k.flags&(1u<<Adreno830KnobScreenOff)));
    }
    /* ---- pagani-gpu-kopt (NativeAdrenoKopt.h): default bits on when absent, S0 stores what it accepted before S3 maintains the pool,
     * and a bit this build does not have is refused (step 0x49, reason 1). ------------------------------------------------ */
    unsigned koptCases=0;
    {
        CHECK(NativeAdrenoKoptAll==63);
        Adreno830Board k=board13t();k.flags=0;
        Adreno830ParseKnobs(&k,getter,&none);
        CHECK(k.knobs.kopt==NativeAdrenoKoptSupported && !(k.flags&(1u<<Adreno830KnobKopt)));
        std::map<std::string,uint32_t> args={{"pagani-gpu-kopt",0}};
        Adreno830ParseKnobs(&k,getter,&args);
        CHECK(k.knobs.kopt==0 && k.flags==(1u<<Adreno830KnobKopt));
        koptCases+=2;
        for(const uint32_t bits:{uint32_t(NativeAdrenoKoptAll),0u,uint32_t(NativeAdrenoKoptMeter|NativeAdrenoKoptPoolZero),
                                 uint32_t(NativeAdrenoKoptSupported)}) {
            b=board13t();b.knobs.kopt=bits;lastKopt=0xdead;
            CHECK(run(&b)==kIOReturnSuccess && lastKopt==bits);
            ++koptCases;
        }
        b=board13t();b.knobs.kopt=NativeAdrenoKoptSupported+1u;lastKopt=0xdead;
        expectFault(&b,A830S0StepKnobs,A830ReasonArgument,kIOReturnBadArgument,&koptCases);
        CHECK(adreno830_status.reg==Adreno830KnobKopt && adreno830_status.value==128 && adreno830_status.expect==127 && lastKopt==0xdead);
    }
    /* ---- pagani-diag (not a knob of this driver: no flag bit, no table row): the run-time lines of ARCHITECTURE 8.8 and 6.2 stay off without it,
     * S0 hands it to the status block before anything logs, and a board that is not one (no magic) leaves them off. --------- */
    unsigned diagCases=0;
    {
        Adreno830Board d=board13t();d.flags=0;d.system_diag=7;
        Adreno830ParseKnobs(&d,getter,&none);
        CHECK(d.system_diag==0 && d.flags==0);
        std::map<std::string,uint32_t> args={{"pagani-diag",1}};
        Adreno830ParseKnobs(&d,getter,&args);
        CHECK(d.system_diag==1 && d.flags==0);
        args={{"pagani-gpu-diag",1}};
        Adreno830ParseKnobs(&d,getter,&args);
        CHECK(d.system_diag==0 && d.knobs.diag==1);
        diagCases+=3;
        b=board13t();b.system_diag=1;
        CHECK(run(&b)==kIOReturnSuccess && adreno830_status_current_diag());
        b=board13t();b.system_diag=0;
        CHECK(run(&b)==kIOReturnSuccess && !adreno830_status_current_diag());
        diagCases+=2;
    }
#ifdef ADRENO830_MACOS
    /* ---- UniXNU-piano: piano-gpu-idle (A830Idle.h) through the board hook: 0 as before; 1 the 250 ms idle window,
     * event-driven touch pre-wake; 2 also P1's full slumber after idle-ms (unless pagani-gpu-slumber chose) and the idle votes on the DCVS
     * thread: down after the quiet time (DDR to the display's floor), up at the next submission to the DDR floor S5 left, a line for each; a failed vote puts back what went down and ends them for the boot. --- */
    unsigned idleCases=0;
    {
        struct Mode {uint8_t mode;bool slumber,knob;uint8_t want;bool tick;};
        /* tick: from mode 1 on (mode 1: for its run-time switch, piano-gpu-idle-votes; it returns at once while that is off) */
        const Mode modes[]={{0,true,false,A830SlumberOff,false},{1,true,false,A830SlumberOff,true},
            {2,true,false,A830SlumberFull,true},{2,false,false,A830SlumberOff,true},{2,true,true,A830SlumberOff,true}};
        for(const Mode &m:modes) {
            testIdle=A830IdleConfig{};testIdle.mode=m.mode;testIdle.slumber=m.slumber;
            b=board13t();
            if(m.knob) {b.knobs.slumber=0;b.flags|=1u<<Adreno830KnobSlumber;}
            CHECK(run(&b)==kIOReturnSuccess && powerStarted);
            CHECK(powerConfig.slumber==m.want && powerConfig.touchPrewake &&
                  lastDcvs.touchBoostKhz==607000 && lastDcvs.touchHoldMs==120 && lastDcvsOps.inputAllowed &&
                  (m.want==A830SlumberOff || powerConfig.idleMs==1000));
            CHECK((lastDcvsOps.idleTick!=nullptr)==m.tick);
            A830IdleVotesState state{};
            adreno830_idle_votes_state(&state);
            CHECK(state.cxVlvl==0x140 && state.mxVlvl==0x140 && called("rails-top")==1 && called("rails-idle")==1);
            CHECK(position("A830Hfi::start")<position("Sm8750RpmhHostRailsIdle") &&
                  position("Sm8750RpmhHostRailsIdle")<position("A830Dcvs::start"));
            ++idleCases;
        }
        /* A failed handoff restores S1's rail vote and reports the transport error even with the DDR follow off. */
        testIdle=A830IdleConfig{};
        idleEvents.clear();
        faults["Sm8750RpmhHostRailsIdle"]={kIOReturnTimeout,0,0,0};
        b=board13t();
        CHECK(run(&b)==kIOReturnSuccess && called("rails-top")==2);
        CHECK(idleEvents.size()==1 && idleEvents[0].kind==A830IdleEventRailFloorFailed &&
              idleEvents[0].result==Sm8750RpmhTimeout && idleEvents[0].cxVlvl==0x1f0);
        faults.erase("Sm8750RpmhHostRailsIdle");
        ++idleCases;
        /* Mode 2 by default: the boot DDR vote (level 11) falls to the display's floor at S10, after S5's, before the DCVS starts. */
        testIdle=A830IdleConfig{};testIdle.mode=2;testIdle.ddrLevel=5;
        idleEvents.clear();
        b=board13t();
        CHECK(run(&b)==kIOReturnSuccess && ddrVotes==std::vector<uint32_t>({18597656,6671875}) && lastDcvs.hostFloorKbps==6671875);
        CHECK(position("Sm8750RpmhHostDdr")<position("A830Dcvs::init") && trace[size_t(position("A830Dcvs::init"))-1]=="Sm8750RpmhHostDdr");
        CHECK(idleEvents.size()==1 && idleEvents[0].kind==A830IdleEventFloor && idleEvents[0].result==0 && idleEvents[0].ddrLevel==5);
        auto tick=lastDcvsOps.idleTick;
        const uint64_t s=5000000000ull,ms=1000000ull;
        ddrVotes.clear();idleEvents.clear();
        unsigned top=called("rails-top");
        CHECK(tick(nullptr,s+1000*ms,true,s)==0 && ddrVotes.empty() && called("rails-idle")==2 && trace.back()=="Sm8750RpmhHostRailsIdle");
        CHECK(idleEvents.size()==1 && idleEvents[0].kind==A830IdleEventDown && idleEvents[0].ddrLevel==5);
        CHECK(tick(nullptr,s+2001*ms,true,s+2000*ms)==0 && ddrVotes.empty() && called("rails-top")==top);
        CHECK(idleEvents.size()==2 && idleEvents[1].kind==A830IdleEventUp && idleEvents[1].ddrLevel==5);
        ++idleCases;
        /* A failed floor vote: the boot vote stays, the line says so, the idle votes carry the DDR. */
        ddrFailKbps=6671875;
        idleEvents.clear();
        b=board13t();
        CHECK(run(&b)==kIOReturnSuccess && lastDcvs.hostFloorKbps==18597656 && ddrVotes==std::vector<uint32_t>({18597656}));
        CHECK(idleEvents.size()==1 && idleEvents[0].kind==A830IdleEventFloor && idleEvents[0].result==Sm8750RpmhTimeout &&
              idleEvents[0].ddrLevel==11);
        ddrFailKbps=0;
        ++idleCases;
        /* piano-gpu-ddr-floor given (here the boot level): no S10 drop; the idle votes take the DDR down and back. */
        b=board13t();b.knobs.ddr_floor=11;b.flags|=1u<<Adreno830KnobDdrFloor;
        CHECK(run(&b)==kIOReturnSuccess && ddrVotes==std::vector<uint32_t>({18597656}));
        tick=lastDcvsOps.idleTick;
        ddrVotes.clear();idleEvents.clear();
        top=called("rails-top");
        CHECK(tick(nullptr,s+500*ms,true,s)==s+1000*ms && ddrVotes.empty() && called("rails-idle")==1);
        CHECK(tick(nullptr,s+1000*ms,false,s)==0 && ddrVotes.empty());      /* work in flight */
        CHECK(tick(nullptr,s+1000*ms,true,s)==0 && ddrVotes==std::vector<uint32_t>({6671875}) && called("rails-idle")==2);
        CHECK(trace.size()>=2 && trace[trace.size()-2]=="Sm8750RpmhHostDdr" && trace.back()=="Sm8750RpmhHostRailsIdle");
        CHECK(idleEvents.size()==1 && idleEvents[0].kind==A830IdleEventDown && idleEvents[0].ms==1000 && idleEvents[0].count==1 &&
              idleEvents[0].ddrLevel==5 && idleEvents[0].ddrKbps==6671875);
        CHECK(tick(nullptr,s+9000*ms,true,s)==0 && ddrVotes.size()==1 && called("rails-top")==top);
        CHECK(tick(nullptr,s+9001*ms,true,s+9000*ms)==0 && ddrVotes.size()==2 && ddrVotes[1]==18597656 &&
              called("rails-top")==top);
        CHECK(trace.back()=="Sm8750RpmhHostDdr");
        CHECK(idleEvents.size()==2 && idleEvents[1].kind==A830IdleEventUp && idleEvents[1].ms==8001 && idleEvents[1].ddrLevel==11);
        /* A minute after the first look: the summary (one down, one up, 8 s down of 60 s: 133 permille). */
        CHECK(tick(nullptr,s+60600*ms,false,s+9000*ms)==0 && idleEvents.size()==3 && idleEvents[2].kind==A830IdleEventSummary &&
              idleEvents[2].downs==1 && idleEvents[2].ups==1 && idleEvents[2].downPermille==133);
        /* A failed rails vote: the DDR that went down comes back, one Failed line, and never again this boot. */
        faults["Sm8750RpmhHostRailsIdle"]={kIOReturnTimeout,0,0,0};
        CHECK(tick(nullptr,s+70000*ms,true,s+9000*ms)==0 && ddrVotes.size()==4 && ddrVotes[2]==6671875 && ddrVotes[3]==18597656);
        CHECK(idleEvents.size()==4 && idleEvents[3].kind==A830IdleEventFailed && idleEvents[3].result==Sm8750RpmhTimeout);
        faults.erase("Sm8750RpmhHostRailsIdle");
        CHECK(tick(nullptr,s+90000*ms,true,s+9000*ms)==0 && ddrVotes.size()==4 && idleEvents.size()==4);
        ++idleCases;
        /* ---- idle-power (2026-11-29): mode 1's run-time switch (adreno830_idle_votes_set, machdep.piano_gpu_idle_votes). The daily
         * line: mode 1, piano-gpu-ddr-floor=11. Off: the tick touches nothing, however long the quiet. Rails only, DDR only, both;
         * a submission restores DDR; off under votes that are down brings them back at the next look; a change of
         * the mask goes up and down again; the state for the status line; mode 2 and a mask above 3 refuse the switch. --- */
        testIdle=A830IdleConfig{};testIdle.mode=1;testIdle.ddrLevel=5;
        b=board13t();b.knobs.ddr_floor=11;b.flags|=1u<<Adreno830KnobDdrFloor;
        CHECK(run(&b)==kIOReturnSuccess && ddrVotes==std::vector<uint32_t>({18597656}) && powerConfig.slumber==A830SlumberOff);
        tick=lastDcvsOps.idleTick;
        CHECK(tick!=nullptr);
        ddrVotes.clear();idleEvents.clear();
        top=called("rails-top");
        A830IdleVotesState st{};
        adreno830_idle_votes_state(&st);
        CHECK(st.mode==1 && st.mask==0 && !st.down && !st.downs && st.ddrKbps==18597656);
        CHECK(tick(nullptr,s+500*ms,true,s)==0 && tick(nullptr,s+60000*ms,true,s)==0 && tick(nullptr,s+700000*ms,true,s)==0);
        CHECK(ddrVotes.empty() && called("rails-idle")==1 && called("rails-top")==top && idleEvents.empty());   /* off: as before */
        CHECK(adreno830_idle_votes_set(4)==-1 && adreno830_idle_votes_set(A830IdleVotesRails)==0);
        const uint64_t u=s+800000*ms;   /* the last submission from here on */
        CHECK(tick(nullptr,u+200*ms,true,u)==u+1000*ms && called("rails-idle")==1);            /* not quiet long enough yet */
        CHECK(tick(nullptr,u+1000*ms,false,u)==0 && called("rails-idle")==1);                  /* work in flight */
        CHECK(tick(nullptr,u+1000*ms,true,u)==0 && called("rails-idle")==2 && ddrVotes.empty());   /* rails only: the DDR stays */
        CHECK(idleEvents.size()==1 && idleEvents[0].kind==A830IdleEventDown && idleEvents[0].ddrLevel==11);
        adreno830_idle_votes_state(&st);
        CHECK(st.mask==1 && st.applied==1 && st.down==1 && st.downs==1 && st.ups==0 && !st.blocked);
        CHECK(tick(nullptr,u+3000*ms,true,u)==0 && called("rails-idle")==2 && called("rails-top")==top);   /* held */
        adreno830_idle_votes_state(&st);
        CHECK(st.downMs==2000);
        CHECK(tick(nullptr,u+3001*ms,true,u+3000*ms)==0 && called("rails-top")==top && ddrVotes.empty());   /* a submission */
        CHECK(idleEvents.size()==2 && idleEvents[1].kind==A830IdleEventUp);
        adreno830_idle_votes_state(&st);
        CHECK(!st.down && st.applied==0 && st.ups==1 && st.downMs==2001);
        /* Both bits: a mask change while down restores DDR, then drops it again under the new mask. */
        const uint64_t w=u+3000*ms;
        CHECK(adreno830_idle_votes_set(A830IdleVotesAll)==0);
        CHECK(tick(nullptr,w+1000*ms,true,w)==0 && ddrVotes==std::vector<uint32_t>({6671875}) && called("rails-idle")==3);
        CHECK(trace[trace.size()-2]=="Sm8750RpmhHostDdr" && trace.back()=="Sm8750RpmhHostRailsIdle");
        CHECK(adreno830_idle_votes_set(A830IdleVotesDdr)==0);
        CHECK(tick(nullptr,w+2000*ms,true,w)==w+2001*ms && called("rails-top")==top && ddrVotes.size()==2 && ddrVotes[1]==18597656);
        CHECK(trace.back()=="Sm8750RpmhHostDdr");
        CHECK(tick(nullptr,w+2001*ms,true,w)==0 && ddrVotes.size()==3 && ddrVotes[2]==6671875 && called("rails-idle")==3);
        adreno830_idle_votes_state(&st);
        CHECK(st.mask==2 && st.applied==2 && st.down==1 && st.downs==3 && st.ups==2 && st.ddrKbps==6671875);
        /* Switched off while down: back up at the next look although nothing was submitted, and then nothing more. */
        CHECK(adreno830_idle_votes_set(0)==0);
        CHECK(tick(nullptr,w+5000*ms,true,w)==0 && ddrVotes.size()==4 && ddrVotes[3]==18597656 && called("rails-top")==top);
        adreno830_idle_votes_state(&st);
        CHECK(st.mask==0 && !st.down && st.ups==3 && st.ddrKbps==18597656);
        const size_t events=idleEvents.size();
        CHECK(tick(nullptr,w+9000*ms,true,w)==0 && tick(nullptr,w+900000*ms,true,w)==0 && ddrVotes.size()==4 &&
              called("rails-idle")==3 && idleEvents.size()==events);
        /* A failed vote under the switch: put back, blocked for the boot (the switch stays readable). */
        CHECK(adreno830_idle_votes_set(A830IdleVotesAll)==0);
        faults["Sm8750RpmhHostRailsIdle"]={kIOReturnTimeout,0,0,0};
        CHECK(tick(nullptr,w+901000*ms,true,w)==0 && ddrVotes.size()==6 && ddrVotes[4]==6671875 && ddrVotes[5]==18597656);
        faults.erase("Sm8750RpmhHostRailsIdle");
        CHECK(tick(nullptr,w+905000*ms,true,w)==0 && ddrVotes.size()==6);
        adreno830_idle_votes_state(&st);
        CHECK(st.blocked==1 && !st.down && st.failures==1 && st.ddrKbps==18597656);
        ++idleCases;
        /* piano-gpu-idle-votes=N at boot (mode 1): the mask from the start; mode 2 and mode 0 refuse the switch. */
        testIdle=A830IdleConfig{};testIdle.mode=1;testIdle.ddrLevel=5;testIdle.liveVotes=A830IdleVotesRails;
        b=board13t();
        CHECK(run(&b)==kIOReturnSuccess);
        adreno830_idle_votes_state(&st);
        CHECK(st.mode==1 && st.mask==A830IdleVotesRails && !st.blocked && !st.downs);
        testIdle=A830IdleConfig{};testIdle.mode=2;testIdle.ddrLevel=5;testIdle.liveVotes=0;
        b=board13t();
        CHECK(run(&b)==kIOReturnSuccess && adreno830_idle_votes_set(0)==-1 && adreno830_idle_votes_set(3)==-1);
        adreno830_idle_votes_state(&st);
        CHECK(st.mode==2 && st.mask==A830IdleVotesAll);
        testIdle=A830IdleConfig{};testIdle.mode=0;testIdle.liveVotes=3;
        b=board13t();
        CHECK(run(&b)==kIOReturnSuccess && adreno830_idle_votes_set(1)==-1 && lastDcvsOps.idleTick==nullptr);
        adreno830_idle_votes_state(&st);
        CHECK(st.mode==0 && st.mask==0);
        ++idleCases;
        /* Mode 1's DDR follow through OPP changes, CPU ICC, idle vote ownership, errors and the runtime switch. */
        unsigned followCases=0;
        {
            testIdle=A830IdleConfig{};testIdle.mode=1;testIdle.ddrLevel=5;
            b=board13t();b.knobs.ddr_floor=11;b.flags|=1u<<Adreno830KnobDdrFloor;
            CHECK(run(&b)==kIOReturnSuccess && ddrVotes==std::vector<uint32_t>({18597656}));
            auto ftick=lastDcvsOps.idleTick;auto note=lastDcvsOps.noteLevel;
            CHECK(ftick!=nullptr && note!=nullptr);
            CHECK(adreno830_votes_follow_cpu_set(0)==0);   /* the CPU step: its own case below */
            ddrVotes.clear();idleEvents.clear();
            const unsigned top0=called("rails-top"),idle0=called("rails-idle");
            const uint64_t f0=s+2000000*ms;
            A830IdleVotesState fs{};
            /* off: as before */
            note(nullptr,10,0);
            CHECK(ftick(nullptr,f0,false,f0)==0 && ftick(nullptr,f0+5000*ms,true,f0)==0 && ddrVotes.empty() &&
                  called("rails-idle")==idle0 && called("rails-top")==top0 && idleEvents.empty());
            adreno830_idle_votes_state(&fs);
            CHECK(fs.follow==0 && fs.followVotes==0 && fs.ddrKbps==18597656);
            CHECK(adreno830_votes_follow_set(2)==-1 && adreno830_votes_follow_set(1)==0);
            /* On, at 607 MHz: DDR goes to the display floor immediately. */
            uint64_t t=f0+6000*ms;
            note(nullptr,7,0);
            CHECK(ftick(nullptr,t,false,t)==0 && ddrVotes==std::vector<uint32_t>({6671875}) && called("rails-idle")==idle0);
            CHECK(trace.back()=="Sm8750RpmhHostDdr");
            CHECK(idleEvents.size()==1 && idleEvents[0].kind==A830IdleEventFollow && idleEvents[0].us==7 &&
                  idleEvents[0].result==A830FollowDisplay && idleEvents[0].ddrLevel==5);
            adreno830_idle_votes_state(&fs);
            CHECK(fs.follow==1 && fs.followLevel==7 && fs.followDdrLevel==5 && fs.followReason==A830FollowDisplay && !fs.followRailsTop &&
                  fs.ddrKbps==6671875 && fs.followVotes==1 && !fs.ddrRetry && fs.applied==0 && !fs.down);
            /* held: nothing sent */
            CHECK(ftick(nullptr,t+10*ms,false,t)==0 && ddrVotes.size()==1);
            /* Other levels, up and down: the GMU votes their bus itself, and this work asks no more than the base holds. */
            unsigned step=2;
            for(uint8_t level : {10,9,1,0}) {
                note(nullptr,level,level?8000000:0);
                CHECK(ftick(nullptr,t+10*ms*step,false,t+10*ms*step)==0 && ddrVotes.size()==1 && called("rails-idle")==idle0);
                ++step;
                adreno830_idle_votes_state(&fs);
                CHECK(fs.followLevel==level && fs.followDdrLevel==5 && fs.followReason==A830FollowDisplay && !fs.gpuAvgKbps);
            }
            CHECK(fs.followVotes==1 && fs.followDdrDrops==1);
            /* the idle votes (mask 3) while it is on: nothing goes down however long the quiet; state applied 0 */
            CHECK(adreno830_idle_votes_set(A830IdleVotesAll)==0);
            CHECK(ftick(nullptr,t+60000*ms,true,t+30*ms)==0 && ddrVotes.size()==1 && called("rails-idle")==idle0);
            adreno830_idle_votes_state(&fs);
            CHECK(fs.mask==3 && fs.applied==0 && !fs.down && fs.downs==0);
            /* Off: restore the DDR baseline, then process the idle votes. */
            CHECK(adreno830_votes_follow_set(0)==0);
            const unsigned topOff=called("rails-top");
            CHECK(ftick(nullptr,t+61000*ms,true,t+30*ms)==0 && called("rails-top")==topOff && ddrVotes.size()==3 &&
                  ddrVotes[1]==18597656);
            CHECK(idleEvents.back().kind==A830IdleEventDown);   /* the idle votes (quiet a minute) went down in the same look */
            CHECK(idleEvents[idleEvents.size()-2].kind==A830IdleEventFollow && idleEvents[idleEvents.size()-2].result==A830FollowOff);
            adreno830_idle_votes_state(&fs);
            CHECK(fs.follow==0 && fs.down==1 && fs.applied==3 && fs.ddrKbps==6671875);
            /* the idle votes down, the follow switched on: their Up goes straight to the need, not to the top */
            CHECK(adreno830_votes_follow_set(1)==0);
            const unsigned topOn=called("rails-top");
            note(nullptr,10,0);
            const uint64_t v=t+62000*ms;
            CHECK(ftick(nullptr,v,false,v)==0 && ddrVotes.back()==6671875 && called("rails-top")==topOn);
            adreno830_idle_votes_state(&fs);
            CHECK(!fs.down && fs.ups==1 && fs.ddrKbps==6671875 && fs.followDdrLevel==5);
            CHECK(adreno830_idle_votes_set(0)==0);
            ++followCases;
            /* Full stock bin: the APPS rail votes stay at the shared floor across every GPU level and back to off. */
            testIdle=A830IdleConfig{};testIdle.mode=1;testIdle.ddrLevel=5;testIdle.follow=1;testIdle.followCpuMhz=0;
            Adreno830Level full[14];
            b=androidCurveBoard(full);
            full[11].vlvl=0x140;full[12].vlvl=0x1a0;full[13].vlvl=0x1c0;
            full[11].bus_min=full[12].bus_min=full[13].bus_min=11;
            const uint32_t oldBin=speedBin;speedBin=0xe8;
            CHECK(run(&b)==kIOReturnSuccess);
            speedBin=oldBin;
            ftick=lastDcvsOps.idleTick;note=lastDcvsOps.noteLevel;
            ddrVotes.clear();idleEvents.clear();
            CHECK(called("rails-top")==1 && called("rails-idle")==1);
            for(uint8_t level : {0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,12,0}) {
                note(nullptr,level,0);
                t+=10*ms;
                CHECK(ftick(nullptr,t,false,t)==0);
                adreno830_idle_votes_state(&fs);
                CHECK(fs.follow==1 && fs.followLevel==level && !fs.followRailsTop && fs.cxVlvl==0x140 && fs.mxVlvl==0x140);
                CHECK(called("rails-top")==1 && called("rails-idle")==1);
            }
            /* A DDR write that does not complete (the RSC still busy with a CPU vote): the held vote stays, the need is sent again
             * after 200 ms and the follow goes on. It used to go to the top and end there for the boot. */
            t+=2000*ms;
            testCpuMhz=2500;
            CHECK(adreno830_votes_follow_cpu_set(2400)==0);
            ddrFailKbps=12449218;
            const size_t held=ddrVotes.size();
            CHECK(ftick(nullptr,t,true,t)==t+200*ms && ddrVotes.size()==held);
            CHECK(idleEvents.back().kind==A830IdleEventDdrFailed && idleEvents.back().result==Sm8750RpmhTimeout);
            adreno830_idle_votes_state(&fs);
            CHECK(fs.ddrRetry==1 && fs.followFailures==1 && fs.followReason==A830FollowCpu);
            unsigned tried=called("Sm8750RpmhHostDdr");
            CHECK(ftick(nullptr,t+199*ms,true,t)==t+200*ms && called("Sm8750RpmhHostDdr")==tried);      /* not before its time */
            CHECK(ftick(nullptr,t+200*ms,true,t)==t+400*ms && called("Sm8750RpmhHostDdr")==tried+1);    /* still failing */
            ddrFailKbps=0;
            CHECK(ftick(nullptr,t+400*ms,true,t)==t+600*ms && ddrVotes.back()==12449218);
            adreno830_idle_votes_state(&fs);
            CHECK(!fs.ddrRetry && fs.followFailures==2 && fs.ddrKbps==12449218);
            CHECK(fs.cxVlvl==0x140 && fs.mxVlvl==0x140 && called("rails-top")==1 && called("rails-idle")==1);
            testCpuMhz=0;                                                       /* and it follows down again */
            CHECK(ftick(nullptr,t+600*ms,true,t)==t+800*ms && ddrVotes.back()==6671875);
            ++followCases;
            /* the CPU step (piano-gpu-votes-follow-cpu=2400): any cluster at 2400 MHz lifts an idle GPU's DDR to level 8, at 3200 to the
             * top; asked at most every 200 ms (the look it names); below the threshold back to the floor */
            testIdle=A830IdleConfig{};testIdle.mode=1;testIdle.ddrLevel=5;testIdle.follow=1;
            b=board13t();b.knobs.ddr_floor=11;b.flags|=1u<<Adreno830KnobDdrFloor;
            CHECK(run(&b)==kIOReturnSuccess);
            ftick=lastDcvsOps.idleTick;note=lastDcvsOps.noteLevel;
            ddrVotes.clear();idleEvents.clear();cpuAsks=0;
            testCpuMhz=2500;
            note(nullptr,1,0);
            CHECK(ftick(nullptr,t,true,t)==t+200*ms && cpuAsks==1 && ddrVotes==std::vector<uint32_t>({12449218}));
            adreno830_idle_votes_state(&fs);
            CHECK(fs.followCpuMhz==2400 && fs.followCpuSeenMhz==2500 && fs.followReason==A830FollowCpu && fs.followDdrLevel==8);
            testCpuMhz=3300;
            CHECK(ftick(nullptr,t+100*ms,true,t)==t+200*ms && cpuAsks==1 && ddrVotes.size()==1);   /* not asked before the poll */
            CHECK(ftick(nullptr,t+200*ms,true,t)==t+400*ms && cpuAsks==2 && ddrVotes.size()==2 && ddrVotes[1]==18597656);
            adreno830_idle_votes_state(&fs);
            CHECK(fs.followReason==A830FollowCpuTop);
            /* A load-driven CPU voter takes ownership even with a high clock request. */
            const uint32_t priorDrops=fs.followDdrDrops;
            testCpuIcc=true;
            CHECK(ftick(nullptr,t+400*ms,true,t)==0 && ddrVotes.size()==3 && ddrVotes.back()==6671875);
            adreno830_idle_votes_state(&fs);
            CHECK(fs.followCpuIcc && fs.followCpuSeenMhz==3300 && fs.followReason==A830FollowDisplay &&
                  fs.followDdrDrops==priorDrops+1);
            testCpuIcc=false;
            CHECK(adreno830_votes_follow_cpu_set(999)==-1 && adreno830_votes_follow_cpu_set(5001)==-1 &&
                  adreno830_votes_follow_cpu_set(3000)==0);
            adreno830_idle_votes_state(&fs);
            CHECK(fs.followCpuMhz==3000);
            testCpuMhz=0;
            ++followCases;
            /* modes 0 and 2 refuse the switches; mode 0 has no level hook */
            testIdle=A830IdleConfig{};testIdle.mode=2;testIdle.ddrLevel=5;testIdle.follow=1;
            b=board13t();
            CHECK(run(&b)==kIOReturnSuccess && adreno830_votes_follow_set(1)==-2 && adreno830_votes_follow_cpu_set(2400)==-2 &&
                  lastDcvsOps.noteLevel==nullptr);
            adreno830_idle_votes_state(&fs);
            CHECK(fs.follow==0);
            testIdle=A830IdleConfig{};testIdle.mode=0;
            b=board13t();
            CHECK(run(&b)==kIOReturnSuccess && adreno830_votes_follow_set(0)==-2 && lastDcvsOps.noteLevel==nullptr);
            ++followCases;
            std::printf("PASS: piano-gpu-votes-follow: %u orchestrator cases, all 14 stock OPPs with a constant shared rail floor, "
                        "the DDR base, both CPU ICC paths, idle vote ownership and a failed DDR write sent again\n",followCases);
        }
        /* ---- gpu-slumber (2026-11-29): mode 1's slumber switch (adreno830_idle_p1_set, machdep.piano_gpu_idle_p1). The boot's
         * P1 stays Off (S10's rule and the power config are untouched); the switch takes 0 / 1 (= piano-gpu-idle-ms) / 100..60000 and
         * refuses the rest (-1), modes 0 and 2 refuse it (-2); piano-gpu-idle-p1 at boot is in force after S10; with it on and no vote
         * mask the idle tick runs (it reports the slumbers) but moves no vote. A830PowerState's own behaviour: test_a830idle. --- */
        A830IdleP1State p1{};
        irqStats.gated=3;irqStats.cx_gated=5;
        adreno830_idle_p1_state(&p1);
        CHECK(p1.gated[0]==3 && p1.gated[1]==0 && p1.gated[2]==0 && p1.gated[3]==5 && p1.lineErrors==0);   /* 332, 336, 337, 112 */
        irqStats={};
        CHECK(p1.mode==0 && p1.ms==0);
        testIdle=A830IdleConfig{};testIdle.mode=1;testIdle.ddrLevel=5;testIdle.idleMs=1500;
        b=board13t();b.knobs.ddr_floor=11;b.flags|=1u<<Adreno830KnobDdrFloor;
        CHECK(run(&b)==kIOReturnSuccess && powerConfig.slumber==A830SlumberOff && lastDcvsOps.idleTick!=nullptr);
        adreno830_idle_p1_state(&p1);
        CHECK(p1.mode==1 && p1.ms==0 && p1.phase==A830PowerDown && !p1.entries && !p1.blocked);   /* the doubles never start() it */
        CHECK(adreno830_idle_p1_set(2)==-1 && adreno830_idle_p1_set(99)==-1 && adreno830_idle_p1_set(60001)==-1);
        CHECK(adreno830_idle_p1_set(1)==0);
        adreno830_idle_p1_state(&p1);
        CHECK(p1.ms==1500);
        CHECK(adreno830_idle_p1_set(250)==0);
        adreno830_idle_p1_state(&p1);
        CHECK(p1.ms==250);
        tick=lastDcvsOps.idleTick;
        ddrVotes.clear();idleEvents.clear();
        top=called("rails-top");
        CHECK(tick(nullptr,s+5000*ms,true,s)==0 && tick(nullptr,s+600000*ms,true,s)==0);
        CHECK(ddrVotes.empty() && called("rails-idle")==1 && called("rails-top")==top && idleEvents.empty());   /* no votes moved */
        CHECK(adreno830_idle_p1_set(0)==0);
        adreno830_idle_p1_state(&p1);
        CHECK(p1.ms==0);
        CHECK(tick(nullptr,s+700000*ms,true,s)==0 && idleEvents.empty());
        ++idleCases;
        /* piano-gpu-idle-p1 at boot (mode 1): in force from S10; modes 2 and 0 refuse the switch and carry none. */
        testIdle=A830IdleConfig{};testIdle.mode=1;testIdle.ddrLevel=5;testIdle.liveSlumberMs=2000;
        b=board13t();
        CHECK(run(&b)==kIOReturnSuccess && powerConfig.slumber==A830SlumberOff);
        adreno830_idle_p1_state(&p1);
        CHECK(p1.mode==1 && p1.ms==2000);
        testIdle=A830IdleConfig{};testIdle.mode=2;testIdle.ddrLevel=5;testIdle.liveSlumberMs=2000;
        b=board13t();
        CHECK(run(&b)==kIOReturnSuccess && adreno830_idle_p1_set(1)==-2 && adreno830_idle_p1_set(0)==-2);
        adreno830_idle_p1_state(&p1);
        CHECK(p1.mode==2 && p1.ms==0);
        testIdle=A830IdleConfig{};testIdle.mode=0;testIdle.liveSlumberMs=2000;
        b=board13t();
        CHECK(run(&b)==kIOReturnSuccess && adreno830_idle_p1_set(1)==-2);
        adreno830_idle_p1_state(&p1);
        CHECK(p1.mode==0 && p1.ms==0);
        ++idleCases;
        /* Dark keeps the slumber and idle-mask policies. Scanout bandwidth comes from the DPU independently. */
        testIdle=A830IdleConfig{};testIdle.mode=1;
        b=board13t();b.knobs.ddr_floor=11;b.flags|=1u<<Adreno830KnobDdrFloor;
        CHECK(run(&b)==kIOReturnSuccess && powerConfig.slumber==A830SlumberOff && lastDcvsOps.idleTick!=nullptr);
        tick=lastDcvsOps.idleTick;
        darkSteps.clear();darkReports.clear();ddrVotes.clear();idleEvents.clear();darkEndOk=true;
        const uint64_t d=s+2000000*ms;
        darkOp=A830DarkEnter;
        CHECK(tick(nullptr,d,true,d)==d+1000*ms);
        CHECK(darkSteps==std::vector<uint8_t>({A830DarkEnterBegin,A830DarkEnterEnd}) && darkReports.size()==1);
        CHECK(darkReports[0].op==A830DarkEnter && !darkReports[0].undone && darkReports[0].slumberMs==A830DarkSlumberMs &&
              darkReports[0].mask==A830IdleVotesDdr && darkReports[0].ddrLevel==0);
        adreno830_idle_p1_state(&p1);
        CHECK(p1.ms==A830DarkSlumberMs);
        CHECK(tick(nullptr,d+1000*ms,true,d)==0 && ddrVotes==std::vector<uint32_t>({0}));
        CHECK(adreno830_idle_p1_set(250)==0);
        adreno830_idle_p1_state(&p1);
        CHECK(p1.ms==A830DarkSlumberMs);
        darkOp=A830DarkLeave;
        CHECK(tick(nullptr,d+2000*ms,true,d)==0);
        CHECK(darkSteps.size()==3 && darkSteps[2]==A830DarkLeaveDone && darkReports.size()==2 && darkReports[1].op==A830DarkLeave);
        CHECK(ddrVotes==std::vector<uint32_t>({0,18597656}));
        adreno830_idle_p1_state(&p1);
        CHECK(p1.ms==250 && darkReports[1].slumberMs==250 && darkReports[1].mask==0);
        CHECK(tick(nullptr,d+600000*ms,true,d)==0 && ddrVotes.size()==2);
        /* An entry the owner undid (the display came back between EnterBegin and EnterEnd): the switch's state at once, LeaveDone. */
        darkSteps.clear();darkReports.clear();darkEndOk=false;darkOp=A830DarkEnter;
        CHECK(tick(nullptr,d+700000*ms,true,d)==0);
        CHECK(darkSteps==std::vector<uint8_t>({A830DarkEnterBegin,A830DarkEnterEnd,A830DarkLeaveDone}));
        CHECK(darkReports.size()==1 && darkReports[0].undone && darkReports[0].slumberMs==250 && darkReports[0].mask==0);
        adreno830_idle_p1_state(&p1);
        CHECK(p1.ms==250 && ddrVotes.size()==2);
        darkEndOk=true;darkHz=0;
        CHECK(adreno830_idle_p1_set(0)==0);
        ++idleCases;
        testIdle=A830IdleConfig{};
    }
    /* ---- UniXNU-piano: piano-gpu-suspend (A830Suspend.h) through the orchestrator: kOff's gate and full slumber (the power state's
     * own test is test_a830suspend), PreSleep's votes (the DDR to the display's floor while it scans or to the keepalive minimum once it
     * stopped, then the rails, NOM_L1 at least while it scans, 0 on request, never above what is held), the DCVS thread's idle votes
     * and floor raises standing aside while the gate is shut, PostResume's restore (rails first, then the DDR, as found), a failed
     * vote undone, kOn's resume. --- */
    unsigned suspendCases=0;
    {
        testIdle=A830IdleConfig{};testIdle.mode=2;
        testDisplayDdr=true;
        b=board13t();
        CHECK(run(&b)==kIOReturnSuccess && adreno830_running());
        Sm8750RpmhHost *host=adreno830_rpmh_host();
        Sm8750RpmhResources *res=const_cast<Sm8750RpmhResources *>(adreno830_rpmh_resources());
        CHECK(host && res && host->res==res);
        static const uint16_t vlvls[15]={0,0x10,0x30,0x40,0x80,0xc0,0x100,0x140,0x150,0x180,0x1a0,0x1c0,0x1d0,0x1e0,0x1f0};
        for(unsigned i=0;i<15;++i)res->mx.vlvl[i]=res->cx.vlvl[i]=vlvls[i];
        host->held|=Sm8750RpmhHeldRails;host->mx_hlvl=host->cx_hlvl=14;
        CHECK(adreno830_display_scanout(120)==0 && host->ddr_kbps==4257792);  /* mode 2 dropped the GPU base */
        host->ddr_want_kbps=host->ddr_kbps=18597656;   /* as a chosen floor or an idle up would hold it */
        A830SuspendConfig config;config.enabled=true;
        A830SuspendReport r{};
        /* Not suspended: no vote. */
        ddrVotes.clear();railSets.clear();
        CHECK(adreno830_suspend_votes(A830ScanoutRunning,&config,&r)==kIOReturnNotReady && ddrVotes.empty() && railSets.empty());
        ++suspendCases;
        /* Busy: the gate stays open, nothing else. */
        suspendResult=kIOReturnBusy;suspendInfo={500000,0,0,false};
        /* (the host clock moves 100 us a reading: what the pending-recovery check took comes off the power state's budget) */
        CHECK(adreno830_suspend_gpu(500,&r)==kIOReturnBusy && suspendWaitUs>=499000 && suspendWaitUs<=500000 && r.waitedUs>=500000 &&
              r.waitedUs<501000 && !r.cxCollapsed);
        CHECK(adreno830_suspend_votes(A830ScanoutRunning,&config,&r)==kIOReturnNotReady && ddrVotes.empty());
        ++suspendCases;
        /* Down: the gate shut. The idle tick and a DCVS floor raise stand aside. */
        suspendResult=kIOReturnSuccess;suspendInfo={3000,1200,0,false};
        CHECK(adreno830_suspend_gpu(500,&r)==kIOReturnSuccess && r.entryUs==1200 && r.waitedUs>=3000 && r.waitedUs<4000);
        CHECK(lastDcvsOps.idleTick && lastDcvsOps.hostDdr);
        idleEvents.clear();
        CHECK(lastDcvsOps.idleTick(nullptr,90000000000ull,true,1000000000ull)==0 && idleEvents.empty() && ddrVotes.empty() &&
              called("rails-idle")==1);
        CHECK(lastDcvsOps.hostDdr(nullptr,10687500)==kIOReturnNotReady && ddrVotes.empty());
        ++suspendCases;
        /* PreSleep while the panel scans: the display vote survives, then the rails at NOM_L1 (hlvl 7); the report says what changed. */
        trace.clear();
        CHECK(adreno830_suspend_votes(A830ScanoutRunning,&config,&r)==kIOReturnSuccess && r.rpmh==0);
        CHECK(ddrVotes==std::vector<uint32_t>({4257792}) && railSets.size()==1 && railSets[0]==std::make_pair(7u,7u));
        CHECK(trace.size()==2 && trace[0]=="Sm8750RpmhHostDdr" && trace[1]=="Sm8750RpmhHostRailsSet");
        CHECK(r.ddrBefore==18597656 && r.ddrAfter==4257792 && r.cxBefore==0x1f0 && r.cxAfter==0x140 && r.mxAfter==0x140);
        bool down=false;uint32_t ddrNow=0,cxNow=0,mxNow=0;
        adreno830_host_votes(&ddrNow,&cxNow,&mxNow,&down);
        CHECK(down && ddrNow==4257792 && cxNow==0x140 && mxNow==0x140);
        /* PostResume: the rails as found first, then the DDR. */
        trace.clear();
        CHECK(adreno830_resume_votes(&r)==kIOReturnSuccess && railSets.size()==2 && railSets[1]==std::make_pair(14u,14u));
        CHECK(ddrVotes.size()==2 && ddrVotes[1]==18597656 && trace.size()==2 && trace[0]=="Sm8750RpmhHostRailsSet" &&
              trace[1]=="Sm8750RpmhHostDdr");
        adreno830_host_votes(nullptr,nullptr,nullptr,&down);
        CHECK(!down && adreno830_resume_votes(&r)==kIOReturnSuccess && railSets.size()==2 && ddrVotes.size()==2);   /* once */
        ++suspendCases;
        /* The scanout stopped and the rails' votes asked gone: the keepalive minimum and hlvl 0; an unknown scanout is a running one. */
        config.railVlvl=0;
        CHECK(adreno830_display_scanout(0)==0);  /* PianoDpu publishes the stop before PreSleep sees it. */
        CHECK(adreno830_suspend_votes(A830ScanoutStopped,&config,&r)==kIOReturnSuccess && ddrVotes.back()==0 &&
              railSets.back()==std::make_pair(0u,0u) && r.cxAfter==0 && r.ddrAfter==0);
        CHECK(adreno830_resume_votes(&r)==kIOReturnSuccess && railSets.back()==std::make_pair(14u,14u) && ddrVotes.back()==18597656);
        CHECK(host->display_ddr.peak_kbps==0);  /* PostResume does not resurrect a stopped panel's request. */
        CHECK(adreno830_display_scanout(60)==0 && host->display_ddr.avg_kbps==1640448);
        CHECK(adreno830_suspend_votes(A830ScanoutUnknown,&config,&r)==kIOReturnSuccess && ddrVotes.back()==4257792 &&
              railSets.back()==std::make_pair(7u,7u));
        CHECK(adreno830_resume_votes(&r)==kIOReturnSuccess);
        ++suspendCases;
        /* The display and rails survive while a small GPU vote is withdrawn and restored. */
        CHECK(adreno830_display_scanout(120)==0);
        host->mx_hlvl=host->cx_hlvl=4;host->ddr_want_kbps=host->ddr_kbps=5285156;config.railVlvl=0x140;
        const size_t sets=railSets.size(),votesBefore=ddrVotes.size();
        CHECK(adreno830_suspend_votes(A830ScanoutRunning,&config,&r)==kIOReturnSuccess && railSets.size()==sets &&
              ddrVotes.size()==votesBefore+1 && ddrVotes.back()==4257792);
        CHECK(adreno830_resume_votes(&r)==kIOReturnSuccess && railSets.size()==sets && ddrVotes.size()==votesBefore+2 && ddrVotes.back()==5285156);
        host->mx_hlvl=host->cx_hlvl=14;host->ddr_want_kbps=host->ddr_kbps=18597656;
        ++suspendCases;
        /* A failed rails vote: the DDR that went down comes back, the step fails, nothing is left to restore. */
        faults["Sm8750RpmhHostRailsSet"]={kIOReturnTimeout,0,0,1};
        counts.erase("Sm8750RpmhHostRailsSet");
        CHECK(adreno830_suspend_votes(A830ScanoutRunning,&config,&r)==kIOReturnIOError && r.rpmh==Sm8750RpmhTimeout);
        CHECK(ddrVotes.size()>=2 && ddrVotes[ddrVotes.size()-2]==4257792 && ddrVotes.back()==18597656 && host->cx_hlvl==14);
        adreno830_host_votes(nullptr,nullptr,nullptr,&down);
        CHECK(!down);
        faults.erase("Sm8750RpmhHostRailsSet");
        ++suspendCases;
        /* kOn: the gate open (and the GPU woken with wake), the idle tick and the floor raise back. */
        resumeResult=kIOReturnSuccess;
        CHECK(adreno830_resume_gpu(true,&r,nullptr)==kIOReturnSuccess && r.wakeUs==2345 && called("A830PowerState::resume(wake)")==1);
        CHECK(lastDcvsOps.hostDdr(nullptr,10687500)==kIOReturnSuccess && ddrVotes.back()==10687500);
        CHECK(adreno830_resume_gpu(false,&r,nullptr)==kIOReturnSuccess && called("A830PowerState::resume")==1);
        ++suspendCases;
        /* A recovery reported and not yet run: waited out within the quiet time, then refused without touching the GPU. */
        CHECK(powerSink);
        reportPends=true;powerSink(nullptr,A830FaultGmu,0);reportPends=false;
        const unsigned asked=called("A830PowerState::suspend");
        CHECK(adreno830_suspend_gpu(500,&r)==kIOReturnBusy && called("A830PowerState::suspend")==asked && r.waitedUs>=500000);
        ++suspendCases;
        testDisplayDdr=false;
    testIdle=A830IdleConfig{};suspendResult=resumeResult=kIOReturnSuccess;
    }
    std::printf("PASS: piano-gpu-suspend (UniXNU-piano): %u orchestrator cases (kOff's gate busy or down, the idle votes and floor "
                "raises standing aside while it is shut, PreSleep's DDR to the display's floor or the keepalive minimum and the rails "
                "to NOM_L1 or 0, never up, DDR before rails; the CX/MX sleep-set entries asleep 0, awake the level PostResume puts "
                "back before kOn (cx.lvl first, a rail saved at 0 or not held left out); PostResume's rails then DDR as found, once; "
                "a failed vote undone; kOn's resume with and without the wake; a pending recovery waited out and refused)\n",suspendCases);
    std::printf("PASS: piano-gpu-idle (UniXNU-piano): %u full runs (modes 0, 1, 2 with and without its slumber, pagani-gpu-slumber's "
                "choice kept; S10 shared rail floor, failed handoff restore, mode 2 DDR floor and failed drop) and the idle votes "
                "through the DCVS hook (DDR down after 1 s quiet, restored on submission, summary and failed vote restore)\n",
                idleCases);
#endif
    /* No switch: no knob names IFPC, and a default board (the installed path, both profiles) negotiates it. The start OOB
     * spans the S8 GX checks. */
    for(const auto &knob:Adreno830KnobTable)CHECK(!std::strstr(knob.name,"ifpc"));
    b=board13t(A830ProfileDesign);
    CHECK(run(&b)==kIOReturnSuccess && called("start-ifpc")==1 && powerConfig.ifpc && irqSeen->ifpc());
    b=board13t(A830ProfileAnnibale);
    CHECK(run(&b)==kIOReturnSuccess && called("start-ifpc")==1 && powerConfig.ifpc && irqSeen->ifpc());
    CHECK(called("A830Gmu::oobSet")==1 && called("A830Gmu::oobClear")==1);
    CHECK(position("A830Irq::attachCxHost")<position("A830Gmu::oobClear") &&
          position("A830Gmu::oobClear")<position("native_adreno_publish"));
    A830IfpcCounter ifpcCounter{};
    CHECK(gmuIdleLevel==A830_GMU_RPMH_POWER_STATE_IFPC && gmuFenceRange==A830_AHB_FENCE_RANGE_LINUX &&
          adreno830_ifpc_counter(&ifpcCounter)==0 && ifpcCounter.active && ifpcCounter.negotiated && !ifpcCounter.fallbacks);
    std::printf("PASS: IFPC has no switch and is negotiated by default before CP, keeps startup OOB through S8, releases before publishing\n");
    testIfpcFallback();
    parkRequested=true;
    b=board13t(A830ProfileDesign);
    CHECK(run(&b)==kIOReturnSuccess);
    CHECK(startLevel==1 && startBus==2 && powerLevel==1 && lastDcvs.initialLevel==1);
    parkRequested=false;
    {
        A830IfpcCounter counter{};
        const unsigned ends=cxEnds,acquires=powerAcquires,oob=called("A830Gmu::oobSet");
        CHECK(adreno830_ifpc_counter(&counter)==0 && counter.entries==123456 && cxEnds==ends+1);
        gxRefused=true;
        const unsigned reads=called("A830Gmu::readIfpc");
        CHECK(adreno830_ifpc_counter(&counter)==1 && counter.entries==0 && called("A830Gmu::readIfpc")==reads && cxEnds==ends+1);
        gxRefused=false;
        faults["A830Gmu::readIfpc"]={kIOReturnIOError,0,0,0};
        CHECK(adreno830_ifpc_counter(&counter)==-2 && cxEnds==ends+2);
        faults.erase("A830Gmu::readIfpc");
        CHECK(powerAcquires==acquires && called("A830Gmu::oobSet")==oob);
        CHECK(adreno830_ifpc_counter(nullptr)==-1);
        adreno830_start_reset();
        CHECK(adreno830_ifpc_counter(&counter)==-1 && counter.entries==0);
        std::printf("PASS: IFPC readout: active, sleeping without MMIO, failed read releases CX, not ready, null; no wake or OOB\n");
    }
    std::printf("PASS: pagani-diag: %u cases (off when absent, its own name, no flag bit, S0 hands it over)\n",diagCases);
    std::printf("PASS: pagani-gpu-kopt: %u cases (default 127, stored by S0 as given, a bit past the known ones refused)\n",koptCases);
    std::printf("PASS: pagani-screenoff: %u full runs (bit 1 the screen rule with CX kept, bit 3 the full collapse, other bits "
                "ignored, never an S0 refusal, both profiles) and its boot argument by name\n",screenRuns);

    std::printf("PASS: annibale wiring: %u CP health hook checks (sGFSR read only, GMU bit 15 or NMI poll or an earlier fatal, "
                "both profiles), %u late-drain cases (S6-S8 failures and hang verdicts before the status block, S5 drains itself, "
                "none for S5/S9 or CX down), %u S5 pages (TCM, GENERAL_11, RSC only in annibale)\n",wiringHooks,wiringDrains,
                wiringPages);
    std::printf("PASS: bring-up profiles (annibale default, design): %u annibale/ahbto/dcvs-max full runs, %u annibale "
                "pagani-gpu-stop runs, %u annibale injected failures (S1 AHB timeouts, polled S8, S4 DDR read-back), %u S0 "
                "profile refusals, %u annibale power hooks (OOB_GPU kept, AHB after CX power-up), %u "
                "profile boot-argument cases\n",profileRuns,profileStops,profileInjected,profileFaults,profileHooks,profileKnobs);
    std::printf("PASS: performance switches: %u runs (pagani-gpu-maxlevel: whole DT table with the 160 MHz first vote, DCVS "
                "ceiling level; pagani-gpu-irq: 332 attached with the rings' mask, polled after a refused attach or a missing "
                "fence interrupt, design unchanged; pagani-gpu-ttarget: 80 C by default, handed to the DCVS in deci-C), %u "
                "RUN/DCVS rows with m<n> and i1/i0, %u S0 refusals (ttarget outside 50..90 C among them), %u boot-argument "
                "cases\n",perfRuns,perfRows,perfFaults,perfKnobs);
    std::printf("PASS: %u full runs, %u pagani-gpu-stop runs, %u injected stage failures (each failing once with the module's "
                "step and reason, S5 cold boot at most 3 attempts), %u S0 board faults, %u power/recovery hooks and %u "
                "boot-argument cases over host doubles\n",runs,stops,injected,boardFaults,hooks,knobCases);
    return 0;
}
