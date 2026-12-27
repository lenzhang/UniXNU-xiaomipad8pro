// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// c++ -std=c++20 -Wall -Wextra -Werror -I .. -I ../vt -I ../../include vt_surface_host.cpp -o /tmp/vt_surface_host && /tmp/vt_surface_host
// callerTest: Origin https://github.com/yzddmr6/onepluspad-2pro-macos drivers/soc/video/tests/vt_surface_host.cpp,
// commits c99d4f6e1c2477b2045036f7f126910bde5bb725 and 99d859374a0ba14bcdd493947586e5d0def44692,
// Copyright (c) 2026 yzddMr6 and contributors.
#include "vt_cancel_kernel_shim.h"
#include "PianoVideoVTSurface.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>
using namespace pianovideo::vtsurface;

// IOSurface with one 320x240 '420v' surface (ID 7) that only ownerTask may see, its pixels 8 KiB into its memory. A
// surface is reached only with the caller's task, held until release(), and every device lock is undone exactly once with
// the options it was taken with.
static void callerTest() {
  int ownerTag,otherTag;
  const task_t ownerTask=&ownerTag,otherTask=&otherTag;
  task_t lastTask=nullptr;
  std::vector<uint8_t> backing(115200);
  surfacemodel::Surface s;
  s.back(backing.data(),backing.size(),8192);
  s.layout.format=vtwire::cc("420v");s.layout.planes=2;
  s.layout.plane[0]={320,240,0,320};s.layout.plane[1]={160,120,76800,320};
  surfacemodel::find=[&](task_t task,uint32_t id){lastTask=task;return id==7&&task==ownerTask?&s:nullptr;};
  Caller c;
  assert(!resolve(otherTask,7,c)&&lastTask==otherTask&&!c.surface);
  assert(!resolve(ownerTask,0,c)&&!resolve(nullptr,7,c)&&!resolve(ownerTask,8,c)&&!s.lookups);
  assert(resolve(ownerTask,7,c)&&lastTask==ownerTask&&s.held==1);
  assert(c.memory->getLength()==backing.size()+8192&&c.offset==8192);
  assert(c.layout.id==7&&c.layout.size==115200&&pianovideo::vtcontract::surface(c.layout));
  lock(c,kLockWrite);
  lock(c,kLockReadOnly);
  assert(s.locks==1&&s.options==kLockWrite);
  release(c);
  assert(s.unlocks==1&&!c.surface&&!c.locked&&!s.held);
  release(c);
  assert(resolve(ownerTask,7,c));
  lock(c,kLockReadOnly);
  unlock(c);
  unlock(c);
  assert(s.locks==2&&s.unlocks==2&&s.options==kLockReadOnly);
  assert(waitForGpu(c)&&s.cpuLocks==1);
  s.cpuLockStatus=kIOReturnNoResources;
  assert(!waitForGpu(c)&&s.cpuLocks==1);
  s.cpuLockStatus=0;
  release(c);
  assert(s.unlocks==2&&!s.held);
  // Another holder, a second reader of the same surface, keeps its own reference.
  Caller d;
  assert(resolve(ownerTask,7,c)&&resolve(ownerTask,7,d)&&s.held==2);
  release(c);
  assert(d.layout.id==7&&s.held==1);
  release(d);
  // An allocation that leaves its memory, and memory that is gone.
  s.layout.size=backing.size()+1;
  assert(!resolve(ownerTask,7,c)&&!c.surface&&!s.held);
  s.layout.size=backing.size();
  s.offset=UINT64_MAX;
  assert(!resolve(ownerTask,7,c)&&!s.held);
  s.offset=8192;
  auto *memory=std::exchange(s.memory,nullptr);
  assert(!resolve(ownerTask,7,c)&&!s.held);
  s.memory=memory;
  // A packed picture is the surface's main record: no plane is asked for.
  s.layout.format=pianovideo::enc::kBgra;s.layout.planes=0;s.layout.plane[0]={160,120,512,704,0,4};s.layout.plane[1]={};
  assert(resolve(ownerTask,7,c)&&!c.layout.planes&&c.layout.plane[0].width==160&&c.layout.plane[0].offset==512);
  assert(c.layout.plane[0].stride==704&&c.layout.plane[0].bytesPerElement==4&&!c.layout.plane[0].nonlinear);
  release(c);
  surfacemodel::find={};
  // cachedSurfaceRoot() reuses one retained instance and releaseSurfaceRoot() drops it cleanly.
  IOService *root=cachedSurfaceRoot();
  assert(root&&root==cachedSurfaceRoot());
  releaseSurfaceRoot();
  releaseSurfaceRoot();
  // No IOSurface service: nothing is found, and nothing is cached in its place.
  IOService::surfaceRoot=nullptr;
  assert(!cachedSurfaceRoot()&&!resolve(ownerTask,7,c));
  IOService::surfaceRoot=root;
  assert(cachedSurfaceRoot()==root);
}
static void copyTest(bool ten,bool deviceMemory=false,bool packed=false) {
  using namespace pianovideo;
  native::Layout l;
  if(ten||packed){
    l.codec=vtwire::cc("hvc1");l.width=l.codedWidth=3840;l.height=l.codedHeight=2160;
    l.bitdepth=ten?10:8;l.format=vtwire::cc(ten?"x420":"420v");l.stride=ten?7680:3840;l.scanlines=2176;
    l.uvOffset=l.stride*l.scanlines;l.bytes=l.uvOffset+l.stride*((l.scanlines/2+15)&~15u);
  }
  if(deviceMemory){
    l.width-=6;l.cropLeft=2;
    l.yOffset=l.cropLeft*(ten?2:1);l.uvOffset+=l.yOffset;
  }
  const unsigned rowBytes=l.width*(ten?2:1);
  vtcontract::Surface s;s.id=7;s.format=l.format;s.planes=2;
  const uint64_t dstStride=packed?rowBytes:ten?8000:352;
  s.plane[0]={l.width,l.height,256,dstStride,0};
  s.plane[1]={l.width/2,l.height/2,256+dstStride*l.height+512,dstStride,0};
  s.size=s.plane[1].offset+dstStride*(l.height/2)+512;
  std::vector<uint8_t> src(l.bytes,0xcd),dst(s.size,0xa5),touched(s.size);
  for(unsigned p=0;p<2;++p)for(unsigned y=0;y<(p?l.height/2:l.height);++y){
    uint8_t *r=src.data()+(p?l.uvOffset:l.yOffset)+uint64_t(y)*l.stride;
    for(unsigned x=0;x<l.width;++x){
      const uint16_t value=uint16_t(((x+3*y+211*p)&1023)<<6);
      if(ten)memcpy(r+2*x,&value,2);else r[x]=uint8_t(x+3*y+71*p);
    }
  }
  if(packed){
    unsigned reads=0;
    assert(vtsurface::copyRows(l,src.size(),s,dst.data(),[&](uint8_t *out,uint64_t offset,uint32_t bytes){
      assert(reads<2&&out==dst.data()+s.plane[reads].offset);
      assert(offset==(reads?l.uvOffset:l.yOffset)&&bytes==rowBytes*(reads?l.height/2:l.height));
      ++reads;
    }));
    assert(reads==2);
  }
  assert(vtsurface::copy(l,src.size(),src.data(),s,dst.data(),deviceMemory));
  for(unsigned p=0;p<2;++p)for(unsigned y=0;y<(p?l.height/2:l.height);++y){
    const auto out=s.plane[p].offset+uint64_t(y)*s.plane[p].stride;
    assert(!memcmp(dst.data()+out,src.data()+(p?l.uvOffset:l.yOffset)+uint64_t(y)*l.stride,rowBytes));
    memset(touched.data()+out,1,rowBytes);
  }
  for(size_t i=0;i<dst.size();++i)if(!touched[i])assert(dst[i]==0xa5);
  auto bad=s;bad.format=vtwire::cc(ten?"420v":"x420");assert(!vtsurface::copy(l,src.size(),src.data(),bad,dst.data()));
  bad=s;bad.plane[1].offset=bad.plane[0].offset;assert(!vtsurface::copy(l,src.size(),src.data(),bad,dst.data()));
  bad=s;bad.plane[1].nonlinear=1;assert(!vtsurface::copy(l,src.size(),src.data(),bad,dst.data()));
  bad=s;bad.plane[1].offset=UINT64_MAX-8;assert(!vtsurface::copy(l,src.size(),src.data(),bad,dst.data()));
  bad=s;bad.plane[0].stride=rowBytes-1;assert(!vtsurface::copy(l,src.size(),src.data(),bad,dst.data()));
  assert(!vtsurface::copy(l,l.bytes-1,src.data(),s,dst.data()));
  auto badLayout=l;badLayout.uvOffset+=2;assert(!vtsurface::copy(badLayout,src.size(),src.data(),s,dst.data()));
  if(ten){bad=s;++bad.plane[0].offset;assert(!vtsurface::copy(l,src.size(),src.data(),bad,dst.data()));}

  // A noncoherent reader retains this backing across two producer rewrites.
  // memcpy/ordering alone leaves its RAM view stale; publication must cover
  // every active byte before the completion fence, without writing padding.
  struct Device {
    const std::vector<uint8_t> &cpu;
    std::vector<uint8_t> ram;
    unsigned cleans=0,completions=0;
    Device(const std::vector<uint8_t> &v):cpu(v),ram(v.size(),0){}
    void clean(const uint8_t *p,uint64_t bytes){
      const size_t offset=size_t(p-cpu.data());
      assert(offset<=cpu.size() && bytes<=cpu.size()-offset);
      memcpy(ram.data()+offset,p,size_t(bytes));++cleans;
    }
    void finish(){assert(cleans==2*(completions+1));++completions;}
  } device(dst);
  for(unsigned epoch=0;epoch<2;++epoch){
    for(unsigned p=0;p<2;++p)for(unsigned y=0;y<(p?l.height/2:l.height);++y){
      auto at=(p?l.uvOffset:l.yOffset)+uint64_t(y)*l.stride;
      for(unsigned x=0;x<rowBytes;++x)src[at+x]^=0xff;
    }
    const auto old=device.ram;
    assert(vtsurface::copy(l,src.size(),src.data(),s,dst.data()));
    bool stale=false;
    for(size_t i=0;i<dst.size();++i)if(touched[i] && old[i]!=dst[i])stale=true;
    assert(stale && device.ram==old); // the old copy+DSB contract cannot publish
    assert(vtsurface::copyAndPublish(l,src.size(),src.data(),s,dst.data(),device,deviceMemory));
    for(size_t i=0;i<dst.size();++i)if(touched[i])assert(device.ram[i]==dst[i]);
  }
  // A native RAW loan carries independently addressed wired pages.
  // Reverse page placement to catch any assumption about adjacent aliases.
  const size_t leaves = (src.size() + 4095) / 4096;
  std::vector<uint8_t> physical(leaves * 4096, 0xcd);
  std::vector<uint64_t> pages(leaves);
  for (size_t i = 0; i < leaves; ++i) {
    auto *page = physical.data() + (leaves - 1 - i) * 4096;
    const size_t count = src.size() - i * 4096;
    memcpy(page, src.data() + i * 4096, count < 4096 ? count : 4096);
    pages[i] = uintptr_t(page);
  }
  native::Frame scattered;
  scattered.layout = l;
  scattered.length = l.bytes;
  scattered.pages = pages.data();
  scattered.pageAddress = [](uint64_t address) { return reinterpret_cast<const uint8_t *>(uintptr_t(address)); };
  auto scatterDest = std::vector<uint8_t>(s.size, 0xa5);
  Device scatterDevice(scatterDest);
  assert(vtsurface::copyAndPublish(scattered,s,scatterDest.data(),scatterDevice));
  assert(scatterDest==dst && scatterDevice.cleans==2 && scatterDevice.completions==1);
  const auto cleanCalls=device.cleans;
  assert(!vtsurface::copyAndPublish(l,l.bytes-1,src.data(),s,dst.data(),device));
  assert(device.cleans==cleanCalls && device.completions==2);
}
int main() {
  copyTest(false);copyTest(true);
  copyTest(false,false,true);copyTest(true,false,true);
  copyTest(false,true);copyTest(true,true);
  callerTest();
  puts("PianoVideo VT surface tests: NV12/P010 gradients arbitrary-stride/offset padding 4K/64MiB bounds reused-noncoherent-publication caller-task-only device-lock pass");
}
