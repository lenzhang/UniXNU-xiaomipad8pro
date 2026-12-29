// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. LICENSE, UPSTREAM.
// Virtual machines from XNU at EL1 through the stock Gunyah hypervisor and its resource manager (RM). The specification is the
// Gunyah stack of linux-sm8750 e870203, drivers/virt/gunyah. GunyahRm is the transport, GunyahMachine the life cycle; here are the
// service and its user client, which runs the vCPUs (gunyah_vcpu.c). User space builds the guest and its devices:
// tooling/native/piano-vm.
#include <IOKit/IOKitKeys.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>

#include "GunyahMachine.h"
#include "PianoGunyahClient.h"

using namespace gunyah;

// ------------------------------------------------------------------------------------------------------------------- service
class PianoGunyah final : public IOService {
  OSDeclareFinalStructors(PianoGunyah);

 public:
  bool start(IOService *provider) override;
  static void connect(void *self, wait_result_t);
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  IOReturn newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler) override;
};
OSDefineMetaClassAndFinalStructors(PianoGunyah, IOService);

class PianoGunyahClient final : public IOUserClient {
  OSDeclareFinalStructors(PianoGunyahClient);
  Machine machine;
  IOLock *lock;       // the machine's life cycle
  uint32_t running;   // vCPUs inside run()
  bool stopping, down, deferred;

  IOReturn create(uint64_t bytes, uint64_t sharedBytes);
  IOReturn load(uint64_t offset, IOExternalMethodArguments *args);
  IOReturn begin(uint64_t dtbOffset, uint64_t dtbBytes, uint64_t *vcpus);
  IOReturn run(uint64_t index, uint64_t value, uint64_t *out);
  IOReturn ring(uint64_t label);
  IOReturn halt();

 public:
  bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override;
  void free() override;
  IOReturn clientClose() override;
  IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory) override;
  IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *, void *) override;
};
OSDefineMetaClassAndFinalStructors(PianoGunyahClient, IOUserClient);

// Without the firmware's description of the RM's queues there is no service and nothing is attached.
bool PianoGunyah::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  OSObject *property = chosen ? chosen->copyProperty("gunyah-resource-manager") : nullptr;
  OSData *data = OSDynamicCast(OSData, property);
  const uint64_t id = data ? hvc(kHypIdentify).x[0] : 0;
  bool ok = (id & kApiVersionMask) == kApiVersion && rm.prepare(static_cast<const uint8_t *>(data->getBytesNoCopy()), data->getLength());
  if (!ok) IOLog("PianoGunyah: the RM is %s, api 0x%llx\n", data ? "not usable" : "not described", id);
  OSSafeReleaseNULL(property);
  OSSafeReleaseNULL(chosen);
  if (!ok || pianopower::join(this) != kIOReturnSuccess) return false;
  // The RM's first answer comes on a thread of its own: were it late, IOKit's matching, and with it the boot, would wait for it.
  thread_t thread;
  retain();
  if (kernel_thread_start(connect, this, &thread) != KERN_SUCCESS) {
    release();
    PMstop();
    return false;
  }
  thread_deallocate(thread);
  return true;
}

void PianoGunyah::connect(void *self, wait_result_t)
{
  PianoGunyah *const service = static_cast<PianoGunyah *>(self);
  if (rm.connect()) {
    keptShared = makeShared(PIANO_GUNYAH_SHARED);
    IOLog("PianoGunyah: the RM answers\n");
    service->registerService();
  }
  service->release();
  thread_terminate(current_thread());
}

IOReturn PianoGunyah::setPowerState(unsigned long state, IOService *)
{
  rm.setAsleep(state == pianopower::kOff);
  return kIOPMAckImplied;
}

IOReturn PianoGunyah::newUserClient(task_t task, void *security, UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
  if (IOUserClient::clientHasPrivilege(security, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) return kIOReturnNotPrivileged;
  if (type) return kIOReturnUnsupported;
  if (!rm.self) return kIOReturnNotReady;
  PianoGunyahClient *client = new PianoGunyahClient;
  if (!client) return kIOReturnNoMemory;
  if (!client->initWithTask(task, security, type, properties) || !client->attach(this)) {
    client->release();
    return kIOReturnError;
  }
  if (!client->start(this)) {
    client->detach(this);
    client->release();
    return kIOReturnError;
  }
  *handler = client;
  return kIOReturnSuccess;
}

bool PianoGunyahClient::initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties)
{
  if (!IOUserClient::initWithTask(task, security, type, properties)) return false;
  setProperty(kIOUserClientEntitlementsKey, kOSBooleanFalse);   // root is enough
  // IOKit's own lock would keep IOServiceClose waiting for a vCPU that only the close wakes.
  setProperty(kIOUserClientDefaultLockingKey, kOSBooleanFalse);
  lock = IOLockAlloc();
  return lock != nullptr;
}

