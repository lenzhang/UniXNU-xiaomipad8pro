// SPDX-License-Identifier: BSD-2-Clause-Patent
// See PianoDevauth.h. The kernel glue of the devauth session, after UniXNU-sheng's ShengDevauthProbe.cpp (UPSTREAM), over this
// repository's own secure-call layer (PianoPower's Sm8750Scm.h), secure-call lock and partition reads.
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <string.h>
#include <sys/errno.h>
#define PIANO_SCM_LOCK_KERNEL 1
#include <PianoScmLock.h>
extern "C" {
#include "Sm8750Scm.h"
#include <PianoScmBridge.h>
#include "FatVolume.h"
#include "DevauthImage.h"
#include "DevauthSession.h"
// NativeUfs: whole 4 KiB blocks of a partition, and the RPMB unit, read only.
extern int native_ufs_part_find(const char *name, uint32_t *lun, uint64_t *first, uint64_t *blocks);
extern int native_ufs_part_read(uint32_t lun, uint64_t lba, uint32_t blocks, void *dst);
extern int native_ufs_rpmb_info(uint32_t *sectors512, uint32_t *framesPerCommand);
extern int native_ufs_rpmb_read(const uint8_t *request, void *answer, uint32_t frames);
}
#include "PianoDevauth.h"

using pianokeyboard::AuthService;
using pianokeyboard::authWipe;

namespace pianodevauth {
namespace {

constexpr uint32_t kFidInvoke = 0x72000602, kFidCallbackResponse = 0x72000601;   // trusted OS owner, service 6 (SMCINVOKE), yielding
constexpr uint32_t kRw = 2, kValue = 0;                                            // SMC argument types
constexpr uint32_t kPage = 4096, kOutBytes = 16 * 1024, kRpmbBytes = 24 * 1024, kScratchBytes = 4096;
constexpr uint32_t kImageLimit = 1024 * 1024, kMessageSlack = 1024;                // the loader's message around the image
constexpr uint64_t kMasks[] = {0xfffff000ull, 0xfffffffff000ull};                  // below 4 GiB first
constexpr unsigned kImageTries = 20, kImagePauseMs = 500;
// The longest one secure call may take after it got the lock, its wait-queue sleeps included; then the service ends for this start and
// its buffers stay. HyperOS's midevauthd loads the application and answers both steps of a cover in 1.1 s, 0.61 s for the longer one,
// many calls each (measured, logcat of 2026-11-20); UniXNU-sheng gives up a call asleep for 5 s.
constexpr uint32_t kCallLimitUs = 5 * 1000 * 1000;
constexpr uint32_t kMaxSleepMs = 1000;                                             // a longer sleep that QTEE asks for sleeps this long

void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void say(const char *fmt, ...)
{
  char line[240];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoKeyboard: devauth: %s\n", line);
}

uint64_t nowUs(void *)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}
void sleepUs(void *, uint32_t us) { if (us >= 1000) IOSleep(us / 1000); else IODelay(us); }

#ifdef PIANO_DEVAUTH_HOST   // tests/devauth_service_host.cpp: no cache maintenance outside the kernel, but the calls are checked
void toPoc(const void *start, size_t length) { hostToPoc(start, length); }
#else
void toPoc(const void *start, size_t length)   // clean and invalidate
{
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15);
  __asm__ volatile("dsb sy" ::: "memory");
  for (uintptr_t a = reinterpret_cast<uintptr_t>(start) & ~(line - 1); a < reinterpret_cast<uintptr_t>(start) + length; a += line)
    __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
  __asm__ volatile("dsb sy" ::: "memory");
}
#endif

