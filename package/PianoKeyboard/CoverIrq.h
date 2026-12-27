// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared TLMM wake slot and deadline selection adapted from Sm8750Irq.h
// and KeyboardUart.cpp (NOTICE-full-buttons-1227.md). One worker owns all
// latch acknowledgements, WN8030 transactions and display/LED requests.
#pragma once
#include "../common/PianoIrq.h"
#include "CoverPower.h"

namespace pianokeyboard {

// Zero means immediate. The no-deadline value selects an untimed wait,
// never an interval passed to XNU.
struct Earliest {
  static constexpr uint32_t forever = UINT32_MAX;
  uint64_t at = 0;
  void add(uint64_t t)
  {
    if (t && (!at || t < at)) at = t;
  }
  uint32_t waitMs(uint64_t now) const
  {
    if (!at) return forever;
    if (at <= now) return 0;
    return uint32_t(at - now);  // all sources are bounded by the keyboard's protocol/configuration
  }
};

struct CoverIrq {
  using Pin = pianoirq::tlmm::Pin;
  Pin data{}, hall{}, status{};
  pianoirq::Waiter control{};
  Pin *first = nullptr;
  uint32_t entries = 0;

  // The first usable pin owns the common event, including Hall-only
  // bring-up. Publish that address once, before any wait can begin.
  bool open(Pin &pin, unsigned gpio, uintptr_t page, pianoirq::tlmm::Trigger trigger,
            char *why, size_t size)
  {
    const unsigned slot = first ? first->slot : pianoirq::tlmm::kSlots;
    if (!pin.open("PianoKeyboard", gpio, page, trigger, why, size, true, slot)) return false;
    if (!first) __atomic_store_n(&first, &pin, __ATOMIC_RELEASE);
    return true;
  }

  void kick()
  {
    control.kick();
    if (Pin *pin = __atomic_load_n(&first, __ATOMIC_ACQUIRE)) pin->wakeWaiter();
  }

  // Snapshot control before processing requests. Recheck every latch and
  // the levels after arm, then waitFor checks both generations on either
  // side of assert_wait. An IRQ never clears a latch.
  template<class Ready>
  void wait(uint32_t seenControl, uint32_t ms, bool frames, Ready ready)
  {
    if (!ms) return;
    const bool useData = frames && data.live();
    const bool useHall = hall.live(), useStatus = status.live();
    Pin *event = useData ? &data : useHall ? &hall : useStatus ? &status : nullptr;
    const uint32_t seen = event ? event->gen() : 0;
    if (useHall) hall.arm();
    if (useStatus) status.arm();
    if (useData) data.arm();
    if (!(useData && data.latched()) && !(useHall && hall.latched()) &&
        !(useStatus && status.latched()) && !ready()) {
      if (event) {
        // A storm can retire the line between calculating ms and arming.
        if (event->live())
          pianoirq::waitFor(&event->s->gen[event->wakeSlot], seen, ms, ms != Earliest::forever,
                            false, &control.gen, seenControl);
      } else if (ms != Earliest::forever) {
        control.wait(seenControl, ms, false);
      }
    }
    if (useData) data.mask();
    if (useHall) hall.mask();
    if (useStatus) status.mask();
    if (event && event->gen() != seen) ++entries;
  }
};

}  // namespace pianokeyboard
