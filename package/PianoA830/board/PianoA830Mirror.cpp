// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// W-663: a service with the name and the one method of Apple's scaler (AppleM2ScalerCSCDriver). WindowServer copies the picture of every
// mirrored display through IOSurfaceAccelerator, and without that service it ends, and the desktop session with it. The copies are the
// GPU's (adreno830/A830Mirror.h). Adapted from yzddmr6/onepluspad-2pro-macos f446e348, drivers/soc/gpu/Sm8750Gpu/board/Sm8750Mirror.h
// (UPSTREAM). Ours: requests without a callback, the idle connection's memory, our connection to the GPU.
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <string.h>
#include <sys/kernel_types.h>

#include "A830Mirror.h"
#include "NativeAdrenoSurfaceSync.h"
#include "PianoA830.h"

extern "C" {
proc_t current_proc(void);
int csproc_get_platform_binary(proc_t);
const char *cs_identity_get(proc_t);
}

// IOSurface.kext, as in NativeGopDisplay::framePixels.
uint32_t mirrorPixelFormat(const OSObject *) __asm("__ZNK9IOSurface14getPixelFormatEv");
uint64_t mirrorWidth(const OSObject *) __asm("__ZNK9IOSurface8getWidthEv");
uint64_t mirrorHeight(const OSObject *) __asm("__ZNK9IOSurface9getHeightEv");
uint64_t mirrorBase(const OSObject *) __asm("__ZNK9IOSurface13getBaseOffsetEv");
uint64_t mirrorPitch(const OSObject *) __asm("__ZNK9IOSurface14getBytesPerRowEv");
uint32_t mirrorPlanes(const OSObject *) __asm("__ZNK9IOSurface13getPlaneCountEv");
uint64_t mirrorPlaneOffset(const OSObject *, uint32_t) __asm("__ZNK9IOSurface14getPlaneOffsetEj");
uint64_t mirrorPlanePitch(const OSObject *, uint32_t) __asm("__ZNK9IOSurface19getPlaneBytesPerRowEj");
uint64_t mirrorPlaneWidth(const OSObject *, uint32_t) __asm("__ZNK9IOSurface13getPlaneWidthEj");
uint64_t mirrorPlaneHeight(const OSObject *, uint32_t) __asm("__ZNK9IOSurface14getPlaneHeightEj");
uint64_t mirrorElementBytes(const OSObject *, uint32_t) __asm("__ZNK9IOSurface23getPlaneBytesPerElementEj");
uint32_t mirrorElementWidth(const OSObject *, uint32_t) __asm("__ZNK9IOSurface20getPlaneElementWidthEj");
uint32_t mirrorElementHeight(const OSObject *, uint32_t) __asm("__ZNK9IOSurface21getPlaneElementHeightEj");
uint32_t mirrorCompression(const OSObject *, uint32_t) __asm("__ZNK9IOSurface25getCompressionTypeOfPlaneEj");
uint64_t mirrorStart(const OSObject *) __asm("__ZNK9IOSurface14getAllocOffsetEv");
uint64_t mirrorBytes(const OSObject *) __asm("__ZNK9IOSurface12getAllocSizeEv");
IOMemoryDescriptor *mirrorMemory(const OSObject *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");

OSObject *mirrorEvent(task_t, uint32_t port) __asm("__ZN20IOSurfaceSharedEvent14retainFromTaskEP4taskj");
bool mirrorEventWait(OSObject *, unsigned long long value, unsigned long long deadline) __asm("__ZN20IOSurfaceSharedEvent13waitCompletedEyy");
void mirrorEventSignal(OSObject *, unsigned long long value) __asm("__ZN20IOSurfaceSharedEvent15signalCompletedEy");

static __attribute__((noinline)) const char *mirrorLookUp(MirrorSurface &s, task_t task, uint32_t id, uint32_t width, uint32_t height,
                                                          bool tiles)
{
  OSObject *o = s.object = static_cast<OSObject *>(NativeAdrenoSurfaceLookUp(id, task));
  if (!o) return "no such surface";
  s.id = id;
  s.memory = mirrorMemory(o);
  if (!s.memory) return "a surface's memory";
  MirrorFacts f{};
  f.format = mirrorPixelFormat(o);
  f.width = mirrorWidth(o);
  f.height = mirrorHeight(o);
  f.base = mirrorBase(o);
  f.pitch = mirrorPitch(o);
  f.start = mirrorStart(o);
  f.bytes = mirrorBytes(o);
  f.memoryBytes = s.memory->getLength();
  f.planes = mirrorPlanes(o);
  if (f.planes == 1) {
    f.compression = mirrorCompression(o, 0);
    f.planeOffset = mirrorPlaneOffset(o, 0);
    f.planePitch = mirrorPlanePitch(o, 0);
    f.planeWidth = mirrorPlaneWidth(o, 0);
    f.planeHeight = mirrorPlaneHeight(o, 0);
    f.elementBytes = mirrorElementBytes(o, 0);
    f.elementWidth = mirrorElementWidth(o, 0);
    f.elementHeight = mirrorElementHeight(o, 0);
  }
  return mirrorPlace(s, f, width, height, tiles);
}

static struct {
  uint64_t copied, failed, refused;
  const char *reason; // of the last refusal
} gMirror;

// WindowServer publishes the destination as soon as a request returns (CA::WindowServer::VirtualDisplay::clone_update). Its readers wait in
// the GPU driver for the jobs in line by then, so the request puts the picture there, and a thread waits for it and tells. Surfaces with
// shared events have those to wait for: the source may only be drawn after the request, which the thread then sends once its events came.
// The class has this name because WindowServer's sandbox lets it open clients whose class begins with IOSurface, not one of Apple's scaler
// under another name.
class IOSurfaceScalerClient final : public IOUserClient {
  OSDeclareFinalStructors(IOSurfaceScalerClient)
  task_t owner = nullptr; // until the client is closed
  IOLock *lock = nullptr;
  mach_port_t port = MACH_PORT_NULL; // once registered, until the client is freed
  MirrorJob *jobs = nullptr; // the first one is being done
  bool keeps = false; // the GPU connection has surfaces that nobody may ask for again
  A830Mirror gpu;
  static void entry(void *self, wait_result_t) { static_cast<IOSurfaceScalerClient *>(self)->work(); }
  void work();
  void idle();
  const char *look(MirrorJob &j);
  void send(MirrorJob &j);
public:
  bool prepare(task_t task) { owner = task; lock = IOLockAlloc(); return lock != nullptr; }
  bool start(IOService *provider) override;
  IOReturn registerNotificationPort(mach_port_t, UInt32, io_user_reference_t) override;
  IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) override;
  IOReturn clientClose() override;
  void free() override;
};
OSDefineMetaClassAndFinalStructors(IOSurfaceScalerClient, IOUserClient)

