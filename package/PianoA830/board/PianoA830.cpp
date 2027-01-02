// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoA830's IOKit side (k27 native kext, tooling/k27/kext/PianoA830.json):
//  - PianoA830, matched on the platform expert like PianoDwc3/PianoPower: probe() declines unless piano-gpu=N is given, so without
//    the boot argument nothing is mapped, read or published. N=1: the read-only survey (PianoA830Survey.cpp) around the driver's S0,
//    which only reads (pins, cmd-db, SMEM, the speed-bin fuse); N=2: the staged bring-up S1..S10 (Adreno830Start.cpp) in polled mode
//    (as the annibale profile is designed to; the interrupts are ArmCpu's: attach, count and mask come from the kernel), piano-gpu-stop=N stopping after S_N. Both run on a
//    kernel thread of their own, never in matching.
//  - AGXAccelerator: the macOS accelerator, an ordinary IOAccelerator subclass of IOGraphicsFamily. Its personality matches the
//    NativeAdrenoGpuPublished service the driver's S9 registers (only after S0..S8 passed) and carries MetalPluginName
//    the ABI-named Metal plugin / MetalPluginClassName NativeAdrenoMetalDevice, the VM's plugin contract; opens go to the driver's
//    AGXDeviceUserClient (NativeAdrenoABI.h, open type NativeAdrenoPluginOpenType). Without a starter class or virtio-gpu paths (provenance:
//    ../UPSTREAM).
//  - The BootProgress hooks the driver calls (strong definitions; tooling/k27/coalesce-weak.py drops the driver's weak defaults):
//    status rows and stage results, the bring-up register trace (piano-gpu-trace) as "PianoA830: t ..." lines, all through a line
//    ring that a logger thread prints (the hooks run with interrupts off; see the ring below). piano-gpu-trace=3 prints the trace
//    synchronously instead, from the thread that makes the access, before it (see "the synchronous trace" below).
//  piano-gpu-delay=<s> (default 0): the survey or bring-up thread waits that long first (after the root is up, say), so a hang there
//  does not also stop the boot.
//  The session's GPU events (NativeAdrenoPublish.cpp: failed calls, refused opens, recoveries and their snapshot, page faults, the
//  device lost, the clients) are printed as "PianoA830: gpu ..." through the same ring, whatever piano-gpu-trace says.
//  2026-11-11 (docs/drivers/gpu.md "System suspend", "The LLCC island", "Ceiling slots"):
//  - "piano-llcc-island-ready": whether the ADSP's slice of the system cache is reserved;
//  - piano-gpu-suspend=1 (A830Suspend.h): in the power tree once the GPU runs; kOff powers it down (the full slumber), the platform
//    sleep action lowers its host votes, the wake action puts them back, kOn wakes it;
//  - "piano-gpu-ceiling" with one slot per caller (PianoGpuCeiling.h), the lowest wins; piano-gpu-ceiling-clients.
#include "../../include/PianoTemporary.h"
#include "../../include/PianoDriverDefaults.h"
#include "../../include/PianoFrameTrace.h"
#include "PianoDisplayProducer.h"
#include "PianoDisplayLease.h"
#include "A830Recovery.h"
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/graphics/IOAccelerator.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include <PianoBoardTemps.h>
#include <PianoLogVerbose.h>
#include <PianoGpuAndroidPreset.h>
#include "PianoA830.h"
#include "PianoA830Rows.h"
#include "PianoPstoreConsole.h"   // package/include: the SoC-fixed pstore-console mailbox (args governance 2026-12-01)
#include "A830Idle.h"
#include "../../PianoDpu/DpuBandwidth.h"
#include "A830Dcvs.h"
#include "Adreno830Status.h"
#include "Adreno830Device.h"
#include "Adreno830Start.h"
#include "NativeAdrenoPublish.h"
#include "NativeAdrenoPciIdentity.h"   // W-648: the accelerator's vendor and model
#include "A830Fence.h"
#include "NativeAdrenoFrameLedger.h"   // machdep.piano_gpu_frames
#include "NativeAdrenoSurfaceSync.h"   // machdep.piano_surface_sync
#include "NativeAdrenoSubmit.h"        // machdep.piano_adreno_submit_retry
#include "NativeAdrenoEntry.h"         // machdep.piano_adreno_submit_entry
#include "NativeAdrenoMemory.h"
#include "NativeAdrenoUsage.h"       // W-097: PerformanceStatistics, the registry figures Activity Monitor reads
#include <IOKit/IODeviceTreeSupport.h>
#include "NativeAdrenoPoolBypass.h"   // GPU-PAGED P0b: machdep.piano_gpu_pool_bypass, machdep.piano_gpu_paged
#include <PianoRam.h>
#include "NativeAdrenoGpuContext.h"   // GPU-PAGED P1: NativeAdrenoGpuContextVm
#include "NativeAdrenoPagedLine.h"    // GPU-PAGED P1: machdep.piano_gpu_pt
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#define PIANO_SCM_LOCK_KERNEL 1
#include <PianoScmLock.h>
#include "A830Emergency.h"
#include <PianoPowerContract.h>
#include <PianoGpuFrame.h>
#include "A830Suspend.h"
#include <PianoMmVotes.h>   // L2 stage 3: the MMX needs read from the words this file defines (piano_mm_need_index)
#include "A830PowerState.h"
#include "Sm8750GpuPower.h"
#include "PianoGpuCeiling.h"
#include "A830QualificationTop.h"
#include "PianoGpuIdle.h"
#include "PianoGpuQualificationLog.h"
#include "PianoGpuSysctl.h"
#include "PianoGpuKnobs.h"
#include <PianoKnobSysctl.h>
#include "../../include/PianoGpuQualificationDisplay.h"

extern "C" int adreno830_qual607_control(int);
using QualLog=pianogpu::QualificationLog<>;
static QualLog *gQualLog;
static IOSimpleLock *gQualLogLock;
extern "C" bool adreno830_qualification_log_ready() {return gQualLog && gQualLogLock;}
extern "C" void piano_gpu_archive_status(const char *line) {
  if(adreno830_qualification_log_ready()) {
    const auto irq=IOSimpleLockLockDisableInterrupt(gQualLogLock);
    gQualLog->push(line);
    IOSimpleLockUnlockEnableInterrupt(gQualLogLock,irq);
  }
  else IOLog("PianoA830: %s\n",line);  // no alternate copy available
}
extern "C" void adreno830_qualification_note(const char *line) {
  if(adreno830_qualification_log_ready()) piano_gpu_archive_status(line);
  IOLog("PianoA830: %s\n",line);
}
extern "C" void adreno830_qualification_resume_seen() { // gpu-lease-resume: the log sysctl header's counter
  if(adreno830_qualification_log_ready()) {
    const auto irq=IOSimpleLockLockDisableInterrupt(gQualLogLock);
    ++gQualLog->resumes;
    IOSimpleLockUnlockEnableInterrupt(gQualLogLock,irq);
  }
}
extern "C" void adreno830_qualification_unsafe(A830ExitOrigin origin,uint64_t protectionAt,bool safeLow,bool safeOff) {
  a830ExitTrace.terminal(origin,protectionAt,safeLow,safeOff);
  auto issue = [](uint32_t function) {
    register uint64_t x0 __asm__("x0") = function;
    __asm__ volatile("dsb sy; smc #0" : "+r"(x0) : : "x1","x2","x3","memory");
  };
  if (!a830Emergency(origin,piano_halt_claim,piano_halt_stage,piano_halt_reset_site,issue)) return;
  panic("PianoA830: emergency PSCI power-off and reset returned");
}
// The qualification thread's one reader of PianoThermal's GPU and skin readings (the skin structure's version 2 carries the skin policy).
extern "C" bool adreno830_qualification_temps(piano_gpu_temps *out, piano_skin_temps *skin, bool *onAc) {
  OSDictionary *match=IOService::serviceMatching("PianoThermal");
  if(!match)return false;
  IOService *thermal=IOService::copyMatchingService(match);
  match->release();
  if(!thermal)return false;
  IOReturn r=thermal->callPlatformFunction("piano-thermal-gpu-temps",false,out,nullptr,nullptr,nullptr);
  if(r==kIOReturnBadArgument && out->version==PIANO_GPU_TEMPS_VERSION) {
    out->version=PIANO_GPU_TEMPS_VERSION_1;
    r=thermal->callPlatformFunction("piano-thermal-gpu-temps",false,out,nullptr,nullptr,nullptr);
  }
  if (skin) {
    skin->version = PIANO_SKIN_TEMPS_VERSION;
    if (thermal->callPlatformFunction("piano-thermal-skin-temps",false,skin,onAc,nullptr,nullptr)!=kIOReturnSuccess) {
      *skin = {};
      *onAc = false;
    }
  }
  thermal->release();return r==kIOReturnSuccess;
}
SYSCTL_DECL(_machdep);
static struct sysctl_oid gQual607Oid;
static struct sysctl_oid gQualLogOid;
static struct sysctl_oid gExitTraceOid;
static int exitTraceSysctl(struct sysctl_oid *,void *,int,struct sysctl_req *req) {
  if(req->newptr || !kauth_cred_issuser(kauth_cred_get()))return EPERM;
  const uint64_t boot=a830ExitTrace.boot();
  const int bootError=pianogpu::exitTraceReadError(boot);
  if(bootError)return bootError;
  if(!req->oldptr) {req->oldidx=(A830ExitTrace::Capacity+2)*224;return 0;}
  const uint32_t head=a830ExitTrace.head();
  const uint32_t end=head<A830ExitTrace::Capacity?head:A830ExitTrace::Capacity;
  A830ExitTrace::Record row,terminal;
  const uint32_t terminalSeq=a830ExitTrace.copyTerminal(terminal);
  const bool appendTerminal=terminalSeq>end && terminalSeq<=head;
  // Do not output a successful partial snapshot if a producer reserved a slot but has not committed it.
  // EAGAIN here is a bounded retry, not a spin: every pass re-reads boot() and head(), each slot is
  // published exactly once (add() returns before publishing past Capacity, terminal() claims once),
  // so the reserved-but-uncommitted window closes on the producer's next store.
  for(uint32_t seq=1;seq<=end;++seq)
    if(!a830ExitTrace.copy(seq,row))return EAGAIN;
  PianoTemporary<char[224]> lineStorage;
  if(!lineStorage)return ENOMEM;
  auto &line=lineStorage.get();
  int n=snprintf(line,sizeof line,"R3DXLOG-v1 record-bytes=%u boot=%llu next=%u lost=%u\n",
                 unsigned(sizeof row),boot,head+1,head-end-unsigned(appendTerminal));
  const size_t headerBytes=pianogpu::snapshotLength(n,sizeof line);
  if(!headerBytes)return EIO;
  int err=SYSCTL_OUT(req,line,headerBytes);
  const auto writeRecord=[&](uint32_t seq,const A830ExitTrace::Record &r) {
    const int written=snprintf(line,sizeof line,"R3DXREC seq=%u at=%llu stage=%u status=%u a=%llx b=%llx c=%llx d=%llx commit=%u\n",
                             seq,r.at,r.stage,r.status,r.a,r.b,r.c,r.d,seq);
    const size_t bytes=pianogpu::snapshotLength(written,sizeof line);
    return bytes?SYSCTL_OUT(req,line,bytes):EIO;
  };
  for(uint32_t seq=1;!err && seq<=end;++seq) {
    if(!a830ExitTrace.copy(seq,row))return EAGAIN;
    err=writeRecord(seq,row);
  }
  if(!err && appendTerminal)err=writeRecord(terminalSeq,terminal);
  if(err)return err;
  n=snprintf(line,sizeof line,"R3DXEND next=%u",head+1);
  const size_t endBytes=pianogpu::snapshotLength(n,sizeof line,true);
  return endBytes?SYSCTL_OUT(req,line,endBytes):EIO;
}
static int qualLogSysctl(struct sysctl_oid *,void *,int,struct sysctl_req *req) {
  if(req->newptr)return EPERM;
  if(!adreno830_qualification_log_ready())return ENOMEM;
  // sysctl first asks the required size. Reserve the maximum so concurrent new records cannot outgrow it.
  if(!req->oldptr) {req->oldidx=QualLog::capacity*(QualLog::bytes+96)+256;return 0;}
  auto irq=IOSimpleLockLockDisableInterrupt(gQualLogLock);
  const auto bounds=gQualLog->bounds();
  const uint64_t resumes=gQualLog->resumes;
  IOSimpleLockUnlockEnableInterrupt(gQualLogLock,irq);
  char header[160];
  int n=snprintf(header,sizeof header,"C5LOG-v1 first=%llu next=%llu rejected=%llu resumes=%llu\n",bounds.first,bounds.next,bounds.rejected,resumes);
  size_t bytes=pianogpu::snapshotLength(n,sizeof header);
  if(!bytes)return EIO;
  int err=SYSCTL_OUT(req,header,bytes);
  PianoTemporary<QualLog::Record> recordStorage;
  if(!recordStorage)return ENOMEM;
  auto &record=recordStorage.get();
  for(uint64_t sequence=bounds.first;!err && sequence<bounds.next;++sequence) {
    irq=IOSimpleLockLockDisableInterrupt(gQualLogLock);
    const bool ok=gQualLog->copy(sequence,record);
    IOSimpleLockUnlockEnableInterrupt(gQualLogLock,irq);
    if(!ok)return EAGAIN; // snapshot overwritten while reading; never return a successful partial capture. Bounded: the next pass re-reads bounds() under the lock.
    n=snprintf(header,sizeof header,"C5REC seq=%llu bytes=%u\n",sequence,unsigned(record.length));
    bytes=pianogpu::snapshotLength(n,sizeof header);
    if(!bytes)return EIO;
    err=SYSCTL_OUT(req,header,bytes);
    if(!err)err=SYSCTL_OUT(req,record.text,record.length);
    if(!err)err=SYSCTL_OUT(req,"\n",1);
  }
  if(!err)err=SYSCTL_OUT(req,"C5END\n",7); // includes final NUL for CTLTYPE_STRING
  return err;
}
static int qual607Sysctl(struct sysctl_oid *oidp,void *,int,struct sysctl_req *req) {
  int value=adreno830_qual607_control(0);
  const int err=sysctl_handle_int(oidp,&value,0,req);
  if(err || !req->newptr)return err;
  if(value<1 || value>4)return EINVAL;
  return pianogpu::qual607WriteError(adreno830_qual607_control(value));
}
static void registerQual607(bool record) {
  bzero(&gQual607Oid,sizeof gQual607Oid);
  gQual607Oid.oid_parent=&sysctl__machdep_children;gQual607Oid.oid_number=OID_AUTO;
  gQual607Oid.oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  gQual607Oid.oid_name="piano_gpu_qual607";gQual607Oid.oid_handler=qual607Sysctl;gQual607Oid.oid_fmt="I";
  gQual607Oid.oid_descr="GPU qualification flags; commands 3 and 4 require the R3b exit test";
  gQual607Oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&gQual607Oid);
  if(record) {
    gQualLog=static_cast<QualLog *>(IOMallocZero(sizeof(QualLog)));gQualLogLock=IOSimpleLockAlloc();
  }
  bzero(&gQualLogOid,sizeof gQualLogOid);
  gQualLogOid.oid_parent=&sysctl__machdep_children;gQualLogOid.oid_number=OID_AUTO;
  gQualLogOid.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  gQualLogOid.oid_name="piano_gpu_qual607_log";gQualLogOid.oid_handler=qualLogSysctl;gQualLogOid.oid_fmt="A";
  gQualLogOid.oid_descr="C5LOG-v1 bounded read-only qualification records";
  gQualLogOid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&gQualLogOid);
  bzero(&gExitTraceOid,sizeof gExitTraceOid);
  gExitTraceOid.oid_parent=&sysctl__machdep_children;gExitTraceOid.oid_number=OID_AUTO;
  gExitTraceOid.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  gExitTraceOid.oid_name="piano_gpu_r3b_exit";
  gExitTraceOid.oid_handler=exitTraceSysctl;gExitTraceOid.oid_fmt="A";
  gExitTraceOid.oid_descr="R3DXLOG-v1 bounded R3b exit stages";
  gExitTraceOid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&gExitTraceOid);
}
#include <PianoDisplayFollow.h>

SYSCTL_DECL(_machdep);

extern "C" const Adreno830Board *piano_a830_board(void);

extern "C" void proc_selfname(char *, int);
uint32_t nativeAdrenoSurfaceEnabled = 1;
extern "C" IOReturn native_adreno_new_user_client(IOService *, task_t, void *, uint32_t, OSDictionary *, IOUserClient **, unsigned);
extern "C" void native_adreno_note_property_read(const char *);
extern "C" int vsnprintf(char *, size_t, const char *, va_list) __attribute__((format(printf, 3, 0)));
extern "C" int get_preemption_level(void);

namespace {
uint32_t gLevel;    // piano-gpu
bool gTraceAvailable, gTraceGiven;
uint32_t gTraceLevel;
int gLogVerbose = -1;

int sysctlLogVerbose(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  int value = __atomic_load_n(&gLogVerbose, __ATOMIC_RELAXED);
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value != 0 && value != 1) return EINVAL;
  __atomic_store_n(&gLogVerbose, value, __ATOMIC_RELAXED);
  return 0;
}

void registerLogVerbose()
{
  static bool registered;
  if (__atomic_exchange_n(&registered, true, __ATOMIC_ACQ_REL)) return;
  __atomic_store_n(&gLogVerbose, pianolog::bootVerbose(), __ATOMIC_RELAXED);
  static struct sysctl_oid oid;
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_KERN | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = "piano_log_verbose";
  oid.oid_handler = sysctlLogVerbose;
  oid.oid_fmt = "I";
  oid.oid_descr = "Periodic bring-up logging and default GPU register trace (root writes 0 or 1)";
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oid);
}
uint32_t gTraceSync;   // piano-gpu-trace=3: the trace printed synchronously (below)
thread_t gRunThread;   // the starter thread (run below); piano-gpu-trace=3's heartbeat reports its IOLog in progress
uint64_t gRunNoteSince;   // mach_absolute_time at which the starter entered piano_a830_note's IOLog (0: not inside one)
char gRows[Adreno830StatusRows][Adreno830StatusRowBytes];

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t value = fallback;
  if (!PE_parse_boot_argn(name, &value, sizeof value)) value = fallback;
  return value;
}
bool bootArgGetter(void *, const char *name, uint32_t *value) { return PE_parse_boot_argn(name, value, sizeof *value); }

const char *stageName(unsigned stage)
{
  static const char *const names[] = {"S0 inputs", "S1 power", "S2 secure CX", "S3 SMMU", "S4 firmware memory", "S5 GMU/HFI",
                                      "S6 CP", "S7 ZAP", "S8 fence", "S9 Metal", "S10 DCVS"};
  return stage < sizeof names / sizeof names[0] ? names[stage] : stage == A830SRunning ? "running" : "?";
}
}  // namespace

extern "C" void piano_a830_note(const char *format, ...)
{
  char line[256];
  va_list ap;
  va_start(ap, format);
  vsnprintf(line, sizeof line, format, ap);
  va_end(ap);
  const bool starter = gTraceSync && gRunThread && current_thread() == gRunThread;
  if (starter) __atomic_store_n(&gRunNoteSince, mach_absolute_time(), __ATOMIC_RELAXED);
  IOLog("PianoA830: %s\n", line);
  if (starter) __atomic_store_n(&gRunNoteSince, 0ull, __ATOMIC_RELAXED);
}

// ---- the line ring ----------------------------------------------------------------------------------------------------------------
// The driver calls its BootProgress hooks in contexts where nothing may be printed: the register trace inside its tracer lock with
// this CPU's interrupts off (A830TraceLock), the status rows under the status block's spin lock. Kernel printf/IOLog end in
// os_log_with_args, which must not run with interrupts off: piano-gpu=2's first run printed the trace's first line and hung the
// system right after it (2026-11-11 07:20). So the hooks only copy their line into this ring (a short spin lock with interrupts off,
// a bounded memcpy, nothing else), and the logger thread prints it with IOLog from plain thread context. Since 2026-11-12 a push
// wakes the logger (thread_wakeup after the ring's unlock, only while it waits: callable with interrupts off and with spin locks
// held, it never blocks or prints), so the logger no longer polls every millisecond (1000 wakeups a second whatever the GPU did,
// docs/power.md "Idle wakeups by driver"). A held row can arm a deadline. Synchronous trace mode
// (piano-gpu-trace=3) polls every millisecond for its heartbeat.
// A full ring drops lines and counts them; the logger says how many. The trace line of an access is in the ring before the access
// is made, but the console shows it only once the logger has printed every line before it: with -v each console line is drawn
// (tens of ms), so the logger can be many seconds and the whole bring-up behind the driver (2026-11-11 "power1": S1's lines 5 s
// after adreno830_start had returned, docs/forensics-2026-11-11.md). The last printed line is then where the logger was, not the
// access in flight; piano-gpu-trace=3 (below) prints each line before its access instead.
namespace {
enum : unsigned { RingLines = 2048, RingBytes = 160 };
struct LineRing {
  char (*text)[RingBytes];
  uint64_t *stamp;   // piano-gpu-trace=3: mach_absolute_time of each line's push (else null)
  uint32_t head, tail, drops, lock;
};
LineRing gRing;
volatile uint32_t gLoggerWaiting;  // the logger is (about to be) blocked on it: a push wakes it
uint32_t gLoggerChanges;
pianopower::DarkPoller gLoggerDark;

void loggerChanged()
{
  __atomic_add_fetch(&gLoggerChanges, 1u, __ATOMIC_RELEASE);
  thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gLoggerWaiting)));
}

uintptr_t ringLock()
{
  const uintptr_t irq = uintptr_t(ml_set_interrupts_enabled(FALSE));
  while (__atomic_exchange_n(&gRing.lock, 1u, __ATOMIC_ACQUIRE)) {
  }
  return irq;
}
void ringUnlock(uintptr_t irq)
{
  __atomic_store_n(&gRing.lock, 0u, __ATOMIC_RELEASE);
  ml_set_interrupts_enabled(boolean_t(irq));
}

// Any context but a primary interrupt handler; never blocks, never prints.
void ringPush(const char *prefix, const char *text, size_t length)
{
  if (!gRing.text) return;
  const uintptr_t irq = ringLock();
  if (gRing.head - gRing.tail >= RingLines) {
    gRing.drops++;
  } else {
    char *line = gRing.text[gRing.head % RingLines];
    size_t n = 0;
    while (prefix[n] && n < RingBytes - 1) {
      line[n] = prefix[n];
      n++;
    }
    for (size_t i = 0; i < length && text[i] && n < RingBytes - 1; ++i) line[n++] = text[i];
    line[n] = 0;
    if (gRing.stamp) gRing.stamp[gRing.head % RingLines] = mach_absolute_time();
    gRing.head++;
  }
  ringUnlock(irq);
  // The line is in (head stored) before the logger's state is read; the logger stores its state before it reads head: one of the
  // two sees the other (seq_cst on both sides), so no line waits for the logger's next look.
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  if (__atomic_load_n(&gLoggerWaiting, __ATOMIC_RELAXED)) thread_wakeup(reinterpret_cast<event_t>(const_cast<uint32_t *>(&gLoggerWaiting)));
}

bool ringPending()
{
  const uintptr_t irq = ringLock();
  const bool any = gRing.tail != gRing.head;
  ringUnlock(irq);
  return any;
}

bool ringPop(char *out, uint32_t *drops, uint64_t *stamp = nullptr)
{
  const uintptr_t irq = ringLock();
  const bool any = gRing.tail != gRing.head;
  if (any) {
    memcpy(out, gRing.text[gRing.tail % RingLines], RingBytes);
    if (stamp) *stamp = gRing.stamp ? gRing.stamp[gRing.tail % RingLines] : 0;
    gRing.tail++;
  }
  *drops = gRing.drops;
  gRing.drops = 0;
  ringUnlock(irq);
  return any;
}

// The console mailbox canary (2026-11-11): k27 0055/0058 mirror the console into pstore-console=<addr> (cvp@9cb00000, outside XNU's
// DRAM). Across a reset its DRAM decays (1 -> 0, worse when hot), which a dump shows as a damaged signature; during the run nothing
// decays, so a signature word that changes while XNU runs is a real overwrite (by a device, a GPU stream reaching memory untranslated
// above all: piano_a830_smmu_routes). The logger samples the word on work, at most once a second, through an uncached mapping.
struct Canary {
  IOMemoryMap *map;
  volatile const uint32_t *word;
  uint64_t phys;
  uint32_t expected, changes;
};
Canary gCanary;

void canaryStart()
{
  // Args governance 2026-12-01: the mailbox is SoC-fixed (package/include/PianoPstoreConsole.h, the kernel
  // patch 0055's compiled default); pstore-console stays as the override, =0 skips the canary.
  uint64_t base = pianopstore::kConsoleBase;
  const bool given = PE_parse_boot_argn("pstore-console", &base, sizeof base);
  if (!base || (base & 0xfff)) return;
  IODeviceMemory *memory = IODeviceMemory::withRange(base, 0x1000);
  gCanary.map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
  if (memory) memory->release();
  if (!gCanary.map) return;
  gCanary.word = reinterpret_cast<volatile const uint32_t *>(gCanary.map->getVirtualAddress());
  gCanary.phys = base;
  gCanary.expected = *gCanary.word;
  IOLog("PianoA830: console mailbox canary at %#llx source=%s: signature %#x (checked on logger work; a change while XNU runs is an overwrite)\n",
        base, given ? "arg" : "default", gCanary.expected);
}

void canaryCheck()
{
  if (!gCanary.word) return;
  const uint32_t now = *gCanary.word;
  if (now == gCanary.expected) return;
  gCanary.changes++;
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  IOLog("PianoA830: CONSOLE MAILBOX OVERWRITTEN at %#llx while running (t=%llu s, change %u): signature %#x -> %#x; GPU %s\n", gCanary.phys,
        ns / 1000000000ull, gCanary.changes, gCanary.expected, now, adreno830_running() ? "running" : "not running");
  gCanary.expected = now;
}

