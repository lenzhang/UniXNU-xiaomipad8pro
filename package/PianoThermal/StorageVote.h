// SPDX-License-Identifier: BSD-2-Clause-Patent
// StorageVote.h: the CPU clock floor storage asks for while its commands are waited for (NativeUfs's UfsVotes.h; W-030). A thread that
// waits for the disk loads its core too little for the clock to follow, and every wait then costs more CPU time. The demand is
// storage's alone: it is no input or launch event, lengthens none of theirs and starts no CPU interconnect vote.
//
// A floor for the demand only: the thermal pass says per pass and cluster what storage may have (the input boost's level and the input
// boost's gates), and every ceiling stays above it (schedutil::Policy::target). It asks for nothing while no command is there.
#pragma once
#include <stdint.h>

namespace pianothermal::storage {

template <unsigned Domains>
class Floor {
  uint32_t busy_ = 0, permitted_ = 0;
  uint32_t level_[Domains]{};

 public:
  // Storage's word, any thread. True when it changed.
  bool request(bool busy) { return __atomic_exchange_n(&busy_, busy ? 1u : 0u, __ATOMIC_ACQ_REL) != (busy ? 1u : 0u); }
  // The thermal pass: whether boosts are allowed at all, and the level of a cluster (0: none).
  void permit(bool allowed) { __atomic_store_n(&permitted_, allowed ? 1u : 0u, __ATOMIC_RELEASE); }
  void allow(unsigned domain, unsigned level) { __atomic_store_n(&level_[domain], level, __ATOMIC_RELEASE); }
  // Input and outstanding storage share one permitted OPP, with independent lifetimes.
  unsigned level(unsigned domain, bool input = false) const
  {
    return (input || __atomic_load_n(&busy_, __ATOMIC_ACQUIRE)) && __atomic_load_n(&permitted_, __ATOMIC_ACQUIRE)
        ? __atomic_load_n(&level_[domain], __ATOMIC_ACQUIRE) : 0;
  }
};

}  // namespace pianothermal::storage