bool IOSurfaceScalerClient::start(IOService *provider)
{
  if (!IOUserClient::start(provider)) return false;
  thread_t thread;
  retain(); // the thread's
  if (kernel_thread_start(entry, this, &thread) != KERN_SUCCESS) {
    release();
    return false;
  }
  thread_deallocate(thread);
  return true;
}

IOReturn IOSurfaceScalerClient::registerNotificationPort(mach_port_t next, UInt32 type, io_user_reference_t)
{
  if (type) return kIOReturnBadArgument;
  IOLockLock(lock);
  const bool taken = owner && current_task() == owner && !port;
  if (taken) port = next;
  IOLockUnlock(lock);
  return taken ? kIOReturnSuccess : kIOReturnNotPermitted;
}

// Under the lock. Everything that can refuse a request is asked while WindowServer waits for the answer.
const char *IOSurfaceScalerClient::look(MirrorJob &j)
{
  const MirrorRequest &q = j.q;
  if (const char *why = mirrorGeometry(j)) return why;
  if (q.callback && !port) return "no notification port";
  if (!gpu.ready() && gpu.start(getProvider(), owner)) return "no connection to the GPU";
  if (const char *why = mirrorLookUp(j.to, owner, q.destination, q.targetWidth, q.targetHeight, gpu.tiles())) return why;
  if (!j.fill)
    if (const char *why = mirrorLookUp(j.from, owner, q.source, q.width, q.height, gpu.tiles())) return why;
  if (const char *why = mirrorFormats(j)) return why;
  for (int i = 0; i < 2; i++)
    if (q.events[i].port && !(j.events[i] = mirrorEvent(owner, q.events[i].port))) return "no such event";
  static_assert(sizeof j.reference == sizeof(OSAsyncReference64));
  if (q.callback) setAsyncReference64(j.reference, port, q.callback, q.context, owner);
  return nullptr;
}