void PianoGunyahClient::free()
{
  if (lock) IOLockFree(lock);
  IOUserClient::free();
}

IOReturn PianoGunyahClient::create(uint64_t bytes, uint64_t sharedBytes)
{
  if (machine.guest || down) return kIOReturnBusy;
  const IOReturn rc = machine.allocate(bytes, sharedBytes);
  if (rc != kIOReturnSuccess) machine.takeDown();
  return rc;
}

IOReturn PianoGunyahClient::load(uint64_t offset, IOExternalMethodArguments *args)
{
  if (!machine.guest || machine.vmid) return kIOReturnNotReady;
  const uint64_t total = machine.guest->getLength();
  IOMemoryDescriptor *from = args->structureInputDescriptor;
  const uint64_t bytes = from ? from->getLength() : args->structureInputSize;
  if (!bytes || offset > total || bytes > total - offset) return kIOReturnBadArgument;
  if (from && from->prepare(kIODirectionOut) != kIOReturnSuccess) return kIOReturnVMError;
  uint8_t *bounce = from ? IONewData(uint8_t, page_size) : nullptr;
  IOReturn rc = from && !bounce ? kIOReturnNoMemory : kIOReturnSuccess;
  for (uint64_t done = 0; rc == kIOReturnSuccess && done < bytes;) {
    const uint64_t n = from ? IOMin(bytes - done, uint64_t(page_size)) : bytes;
    const void *source = from ? bounce : args->structureInput;
    if ((from && from->readBytes(done, bounce, n) != n) || machine.guest->writeBytes(offset + done, source, n) != n) rc = kIOReturnVMError;
    done += n;
  }
  if (bounce) IODeleteData(bounce, uint8_t, page_size);
  if (from) from->complete(kIODirectionOut);
  return rc;
}

IOReturn PianoGunyahClient::begin(uint64_t dtbOffset, uint64_t dtbBytes, uint64_t *vcpus)
{
  if (!machine.guest || machine.vmid) return kIOReturnNotReady;
  const IOReturn rc = machine.boot(dtbOffset, dtbBytes);
  *vcpus = machine.vcpuCount;
  if (rc != kIOReturnSuccess) {
    down = true;
    machine.takeDown(rc == kIOReturnTimeout);
  }
  return rc;
}

IOReturn PianoGunyahClient::run(uint64_t index, uint64_t value, uint64_t *out)
{
  IOLockLock(lock);
  if (stopping || index >= machine.vcpuCount || (running & 1u << index)) {
    const bool over = stopping || down;
    IOLockUnlock(lock);
    out[0] = kPianoGunyahEventExit;
    return over ? kIOReturnSuccess : kIOReturnBadArgument;
  }
  running |= 1u << index;
  IOLockUnlock(lock);

  const Vcpu &vcpu = machine.vcpus[index];
  gunyahCpuQosBegin(idlePort, idle);
  uint64_t resume = value;
  IOReturn rc = kIOReturnSuccess;
  out[0] = kPianoGunyahEventNone;
  for (;;) {
    // Taken before the hypercall: an interrupt that comes on its way out ends the wait below at once.
    const uint32_t seen = vcpu.line->now();
    if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) || machine.currentStatus() != kRunning) {
      out[0] = kPianoGunyahEventExit;
      break;
    }
    const Registers r = hvc(kVcpuRun, vcpu.cap, resume);
    // Preempted, or waiting for another vCPU: the way out to user space lets the scheduler and signals have their turn.
    if (r.x[0] == kRetry) break;
    if (r.x[0] != kOk) {
      // The RM stops the vCPUs of an exiting machine before its notification arrives; Linux waits 500 ms for it.
      uint64_t deadline;
      clock_interval_to_deadline(500, kMillisecondScale, &deadline);
      bool aborted = false;
      for (uint32_t last = seen; !aborted && machine.currentStatus() == kRunning && mach_absolute_time() < deadline; last = vcpu.line->now())
        aborted = !vcpu.line->wait(last, deadline);
      if (aborted) break;
      if (machine.currentStatus() == kRunning) {
        IOLog("PianoGunyah: vCPU %llu: %lld\n", index, int64_t(r.x[0]));
        rc = kIOReturnDeviceError;
        break;
      }
      continue;
    }
    resume = 0;
    if (r.x[1] == kMmioRead || r.x[1] == kMmioWrite) {
      out[0] = r.x[1] == kMmioRead ? kPianoGunyahEventRead : kPianoGunyahEventWrite;
      out[1] = r.x[2];
      out[2] = r.x[3];
      out[3] = r.x[4];
      break;
    }
    if (r.x[1] == kReady || r.x[1] == kBlocked) break;
    uint64_t deadline = 0;
    if (r.x[1] == kExpectsWakeupOrTimeout) {
      uint64_t count, hz;
      systemCounter(&count, &hz);
      if (r.x[4] <= count) continue;
      const uint64_t left = r.x[4] - count;
      uint64_t interval;
      nanoseconds_to_absolutetime(left / hz * NSEC_PER_SEC + left % hz * NSEC_PER_SEC / hz, &interval);
      clock_absolutetime_interval_to_deadline(interval, &deadline);
    } else if (r.x[1] != kExpectsWakeup && r.x[1] != kPoweredOff && r.x[1] != kSystemOff) {
      IOLog("PianoGunyah: vCPU %llu: state %llu\n", index, r.x[1]);
      rc = kIOReturnUnsupported;
      break;
    }
    gunyahCpuQosEnd(idlePort, idle);
    const bool woken = vcpu.line->wait(seen, deadline);
    gunyahCpuQosBegin(idlePort, idle);
    if (!woken) break;   // a signal
  }
  gunyahCpuQosEnd(idlePort, idle);

  IOLockLock(lock);
  if (out[0] == kPianoGunyahEventNone) out[3] = resume;
  running &= ~(1u << index);
  const bool finish = !running && deferred;
  if (finish) {
    machine.takeDown(true);   // the last vCPU can now detach locally, without reclaiming any memory
    down = true;
    deferred = false;
  }
  if (!running) IOLockWakeup(lock, &running, false);
  IOLockUnlock(lock);
  if (finish) release();
  return rc;
}

