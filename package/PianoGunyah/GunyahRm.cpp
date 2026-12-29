// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. LICENSE, UPSTREAM.
#include "GunyahRm.h"

#include "GunyahMachine.h"

namespace gunyah {

Rm rm;
IdlePort idlePort;
GunyahCpuQos idle;
static void idleTimer(thread_call_param_t, thread_call_param_t) { gunyahCpuQosTimer(idlePort, idle); }

// Everything that needs no answer of the RM. What fails here, only a lack of memory or of interrupt lines, does so once a boot.
bool Rm::prepare(const uint8_t *property, size_t bytes)
{
  if (!queues.decode(property, bytes)) return false;
  call = IOLockAlloc();
  state = IOLockAlloc();
  idlePort.guard = IOSimpleLockAlloc();
  idlePort.timer = thread_call_allocate(idleTimer, nullptr);
  // Not in the object: a kext's __DATA must fit a gap of the kernel collection (docs/kc-space.md).
  assembler = IONewZero(Assembler, 1);
  reply = IONewData(uint8_t, kMaxReceived);
  if (!call || !state || !idlePort.guard || !idlePort.timer || !assembler || !reply) return false;
  tx.intid = queues.txIntid;
  rx.intid = queues.rxIntid;
  Line *const both[] = {&tx, &rx};
  for (Line *l : both) {
    const IOReturn rc = armcpu_spi_attach(l->intid, true, Line::interrupt, l, nullptr, nullptr);
    if (rc != kIOReturnSuccess) {
      IOLog("PianoGunyah: interrupt %u: 0x%x\n", l->intid, rc);
      return false;
    }
  }
  thread_t thread;
  if (kernel_thread_start(receiver, this, &thread) != KERN_SUCCESS) return false;
  thread_deallocate(thread);
  return true;
}

// The first answer is subject to the same deadline as every request.
bool Rm::connect()
{
  uint32_t vmid = 0;
  if (transact(kVmGetVmid, nullptr, 0, &vmid, sizeof vmid) != kIOReturnSuccess) return false;
  self = uint16_t(vmid);
  return true;
}

void Rm::receiver(void *context, wait_result_t)
{
  Rm &r = *static_cast<Rm *>(context);
  for (;;) {
    const uint32_t seen = r.rx.now();
    for (;;) {
      const Registers got = hvc(kMsgqRecv, r.queues.rx, uint64_t(r.in), sizeof r.in);
      if (got.x[0] != kOk) {
        if (got.x[0] != kMsgqEmpty) IOLog("PianoGunyah: receive: %llu\n", got.x[0]);
        break;
      }
      const Assembler::Event event = r.assembler->feed(r.in, got.x[1]);
      if (event == Assembler::Event::malformed || r.assembler->dropped) r.abandoned(got.x[1]);
      if (event == Assembler::Event::complete) r.received();
      if (!got.x[2]) break;
    }
    r.rx.wait(seen, 0);
  }
}

void Rm::received()
{
  const uint8_t *p = assembler->payload;
  IOLockLock(state);
  if (assembler->type() == kTypeReply) {
    if (pending && pending == assembler->first.message && seq == assembler->first.seq) {
      lost = assembler->bytes < sizeof error;
      if (!lost) {
        memcpy(&error, p, sizeof error);
        replyBytes = assembler->bytes - sizeof error;
        memcpy(reply, p + sizeof error, replyBytes);
      }
      pending = 0;
      replied = true;
      IOLockWakeup(state, &replied, true);
    }
  } else if (assembler->type() == kTypeNotification && assembler->bytes >= 5) {
    uint16_t vmid;
    memcpy(&vmid, p, sizeof vmid);
    for (Machine *m = machines; m; m = m->next) {
      if (m->vmid != vmid) continue;
      if (assembler->first.message == kNotifyVmExited) m->setStatus(kExited);
      // Everything else only repeats what a call has answered (gunyah_vm_rm_notification_status), perhaps too late to be true.
      else if (assembler->first.message == kNotifyVmStatus && (p[4] == kReset || p[4] == kResetFailed)) m->setStatus(p[4]);
    }
  }
  IOLockUnlock(state);
}

// If the reply was lost, its request ends with an unknown outcome.
void Rm::abandoned(uint64_t bytes)
{
  IOLog("PianoGunyah: message out of order, %llu bytes\n", bytes);
  IOLockLock(state);
  if (pending && assembler->droppedReplyTo(pending, seq)) {
    pending = 0;
    replied = lost = true;
    IOLockWakeup(state, &replied, true);
  }
  IOLockUnlock(state);
}

IOReturn Rm::send(uint32_t message, const void *payload, size_t bytes, uint64_t deadline)
{
  Fragmenter fragments(message, seq, payload, bytes);
  bool last = false;
  while (!last) {
    const size_t n = fragments.next(out, &last);
    const uint32_t seen = tx.now();
    const Registers sent = hvc(kMsgqSend, queues.tx, n, uint64_t(out), last ? kMsgqPush : 0);
    if (sent.x[0] != kOk) {
      IOLog("PianoGunyah: send 0x%x: %llu\n", message, sent.x[0]);
      return kIOReturnNotResponding;
    }
    // The fragment was accepted even if the queue is now full. A lost interrupt leaves the outcome unknown.
    if (!sent.x[1]) {
      while (tx.now() == seen) {
        if (mach_absolute_time() >= deadline) return kIOReturnTimeout;
        tx.wait(seen, deadline, THREAD_UNINT);
      }
    }
  }
  return kIOReturnSuccess;
}

// kIOReturnIOError: refused. kIOReturnNotResponding: not sent. IPC errors and timeouts leave the outcome unknown.
IOReturn Rm::transact(uint32_t message, const void *payload, size_t bytes, void *answer, size_t answerBytes, size_t *receivedBytes)
{
  if (bytes > kMaxRequest) return kIOReturnMessageTooLarge;
  IOLockLock(call);
  const uint64_t deadline = rmDeadline();
  IOLockLock(state);
  ++seq;
  pending = message;
  replied = lost = false;
  IOLockUnlock(state);
  IOReturn rc = send(message, payload, bytes, deadline);
  IOLockLock(state);
  if (rc == kIOReturnSuccess) {
    while (!replied && mach_absolute_time() < deadline)
      if (IOLockSleepDeadline(state, &replied, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
    if (!replied) rc = kIOReturnTimeout;
  }
  pending = 0;   // retire this sequence under the receiver's lock, including on send failure or timeout
  IOLockUnlock(state);
  if (rc == kIOReturnTimeout) {
    IOLog("PianoGunyah: RM timeout on 0x%x\n", message);
  } else if (rc == kIOReturnSuccess) {
    if (!lost && error) {
      IOLog("PianoGunyah: RM refused 0x%x: %u\n", message, error);
      rc = kIOReturnIOError;
    } else if (lost || replyBytes < answerBytes) {
      IOLog("PianoGunyah: no usable reply to 0x%x\n", message);
      rc = kIOReturnIPCError;
    } else {
      if (receivedBytes) *receivedBytes = replyBytes;
      if (answer) memcpy(answer, reply, answerBytes);
    }
  }
  IOLockUnlock(call);
  return rc;
}

Line *Rm::line(uint32_t virq)
{
  Line *found = nullptr;
  IOLockLock(state);
  for (Line &l : lines) {
    if (l.intid == virq) {
      found = l.used ? nullptr : &l;
      break;
    }
    if (l.intid) continue;
    const IOReturn rc = armcpu_spi_attach(virq, true, Line::interrupt, &l, nullptr, nullptr);
    if (rc == kIOReturnSuccess) {
      l.intid = virq;
      found = &l;
    } else {
      IOLog("PianoGunyah: vCPU interrupt %u: 0x%x\n", virq, rc);
    }
    break;
  }
  if (found) {
    found->used = true;
    armcpu_spi_mask(virq, asleep);
  } else {
    IOLog("PianoGunyah: no line for vCPU interrupt %u\n", virq);
  }
  IOLockUnlock(state);
  return found;
}

// Any enabled interrupt ends the system's sleep, and a guest's come all the time. Those that come meanwhile stay pending in the GIC;
// the vCPUs, threads of their client, stand still like every other.
void Rm::setAsleep(bool now)
{
  IOLockLock(state);
  asleep = now;
  if (now) gunyahCpuQosQuiesce(idlePort, idle);
  else gunyahCpuQosResume(idlePort, idle);
  armcpu_spi_mask(tx.intid, now);
  armcpu_spi_mask(rx.intid, now);
  for (const Line &l : lines)
    if (l.used) armcpu_spi_mask(l.intid, now);
  IOLockUnlock(state);
}

}  // namespace gunyah
