// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. LICENSE, UPSTREAM.
// The connection to Gunyah's resource manager (RM), after rsc_mgr.c of linux-sm8750 e870203, drivers/virt/gunyah: hypercalls, the
// interrupts that the hypervisor raises, and one request at a time.
#pragma once
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <kern/thread_call.h>

#include "GunyahAbi.h"
#include "CpuQos.h"
#include "PianoIrq.h"
#include "PianoPowerContract.h"

namespace gunyah {

struct Registers {
  uint64_t x[5];
};
#ifdef PIANO_GUNYAH_HOST_TEST
Registers hvc(uint64_t call, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0);
void systemCounter(uint64_t *count, uint64_t *hz);
#else
inline Registers hvc(uint64_t call, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0, uint64_t d = 0)
{
  register uint64_t x0 asm("x0") = call, x1 asm("x1") = a, x2 asm("x2") = b, x3 asm("x3") = c, x4 asm("x4") = d;
  asm volatile("mov x5, xzr\n mov x6, xzr\n mov x7, xzr\n hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4)::"x5", "x6",
               "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory", "cc");
  return {{x0, x1, x2, x3, x4}};
}
// The guest's timers count these ticks, which XNU's clock does not.
inline void systemCounter(uint64_t *count, uint64_t *hz)
{
  asm volatile("isb\n mrs %0, cntvct_el0\n mrs %1, cntfrq_el0" : "=r"(*count), "=r"(*hz));
}
#endif

// An edge-triggered interrupt from the hypervisor: a generation that waiters sleep on. ArmCpu has no detach, so a line stays
// attached for good and later machines, whose vCPUs the RM gives the same numbers, take it over.
struct Line {
  uint32_t intid;
  volatile uint32_t generation;
  bool used;

  uint32_t now() const { return pianoirq::generation(&generation); }
  void kick() { pianoirq::kick(&generation); }
  // Until the generation leaves `seen`, or `deadline`. 0 is none, for a guest that waits for an interrupt of its own: Linux waits for
  // that without a limit too (drivers/virt/gunyah/gunyah_vcpu.c:324). False when the thread was aborted, as by a signal. The wait of
  // PianoIrq.h takes milliseconds, adds leeway and cannot be aborted: too coarse for a guest's timer.
  bool wait(uint32_t seen, uint64_t deadline, wait_interrupt_t interruptible = THREAD_ABORTSAFE)
  {
    const event_t event = (event_t)(uintptr_t)&generation;
    assert_wait_deadline(event, interruptible, deadline);
    if (now() != seen) {
      clear_wait(current_thread(), THREAD_AWAKENED);
      return true;
    }
    return thread_block(THREAD_CONTINUE_NULL) != THREAD_INTERRUPTED;
  }
  static void interrupt(void *line) { static_cast<Line *>(line)->kick(); }
};

// Keeps idle CPUs in WFI while a vCPU runs and for 10 ms after the last one waits, as the storage driver does around its commands.
// Busy vCPUs wake each other all the time, for every disk read too, and a CPU takes 130 us to leave the first state below WFI
// (patches/k27/0061): with it, a guest on a quiet host read 4 KiB blocks at less than half the rate.
struct IdlePort {
  IOSimpleLock *guard;
  thread_call_t timer;

  uint64_t now() { return mach_absolute_time(); }
  uint64_t ticks(uint32_t us)
  {
    uint64_t interval;
    clock_interval_to_absolutetime_interval(us, kMicrosecondScale, &interval);
    return interval;
  }
  int hold(uint32_t limitUs) { return piano_cpuidle_latency_hold(limitUs); }
  void release(int handle) { piano_cpuidle_latency_release(handle); }
  bool wanted() { return true; }
  void arm(uint64_t delay) { thread_call_enter_delayed(timer, mach_absolute_time() + delay); }
  void cancel() { thread_call_cancel(timer); }
  void lock() { IOSimpleLockLock(guard); }
  void unlock() { IOSimpleLockUnlock(guard); }
};
extern IdlePort idlePort;
extern GunyahCpuQos idle;

struct Machine;

// One absolute deadline per RPC (including queue backpressure), and the same budget for a VM notification.
constexpr uint32_t kRmTimeoutMs = 5000;
inline uint64_t rmDeadline()
{
  uint64_t deadline;
  clock_interval_to_deadline(kRmTimeoutMs, kMillisecondScale, &deadline);
  return deadline;
}

// The connection to the RM: one request at a time; a thread takes in what the RM sends.
struct Rm {
  Queues queues;
  uint16_t self;
  Line tx, rx;
  IOLock *call;    // held for a whole request
  IOLock *state;   // the reply, the machines and their status
  Machine *machines;
  bool asleep;        // the system
  uint16_t seq;
  uint32_t pending;   // the message whose reply is awaited
  bool replied, lost;
  uint32_t error;
  uint8_t *reply;     // kMaxReceived bytes
  size_t replyBytes;
  Assembler *assembler;
  uint8_t out[kMessageBytes] __attribute__((aligned(256)));
  uint8_t in[kMessageBytes] __attribute__((aligned(256)));
  Line lines[32];   // four machines with a vCPU for each CPU; memory for more than three of the default 2 GiB there is not

  bool prepare(const uint8_t *property, size_t bytes);
  bool connect();
  IOReturn send(uint32_t message, const void *payload, size_t bytes, uint64_t deadline);
  IOReturn transact(uint32_t message, const void *payload, size_t bytes, void *answer = nullptr, size_t answerBytes = 0,
                    size_t *receivedBytes = nullptr);
  void received();
  void abandoned(uint64_t bytes);
  Line *line(uint32_t virq);
  void setAsleep(bool now);
  static void receiver(void *self, wait_result_t);
};
extern Rm rm;

}  // namespace gunyah
