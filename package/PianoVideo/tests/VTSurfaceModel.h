// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// IOSurface.kext as PianoVideoVTCallerSurface.h uses it: IOSurfaceRoot answers a lookup for one task, each answer is one
// retained reference, and the surface describes itself. A test says which task sees which surface with `find`; the
// references, device locks and CPU locks of each surface are counted here.
#pragma once
#ifndef PIANO_VIDEO_VT_HOST_TEST
#define PIANO_VIDEO_VT_HOST_TEST
#include "../vt/PianoVideoVTCallerSurface.h"
#undef PIANO_VIDEO_VT_HOST_TEST
#else
#include "../vt/PianoVideoVTCallerSurface.h"
#endif

namespace surfacemodel {
enum class Step {Lookup,Lock,Unlock,Release,CpuLock,CpuUnlock};

struct Surface {
  pianovideo::vtcontract::Surface layout;   // what the kernel reports; a packed surface's main record is plane[0]
  IOMemoryDescriptor *memory=nullptr;
  uint64_t offset=0;                        // where the allocation starts in its memory
  IOReturn cpuLockStatus=0;                 // not 0: the wait for the GPU's writes fails
  std::atomic<unsigned> held{0},lookups{0},locks{0},unlocks{0},cpuLocks{0};
  std::atomic<bool> locked{false};
  std::atomic<uint32_t> options{0};         // of the device lock last taken
  std::function<void(Step)> step;           // after the counters, on the calling thread
  // The memory starts `at` bytes before the pixels, so a reader that forgets the offset leaves the buffer.
  void back(void *pixels,uint64_t bytes,uint64_t at=16384){
    OSSafeReleaseNULL(memory);
    offset=at;layout.size=bytes;
    memory=IOMemoryDescriptor::over(uintptr_t(pixels)-at,bytes+at);
  }
  void note(Step s){if(step)step(s);}
  Surface()=default;
  Surface(const Surface &)=delete;
  ~Surface(){assert(!held&&!locked);OSSafeReleaseNULL(memory);}
};

struct Reference : OSObject {
  Surface &surface;
  explicit Reference(Surface &s):surface(s){++s.held;++s.lookups;}
  ~Reference() override {assert(surface.held);--surface.held;surface.note(Step::Release);}
};
inline Surface &of(const OSObject *o){
  auto *r=dynamic_cast<const Reference *>(o);assert(r&&r->surface.held);return r->surface;
}

// The surface of this ID that this task may see, or null.
inline std::function<Surface *(task_t,uint32_t)> find;

struct Root : IOService {
  OSObject *metaCast(const char *name) override {return std::strcmp(name,"IOSurfaceRoot")?nullptr:this;}
};
inline Root root;
inline const bool published=[]{IOService::surfaceRoot=&root;return true;}();
} // namespace surfacemodel

namespace pianovideo::vtsurface {
using surfacemodel::Step;
using surfacemodel::of;
OSObject *rootLookupSurface(OSObject *root,uint32_t id,task_t task){
  assert(root==&surfacemodel::root&&id&&task);
  auto *s=surfacemodel::find?surfacemodel::find(task,id):nullptr;
  if(!s)return nullptr;
  auto *reference=new surfacemodel::Reference(*s);
  s->note(Step::Lookup);
  return reference;
}
IOMemoryDescriptor *surfaceMemory(const OSObject *s){return of(s).memory;}
uint64_t surfaceAllocOffset(const OSObject *s){return of(s).offset;}
uint64_t surfaceAllocSize(const OSObject *s){return of(s).layout.size;}
uint32_t surfacePixelFormat(const OSObject *s){return of(s).layout.format;}
uint32_t surfacePlaneCount(const OSObject *s){return of(s).layout.planes;}
uint64_t surfacePlaneWidth(const OSObject *s,uint32_t p){return of(s).layout.plane[p].width;}
uint64_t surfacePlaneHeight(const OSObject *s,uint32_t p){return of(s).layout.plane[p].height;}
uint64_t surfacePlaneOffset(const OSObject *s,uint32_t p){return of(s).layout.plane[p].offset;}
uint64_t surfacePlaneBytesPerRow(const OSObject *s,uint32_t p){return of(s).layout.plane[p].stride;}
uint64_t surfacePlaneBytesPerElement(const OSObject *s,uint32_t p){return of(s).layout.plane[p].bytesPerElement;}
uint8_t surfacePlaneCompression(const OSObject *s,uint32_t p){return uint8_t(of(s).layout.plane[p].nonlinear);}
uint64_t surfaceWidth(const OSObject *s){return of(s).layout.plane[0].width;}
uint64_t surfaceHeight(const OSObject *s){return of(s).layout.plane[0].height;}
uint64_t surfaceBaseOffset(const OSObject *s){return of(s).layout.plane[0].offset;}
uint64_t surfaceBytesPerRow(const OSObject *s){return of(s).layout.plane[0].stride;}
uint64_t surfaceBytesPerElement(const OSObject *s){return of(s).layout.plane[0].bytesPerElement;}
bool surfaceIsTiled(OSObject *s){return of(s).layout.plane[0].nonlinear!=0;}
IOReturn deviceLockSurface(OSObject *o,uint32_t options){
  auto &s=of(o);assert(!s.locked);
  s.locked=true;s.options=options;++s.locks;s.note(Step::Lock);return 0;
}
IOReturn deviceUnlockSurface(OSObject *o,uint32_t options){
  auto &s=of(o);assert(s.locked&&s.options==options);
  s.locked=false;++s.unlocks;s.note(Step::Unlock);return 0;
}
IOReturn cpuLockSurface(OSObject *o,uint32_t options,uint32_t *seed){
  auto &s=of(o);assert(options==kLockReadOnly&&seed&&!s.locked);
  if(s.cpuLockStatus)return s.cpuLockStatus;
  ++s.cpuLocks;s.note(Step::CpuLock);return 0;
}
IOReturn cpuUnlockSurface(OSObject *o,uint32_t options,uint32_t *seed){
  auto &s=of(o);assert(options==kLockReadOnly&&seed&&s.cpuLocks);
  s.note(Step::CpuUnlock);return 0;
}
} // namespace pianovideo::vtsurface
