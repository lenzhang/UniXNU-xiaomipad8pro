// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// The video core's lifecycle: whether it may be started, serves its sessions, is being stopped, or is held until reboot.
//
//   SafelyOff --cold start answered--> Active --core failure--> Draining --stop proven--> SafelyOff (generation + 1)
//       |                                                          |
//       +--cold start failed--------------> Quarantined <----------+--any step not proven, or a restart that never
//                                           (until reboot)            gave a picture (its memory is released)
//
// A stop is proven when the interrupt handler is out, PAS 9 is shut down, both context routes are invalid and
// synchronized, and the power-off read both GDSCs collapsed. Nothing leaves Quarantined.
// A session belongs to the generation it was made in: it reaches the core, its tables and its queues only while that
// generation serves, and its memory can be given back without the core once that generation is proven off.
// Every change is made under the core-operation lock. The state text reads single words without it.
// Portable (tests/lifecycle_host.cpp); no standard-library headers: the kernel's kext compile has none.
#pragma once
#include <stdint.h>

namespace pianovideo {

enum class CoreState : uint32_t { SafelyOff, Active, Draining, Quarantined };
inline const char *coreStateName(CoreState s)
{
  return s == CoreState::SafelyOff ? "safely-off" : s == CoreState::Active ? "active" : s == CoreState::Draining ? "draining"
                                                                                                                 : "quarantined";
}
// Where a stop or a start was given up.
enum class CoreStep : uint32_t { None, ColdStart, Interrupt, Dependencies, Resume, Pas, Detach, PowerOff, RestartLimit };
inline const char *coreStepName(CoreStep s)
{
  constexpr const char *names[] = {"none", "cold-start", "interrupt", "dependencies", "resume", "pas", "detach", "power-off",
                                   "restart-limit"};
  return unsigned(s) < sizeof names / sizeof *names ? names[unsigned(s)] : "?";
}

struct CoreLifecycle {
  CoreState state = CoreState::SafelyOff;
  uint32_t generation = 1;
  // The first failure of the boot and the last one: the cause observed, never the result of the stop that followed it.
  int firstCause = 0, lastCause = 0;
  uint32_t failures = 0, stops = 0, holds = 0, starts = 0, restarts = 0;
  uint32_t restartOutputs = 0;   // restarted generations that gave a picture or an encoded sample
  // The last controlled stop, step by step (1 = not reached).
  int pasRc = 1, pixelRc = 1, primaryRc = 1, offRc = 1;
  uint32_t offWarnings = 0;
  CoreStep holdStep = CoreStep::None;
  int holdRc = 0;
  bool restarted = false, delivered = false;   // this generation follows a failure; it gave an output

  bool serves(uint32_t g) const { return g == generation && (state == CoreState::Active || state == CoreState::SafelyOff); }
  bool provenOff(uint32_t g) const { return g && g < generation; }
  bool mayStart() const { return state == CoreState::SafelyOff; }
  void started()
  {
    if (state != CoreState::SafelyOff) return;
    ++starts;
    if (restarted) ++restarts;
    delivered = false;
    set(CoreState::Active);
  }
  void output()
  {
    if (state != CoreState::Active || delivered) return;
    delivered = true;
    if (restarted) ++restartOutputs;
  }
  bool beginStop(int cause)
  {
    if (state != CoreState::Active) return false;
    failed(cause);
    pasRc = pixelRc = primaryRc = offRc = 1;
    offWarnings = 0;
    set(CoreState::Draining);
    return true;
  }
  // The stop is proven. The next demand may start the core once more, unless this generation was itself a restart that never
  // gave an output: another one would only repeat it.
  void stopped()
  {
    if (state != CoreState::Draining) return;
    ++stops;
    const bool futile = restarted && !delivered;
    next();
    restarted = true;
    if (futile) hold(CoreStep::RestartLimit, lastCause);
    else set(CoreState::SafelyOff);
  }
  // An ordinary release of a healthy core (no failure, no restart accounting).
  void released()
  {
    if (state == CoreState::Quarantined || state == CoreState::Draining) return;
    next();
    set(CoreState::SafelyOff);
  }
  void hold(CoreStep step, int rc)
  {
    if (state == CoreState::Quarantined) return;
    if (state != CoreState::Draining && step != CoreStep::RestartLimit) failed(rc);
    ++holds;
    holdStep = step;
    holdRc = rc;
    set(CoreState::Quarantined);
  }

 private:
  void set(CoreState s) { __atomic_store(&state, &s, __ATOMIC_RELEASE); }
  void next() { __atomic_store_n(&generation, generation + 1, __ATOMIC_RELEASE); }
  void failed(int cause)
  {
    ++failures;
    lastCause = cause;
    if (!firstCause) firstCause = cause;
  }
};

// The transactions also run on host peers with no lifecycle: those serve for ever and are never proven off.
template <class Core> uint32_t coreGeneration(const Core &core)
{
  if constexpr (requires { core.life.generation; }) return core.life.generation;
  else return 0;
}
template <class Core> bool coreServes(const Core &core, uint32_t generation)
{
  if constexpr (requires { core.life.serves(generation); }) return core.life.serves(generation);
  else return true;
}
template <class Core> bool coreProvenOff(const Core &core, uint32_t generation)
{
  if constexpr (requires { core.life.provenOff(generation); }) return core.life.provenOff(generation);
  else return false;
}

// The other half of a stop: every session of the generation ends with one error and leaves the response dispatcher. Its
// memory, its loans and its client's pages stay with it until its own close. Called while the core is Draining, so a worker
// that comes back from a wait finds its transaction fenced (coreServes) whatever it was doing.
template <class Decoders, class Encoders, class Dispatcher>
void fenceOwners(Decoders &decoders, Encoders &encoders, Dispatcher &dispatcher, int cause)
{
  for (auto *owner : decoders.owner) {
    if (!owner) continue;
    owner->tx.coreStopped(cause);
    if (!owner->error) owner->error = owner->tx.r.error;
    dispatcher.detach(owner->tx);
  }
  for (auto &slot : encoders) {
    if (!slot.owner) continue;
    slot.owner->tx.coreStopped(cause);
    dispatcher.detach(slot.owner->tx);
  }
}

}  // namespace pianovideo