IOReturn PianoGunyahClient::ring(uint64_t label)
{
  for (unsigned i = 0; i < machine.bellCount; ++i)
    if (machine.bells[i].label == label) return hvc(kBellSend, machine.bells[i].cap, 1).x[0] == kOk ? kIOReturnSuccess : kIOReturnDeviceError;
  return kIOReturnNotFound;
}

IOReturn PianoGunyahClient::halt()
{
  IOLockLock(lock);
  __atomic_store_n(&stopping, true, __ATOMIC_RELEASE);
  for (unsigned i = 0; i < machine.vcpuCount; ++i) machine.vcpus[i].line->kick();
  const uint64_t deadline = rmDeadline();
  while (running && !deferred && mach_absolute_time() < deadline)
    if (IOLockSleepDeadline(lock, &running, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
  if (running) {
    // A vCPU can still refer to the machine and its lines. Leave the last caller of run() a reference for cleanup.
    if (!deferred) {
      retain();
      deferred = true;
      IOLog("PianoGunyah: timeout draining vCPUs for VM %u\n", machine.vmid);
    }
    IOLockUnlock(lock);
    return kIOReturnTimeout;
  }
  const IOReturn rc = down ? kIOReturnSuccess : machine.takeDown();
  down = true;
  IOLockUnlock(lock);
  return rc;
}

IOReturn PianoGunyahClient::clientClose()
{
  const IOReturn rc = halt();
  terminate();
  return rc;
}

// A mapping holds the descriptor, so the pages outlive the machine for as long as a process still sees them.
IOReturn PianoGunyahClient::clientMemoryForType(UInt32 type, IOOptionBits *options, IOMemoryDescriptor **memory)
{
  if (type != kPianoGunyahMemoryShared) return kIOReturnBadArgument;
  IOLockLock(lock);
  if (machine.shared) machine.shared->retain();
  *memory = machine.shared;
  IOLockUnlock(lock);
  *options = 0;
  return *memory ? kIOReturnSuccess : kIOReturnNotReady;
}

IOReturn PianoGunyahClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args, IOExternalMethodDispatch *, OSObject *,
                                            void *)
{
  static constexpr struct {
    uint8_t in, out;
    bool structure;
  } shape[kPianoGunyahMethods] = {{2, 0, false}, {1, 0, true}, {2, 1, false}, {2, 4, false}, {1, 0, false}, {0, 0, false}};
  if (selector >= kPianoGunyahMethods || args->scalarInputCount != shape[selector].in || args->scalarOutputCount != shape[selector].out ||
      (args->structureInputSize || args->structureInputDescriptor) != shape[selector].structure || args->structureOutputSize ||
      args->structureOutputDescriptor)
    return kIOReturnBadArgument;
  const uint64_t *in = args->scalarInput;
  uint64_t *out = args->scalarOutput;
  if (selector == kPianoGunyahRun) return run(in[0], in[1], out);
  if (selector == kPianoGunyahStop) return halt();
  // A device may finish its last request while the machine goes: its interrupt has nobody to go to.
  IOReturn rc = selector == kPianoGunyahRing ? kIOReturnSuccess : kIOReturnNotReady;
  IOLockLock(lock);
  if (!stopping) {
    if (selector == kPianoGunyahCreate) rc = create(in[0], in[1]);
    else if (selector == kPianoGunyahLoad) rc = load(in[0], args);
    else if (selector == kPianoGunyahStart) rc = begin(in[0], in[1], out);
    else rc = ring(in[0]);
  }
  IOLockUnlock(lock);
  return rc;
}