// ---- what a session needs ----
// All of it is allocated when a cover first asks for a token: the kernel collection has little room left for the kexts' own data
// (tooling/kc/check-kexts-fit.py), and a tablet without such a cover needs none of this.
struct Shared { IOBufferMemoryDescriptor *memory; uint8_t *va; uint64_t pa; uint32_t bytes; };   // memory the secure world sees
enum { kIn, kOut, kRpmb, kSharedCount };
struct Work {
  Sm8750Scm scm;
  piano_devauth session;
  Shared shared[kSharedCount];         // once the secure world has seen a buffer it stays for good
  uint8_t *requests;                   // PIANO_RPMB_REQUESTS bytes for the listener (DevauthRpmb.h), while a session lives
  uint32_t parked, abandoned;          // wait-queue sleeps and calls given up; written by the thread, published under gLock
  uint32_t rpmbSectors, rpmbFrames;    // the RPMB unit, asked for once: devauth's listener wants it before every read
  char text[384];                      // scmLog's, serialized by the secure-call lock
};
Work *gWork;   // made by the first thread, never freed: with a session that failed it still names the buffers that must stay
// IOMallocType never returns null up to this size: IOMallocTypeImpl (iokit/Kernel/IOLib.cpp:1170) allocates with Z_WAITOK | Z_NOFAIL
// unless the type comes from the VM, above KALLOC_SAFE_ALLOC_SIZE (osfmk/kern/kalloc.h:80).
constexpr size_t kSafeAlloc = 16 * 1024;
static_assert(sizeof(Work) <= kSafeAlloc, "IOMallocType may return null above KALLOC_SAFE_ALLOC_SIZE");

// ---- secure calls: this kext's only user of them is the service's thread ----
PIANO_SCM_KERNEL_LOCK(gScmShared, PianoScmTagKeyboard, "PianoKeyboard");
void scmLock(void *) { piano_scm_kernel_take(&gScmShared); }
int scmTryLock(void *) { return piano_scm_kernel_try(&gScmShared); }
void scmUnlock(void *) { piano_scm_kernel_give(&gScmShared); }
void scmAlive(void *) { piano_scm_lock_beat(&gScmShared.lock); }
void scmLog(void *, const char *event, const Sm8750SmcResult *r)
{
  Sm8750ScmFormatEvent(gWork->text, sizeof gWork->text, event, r);
  IOLog("PianoKeyboard: devauth: %s\n", gWork->text);
}
const Sm8750ScmOps kScmOps = {nullptr, Sm8750ScmSmcInstruction, nowUs, sleepUs, scmLock, scmUnlock, nullptr, nullptr, scmLog, scmAlive};

// ---- memory shared with the secure world ----
bool allocate(Shared &s, uint32_t bytes)
{
  for (uint64_t mask : kMasks) {
    IOBufferMemoryDescriptor *m = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(  // PIANOMEM-CONTIG: QTEE reads and writes each message buffer, and maps the listener's, by one physical address and size.
        kernel_task, (IOOptionBits)kIODirectionInOut | (IOOptionBits)kIOMemoryPhysicallyContiguous, bytes, mask);
    if (!m) continue;
    if (m->prepare() != kIOReturnSuccess) { m->release(); continue; }
    IOByteCount length = 0;
    const uint64_t pa = m->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    uint8_t *va = static_cast<uint8_t *>(m->getBytesNoCopy());
    if (!pa || (pa & (kPage - 1)) || length < bytes || !va) { m->complete(); m->release(); continue; }
    bzero(va, bytes);
    toPoc(va, bytes);
    s = {m, va, pa, bytes};
    return true;
  }
  return false;
}
void release(Shared &s)   // only before the secure world was told of it
{
  if (s.memory) { s.memory->complete(); s.memory->release(); }
  s = {};
}
void releaseAll() { for (Shared &s : gWork->shared) release(s); }
// When the session is over or never began: QTEE calls back only from a call of ours. Always before setState, since after "off" the next
// thread may already be at work.
void freeRequests()
{
  if (gWork->requests) IOFreeData(gWork->requests, PIANO_RPMB_REQUESTS);
  gWork->requests = nullptr;
}

