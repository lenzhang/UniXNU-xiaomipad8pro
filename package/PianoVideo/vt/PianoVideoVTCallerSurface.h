// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 OnePlus Pad 2 Pro macOS Port Contributors.
// Copyright (c) 2026 Leo Zhang.
// Origin: https://github.com/yzddmr6/onepluspad-2pro-macos drivers/soc/video/vt/Sm8750VideoVTCallerSurface.h, commits
// c99d4f6e1c2477b2045036f7f126910bde5bb725 (the lookup, its lifetime and the device lock) and
// 99d859374a0ba14bcdd493947586e5d0def44692 (the cached IOSurfaceRoot). Piano: names, the third plane, a plane's bytes per
// element and the packed 'BGRA' picture its encoder reads.
//
// A client's IOSurface as AppleAVD, AppleAVE2 and AppleVideoToolboxParavirtualization reach theirs:
// IOSurfaceRoot::lookupSurface with the task that opened the user client admits only what that task may see.
// No IOSurfaceRoot user client is opened for the client's task: stopping one clears the creator of every surface of that
// task, and its later lookups are refused.
#pragma once
#ifndef PIANO_VIDEO_VT_HOST_TEST
#include <IOKit/IOService.h>
#include <IOKit/IOMemoryDescriptor.h>
#endif
#include "PianoVideoVTContract.h"

