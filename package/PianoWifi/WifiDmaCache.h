// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace pianowifi {

constexpr uintptr_t kDpPayloadAlign = 64;

inline uintptr_t dmaCacheLineBytes()
{
#if defined(__aarch64__)
  uint64_t ctr;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  return uintptr_t(4) << ((ctr >> 16) & 15);
#else
  return kDpPayloadAlign;
#endif
}

template <class Visit>
inline void forEachDmaCacheLine(const void *start, size_t length, uintptr_t line, Visit visit)
{
  if (!length) return;
  const uintptr_t first = uintptr_t(start) & ~(line - 1);
  const uintptr_t end = uintptr_t(start) + length;
  for (uintptr_t at = first; at < end; at += line) visit(at);
}

template <bool Invalidate>
inline void writeDmaCacheLines(const void *start, size_t length, uintptr_t line)
{
#if defined(__aarch64__)
  forEachDmaCacheLine(start, length, line, [](uintptr_t at) {
    if constexpr (Invalidate) __asm__ volatile("dc civac, %0" :: "r"(at) : "memory");
    else __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
  });
#else
  (void)start;
  (void)length;
  (void)line;
#endif
}

// The chip's own pointer, and then the descriptors it points past: the two loads must not be reordered, or a descriptor could
// be read before the write that filled it. Include the DMA master in the barrier domain.
inline uint32_t dmaLoadPointer(const volatile uint32_t *at)
{
  if (!at) return 0;
  const uint32_t value = *at;
#if defined(__aarch64__)
  __asm__ volatile("dmb oshld" ::: "memory");
#else
  __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
  return value;
}

inline void dmaCacheBarrier()
{
#if defined(__aarch64__)
  __asm__ volatile("dsb sy" ::: "memory");
#else
  __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

template <bool Invalidate>
inline void maintainDmaCache(const void *start, size_t length, uintptr_t line)
{
  writeDmaCacheLines<Invalidate>(start, length, line);
  dmaCacheBarrier();
}

struct DmaCache {
  using Maintain = void (*)(const void *, size_t, uintptr_t);
  uintptr_t line = 0;  // zero selects the WC payload path
  Maintain clean = maintainDmaCache<false>;
  Maintain invalidate = maintainDmaCache<true>;
};

}  // namespace pianowifi