uint64_t flushHeldRows();   // the next pending row's deadline, or zero

// ---- the synchronous trace (piano-gpu-trace=3, 2026-11-11) ------------------------------------------------------------------------
// Every trace line is printed by the thread that pushed it, after the tracer's lock is given back and before the access the line
// names: Adreno830Start.cpp's traceAccess calls boot_progress_trace_sync once its line is in the ring, and that drains the ring
// (this line and every line before it) with IOLog. So the console's last "t" line is the access in flight or the one just made,
// whatever the logger was doing. Each line carries the uptime of its push: "PianoA830: [27.612] t g1.7 GPUCC w 3d99010 8000001".
// Printing only happens in thread context with interrupts on and preemption enabled (never with interrupts off: the 07:20 hang of
// 2026-11-11); a line pushed anywhere else (a caller that masked interrupts) stays in the ring for the logger, as with 1, and the
// heartbeat counts it. The driver itself gets piano-gpu-trace=1 (PianoA830Board.cpp): runs are counted, so a poll costs a few lines.
// The cost is the console's: with -v every line is drawn into the boot framebuffer, so the bring-up takes tens of seconds instead of
// one, and the time between two accesses grows to milliseconds (a sequence that only fails when it is slow fails here, see the
// forensics page). The driver's polls are all bounded already (iteration or time budgets); what cannot be bounded is one access
// or one SMC that never returns, and the heartbeat names that one instead of a guard.
// The heartbeat (the logger, once a second; every 30 s from 120 s after the bring-up returned): the uptime, the lines pushed and
// printed, what the bring-up thread is doing (printing a line, or past it: its access) and the starter thread's phase and whether it
// is inside an IOLog, each with how long. A stall then shows whether the rest of the system still ran, and where the thread stopped.
IOLock *gPrintLock;            // one printer at a time (the bring-up thread or the logger), so the lines keep their order
uint32_t gPrinted, gPrintedSync, gSyncSkipped;   // (lines pushed: gRing.head)
uint32_t gSyncState;           // 0 none yet, 1 printing a line, 2 past its print (the access), 3 adreno830_start returned
uint64_t gSyncSince;           // mach_absolute_time of the state's start
uint32_t gSyncLineNo;          // the number of the line the bring-up thread printed last
char gSyncLast[RingBytes];     // and its text (copied under gSyncSeq: even = stable)
uint32_t gSyncSeq;
uint32_t gRunPhase;            // RunPhase
uint64_t gRunSince;            // the phase's start
enum RunPhase : uint32_t { RunInit, RunDelay, RunSurvey, RunBringUp, RunReport, RunRoutes, RunWait, RunDone };
const char *const kRunPhases[] = {"starting", "piano-gpu-delay", "survey", "bring-up", "report", "SMMU routes", "waiting 60 s", "done"};

uint64_t msOf(uint64_t abs)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(abs, &ns);
  return ns / 1000000ull;
}

void runPhase(uint32_t phase)
{
  __atomic_store_n(&gRunSince, mach_absolute_time(), __ATOMIC_RELAXED);
  __atomic_store_n(&gRunPhase, phase, __ATOMIC_RELEASE);
}

void printLine(const char *line, uint64_t stamp)
{
  if (gTraceSync && stamp) {
    const uint64_t ms = msOf(stamp);
    IOLog("PianoA830: [%llu.%03llu] %s\n", ms / 1000, ms % 1000, line);
  } else {
    IOLog("PianoA830: %s\n", line);
  }
}

// Drains the ring with IOLog; the caller holds gPrintLock. bringUp: the bring-up thread's drain (its state and last line kept).
void drainRing(bool bringUp)
{
  char line[RingBytes];
  uint32_t drops = 0;
  uint64_t stamp = 0;
  while (ringPop(line, &drops, &stamp)) {
    if (drops) IOLog("PianoA830: (%u lines dropped: the ring was full)\n", drops);
    const uint32_t number = __atomic_add_fetch(&gPrinted, 1u, __ATOMIC_RELAXED);
    if (bringUp) {
      __atomic_add_fetch(&gSyncSeq, 1u, __ATOMIC_ACQ_REL);   // odd: being written
      memcpy(gSyncLast, line, RingBytes);
      gSyncLineNo = number;
      __atomic_add_fetch(&gSyncSeq, 1u, __ATOMIC_ACQ_REL);
      __atomic_store_n(&gSyncSince, mach_absolute_time(), __ATOMIC_RELAXED);
      __atomic_store_n(&gSyncState, 1u, __ATOMIC_RELEASE);
      __atomic_add_fetch(&gPrintedSync, 1u, __ATOMIC_RELAXED);
    }
    printLine(line, stamp);
  }
  if (drops) IOLog("PianoA830: (%u lines dropped: the ring was full)\n", drops);
}

__attribute__((noinline)) void heartbeat()
{
  const uint64_t now = mach_absolute_time();
  static char last[RingBytes]; // one heartbeat logger
  strlcpy(last,"-",sizeof last);
  uint32_t lineNo = 0;
  for (unsigned attempt = 0; attempt < 3; ++attempt) {   // the bring-up thread may be copying it right now
    const uint32_t before = __atomic_load_n(&gSyncSeq, __ATOMIC_ACQUIRE);
    if (before & 1) continue;
    memcpy(last, gSyncLast, RingBytes);
    lineNo = gSyncLineNo;
    if (__atomic_load_n(&gSyncSeq, __ATOMIC_ACQUIRE) == before) break;
    strlcpy(last, "(changing)", sizeof last);
  }
  last[RingBytes - 1] = 0;
  const uint32_t state = __atomic_load_n(&gSyncState, __ATOMIC_ACQUIRE);
  const uint64_t stateMs = msOf(now - __atomic_load_n(&gSyncSince, __ATOMIC_RELAXED));
  const uint32_t phase = __atomic_load_n(&gRunPhase, __ATOMIC_ACQUIRE);
  const uint64_t noteSince = __atomic_load_n(&gRunNoteSince, __ATOMIC_RELAXED);
  const uint64_t ms = msOf(now);
  const uint32_t head = __atomic_load_n(&gRing.head, __ATOMIC_RELAXED), tail = __atomic_load_n(&gRing.tail, __ATOMIC_RELAXED);
  static char what[RingBytes + 64];
  char note[48] = "";
  if (state == 1) snprintf(what, sizeof what, "printing line %u for %llu ms (%s)", lineNo, stateMs, last);
  else if (state == 2) snprintf(what, sizeof what, "past line %u for %llu ms: its access (%s)", lineNo, stateMs, last);
  else if (state == 3) snprintf(what, sizeof what, "adreno830_start returned %llu ms ago", stateMs);
  else snprintf(what, sizeof what, "no line printed yet");
  if (noteSince) snprintf(note, sizeof note, ", inside IOLog for %llu ms", msOf(now - noteSince));
  IOLog("PianoA830: hb %llu.%03llu s: bring-up thread %s; starter: %s for %llu ms%s; lines pushed %u, printed %u (%u by the bring-up "
        "thread), sync prints skipped %u, backlog %u\n", ms / 1000, ms % 1000, what,
        phase < sizeof kRunPhases / sizeof kRunPhases[0] ? kRunPhases[phase] : "?",
        msOf(now - __atomic_load_n(&gRunSince, __ATOMIC_RELAXED)), note, head, __atomic_load_n(&gPrinted, __ATOMIC_RELAXED),
        __atomic_load_n(&gPrintedSync, __ATOMIC_RELAXED), __atomic_load_n(&gSyncSkipped, __ATOMIC_RELAXED), head - tail);
}

// The logger's wait between passes: woken by a push or at a pending row's deadline.
void loggerWait(uint64_t deadline, uint32_t seen)
{
  const event_t event = reinterpret_cast<event_t>(const_cast<uint32_t *>(&gLoggerWaiting));
  const wait_result_t w = deadline ? assert_wait_deadline(event, THREAD_UNINT, deadline) : assert_wait(event, THREAD_UNINT);
  __atomic_store_n(&gLoggerWaiting, 1u, __ATOMIC_RELAXED);
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
  if (ringPending() || __atomic_load_n(&gLoggerChanges, __ATOMIC_ACQUIRE) != seen) {
    if (w == THREAD_WAITING) clear_wait(current_thread(), THREAD_AWAKENED);
  } else if (w == THREAD_WAITING) {
    thread_block(THREAD_CONTINUE_NULL);
  }
  __atomic_store_n(&gLoggerWaiting, 0u, __ATOMIC_RELAXED);
}

void logger(void *, wait_result_t)
{
  char line[RingBytes];
  canaryStart();
  uint64_t second = 0, lastBeat = 0, lastLook = mach_absolute_time();
  nanoseconds_to_absolutetime(1000000000ull, &second);
  for (;;) {
    const uint32_t seen = __atomic_load_n(&gLoggerChanges, __ATOMIC_ACQUIRE);
    const bool dark = !gTraceSync && gLoggerDark.active();
    if (gTraceSync && gPrintLock) {
      // Never wait for the bring-up thread's print: if it is stuck inside IOLog, the heartbeat must still come.
      if (IOLockTryLock(gPrintLock)) {
        drainRing(false);
        IOLockUnlock(gPrintLock);
      }
      const uint64_t now = mach_absolute_time();
      const bool late = __atomic_load_n(&gSyncState, __ATOMIC_ACQUIRE) == 3 && now - gSyncSince > 120 * second;
      if (now - lastBeat >= (late ? 30 * second : second)) {
        lastBeat = now;
        heartbeat();
      }
    } else {
      uint32_t drops = 0;
      while (ringPop(line, &drops)) {
        if (drops) IOLog("PianoA830: (%u lines dropped: the ring was full)\n", drops);
        IOLog("PianoA830: %s\n", line);
      }
      if (drops) IOLog("PianoA830: (%u lines dropped: the ring was full)\n", drops);
    }
    // Sample the canary during existing logger work.
    const uint64_t now = mach_absolute_time();
    if (!dark && now - lastLook >= second) {
      lastLook = now;
      canaryCheck();
    }
    const uint64_t pending = dark ? 0 : flushHeldRows();
    if (gTraceSync) {
      IOSleep(1);
      continue;
    }
    loggerWait(pending, seen);
  }
}
}  // namespace

// piano-gpu-trace=3: called by traceAccess (Adreno830Start.cpp) after the tracer's lock, before the access (see above).
extern "C" void boot_progress_trace_sync(void)
{
  if (!gTraceSync || !gPrintLock || !gRing.text) return;
  if (!ml_get_interrupts_enabled() || ml_at_interrupt_context() || get_preemption_level() != 0) {
    __atomic_add_fetch(&gSyncSkipped, 1u, __ATOMIC_RELAXED);   // the logger prints it
    return;
  }
  IOLockLock(gPrintLock);
  drainRing(true);
  __atomic_store_n(&gSyncSince, mach_absolute_time(), __ATOMIC_RELAXED);
  __atomic_store_n(&gSyncState, 2u, __ATOMIC_RELEASE);
  IOLockUnlock(gPrintLock);
}

// ---- BootProgress hooks (Adreno830Status.h): into the ring only ------------------------------------------------------------------
// The overlay rows: each row whose text changed (row 0 the summary, rows 1-3 the diagnostic page of piano-gpu-status=2). Once the GPU
// runs ("GPU RUN ..."), the rows change every second (submissions, clock, temperature, the queue figures): the login run printed two
// of them a second for the whole session. From then on a row is printed when it changed and 10 s have passed since it was last, or at
// once when row 0's state (its second word: RUN, LOST, ...) or its fault or hang count changed; a row held back is printed by the
// logger thread when its 10 s are up, so the last state of an idle GPU still shows. Before the GPU runs (the bring-up) every change
// is printed at once, as before. Under the ring's lock (the hook runs under the status block's spin lock, the logger beside it).
namespace {
enum : unsigned { RowSlots = Adreno830StatusRows < 4 ? Adreno830StatusRows : 4 };
const char *const kRowPrefixes[] = {"row0 ", "row1 ", "row2 ", "row3 "};
char gRowHeld[RowSlots][Adreno830StatusRowBytes];
bool gRowPending[RowSlots];
uint64_t gRowShownAt[RowSlots];
uint64_t gRowEvery;   // 10 s in mach_absolute_time units (set by start())

}  // namespace

extern "C" void boot_progress_gpu_rows(const char (*rows)[Adreno830StatusRowBytes], unsigned count)
{
  static char out[RowSlots][Adreno830StatusRowBytes]; // caller holds the status lock
  bool show[RowSlots] = {}, scheduled = false;
  const bool running = count && !strncmp(rows[0], "GPU RUN ", 8);
  const uint64_t now = mach_absolute_time();
  const uintptr_t irq = ringLock();
  for (unsigned i = 0; i < count && i < RowSlots; ++i) {
    if (!memcmp(gRows[i], rows[i], Adreno830StatusRowBytes)) {
      gRowPending[i] = false;   // back to what the console shows
      continue;
    }
    bool due = !running || !gRowEvery || now - gRowShownAt[i] >= gRowEvery;
    if (!due && i == 0) due = PianoA830RowZeroStateChanged(gRows[0], rows[0], Adreno830StatusRowBytes);
    if (due) {
      memcpy(gRows[i], rows[i], Adreno830StatusRowBytes);
      gRows[i][Adreno830StatusRowBytes - 1] = 0;
      memcpy(out[i], gRows[i], Adreno830StatusRowBytes);
      gRowShownAt[i] = now;
      gRowPending[i] = false;
      show[i] = true;
    } else {
      memcpy(gRowHeld[i], rows[i], Adreno830StatusRowBytes);
      gRowHeld[i][Adreno830StatusRowBytes - 1] = 0;
      scheduled |= !gRowPending[i];
      gRowPending[i] = true;
    }
  }
  ringUnlock(irq);
  if (scheduled) loggerChanged();
  for (unsigned i = 0; i < RowSlots; ++i)
    if (show[i]) ringPush(kRowPrefixes[i], out[i], Adreno830StatusRowBytes);
}

namespace {
uint64_t flushHeldRows()
{
  static char out[RowSlots][Adreno830StatusRowBytes]; // caller holds the status lock
  bool show[RowSlots] = {};
  const uint64_t now = mach_absolute_time();
  uint64_t next = 0;
  const uintptr_t irq = ringLock();
  for (unsigned i = 0; i < RowSlots; ++i) {
    if (!gRowPending[i]) continue;
    const uint64_t due = gRowShownAt[i] + gRowEvery;
    if (now < due) {
      if (!next || due < next) next = due;
      continue;
    }
    memcpy(gRows[i], gRowHeld[i], Adreno830StatusRowBytes);
    memcpy(out[i], gRowHeld[i], Adreno830StatusRowBytes);
    gRowShownAt[i] = now;
    gRowPending[i] = false;
    show[i] = true;
  }
  ringUnlock(irq);
  for (unsigned i = 0; i < RowSlots; ++i)
    if (show[i]) ringPush(kRowPrefixes[i], out[i], Adreno830StatusRowBytes);
  return next;
}
}  // namespace

// UniXNU-piano's event lines (NativeAdrenoPublish.cpp, Adreno830Status.h): whatever piano-gpu-trace and piano-gpu-status say.
extern "C" void boot_progress_gpu_event(const char *text)
{
  if (text) ringPush("gpu ", text, RingBytes);
}
// The kernel-wide secure-call lock (package/include/PianoScmLock.h, docs/scm-lock.md). PianoA830 owns the word, as it owns the DRV-2
// word: it links before every other user, which import this single copy (their descriptors name com.unixnu.driver.PianoA830 as a
// library). Its own calls take it through adreno830_board_scm_hold: around every yielding request of the driver's Sm8750Scm (its
// ops->lock/unlock, after/before its SCM mutex) and once around the ZAP's PAS 13 sequence (init_image .. auth_and_reset).
extern "C" volatile uint32_t sm8750_scm_owner;
volatile uint32_t sm8750_scm_owner = 0;
// The holder's liveness beat (F4): bumped by the lock holder through piano_scm_lock_beat while it owns the word; the
// waiter's 30 s bound counts quiet time since the last beat, so a long legitimate secure call keeps its lock.
extern "C" volatile uint32_t sm8750_scm_beat;
volatile uint32_t sm8750_scm_beat = 0;
// The secure world's wait queues: who sleeps in them and whose a wake is, whichever kext fetched it (PianoPower/Sm8750Scm.c, compiled
// into each).
extern "C" Sm8750ScmWaitq sm8750_scm_waitq;
Sm8750ScmWaitq sm8750_scm_waitq = {};
// PianoScmBridgeOff, On or Unknown (package/include/PianoScmBridge.h): unless off, a secure call's buffer needs a bridge. Set by
// PianoKeyboard's devauth client and read by the callers that name a buffer, both under the lock above.
extern "C" volatile uint32_t sm8750_scm_bridged;
volatile uint32_t sm8750_scm_bridged = 0;
namespace {
PIANO_SCM_KERNEL_LOCK(gScmLock, PianoScmTagA830, "PianoA830");
}  // namespace
extern "C" void adreno830_board_scm_hold(int take)
{
  if (take) piano_scm_kernel_take(&gScmLock);
  else piano_scm_kernel_give(&gScmLock);
}
extern "C" void adreno830_board_scm_beat(void)
{
  piano_scm_lock_beat(&gScmLock.lock);
}

// The WCN7860 PMU's shared rails (package/include/PianoWcnRails.h, docs/drivers/bluetooth.md §7.1): the state and lock words of the
// two radios' drivers (PianoWifi, PianoBluetooth), kept here for the same reason as the words above: PianoA830 links before both,
// which import this single copy. PianoA830 itself never touches them.
extern "C" volatile uint32_t piano_wcn_rails_state;
volatile uint32_t piano_wcn_rails_state = 0;
extern "C" volatile uint32_t piano_wcn_pmu_owner;
volatile uint32_t piano_wcn_pmu_owner = 0;
extern "C" volatile uint32_t piano_wcn_wifi_ch6_coex;
volatile uint32_t piano_wcn_wifi_ch6_coex = 0;

// The shared multimedia votes (package/include/PianoMmVotes.h, docs/drivers/camera.md §4.3.1): MXC, MMCX and BCM MM1 on apps DRV-2,
// reference-counted between PianoVideo and PianoCamera (the display's floor in its own word): the lock and the state words, kept
// here for the same reason as the words above. PianoA830 itself never touches them (it votes none of the three).
extern "C" volatile uint32_t piano_mm_votes_owner;
volatile uint32_t piano_mm_votes_owner = 0;
extern "C" volatile uint32_t piano_mm_votes[32];
volatile uint32_t piano_mm_votes[32] = {};

namespace {
__attribute__((format(printf, 1, 2))) void gpuLine(const char *format, ...)
{
  char line[RingBytes];
  va_list ap;
  va_start(ap, format);
  vsnprintf(line, sizeof line, format, ap);
  va_end(ap);
  boot_progress_gpu_event(line);
}
}  // namespace

namespace {
// gpu-votes-follow (A830Idle.h A830FollowReason): the name in the console lines and machdep.piano_gpu_idle_votes_state.
const char *followReasonName(uint32_t reason)
{
  switch (reason) {
  case A830FollowOff: return "off";
  case A830FollowDisplay: return "display";
  case A830FollowGpu: return "gpu";
  case A830FollowCpu: return "cpu";
  case A830FollowCpuTop: return "cpu-top";
  default: return "?";
  }
}
}  // namespace

// gpu-votes-follow: the busiest CPU cluster's MHz from PianoThermal ("piano-thermal-cpu-mhz", lock-free there), for the follow's CPU
// step. The DCVS thread calls it at most every A830FollowCpuPollMs while the follow is on; the service is looked up once (again at most
// every 5 s while it is missing) and kept: PianoThermal never goes away.
extern "C" uint32_t adreno830_board_cpu_mhz(bool *icc)
{
  *icc = false;
  static IOService *thermal;
  static const OSSymbol *symbol;
  static uint64_t lastLookNs;
  if (!thermal) {
    uint64_t now = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &now);
    if (lastLookNs && now - lastLookNs < 5000000000ull) return 0;
    lastLookNs = now;
    if (!symbol) symbol = OSSymbol::withCStringNoCopy("piano-thermal-cpu-mhz");
    if (!symbol) return 0;
    OSDictionary *match = IOService::serviceMatching("PianoThermal");
    if (!match) return 0;
    thermal = IOService::copyMatchingService(match);   // kept (retained) for the boot
    match->release();
    if (!thermal) return 0;
  }
  uint32_t mhz = 0;
  if (thermal->callPlatformFunction(symbol, false, &mhz, icc, nullptr, nullptr) != kIOReturnSuccess) return 0;
  return mhz;
}

namespace {
namespace knobs = pianothermal::knobs;
namespace perf = pianothermal::perf;

knobs::Table gGpuKnobs(pianogpu::kGpuKnobs);
IOLock *gGpuKnobLock;
uint32_t gGpuIdleVotes;

void publishGpuKnobs()
{
  __atomic_store_n(&gGpuIdleVotes, gGpuKnobs.effective(pianogpu::idleVotes), __ATOMIC_RELEASE);
}

void readGpuKnobs()
{
  uint32_t value;
  if (PE_parse_boot_argn("piano-gpu-idle-votes", &value, sizeof value))
    gGpuKnobs.fillRow(pianogpu::idleVotes, value <= A830IdleVotesAll ? value : 0);

  if (!pianoknobctl::readBootRow(gGpuKnobs, pianogpu::idleVotes, "piano-knob-idle_votes"))
    piano_a830_note("knob table: malformed piano-knob-idle_votes");
  publishGpuKnobs();
}

// Bring-up consumes the published value. Reconcile a write that raced with DCVS startup.
[[clang::noinline]] void applyGpuLiveKnobs()
{
  A830IdleVotesState live = {};
  adreno830_idle_votes_state(&live);
  const uint32_t idle = gGpuKnobs.effective(pianogpu::idleVotes);
  if (live.mode == 1 && live.mask != idle) adreno830_idle_votes_set(idle);
}
}  // namespace

// The GPU's idle policy (adreno830/A830Idle.h):
//   piano-gpu-idle=0|1|2 (default 1): 0 as before; 1 the stretched DCVS idle window; 2 + the idle votes and slumber;
//   piano-gpu-idle-ms=<ms> (1000, 100..60000): quiet this long -> the idle votes and slumber;
//   piano-gpu-idle-slumber=0|1 (1): with 2, also P1's full slumber (0: the votes alone);
//   piano-gpu-idle-ddr=<level> (default 0): the GPU's host DDR base level
//       while idle, never above the level held;
//   piano-gpu-idle-rails=<vlvl> (0x140, RPMh NOM_L1): the host CX/MX floor used after S10; zero keeps the bring-up vote.
//   piano-gpu-idle-votes=0|1|2|3 (absent: 3, the installed value; an explicit 0: no live votes; mode 1 only, the daily line's): the idle
//       votes without mode 2's slumber and S10 drop,
//       bit 0 the rails, bit 1 the DDR; machdep.piano_gpu_idle_votes changes it at run time (root), machdep.piano_gpu_idle_votes_state
//       says what is held (idle-power, 2026-11-29: the host CX/MX votes at their tables' top and DDR level 11 were never lowered on
//       the daily line, whose guarded fullopp curve refuses mode 2).
//   piano-gpu-votes-follow=0|1 (default 1; mode 1 only): host DDR follows the display floor, the GPU level's bus-min and the CPU step;
//       in S10 the shared CX/MX floor takes over from the bring-up vote in every mode.
//       machdep.piano_gpu_votes_follow at run time (root);
//   piano-gpu-votes-follow-cpu=<MHz> (2400; 0 no CPU input, else 1000..5000): any CPU cluster at or above it lifts the followed DDR
//       vote to level 8, 800 MHz above it to the top; machdep.piano_gpu_votes_follow_cpu at run time (root).
extern "C" void adreno830_board_idle(A830IdleConfig *config)
{
  if (!config) return;
  config->mode = pianogpu::idleMode(bootArg("piano-gpu-idle", 1));
  config->activeMin = bootArg("piano-gpu-idle-active-min", 1) == 1;
  uint32_t ms;
  const bool explicitIdleMs = bootArgGetter(nullptr, "piano-gpu-idle-ms", &ms);
  if (!explicitIdleMs) ms = 1000;
  config->idleMs = ms < 100 ? 100 : ms > 60000 ? 60000 : ms;
  config->slumber = bootArg("piano-gpu-idle-slumber", 1) != 0;
  config->railVlvl = bootArg("piano-gpu-idle-rails", 0x140);
  // args governance: absent piano-gpu-idle-votes is the installed 3 (all live votes on the daily line); an explicit 0 still
  // means no live votes; the mode 1 gate stays.
  config->liveVotes = config->mode == 1 ? uint8_t(__atomic_load_n(&gGpuIdleVotes, __ATOMIC_ACQUIRE)) : 0;
  // Mode 1 defaults to 5 s lit. Explicit 0 disables it, 1 follows piano-gpu-idle-ms, 100..60000 sets ms. A value the
  // switch refuses is off. The strict R3b line refuses it later (adreno830 bindPower), as the run-time switch does.
  uint32_t p1Ms = 0;
  if (config->mode != 1 || A830IdleP1Ms(bootArg("piano-gpu-idle-p1", A830IdleP1Default(explicitIdleMs)), config->idleMs, &p1Ms)) p1Ms = 0;
  config->liveSlumberMs = p1Ms;
  config->follow = config->mode == 1 && bootArg("piano-gpu-votes-follow", 1) == 1 ? 1 : 0;
  const uint32_t followCpu = bootArg("piano-gpu-votes-follow-cpu", 2400);
  config->followCpuMhz = A830FollowCpuValid(followCpu) ? followCpu : 2400;
  const Adreno830Board *board = piano_a830_board();
  const uint32_t asked = bootArg("piano-gpu-idle-ddr", 0);
  config->ddrLevel = board && asked < board->ddr_levels ? uint8_t(asked) : 0;
  gpuLine("idle: piano-gpu-idle=%u (slumber %u, after %u ms); GPU idle DDR base level %u, shared rail floor vlvl %#x; "
          "idle votes at run time %u (piano-gpu-idle-votes, machdep.piano_gpu_idle_votes: bit 0 rails, bit 1 DDR; mode 1 only)",
          config->mode, config->mode >= 2 && config->slumber ? 1u : 0u, config->idleMs, config->ddrLevel,
          config->railVlvl, unsigned(config->liveVotes));
  gpuLine("idle: full slumber at run time %u ms (piano-gpu-idle-p1, machdep.piano_gpu_idle_p1: 0 off, 1 after "
          "piano-gpu-idle-ms, 100..60000 ms; mode 1 only; GX and CX off)", unsigned(config->liveSlumberMs));
  gpuLine("idle: host DDR follows need %u (piano-gpu-votes-follow, machdep.piano_gpu_votes_follow; mode 1 only), CPU step at %u MHz "
          "(piano-gpu-votes-follow-cpu, machdep.piano_gpu_votes_follow_cpu; 0 none)", unsigned(config->follow), config->followCpuMhz);
}