// ---- the session's transport, storage and clock ----
void countCall(const Sm8750SmcResult &r, Sm8750ScmStatus status)
{
  gWork->parked += r.waitq;
  if (status != Sm8750ScmTimeout) return;
  ++gWork->abandoned;
  say("a secure call did not end in %u s (%u SMCs, %u interrupted, %u wait-queue sleeps, x0 %lld, wait queue %u, call %#x): given up until "
      "the next restart", kCallLimitUs / 1000000, r.calls, r.interrupted, r.waitq, (long long)r.x0, r.wq_ctx, r.call_ctx);
}
int teeCall(void *, int callbackResponse, uint64_t *type, int64_t *result)
{
  const Shared &in = gWork->shared[kIn], &out = gWork->shared[kOut];
  const uint64_t invoke[4] = {in.pa, in.bytes, out.pa, out.bytes}, answer[4] = {out.pa, out.bytes, 0, 0};
  for (const Shared &s : gWork->shared) toPoc(s.va, s.bytes);
  Sm8750SmcResult r = {};
  const Sm8750ScmStatus status = callbackResponse
      ? Sm8750ScmCall(&gWork->scm, kFidCallbackResponse, SM8750_SCM_ARGS(2, kRw, kValue, 0, 0), answer, &r)
      : Sm8750ScmCall(&gWork->scm, kFidInvoke, SM8750_SCM_ARGS(4, kRw, kValue, kRw, kValue), invoke, &r);
  for (const Shared &s : gWork->shared) toPoc(s.va, s.bytes);
  countCall(r, status);
  if (status == Sm8750ScmTimeout) return -ETIMEDOUT;
  if (status != Sm8750ScmOk) return r.x0 < 0 && r.x0 >= INT32_MIN ? int(r.x0) : -EIO;
  *type = r.x1;
  *result = int64_t(r.x2);
  return 0;
}
int rpmbInfo(void *, uint32_t *sectors512, uint32_t *framesPerCommand)
{
  if (!gWork->rpmbSectors && native_ufs_rpmb_info(&gWork->rpmbSectors, &gWork->rpmbFrames)) {
    gWork->rpmbSectors = 0;
    return -EIO;
  }
  *sectors512 = gWork->rpmbSectors;
  *framesPerCommand = gWork->rpmbFrames;
  return 0;
}
int rpmbRead(void *, const uint8_t request[PIANO_RPMB_FRAME], uint8_t *to, uint32_t frames)
{
  return native_ufs_rpmb_read(request, to, frames) ? -EIO : 0;
}
void sleepMs(void *, uint32_t ms) { IOSleep(ms < kMaxSleepMs ? ms : kMaxSleepMs); }

// ---- the firmware partition ----
struct Partition { uint32_t lun; uint64_t first, cached; bool failed; uint8_t block[kPage]; };   // failed: a read of it did
int partitionRead(void *context, uint64_t offset, void *to, size_t length)
{
  Partition *p = static_cast<Partition *>(context);
  uint8_t *out = static_cast<uint8_t *>(to);
  while (length) {
    const uint64_t lba = offset / kPage;
    const size_t within = offset % kPage, take = kPage - within < length ? kPage - within : length;
    if (p->cached != lba) {
      p->cached = UINT64_MAX;
      if (!native_ufs_part_read(p->lun, p->first + lba, 1, p->block)) { p->failed = true; return EIO; }
      p->cached = lba;
    }
    memcpy(out, p->block + within, take);
    out += take;
    offset += take;
    length -= take;
  }
  return 0;
}

