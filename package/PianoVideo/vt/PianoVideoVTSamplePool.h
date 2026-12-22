// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "PianoVideoVTContract.h"
#include "../VideoStreamState.h"

namespace pianovideo {

// One pool per VT transport. The serialized selector gets its own slot so
// ACKs and cancellation can reach the worker even when all AU credits are held.
class SamplePool {
  struct Slot {
    uint8_t *bytes = nullptr;
    uint32_t capacity = 0;
    bool leased = false;
  };

public:
  static constexpr unsigned SampleSlots = stream::kMaxNativeSessions * stream::Credits;

  class Lease {
    SamplePool *pool = nullptr;
    Slot *slot = nullptr;
    Lease(SamplePool &owner, Slot &storage) : pool(&owner), slot(&storage) {}
    friend class SamplePool;

  public:
    Lease() = default;
    Lease(const Lease &) = delete;
    Lease &operator=(const Lease &) = delete;
    Lease(Lease &&other) { *this = static_cast<Lease &&>(other); }
    Lease &operator=(Lease &&other)
    {
      if (this != &other) {
        reset();
        pool = other.pool;
        slot = other.slot;
        other.slot = nullptr;
      }
      return *this;
    }
    ~Lease() { reset(); }
    uint8_t *data() const { return slot ? slot->bytes : nullptr; }
    void reset()
    {
      if (!slot) return;
      pool->release(*slot);
      slot = nullptr;
    }
  };

  SamplePool() = default;
  SamplePool(const SamplePool &) = delete;
  SamplePool &operator=(const SamplePool &) = delete;
  ~SamplePool()
  {
    // The transport has joined its workers before destroying the pool.
    if (ingress.bytes) IOFree(ingress.bytes, ingress.capacity);
    if (lock) {
      trimSamples();
      IOLockFree(lock);
    }
  }
  bool ready() const { return lock != nullptr; }

  Lease snapshot(uint32_t size) { return acquire(size, &ingress, 1); }
  Lease sample(uint32_t size) { return acquire(size, samples, SampleSlots); }

  void trimSamples()
  {
    IOLockLock(lock);
    for (auto &slot : samples) {
      if (slot.leased || !slot.bytes) continue;
      IOFree(slot.bytes, slot.capacity);
      slot = {};
    }
    IOLockUnlock(lock);
  }

private:
  IOLock *lock = IOLockAlloc();
  Slot ingress;
  Slot samples[SampleSlots];

  Lease acquire(uint32_t size, Slot *slots, unsigned count)
  {
    if (!size || size > vtcontract::kMaxMessageBytes) return {};
    uint32_t capacity = 4096;
    while (capacity < size) capacity *= 2;

    Slot *fit = nullptr, *grow = nullptr;
    IOLockLock(lock);
    for (unsigned i = 0; i < count; ++i) {
      auto &slot = slots[i];
      if (slot.leased) continue;
      if (slot.capacity >= size) {
        if (!fit || slot.capacity < fit->capacity) fit = &slot;
        if (slot.capacity == capacity) break;
      } else if (!grow || slot.capacity < grow->capacity) {
        grow = &slot;
      }
    }
    Slot *slot = fit ? fit : grow;
    if (slot) slot->leased = true;
    IOLockUnlock(lock);
    if (!slot) return {};

    if (!fit) {
      // No other caller can see this storage until the lease is returned.
      auto *bytes = static_cast<uint8_t *>(IOMalloc(capacity));
      if (!bytes) {
        release(*slot);
        return {};
      }
      if (slot->bytes) IOFree(slot->bytes, slot->capacity);
      slot->bytes = bytes;
      slot->capacity = capacity;
    }
    return Lease(*this, *slot);
  }

  void release(Slot &slot)
  {
    IOLockLock(lock);
    slot.leased = false;
    IOLockUnlock(lock);
  }
};

} // namespace pianovideo

extern "C" pianovideo::SamplePool *droidvm_vthost_sample_pool(void *host);
