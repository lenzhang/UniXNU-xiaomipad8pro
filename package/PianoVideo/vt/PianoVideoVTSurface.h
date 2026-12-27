// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#pragma once
#include <stdint.h>
#include "PianoVideoVTContract.h"

namespace pianovideo { namespace vtsurface {
inline void copyDeviceRow(uint8_t *dst,const volatile uint8_t *src,uint32_t bytes) {
  uint32_t i=0;
  for(;i<bytes && (reinterpret_cast<uintptr_t>(src+i)&7);++i)dst[i]=src[i];
  using Word = uint64_t __attribute__((may_alias));
  for(;bytes-i>=sizeof(Word);i+=sizeof(Word)){
    const uint64_t word=*reinterpret_cast<const volatile Word *>(src+i);
    memcpy(dst+i,&word,sizeof word);
  }
  for(;i<bytes;++i)dst[i]=src[i];
}

// Shared checked copy used by the worker and host gradients. Source and guest
// rowBytes/plane offsets are independently validated; only active samples move.
template<class ReadRow>
inline bool copyRows(const native::Layout &l,uint64_t length,const vtcontract::Surface &surface,uint8_t *dst,ReadRow read) {
  if(!dst||!vtcontract::layout(l,length)||!vtcontract::surface(surface,l.width,l.height,l.format))return false;
  const uint32_t rowBytes=l.width*(l.bitdepth==10?2:1);
  for(unsigned p=0;p<2;++p){
    const uint32_t rows=p?l.height/2:l.height;
    const uint64_t offset=p?l.uvOffset:l.yOffset;
    const auto &plane=surface.plane[p];
    auto *out=dst+plane.offset;
    // Keep the scanline gap out of the copy. For packed planes the page
    // reader can consume each leaf once, even when rows split that leaf.
    if(l.stride==rowBytes&&plane.stride==rowBytes)read(out,offset,rows*rowBytes);
    else for(uint32_t y=0;y<rows;++y)
      read(out+uint64_t(y)*plane.stride,offset+uint64_t(y)*l.stride,rowBytes);
  }
  return true;
}
inline bool copy(const native::Layout &l,uint64_t length,const volatile uint8_t *src,
                 const vtcontract::Surface &surface,uint8_t *dst,bool deviceMemory=false) {
  return src && copyRows(l,length,surface,dst,[&](uint8_t *out,uint64_t offset,uint32_t bytes) {
    if(deviceMemory)copyDeviceRow(out,src+offset,bytes);
    else memcpy(out,const_cast<const uint8_t *>(src+offset),bytes);
  });
}
inline bool copy(const native::Frame &f,const vtcontract::Surface &surface,uint8_t *dst) {
  if (!f.pages || !f.pageAddress) return copy(f.layout,f.length,f.cpu,surface,dst,f.deviceMemory);
  return copyRows(f.layout,f.length,surface,dst,[&](uint8_t *out,uint64_t offset,uint32_t bytes) {
    while (bytes) {
      const unsigned within = unsigned(offset % 4096);
      const unsigned chunk = bytes < 4096 - within ? bytes : 4096 - within;
      memcpy(out,f.pageAddress(f.pages[offset / 4096])+within,chunk);
      out += chunk;
      offset += chunk;
      bytes -= chunk;
    }
  });
}
// A retained GPU import need not perform another CPU cache clean on reuse.
// Publish both written plane extents while their temporary CPU mapping is valid.
// Padding inside a plane extent is safe to clean, but is never overwritten.
template<class Publisher>
inline bool copyAndPublish(const native::Frame &f,const vtcontract::Surface &surface,uint8_t *dst,Publisher &publisher) {
  if(!copy(f,surface,dst))return false;
  const auto &l = f.layout;
  const uint64_t rowBytes=uint64_t(l.width)*(l.bitdepth==10?2:1);
  for(unsigned p=0;p<2;++p){
    const uint64_t rows=p?l.height/2:l.height;
    publisher.clean(dst+surface.plane[p].offset,(rows-1)*surface.plane[p].stride+rowBytes);
  }
  publisher.finish();
  return true;
}
template<class Publisher>
inline bool copyAndPublish(const native::Layout &l,uint64_t length,const volatile uint8_t *src,
                           const vtcontract::Surface &surface,uint8_t *dst,Publisher &publisher,bool deviceMemory=false) {
  native::Frame f;
  f.layout = l;
  f.length = uint32_t(length);
  if (f.length != length) return false;
  f.cpu = src;
  f.deviceMemory = deviceMemory;
  return copyAndPublish(f,surface,dst,publisher);
}
} }