struct Reader { Partition partition; FatVolume volume; piano_devauth_image image; uint8_t scratch[kScratchBytes]; };
static_assert(sizeof(Reader) <= kSafeAlloc, "IOMallocType may return null above KALLOC_SAFE_ALLOC_SIZE");
// The application's bytes, from the first of the two firmware partitions that has it. The caller frees *elf (*bytes long). Without
// it: DevauthImageRead when a partition could not be read or memory was short (a later try may do better), else what is wrong with the
// file that is there, else DevauthImageMissing: every partition there is was read and has none.
int readImage(uint8_t **elf, uint32_t *bytes)
{
  Reader *r = IOMallocType(Reader);
  bool found = false, unread = false;
  int refused = DevauthImageOk, rc = DevauthImageOk;
  static const char *const names[] = {"modem_a", "modem_b"};
  for (const char *name : names) {
    uint64_t blocks = 0;
    if (!native_ufs_part_find(name, &r->partition.lun, &r->partition.first, &blocks)) continue;
    found = true;
    r->partition.cached = UINT64_MAX;
    r->partition.failed = false;
    rc = fat_mount(&r->volume, blocks * kPage, partitionRead, &r->partition)
             ? int(DevauthImageMissing)   // read, and not a FAT volume: an empty slot
             : piano_devauth_image_open(&r->image, &r->volume, r->scratch, sizeof r->scratch, kImageLimit);
    if (!rc) {
      *bytes = r->image.bytes;
      *elf = static_cast<uint8_t *>(IOMallocData(*bytes));
      rc = *elf ? piano_devauth_image_read(&r->image, *elf) : DevauthImageRead;
      if (rc && *elf) IOFreeData(*elf, *bytes);
      if (rc) *elf = nullptr;
    }
    if (!rc) { say("application read from %s (%u bytes)", name, *bytes); break; }
    if (rc == DevauthImageRead || r->partition.failed) unread = true;   // whatever the readers above made of it
    else if (rc != DevauthImageMissing) refused = rc;
  }
  IOFreeType(r, Reader);
  if (*elf) return DevauthImageOk;
  return unread || !found ? int(DevauthImageRead) : refused ? refused : int(DevauthImageMissing);
}

// ---- what the driver sees ----
struct Request { uint32_t round; uint8_t uid[16], challenge[16]; };
struct Answer { uint32_t round; bool ok; uint8_t token[16]; };
IOLock *gLock;
Status gStatus = {AuthService::off, Step::none, 0, 0, 0, 0, -2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};   // under gLock, as all below
Request gRequest;
Answer gAnswer;
bool gHaveRequest, gHaveAnswer;
void (*gWake)(void *);
void *gWakeContext;

void step(Step s)
{
  IOLockLock(gLock);
  gStatus.step = s;
  IOLockUnlock(gLock);
}
void publish()   // the session's counters
{
  const piano_devauth &d = gWork->session;
  IOLockLock(gLock);
  gStatus.callbacks = d.qtee.callbacks;
  gStatus.rpmbReads = d.rpmb_stats.reads;
  gStatus.rpmbWrites = d.rpmb_stats.writes;
  gStatus.rpmbErrors = d.rpmb_stats.errors;
  gStatus.tokens = d.tokens;
  gStatus.failures = d.token_failures;
  gStatus.parked = gWork->parked;
  gStatus.abandoned = gWork->abandoned;
  gStatus.failedStep = d.failed_step;
  gStatus.result = d.last_result;
  gStatus.scm = d.last_scm;
  IOLockUnlock(gLock);
}
void setState(AuthService s, int32_t rc)
{
  IOLockLock(gLock);
  gStatus.state = s;
  gStatus.rc = rc;
  if (s != AuthService::ready) {
    authWipe(&gRequest, sizeof gRequest);
    gHaveRequest = false;
  }
  IOLockUnlock(gLock);
  gWake(gWakeContext);
}

// ---- the thread's steps. True: go on. False: setState has been called ----
bool probe()
{
  step(Step::probe);
  // As Qualcomm's driver: with a firmware that tells of its wait queues, a sleeping object call does not keep other callers out. One
  // queue would not do: another caller's call may have to sleep as well.
  uint32_t queues = 0, intid = 0;
  if (Sm8750ScmWaitqInfo(&gWork->scm, &queues, &intid, nullptr) != Sm8750ScmOk) queues = 0;
  Sm8750ScmSetLimit(&gWork->scm, kCallLimitUs, queues >= 2 ? scmTryLock : nullptr);
  IOLockLock(gLock);
  gStatus.queues = queues;
  IOLockUnlock(gLock);
  const uint64_t none[4] = {0, 0, 0, 0};
  Sm8750SmcResult r = {};
  const Sm8750ScmStatus status = Sm8750ScmCall(&gWork->scm, kFidInvoke, SM8750_SCM_ARGS(4, kRw, kValue, kRw, kValue), none, &r);
  if (int32_t(r.x0) != -1 && (status == Sm8750ScmOk || status == Sm8750ScmError)) return true;   // any answer but "no such call"
  countCall(r, status);
  publish();
  say("QTEE does not take object calls (status %d, x0 %lld): no token", int(status), (long long)r.x0);
  setState(AuthService::failed, -ENOTSUP);
  return false;
}