extern "C" void adreno830_board_idle_event(const A830IdleEvent *e)
{
  if (!e) return;
  switch (e->kind) {
  case A830IdleEventDown:
    gpuLine("idle: votes down after %llu ms quiet (#%u): DDR level %u (%u MB/s), CX %#x MX %#x", (unsigned long long)e->ms, e->count,
            e->ddrLevel, e->ddrKbps / 1000, e->cxVlvl, e->mxVlvl);
    break;
  case A830IdleEventUp:
    gpuLine("idle: votes up after %llu ms down (#%u): DDR level %u (%u MB/s), CX %#x MX %#x", (unsigned long long)e->ms, e->count,
            e->ddrLevel, e->ddrKbps / 1000, e->cxVlvl, e->mxVlvl);
    break;
  case A830IdleEventSlumber:
    gpuLine("idle -> slumber after %llu ms quiet (#%u, entry %u us); votes CX %#x MX %#x DDR level %u (%u MB/s)",
            (unsigned long long)e->ms, e->count, e->us, e->cxVlvl, e->mxVlvl, e->ddrLevel, e->ddrKbps / 1000);
    break;
  case A830IdleEventWake:
    gpuLine("wake after %llu ms asleep (#%u): the wake took %u.%03u ms (what the first submission waited)", (unsigned long long)e->ms,
            e->count, e->us / 1000, e->us % 1000);
    break;
  case A830IdleEventFailed:
    gpuLine("idle: a host vote failed (rpmh %d, #%u): no idle votes for this boot; DDR level %u CX %#x MX %#x", e->result, e->count,
            e->ddrLevel, e->cxVlvl, e->mxVlvl);
    break;
  case A830IdleEventSlumberOff:
    gpuLine("idle: a slumber or wake failed (step %#x, %#x, %u failures): no slumber for this boot", e->us, unsigned(e->result), e->count);
    break;
  case A830IdleEventFloor:
    if (!e->result)
      gpuLine("idle: lowered the host DDR base (combined level %u, %u MB/s); the GMU keeps its own vote", e->ddrLevel,
              e->ddrKbps / 1000);
    else
      gpuLine("idle: the boot DDR vote could not drop (rpmh %d): level %u (%u MB/s) stays", e->result, e->ddrLevel, e->ddrKbps / 1000);
    break;
  case A830IdleEventSummary:
    gpuLine("idle last %llu s: votes down %u, up %u, down %u.%u %% of the time; slumbers %u, wakes %u, longest wake %u.%03u ms; "
            "followed votes %u", (unsigned long long)(e->ms / 1000), e->downs, e->ups, e->downPermille / 10, e->downPermille % 10,
            e->slumbers, e->wakes, e->maxWakeUs / 1000, e->maxWakeUs % 1000, e->follows);
    break;
  case A830IdleEventFollow:
    gpuLine("votes follow (#%u): GPU level %u -> DDR level %u (%u MB/s), CX %#x MX %#x (%s)", e->count, e->us, e->ddrLevel,
            e->ddrKbps / 1000, e->cxVlvl, e->mxVlvl, followReasonName(uint32_t(e->result)));
    break;
  case A830IdleEventDdrFailed:
    gpuLine("a host DDR vote did not complete (rpmh %d, #%u): DDR level %u held, to be sent again", e->result, e->count, e->ddrLevel);
    break;
  case A830IdleEventRailFloorFailed:
    gpuLine("shared rail floor handoff failed (rpmh %d), attempted to restore bring-up votes; host CX %#x MX %#x",
            e->result, e->cxVlvl, e->mxVlvl);
    break;
  default:
    break;
  }
}
extern "C" void boot_progress_display_status(const char *detail, uint64_t value)
{
  char text[96];
  snprintf(text, sizeof text, "%s %#llx", detail ? detail : "-", value);
  ringPush("status ", text, sizeof text);
}
// The register trace: called before each traced access, inside the tracer's lock with interrupts off.
extern "C" void boot_progress_trace(const char *text)
{
  if (boot_progress_trace_enabled() && text) ringPush("t ", text, RingBytes);
}
bool pianolog::piano_log_verbose()
{
  const int value = __atomic_load_n(&gLogVerbose, __ATOMIC_RELAXED);
  return value < 0 ? bootVerbose() : value == 1;
}
extern "C" bool piano_gpu_trace_available(unsigned) { return gTraceAvailable; }
extern "C" int boot_progress_trace_enabled(void)
{
  return gTraceAvailable && pianolog::traceEnabled(gTraceGiven, gTraceLevel, pianolog::piano_log_verbose());
}

extern "C" void piano_a830_report(IOReturn result)
{
  const Adreno830Status &s = adreno830_status;
  piano_a830_note("adreno830_start: %#x; stage %u (%s) state %u step %#x reason %u ioreturn %#x reg %#llx value %#llx expect %#llx",
                  result, s.stage, stageName(s.stage), s.state, s.step, s.reason, s.ioreturn, s.reg, s.value, s.expect);
  const Adreno830Failure *f = adreno830_last_failure();
  if (f && (f->stage || f->step || f->reason || f->ior))
    piano_a830_note("last failure: S%u step %#x reason %u ior %#x reg %#llx value %#llx expect %#llx", f->stage, f->step, f->reason,
                    f->ior, f->reg, f->value, f->expect);
  piano_a830_note("S0 facts: soc %u feature %#x speed-bin %#x profile %u (set %u) boot %u ms; aux0 %#llx aux1 %#llx", s.soc_id,
                  s.feature_code, s.speed_bin, s.profile, s.profile_set, s.boot_ms, s.aux[0], s.aux[1]);
  for (unsigned i = 0; i < A830StageCount; ++i)
    if (s.stage_us[i]) piano_a830_note("stage %s: %u us", stageName(i), s.stage_us[i]);
  for (unsigned i = 0; i < Adreno830StatusRows; ++i)
    if (s.rows[i][0]) piano_a830_note("row%u %.*s", i, int(Adreno830StatusRowBytes), s.rows[i]);
}

// ---- the LLCC island slice --------------------------------------------------------------------------------------------------------
// ISLAND1 (SCID 12), the ADSP's island cache: the kernel reserves its ways before the ADSP starts (piano_pm.c). Read
// only here, for "piano-llcc-island-ready" (PianoPowerContract.h pianopower::llccIslandReady) and the CX/MX sleep set.
namespace {
constexpr uint64_t kIslandAttr0 = 0x26800000 + 0x41000 + 64 * 12;   // llcc-qcom.c LLCC_V6_TRP_ATTR0_CFGn; ATTR1 at +8
volatile const uint32_t *gIsland;

bool islandReady()
{
  const volatile uint32_t *attr = __atomic_load_n(&gIsland, __ATOMIC_ACQUIRE);
  return attr && attr[0] == 0x7fffffff && attr[2] == 0;   // every way reserved, none a bonus way
}

void islandStart()
{
  IODeviceMemory *memory = IODeviceMemory::withRange(kIslandAttr0 & ~0xfffull, 0x1000);
  IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
  OSSafeReleaseNULL(memory);
  if (!map) return;
  __atomic_store_n(&gIsland, reinterpret_cast<volatile const uint32_t *>(map->getVirtualAddress() + (kIslandAttr0 & 0xfff)), __ATOMIC_RELEASE);
  piano_a830_note("llcc: island %s", islandReady() ? "reserved" : "NOT reserved: the CX/MX rails keep their level through a sleep");
}
}  // namespace

// Read-only first capacity-refusal snapshots survive process exit and bypass IOLog format-address decoding.
namespace {
int sysctlGpuRefusals(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  if(req->newptr)return EPERM;
  PianoTemporary<char[NativeAdrenoResidencyLineBytes]> lineStorage;
  if(!lineStorage)return ENOMEM;
  auto &line=lineStorage.get();
  bool any=false;
  NativeAdrenoPlacesNow places;
  native_adreno_places_now(&places);
  for(unsigned entry=0;entry<3*places.backed;++entry) {
    for(unsigned row=0;row<NativeAdrenoFailureRows;++row) {
      char failure[160];   // not the residency rows' line below (-Wshadow)
      const int count=native_adreno_failure_line(entry,row,failure,sizeof(failure)-1);
      if(count<=0)break;
      const size_t bytes=size_t(count)<sizeof(failure)-1?size_t(count):sizeof(failure)-2;
      failure[bytes]='\n';
      const int error=SYSCTL_OUT(req,failure,bytes+1);
      if(error)return error;
      any=true;
    }
  }
  for(unsigned slot=0;slot<places.backed;++slot) {
    for(unsigned closed=0;closed<2;++closed) {
      const int count=native_adreno_residency_line(slot,closed!=0,line,sizeof(line)-1);
      if(count<=0)continue;
      const size_t bytes=size_t(count)<sizeof(line)-1?size_t(count):sizeof(line)-2;
      line[bytes]='\n';
      const int error=SYSCTL_OUT(req,line,bytes+1);
      if(error)return error;
      any=true;
    }
  }
  return any?SYSCTL_OUT(req,"",1):SYSCTL_OUT(req,"none\n",6);
}
// machdep.piano_gpu_places (read-only, any user; W-091): the GPU connections' places. "live" and "orphans" are the ones taken now (an
// orphan: a closed connection whose jobs still drain), "peak" the most live at once, "refused" the opens that found none free since the
// boot, "limit" how many there are: the GPU address space (the SMMU's input bits) over an ordinary connection's window. "backed": the
// places the registry has memory for. "tables": what the driver's table budget holds now (every connection's tables and fixed objects,
// the registry; W-091 review P1), its limit (a share of max_mem), the most it held and how often it refused (each a NoResources).
// "memory": the same of the memory the connections' buffers and imports hold wired (NativeAdrenoGpuBudget.h).
int sysctlGpuPlaces(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  if(req->newptr)return EPERM;
  NativeAdrenoPlacesNow now;
  native_adreno_places_now(&now);
  // In three parts (the frame limit): the longest one is 147 characters and the NUL with every figure at its widest.
  char line[152];
  int count=snprintf(line,sizeof line,"live=%u orphans=%u peak=%u refused=%u limit=%u backed=%u ",now.live,now.orphans,now.peak,now.refused,
                     now.places,now.backed);
  if(count<=0 || size_t(count)>=sizeof line)return EIO;
  const int error=SYSCTL_OUT(req,line,size_t(count));
  if(error)return error;
  count=snprintf(line,sizeof line,"input-bits=%u window-MiB=%u tables-KiB=%u tables-limit-KiB=%u tables-peak-KiB=%u tables-refused=%u ",
                 now.input_bits,now.window_mib,now.table_kib,now.table_limit_kib,now.table_peak_kib,now.table_refused);
  if(count<=0 || size_t(count)>=sizeof line)return EIO;
  if(const int half=SYSCTL_OUT(req,line,size_t(count)))return half;
  count=snprintf(line,sizeof line,"memory-MiB=%u memory-limit-MiB=%u memory-peak-MiB=%u memory-refused=%u",
                 now.memory_mib,now.memory_limit_mib,now.memory_peak_mib,now.memory_refused);
  return count>0 && size_t(count)<sizeof line?SYSCTL_OUT(req,line,size_t(count)+1):EIO;
}

int sysctlGpuGlSurfaceClient(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&nativeAdrenoSurfaceEnabled, __ATOMIC_RELAXED));
  int err = sysctl_handle_int(oid, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 0 && value != 1) return EINVAL;
  __atomic_store_n(&nativeAdrenoSurfaceEnabled, uint32_t(value), __ATOMIC_RELAXED);
  return 0;
}

void registerGlSurfaceClient()
{
  __atomic_store_n(&nativeAdrenoSurfaceEnabled, bootArg("piano-gpu-gl-surface-client", 1) == 1, __ATOMIC_RELAXED);
  static struct sysctl_oid oid;
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = "piano_gpu_gl_surface_client";
  oid.oid_handler = sysctlGpuGlSurfaceClient;
  oid.oid_fmt = "I";
  oid.oid_descr = "Allow new IOAccel type 0x20 GL surface connections (0/1)";
  oid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&oid);
}

// ---- gpu-gap A/B (20261130-ui-perf/ANALYSIS.md "ONE change"): the live switch of the GPU ring's inter-job dead time ----
// (machdep.piano_gpu_fence_event is gone, W-025: every fence wait blocks on the job-completion event, with no timer slice while the
// fence interrupt is on; A830Fence::wait.)
// machdep.piano_gpu_ext_inflight (root): 0/1 one in-flight job per external range (the old admission control), 2..6 that many
// (the reserved slot and the newest N - 1 shared slots; the next submission waits its oldest fence as before; the seven oldest
// shared slots stay WindowServer's). Above 6: EINVAL, unchanged. Live: read per submit. One line per change. The boot's value is
// piano-gpu-ext-inflight (default 5, pianogpu::kExtInflightDefault).
int sysctlGpuExtInflight(struct sysctl_oid *oidp,void *,int,struct sysctl_req *req)
{
  int value=int(__atomic_load_n(&adreno830_ext_inflight,__ATOMIC_ACQUIRE));
  const int err=sysctl_handle_int(oidp,&value,0,req);
  if(err || !req->newptr)return err;
  if(const int refused=pianogpu::extInflightWriteError(value,Adreno830ExtInflightMax))return refused;
  const uint32_t before=__atomic_exchange_n(&adreno830_ext_inflight,uint32_t(value),__ATOMIC_ACQ_REL);
  if(before!=uint32_t(value))
    gpuLine("external in-flight %u (machdep.piano_gpu_ext_inflight; was %u): %s",value,before,
            value>=2?"jobs past the reserved one in the newest shared slots":"one job per external range");
  return 0;
}
extern "C" NativeAdrenoSurfaceFenceTable *native_adreno_surface_fence_table;   // NativeAdrenoUserClient.cpp
// machdep.piano_surface_sync (read-only): the CPU locks of IOSurfaces the GPU imported (NativeAdrenoSurfaceSync.h), since boot.
int sysctlSurfaceSync(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  using Stats=NativeAdrenoSurfaceSyncStats;
  static const struct {const char *name;uint64_t Stats::*value;} fields[]={
    {"imports",&Stats::attached},{"refused",&Stats::refused},{"freed",&Stats::detached},{"made_current",&Stats::made_current},
    {"locks",&Stats::locks},{"waits",&Stats::waits},{"waited_us",&Stats::waited_us},{"longest_us",&Stats::longest_us},
    {"stalls",&Stats::stalls},{"released",&Stats::released},
    {"events",&Stats::events},{"events_waited",&Stats::events_waited}};
  Stats s;
  native_adreno_surface_sync_stats(&s);
  int error=0;
  for(const auto &field:fields) {
    char text[40];   // one field at a time: the frame limit
    const int length=snprintf(text,sizeof text,"%s %llu ",field.name,(unsigned long long)(s.*field.value));
    if(!error)error=SYSCTL_OUT(req,text,size_t(length));
  }
  return error?error:SYSCTL_OUT(req,"",1);
}
// machdep.piano_adreno_submit_retry (read-only, W-133 follow-up): the kernel's Busy / retry answers to submissions per reason since
// boot and the ring-wide transient charge, peak, budget and pressure (NativeAdrenoSubmit.h NativeAdrenoSubmitRetryReason).
int sysctlSubmitRetry(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  NativeAdrenoSubmitRetryInfo info;
  native_adreno_submit_retry_stats(&info);
  int error=0;
  for(unsigned field=0;field<NativeAdrenoSubmitRetryFields;++field) {
    uint64_t value=0;
    const char *name=NativeAdrenoSubmitRetryField(info,field,value);
    char text[48];   // one field at a time: the frame limit
    const int length=snprintf(text,sizeof text,"%s%s=%llu",field?" ":"",name,(unsigned long long)value);
    if(!error)error=SYSCTL_OUT(req,text,size_t(length));
  }
  return error?error:SYSCTL_OUT(req,"",1);
}
// machdep.piano_adreno_submit_entry (read-only, W-133): the Submit entry's arrivals in band and out of line, the largest out-of-line
// record, and every non-success answer of the entry by its site since boot (NativeAdrenoEntry.h NativeAdrenoEntryCounter).
int sysctlSubmitEntry(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  NativeAdrenoSubmitEntryInfo info;
  native_adreno_submit_entry_stats(&info);
  int error=0;
  for(unsigned field=0;field<NativeAdrenoEntryCounters;++field) {
    char text[48];   // one field at a time: the frame limit
    const int length=snprintf(text,sizeof text,"%s%s=%llu",field?" ":"",NativeAdrenoEntryCounterName(field),
                              (unsigned long long)info.counters[field]);
    if(!error)error=SYSCTL_OUT(req,text,size_t(length));
  }
  return error?error:SYSCTL_OUT(req,"",1);
}
// machdep.piano_adreno_submit_spans (read-only, W-133 follow-up 2): the CPU time of the 92 line's submit and retirement sections
// (NativeAdrenoSubmit.h NativeAdrenoSubmitSpan), "name=calls/ns/items" each since boot. An instrument for one RAM boot.
int sysctlSubmitSpans(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  int error=0;
  for(unsigned span=0;span<NativeAdrenoSpans;++span) {   // one span at a time, not a copy of the totals: the frame limit
    const uint64_t calls=__atomic_load_n(&native_adreno_submit_spans.calls[span],__ATOMIC_RELAXED);
    const uint64_t items=__atomic_load_n(&native_adreno_submit_spans.items[span],__ATOMIC_RELAXED);
    uint64_t ns=0;
    absolutetime_to_nanoseconds(__atomic_load_n(&native_adreno_submit_spans.ticks[span],__ATOMIC_RELAXED),&ns);
    char text[72];
    const int length=snprintf(text,sizeof text,"%s%s=%llu/%llu/%llu",span?" ":"",NativeAdrenoSpanName(span),
                              (unsigned long long)calls,(unsigned long long)ns,(unsigned long long)items);
    if(!error)error=SYSCTL_OUT(req,text,size_t(length));
  }
  return error?error:SYSCTL_OUT(req,"",1);
}
void registerGpuGap()
{
  static struct sysctl_oid inflightOid,syncOid,retryOid,entryOid,spansOid;
  entryOid.oid_parent=&sysctl__machdep_children;entryOid.oid_number=OID_AUTO;
  entryOid.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  entryOid.oid_name="piano_adreno_submit_entry";entryOid.oid_handler=sysctlSubmitEntry;entryOid.oid_fmt="A";
  entryOid.oid_descr="GPU Submit entry: records in band and out of line, the largest out-of-line record, refusals per site since boot";
  entryOid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&entryOid);
  spansOid.oid_parent=&sysctl__machdep_children;spansOid.oid_number=OID_AUTO;
  spansOid.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  spansOid.oid_name="piano_adreno_submit_spans";spansOid.oid_handler=sysctlSubmitSpans;spansOid.oid_fmt="A";
  spansOid.oid_descr="CPU time of the submit and retirement sections (prepare, hold, relock, release, release_relock, charge, "
                     "surface): calls/ns/items since boot";
  spansOid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&spansOid);
  retryOid.oid_parent=&sysctl__machdep_children;retryOid.oid_number=OID_AUTO;
  retryOid.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  retryOid.oid_name="piano_adreno_submit_retry";retryOid.oid_handler=sysctlSubmitRetry;retryOid.oid_fmt="A";
  retryOid.oid_descr="GPU submissions answered Busy or retry per reason since boot, and the transient charge, peak, budget, pressure";
  retryOid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&retryOid);
  syncOid.oid_parent=&sysctl__machdep_children;syncOid.oid_number=OID_AUTO;
  syncOid.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  syncOid.oid_name="piano_surface_sync";syncOid.oid_handler=sysctlSurfaceSync;syncOid.oid_fmt="A";
  syncOid.oid_descr="CPU locks of IOSurfaces that waited for the GPU jobs writing them, since boot";
  syncOid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&syncOid);
  inflightOid.oid_parent=&sysctl__machdep_children;inflightOid.oid_number=OID_AUTO;
  inflightOid.oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  inflightOid.oid_name="piano_gpu_ext_inflight";inflightOid.oid_handler=sysctlGpuExtInflight;inflightOid.oid_fmt="I";
  inflightOid.oid_descr="gpu-gap B: in-flight jobs per external range (0/1 today's admission, 2..6 the newest shared slots)";
  inflightOid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&inflightOid);
}

extern "C" volatile uint64_t native_adreno_cache_stats[5];
int sysctlGpuCacheBatch(struct sysctl_oid *oid,void *,int,struct sysctl_req *req)
{
  int value=NativeAdrenoMemory::physicalSpanMaintenanceEnabled();
  const int error=sysctl_handle_int(oid,&value,0,req);
  if(error || !req->newptr)return error;
  if(value!=0 && value!=1)return EINVAL;
  NativeAdrenoMemory::setPhysicalSpanMaintenance(value?NativeAdrenoMaintainPhysicalSpans:nullptr);
  return 0;
}
int sysctlGpuCacheStats(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  const uint64_t ticks=__atomic_load_n(&native_adreno_cache_stats[0],__ATOMIC_RELAXED);
  const uint64_t bytes=__atomic_load_n(&native_adreno_cache_stats[1],__ATOMIC_RELAXED);
  const uint64_t passes=__atomic_load_n(&native_adreno_cache_stats[3],__ATOMIC_RELAXED);
  uint64_t ns=0;
  absolutetime_to_nanoseconds(ticks,&ns);
  char text[128];
  const int length=snprintf(text,sizeof text,"ns %llu bytes %llu passes %llu\n",
                            (unsigned long long)ns,(unsigned long long)bytes,(unsigned long long)passes);
  return length>0 && size_t(length)<sizeof text?SYSCTL_OUT(req,text,size_t(length)+1):EIO;
}
void registerGpuCacheBatch()
{
  NativeAdrenoMemory::setPhysicalSpanMaintenance(NativeAdrenoMaintainPhysicalSpans);
  static struct sysctl_oid batch,stats;
  batch.oid_parent=&sysctl__machdep_children;batch.oid_number=OID_AUTO;
  batch.oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  batch.oid_name="piano_gpu_cache_batch";batch.oid_handler=sysctlGpuCacheBatch;batch.oid_fmt="I";
  batch.oid_descr="Batch GPU physical cache maintenance across BO spans (0/1)";
  batch.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&batch);
  stats.oid_parent=&sysctl__machdep_children;stats.oid_number=OID_AUTO;
  stats.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  stats.oid_name="piano_gpu_cache_stats";stats.oid_handler=sysctlGpuCacheStats;stats.oid_fmt="A";
  stats.oid_descr="Cumulative GPU CPU-cache maintenance time, bytes and passes";
  stats.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&stats);
}
// ---- the power policy: Low Power's ceiling (PianoGpuCeiling.h; machdep.piano_gpu_lpm_cap, _power_state) ------------------------
IOReturn ceilingSet(uintptr_t client, uintptr_t khz);
volatile uint32_t gLowCapMhz;        // the ceiling of kPowerLowCap: 0 off, 160..1100 (default 607)
volatile uint32_t gPowerState;       // PianoThermal's last report (pianogpu::kPowerGovernor / kPowerFloor / kPowerLowCap)
volatile uint32_t gPowerApplied = ~0u, gPowerStateInForce;
void powerPolicyApply(const char *why)
{
  const uint32_t state = pianogpu::powerStateEffective(__atomic_load_n(&gPowerState, __ATOMIC_ACQUIRE));
  const uint32_t cap = pianogpu::powerCapMhz(state, __atomic_load_n(&gLowCapMhz, __ATOMIC_ACQUIRE));
  if (ceilingSet(pianogpu::kCeilingLowPower, cap * 1000u) != kIOReturnSuccess) return;   // PianoThermal reports again within 10 s
  const uint32_t key = state << 28 | cap;
  if (__atomic_exchange_n(&gPowerApplied, key, __ATOMIC_ACQ_REL) != key)
    gpuLine("power policy: state %u (%s; from %s): Low Power ceiling %u MHz (0: none; every other ceiling still wins; "
            "machdep.piano_gpu_lpm_cap)", state, state == pianogpu::kPowerLowCap ? "low-power" : "the governor alone", why, cap);
  __atomic_store_n(&gPowerStateInForce, state, __ATOMIC_RELEASE);
}
int sysctlGpuKnobAuto(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (req->newptr && req->newlen != sizeof(int)) return EINVAL;
  int value;
  {
    pianoknobctl::Lock lock(gGpuKnobLock);
    value = int(gGpuKnobs.overrideCount());
  }
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value != 1) return EINVAL;
  pianoknobctl::Lock lock(gGpuKnobLock);
  gGpuKnobs.clearOverrides();
  publishGpuKnobs();
  applyGpuLiveKnobs();
  return 0;
}

