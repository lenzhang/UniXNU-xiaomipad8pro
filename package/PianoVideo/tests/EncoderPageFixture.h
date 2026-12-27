// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic pages behind vt_cancel_kernel_shim.h's getPhysicalSegment.
#pragma once
#include <PianoRam.h>
namespace aperture {
constexpr uint64_t base = 0x10000000;
inline const uint8_t *bytes = nullptr;
inline uint64_t noncacheable = 0;
inline unsigned reads = 0;
}
namespace pianoram {
inline bool linearMapped(uint64_t page) { return aperture::bytes && page >= aperture::base; }
inline bool pageManaged(uint64_t page) { return linearMapped(page); }
}
constexpr unsigned VM_WIMG_MASK = 3, VM_WIMG_USE_DEFAULT = 0, VM_WIMG_COPYBACK = 1;
inline unsigned pmap_cache_attributes(uint64_t page) {
  return page == aperture::noncacheable ? 2 : VM_WIMG_COPYBACK;
}
inline uintptr_t phystokv(uint64_t page) {
  assert(pianoram::pageOf(page) != aperture::noncacheable);
  ++aperture::reads;
  return uintptr_t(aperture::bytes) + (page - aperture::base);
}