// Under the lock.
void IOSurfaceScalerClient::send(MirrorJob &j)
{
  j.sent = true;
  j.status = owner ? gpu.send(j) : kIOReturnAborted;
  keeps = true;
}

// Under the lock, with nothing to do: a second later nothing is mirrored any more, and the surfaces' memory goes.
void IOSurfaceScalerClient::idle()
{
  if (!keeps) {
    IOLockSleep(lock, &jobs, THREAD_UNINT);
    return;
  }
  AbsoluteTime deadline;
  clock_interval_to_deadline(1, kSecondScale, &deadline);
  if (IOLockSleepDeadline(lock, &jobs, deadline, THREAD_UNINT) == THREAD_TIMED_OUT && !jobs && owner) keeps = !gpu.rest();
}

void IOSurfaceScalerClient::work()
{
  IOLockLock(lock);
  for (;;) {
    while (owner && !jobs) idle();
    if (!jobs) break;
    MirrorJob &j = *jobs;
    IOLockUnlock(lock);
    const IOReturn status = mirrorRun(
        j, [](OSObject *event, uint64_t value) { mirrorEventWait(event, value, 0); },
        [this](MirrorJob &job) {
          IOLockLock(lock);
          send(job);
          IOLockUnlock(lock);
        },
        [this](const MirrorJob &job) { return gpu.finish(job); }, mirrorEventSignal);
    __atomic_fetch_add(status ? &gMirror.failed : &gMirror.copied, 1, __ATOMIC_RELAXED);
    // QuartzCore's msr_transfer_complete(context, status, info). This waits while the port is full, and WindowServer, which empties it, may
    // be asking for the lock.
    io_user_reference_t info = j.q.info;
    if (j.q.callback) sendAsyncResult64(j.reference, status, &info, 1);
    IOLockLock(lock);
    jobs = j.next;
    gpu.done(j);
    mirrorDone(&j);
  }
  IOLockUnlock(lock);
  release();
  thread_terminate(current_thread());
}

IOReturn IOSurfaceScalerClient::externalMethod(uint32_t selector, IOExternalMethodArguments *a, IOExternalMethodDispatch *, OSObject *, void *)
{
  // IOSurfaceAcceleratorCreate ignores a refused property (selector 10). Only TransformSurface has work for the GPU.
  if (selector != 1) return kIOReturnUnsupported;
  if (!a || a->scalarInputCount || a->scalarOutputCount || a->structureInputDescriptor || a->structureOutputDescriptor ||
      a->structureOutputSize || !a->structureInput || a->structureInputSize != sizeof(MirrorRequest)) return kIOReturnBadArgument;
  auto *job = new MirrorJob{};
  if (!job) return kIOReturnNoMemory;
  memcpy(&job->q, a->structureInput, sizeof job->q);
  IOLockLock(lock);
  const char *why = owner && current_task() == owner ? look(*job) : "another task";
  if (!why) {
    MirrorJob *before = jobs;
    while (before && before->next) before = before->next;
    // Sent here whenever it can be. Behind one that waits for its events, or with events of its own, the thread sends it.
    if ((!before || before->sent) && !job->events[0] && !job->events[1]) {
      if (!gpu.room()) why = "too many in line";
      else {
        send(*job);
        if (job->status) why = "the GPU";
      }
    }
    if (why) gpu.done(*job);
    else {
      (before ? before->next : jobs) = job;
      IOLockWakeup(lock, &jobs, true);
    }
  }
  IOLockUnlock(lock);
  if (!why) return kIOReturnSuccess;
  __atomic_fetch_add(&gMirror.refused, 1, __ATOMIC_RELAXED);
  // Once for a run of them: WindowServer asks again with every frame.
  if (__atomic_exchange_n(&gMirror.reason, why, __ATOMIC_RELAXED) != why)
    piano_a830_note("mirror: refused for %s (%#x): options %#llx, %ux%u format %#x to %ux%u format %#x, events %#x %#x", why, job->status,
                    (unsigned long long)job->q.options, job->q.width, job->q.height, job->from.format, job->q.targetWidth,
                    job->q.targetHeight, job->to.format, job->q.events[0].port, job->q.events[1].port);
  mirrorDone(job);
  return kIOReturnUnsupported;
}