int sysctlGpuKnobTable(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  char text[208];
  {
    pianoknobctl::Lock lock(gGpuKnobLock);
    gGpuKnobs.format(text, sizeof text, true);
  }
  const int status = SYSCTL_OUT(req, text, strlen(text) + 1);
  if (status || !req->newptr) return status;
  const int error = pianoknobctl::readTableWrite(req, text, sizeof text);
  if (error && error != EINVAL) return error;
  if (!error) {
    pianoknobctl::Lock lock(gGpuKnobLock);
    if (gGpuKnobs.replace(text)) {
      publishGpuKnobs();
      applyGpuLiveKnobs();
      return 0;
    }
  }
  gpuLine("knob table: malformed machdep.piano_gpu_knob_table write");
  return EINVAL;
}

void registerGpuKnobs()
{
  static struct sysctl_oid table, automatic;
  table.oid_parent = automatic.oid_parent = &sysctl__machdep_children;
  table.oid_number = automatic.oid_number = OID_AUTO;
  table.oid_version = automatic.oid_version = SYSCTL_OID_VERSION;
  constexpr unsigned rw = CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2;
  table.oid_kind = int(CTLTYPE_STRING | rw);
  table.oid_name = "piano_gpu_knob_table";
  table.oid_handler = sysctlGpuKnobTable;
  table.oid_fmt = "A";
  table.oid_descr = "GPU knob rows and power state; root writes space-separated name=values rows";
  automatic.oid_kind = int(CTLTYPE_INT | rw);
  automatic.oid_name = "piano_gpu_knob_auto";
  automatic.oid_handler = sysctlGpuKnobAuto;
  automatic.oid_fmt = "I";
  automatic.oid_descr = "GPU knob override count; root writes 1 to clear all";
  sysctl_register_oid(&table);
  sysctl_register_oid(&automatic);
}

// Called under the knob lock by the power-state report, after its pack cap.
bool selectGpuKnobs(perf::PowerState state)
{
  if (state == gGpuKnobs.state()) return false;
  const auto previous = gGpuKnobs.state();
  uint32_t before[pianogpu::knobCount];
  for (unsigned i = 0; i < pianogpu::knobCount; ++i) before[i] = gGpuKnobs.effective(i);
  gGpuKnobs.select(state);
  publishGpuKnobs();
  char changes[96] = {};
  size_t at = 0;
  for (unsigned i = 0; i < pianogpu::knobCount; ++i)
    if (before[i] != gGpuKnobs.effective(i))
      at += size_t(snprintf(changes + at, sizeof changes - at, " %s=%u", pianogpu::kGpuKnobs[i].name, gGpuKnobs.effective(i)));
  gpuLine("knob state %s -> %s:%s", perf::powerStateName(previous), perf::powerStateName(state),
          at ? changes : " no value changes");
  return true;
}