bool image(uint8_t **elf, uint32_t *bytes)
{
  step(Step::image);
  int rc = 0;
  for (unsigned i = 0; i < kImageTries; ++i) {
    if (i) IOSleep(kImagePauseMs);
    rc = readImage(elf, bytes);
    if (rc != DevauthImageRead) break;   // read, or not something a later try changes
  }
  if (!rc) {
    IOLockLock(gLock);
    gStatus.imageBytes = *bytes;
    IOLockUnlock(gLock);
    return true;
  }
  say("the application cannot be read from modem_a or modem_b (%d: %s): no token", rc,
      rc == DevauthImageMissing ? "no image/devauth" : rc == DevauthImageRead ? "read error" : rc == DevauthImageTooBig ? "too big" : "format");
  // Nothing of the secure world was touched: after a read error the cover's next request may try again.
  setState(rc == DevauthImageRead ? AuthService::off : AuthService::failed, rc);
  return false;
}

bool memory(uint32_t imageBytes)
{
  step(Step::memory);
  const uint32_t in = (imageBytes + kMessageSlack + kPage - 1) & ~(kPage - 1);
  Shared *const shared = gWork->shared;
  gWork->requests = static_cast<uint8_t *>(IOMallocData(PIANO_RPMB_REQUESTS));
  if (!gWork->requests || !allocate(shared[kIn], in) || !allocate(shared[kOut], kOutBytes) || !allocate(shared[kRpmb], kRpmbBytes)) {
    releaseAll();
    say("%s for the messages (%u, %u and %u bytes)", gWork->requests ? "no contiguous memory" : "no memory", in, kOutBytes, kRpmbBytes);
    freeRequests();
    setState(AuthService::off, -ENOMEM);
    return false;
  }
  step(Step::bridge);
  Sm8750SmcResult r = {};
  uint64_t handle = 0;
  int made = 0;
  piano_scm_kernel_take(&gScmShared);   // no call that names a buffer may run between the enable and the word that tells of it
  const int bridges = piano_scm_bridge_enable(&gWork->scm, &sm8750_scm_bridged, &r);
  if (bridges >= 0) for (const Shared &s : gWork->shared) if (!made) made = piano_scm_bridge_begin(&gWork->scm, &sm8750_scm_bridged, s.pa, s.bytes, &handle);
  piano_scm_kernel_give(&gScmShared);
  IOLockLock(gLock);
  gStatus.bridges = bridges;
  IOLockUnlock(gLock);
  say("SHM bridges %s (x0 %lld, x1 %llu)%s", bridges > 0 ? "on" : bridges ? "NOT turned on" : "not used by this firmware", (long long)r.x0,
      (unsigned long long)r.x1, made ? "; one of the buffers was refused: no token" : bridges < 0 ? ": no token" : "");
  if (bridges < 0) {   // refused or no answer: no buffer may be named to the secure world, and none has been
    countCall(r, Sm8750ScmStatus(r.status));
    releaseAll();
    freeRequests();
    publish();
    setState(AuthService::failed, -EPERM);
    return false;
  }
  if (!made) return true;
  freeRequests();
  setState(AuthService::failed, -EPERM);   // the buffers stay: the bridges that were made name them
  return false;
}

