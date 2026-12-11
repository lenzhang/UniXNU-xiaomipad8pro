// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "PianoCameraABI.h"

namespace pianocamera {

constexpr uint32_t kLiveRingBytes = kPianoCameraSlots * kPianoCameraSlotBytes;
constexpr uint32_t liveSlotOffset(unsigned slot) { return slot * kPianoCameraSlotBytes; }

// Access under the service lock. The worker owns a writing slot between
// reservation and publication, and userspace owns a held slot until release.
struct LiveRing {
  bool active;
  unsigned stopWaiters;

  // The completed worker's status still belongs to the old connection until
  // its sleeping Stop calls can copy it under the lock.
  bool busy() const { return active || stopWaiters; }

  // A Stop caller leaves its wait (worker finished or its deadline passed). True when the ring became free with it: a Start
  // waiting to take over the pipeline (CameraLiveArbiter.h) must then be woken, as nothing else signals the last leave.
  bool leaveStop()
  {
    --stopWaiters;
    return !busy();
  }

  void resetSlots()
  {
    for (auto &slot : slots_) slot.state = free;
  }

  unsigned reserve(uint32_t bytes)
  {
    if (!active || !bytes || bytes > kPianoCameraSlotBytes) return kPianoCameraSlots;
    for (unsigned i = 0; i < kPianoCameraSlots; ++i) {
      if (slots_[i].state != free) continue;
      slots_[i].state = writing;
      return i;
    }
    return kPianoCameraSlots;
  }

  // Direct NV12 uses the DMA slot index. Private DMA slots are dropped. The copy callback runs only on the legacy path.
  template <class Copy>
  unsigned stagePix(uint32_t bytes, unsigned dmaSlot, const uint8_t *copySource, Copy copy)
  {
    if (copySource) {
      const unsigned slot = reserve(bytes);
      if (slot < kPianoCameraSlots) copy(slot, copySource, bytes);
      return slot;
    }
    if (!active || !bytes || bytes > kPianoCameraSlotBytes || dmaSlot >= kPianoCameraSlots ||
        slots_[dmaSlot].state != free)
      return kPianoCameraSlots;
    slots_[dmaSlot].state = writing;
    return dmaSlot;
  }

  // The DMA worker samples this under the service lock before completing the current target.
  unsigned freeSlots() const
  {
    unsigned mask = 0;
    for (unsigned slot = 0; slot < kPianoCameraSlots; ++slot)
      if (slots_[slot].state == free) mask |= 1u << slot;
    return mask;
  }

  void discardWrite(unsigned slot) { slots_[slot].state = free; }

  void publish(const PianoCameraLiveFrame &frame)
  {
    slots_[frame.slot] = {ready, frame};
  }

  const PianoCameraLiveFrame *leaseOldest()
  {
    Slot *oldest = nullptr;
    for (auto &slot : slots_)
      if (slot.state == ready && (!oldest || slot.frame.sequence < oldest->frame.sequence)) oldest = &slot;
    if (!oldest) return nullptr;
    oldest->state = held;
    return &oldest->frame;
  }

  bool release(unsigned index, uint64_t sequence)
  {
    if (index >= kPianoCameraSlots) return false;
    Slot &slot = slots_[index];
    if (slot.state != held || slot.frame.sequence != sequence) return false;
    slot.state = free;
    return true;
  }

 private:
  enum State { free, writing, ready, held };
  struct Slot {
    State state;
    PianoCameraLiveFrame frame;
  };
  Slot slots_[kPianoCameraSlots];
};

}  // namespace pianocamera