int sysctlGpuLowCap(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gLowCapMhz, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value < 0 || !pianogpu::lowCapValid(uintptr_t(value))) return EINVAL;
  pianoknobctl::Lock lock(gGpuKnobLock);
  __atomic_store_n(&gLowCapMhz, uint32_t(value), __ATOMIC_RELEASE);
  powerPolicyApply("sysctl");
  return 0;
}
int sysctlGpuPowerState(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;   // PianoThermal's report decides
  int value = int(__atomic_load_n(&gPowerStateInForce, __ATOMIC_ACQUIRE));
  return sysctl_handle_int(oidp, &value, 0, req);
}
void registerGpuPowerPolicy()
{
  static struct sysctl_oid cap, state;
  cap.oid_parent=state.oid_parent=&sysctl__machdep_children;cap.oid_number=state.oid_number=OID_AUTO;
  cap.oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  cap.oid_name="piano_gpu_lpm_cap";cap.oid_handler=sysctlGpuLowCap;cap.oid_fmt="I";
  cap.oid_descr="GPU ceiling (MHz) in Low Power; 0 off";
  cap.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&cap);
  state.oid_kind=int(CTLTYPE_INT|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  state.oid_name="piano_gpu_power_state";state.oid_handler=sysctlGpuPowerState;state.oid_fmt="I";
  state.oid_descr="GPU power policy state in force: 0 governor, 2 Low Power ceiling (read only)";
  state.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&state);
}
// ---- the idle votes at run time (A830Idle.h; machdep.piano_gpu_idle_votes, machdep.piano_gpu_idle_votes_state) ------------------
// idle-power (2026-11-29). Write (root): 0 off, 1 the host CX/MX votes to piano-gpu-idle-rails while the GPU is quiet, 2 the host DDR
// vote to the display's floor, 3 both; EINVAL above 3, EBUSY outside piano-gpu-idle=1 (mode 2 has them from the start). The DCVS
// thread acts at its next look (at most its status second later). The state line: what is held and for how long it was down.
int sysctlGpuIdleVotes(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  A830IdleVotesState state = {};
  adreno830_idle_votes_state(&state);
  int value = int(state.mask);
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value < 0 || uint32_t(value) > A830IdleVotesAll) return EINVAL;
  {
    pianoknobctl::Lock lock(gGpuKnobLock);
    if (adreno830_idle_votes_set(uint32_t(value))) return EBUSY;
    gGpuKnobs.setOverride(pianogpu::idleVotes, uint32_t(value));
    publishGpuKnobs();
  }
  gpuLine("idle: machdep.piano_gpu_idle_votes=%d (was %u): %s%s while the GPU is quiet %s", value, state.mask,
          value & 1 ? "host CX/MX to the idle level" : "", value == 3 ? ", " : "", value & 2 ? "host DDR to its idle base plus the display vote" :
          value ? "" : "host votes kept (as before)");
  return 0;
}
int sysctlGpuIdleVotesState(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  A830IdleVotesState s = {};
  adreno830_idle_votes_state(&s);
  PianoTemporary<char[640]> textStorage;
  if(!textStorage)return ENOMEM;
  auto &text=textStorage.get();
  // The followed GPU floor and CPU voter ownership precede the successful DDR reduction count.
  // Two calls, the first in a frame of its own: together they pass the kext's 384-byte frame limit.
  const int n = [&]() __attribute__((noinline)) { return snprintf(text, sizeof text, "mode=%u mask=%u applied=%u down=%u blocked=%u downs=%u ups=%u failures=%u down_ms=%llu "
                         "cx_vlvl=%#x mx_vlvl=%#x ddr_kbps=%u follow=%u follow_cpu_mhz=%u ddr_retry=%u reason=%s "
                         "gpu_level=%u need_ddr_level=%u need_rails_top=%u cpu_mhz=%u follow_votes=%u follow_failures=%u",
                         s.mode, s.mask, s.applied, s.down, s.blocked, s.downs, s.ups,
                         s.failures, (unsigned long long)s.downMs, s.cxVlvl, s.mxVlvl, s.ddrKbps, s.follow, s.followCpuMhz,
                         s.ddrRetry, followReasonName(s.followReason), s.followLevel, s.followDdrLevel, s.followRailsTop,
                         s.followCpuSeenMhz, s.followVotes, s.followFailures); }();
  const int head = n < 0 ? 0 : n >= int(sizeof text) ? int(sizeof text) - 1 : n;
  const int tail = snprintf(text + head, sizeof text - size_t(head),
                            " cpu_icc=%u ddr_drops=%u ddr_level=%u display_avg_kbps=%u display_peak_kbps=%u avg_kbps=%u gpu_avg_kbps=%u",
                            s.followCpuIcc, s.followDdrDrops, s.ddrLevel, s.displayAvgKbps, s.displayPeakKbps, s.avgKbps, s.gpuAvgKbps);
  const int all = head + (tail < 0 ? 0 : tail);
  return SYSCTL_OUT(req, text, size_t(all >= int(sizeof text) ? int(sizeof text) - 1 : all) + 1);
}
// gpu-votes-follow (2026-11-29, private GPU-VOTES-FOLLOW.md). Write (root): 0 off (the host votes as the idle votes leave them; what the
// follow lowered goes back to the top at the next look), 1 the host votes follow need; EINVAL above 1, EBUSY outside piano-gpu-idle=1.
int sysctlGpuVotesFollow(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  A830IdleVotesState state = {};
  adreno830_idle_votes_state(&state);
  int value = int(state.follow);
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value < 0 || value > 1) return EINVAL;
  if (adreno830_votes_follow_set(uint32_t(value))) return EBUSY;
  gpuLine("idle: machdep.piano_gpu_votes_follow=%d (was %u): %s", value, state.follow,
          value ? "host DDR and CX/MX follow the GPU level, the display floor and the CPU step" :
                  "host votes back to the boot's (the idle votes as set)");
  return 0;
}
// Write (root): 0 no CPU input, 1000..5000 MHz the CPU step's threshold (level 8; 800 MHz above it the top); EINVAL otherwise, EBUSY
// outside piano-gpu-idle=1.
int sysctlGpuVotesFollowCpu(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  A830IdleVotesState state = {};
  adreno830_idle_votes_state(&state);
  int value = int(state.followCpuMhz);
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value < 0 || !A830FollowCpuValid(uint32_t(value))) return EINVAL;
  if (adreno830_votes_follow_cpu_set(uint32_t(value))) return EBUSY;
  gpuLine("idle: machdep.piano_gpu_votes_follow_cpu=%d (was %u MHz)", value, state.followCpuMhz);
  return 0;
}
void registerGpuVotesFollow()
{
  static struct sysctl_oid oid[2];
  oid[0].oid_parent=&sysctl__machdep_children;oid[0].oid_number=OID_AUTO;
  oid[0].oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid[0].oid_name="piano_gpu_votes_follow";oid[0].oid_handler=sysctlGpuVotesFollow;oid[0].oid_fmt="I";
  oid[0].oid_descr="GPU host votes follow need (piano-gpu-idle=1): 1 DDR base = GPU bus-min / CPU step, plus the display vote, CX/MX NOM_L1 up to GX > NOM_L1; 0 off";
  oid[0].oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid[0]);
  oid[1].oid_parent=&sysctl__machdep_children;oid[1].oid_number=OID_AUTO;
  oid[1].oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid[1].oid_name="piano_gpu_votes_follow_cpu";oid[1].oid_handler=sysctlGpuVotesFollowCpu;oid[1].oid_fmt="I";
  oid[1].oid_descr="GPU host votes follow: CPU cluster MHz that lifts DDR to level 8 (+800 MHz: the top); 0 no CPU input";
  oid[1].oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid[1]);
}
void registerGpuIdleVotes()
{
  registerGpuVotesFollow();
  static struct sysctl_oid oid[2];
  oid[0].oid_parent=&sysctl__machdep_children;oid[0].oid_number=OID_AUTO;
  oid[0].oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid[0].oid_name="piano_gpu_idle_votes";oid[0].oid_handler=sysctlGpuIdleVotes;oid[0].oid_fmt="I";
  oid[0].oid_descr="GPU host votes while the GPU is quiet (piano-gpu-idle=1): bit 0 CX/MX to the idle level, bit 1 DDR to the idle base plus the display vote; 0 off";
  oid[0].oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid[0]);
  oid[1].oid_parent=&sysctl__machdep_children;oid[1].oid_number=OID_AUTO;
  oid[1].oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid[1].oid_name="piano_gpu_idle_votes_state";oid[1].oid_handler=sysctlGpuIdleVotesState;oid[1].oid_fmt="A";
  oid[1].oid_descr="GPU idle votes: mask, down now, counts, time down (ms), the host CX/MX vlvl and DDR kB/s held";
  oid[1].oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid[1]);
}
// ---- the slumber at run time (A830Idle.h; machdep.piano_gpu_idle_p1, machdep.piano_gpu_idle_p1_state) ---------------
// gpu-slumber (2026-11-29, private GPU-SLUMBER.md). Write (root): 0 off, 1 the full slumber after piano-gpu-idle-ms of quiet,
// 100..60000 after that many ms; EINVAL otherwise, EBUSY outside piano-gpu-idle=1, before the GPU's power state is bound, or on the
// strict R3b line. Reads back the quiet time in force (0 off). The state line: A830PowerState's counters since the boot.
int sysctlGpuIdleP1(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  A830IdleP1State state = {};
  adreno830_idle_p1_state(&state);
  int value = int(state.ms);
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value < 0) return EINVAL;
  const int rc = adreno830_idle_p1_set(uint32_t(value));
  if (rc == -1) return EINVAL;
  if (rc) return EBUSY;
  A830IdleP1State now = {};
  adreno830_idle_p1_state(&now);
  if (now.ms)
    gpuLine("idle: machdep.piano_gpu_idle_p1=%d (was %u ms): the full slumber after %u ms of quiet (GX and CX off); "
            "so far %u entries, %u wakes, %u failures%s", value, state.ms, now.ms, now.entries, now.wakes, now.failures,
            now.blocked ? "; BLOCKED for this boot by an earlier failure" : "");
  else
    gpuLine("idle: machdep.piano_gpu_idle_p1=0 (was %u ms): no slumber (P0, as before); a sleeping GPU wakes at its next submission",
            state.ms);
  return 0;
}
int sysctlGpuIdleP1State(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  A830IdleP1State s = {};
  adreno830_idle_p1_state(&s);
  PianoTemporary<char[512]> textStorage;
  if(!textStorage)return ENOMEM;
  auto &text=textStorage.get();
  const int n = snprintf(text, sizeof text, "mode=%u ms=%u phase=%u entries=%u aborts=%u failures=%u wakes=%u blocked=%u "
                         "last_wake_us=%u max_wake_us=%u last_entry_us=%u slept_ms=%llu gx_off=%u gx_on=%u "
                         "gated332=%llu gated336=%llu gated337=%llu gated112=%llu line_errors=%u", s.mode, s.ms, s.phase,
                         s.entries, s.aborts, s.failures, s.wakes, s.blocked, s.lastWakeUs, s.maxWakeUs, s.lastEntryUs,
                         (unsigned long long)s.sleptMs, s.gxOff, s.gxOn, (unsigned long long)s.gated[0],
                         (unsigned long long)s.gated[1], (unsigned long long)s.gated[2], (unsigned long long)s.gated[3], s.lineErrors);
  return SYSCTL_OUT(req, text, size_t(n < 0 ? 0 : n >= int(sizeof text) ? int(sizeof text) - 1 : n) + 1);
}
void registerGpuIdleP1()
{
  static struct sysctl_oid oid[2];
  oid[0].oid_parent=&sysctl__machdep_children;oid[0].oid_number=OID_AUTO;
  oid[0].oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid[0].oid_name="piano_gpu_idle_p1";oid[0].oid_handler=sysctlGpuIdleP1;oid[0].oid_fmt="I";
  oid[0].oid_descr="GPU slumber while quiet (piano-gpu-idle=1): 0 off, 1 after piano-gpu-idle-ms, 100..60000 ms";
  oid[0].oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid[0]);
  oid[1].oid_parent=&sysctl__machdep_children;oid[1].oid_number=OID_AUTO;
  oid[1].oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid[1].oid_name="piano_gpu_idle_p1_state";oid[1].oid_handler=sysctlGpuIdleP1State;oid[1].oid_fmt="A";
  oid[1].oid_descr="GPU slumber: the quiet time in force, phase, entries, aborts, failures, wakes, blocked, wake/entry us, slept ms, GX off/on after entry";
  oid[1].oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid[1]);
}
// ---- the boost floor (piano-gpu-boost, machdep.piano_gpu_boost) ----------------------------------------------------------------
volatile uint32_t gBoostEnabled;   // piano-gpu-boost=1 at start; machdep.piano_gpu_boost 0/1 at run time
uint32_t gBoostArg;                // piano-gpu-boost=1 on the command line (never changes)
IOReturn gpuBoost(uintptr_t arg, uintptr_t hold, uintptr_t cap)
{
  // Unsupported only without the boot argument (senders stop asking for the boot); switched off at run time: Offline, so the senders
  // keep asking and the next switch-on works at once (gpu-boost342a: the A/B's first "off" ended the senders for the rest of the boot).
  if (!gBoostArg) return kIOReturnUnsupported;
  if (!__atomic_load_n(&gBoostEnabled, __ATOMIC_ACQUIRE)) return kIOReturnOffline;
  if (!pianogpu::boostArgumentsFit(arg, hold, cap)) return kIOReturnBadArgument;
  const uint32_t mhzOrLevel = uint32_t(arg), holdMs = uint32_t(hold), capMhz = uint32_t(cap);
  // gpu/fullopp1: param4 a cap for the hold (PianoThermal's launch: Android's 967 MHz); 0 none
  if (capMhz ? adreno830_dcvs_boost_capped(mhzOrLevel, holdMs, capMhz) : adreno830_dcvs_boost(mhzOrLevel, holdMs)) return kIOReturnNotReady;
  if (!arg && !hold && !cap) return kIOReturnSuccess;  // No logging on the HID path.
  const uint32_t n = adreno830_dcvs_boost_requests();
  if (n <= 3 || n % 1000 == 0)
    gpuLine("boost #%u: %u%s for %u ms (piano-gpu-boost; every ceiling still wins)", n, mhzOrLevel, mhzOrLevel == 0 ? " (input)" :
            mhzOrLevel <= 16 ? " (GMU level)" : " MHz", holdMs);
  return kIOReturnSuccess;
}
int sysctlGpuBoost(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gBoostEnabled, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 0 && value != 1) return EINVAL;
  if (value && !gBoostArg) return EPERM;   // the boot argument decides whether senders exist at all
  __atomic_store_n(&gBoostEnabled, uint32_t(value), __ATOMIC_RELEASE);
  gpuLine("boost %s (machdep.piano_gpu_boost; %u requests so far)", value ? "on" : "off", adreno830_dcvs_boost_requests());
  return 0;
}
void registerGpuBoost()
{
  static struct sysctl_oid oid;
  oid.oid_parent=&sysctl__machdep_children;oid.oid_number=OID_AUTO;
  oid.oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid.oid_name="piano_gpu_boost";oid.oid_handler=sysctlGpuBoost;oid.oid_fmt="I";
  oid.oid_descr="GPU boost floor requests (piano-gpu-boost) taken: 1, refused: 0";
  oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid);
}
// machdep.piano_gpu_busy (read-only, gpu-boost342c): the frame-weighted counters an A/B diffs between its marks (A830DcvsStats);
// gpu-gap (20261130-ui-perf): its switches in force and the A/B counters since boot on a second line.
/* What the frame reports and the governor did since boot, a fourth line of machdep.piano_gpu_busy. */
__attribute__((noinline)) int sysctlGpuFramesLine(struct sysctl_req *req,char *line,size_t size)
{
  uint64_t f[7];
  if(adreno830_dcvs_frames(f))return 0;
  const int n=snprintf(line,size,"frames: timed %llu late %llu windows %llu votes %llu vote_failures %llu resumes %llu touch %llu\n",
                       (unsigned long long)f[0],(unsigned long long)f[1],(unsigned long long)f[2],(unsigned long long)f[3],
                       (unsigned long long)f[4],(unsigned long long)f[5],(unsigned long long)f[6]);
  if(n<=0)return EIO;
  return SYSCTL_OUT(req,line,size_t(n)<size?size_t(n):size-1);
}
/* How long each clock was voted since boot, a fifth line: "levels_ms 160:N,222:N,...". piano_gpu_state has the clock of one moment a second. */
__attribute__((noinline)) int sysctlGpuLevelsLine(struct sysctl_req *req,char *line,size_t size)
{
  uint64_t ms[Adreno830LevelMax];
  uint32_t mhz[Adreno830LevelMax];
  const int levels=adreno830_dcvs_levels(ms,mhz);
  for(int i=0;i<levels;++i) {
    const int n=snprintf(line,size,"%s%u:%llu%s",i?",":"levels_ms ",mhz[i],(unsigned long long)ms[i],i+1<levels?"":"\n");
    if(n<=0)return EIO;
    if(const int e=SYSCTL_OUT(req,line,size_t(n)<size?size_t(n):size-1))return e;
  }
  return 0;
}
int sysctlGpuBusy(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  if(req->newptr)return EPERM;
  uint64_t v[5];
  if(adreno830_dcvs_busy(v))return SYSCTL_OUT(req,"none\n",6);
  PianoTemporary<char[192]> lineStorage;
  if(!lineStorage)return ENOMEM;
  auto &line=lineStorage.get();
  const int n=snprintf(line,sizeof line,"busy_us %llu low_busy_us %llu submits %llu bursts %llu low_submits %llu\n",
                       (unsigned long long)(v[0]/1000),(unsigned long long)(v[1]/1000),(unsigned long long)v[2],(unsigned long long)v[3],
                       (unsigned long long)v[4]);
  if(n<=0)return EIO;
  const int error=SYSCTL_OUT(req,line,size_t(n)<sizeof line?size_t(n):sizeof line-1);
  if(error)return error;
  char gap[192];
  const int g=snprintf(gap,sizeof gap,
      "gap: ext_inflight %u; since boot event_wakes %llu slice_wakes %llu irq_missed %llu wait_max_us %llu jobs_peak %u\n",
      __atomic_load_n(&adreno830_ext_inflight,__ATOMIC_ACQUIRE),
      (unsigned long long)__atomic_load_n(&adreno830_gap_event_wakes,__ATOMIC_RELAXED),
      (unsigned long long)__atomic_load_n(&adreno830_gap_slice_wakes,__ATOMIC_RELAXED),
      (unsigned long long)__atomic_load_n(&adreno830_gap_irq_missed,__ATOMIC_RELAXED),
      (unsigned long long)__atomic_load_n(&adreno830_gap_wait_max_us,__ATOMIC_RELAXED),
      __atomic_load_n(&adreno830_gap_jobs_peak,__ATOMIC_RELAXED));
  if(g<=0)return EIO;
  {
    const int ge=SYSCTL_OUT(req,gap,size_t(g)<sizeof gap?size_t(g):sizeof gap-1);
    if(ge)return ge;
  }
  /* fix-waitfence-export-1216: the WaitFence round trip split from the GPU execution on a third line (native_adreno_wait_split,
   * counted by the publish shell since boot: Adreno830Status.h). Relaxed reads, no lock, nothing per call. The buffer above serves
   * again (its SYSCTL_OUT has returned), for this handler stays at the kext build's 384-byte frame cap. */
  const int wn=snprintf(line,sizeof line,
      "waitsplit: calls %llu fast_hits %llu sleep_sum_us %llu sleep_max_us %llu notice_sum_us %llu notice_max_us %llu\n",
      (unsigned long long)__atomic_load_n(&native_adreno_wait_split[0],__ATOMIC_RELAXED),
      (unsigned long long)__atomic_load_n(&native_adreno_wait_split[1],__ATOMIC_RELAXED),
      (unsigned long long)__atomic_load_n(&native_adreno_wait_split[2],__ATOMIC_RELAXED),
      (unsigned long long)__atomic_load_n(&native_adreno_wait_split[3],__ATOMIC_RELAXED),
      (unsigned long long)__atomic_load_n(&native_adreno_wait_split[4],__ATOMIC_RELAXED),
      (unsigned long long)__atomic_load_n(&native_adreno_wait_split[5],__ATOMIC_RELAXED));
  if(wn<=0)return EIO;
  {
    const int we=SYSCTL_OUT(req,line,size_t(wn)<sizeof line?size_t(wn):sizeof line-1);
    if(we)return we;
  }
  /* smooth-1220 round 4: every line but the last goes out without its NUL; with one, `sysctl -n` stopped at the first line and the
   * gap, waitsplit, frames and surface-fence lines were readable only with `sysctl -b` (the Step 81 runner read "busy:no-fields"). */
  /* The frames: line in its own function (the kext's 384-byte cap on a frame). */
  if(const int be=sysctlGpuFramesLine(req,line,sizeof line))return be;
  if(const int ve=sysctlGpuLevelsLine(req,line,sizeof line))return ve;
  const int ln=snprintf(line,sizeof line,"lease pages: known %llu compared %llu\n",
                        (unsigned long long)__atomic_load_n(&native_adreno_lease_pages[0],__ATOMIC_RELAXED),
                        (unsigned long long)__atomic_load_n(&native_adreno_lease_pages[1],__ATOMIC_RELAXED));
  if(ln<=0)return EIO;
  if(const int le=SYSCTL_OUT(req,line,size_t(ln)<sizeof line?size_t(ln):sizeof line-1))return le;
  static const NativeAdrenoSurfaceFenceStats none{};   // before the publish made the table
  const auto *table=__atomic_load_n(&native_adreno_surface_fence_table,__ATOMIC_ACQUIRE);
  const NativeAdrenoSurfaceFenceStats &sf=table?table->stats:none;
  PianoTemporary<char[256]> surfStorage;   // off the stack: the kext build caps frames at 384 bytes
  if(!surfStorage)return ENOMEM;
  auto &surf=surfStorage.get();
  const int sn=snprintf(surf,sizeof surf,
      "surface fence: records %llu unmanifested %llu queries %llu matched %llu raised %llu contended %llu evictions %llu recoveries %llu\n",
      (unsigned long long)__atomic_load_n(&sf.records,__ATOMIC_RELAXED),(unsigned long long)__atomic_load_n(&sf.unmanifested_records,__ATOMIC_RELAXED),
      (unsigned long long)__atomic_load_n(&sf.queries,__ATOMIC_RELAXED),(unsigned long long)__atomic_load_n(&sf.matched,__ATOMIC_RELAXED),
      (unsigned long long)__atomic_load_n(&sf.fallbacks,__ATOMIC_RELAXED),(unsigned long long)__atomic_load_n(&sf.contended,__ATOMIC_RELAXED),
      (unsigned long long)__atomic_load_n(&sf.evictions,__ATOMIC_RELAXED),(unsigned long long)__atomic_load_n(&sf.recoveries,__ATOMIC_RELAXED));
  if(sn<=0)return EIO;
  return SYSCTL_OUT(req,surf,size_t(sn)<sizeof surf?size_t(sn)+1:sizeof surf);
}
int sysctlGpuIfpc(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  if(req->newptr)return EPERM;
  // The counter and the line live in the temporary (both together are over the kext's 384-byte frame cap).
  struct Scratch {A830IfpcCounter counter;char line[A830IfpcLineBytes];};
  PianoTemporary<Scratch> storage;
  if(!storage)return ENOMEM;
  auto &scratch=storage.get();
  scratch.counter={};
  const int status=adreno830_ifpc_counter(&scratch.counter);
  auto &line=scratch.line;
  const int n=A830IfpcLine(line,sizeof line,status,scratch.counter);   // fields: adreno830/A830IfpcStats.h
  if(n<=0)return EIO;
  return SYSCTL_OUT(req,line,size_t(n)<sizeof line?size_t(n)+1:sizeof line);
}
// machdep.piano_gpu_frames (read-only): the pictures each process makes for the render server, how many it reads, and whose jobs the GPU
// works on, since boot (adreno830/NativeAdrenoFrameLedger.h). A copy is printed; no lock, nothing is reset.
int sysctlGpuFrames(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  if(req->newptr)return EPERM;
  struct Scratch {NativeAdrenoFrameLedger ledger;char line[NativeAdrenoFrameLineBytes];};
  auto *const scratch=static_cast<Scratch *>(IOMallocData(sizeof(Scratch)));   // plain numbers, about 27 KB
  if(!scratch)return ENOMEM;
  const auto us=[](uint64_t ticks) {uint64_t ns=0;absolutetime_to_nanoseconds(ticks,&ns);return ns/1000;};
  const A830Fence *const fence=A830Fence::instance();
  const uint64_t now=mach_absolute_time();
  const int error=!native_adreno_frame_ledger.snapshot(scratch->ledger)?EBUSY:scratch->ledger.print(scratch->line,us(now),fence?fence->lastSubmitted():0,
      fence?fence->queueSeen():0,us,[req](const char *text,size_t length) {return int(SYSCTL_OUT(req,text,length));});
  IOFreeData(scratch,sizeof(Scratch));
  return error<0?EIO:error?error:SYSCTL_OUT(req,"",1);
}
void registerGpuFrames()
{
  static struct sysctl_oid oid;
  oid.oid_parent=&sysctl__machdep_children;oid.oid_number=OID_AUTO;
  oid.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid.oid_name="piano_gpu_frames";oid.oid_handler=sysctlGpuFrames;oid.oid_fmt="A";
  oid.oid_descr="Pictures made for the render server, read, replaced and read again, and GPU time, per process since boot";
  oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid);
}
void registerGpuBusy()
{
  static struct sysctl_oid oid;
  oid.oid_parent=&sysctl__machdep_children;oid.oid_number=OID_AUTO;
  oid.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid.oid_name="piano_gpu_busy";oid.oid_handler=sysctlGpuBusy;oid.oid_fmt="A";
  oid.oid_descr="GPU busy time (all, at the lowest level), submissions, bursts, burst submissions at the lowest level";
  oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid);
  static struct sysctl_oid ifpc;
  ifpc.oid_parent=&sysctl__machdep_children;ifpc.oid_number=OID_AUTO;
  ifpc.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  ifpc.oid_name="piano_gpu_ifpc";ifpc.oid_handler=sysctlGpuIfpc;ifpc.oid_fmt="A";
  ifpc.oid_descr="IFPC entries per GMU boot, sampled GX-off time lower bound, doorbell wakes and cached HWCG; read never wakes GX";
  ifpc.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&ifpc);
}
// UniXNU-piano (2026-12-13, REA-a830-submit-timing-1213): machdep.piano_gpu_cp_timing. What the ~25 ms a render-server submission
// is "busy" (machdep.piano_gpu_busy) is made of, from three CP_ALWAYS_ON_COUNTER stamps the CP writes inside each framed
// submission's own framing (A830CpTiming.h; 16 words and no wait per submission, on by default): submit-to-start (the host's
// stamp before the WPTR write to the CP reaching the submission), cp-exec (its user words issued), fence-drain (to the
// full-surface writeback complete) and signal (to the interrupt noticing the fence), each mean/p50/p95/max in microseconds over
// the last 256 framed submissions; slow and jumps tell whether the counter ran on with mach time (0 and 0: it did). A write
// (root, any value) starts the window and the counters over. Read: "none" before the GPU's fence started.
int sysctlGpuCpTiming(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  if(req->newptr && req->newlen) {
    if(const int refused=pianogpu::cpTimingWriteError(kauth_cred_issuser(kauth_cred_get())))return refused;
    adreno830_cp_timing_reset();
    gpuLine("cp timing: the window and the counters start over (machdep.piano_gpu_cp_timing)");
    return 0;
  }
  PianoTemporary<char[1024]> lineStorage;
  if(!lineStorage)return ENOMEM;
  auto &line=lineStorage.get();
  const size_t n=adreno830_cp_timing_line(line,sizeof line);
  if(!n)return SYSCTL_OUT(req,"none\n",6);
  return SYSCTL_OUT(req,line,n+1);
}
void registerGpuCpTiming()
{
  static struct sysctl_oid oid;
  oid.oid_parent=&sysctl__machdep_children;oid.oid_number=OID_AUTO;
  oid.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid.oid_name="piano_gpu_cp_timing";oid.oid_handler=sysctlGpuCpTiming;oid.oid_fmt="A";
  oid.oid_descr="GPU CP-side timing per framed submission: submit-to-start, cp-exec, fence-drain, signal (mean/p50/p95/max us, last 256); a write resets";
  oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid);
}
// machdep.piano_trace_gpu{,_on}: the GPU's ring of the frame timeline (PianoFrameTrace.h), off by default; tooling/benchmarks/piano-bench reads
// it with the display's. The points are A830FrameTrace.h's.
extern "C" {PianoTraceRing piano_trace_gpu = {0, 32768, 0, nullptr};}
int sysctlTraceGpuOn(struct sysctl_oid *oid,void *,int,struct sysctl_req *req) {return pianoTraceControl(&piano_trace_gpu,oid,req);}
int sysctlTraceGpu(struct sysctl_oid *,void *,int,struct sysctl_req *req) {return pianoTraceRead(&piano_trace_gpu,req);}
void registerGpuTrace()
{
  static struct sysctl_oid oids[2];
  pianoTraceRegister(oids,"piano_trace_gpu_on","piano_trace_gpu",sysctlTraceGpuOn,sysctlTraceGpu);
}
// machdep.piano_gpu_perfctr (diag-gpu-perfctr-1224): the client performance counters the kernel programs for Metal connections
// (NativeAdrenoMethodPerfCounters, A830Perfctr): counting counters per group, connections, references, and the CP side's select
// writes, re-applications after a CP start, power-up list updates and refused CP semaphores / list locks. Read only.
extern "C" size_t adreno830_perfctr_line(char *out,size_t bytes);
int sysctlGpuPerfctr(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  PianoTemporary<char[384]> lineStorage;
  if(!lineStorage)return ENOMEM;
  auto &line=lineStorage.get();
  const size_t n=adreno830_perfctr_line(line,sizeof line);
  if(!n)return SYSCTL_OUT(req,"none\n",6);
  return SYSCTL_OUT(req,line,n+1);
}
void registerGpuPerfctr()
{
  static struct sysctl_oid oid;
  oid.oid_parent=&sysctl__machdep_children;oid.oid_number=OID_AUTO;
  oid.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid.oid_name="piano_gpu_perfctr";oid.oid_handler=sysctlGpuPerfctr;oid.oid_fmt="A";
  oid.oid_descr="GPU performance counters programmed for clients: groups, connections, references, select writes, re-applications";
  oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid);
}
// machdep.piano_gpu_compute_hold (W-396, read-only): the GPU compute hold's leases (adreno830/A830ComputeHold.h, the connections'
// NativeAdrenoMethodComputeHold): the connections holding now, the highest floor asked for and its clock, the time until the last
// lease ends, whether a lease applies (not while the system sleeps) and whether the OOB_GPU reference that keeps GX up is held; since
// boot the leases taken or renewed, given back and refused, the slumbers a lease ended, the references taken and those the GMU
// refused. A copy of atomics: no register is read, no lock taken, the GPU is not woken.
int sysctlGpuComputeHold(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  if(req->newptr)return EPERM;
  // The state and the line live in the temporary (both together are close to the kext's 384-byte frame cap).
  struct Scratch {A830ComputeHoldState state;char line[A830ComputeHoldLineBytes];};
  PianoTemporary<Scratch> storage;
  if(!storage)return ENOMEM;
  auto &scratch=storage.get();
  const int status=adreno830_compute_hold_state(&scratch.state);
  auto &line=scratch.line;
  const int n=A830ComputeHoldLine(line,sizeof line,status,scratch.state);   // fields: adreno830/A830ComputeHold.h
  if(n<=0)return EIO;
  return SYSCTL_OUT(req,line,size_t(n)<sizeof line?size_t(n)+1:sizeof line);
}
void registerGpuComputeHold()
{
  static struct sysctl_oid oid;
  oid.oid_parent=&sysctl__machdep_children;oid.oid_number=OID_AUTO;
  oid.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid.oid_name="piano_gpu_compute_hold";oid.oid_handler=sysctlGpuComputeHold;oid.oid_fmt="A";
  oid.oid_descr="GPU compute hold: connections holding, floor, time left, in force, OOB_GPU held; leases, releases, refusals, wakes";
  oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid);
}
// machdep.piano_gpu_memory_limit_mib (W-393; anyone reads, root writes): the limit of the memory the connections' buffers and imports
// may hold wired together (NativeAdrenoGpuBudget.h; "memory-limit-MiB" of machdep.piano_gpu_places). The default follows from the memory.
// A write takes whole MiB from 4096 up to 2 GiB below the memory and answers EINVAL outside that; it lasts until the next boot. The
// render server's reserve stays inside the limit. A limit below what is held takes nothing back: the next charges are refused.
int sysctlGpuMemoryLimit(struct sysctl_oid *oidp,void *,int,struct sysctl_req *req)
{
  NativeAdrenoMemoryLimit limit;
  native_adreno_memory_limit(&limit);
  int value=int(limit.now_mib);
  const int err=sysctl_handle_int(oidp,&value,0,req);
  if(err || !req->newptr)return err;
  if(!limit.now_mib)return ENXIO;   // before the GPU service is published
  if(value<int(limit.least_mib) || value>int(limit.most_mib) || !native_adreno_set_memory_limit(uint32_t(value)))return EINVAL;
  gpuLine("memory limit %d MiB, was %u (machdep.piano_gpu_memory_limit_mib; %u MiB held, %u to %u allowed)",value,limit.now_mib,
          limit.used_mib,limit.least_mib,limit.most_mib);
  return 0;
}
void registerGpuMemoryLimit()
{
  static struct sysctl_oid oid;
  oid.oid_parent=&sysctl__machdep_children;oid.oid_number=OID_AUTO;
  oid.oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid.oid_name="piano_gpu_memory_limit_mib";oid.oid_handler=sysctlGpuMemoryLimit;oid.oid_fmt="I";
  oid.oid_descr="Limit of the memory GPU clients hold wired, in MiB (root writes 4096 up to 2 GiB below the memory)";
  oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid);
}
void registerGpuPlaces()
{
  static struct sysctl_oid oid;
  oid.oid_parent=&sysctl__machdep_children;oid.oid_number=OID_AUTO;
  oid.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid.oid_name="piano_gpu_places";oid.oid_handler=sysctlGpuPlaces;oid.oid_fmt="A";
  oid.oid_descr="GPU connections: live, orphans, peak, refused, and the limit of the GPU address space";
  oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid);
}
void registerGpuRefusals()
{
  static struct sysctl_oid oid;
  oid.oid_parent=&sysctl__machdep_children;oid.oid_number=OID_AUTO;
  oid.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid.oid_name="piano_gpu_refusals";oid.oid_handler=sysctlGpuRefusals;oid.oid_fmt="A";
  oid.oid_descr="First GPU capacity refusals and per-connection residency high water";
  oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid);
}
// ---- test-only GPU fault injection (piano-gpu-fault-test=1, machdep.piano_gpu_fault_test; gpu-daily3, from gpu/daily3c 6b890883) ------
// Inert without the boot argument: the sysctl is then not registered. Root writes 1 (a software-watchdog hang, the class of the
// gpu-daily1 iconservicesagent hang) or 2 (a CP hang) and the fault is reported to A830Recovery exactly as the fence watchdog or the
// hang interrupt would report it; the recovery that follows is the real one (on the daily line: the daily recovery, no strict). Nothing
// stops the GPU: whoever's job happens to be in flight is the "culprit" (machdep.piano_gpu_fault_hold below gives a real one). At most one per 70 s, so the recovery's "third in
// 60 s is final" rule stays out of reach. Read: injections so far.
uint32_t gFaultTests;
uint64_t gFaultTestLastNs;
int sysctlGpuFaultTest(struct sysctl_oid *oidp,void *,int,struct sysctl_req *req)
{
  int value=int(__atomic_load_n(&gFaultTests,__ATOMIC_ACQUIRE));
  const int err=sysctl_handle_int(oidp,&value,0,req);
  if(err || !req->newptr)return err;
  if(value!=1 && value!=2)return EINVAL;
  uint64_t now=0;
  absolutetime_to_nanoseconds(mach_absolute_time(),&now);
  const uint64_t last=__atomic_load_n(&gFaultTestLastNs,__ATOMIC_ACQUIRE);
  if(last && now-last<70ull*1000000000ull)return EBUSY;
  __atomic_store_n(&gFaultTestLastNs,now,__ATOMIC_RELEASE);
  const uint32_t n=__atomic_add_fetch(&gFaultTests,1u,__ATOMIC_ACQ_REL);
  gpuLine("fault test #%u: %s reported to the recovery (machdep.piano_gpu_fault_test, piano-gpu-fault-test=1)",n,
          value==1?"a watchdog hang":"a CP hang");
  adreno830_recovery_report(value==1?uint8_t(A830FaultWatchdog):uint8_t(A830FaultHang),0x7E57000000000000ull|n);
  return 0;
}
void registerGpuFaultTest()
{
  static struct sysctl_oid oid;
  oid.oid_parent=&sysctl__machdep_children;oid.oid_number=OID_AUTO;
  oid.oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid.oid_name="piano_gpu_fault_test";oid.oid_handler=sysctlGpuFaultTest;oid.oid_fmt="I";
  oid.oid_descr="Test only (piano-gpu-fault-test=1): 1 reports a watchdog hang, 2 a CP hang to the GPU recovery; at most one per 70 s";
  oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid);
}
// ---- test-only real GPU hang with a known culprit (piano-gpu-fault-test=1, machdep.piano_gpu_fault_hold; gpu-recover2) --------------
// Root writes a pid: the next submission of that process's GPU connections starts with a wait nothing ever satisfies
// (NativeAdrenoSubmit::armHold), so the CP stops inside that process's job and every later job (WindowServer's frames included) queues
// behind it, in flight. The recovery's watchdog finds the CP standing still, and only that queue's jobs are given up: at the first
// recovery nobody is blamed, for no shader was busy, and at the second the job is. At most one per 35 s, so that the process is not barred
// (NativeAdrenoHangLimit). ESRCH: no live GPU connection of that pid. Read: holds armed so far.
uint32_t gFaultHolds;
uint64_t gFaultHoldLastNs;
int sysctlGpuFaultHold(struct sysctl_oid *oidp,void *,int,struct sysctl_req *req)
{
  int value=int(__atomic_load_n(&gFaultHolds,__ATOMIC_ACQUIRE));
  const int err=sysctl_handle_int(oidp,&value,0,req);
  if(err || !req->newptr)return err;
  if(value<=1)return EINVAL;
  uint64_t now=0;
  absolutetime_to_nanoseconds(mach_absolute_time(),&now);
  const uint64_t last=__atomic_load_n(&gFaultHoldLastNs,__ATOMIC_ACQUIRE);
  if(last && now-last<35ull*1000000000ull)return EBUSY;
  char name[20]={};
  const unsigned connections=native_adreno_fault_hold(value,name);
  if(!connections)return ESRCH;
  __atomic_store_n(&gFaultHoldLastNs,now,__ATOMIC_RELEASE);
  const uint32_t n=__atomic_add_fetch(&gFaultHolds,1u,__ATOMIC_ACQ_REL);
  gpuLine("fault hold #%u: pid %d %s (%u connection%s): its next submission stops the CP (a real hang, culprit known)",n,
          value,name,connections,connections==1?"":"s");
  return 0;
}
void registerGpuFaultHold()
{
  static struct sysctl_oid oid;
  oid.oid_parent=&sysctl__machdep_children;oid.oid_number=OID_AUTO;
  oid.oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid.oid_name="piano_gpu_fault_hold";oid.oid_handler=sysctlGpuFaultHold;oid.oid_fmt="I";
  oid.oid_descr="Test only (piano-gpu-fault-test=1): a pid whose next GPU submission stops the CP (a real hang); at most one per 35 s";
  oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid);
}
// ---- the recovery's counters and its last event --------------------------------------------------------------------------------------
int sysctlGpuRecovery(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  if(req->newptr)return EPERM;
  A830RecoveryStats s{};
  if(!adreno830_recovery_stats(&s))return SYSCTL_OUT(req,"none\n",6);
  PianoTemporary<char[pianogpu::kRecoverySnapshotBytes]> lineStorage;
  if(!lineStorage)return ENOMEM;
  auto &line=lineStorage.get();
  const size_t bytes=pianogpu::recoverySnapshot(line,s,__atomic_load_n(&gFaultHolds,__ATOMIC_ACQUIRE));
  if(!bytes)return EIO;
  PianoTemporary<char[224]> eventStorage;
  if(!eventStorage)return ENOMEM;
  auto &event=eventStorage.get();
  native_adreno_recovery_event(event,sizeof event);
  if(!event[0])return SYSCTL_OUT(req,line,bytes);
  int err=SYSCTL_OUT(req,line,bytes-1); // omit the intermediate NUL
  return err?err:SYSCTL_OUT(req,event,strlen(event)+1);
}
void registerGpuRecovery()
{
  static struct sysctl_oid stats;
  stats.oid_parent=&sysctl__machdep_children;stats.oid_number=OID_AUTO;
  stats.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  stats.oid_name="piano_gpu_recovery";stats.oid_handler=sysctlGpuRecovery;stats.oid_fmt="A";
  stats.oid_descr="GPU recovery counters: recoveries, jobs replayed and failed, last and longest gate-to-open time (us)";
  stats.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&stats);
}
// ---- GPU-PAGED P0b (adreno830/NativeAdrenoPoolBypass.h; private analysis DESIGN.md section 4 and its gate) -------------------------
// machdep.piano_gpu_paged (read-only): the P0b figures, one row per line (NativeAdrenoBackingLine): BoAllocs by path with bytes,
// failures and a latency histogram, the wiring and physical lookups of allocateBacking, GPU map time by backing, TLB invalidations,
// the per-submission maintenance walk. Cumulative since boot: an A/B diffs two reads.
int sysctlGpuPaged(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  if(req->newptr)return EPERM;
  for(unsigned row=0;;++row) {
    char line[NativeAdrenoP0bLineBytes];
    const int count=NativeAdrenoBackingLine(row,line,sizeof(line)-1);
    if(count<=0)break;
    const size_t bytes=size_t(count)<sizeof(line)-1?size_t(count):sizeof(line)-2;
    line[bytes]='\n';
    const int error=SYSCTL_OUT(req,line,bytes+1);
    if(error)return error;
  }
  const auto &pa=pianoram::refusals();
  char line[96];
  const int length=snprintf(line,sizeof line,"pa-refusals managed=%llu unmanaged=%llu\n",
      (unsigned long long)__atomic_load_n(&pa.managed,__ATOMIC_RELAXED),
      (unsigned long long)__atomic_load_n(&pa.unmanaged,__ATOMIC_RELAXED));
  const int error=SYSCTL_OUT(req,line,size_t(length));
  if(error)return error;
  return SYSCTL_OUT(req,"",1);
}
// The on-demand GPU page tables and their audit.
int sysctlGpuPt(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  if(req->newptr)return EPERM;
  PianoTemporary<NativeAdrenoVmPagedStats> sStorage;
  if(!sStorage)return ENOMEM;
  auto &s=sStorage.get();
  if(NativeAdrenoVm *vm=NativeAdrenoGpuContextVm())vm->pagedStats(&s);
  for(unsigned row=0;row<6;++row) {   // perf lane B2b adds row 4; W-324 adds row 5 (2 MiB blocks, 64 KiB contiguous groups)
    PianoTemporary<char[200]> lineStorage;
    if(!lineStorage)return ENOMEM;
    auto &line=lineStorage.get();
    const int count=NativeAdrenoPagedLine(row,s,line,sizeof(line)-1);
    if(count<=0)break;
    const size_t bytes=size_t(count)<sizeof(line)-1?size_t(count):sizeof(line)-2;
    line[bytes]='\n';
    const int error=SYSCTL_OUT(req,line,bytes+1);
    if(error)return error;
    if(row==4) {   // review P1: the bound on the chunked backing, which NativeAdrenoPagedLine.h does not carry
      PianoTemporary<char[200]> boundStorage;
      if(!boundStorage)return ENOMEM;
      auto &bound=boundStorage.get();
      typedef unsigned long long u64;
      const int bound_count=snprintf(bound,sizeof(bound),"pt4: over budget %llu live %llu",
        u64(s.chunk_over_budget),u64(s.chunk_live));
      if(bound_count<=0)break;
      const size_t bound_bytes=size_t(bound_count)<sizeof(bound)-1?size_t(bound_count):sizeof(bound)-2;
      bound[bound_bytes]='\n';
      const int bound_error=SYSCTL_OUT(req,bound,bound_bytes+1);
      if(bound_error)return bound_error;
    }
  }
  return SYSCTL_OUT(req,"",1);
}
int sysctlGpuPtAudit(struct sysctl_oid *oidp,void *,int,struct sysctl_req *req)
{
  int value=0;
  const int err=sysctl_handle_int(oidp,&value,0,req);
  if(err || !req->newptr)return err;
  if(value!=1)return EINVAL;
  NativeAdrenoVm *vm=NativeAdrenoGpuContextVm();
  if(!vm || !vm->paged())return ENODEV;
  ArmSmmu4KPagedAuditResult r{};
  const IOReturn status=vm->auditTables(&r);
  gpuLine("pt audit (machdep.piano_gpu_pt_audit): %s: why %u at %#llx, %llu tables, %llu leaves, %llu descriptors read",
          status==kIOReturnSuccess?"ok":"FAILED",unsigned(r.why),(unsigned long long)r.iova,(unsigned long long)r.tables,
          (unsigned long long)r.leaves,(unsigned long long)r.descriptor_reads);
  return status==kIOReturnSuccess?0:EIO;
}
// GPU-PAGED P1b: machdep.piano_gpu_wire_workers (root, 0..7; piano-gpu-wire-workers at start): kernel threads that wire the parts of a
// user BO of >= 1 MiB at the same time as the BoAlloc thread (0: one named entry wired by that thread, as before); machdep.piano_gpu_wire
// (read-only): BOs split, their parts, BOs wired whole for want of workers, failed splits, threads started, parts the workers wired.
int sysctlGpuWireWorkers(struct sysctl_oid *oidp,void *,int,struct sysctl_req *req)
{
  int value=int(__atomic_load_n(&native_adreno_wire_workers,__ATOMIC_ACQUIRE));
  const int err=sysctl_handle_int(oidp,&value,0,req);
  if(err || !req->newptr)return err;
  if(value<0 || value>int(NativeAdrenoWireMaxWorkers))return EINVAL;
  __atomic_store_n(&native_adreno_wire_workers,uint32_t(value),__ATOMIC_RELEASE);
  gpuLine("wire workers %d (machdep.piano_gpu_wire_workers, GPU-PAGED P1b): user BOs of >= 1 MiB %s",value,
          value?"are wired as parts at the same time":"are wired whole by the BoAlloc thread");
  return 0;
}
// GPU-PAGED P1d: machdep.piano_gpu_wire_priority (root; piano-gpu-wire-priority at start, default 47): the priority the workers wire
// at (0 or 81: kernel_thread_start's BASEPRI_KERNEL, gpu-p1b/p1c's, above WindowServer's compositing threads); applied before a worker's
// next part.
int sysctlGpuWirePriority(struct sysctl_oid *oidp,void *,int,struct sysctl_req *req)
{
  int value=int(__atomic_load_n(&native_adreno_wire_priority,__ATOMIC_ACQUIRE));
  const int err=sysctl_handle_int(oidp,&value,0,req);
  if(err || !req->newptr)return err;
  if(value<0 || value>int(NativeAdrenoWirePriorityKernel))return EINVAL;
  __atomic_store_n(&native_adreno_wire_priority,uint32_t(value),__ATOMIC_RELEASE);
  gpuLine("wire priority %d (machdep.piano_gpu_wire_priority, GPU-PAGED P1d)",value?value:int(NativeAdrenoWirePriorityKernel));
  return 0;
}
int sysctlGpuWire(struct sysctl_oid *,void *,int,struct sysctl_req *req)
{
  if(req->newptr)return EPERM;
  char line[200];
  unsigned long long stats[6];
  for(unsigned i=0;i<6;++i)stats[i]=__atomic_load_n(&native_adreno_wire_stats[i],__ATOMIC_RELAXED);
  const int n=snprintf(line,sizeof line,"wire workers=%u split=%llu parts=%llu whole=%llu failed=%llu threads=%llu worker-parts=%llu priority=%u\n",
                       unsigned(__atomic_load_n(&native_adreno_wire_workers,__ATOMIC_ACQUIRE)),stats[0],stats[1],stats[2],stats[3],stats[4],stats[5],
                       unsigned(__atomic_load_n(&native_adreno_wire_priority,__ATOMIC_ACQUIRE)));
  const size_t bytes=pianogpu::snapshotLength(n,sizeof line,true);
  return bytes?SYSCTL_OUT(req,line,bytes):EIO;
}
void registerGpuPt()
{
  static struct sysctl_oid pt,audit,workers,wire,wirePriority;
  wirePriority.oid_parent=&sysctl__machdep_children;wirePriority.oid_number=OID_AUTO;
  wirePriority.oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  wirePriority.oid_name="piano_gpu_wire_priority";wirePriority.oid_handler=sysctlGpuWirePriority;wirePriority.oid_fmt="I";
  wirePriority.oid_descr="GPU-PAGED P1d: the priority the wiring workers run at (0/81: the kernel's, above the compositor; default 47)";
  wirePriority.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&wirePriority);
  workers.oid_parent=&sysctl__machdep_children;workers.oid_number=OID_AUTO;
  workers.oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  workers.oid_name="piano_gpu_wire_workers";workers.oid_handler=sysctlGpuWireWorkers;workers.oid_fmt="I";
  workers.oid_descr="GPU-PAGED P1b: kernel threads wiring the parts of a large user BO at the same time (0: serial, as before)";
  workers.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&workers);
  wire.oid_parent=&sysctl__machdep_children;wire.oid_number=OID_AUTO;
  wire.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  wire.oid_name="piano_gpu_wire";wire.oid_handler=sysctlGpuWire;wire.oid_fmt="A";
  wire.oid_descr="GPU-PAGED P1b: user BOs split into parts, parts, BOs wired whole, failures, worker threads, parts the workers wired";
  wire.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&wire);
  pt.oid_parent=&sysctl__machdep_children;pt.oid_number=OID_AUTO;
  pt.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  pt.oid_name="piano_gpu_pt";pt.oid_handler=sysctlGpuPt;pt.oid_fmt="A";
  pt.oid_descr="GPU-PAGED P1: the GPU VM's mode and, paged, its on-demand page tables, records, trims and refusals";
  pt.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&pt);
  audit.oid_parent=&sysctl__machdep_children;audit.oid_number=OID_AUTO;
  audit.oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  audit.oid_name="piano_gpu_pt_audit";audit.oid_handler=sysctlGpuPtAudit;audit.oid_fmt="I";
  audit.oid_descr="GPU-PAGED P1: write 1 to audit the paged GPU page tables against the mappings now (EIO on a finding)";
  audit.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&audit);
}
void registerGpuPaged()
{
  static struct sysctl_oid paged;
  paged.oid_parent=&sysctl__machdep_children;paged.oid_number=OID_AUTO;
  paged.oid_kind=int(CTLTYPE_STRING|CTLFLAG_RD|CTLFLAG_LOCKED|CTLFLAG_OID2);
  paged.oid_name="piano_gpu_paged";paged.oid_handler=sysctlGpuPaged;paged.oid_fmt="A";
  paged.oid_descr="GPU-PAGED P0b figures: BoAlloc by path, wiring, physical lookups, map time by backing, TLB invalidations, submissions";
  paged.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&paged);
}
} // namespace

