// SPDX-License-Identifier: BSD-2-Clause-Patent
// Origin: yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4 drivers/soc/power/ErhaiPower.cpp, the pen
// parts (909f326cc6403118d0278a2ff86de9442153b734): the wake callback over lock-free atomics, the drained detach, the
// request and state calls under the link's lock, the worker's pump. Changed: the pump runs PenSupply's sequence.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/sched_prim.h>
#include "PenPower.h"

namespace pianopen {
namespace {

constexpr uint32_t kNoteEvery = 30;   // a rail that will not drop: the first try, then once a minute at PenSupply's 2 s

struct Link {
  void (*wake)(void *);
  void *ctx;
  uint32_t calls;
  IOLock *lock;          // set once, by penPowerStart
  event_t worker;
  uint32_t asked;        // requests submitted
  uint32_t seen;         // the worker's own: those it has looked at
  PenLinkBridge bridge;
} penLink;
PianoMcaAux channel;
PenSupply supply;

void wakePen()
{
  __atomic_add_fetch(&penLink.calls, 1, __ATOMIC_SEQ_CST);
  void (*wake)(void *) = __atomic_load_n(&penLink.wake, __ATOMIC_SEQ_CST);
  void *ctx = __atomic_load_n(&penLink.ctx, __ATOMIC_SEQ_CST);
  if (wake) wake(ctx);
  __atomic_sub_fetch(&penLink.calls, 1, __ATOMIC_SEQ_CST);
}

}  // namespace

void penPowerStart(PianoMca &mca, void *workerEvent)
{
  IOLock *lock = IOLockAlloc();
  if (!lock) return;
  piano_mca_allow_pen(&mca, &channel);
  penLink.worker = static_cast<event_t>(workerEvent);
  __atomic_store_n(&penLink.lock, lock, __ATOMIC_RELEASE);
  wakePen();
}

bool penPowerAsked() { return __atomic_load_n(&penLink.asked, __ATOMIC_ACQUIRE) != penLink.seen; }
bool penPowerDirty() { return supply.dirty(); }
uint64_t penPowerDue(bool reachable) { return supply.due(reachable); }

void penPowerStep(PianoMca &mca, const PenSupply::Inputs &in, bool (*runOnBus)(bool (*fn)(void *, pianopower::I2cBus &), void *))
{
  if (!penLink.lock) return;
  penLink.seen = __atomic_load_n(&penLink.asked, __ATOMIC_ACQUIRE);
  const PenSupply::Phase before = supply.phase();
  const bool wasDirty = supply.dirty();
  const uint32_t failures = supply.downFailures();
  const bool notify = supply.step(
      mca, in,
      [&](auto &&fn) {
        return runOnBus([](void *ctx, pianopower::I2cBus &bus) { return (*static_cast<decltype(&fn)>(ctx))(bus); }, &fn);
      },
      [&](auto &&fn) {
        IOLockLock(penLink.lock);
        fn(penLink.bridge);
        IOLockUnlock(penLink.lock);
      });
  if (notify) wakePen();
  if (supply.phase() == PenSupply::Phase::On && before == PenSupply::Phase::UpSend) IOLog("PianoPower: pen supply on (%u mV)\n", kSupplyMv);
  if (wasDirty && !supply.dirty()) IOLog("PianoPower: pen supply off, SC8541 gate back\n");
  if (supply.downFailures() != failures && failures % kNoteEvery == 0)
    IOLog("PianoPower: pen supply does not drop (%d): wired charging and sleep wait for it\n", supply.downError());
}

}  // namespace pianopen

using namespace pianopen;

extern "C" bool piano_power_pen_attach(void (*wake)(void *), void *ctx)
{
  if (!wake || __atomic_load_n(&penLink.wake, __ATOMIC_SEQ_CST)) return false;
  __atomic_store_n(&penLink.ctx, ctx, __ATOMIC_SEQ_CST);
  __atomic_store_n(&penLink.wake, wake, __ATOMIC_SEQ_CST);
  return true;
}

extern "C" void piano_power_pen_detach(void)
{
  __atomic_store_n(&penLink.wake, nullptr, __ATOMIC_SEQ_CST);
  while (__atomic_load_n(&penLink.calls, __ATOMIC_SEQ_CST)) IODelay(10);   // a wake call in progress ends first
}

extern "C" uint32_t piano_power_pen_supply_request(bool on)
{
  IOLock *lock = __atomic_load_n(&penLink.lock, __ATOMIC_ACQUIRE);
  if (!lock) return 0;
  IOLockLock(lock);
  const uint32_t seq = penLink.bridge.submit(on);
  IOLockUnlock(lock);
  __atomic_add_fetch(&penLink.asked, 1, __ATOMIC_RELEASE);
  thread_wakeup(penLink.worker);
  return seq;
}

extern "C" void piano_power_pen_supply_state(SupplyState *out)
{
  *out = {};
  IOLock *lock = __atomic_load_n(&penLink.lock, __ATOMIC_ACQUIRE);
  if (!lock) return;
  IOLockLock(lock);
  *out = penLink.bridge.snapshot();
  IOLockUnlock(lock);
}