namespace pianovideo {
namespace vtsurface {

// IOSurface.kext's exported members, called with the object first. A writing device unlock bumps the seed.
OSObject *rootLookupSurface(OSObject *root, uint32_t id, task_t task)
  __asm("__ZN13IOSurfaceRoot13lookupSurfaceEjP4task");
IOMemoryDescriptor *surfaceMemory(const OSObject *surface) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");
uint64_t surfaceAllocOffset(const OSObject *surface) __asm("__ZNK9IOSurface14getAllocOffsetEv");
uint64_t surfaceAllocSize(const OSObject *surface) __asm("__ZNK9IOSurface12getAllocSizeEv");
uint32_t surfacePixelFormat(const OSObject *surface) __asm("__ZNK9IOSurface14getPixelFormatEv");
uint32_t surfacePlaneCount(const OSObject *surface) __asm("__ZNK9IOSurface13getPlaneCountEv");
uint64_t surfacePlaneWidth(const OSObject *surface, uint32_t plane) __asm("__ZNK9IOSurface13getPlaneWidthEj");
uint64_t surfacePlaneHeight(const OSObject *surface, uint32_t plane) __asm("__ZNK9IOSurface14getPlaneHeightEj");
uint64_t surfacePlaneOffset(const OSObject *surface, uint32_t plane) __asm("__ZNK9IOSurface14getPlaneOffsetEj");
uint64_t surfacePlaneBytesPerRow(const OSObject *surface, uint32_t plane)
  __asm("__ZNK9IOSurface19getPlaneBytesPerRowEj");
uint64_t surfacePlaneBytesPerElement(const OSObject *surface, uint32_t plane)
  __asm("__ZNK9IOSurface23getPlaneBytesPerElementEj");
uint8_t surfacePlaneCompression(const OSObject *surface, uint32_t plane)
  __asm("__ZNK9IOSurface25getCompressionTypeOfPlaneEj");
// The main record, which is the picture of a packed surface: that one has no planes.
uint64_t surfaceWidth(const OSObject *surface) __asm("__ZNK9IOSurface8getWidthEv");
uint64_t surfaceHeight(const OSObject *surface) __asm("__ZNK9IOSurface9getHeightEv");
uint64_t surfaceBaseOffset(const OSObject *surface) __asm("__ZNK9IOSurface13getBaseOffsetEv");
uint64_t surfaceBytesPerRow(const OSObject *surface) __asm("__ZNK9IOSurface14getBytesPerRowEv");
uint64_t surfaceBytesPerElement(const OSObject *surface) __asm("__ZNK9IOSurface18getBytesPerElementEv");
bool surfaceIsTiled(OSObject *surface) __asm("__ZN9IOSurface7isTiledEv");
IOReturn deviceLockSurface(OSObject *surface, uint32_t options) __asm("__ZN9IOSurface17deviceLockSurfaceEj");
IOReturn deviceUnlockSurface(OSObject *surface, uint32_t options) __asm("__ZN9IOSurface19deviceUnlockSurfaceEj");
// The CPU lock. Taken for reading it returns once the GPU retired the last job that writes the surface.
IOReturn cpuLockSurface(OSObject *surface, uint32_t options, uint32_t *seed) __asm("__ZN9IOSurface11lockSurfaceEjPj");
IOReturn cpuUnlockSurface(OSObject *surface, uint32_t options, uint32_t *seed) __asm("__ZN9IOSurface13unlockSurfaceEjPj");

constexpr uint32_t kLockWrite = 0;
constexpr uint32_t kLockReadOnly = 1;  // kIOSurfaceLockReadOnly, IOSurfaceTypes.h

// Held from resolve() to release(); layout's plane offsets count from `offset` in the surface's own memory.
struct Caller {
  OSObject *surface = nullptr;
  IOMemoryDescriptor *memory = nullptr;
  uint64_t offset = 0;
  vtcontract::Surface layout;
  uint32_t lockOptions = 0;
  bool locked = false;
};

inline void lock(Caller &c, uint32_t options)
{
  if (!c.surface || c.locked) return;
  deviceLockSurface(c.surface, options);
  c.lockOptions = options;
  c.locked = true;
}

inline void unlock(Caller &c)
{
  if (!c.locked) return;
  deviceUnlockSurface(c.surface, c.lockOptions);
  c.locked = false;
}

inline void release(Caller &c)
{
  unlock(c);
  OSSafeReleaseNULL(c.surface);
  c = Caller();
}

// A client submits a frame when its GPU work is scheduled, not when it is done.
inline bool waitForGpu(const Caller &c)
{
  uint32_t seed = 0;
  if (cpuLockSurface(c.surface, kLockReadOnly, &seed)) return false;
  cpuUnlockSurface(c.surface, kLockReadOnly, &seed);
  return true;
}

#ifdef KERNEL
// Defined once, in PianoVideoVTHost.cpp: the kext link does not coalesce weak definitions across objects.
extern "C" IOService **piano_video_surface_root_slot(void);
inline IOService **surfaceRootSlot() { return piano_video_surface_root_slot(); }
#else
inline IOService **surfaceRootSlot()
{
  static IOService *sRoot = nullptr;
  return &sRoot;
}
#endif

// Cache the boot-time IOSurfaceRoot service to avoid an IORegistry dictionary
// allocation and tree walk on every decode/encode frame.
inline IOService *cachedSurfaceRoot()
{
  IOService **slot = surfaceRootSlot();
  IOService *root = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
  if (root) return root;
  OSDictionary *matching = IOService::nameMatching("IOSurfaceRoot");
  IOService *found = matching ? IOService::copyMatchingService(matching) : nullptr;
  OSSafeReleaseNULL(matching);
  if (!found) return nullptr;
  if (!found->metaCast("IOSurfaceRoot")) {
    found->release();
    return nullptr;
  }
  IOService *expected = nullptr;
  if (!__atomic_compare_exchange_n(slot, &expected, found, false, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
    found->release();
    return expected;
  }
  return found;
}

inline void releaseSurfaceRoot()
{
  IOService *old = __atomic_exchange_n(surfaceRootSlot(), nullptr, __ATOMIC_ACQ_REL);
  OSSafeReleaseNULL(old);
}

// False with nothing held when IOSurface refuses the task or the allocation lies outside its memory.
inline bool resolve(task_t task, uint32_t id, Caller &c)
{
  c = Caller();
  if (!task || !id) return false;
  IOService *root = cachedSurfaceRoot();
  OSObject *surface = root ? rootLookupSurface(root, id, task) : nullptr;
  if (!surface) return false;
  c.surface = surface;
  c.memory = surfaceMemory(surface);
  c.offset = surfaceAllocOffset(surface);
  vtcontract::Surface &v = c.layout;
  v.id = id;
  v.size = surfaceAllocSize(surface);
  v.format = surfacePixelFormat(surface);
  v.planes = surfacePlaneCount(surface);
  for (uint32_t p = 0; p < 3 && p < v.planes; ++p)
    v.plane[p] = {surfacePlaneWidth(surface, p), surfacePlaneHeight(surface, p), surfacePlaneOffset(surface, p),
                  surfacePlaneBytesPerRow(surface, p), surfacePlaneCompression(surface, p),
                  uint32_t(surfacePlaneBytesPerElement(surface, p))};
  if (!v.planes)
    v.plane[0] = {surfaceWidth(surface), surfaceHeight(surface), surfaceBaseOffset(surface), surfaceBytesPerRow(surface),
                  surfaceIsTiled(surface) ? 1u : 0u, uint32_t(surfaceBytesPerElement(surface))};
  if (c.memory && c.offset <= c.memory->getLength() && v.size <= c.memory->getLength() - c.offset) return true;
  release(c);
  return false;
}

} // namespace vtsurface
} // namespace pianovideo