// ---- the GPU's ceiling slots (PianoGpuCeiling.h) ---------------------------------------------------------------------------------
extern "C" void adreno830_note_ceiling_holder(uint32_t client);
extern "C" uint32_t adreno830_skin_profile();
extern "C" void adreno830_set_skin_profile(uint32_t mode);
extern "C" void adreno830_set_skin_table(uint32_t table);
extern "C" uint32_t adreno830_skin_table(void);
extern "C" uint32_t adreno830_skin_table_in_force(void);
extern "C" uint32_t adreno830_soft_floor_level(void);
extern "C" void adreno830_set_soft_floor_level(uint32_t level);
extern "C" size_t adreno830_gpu_state(char *out, size_t size);
extern "C" size_t adreno830_gpu_limits(char *out, size_t size);
namespace {
IOLock *gCeilingLock;
pianogpu::CeilingSlots gCeiling;
uint32_t gCeilingChanges;

IOReturn ceilingSet(uintptr_t client, uintptr_t khz)
{
  if (!gCeilingLock) return kIOReturnNotReady;
  IOLockLock(gCeilingLock);
  bool changed = false;
  if (client == pianogpu::kCeilingPack) gCeiling.setPack(uint32_t(khz), &changed);
  else if (!gCeiling.set(client, khz, &changed)) {
    IOLockUnlock(gCeilingLock);
    return kIOReturnBadArgument;
  }
  const pianogpu::CeilingSlots now = gCeiling;
  if (changed) adreno830_dcvs_set_ceiling(now.effective);
  adreno830_note_ceiling_holder(now.holder());   // gpu/throttle1: the LV line's and machdep.piano_gpu_state's "lpm" / "thermal"
  const uint32_t n = changed ? ++gCeilingChanges : 0;
  IOLockUnlock(gCeilingLock);
  if (changed && A830IdleLogged(n)) {
    if (now.effective)
      gpuLine("ceiling %u MHz (%s's; slots thermal %u, power profile %u, %u, %u MHz; the lowest wins; #%u)", now.effective / 1000,
              pianogpu::ceilingClientName(now.holder()), now.khz[0] / 1000, now.khz[1] / 1000, now.khz[2] / 1000, now.khz[3] / 1000, n);
    else
      gpuLine("ceiling cleared (no slot holds one; #%u)", n);
  }
  return kIOReturnSuccess;
}
}  // namespace

// ---- gpu/fullopp1: the sweep's ceiling (test only, piano-gpu-fullopp=1) ---------------------------------------------------------------
// machdep.piano_gpu_sweep_ceiling (root): MHz in ceiling slot 2 (the lowest slot still wins, so Low Power Mode and the thermal trip keep
// theirs), 0 clears it. The per-OPP holds of spec gpu-fullopp1 set it to each level under the bench (the governor climbs to it).
namespace {
uint32_t gSweepMhz;
int sysctlGpuSweepCeiling(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gSweepMhz, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value < 0 || (value && (value < 160 || value > 1100))) return EINVAL;
  if (ceilingSet(2, uint32_t(value) * 1000u) != kIOReturnSuccess) return EIO;
  __atomic_store_n(&gSweepMhz, uint32_t(value), __ATOMIC_RELEASE);
  gpuLine("sweep ceiling %d MHz (machdep.piano_gpu_sweep_ceiling, slot 2)", value);
  return 0;
}
void registerGpuSweepCeiling()
{
  static struct sysctl_oid oid;
  oid.oid_parent=&sysctl__machdep_children;oid.oid_number=OID_AUTO;
  oid.oid_kind=int(CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED|CTLFLAG_OID2);
  oid.oid_name="piano_gpu_sweep_ceiling";oid.oid_handler=sysctlGpuSweepCeiling;oid.oid_fmt="I";
  oid.oid_descr="Test only (piano-gpu-fullopp=1): GPU ceiling slot 2 in MHz for the OPP sweep; 0 clears it";
  oid.oid_version=SYSCTL_OID_VERSION;sysctl_register_oid(&oid);
}
}  // namespace

// ---- gpu/throttle1 (private evidence notes): the skin table and the GPU state ----------------------
// machdep.piano_gpu_skin_table (root, 0/1; boot default piano-gpu-skin-table, 1): 1 the docked table (one GMU level per 2 C band of
// the virtual skin, 1050 from 35 C down to 525 from 55 C), 0 Android's normal scene (1050 from 25 C, 734 from 45 C). Only the
// fullopp guard uses it; the die ladder, the XO rules, the guard exit and the unsafe exit are the same in both.
// With skin policy 1 the profile (machdep.piano_gpu_skin_profile, 0/1/2) selects envelope table 3 (docked: 0 automatic and 2) or 2
// (handheld: root's 1, for tests only). The keyboard cover is not read for this choice (owner 2026-12-08).
// machdep.piano_gpu_state (read only): the voted level and MHz, the cap and MHz, why (demand = the governor votes below the cap, else
// the binding limit: lpm, thermal, top, ladder, skin25, skin45, skinband, xo, skin-unknown, hard, startup, permit, knob, boostcap), the
// governor's level, the table, its band, the guard's step, the external slot, skin / GPU raw / filtered / XO in deci-C,
// the soft-ladder stop level (`floor`) and DCVS active demand floor (`dcvs_floor`), and the HFI dependency-vote form and fallback count.
namespace {
int sysctlGpuSkinTable(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = int(adreno830_skin_table());
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 0 && value != 1) return EINVAL;
  adreno830_set_skin_table(uint32_t(value));
  const uint32_t inForce = adreno830_skin_table_in_force();
  gpuLine("skin table %s (machdep.piano_gpu_skin_table %d)%s", value ? "docked" : "android normal", value,
          (inForce & 0xffu) >= 2 ? "; not in force while machdep.piano_cpufreq_skin_policy=1 (profile envelope)" : "");
  return 0;
}
int sysctlGpuSkinProfile(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  int mode = int(adreno830_skin_profile());
  const int err = sysctl_handle_int(oid, &mode, 0, req);
  if (err || !req->newptr) return err;
  if (mode < 0 || mode > 2) return EINVAL;
  adreno830_set_skin_profile(uint32_t(mode));
  return 0;
}
// gpu-soft-floor (2026-12-15): machdep.piano_gpu_soft_floor_level (root): the android soft-ladder's down-step stop level
// (3 by default, the old floor; 13 = 1050 MHz, Android's held level). The valid GMU level range 1..14 (a stop above the top: no soft step);
// a tuning value, not a feature gate. Reads back the level in force.
int sysctlGpuSoftFloor(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
  const int before = int(adreno830_soft_floor_level());
  int value = before;
  const int err = sysctl_handle_int(oid, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value < 1 || value > 14) return EINVAL;   // the valid GMU level range (1..14)
  adreno830_set_soft_floor_level(uint32_t(value));
  gpuLine("soft floor %u (machdep.piano_gpu_soft_floor_level; was %d): the android soft-ladder's down-step stops at GMU level "
          "%u (%u MHz); 3 restores the old floor", value, before, value, Adreno830FulloppMhz[value]);
  return 0;
}
int sysctlGpuState(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  PianoTemporary<char[768]> lineStorage;
  if(!lineStorage)return ENOMEM;
  auto &line=lineStorage.get();
  const size_t n = adreno830_gpu_state(line, sizeof line);
  return SYSCTL_OUT(req, line, n + 1 <= sizeof line ? n + 1 : sizeof line);
}
// gpu-nolatch: machdep.piano_gpu_limits (read only): the active limit and its reason, since when (the cap episode's
// start), the episode's peak die temperature, the next re-check (the release dwell's end, or the ladder's next up step),
// the guard lease's end, the release dwell, the last release and the incident count.
int sysctlGpuLimits(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  char line[320];
  const size_t n = adreno830_gpu_limits(line, sizeof line);
  return SYSCTL_OUT(req, line, n + 1 <= sizeof line ? n + 1 : sizeof line);
}
int sysctlGpuLegacyBoard(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  const bool write = req->newptr != 0;
  const bool root = write && kauth_cred_issuser(kauth_cred_get());
  return pianogpu::legacyBoardSysctl(adreno830_legacy_board_mode, write, root,
                                   [&](int &value) { return sysctl_handle_int(oid, &value, 0, req); });
}
void registerGpuLegacyBoard()
{
  __atomic_store_n(&adreno830_legacy_board_mode, uint32_t(bootArg("piano-gpu-legacy-board", 0) != 0), __ATOMIC_RELEASE);
  static struct sysctl_oid oid;
  oid.oid_parent = &sysctl__machdep_children; oid.oid_number = OID_AUTO;
  oid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  oid.oid_name = "piano_gpu_legacy_board"; oid.oid_handler = sysctlGpuLegacyBoard; oid.oid_fmt = "I";
  oid.oid_descr = "GPU board freshness: 0 follows ADC cadence, 1 requires 5000 ms cadence (root A/B switch)";
  oid.oid_version = SYSCTL_OID_VERSION; sysctl_register_oid(&oid);
}
void registerGpuThrottle()
{
  static struct sysctl_oid table, profile, state, limits, softFloor;
  table.oid_parent = &sysctl__machdep_children; table.oid_number = OID_AUTO;
  table.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  table.oid_name = "piano_gpu_skin_table"; table.oid_handler = sysctlGpuSkinTable; table.oid_fmt = "I";
  table.oid_descr = "GPU skin table of the fullopp guard: 1 docked (2 C bands), 0 Android's normal scene";
  table.oid_version = SYSCTL_OID_VERSION; sysctl_register_oid(&table);
  softFloor.oid_parent = &sysctl__machdep_children; softFloor.oid_number = OID_AUTO;
  softFloor.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  softFloor.oid_name = "piano_gpu_soft_floor_level"; softFloor.oid_handler = sysctlGpuSoftFloor; softFloor.oid_fmt = "I";
  softFloor.oid_descr = "GPU soft-ladder stop level of the fullopp guard (root): GMU level the android down-step stops at (3 = "
                        "the old floor, default; 13 = 1050 MHz); 1..14";
  softFloor.oid_version = SYSCTL_OID_VERSION; sysctl_register_oid(&softFloor);
  profile.oid_parent = &sysctl__machdep_children; profile.oid_number = OID_AUTO;
  profile.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  profile.oid_name = "piano_gpu_skin_profile"; profile.oid_handler = sysctlGpuSkinProfile; profile.oid_fmt = "I";
  profile.oid_descr = "GPU envelope profile: 0 automatic (docked), 1 handheld (root, tests only), 2 docked";
  profile.oid_version = SYSCTL_OID_VERSION; sysctl_register_oid(&profile);
  state.oid_parent = &sysctl__machdep_children; state.oid_number = OID_AUTO;
  state.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  state.oid_name = "piano_gpu_state"; state.oid_handler = sysctlGpuState; state.oid_fmt = "A";
  state.oid_descr = "GPU level, cap, binding limit, temperatures, and boot HFI dependency votes and fallbacks";
  state.oid_version = SYSCTL_OID_VERSION; sysctl_register_oid(&state);
  limits.oid_parent = &sysctl__machdep_children; limits.oid_number = OID_AUTO;
  limits.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  limits.oid_name = "piano_gpu_limits"; limits.oid_handler = sysctlGpuLimits; limits.oid_fmt = "A";
  limits.oid_descr = "Active GPU limit, its reason, since when, peak temperature, next re-check (the guard, once a second)";
  limits.oid_version = SYSCTL_OID_VERSION; sysctl_register_oid(&limits);
}
}  // namespace

