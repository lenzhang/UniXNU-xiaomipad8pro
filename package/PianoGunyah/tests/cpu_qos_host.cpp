// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved. ../LICENSE, ../UPSTREAM.
// CpuQos.h: the hold's life, and an end that meets a resume or a quiesce.
#undef NDEBUG
#include "CpuQos.h"

#include <assert.h>

#include <atomic>
#include <functional>
#include <mutex>
#include <thread>

struct FakeQosPort {
  uint64_t nowUs = 1000;
  bool active = true;
  bool locked = false;
  int nextHandle = 1;
  int activeHandle = -1;
  uint32_t lastLimit = 0;
  unsigned holdCalls = 0;
  unsigned releaseCalls = 0;
  unsigned lockCalls = 0;
  unsigned armCalls = 0;
  unsigned cancelCalls = 0;
  uint64_t lastDelayUs = 0;

  uint64_t now () const { return nowUs; }
  uint64_t ticks (uint32_t us) const { return us; }
  int hold (uint32_t limitUs)
  {
    assert (locked && activeHandle < 0);
    lastLimit = limitUs;
    ++holdCalls;
    activeHandle = nextHandle++;
    return activeHandle;
  }
  void release (int handle)
  {
    assert (locked && handle == activeHandle);
    ++releaseCalls;
    activeHandle = -1;
  }
  bool wanted () const { return active; }
  void arm (uint64_t delayTicks)
  {
    assert (!locked);
    ++armCalls;
    lastDelayUs = delayTicks;
  }
  void cancel ()
  {
    assert (!locked);
    ++cancelCalls;
  }
  void lock () { assert (!locked); locked = true; ++lockCalls; }
  void unlock () { assert (locked); locked = false; }
};

static void testCpuQosLifecycle ()
{
  FakeQosPort port;
  GunyahCpuQos q;

  // First command acquires latency hold; second concurrent command takes lockless fast path.
  gunyahCpuQosBegin (port, q);
  assert (port.holdCalls == 1 && port.lastLimit == kGunyahCpuQosLimitUs && port.activeHandle >= 0);
  const unsigned locksAfterFirst = port.lockCalls;
  gunyahCpuQosBegin (port, q);
  assert (port.holdCalls == 1 && port.lockCalls == locksAfterFirst);

  // First command completes while second is still in flight -> no linger timer armed yet.
  port.nowUs += 50;
  gunyahCpuQosEnd (port, q);
  assert (port.armCalls == 0 && port.activeHandle >= 0);

  // Last command completes -> arms one-shot 10 ms linger timer.
  port.nowUs += 50;
  gunyahCpuQosEnd (port, q);
  assert (port.armCalls == 1 && port.lastDelayUs == kGunyahCpuQosLingerUs && port.activeHandle >= 0);

  // New command runs within linger window -> fast path, no re-hold; early timer firing re-arms remaining window.
  port.nowUs += 4000;
  gunyahCpuQosBegin (port, q);
  port.nowUs += 100;
  gunyahCpuQosEnd (port, q);
  assert (port.holdCalls == 1 && port.armCalls == 1);
  port.nowUs += 2000; // only 2 ms idle since lastIdle, need 8 ms more
  gunyahCpuQosTimer (port, q);
  assert (port.releaseCalls == 0 && port.activeHandle >= 0);
  assert (port.armCalls == 2 && port.lastDelayUs == kGunyahCpuQosLingerUs - 2000);

  // Timer fires after full linger idle -> releases hold and accounts heldTicks.
  port.nowUs += kGunyahCpuQosLingerUs;
  gunyahCpuQosTimer (port, q);
  assert (port.releaseCalls == 1 && port.activeHandle < 0 && q.heldTicks > 0);

  // Re-acquires on next burst, then quiesce immediately releases and suppresses holds during sleep.
  port.nowUs += 50000;
  gunyahCpuQosBegin (port, q);
  assert (port.holdCalls == 2 && port.activeHandle >= 0);
  gunyahCpuQosEnd (port, q);
  gunyahCpuQosQuiesce (port, q);
  assert (port.releaseCalls == 2 && port.activeHandle < 0 && port.cancelCalls == 1);

  gunyahCpuQosBegin (port, q);
  assert (port.holdCalls == 2 && port.activeHandle < 0); // suppressed while quiesced
  gunyahCpuQosEnd (port, q);

  // Resume re-enables holds.
  gunyahCpuQosResume (port, q);
  gunyahCpuQosBegin (port, q);
  assert (port.holdCalls == 3 && port.activeHandle >= 0);
  gunyahCpuQosEnd (port, q);
  gunyahCpuQosQuiesce (port, q);
  assert (port.activeHandle < 0);
}

// The virtual machine driver does not drain before a sleep: the last end may overlap quiesce or resume.
struct RacingQosPort {
  std::atomic<int> active { -1 };
  std::atomic<bool> pending { false };
  std::function<void ()> onHold;
  std::mutex mutex;
  uint64_t now () { return 1; }
  uint64_t ticks (uint32_t us) { return us; }
  int hold (uint32_t) { if (onHold) onHold (); active = 1; return 1; }
  void release (int) { active = -1; }
  bool wanted () { return true; }
  void arm (uint64_t) { pending = true; }
  void cancel () { pending = false; }
  void lock () { mutex.lock (); }
  void unlock () { mutex.unlock (); }
};

static void testCpuQosEndDuringResume ()
{
  RacingQosPort port;
  GunyahCpuQos q;
  gunyahCpuQosQuiesce (port, q);
  gunyahCpuQosBegin (port, q);
  port.onHold = [&] { gunyahCpuQosEnd (port, q); };
  gunyahCpuQosResume (port, q);
  assert (port.active < 0 || port.pending);   // something will release it
}

static void testCpuQosEndDuringQuiesce ()
{
  RacingQosPort port;
  GunyahCpuQos q;
  std::atomic<unsigned> round { 0 }, done { 0 };
  constexpr unsigned kRounds = 200000;
  std::thread ending ([&] {
    for (unsigned i = 1; i <= kRounds; ++i) {
      while (round.load () != i) {}
      gunyahCpuQosEnd (port, q);
      done = i;
    }
  });
  for (unsigned i = 1; i <= kRounds; ++i) {
    port.pending = false;
    q.armed = false;
    gunyahCpuQosBegin (port, q);
    round = i;
    for (volatile unsigned spin = 0; spin < i % 64; spin = spin + 1) {}
    gunyahCpuQosQuiesce (port, q);
    while (done.load () != i) {}
    assert (port.active < 0 && (!q.armed || port.pending));   // or no later end would arm the timer
    gunyahCpuQosResume (port, q);
  }
  ending.join ();
}
int main ()
{
  testCpuQosLifecycle ();
  testCpuQosEndDuringResume ();
  testCpuQosEndDuringQuiesce ();
}