bool failedSession(const char *what, int rc)
{
  publish();
  const piano_devauth &d = gWork->session;
  say("%s FAILED: rc %d, step %u, result %d (%#x), scm %d, %u callbacks, RPMB %u reads, %u writes refused, %u errors", what, rc,
      unsigned(d.failed_step), d.last_result, unsigned(d.last_result), d.last_scm, d.qtee.callbacks, d.rpmb_stats.reads, d.rpmb_stats.writes,
      d.rpmb_stats.errors);
  if (d.probe_tried)
    say("listener %#x, UEFI's other one: result %d, scm %d%s", PIANO_DEVAUTH_PROBE_LISTENER, d.probe_result, d.probe_scm,
        d.last_result != PIANO_DEVAUTH_BUSY || d.probe_scm        ? ""
        : d.probe_result == PIANO_DEVAUTH_BUSY ? ": the start code (FD) kept its listeners, it needs an update"
        : !d.probe_result                      ? ": free, so not UEFI but something else holds 0x2000"
                                               : "");
  const unsigned n = d.qtee.callbacks < QTEE_CALLBACK_LOG ? d.qtee.callbacks : QTEE_CALLBACK_LOG;
  for (unsigned i = 0; i < n; ++i) {
    const qtee_callback_record &c = d.qtee.log[i];
    say("callback %u: object %x op %x counts %x answer %d", i + 1, c.cxt, c.op, c.counts, c.answer);
  }
  freeRequests();
  setState(AuthService::failed, rc);
  return false;
}

bool session(const uint8_t *elf, uint32_t bytes)
{
  step(Step::session);
  piano_devauth &d = gWork->session;
  d.qtee.in = gWork->shared[kIn].va;
  d.qtee.in_size = gWork->shared[kIn].bytes;
  d.qtee.out = gWork->shared[kOut].va;
  d.qtee.out_size = gWork->shared[kOut].bytes;
  d.qtee.smc = teeCall;
  d.storage = {nullptr, rpmbInfo, rpmbRead, gWork->requests, PIANO_RPMB_REQUESTS};
  d.rpmb = gWork->shared[kRpmb].va;
  d.rpmb_size = gWork->shared[kRpmb].bytes;
  d.rpmb_pa = gWork->shared[kRpmb].pa;
  d.sleep_ms = sleepMs;
  piano_devauth_init(&d);
  const uint64_t began = nowUs(nullptr);
  int rc = piano_devauth_open(&d);
  if (rc) return failedSession("session", rc);
  step(Step::load);
  rc = piano_devauth_load(&d, elf, bytes);
  if (rc) return failedSession("application load", rc);
  publish();
  say("ready in %llu ms: application loaded, %u callbacks, RPMB %u reads, %u writes refused, %u errors",
      (unsigned long long)(nowUs(nullptr) - began) / 1000, d.qtee.callbacks, d.rpmb_stats.reads, d.rpmb_stats.writes, d.rpmb_stats.errors);
  return true;
}

void serve()
{
  step(Step::serving);
  setState(AuthService::ready, 0);
  for (;;) {
    Request r;
    IOLockLock(gLock);
    while (!gHaveRequest) IOLockSleep(gLock, &gHaveRequest, THREAD_UNINT);
    r = gRequest;
    authWipe(&gRequest, sizeof gRequest);
    gHaveRequest = false;
    IOLockUnlock(gLock);
    Answer a = {r.round, false, {}};
    const uint64_t began = nowUs(nullptr);
    const int rc = piano_devauth_token(&gWork->session, r.uid, r.challenge, a.token);
    const uint32_t ms = uint32_t((nowUs(nullptr) - began) / 1000);
    authWipe(&r, sizeof r);
    a.ok = !rc;
    IOLockLock(gLock);
    gAnswer = a;
    gHaveAnswer = true;
    gStatus.lastMs = ms;
    IOLockUnlock(gLock);
    authWipe(&a, sizeof a);
    if (rc && gWork->session.stage != DevauthLoaded) {   // a secure call failed: QTEE's state is not known, the session is over
      failedSession("token", rc);
      return;
    }
    publish();
    const piano_devauth &d = gWork->session;
    if (rc) say("token refused: rc %d, result %d (%#x), %u ms", rc, d.last_result, unsigned(d.last_result), ms);
    else say("token %u made in %u ms (RPMB %u reads, %u writes refused, %u errors)", d.tokens, ms, d.rpmb_stats.reads,
             d.rpmb_stats.writes, d.rpmb_stats.errors);
    gWake(gWakeContext);
  }
}