// ---- the system suspend (A830Suspend.h, piano-gpu-suspend=1) --------------------------------------------------------------------
// kOff and kOn on a thread call (acknowledgeSetPowerState when done: the wait for quiet and a recovery can take seconds); the host
// votes in the platform sleep and wake actions (IOPlatformSleepAction / IOPlatformWakeAction, installed from the service's properties:
// IOCPUSleepKernel runs them after every driver's kOff and before any kOn). Lines through piano_a830_note: all of it is thread context
// and the logger thread may not run again before the CPUs park.
namespace {
A830SuspendConfig gSuspendConfig;
A830SuspendMachine gSuspend;
IOService *gService;            // the PianoA830 instance
IOService *gDpu;                // PianoDpu, looked up at kOff (retained until kOn)
thread_call_t gPmCall;
unsigned long gPmTarget;
bool gJoined;
uint32_t gStartDone;
constexpr uint32_t kActionPriority = 100000;   // late in PreSleep, early in PostResume (the wake queue runs in reverse)
constexpr uint32_t kPmBudgetUs = 10 * 1000 * 1000;

const char *scanoutName(pianopower::Scanout s)
{
  return s == pianopower::Scanout::stopped ? "stopped" : s == pianopower::Scanout::running ? "running" : "unknown (running)";
}

void suspendPublish()
{
  if (!gService) return;
  PianoTemporary<char[480]> textStorage;
  if(!textStorage)return ;
  auto &text=textStorage.get();
  snprintf(text, sizeof text, "suspends %u, refused %u, votes down %u, vote failures %u, wakes %u (failed %u, over %u ms: %u), longest %u us",
           gSuspend.suspends, gSuspend.refusals, gSuspend.voteDowns,
           gSuspend.voteFailures, gSuspend.wakes, gSuspend.wakeFailures, gSuspendConfig.wakeBoundMs, gSuspend.overBound,
           gSuspend.maxWakeUs);
  gService->setProperty("piano-gpu-suspend", text);
}

void suspendGpu()
{
  const unsigned n = gSuspend.suspends + gSuspend.refusals + 1;
  if (!gSuspend.sleepWanted()) {
    piano_a830_note("gpu suspend #%u: not taking part (its votes are still down): the GPU stays as it is", n);
    return;
  }
  if (gDpu) gDpu->release();
  gDpu = IOService::copyMatchingService(IOService::serviceMatching("PianoDpu"));
  A830SuspendReport r{};
  // piano-gpu-suspend-fail-test=N (a test's switch, default 0): suspend N counts as a failed entry without touching the GPU (no gate,
  // no wait, no slumber), for the cancel's proof.
  const bool failTest = gSuspendConfig.failTest && n == gSuspendConfig.failTest;
  const IOReturn result = failTest ? kIOReturnIOError : adreno830_suspend_gpu(gSuspendConfig.idleWaitMs, &r);
  uint8_t outcome = A830SuspendOk;
  if (result == kIOReturnSuccess) outcome = A830SuspendOk;
  else if (result == kIOReturnNotReady) outcome = A830SuspendOff;
  else if (result == kIOReturnBusy) outcome = A830SuspendBusy;
  else if (result == kIOReturnIOError) outcome = A830SuspendFailed;
  else outcome = r.powerPhase == A830PowerLost ? A830SuspendLost : A830SuspendBusy;   // still being recovered after the wait
  gSuspend.sleepDone(outcome);
  // A GPU that stays up cancels the whole sleep (docs/power.md 3.7), asked after the recovery wait below, still inside kOff (the
  // thread call acknowledges after it): the kernel's sleep set takes the DDR and the rails away from it (k27 0205).
  const bool cancel = A830SuspendMachine::cancelWanted(outcome);
  switch (outcome) {
  case A830SuspendOk:
    piano_a830_note("gpu suspend #%u: GPU down in %u.%03u ms (quiet after %u us; %s; %s): submissions wait for the resume", n,
                    r.waitedUs / 1000, r.waitedUs % 1000, r.waitedUs - r.entryUs,
                    r.alreadyAsleep ? "already in its full slumber" : "full slumber entered",
                    r.cxCollapsed || r.alreadyAsleep ? "CX GDSC collapsed" : "CX STILL ON: another voter keeps the GDSC");
    break;
  case A830SuspendOff:
    piano_a830_note("gpu suspend #%u: not taking part (the GPU is not running): its votes stay as they are", n);
    break;
  case A830SuspendBusy:
    piano_a830_note("gpu suspend #%u: REFUSED: still busy after %u ms (work in flight, a holder or a recovery): the GPU stays up as it "
                    "was, its votes too", n, gSuspendConfig.idleWaitMs);
    break;
  case A830SuspendLost:
    piano_a830_note("gpu suspend #%u: REFUSED: the GPU is lost: nothing of it is touched, its votes stay", n);
    break;
  default: {
    if (failTest) {
      piano_a830_note("gpu suspend #%u: REFUSED (piano-gpu-suspend-fail-test=%u: a failed entry, the GPU not touched)", n, gSuspendConfig.failTest);
      break;
    }
    // The recovery has the GPU: wait for it here, so the suspend never freezes a GPU half down.
    A830PowerState *power = adreno830_power_state();
    const uint64_t begin = power ? power->now() : 0;
    if (power) power->waitSettled();
    const uint32_t waited = power ? uint32_t((power->now() - begin) / 1000000) : 0;
    const A830PowerPhase phase = power ? power->phase() : A830PowerLost;
    piano_a830_note("gpu suspend #%u: REFUSED: the slumber entry failed; the recovery %s after %u ms", n,
                    phase == A830PowerLost ? "lost it" : "brought it back", waited);
    break;
  }
  }
  if (cancel) {
    const IOReturn c = pianopower::cancelSystemSleep("PianoA830", outcome == A830SuspendBusy ? "the GPU is still busy" : "the GPU's slumber entry failed (the recovery had it)");
    piano_a830_note("gpu suspend #%u: cancel of the sleep: %s", n, c == kIOReturnSuccess ? "taken, nothing is suspended (a normal wake follows)"
                    : c == kIOReturnUnsupported ? "refused (no piano-sleep): the sleep goes on"
                    : c == kIOReturnNotReady ? "no system sleep in progress" : "too late");
  }
  suspendPublish();
}

void votesDown()
{
  if (!gSuspend.votesDownWanted()) return;
  pianopower::Scanout scanout = pianopower::displayScanout(gDpu);
  // PianoDpu's panel sleep runs on its own thread after the display went off: give it displayWaitMs to finish. Only with the panel
  // slice there (piano-dpu-panel): since piano-dark-idle PianoDpu publishes piano-display-scanout (running) without it too, and
  // nothing would stop that scan-out.
  uint32_t waited = 0;
  const bool panelSlice = gDpu && gDpu->getProperty("piano-dpu-panel") != nullptr;
  while (panelSlice && scanout == pianopower::Scanout::running && waited < gSuspendConfig.displayWaitMs) {
    IOSleep(10);
    waited += 10;
    scanout = pianopower::displayScanout(gDpu);
  }
  A830SuspendReport r{};
  const IOReturn result = adreno830_suspend_votes(uint8_t(scanout), &gSuspendConfig, &r);
  gSuspend.votesDownDone(result == kIOReturnSuccess);
  if (result == kIOReturnSuccess)
    piano_a830_note("gpu suspend: votes down in %u us (scanout %s%s): DDR %u -> %u MB/s%s, CX %#x -> %#x, MX %#x -> %#x%s", r.votesUs,
                    scanoutName(scanout), waited ? " after waiting for the panel" : "", r.ddrBefore / 1000, r.ddrAfter / 1000,
                    r.ddrAfter ? " (the display's floor)" : " (keepalive minimum)", r.cxBefore, r.cxAfter, r.mxBefore, r.mxAfter,
                    r.cxAfter ? "" : " (the rails' votes gone)");
  else
    piano_a830_note("gpu suspend: votes NOT lowered (rpmh %d, %#x): put back as they were; the GPU stays down", r.rpmh, unsigned(result));
  suspendPublish();
}

void votesUp(const char *where)
{
  if (!gSuspend.votesUpWanted()) return;
  A830SuspendReport r{};
  const IOReturn result = adreno830_resume_votes(&r);
  gSuspend.votesUpDone(result == kIOReturnSuccess);
  if (result == kIOReturnSuccess)
    piano_a830_note("gpu resume: votes back in %u us (%s): CX %#x MX %#x, DDR %u MB/s", r.votesUs, where, r.cxAfter, r.mxAfter,
                    r.ddrAfter / 1000);
  else
    piano_a830_note("gpu resume: votes NOT back (%s, rpmh %d): %s", where, r.rpmh,
                    strcmp(where, "kOn") ? "kOn tries again" : "the GPU stays asleep (its gate shut) until a later kOn");
  suspendPublish();
}

// What the wake's CX power-up found (A830CxWakeReading), after the wake's own line; each line in its own frame (the kext's 384 byte
// limit) and short enough for the console's 256.
// Whether GPU_CC kept the words the power-up programs and CX_MISC its TCM retention, and where a failed power-up stopped.
__attribute__((noinline)) void cxKeptNote(unsigned n, const A830CxWakeReading &cx)
{
  char kept[240];
  int at = 0;
  if (!cx.compared)
    at = snprintf(kept, sizeof kept, "not compared (no reading after a power-up)");
  else if (!cx.lost)
    at = snprintf(kept, sizeof kept, "%u/%u words as after the last power-up", cx.compared, cx.compared);
  else {
    at = snprintf(kept, sizeof kept, "%u/%u words CHANGED since the last power-up:", __builtin_popcount(cx.lost), cx.compared);
    for (unsigned i = 0; i < A830CxKeptWords && at > 0 && size_t(at) < sizeof kept; ++i)
      if (cx.lost & (1u << i))
        at += snprintf(kept + at, sizeof kept - size_t(at), " +%#x %08x->%08x", Sm8750GpuKeptOffsets[i], cx.kept[i], cx.found[i]);
  }
  piano_a830_note("gpu resume #%u: CX as found: GPU_CC %s", n, kept);
}

__attribute__((noinline)) void cxPowerUpNote(unsigned n, const A830CxWakeReading &cx)
{
  static const char *const steps[] = {"none", "gcc ahb", "resets", "CX GDSC", "GPLL0", "PLL0", "RCGs", "branches", "done"};
  static const char *const statuses[] = {"ok", "argument", "read/write failed", "timeout", "unexpected state"};
  char tcm[24];
  if (cx.tcmRet == UINT32_MAX) snprintf(tcm, sizeof tcm, "not read");
  else snprintf(tcm, sizeof tcm, "%#x", cx.tcmRet);
  piano_a830_note("gpu resume #%u: CX as found: TCM_RET_CNTL %s%s", n, tcm, cx.coldFound ? ": CX lost, rebuilt cold" : "");
  if (cx.powerStatus)
    piano_a830_note("gpu resume #%u: the CX power-up stopped at %s (%s) on %s+%#x = %08x", n,
                    cx.powerStep < sizeof steps / sizeof steps[0] ? steps[cx.powerStep] : "?",
                    cx.powerStatus < sizeof statuses / sizeof statuses[0] ? statuses[cx.powerStatus] : "?",
                    cx.powerBlock == Sm8750GpuGcc ? "GCC" : "GPU_CC", cx.powerOffset, cx.powerValue);
}

// The CX GDSC's words (GDSCR/CFG_GDSCR/GDS_HW_CTRL) and the GPU RSC's RSC_STATUS0_DRV0: this wake, then the last one that powered up.
__attribute__((noinline)) void cxGdscNote(unsigned n, const A830CxWakeReading &cx)
{
  char failed[48] = "";
  if (cx.powerStatus) snprintf(failed, sizeof failed, ", failure %08x/%08x/%08x", cx.gdscFail[0], cx.gdscFail[1], cx.gdscFail[2]);
  piano_a830_note("gpu resume #%u: CX GDSC (GDSCR/CFG/HW_CTRL) up %08x/%08x/%08x, off %08x/%08x/%08x, wake %08x/%08x/%08x%s, RSC %08x", n,
                  cx.gdscUp[0], cx.gdscUp[1], cx.gdscUp[2], cx.gdscOff[0], cx.gdscOff[1], cx.gdscOff[2], cx.gdscFound[0],
                  cx.gdscFound[1], cx.gdscFound[2], failed, cx.rsccFound);
  if (cx.prevValid)
    piano_a830_note("gpu resume #%u: CX GDSC at the last good wake: off %08x/%08x/%08x, wake %08x/%08x/%08x, RSC %08x", n, cx.gdscPrevOff[0],
                    cx.gdscPrevOff[1], cx.gdscPrevOff[2], cx.gdscPrevFound[0], cx.gdscPrevFound[1], cx.gdscPrevFound[2], cx.rsccPrevFound);
}

// The supplies and clocks the GDSC's power-up depends on: the APPS gfx/gmxc votes sent before it, and GPU_CC 0x9088/0x908c/0x9090
// with the CLK_OFF bits of the six always-on CBCRs (bit i: 0x9004, 0x9008, 0x9064, 0x90cc, 0x93a4, 0x93a8) and of gcc_gpu_cfg_ahb_clk,
// after the last power-up and where this one failed.
__attribute__((noinline)) void cxSupplyNote(unsigned n, const A830CxWakeReading &cx)
{
  char gx[64];
  if (cx.gxSent) snprintf(gx, sizeof gx, "gfx.lvl %u gmxc.lvl %u (rpmh %d)", cx.gfxHlvl, cx.gmxcHlvl, cx.gxRpmh);
  else snprintf(gx, sizeof gx, "none sent");
  char fail[96] = "";
  if (cx.powerStatus)
    snprintf(fail, sizeof fail, "; failure %08x/%08x/%08x, AON CLK_OFF %02x, cfg_ahb CLK_OFF %u", cx.cfgFail[0], cx.cfgFail[1],
             cx.cfgFail[2], cx.aonOffFail, cx.ahbOffFail);
  piano_a830_note("gpu resume #%u: CX supplies: APPS %s; GPU_CC 9088/908c/9090 up %08x/%08x/%08x, AON CLK_OFF %02x, cfg_ahb CLK_OFF %u%s", n,
                  gx, cx.cfgUp[0], cx.cfgUp[1], cx.cfgUp[2], cx.aonOffUp, cx.ahbOffUp, fail);
}

// The same clocks as this wake and the last good one found them, before the votes and the power-up: per always-on CBCR (bit i as
// above) CLK_OFF and enable, gcc_gpu_cfg_ahb_clk CLK_OFF/enable, GCC's GPLL0 branch votes for GPU_CC (bit 15/16) and GPLL0's lock.
__attribute__((noinline)) void cxClockNote(unsigned n, const A830CxWakeReading &cx)
{
  auto clocks = [](char *out, size_t size, const A830CxClocks &c) {
    if (!c.valid) snprintf(out, size, "not read");
    else
      snprintf(out, size, "AON CLK_OFF %02x EN %02x, cfg_ahb CLK_OFF %u EN %u, GPLL0 votes %u/%u lock %u", c.aonOff, c.aonEn, c.ahbOff,
               c.ahbEn, c.gpll0Vote, c.gpll0DivVote, c.gpll0Lock);
  };
  char pre[96], prevPre[96];
  clocks(pre, sizeof pre, cx.clocksPre);
  clocks(prevPre, sizeof prevPre, cx.clocksPrevPre);
  piano_a830_note("gpu resume #%u: CX clocks before the power-up: this wake %s; the last good wake %s", n, pre, prevPre);
}

void resumeGpu()
{
  votesUp("kOn");
  if (gSuspend.votesUpWanted() || !gSuspend.wakeWanted()) {
    suspendPublish();
    return;
  }
  static A830CxWakeReading cx;   // the power transitions run one at a time (pmWork, before its acknowledgeSetPowerState)
  A830SuspendReport r{};
  const IOReturn result = adreno830_resume_gpu(gSuspendConfig.eagerWake, &r, &cx);
  gSuspend.wakeDone(result == kIOReturnSuccess, r.wakeUs, gSuspendConfig.eagerWake ? gSuspendConfig.wakeBoundMs : 0);
  if (result != kIOReturnSuccess)
    piano_a830_note("gpu resume #%u: the WAKE FAILED (%#x): the recovery has the GPU", gSuspend.wakes + gSuspend.wakeFailures, unsigned(result));
  else if (gSuspendConfig.eagerWake)
    piano_a830_note("gpu resume #%u: GPU awake in %u.%03u ms (%s the %u ms bound): the first frame waits for nothing", gSuspend.wakes,
                    r.wakeUs / 1000, r.wakeUs % 1000, r.wakeUs > gSuspendConfig.wakeBoundMs * 1000 ? "OVER" : "within",
                    gSuspendConfig.wakeBoundMs);
  else
    piano_a830_note("gpu resume #%u: the gate open, the GPU left asleep (piano-gpu-suspend-wake=0): the first submission wakes it",
                    gSuspend.wakes);
  if (gSuspendConfig.eagerWake) {
    const unsigned n = gSuspend.wakes + gSuspend.wakeFailures;
    cxKeptNote(n, cx);
    cxPowerUpNote(n, cx);
    cxGdscNote(n, cx);
    cxSupplyNote(n, cx);
    cxClockNote(n, cx);
  }
  if (gDpu) {
    gDpu->release();
    gDpu = nullptr;
  }
  suspendPublish();
}

// LEASE-FIX2: every system sleep crosses the board's boundary, with or without the GPU suspend gate. kOff marks the sleep in the
// qualification guard first (checkLease/tickR3b judge no staleness or expiry, the capped vote's lease cannot lapse, while marked);
// kOn runs the guard's refresh (resumeAfter, the recorded entry time) before the marker clears - the wake route's early checks see
// the marker, the first check after it a fresh heartbeat. With the gate, resume()'s refresh inside resumeGpu() consumed the sleep:
// the marker adds nothing, one refresh per sleep. Only the enabled suspend's own work runs; nothing here blocks, but for the power
// mutex when a GPU compute hold has GX up at that moment (W-396: systemSleep() gives its OOB_GPU reference back before the sleep).
void systemSleepEnter()
{
  A830PowerState *power = adreno830_power_state();
  if (power) power->systemSleep();
  if (gSuspendConfig.enabled) suspendGpu();
}

void systemSleepExit()
{
  if (gSuspendConfig.enabled) resumeGpu();
  if (adreno830_power_state()) adreno830_power_state()->systemWake();
}

void pmWork(thread_call_param_t, thread_call_param_t)
{
  if (gPmTarget == pianopower::kOff) systemSleepEnter();
  else systemSleepExit();
  if (gService) gService->acknowledgeSetPowerState();
}

void suspendConfigure(unsigned level)
{
  A830SuspendConfig &c = gSuspendConfig;
  c = A830SuspendConfig{};
  c.enabled = level >= 2 && bootArg("piano-gpu-suspend", 1) == 1;
  const uint32_t idle = bootArg("piano-gpu-suspend-idle-ms", 500);
  c.idleWaitMs = idle < 50 ? 50 : idle > 2000 ? 2000 : idle;
  // 0 with the scan-out stopped; A830SuspendRailVlvl keeps NOM_L1 while it runs or is not known.
  c.railVlvl = bootArg("piano-gpu-suspend-rails", 0);
  c.eagerWake = bootArg("piano-gpu-suspend-wake", 1) != 0;
  const uint32_t bound = bootArg("piano-gpu-suspend-wake-ms", 100);
  c.wakeBoundMs = bound < 1 ? 1 : bound > 10000 ? 10000 : bound;
  const uint32_t display = bootArg("piano-gpu-suspend-display-ms", 300);
  c.displayWaitMs = display > 2000 ? 2000 : display;
  c.failTest = c.enabled ? bootArg("piano-gpu-suspend-fail-test", 0) : 0;
}

// The starter thread, once the GPU runs: into the power tree (the contract's two states), so IOPMrootDomain marks every system
// sleep here and refreshes the qualification guard at the wake (LEASE-FIX2); with piano-gpu-suspend=1 it also takes the GPU down
// before the sleep and up after it.
void suspendJoin()
{
  if (!gService || gJoined) return;
  for (unsigned i = 0; i < 500 && !__atomic_load_n(&gStartDone, __ATOMIC_ACQUIRE); ++i) IOSleep(10);   // start() returned
  // PianoDpu may have published before PianoA830 registered. A direct update supersedes this initial snapshot.
  IOService *dpu = IOService::copyMatchingService(IOService::serviceMatching("PianoDpu"));
  if (dpu) {
    OSObject *property = dpu->copyProperty(pianopower::kDisplayDdrHzKey);
    if (const auto *hz = OSDynamicCast(OSNumber, property)) adreno830_initial_display_scanout(hz->unsigned32BitValue());
    if (property) property->release();
    dpu->release();
  }
  gPmCall = thread_call_allocate_with_options(pmWork, nullptr, THREAD_CALL_PRIORITY_KERNEL_HIGH, 0);
  gJoined = true;
  const IOReturn r = pianopower::join(gService);
  if (gSuspendConfig.enabled)
    piano_a830_note("gpu suspend: piano-gpu-suspend=1: %s the power tree (%#x): kOff waits up to %u ms for quiet, then the full slumber; "
                    "PreSleep: remove the GPU's DDR request, keep the display vote while it scans, CX/MX to %#x%s; PostResume "
                    "puts them back; kOn %s (bound %u ms)", r == kIOReturnSuccess ? "joined" : "COULD NOT JOIN", unsigned(r),
                    gSuspendConfig.idleWaitMs, gSuspendConfig.railVlvl,
                    gSuspendConfig.railVlvl ? " (at least NOM_L1 while the panel scans)" : " (the votes gone; NOM_L1 while the panel scans)",
                    gSuspendConfig.eagerWake ? "wakes the GPU" : "opens the gate (the first submission wakes it)", gSuspendConfig.wakeBoundMs);
  else   // LEASE-FIX2: the daily image joins too (PianoTouch's sleep contract, docs/power.md §4): the GPU and its votes stay as they are
    piano_a830_note("gpu power: %s the power tree (%#x; the sleep contract, LEASE-FIX2): kOff marks the system sleep in the qualification "
                    "guard (no staleness, expiry or lease lapse while it lasts), kOn refreshes the guard before anything runs; the GPU and "
                    "its votes stay as they are (piano-gpu-suspend off)", r == kIOReturnSuccess ? "joined" : "COULD NOT JOIN", unsigned(r));
  if (r != kIOReturnSuccess) gJoined = false;
  suspendPublish();
}
}  // namespace

// ---- the starter ------------------------------------------------------------------------------------------------------------------
namespace {
void run(void *, wait_result_t)
{
  gRunThread = current_thread();
  runPhase(RunInit);
  const uint32_t delay = bootArg("piano-gpu-delay", 0);
  if (delay) {
    runPhase(RunDelay);
    piano_a830_note("piano-gpu-delay=%u: waiting %u s before the %s", delay, delay, gLevel == 1 ? "survey" : "bring-up");
    IOSleep(delay * 1000);
  }
  islandStart();
  const uint32_t defaultMask = gLevel == 1 ? uint32_t(PianoA830SurveyDefault) : 0u;
  const uint32_t mask = bootArg("piano-gpu-survey", defaultMask);
  if (gLevel == 1) {
    runPhase(RunSurvey);
    piano_a830_note("piano-gpu=1: read-only survey (mask %#x) around the driver's S0; nothing is written, nothing is published", mask);
    piano_a830_survey(mask & PianoA830SurveyInputs);
    piano_a830_note("S0 (board inputs, read only): adreno830_start with piano-gpu-stop=0");
    piano_a830_report(piano_a830_board_start(1));
    piano_a830_survey(mask & ~uint32_t(PianoA830SurveyInputs));
    piano_a830_note("survey done (piano-gpu=1)");
    runPhase(RunDone);
    return;
  }
  piano_a830_note("piano-gpu=2: staged bring-up S1..S10, polled (piano-gpu-stop=%d, trace %u%s)", int(bootArg("piano-gpu-stop", ~0u)),
                  unsigned(boot_progress_trace_enabled()), gTraceSync ? ", synchronous: piano-gpu-trace=3, a heartbeat every second" : "");
  if (mask) {
    runPhase(RunSurvey);
    piano_a830_survey(mask);   // piano-gpu-survey=<mask>: the read-only survey first
  }
  runPhase(RunBringUp);
  const IOReturn result = piano_a830_board_start(2);
  {
    pianoknobctl::Lock lock(gGpuKnobLock);
    applyGpuLiveKnobs();
  }
  __atomic_store_n(&gSyncSince, mach_absolute_time(), __ATOMIC_RELAXED);
  __atomic_store_n(&gSyncState, 3u, __ATOMIC_RELEASE);
  runPhase(RunReport);
  piano_a830_report(result);
  piano_a830_note("bring-up %s", adreno830_running() ? "done: the GPU runs" : result == kIOReturnSuccess ? "stopped (piano-gpu-stop)" : "failed");
  if (adreno830_running()) suspendJoin();   // the sleep contract's two states (LEASE-FIX2); with piano-gpu-suspend=1 also the GPU's part (A830Suspend.h)
  else if (gSuspendConfig.enabled) piano_a830_note("gpu suspend: piano-gpu-suspend=1 but the GPU does not run: not in the power tree");
  // Where the GPU-side streams go, once S3 programmed the SMMU, and again once the session's Metal clients are up. Only while the GPU
  // stays on: piano-gpu-slumber would collapse CX, and an unclocked SMMU read can hang the bus.
  const Adreno830Board *board = piano_a830_board();
  if (result == kIOReturnSuccess && adreno830_status.stage >= A830SSmmu && board && !board->knobs.slumber) {
    runPhase(RunRoutes);
    piano_a830_smmu_routes("after the bring-up");
    if (adreno830_running()) {
      runPhase(RunWait);
      IOSleep(60000);
      runPhase(RunRoutes);
      // By now the GPU may sleep (piano-gpu-idle=2's slumber, a system suspend's full slumber): read only while it is up, holding it
      // so (a slumber entry waits for the reader).
      A830PowerState *power = adreno830_power_state();
      if (!power || power->accessBegin(false)) {
        piano_a830_smmu_routes("60 s later");
        if (power) power->accessEnd(false);
      } else {
        piano_a830_note("SMMU routes (60 s later): skipped, the GPU sleeps (CX may be off: an unclocked SMMU read can hang the bus)");
      }
    }
  }
  runPhase(RunDone);
}
}  // namespace

// The display's fence rule without a link dependency either way (the KC resolves a native kext's imports only from the natives linked
// before it, and NativeGopDisplay comes first): NativeGopDisplay finds this registered service by class (serviceMatching("PianoA830"))
// and calls callPlatformFunction("native-adreno-fences", false, uint32_t *submitted, uint32_t *retired), which answers with
// native_adreno_fences() (NativeAdrenoPublish.cpp): kIOReturnSuccess with both, kIOReturnNotReady before S9 or after a device loss.
// Lock-free, any thread context.
extern "C" bool native_adreno_fences(uint32_t *submitted, uint32_t *retired);
extern "C" bool native_adreno_display_fence(pianodisplay::Fence *);
struct PianoDpuDirectRequest;
extern "C" bool native_adreno_display_lease(PianoDpuDirectRequest *,pianodisplay::LeaseDiagnostic *);
extern "C" bool native_adreno_display_lease_current(OSObject *,const PianoDpuDirectRequest *);


class PianoA830 : public IOService {
  OSDeclareDefaultStructors(PianoA830)
public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3,
                                void *param4) override;
  using IOService::callPlatformFunction;
};

OSDefineMetaClassAndStructors(PianoA830, IOService)