IOReturn IOSurfaceScalerClient::clientClose()
{
  IOLockLock(lock);
  owner = nullptr;
  // Nobody is left to signal what the thread waits for.
  for (MirrorJob *j = jobs; j; j = j->next)
    for (int i = 0; i < 2; i++)
      if (j->events[i]) mirrorEventSignal(j->events[i], j->q.events[i].wait);
  IOLockWakeup(lock, &jobs, true);
  IOLockUnlock(lock);
  gpu.close(); // the thread may be waiting for a job
  terminate();
  return kIOReturnSuccess;
}

void IOSurfaceScalerClient::free()
{
  gpu.stop();
  if (port) releaseNotificationPort(port);
  if (lock) IOLockFree(lock);
  IOUserClient::free();
}

// IOSurfaceAcceleratorCreate matches this class by name and opens type zero. It has no IOSurfaceAcceleratorCapabilitiesDict: with one
// QuartzCore expects what Apple's hardware can do besides.
class AppleM2ScalerCSCDriver final : public IOService {
  OSDeclareFinalStructors(AppleM2ScalerCSCDriver)
public:
  bool start(IOService *provider) override;
  IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) override;
  bool serializeProperties(OSSerialize *) const override;
};
OSDefineMetaClassAndFinalStructors(AppleM2ScalerCSCDriver, IOService)

bool AppleM2ScalerCSCDriver::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  registerService();
  return true;
}

bool AppleM2ScalerCSCDriver::serializeProperties(OSSerialize *s) const
{
  auto *self = const_cast<AppleM2ScalerCSCDriver *>(this);
  const auto now = [](const uint64_t &count) { return (unsigned long long)__atomic_load_n(&count, __ATOMIC_RELAXED); };
  self->setProperty("Copied", now(gMirror.copied), 64);
  self->setProperty("Failed", now(gMirror.failed), 64);
  self->setProperty("Refused", now(gMirror.refused), 64);
  return IOService::serializeProperties(s);
}

IOReturn AppleM2ScalerCSCDriver::newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **out)
{
  *out = nullptr;
  if (type) return kIOReturnUnsupported;
  // Apple's own WindowServer, whatever a program calls itself: the copies go in front of every program's work.
  proc_t process = current_proc();
  const char *identity = process && csproc_get_platform_binary(process) ? cs_identity_get(process) : nullptr;
  if (task != current_task() || !identity || strcmp(identity, "com.apple.WindowServer")) return kIOReturnNotPermitted;
  auto *client = new IOSurfaceScalerClient;
  if (!client) return kIOReturnNoMemory;
  if (!client->initWithTask(task, security, type, properties) || !client->prepare(task) || !client->attach(this) || !client->start(this)) {
    if (client->getProvider()) client->detach(this);
    client->release();
    return kIOReturnNoResources;
  }
  *out = client;
  return kIOReturnSuccess;
}