void threadMain(void *, wait_result_t)
{
  thread_set_thread_name(current_thread(), "PianoKeyboard devauth");
  if (!gWork) {
    gWork = IOMallocType(Work);
    memset(static_cast<void *>(gWork), 0, sizeof *gWork);   // it starts as the static object it was: nothing says the kernel clears it
    Sm8750ScmInit(&gWork->scm, &kScmOps);
  }
  uint8_t *elf = nullptr;
  uint32_t bytes = 0;
  bool ready = false;
  if (probe() && image(&elf, &bytes)) {
    ready = memory(bytes) && session(elf, bytes);
    IOFreeData(elf, bytes);
  }
  if (ready) serve();
}
}  // namespace

const char *stepName(Step s)
{
  switch (s) {
  case Step::none: return "none";
  case Step::probe: return "probe";
  case Step::image: return "image";
  case Step::memory: return "memory";
  case Step::bridge: return "bridge";
  case Step::session: return "session";
  case Step::load: return "load";
  case Step::serving: return "serving";
  }
  return "?";
}

// The keyboard's worker is the only caller of start, submit and take.
bool start(void (*wake)(void *), void *context)
{
  if (!gLock && !(gLock = IOLockAlloc())) return false;
  IOLockLock(gLock);
  const bool off = gStatus.state == AuthService::off;
  if (off) {
    gStatus.state = AuthService::starting;
    gWake = wake;
    gWakeContext = context;
  }
  IOLockUnlock(gLock);
  if (!off) return true;
  thread_t thread = THREAD_NULL;
  if (kernel_thread_start(threadMain, nullptr, &thread) == KERN_SUCCESS) {
    thread_deallocate(thread);
    return true;
  }
  IOLockLock(gLock);
  gStatus.state = AuthService::off;
  IOLockUnlock(gLock);
  return false;
}

Status status()
{
  if (!gLock) return gStatus;
  IOLockLock(gLock);
  const Status s = gStatus;
  IOLockUnlock(gLock);
  return s;
}
AuthService state() { return status().state; }

bool submit(uint32_t round, const uint8_t uid[16], const uint8_t challenge[16])
{
  if (!gLock) return false;
  IOLockLock(gLock);
  const bool ready = gStatus.state == AuthService::ready;
  if (ready) {
    gRequest.round = round;
    memcpy(gRequest.uid, uid, sizeof gRequest.uid);
    memcpy(gRequest.challenge, challenge, sizeof gRequest.challenge);
    gHaveRequest = true;
    IOLockWakeup(gLock, &gHaveRequest, true);
  }
  IOLockUnlock(gLock);
  return ready;
}

bool take(uint32_t *round, bool *ok, uint8_t token[16])
{
  if (!gLock) return false;
  IOLockLock(gLock);
  const bool have = gHaveAnswer;
  if (have) {
    *round = gAnswer.round;
    *ok = gAnswer.ok;
    memcpy(token, gAnswer.token, sizeof gAnswer.token);
    authWipe(&gAnswer, sizeof gAnswer);
    gHaveAnswer = false;
  }
  IOLockUnlock(gLock);
  return have;
}

}  // namespace pianodevauth

// Shared read-only accessor so PianoFingerprint can serve QTEE's single 0x2000 RPMB listener
// callbacks during its own SMCInvoke calls when PianoKeyboard has already registered 0x2000.
extern "C" int piano_devauth_rpmb_buffer(uint8_t **va, uint64_t *pa, uint32_t *size)
{
  using namespace pianodevauth;
  if (!va || !pa || !size) return -1;
  if (!gWork || !gWork->shared[kRpmb].va || !gWork->shared[kRpmb].pa || !gWork->shared[kRpmb].bytes)
    return -1;
  if (gWork->session.stage < DevauthListener) return -1;
  *va = gWork->shared[kRpmb].va;
  *pa = gWork->shared[kRpmb].pa;
  *size = gWork->shared[kRpmb].bytes;
  return 0;
}