IOService *PianoA830::probe(IOService *provider, SInt32 *score)
{
  registerLogVerbose();
  gLevel = bootArg("piano-gpu", pianoboot::kDefaultGpuLevel);
  __atomic_store_n(&native_adreno_gpu_pt_audit_s, bootArg("piano-gpu-pt-audit", 0), __ATOMIC_RELEASE);
  {  // GPU-PAGED P1b: the parallel wiring of large user BOs
    // args governance: absent piano-gpu-wire-workers is the installed 3 (the clamp to NativeAdrenoWireMaxWorkers stays, an explicit
    // 0 still wires whole, the paged-mode-only consumption stays).
    uint32_t workers = bootArg("piano-gpu-wire-workers", 3);
    if (workers > NativeAdrenoWireMaxWorkers) workers = NativeAdrenoWireMaxWorkers;
    __atomic_store_n(&native_adreno_wire_workers, workers, __ATOMIC_RELEASE);
    uint32_t priority = bootArg("piano-gpu-wire-priority", NativeAdrenoWirePriorityDefault);
    if (priority > NativeAdrenoWirePriorityKernel) priority = NativeAdrenoWirePriorityKernel;
    __atomic_store_n(&native_adreno_wire_priority, priority, __ATOMIC_RELEASE);
  }
  if (!gLevel || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

// ---- piano-dark-idle bit 1 (2026-11-29; A830Idle.h "piano-dark-idle bit 1", package/include/PianoDarkIdle.h) ---------------------
// The slot: the DCVS thread takes its transitions at each look (Adreno830Start.cpp darkTurn); the callback only wakes that thread. The
// scan-out rate it follows is PianoDpu's slot value (published before PianoDpu raises the rate, after it lowered it).
namespace {
pianodisplay::Follow gDisplayFollow;
pianopower::DarkIdle gDarkIdle;
void darkIdleChanged(void *) { adreno830_dark_kick(); }
}  // namespace
extern "C" bool adreno830_board_input_allowed()
{
  // The panel publishes off before dark-idle entry and on after pre-lit. Its state follows power even with mask 0. Unknown (nothing
  // published yet, or no notification) counts as lit, as in PianoTouch, PianoKeyboard and PianoSensors.
  return __atomic_load_n(&gBoostEnabled, __ATOMIC_ACQUIRE) && !gDisplayFollow.dark() && !gDarkIdle.displayDark();
}

// Both HID kexts already link PianoA830. No service discovery, allocation, or power mutex before handleReport.
// Zero selects the DCVS input event. Only the service thread can turn it into a GX wake.
extern "C" void piano_gpu_contact_begin()
{
  if (adreno830_board_input_allowed()) (void)gpuBoost(0, 0, 0);
}

extern "C" uint8_t adreno830_board_dark_op(uint32_t *scanoutHz)
{
  pianodark::Block *b = gDarkIdle.block();
  if (scanoutHz)
    *scanoutHz = b && pianodark::load(b->slots[pianodark::kSlotDpu].registered) ? pianodark::load(b->slots[pianodark::kSlotDpu].value) : 0u;
  switch (gDarkIdle.next()) {
  case pianodark::Action::enter: return A830DarkEnter;
  case pianodark::Action::leave: return A830DarkLeave;
  default: return A830DarkNone;
  }
}
extern "C" bool adreno830_board_dark_step(uint8_t step)
{
  switch (step) {
  case A830DarkEnterBegin: return gDarkIdle.enterBegin();
  case A830DarkEnterEnd: return gDarkIdle.enterEnd();
  case A830DarkLeaveDone: gDarkIdle.leaveDone(); return true;
  default: return false;
  }
}
extern "C" Sm8750RpmhBandwidth adreno830_board_display_ddr(uint32_t hz)
{
  return pianodpu::modes::scanoutDdrVote(hz);
}
extern "C" void adreno830_board_dark_report(const A830DarkReport *r)
{
  if (!r) return;
  gDarkIdle.value(r->ddrLevel);
  if (r->op == A830DarkEnter)
    gDarkIdle.did("dark: slumber %s%u ms, idle votes mask %u, DDR floor level %u (scan-out %u Hz), DCVS parked while asleep",
                  r->slumberAllowed ? "after " : "NOT allowed (", r->slumberAllowed ? r->slumberMs : 0u, r->mask, r->ddrLevel, r->scanoutHz);
  else
    gDarkIdle.did("lit%s: slumber %u ms (the switch's), mask %u, DDR floor level %u, DDR %u MB/s held%s", r->undone ? " (entry undone)" : "",
                  r->slumberMs, r->mask, r->ddrLevel, r->ddrKbps / 1000, r->woke ? (r->wakeResult ? ", wake FAILED" : ", woken from slumber") : "");
  static uint32_t lines;
  if (++lines <= 8 || lines % 100 == 0)
    piano_a830_note("dark idle: %s: slumber %u ms, idle votes mask %u, DDR floor level %u (scan-out %u Hz), host DDR %u MB/s%s%s",
                    r->op == A830DarkEnter ? "display off" : "lit", r->slumberMs, r->mask, r->ddrLevel, r->scanoutHz, r->ddrKbps / 1000,
                    r->undone ? "; entry undone (the display came back)" : "",
                    r->woke ? (r->wakeResult ? "; the wake FAILED" : "; woken from slumber") : "");
}

// The panel's display power (NativeGopDisplay's piano-display-power, followed through its messages: package/include/PianoDisplayFollow.h),
// 2026-11-12: the mailbox server's display-off wait (board/PianoGpuIdle.h) and the DCVS screen rule's word (pagani_screen_state: read
// only with piano-screenoff bit 1, so nothing else changes without it). The callback runs in NativeGopDisplay's gated power change:
// it records, and at most wakes the mailbox server.
namespace {
void displayChanged(void *, int state)
{
  const bool off = state == pianodisplay::kOff;
  native_adreno_mailbox_display(off);
  const uint32_t before = __atomic_load_n(&pagani_screen_state, __ATOMIC_ACQUIRE);
  const uint32_t after = pianogpu::screenWord(before, off);
  if (before != after) {
    __atomic_store_n(&pagani_screen_state, after, __ATOMIC_RELEASE);
    adreno830_dark_kick();
  }
}
}  // namespace

extern "C" void adreno830_shutdown_watchdogs();

bool PianoA830::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  static bool started;
  if (started) return true;
  if (gLevel > 2) {
    started = true;
    piano_a830_note("piano-gpu=%u: unknown level (1 survey, 2 bring-up); nothing done", gLevel);
    return true;
  }
  gCeilingLock = IOLockAlloc();
  if (!gCeilingLock) {
    piano_a830_note("FAILED: no ceiling lock");
    return false;
  }
  gGpuKnobLock = IOLockAlloc();
  if (!gGpuKnobLock) {
    IOLockFree(gCeilingLock);
    gCeilingLock = nullptr;
    return false;
  }
  readGpuKnobs();
  started = true;
  piano_halt_set_gpu_shutdown(adreno830_shutdown_watchdogs);
  // Board parsing happens later on the bring-up thread; allocate before its first qualification record, under S10's own rule
  // (gpu/fullopp1b: the 7/607-only test here made every other top fail S10 with reason 12; A830QualificationTop.h).
  registerQual607(piano_a830_qualification_top() != 0);
  setProperty("piano-gpu-ceiling-clients", pianogpu::kCeilingClients, 32);   // docs/policy.md §5.3: one slot per caller
  gTraceGiven = PE_parse_boot_argn("piano-gpu-trace", &gTraceLevel, sizeof gTraceLevel);
  gTraceAvailable = gLevel >= 2 && (!gTraceGiven || gTraceLevel != 0);
  gTraceSync = gLevel >= 2 && gTraceGiven && gTraceLevel == 3;   // the driver gets 1 (PianoA830Board.cpp)
  const bool mailboxPoll = bootArg("piano-gpu-mailbox-poll", 0) == 1;
  const uint32_t mailboxDarkMs = pianogpu::clampDarkMs(bootArg("piano-gpu-mailbox-dark-ms", pianogpu::kMailboxDarkMsDefault));
  native_adreno_mailbox_pace(mailboxPoll, mailboxDarkMs);
  nanoseconds_to_absolutetime(10ull * 1000000000ull, &gRowEvery);
  setProperty("piano-gpu", gLevel, 32);
  gService = this;
  registerGpuRefusals();
  registerGpuPlaces();
  registerGpuMemoryLimit();
  registerGpuBoost();
  {
    uint32_t lowCap = bootArg("piano-gpu-lpm-cap", pianogpu::kLowCapDefaultMhz);
    if (!pianogpu::lowCapValid(lowCap)) {
      piano_a830_note("power policy: piano-gpu-lpm-cap=%u is not 0 or %u..%u MHz: off", lowCap, pianogpu::kLowCapMinMhz,
                      pianogpu::kLowCapMaxMhz);
      lowCap = 0;
    }
    __atomic_store_n(&gLowCapMhz, lowCap, __ATOMIC_RELEASE);
    registerGpuPowerPolicy();
    registerGpuKnobs();
    registerGpuIdleVotes();
    registerGpuIdleP1();
    piano_a830_note("power policy: the GPU's work drives its clock; Low Power's ceiling piano-gpu-lpm-cap=%u MHz; PianoThermal reports the "
                    "state; every other ceiling wins (machdep.piano_gpu_lpm_cap, machdep.piano_gpu_power_state)", lowCap);
  }
  registerGlSurfaceClient();
  registerGpuBusy();
  registerGpuFrames();
  registerGpuCpTiming();   // the CP-side timing of every framed submission (on by default)
  registerGpuPerfctr();    // the client performance counters (read only)
  registerGpuComputeHold();   // the connections' compute hold (W-396, read only)
  registerGpuTrace();      // the GPU's ring of the frame timeline (off by default)
  registerGpuLegacyBoard();
  // ext-inflight default 5 (2026-12-13): an installed boot admits five in-flight jobs per external range out of the box (the
  // qualified machdep.piano_gpu_ext_inflight=5); piano-gpu-ext-inflight=0..6 picks another depth, the sysctl still changes it live.
  __atomic_store_n(&adreno830_ext_inflight,
                   pianogpu::extInflightBoot(bootArg("piano-gpu-ext-inflight", pianogpu::kExtInflightDefault), Adreno830ExtInflightMax),
                   __ATOMIC_RELEASE);
  registerGpuGap();
  registerGpuCacheBatch();
  registerGpuPaged();
  registerGpuPt();   // GPU-PAGED P1
  // args governance: absent piano-gpu-boost is the installed 1 (machdep.piano_gpu_boost publishes the effective value); an
  // explicit 0 still keeps the boost off.
  gBoostArg = bootArg("piano-gpu-boost", 1) == 1 ? 1u : 0u;
  __atomic_store_n(&gBoostEnabled, gBoostArg, __ATOMIC_RELEASE);
  // piano_a830_note: start() runs before the line ring exists (gpu-boost342a lost these two through gpuLine).
  if (gBoostArg) piano_a830_note("boost: piano-gpu-boost=1: the input kexts and callPlatformFunction(\"piano-gpu-boost\") raise a floor "
                                 "under every ceiling (machdep.piano_gpu_boost)");
  if (pianogpu::presetArg(bootArgGetter, nullptr, gLevel, "piano-gpu-fullopp", 0) == 1) {
    registerGpuSweepCeiling();
    piano_a830_note("fullopp: piano-gpu-fullopp=1: Android's bin-2 curve on the R3b line (ANALYSIS gpu-fullopp); "
                    "machdep.piano_gpu_sweep_ceiling (root, test only) sets ceiling slot 2");
    // gpu/throttle1: the docked skin table by default (owner 2026-11-24 05:45), piano-gpu-skin-table=0 keeps Android's normal scene
    adreno830_set_skin_table(bootArg("piano-gpu-skin-table", 1) == 1 ? 1u : 0u);
    registerGpuThrottle();
    piano_a830_note("throttle: skin table %s (piano-gpu-skin-table, machdep.piano_gpu_skin_table), the hardware safety envelope "
                    "(table 3 docked; table 2 handheld only by machdep.piano_gpu_skin_profile=1) instead while PianoThermal's "
                    "machdep.piano_cpufreq_skin_policy reads 1; machdep.piano_gpu_state; "
                    "machdep.piano_gpu_limits (gpu-nolatch: the active limit, its reason, since, peak, next re-check); "
                    "android-curve preset %s (piano-gpu-android-curve)", adreno830_skin_table() ? "docked" : "android normal",
                    pianogpu::presetActive(bootArgGetter, nullptr, gLevel) ? "on (no GPU qualification argument given)" :
                    "off (the boot arguments give the GPU knobs)");
  }
  registerGpuRecovery();
  if (bootArg("piano-gpu-fault-test", 0) == 1) {
    registerGpuFaultTest();
    registerGpuFaultHold();
    piano_a830_note("fault test: piano-gpu-fault-test=1: machdep.piano_gpu_fault_test (root, test only) reports a hang to the recovery; "
                    "machdep.piano_gpu_fault_hold (root, a pid) stops the CP in that process's next job");
  }
  suspendConfigure(gLevel);
  if (gSuspendConfig.enabled) {
    // The platform sleep and wake actions (the host votes): installed from these properties when start() returns.
    setProperty("IOPlatformSleepAction", kActionPriority, 32);
    setProperty("IOPlatformWakeAction", kActionPriority, 32);
  }
  // The async line ring is not allocated yet: use the direct startup IOLog channel.
  piano_a830_note("GPU uses pageable BOs and on-demand page tables (machdep.piano_gpu_paged, machdep.piano_gpu_pt)");
  piano_a830_note("wire workers: piano-gpu-wire-workers=%u (GPU-PAGED P1b): user BOs of >= 1 MiB %s (machdep.piano_gpu_wire_workers, "
          "machdep.piano_gpu_wire)", unsigned(__atomic_load_n(&native_adreno_wire_workers, __ATOMIC_ACQUIRE)),
          __atomic_load_n(&native_adreno_wire_workers, __ATOMIC_ACQUIRE) ? "are wired as parts at the same time" : "are wired whole, as before");
  piano_a830_note("start: piano-gpu=%u (A830 chip %#x, k27 native kext, polled)", gLevel, 0x44050001u);
  if (gTraceSync) {
    gRing.stamp = static_cast<uint64_t *>(IOMallocZero(size_t(RingLines) * sizeof(uint64_t)));
    gPrintLock = IOLockAlloc();
    if (!gRing.stamp || !gPrintLock) {
      piano_a830_note("piano-gpu-trace=3: no memory for the stamps or the print lock; the trace stays asynchronous (as 1)");
      if (gRing.stamp) IOFree(gRing.stamp, size_t(RingLines) * sizeof(uint64_t));
      if (gPrintLock) IOLockFree(gPrintLock);
      gRing.stamp = nullptr;
      gPrintLock = nullptr;
      gTraceSync = 0;
    }
  }
  thread_t thread = nullptr;
  gRing.text = static_cast<char (*)[RingBytes]>(IOMallocZero(size_t(RingLines) * RingBytes));
  if (!gRing.text || kernel_thread_start(logger, nullptr, &thread) != KERN_SUCCESS) {
    piano_a830_note("FAILED: no line ring or logger thread (%u KiB); the trace stays off", RingLines * RingBytes / 1024);
    if (gRing.text) IOFree(gRing.text, size_t(RingLines) * RingBytes);
    gRing.text = nullptr;
    gTraceAvailable = false;
    gTraceSync = 0;
  } else {
    thread_deallocate(thread);
    gLoggerDark.start(pianodark::kSlotGpuLogger, [](void *) { loggerChanged(); }, nullptr);
    piano_a830_note("line ring %u x %u bytes, logger thread running (%s)%s", RingLines, RingBytes,
                    gTraceSync ? "polling every 1 ms" : "woken by lines and pending row deadlines",
                    gTraceSync ? "; piano-gpu-trace=3: each trace line printed before its access by the thread making it" : "");
  }
  thread = nullptr;
  if (kernel_thread_start(run, nullptr, &thread) != KERN_SUCCESS) {
    piano_a830_note("FAILED: no kernel thread");
    return true;
  }
  thread_deallocate(thread);
  const bool following = gDisplayFollow.start(displayChanged, nullptr);
  gDarkIdle.start(pianodark::kSlotGpu, darkIdleChanged, nullptr);   // piano-dark-idle bit 1 (machdep.piano_dark_idle)
  piano_a830_note("display power: %s; display off: the mailbox looked at every %u ms (piano-gpu-mailbox-dark-ms, 0: as lit)",
                  following ? "following NativeGopDisplay's messages" : "NOT followed (no notification)", mailboxPoll ? 0u : mailboxDarkMs);
  if (mailboxPoll)
    piano_a830_note("mailbox: polled as before (piano-gpu-mailbox-poll=1: 1 ms for a second after a request, else 16 ms)");
  else
    piano_a830_note("mailbox: a look every %u ms while its doorbell rings for the requests, else polled as before",
                    unsigned(pianogpu::kTrustedMs));
  // For the display's fence lookup, the thermal and power-profile ceilings and the LLCC island query (callPlatformFunction below).
  // At piano-gpu=1 too since 2026-11-11 (the island query): the fences answer NotReady and a ceiling waits for a DCVS that never starts.
  registerService();
  __atomic_store_n(&gStartDone, 1u, __ATOMIC_RELEASE);
  return true;
}

// The contract's two states (PianoPowerContract.h), once the GPU runs (suspendJoin: every image joins it, LEASE-FIX2): the work on a
// thread call, acknowledged when done. kOff marks the system sleep in the guard before anything else; kOn refreshes the guard and
// clears the marker after the suspend's own work.
IOReturn PianoA830::setPowerState(unsigned long state, IOService *)
{
  if (!gJoined) return pianopower::kAckNow;
  gPmTarget = state;
  if (gPmCall) {
    thread_call_enter(gPmCall);   // (one already queued takes the new target: IOPM never overlaps two changes of one driver)
    return kPmBudgetUs;
  }
  if (state == pianopower::kOff) systemSleepEnter();
  else systemSleepExit();
  return pianopower::kAckNow;
}

IOReturn PianoA830::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3,
                                         void *param4)
{
  if (functionName && functionName->isEqualTo("piano-gpu-qualification-display")) {
    adreno830_qualification_display(static_cast<const PianoGpuQualificationDisplay *>(param1));
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo("native-adreno-display-fence"))
    return native_adreno_display_fence(static_cast<pianodisplay::Fence *>(param1)) ? kIOReturnSuccess : kIOReturnNotReady;
  if (functionName && functionName->isEqualTo("native-adreno-display-lease"))
    return native_adreno_display_lease(static_cast<PianoDpuDirectRequest *>(param1),
                                      static_cast<pianodisplay::LeaseDiagnostic *>(param2)) ? kIOReturnSuccess : kIOReturnNotReady;
  if (functionName && functionName->isEqualTo("native-adreno-display-lease-current"))
    return native_adreno_display_lease_current(static_cast<OSObject *>(param1),nullptr) ? kIOReturnSuccess : kIOReturnNotReady;
  // Both display wait functions accept an optional completion cause in param3.
  if (functionName && functionName->isEqualTo("native-adreno-display-fence-watch")) {
    if (!param1 || !param2) return kIOReturnBadArgument;
    return native_adreno_display_fence_watch(*static_cast<const uint32_t *>(param1), *static_cast<const uint64_t *>(param2),
                                            static_cast<pianodisplay::FenceWake *>(param3));
  }
  // A frame a display waited for is done (PianoGpuFrame.h): the GPU's clock follows it.
  if (functionName && functionName->isEqualTo(kPianoGpuFrameFunction)) {
    if (!param1) return kIOReturnBadArgument;
    const auto *frame = static_cast<const PianoGpuFrame *>(param1);
    A830Fence *fence = A830Fence::instance();
    A830Run run{};
    if (!fence || !fence->ran(frame->fence, &run)) return kIOReturnNotReady;
    adreno830_dcvs_frame(a830AbsToNs(run.since), a830AbsToNs(run.done), a830AbsToNs(frame->wanted), a830AbsToNs(frame->period));
    return kIOReturnSuccess;
  }
  // The refresh a display programmed a frame for: param1 the GPU's fence of it, param2 when it has to be done, param3 the display's
  // period (monotonic ns; 0: the panel's). The GPU's clock follows it.
  if (functionName && functionName->isEqualTo("piano-gpu-fence-deadline")) {
    adreno830_dcvs_fence_deadline(uint32_t(uintptr_t(param1)), uint64_t(uintptr_t(param2)), uint64_t(uintptr_t(param3)));
    return kIOReturnSuccess;
  }
  // Per-surface GPU fence (NativeAdrenoSurfaceFence.h): param1 = uint64_t *firstPa of the scanout surface, param2 = the reply.
  // NotReady before S9, after a loss or while recovering; NativeAdrenoAbiFenceDiscarded for a page whose writer was given up.
  if (functionName && functionName->isEqualTo("native-adreno-surface-fences-v2")) {
    if (!param1 || !param2) return kIOReturnBadArgument;
    return native_adreno_surface_fences(*static_cast<const uint64_t *>(param1), static_cast<NativeAdrenoSurfaceFenceReply *>(param2));
  }
  // NativeGopDisplay admitted a swap with the IOSurface param1 on the lane param2; param1 null: the lane's chain ended (W-220).
  if (functionName && functionName->isEqualTo("native-adreno-scanout")) {
    NativeAdrenoSurfaceScanout(param1, uint32_t(uintptr_t(param2)));
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo("native-adreno-fence-sequence"))
    return native_adreno_fence_sequence(static_cast<uint64_t *>(param1), static_cast<uint64_t *>(param2))
        ? kIOReturnSuccess : kIOReturnNotReady;
  if (functionName && functionName->isEqualTo("native-adreno-fences")) {
    if (!param1 || !param2) return kIOReturnBadArgument;
    return native_adreno_fences(static_cast<uint32_t *>(param1), static_cast<uint32_t *>(param2)) ? kIOReturnSuccess : kIOReturnNotReady;
  }
  // gpu-gap A (20261130-ui-perf/ANALYSIS.md): NativeGopDisplay's fence wait on the completion event (param1 null: the
  // once-per-wait availability probe the caller samples; always there since the switch is gone, W-025).
  if (functionName && functionName->isEqualTo("native-adreno-fence-event-wait")) {
    if (!param1) return kIOReturnSuccess;
    return native_adreno_fence_event_wait(*static_cast<uint32_t *>(param1),
                                          param2 ? *static_cast<uint64_t *>(param2) : 0, static_cast<pianodisplay::FenceWake *>(param3));
  }
  // PianoThermal's passive trip (docs/drivers/thermal.md §10.5) and the power profile (PianoPolicy, docs/policy.md §5.3): a reversible
  // DCVS ceiling, param1 = kHz (0 clears), param2 = the caller's slot (null: 0, thermal; 1 the power profile; 2..3 free). The lowest
  // non-zero slot is the ceiling (PianoGpuCeiling.h, adreno830_dcvs_set_ceiling; one set before S10 applies when the DCVS starts). A line
  // per change of the ceiling in force, the first 8 then every 10th, 100th, ...
  if (functionName && functionName->isEqualTo("piano-gpu-ceiling"))
    return uintptr_t(param2) < pianogpu::kCeilingClients ? ceilingSet(uintptr_t(param2), uintptr_t(param1)) : kIOReturnBadArgument;
  // A boost floor (PianoGpuBoost.h; boost342 / GPU-DAILY.md): param1 0 = the input boost, 1..16 a GMU level, else MHz; param2 the
  // hold in ms (0 = the touch hold). From the input kexts and the CPU agent's boost policy; every ceiling still wins. Only with
  // piano-gpu-boost=1 (machdep.piano_gpu_boost switches it at run time); otherwise unsupported, so senders stop asking.
  // The power policy state from PianoThermal (param1: pianogpu::kPowerGovernor / kPowerFloor / kPowerLowCap; param2: the state of
  // charge + 1, 0 none; param3: 1 on battery; param4: pack heat/rung and optional knob column),
  // on a change and every 10 s. The charge and the supply select no clock here: only Low Power and the pack's rung set a ceiling.
  if (functionName && functionName->isEqualTo("piano-gpu-power-state")) {
    if (!pianogpu::powerStateValid(uintptr_t(param1))) return kIOReturnBadArgument;
    const uintptr_t pack = pianogpu::packFromPowerReport(uintptr_t(param4));
    const uintptr_t column = pianogpu::knobStateCode(uintptr_t(param4));
    if (uintptr_t(param2) > 101 || uintptr_t(param3) > 1 || !pianogpu::packReportValid(pack) || column > knobs::kStates)
      return kIOReturnBadArgument;
    pianoknobctl::Lock lock(gGpuKnobLock);
    const unsigned rung = unsigned(pack >> 2);
    const uint32_t packKhz = rung ? Adreno830FulloppMhz[pianogpu::packLevel(rung)] * 1000u : 0;
    const IOReturn result = ceilingSet(pianogpu::kCeilingPack, packKhz);
    if (result != kIOReturnSuccess) return result;
    __atomic_store_n(&gPowerState, uint32_t(uintptr_t(param1)), __ATOMIC_RELEASE);
    const bool changed = column && selectGpuKnobs(perf::PowerState(column - 1));
    powerPolicyApply("PianoThermal");
    if (changed) applyGpuLiveKnobs();
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo("piano-gpu-boost"))
    return gpuBoost(uintptr_t(param1), uintptr_t(param2), uintptr_t(param4));
  // PianoDpu publishes this consumer's mode in thread context, before fetch increases and after it stops.
  if (functionName && functionName->isEqualTo(pianopower::kDisplayDdrFunction))
    return adreno830_display_scanout(uint32_t(uintptr_t(param1))) == 0 ? kIOReturnSuccess : kIOReturnIOError;
  // PianoWifi (2026-12-03): param1 = kBps the WLAN chip's DMA needs from the DDR while its PCIe link is up, 0 at link-down. Android's
  // cnss holds memnoc_to_ddr for the same span; here the GPU's host words are the apps DRV's only DDR votes. Thread context.
  if (functionName && functionName->isEqualTo("piano-ddr-floor"))
    return adreno830_pcie_ddr_floor(uint32_t(uintptr_t(param1)));
  if (functionName && functionName->isEqualTo("piano-video-ddr-floor"))
    return adreno830_video_ddr_floor(uint32_t(uintptr_t(param1)));
  // NativeUfs (UfsVotes.h): param1 = kBps while commands are on the controller, 0 without any. Thread context.
  if (functionName && functionName->isEqualTo("piano-storage-ddr-floor"))
    return adreno830_storage_ddr_floor(uint32_t(uintptr_t(param1)));
  if (functionName && functionName->isEqualTo("piano-llcc-island-ready")) {
    if (!param1) return kIOReturnBadArgument;
    *static_cast<bool *>(param1) = islandReady();
    return kIOReturnSuccess;
  }
  // The system suspend's host votes (piano-gpu-suspend=1; LEASE-FIX2: not on the images that joined the tree without it - the GPU
  // stays up, its votes too): IOCPUSleepKernel's PreSleep and PostResume platform actions.
  if (functionName && functionName->isEqualTo("IOPlatformSleepAction")) {
    if (gJoined && gSuspendConfig.enabled) votesDown();
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo("IOPlatformWakeAction")) {
    if (gJoined && gSuspendConfig.enabled) votesUp("PostResume");
    return kIOReturnSuccess;
  }
  return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}

// ---- the macOS accelerator --------------------------------------------------------------------------------------------------------
// Metal's discovery (MTLIOAccelServiceGlobalContext) watches IOServiceMatching("IOAccelerator"); IOGPU's +[IOGPUMetalDevice
// registerAcceleratorService:] loads <MetalPluginName>.bundle from /Library/GPUBundles (trusted by gpu_bundle_find_trusted) and takes
// MetalPluginClassName if it subclasses IOGPUMetalDevice. Named after Apple's accelerator, as on iOS and in the VM, so sandbox profiles
// that name the class accept the plugin's open.
class AGXAccelerator : public IOAccelerator {
  OSDeclareDefaultStructors(AGXAccelerator)
public:
  bool start(IOService *provider) override;
  IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) override;
  OSObject *copyProperty(const OSSymbol *key) const override;
  OSObject *copyProperty(const OSString *key) const override;
  OSObject *copyProperty(const char *key) const override;
  bool serializeProperties(OSSerialize *s) const override;
private:
  void refreshPerformance() const;
};

OSDefineMetaClassAndStructors(AGXAccelerator, IOAccelerator)

// W-097 (NativeAdrenoUsage.h): PerformanceStatistics = {"Device Utilization %"}, SafeEjectGPU's getPercentUtilization (Activity
// Monitor's GPU %, its GPU History window and the per-process share). Refreshed by the reader that asks (copyProperty of the key,
// serializeProperties), at most every RefreshNs; the governor's busy over the reader's own interval. gUtilizationLock covers the
// checkpoint arithmetic only, never a registry call; nothing runs while nobody reads.
static IOLock *gUtilizationLock;
static nativeadrenousage::Utilization gUtilization;
static uint64_t gUtilizationAt;   // uptime ns of the last refresh (nativeadrenousage::Due)

bool AGXAccelerator::start(IOService *provider)
{
  if (!IOAccelerator::start(provider)) return false;
  // K15/K18 (CGL, the 70dd32ea re-land): the personality above also carries IOGLBundleName AppleMetalOpenGLRenderer /
  // IOGLESBundleName AppleMetalGLRenderer (Apple's own accelerator entry carries the pair). 27.3's CGL renderer discovery
  // (libGFXShared _gfxInitializeLibrary) reads IOGLBundleName on every IOAccelerator entry and skips the ones that lack it:
  // without it there are zero GL renderers and CGLChoosePixelFormat returns 0 pixel formats (VLC's caopengllayer and mpv's
  // vo=gpu stall). The named bundle is Apple's own binary (the gld* ABI), gated on our Metal device by frontend 0015's
  // caller-scoped Apple7 answer. piano-gpu-gl=0 removes both keys again: the A/B switch for a CGL client that trips the
  // renderer's next gate (gldCreateContext, the CGL-UNKNOWN-GPU.md watch item), reversible without a new image.
  const bool publishGl = bootArg("piano-gpu-gl", 1) != 0;
  if (!publishGl) {
    removeProperty("IOGLBundleName");
    removeProperty("IOGLESBundleName");
  }
  // The processes an XNU sandbox-grant patch would let open the user client (inert without one; NativeAdrenoPublish.h, macOS list).
  setProperty("NativeSandboxGrantProcess", NativeAdrenoSandboxGrantList);
  setProperty(NativeAdrenoGpuCoreCountKey, NativeAdrenoGpuCoreCount, 32);
  // W-648: the vendor and the name on the accelerator itself, as Apple's has them (NativeAdrenoPciIdentity.h: who reads them).
  setProperty(NativeAdrenoGpuModelKey, NativeAdrenoGpuModel);
  const NativeAdrenoPciBytes vendor = NativeAdrenoPciLe32(NativeAdrenoPciVendorQualcomm);
  if (OSData *data = OSData::withBytes(vendor.b, sizeof vendor.b)) {
    setProperty(NativeAdrenoPciVendorKey, data);
    data->release();
  }
  native_adreno_accelerator_start(this);   // before a client can open it; a failure is logged and refuses IOSurface imports only
  if (!gUtilizationLock) gUtilizationLock = IOLockAlloc();   // W-097: before any reader can see the service
  registerService();
  piano_a830_note("Metal accelerator AGXAccelerator on %s (MetalPluginName %s%s)", provider->getName(),
                  NATIVE_ADRENO_PLUGIN_NAME,
                  publishGl ? ", IOGLBundleName AppleMetalOpenGLRenderer" : ", CGL publication off (piano-gpu-gl=0)");
  return true;
}

IOReturn AGXAccelerator::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
  const unsigned limit = bootArg("piano-gpu-metal-opens", 0);   // connections ever granted to the plugin (0 = no limit)
  const IOReturn status = native_adreno_new_user_client(this, owningTask, securityID, type, properties, handler, limit);
  // Every Metal process opens twice (Turnip's enumeration, then its device) and a login session has a few dozen of them: the first 160
  // opens are logged (64 before 2026-11-11, which a session after login could use up); a refused GPU open also gets the publish
  // shell's "gpu open refused" line with its reason.
  static unsigned logged;
  if (logged < 160) {
    logged++;
    char name[20] = {};
    proc_selfname(name, sizeof name);
    uint64_t ns = 0;   // the uptime: the boot-time timeline's GUI milestones (docs/boot-time.md section 10), to the millisecond
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    piano_a830_note("%s opens the accelerator, type %#x: %#x (at %llu ms)", name, unsigned(type), status,
                    (unsigned long long)(ns / 1000000ull));
  }
  return status;
}

static void notePropertyRead(const char *key)
{
  native_adreno_note_property_read(key);
  static unsigned logged;
  if (key && !strcmp(key, "MetalPluginName") && logged < 96) {   // 32 before 2026-11-11 (a session after login reads more)
    logged++;
    char name[20] = {};
    proc_selfname(name, sizeof name);
    piano_a830_note("%s reads MetalPluginName", name);
  }
}

void AGXAccelerator::refreshPerformance() const
{
  uint64_t now = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &now);
  uint64_t busy[5];
  if (!gUtilizationLock || !nativeadrenousage::Due(&gUtilizationAt, now) || adreno830_dcvs_busy(busy)) return;   // no DCVS: no figure
  const uint32_t recent = PianoGpuLoad::recent(adreno830_dcvs_load(), now / nativeadrenousage::kMsNs).busyPermille;
  IOLockLock(gUtilizationLock);
  const uint32_t percent = gUtilization.sample(now, busy[0], recent);
  IOLockUnlock(gUtilizationLock);
  OSDictionary *stats = OSDictionary::withCapacity(1);
  OSNumber *number = OSNumber::withNumber((unsigned long long)percent, 64);
  if (stats && number && stats->setObject(nativeadrenousage::kDeviceUtilization, number))
    const_cast<AGXAccelerator *>(this)->setProperty(nativeadrenousage::kPerformanceStatistics, stats);
  OSSafeReleaseNULL(number);
  OSSafeReleaseNULL(stats);
}

OSObject *AGXAccelerator::copyProperty(const OSSymbol *key) const
{
  const char *name = key ? key->getCStringNoCopy() : nullptr;
  notePropertyRead(name);
  if (nativeadrenousage::keyIs(name, nativeadrenousage::kPerformanceStatistics)) refreshPerformance();
  return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const OSString *key) const
{
  const char *name = key ? key->getCStringNoCopy() : nullptr;
  notePropertyRead(name);
  if (nativeadrenousage::keyIs(name, nativeadrenousage::kPerformanceStatistics)) refreshPerformance();
  return IORegistryEntry::copyProperty(key);
}

OSObject *AGXAccelerator::copyProperty(const char *key) const
{
  notePropertyRead(key);
  if (nativeadrenousage::keyIs(key, nativeadrenousage::kPerformanceStatistics)) refreshPerformance();
  return IORegistryEntry::copyProperty(key);
}

bool AGXAccelerator::serializeProperties(OSSerialize *s) const
{
  refreshPerformance();
  return IOAccelerator::serializeProperties(s);
}
