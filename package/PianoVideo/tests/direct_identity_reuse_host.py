# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise physical-layout direct slot identity, reuse, per-page verification, mode 1, eviction and busy slots."""
import os
from pathlib import Path
import subprocess
import sys

video = Path(__file__).resolve().parents[1]
build = Path(sys.argv[1])
source = (video / 'PianoVideo.cpp').read_text()


def section(text, first, end):
    start = text.index(first)
    return text[start:text.index(end, start)]


# The real per-session layout + arena types (VideoSession.h), verbatim: NativeOwner owns one.
session_memory = section((video / 'VideoSession.h').read_text(), "// One session's arena backing", 'namespace session\n')

unit = build / 'direct_identity_reuse.cpp'
unit.write_text('''
#include <cstdio>   // snprintf: VideoDirect.h -> VideoArena.h -> VideoSmmu.h's plan() line; declare before it
#include "VideoDecodeControls.h"
#include "VideoDirect.h"
#include "vt/PianoVideoNative.h"
#include "VideoStreamState.h"
#include "RamModel.h"
#include <cassert>
#include <cstring>
#include <vector>

using namespace pianovideo;
using namespace pianovideo::session;
using IOByteCount = uint64_t;
constexpr int kIOReturnSuccess=0, kIOMapAnywhere=0, kIOMemoryMapperNone=0;
#define OSSafeReleaseNULL(p) do { (p)->release(); (p)=nullptr; } while (0)
void *kernel_task=nullptr;
void note(const char *, ...) {}
uint64_t nowUs() { return 1; }

static uint64_t gCleanCalls=0, gCleanBytes=0;
static uintptr_t gLastCleanVa=0;
static uint64_t gMapCreates=0, gMapReleases=0, gMapsLive=0;
static uintptr_t gNextMapVa=0x100000000ull;

void cleanToPoc(const uint8_t *va, uint64_t bytes) {
  ++gCleanCalls;
  gCleanBytes+=bytes;
  gLastCleanVa=reinterpret_cast<uintptr_t>(va);
}
void IOFreeData(void *p, size_t) { delete[] static_cast<uint64_t *>(p); }

struct IOMemoryMap {
  uint64_t length;
  uintptr_t va;
  uint64_t getLength() { return length; }
  uintptr_t getVirtualAddress() { return va; }
  void release() { assert(gMapsLive); --gMapsLive; ++gMapReleases; delete this; }
};
class IOMemoryDescriptor {
public:
  std::vector<uint64_t> pages;
  uint64_t length=0;
  uint64_t segmentSpan=4096;
  bool forceShortAt=false;
  unsigned shortPageIndex=0;
  unsigned refs=1, wires=0;

  static IOMemoryDescriptor contiguous(uint64_t base, uint64_t bytes, uint64_t span=4096) {
    IOMemoryDescriptor d;
    d.length=bytes;
    d.segmentSpan=span;
    const unsigned n=unsigned(bytes/4096);
    d.pages.resize(n);
    for(unsigned i=0;i<n;++i)d.pages[i]=base+4096ull*i;
    return d;
  }
  IOMemoryDescriptor clonePages() const {
    IOMemoryDescriptor d;
    d.pages=pages;
    d.length=length;
    d.segmentSpan=segmentSpan;
    return d;
  }
  uint64_t getLength() { return length; }
  void retain() { ++refs; }
  void release() { assert(refs>1); --refs; }
  int prepare() { ++wires; return 0; }
  void complete() { assert(wires); --wires; }
  uint64_t getPhysicalSegment(uint64_t offset, IOByteCount *span, int) {
    assert(wires && offset<length && !(offset&4095));
    const unsigned idx=unsigned(offset/4096);
    if(forceShortAt && idx==shortPageIndex){
      if(span)*span=2048;
      return pages[idx];
    }
    uint64_t run=4096;
    while(run<segmentSpan && idx+run/4096<pages.size() && pages[idx+run/4096]==pages[idx]+run)run+=4096;
    if(span)*span=run;
    return pages[idx];
  }
  IOMemoryMap *createMappingInTask(void *, unsigned, int) {
    ++gMapCreates;
    ++gMapsLive;
    const uintptr_t va=gNextMapVa;
    gNextMapVa+=0x10000000ull;
    return new IOMemoryMap{length, va};
  }
};

struct KernelHw {
  bool timeout=false;
  uint32_t cb=0x10000;
  uint64_t tlbSyncs=0;
  void wr(uint64_t addr, uint32_t val) {
    assert(val==0xffffffffu&&(addr==kSmmu+cb+vsmmu::kTlbiAll||addr==kSmmu+cb+vsmmu::kTlbSync));
    if(addr==kSmmu+cb+vsmmu::kTlbSync)++tlbSyncs;
  }
  uint32_t rd(uint64_t addr) { assert(addr==kSmmu+cb+vsmmu::kTlbStatus);return timeout; }
  void delayUs(unsigned) {}
  void note(const char *, ...) {}
  void cleanToPoc(const uint64_t *, uint64_t) {}
};
template<class Hw> struct Bringup {
  Hw hw;
  WriteLog writes;
  Ops<Hw> ops{hw,writes};
  struct { uint32_t cb() { return 0x10000; } } plan;
  struct { uint32_t cb() { return 0x20000; } } pixelPlan;
  struct { vsmmu::Tables pixel; } dma;
  vsmmu::Tables tables;
};
Bringup<KernelHw> gBringup;
struct NativeOp { NativeOp() {} ~NativeOp() {} };
struct { template <class T> bool attach(unsigned, T &) { return true; } template <class T> void detach(T &) {} } gNativeDispatcher;
namespace pianovideo {
namespace enc { struct Geometry; }
''' + session_memory + '''
namespace codec { struct Config {}; struct LiveRate { uint32_t admitted=0, measured=0; }; }
namespace diagnostic { struct History {}; }
namespace session {
template<class Core> struct SelfTest {
  bool rawStarted=true;
  const SessionArena *backing=nullptr;
  struct { int error=0; } r;
  struct { unsigned n=4; } psc;
  struct { bool rawHeld[stream::Raws]={}; } ledger;
  unsigned armed=~0u;
  SelfTest(Core &, Layout &) {}
  int fail(int code) { return r.error=code; }
  bool qualificationTrace() const { return false; }
  int armOutput(unsigned i, bool) { armed=i;return 0; }
};
}
}
''' + section(source, 'struct DirectTarget {', '} gDirectStats;') + '''} gDirectStats;
stream::NativeSlots<NativeOwner> gNative;
''' + section(source, 'namespace {\nuint64_t directKey', 'extern "C" void piano_video_direct_report')
    + section(source, 'extern "C" int piano_video_native_output_arm', 'extern "C" void piano_video_native_cancel')
    + '''
struct Harness {
  NativeOwner owner;
  std::vector<uint64_t> words, pixelWords, arena, uc, pristine, pixelPristine;
  uint32_t sid=0;
  uint64_t bytes=0;
  unsigned pages=0;
  bool pixelBank=false;

  void init(bool usePixelBank, uint32_t directMode, unsigned slotCount) {
    pixelBank=usePixelBank;
    gCleanCalls=0; gCleanBytes=0; gLastCleanVa=0;
    gMapCreates=0; gMapReleases=0; gMapsLive=0;
    gBringup.hw.timeout=false; gBringup.hw.tlbSyncs=0;
    gNative={}; gDirectStats={};

    auto &layout=owner.mem.layout;
    layout.rawSlots=slotCount;   // direct output's RAW pool: the slot count this case exercises
    assert(layout.init(320,240));
    ArenaIova iova;
    if(pixelBank)assert(layout.splitBanks(true)&&iova.placeLayout(layout));
    const unsigned count=vsmmu::sessionTablePages(layout.runBytes(0));
    words.assign(count*512, 0);
    arena.resize(layout.backedBytes()/4096);
    uc.resize(vsmmu::kUcPages);
    pixelWords.assign(pixelBank ? vsmmu::kPixelTablePages*512 : 0, 0);
    for(unsigned i=0;i<arena.size();++i)arena[i]=0x900000000ull+4096ull*i;
    for(unsigned i=0;i<uc.size();++i)uc[i]=0x8d0000000ull+4096ull*i;
    gBringup.tables={words.data(),0x8e0000000ull,count};
    gBringup.dma.pixel={pixelWords.data(),0x8e2000000ull,vsmmu::kPixelTablePages,true};
    gBringup.hw.cb=pixelBank?gBringup.pixelPlan.cb():gBringup.plan.cb();
    owner.mem.arena.arenaPages=arena.data();
    assert(vsmmu::build(gBringup.tables,uc.data(),unsigned(uc.size()),0x8e1000000ull));
    if(pixelBank)assert(vsmmu::build(gBringup.dma.pixel,nullptr,0,0));
    assert(buildArena(gBringup.tables,layout,arena.data(),nullptr,nullptr,&gBringup.dma.pixel));
    pristine=words;
    pixelPristine=pixelWords;

    unsigned phase=0;
    assert(!gNative.acquire(&sid,&phase));
    gNative.owner[gNative.find(sid)]=&owner;
    bytes=layout.rawBytes();
    pages=unsigned(bytes/4096);
    assert(pages>=16);
    owner.tx.psc.n=slotCount;
    owner.directMode=directMode;
    owner.plannedStride=layout.picStride();
    owner.plannedScanlines=layout.picScanlines();
    owner.directPageCap=pages;
    owner.directPages=new uint64_t[owner.directPageCap];
  }

  void checkWalkMatches(unsigned slot, const IOMemoryDescriptor &d) {
    const auto &table=pixelBank?gBringup.dma.pixel:gBringup.tables;
    const Buffer *b=owner.mem.layout.find(Raw, slot);
    assert(b);
    for(unsigned i=0;i<pages;++i)
      assert(vsmmu::walk(table, b->iova()+4096u*i)==d.pages[i]);
  }

  void releaseAll() {
    assert(!directRelease(owner));
    assert(words==pristine && pixelWords==pixelPristine);
    assert(gMapsLive==0 && gMapCreates==gMapReleases);
  }
};

// Case 1: A -> B (same pages, new surfaceID) -> C (different pages) -> D (same 4 samples, interior page differs),
// plus forced-collision per-page guard and page-order sensitivity.
static void testIdentityAndGuards(bool pixelBank, uint64_t segmentSpan)
{
  Harness h;
  h.init(pixelBank, 2, 5);

  auto A=IOMemoryDescriptor::contiguous(0xa00000000ull, h.bytes, segmentSpan);
  auto B=IOMemoryDescriptor::contiguous(0xa00000000ull, h.bytes, segmentSpan);
  auto C=IOMemoryDescriptor::contiguous(0xa10000000ull, h.bytes, segmentSpan);
  auto D=IOMemoryDescriptor::contiguous(0xa00000000ull, h.bytes, segmentSpan);

  // Pick an interior page guaranteed outside the 4 sample indices {0, pages/3, 2*(pages/3), pages-1}.
  const unsigned s0=0, s1=h.pages/3, s2=2*(h.pages/3), s3=h.pages-1;
  const unsigned interior=1;
  assert(interior!=s0 && interior!=s1 && interior!=s2 && interior!=s3);
  D.pages[interior]=0xa90000000ull;

  // Verify directKey properties: surfaceID-independent, sensitive to interior page and byte count, never zero.
  const uint64_t keyA=directKey(A.pages.data(), h.pages, h.bytes);
  const uint64_t keyB=directKey(B.pages.data(), h.pages, h.bytes);
  const uint64_t keyC=directKey(C.pages.data(), h.pages, h.bytes);
  const uint64_t keyD=directKey(D.pages.data(), h.pages, h.bytes);
  assert(keyA!=0 && keyA==keyB && keyA!=keyC && keyA!=keyD);
  assert(directKey(A.pages.data(), h.pages, h.bytes+4096)!=keyA);

  // A (pages X, surfaceID 7) -> installs 1, clean 1, map 1
  assert(piano_video_native_output_arm(h.sid, 1, &A, 7)==0);
  const unsigned slotA=h.owner.tx.armed;
  assert(slotA>=1 && slotA<5);
  assert(gDirectStats.installs==1 && gDirectStats.reuses==0);
  assert(gCleanCalls==1 && gCleanBytes==h.bytes);
  assert(gMapCreates==1 && gMapsLive==1 && gBringup.hw.tlbSyncs==1);
  assert(A.wires==1 && A.refs==2);
  IOMemoryMap *mapA=h.owner.targets[slotA].map;
  assert(h.owner.targets[slotA].memory==&A && mapA!=nullptr);
  h.checkWalkMatches(slotA, A);
  h.owner.armed=-1;

  // B (same pages X, surfaceID 8) -> reuses 1, installs still 1, no clean, no new map, B completed
  assert(piano_video_native_output_arm(h.sid, 2, &B, 8)==0);
  assert(h.owner.tx.armed==slotA);
  assert(gDirectStats.reuses==1 && gDirectStats.installs==1);
  assert(gCleanCalls==1 && gMapCreates==1 && gMapsLive==1 && gBringup.hw.tlbSyncs==1);
  assert(B.wires==0 && B.refs==1);
  assert(A.wires==1 && A.refs==2 && h.owner.targets[slotA].memory==&A && h.owner.targets[slotA].map==mapA);
  h.owner.armed=-1;

  // C (different pages Y, surfaceID 9) -> installs 2, clean 2, map 2
  assert(piano_video_native_output_arm(h.sid, 3, &C, 9)==0);
  const unsigned slotC=h.owner.tx.armed;
  assert(slotC>=1 && slotC<5 && slotC!=slotA);
  assert(gDirectStats.installs==2 && gDirectStats.reuses==1);
  assert(gCleanCalls==2 && gMapCreates==2 && gMapsLive==2 && gBringup.hw.tlbSyncs==2);
  assert(C.wires==1 && C.refs==2);
  h.checkWalkMatches(slotC, C);
  h.owner.armed=-1;

  // D (same 4 samples as A, one interior page differs, even reusing surfaceID 7) -> installs 3, not reuse
  assert(piano_video_native_output_arm(h.sid, 4, &D, 7)==0);
  const unsigned slotD=h.owner.tx.armed;
  assert(slotD>=1 && slotD<5 && slotD!=slotA && slotD!=slotC);
  assert(gDirectStats.installs==3 && gDirectStats.reuses==1);
  assert(gCleanCalls==3 && gMapCreates==3 && gMapsLive==3 && gBringup.hw.tlbSyncs==3);
  assert(D.wires==1 && D.refs==2);
  h.checkWalkMatches(slotD, D);
  h.owner.armed=-1;

  // Order sensitivity: swap two interior pages of A -> must install, not reuse.
  auto Swapped=A.clonePages();
  const unsigned interior2=2;
  assert(interior2!=s0 && interior2!=s1 && interior2!=s2 && interior2!=s3);
  const uint64_t tmpPa=Swapped.pages[interior];
  Swapped.pages[interior]=Swapped.pages[interior2];
  Swapped.pages[interior2]=tmpPa;
  assert(directKey(Swapped.pages.data(), h.pages, h.bytes)!=keyA);
  assert(piano_video_native_output_arm(h.sid, 5, &Swapped, 11)==0);
  assert(gDirectStats.installs==4 && gDirectStats.reuses==1);
  assert(gCleanCalls==4 && gMapCreates==4 && gBringup.hw.tlbSyncs==4);
  h.checkWalkMatches(h.owner.tx.armed, Swapped);
  h.owner.armed=-1;

  // Forced-collision per-page guard: even if slotA's stored key collides with E's key AND all 4 samples match,
  // a single interior page difference against slotA's SMMU leaves must force an install (not reuse).
  assert(h.owner.targets[slotA].memory==&A);
  auto E=A.clonePages();
  const unsigned interior3=h.pages-2;
  assert(interior3!=s0 && interior3!=s1 && interior3!=s2 && interior3!=s3);
  E.pages[interior3]=0xa91000000ull;
  h.owner.slots.identity[slotA]=directKey(E.pages.data(), h.pages, h.bytes);
  assert(piano_video_native_output_arm(h.sid, 6, &E, 7)==0);
  assert(h.owner.tx.armed==slotA);
  assert(gDirectStats.installs==5 && gDirectStats.reuses==1);
  assert(gCleanCalls==5 && gMapCreates==5 && gBringup.hw.tlbSyncs==5);
  assert(A.wires==0 && A.refs==1);
  assert(E.wires==1 && E.refs==2 && h.owner.targets[slotA].memory==&E);
  h.checkWalkMatches(slotA, E);
  h.owner.armed=-1;

  h.releaseAll();
  assert(A.wires==0 && A.refs==1 && B.wires==0 && B.refs==1 && C.wires==0 && C.refs==1 &&
         D.wires==0 && D.refs==1 && Swapped.wires==0 && Swapped.refs==1 && E.wires==0 && E.refs==1);

  // Also verify single direct slot (psc.n=2): D with same 4 samples as A but 1 interior page different
  // evicts and installs into slot 1 rather than falsely reusing A.
  {
    Harness s;
    s.init(pixelBank, 2, 2);
    auto a1=IOMemoryDescriptor::contiguous(0xa00000000ull, s.bytes, segmentSpan);
    auto b1=a1.clonePages();
    auto d1=a1.clonePages();
    d1.pages[1]=0xa92000000ull;
    assert(piano_video_native_output_arm(s.sid, 1, &a1, 7)==0 && s.owner.tx.armed==1);
    assert(gDirectStats.installs==1 && gDirectStats.reuses==0 && gCleanCalls==1 && gMapCreates==1);
    s.owner.armed=-1;
    assert(piano_video_native_output_arm(s.sid, 2, &b1, 8)==0 && s.owner.tx.armed==1);
    assert(gDirectStats.installs==1 && gDirectStats.reuses==1 && gCleanCalls==1 && gMapCreates==1 && b1.wires==0 && b1.refs==1);
    s.owner.armed=-1;
    assert(piano_video_native_output_arm(s.sid, 3, &d1, 7)==0 && s.owner.tx.armed==1);
    assert(gDirectStats.installs==2 && gDirectStats.reuses==1 && gCleanCalls==2 && gMapCreates==2);
    assert(a1.wires==0 && a1.refs==1 && d1.wires==1 && d1.refs==2);
    s.checkWalkMatches(1, d1);
    s.owner.armed=-1;
    s.releaseAll();
    assert(d1.wires==0 && d1.refs==1);
  }
}

// Case 2: Aerial lock-screen VT pool pattern: fresh surfaceID every frame over a small recycled set of physical layouts.
static void testPoolCycling(bool pixelBank)
{
  Harness h;
  h.init(pixelBank, 2, 4);
  std::vector<IOMemoryDescriptor> pool;
  pool.push_back(IOMemoryDescriptor::contiguous(0xa00000000ull, h.bytes, 16384));
  pool.push_back(IOMemoryDescriptor::contiguous(0xa10000000ull, h.bytes, 16384));
  auto scattered=IOMemoryDescriptor::contiguous(0xa20000000ull, h.bytes, 16384);
  for(unsigned i=0;i<h.pages;++i)scattered.pages[i]=0xa20000000ull+4096ull*((i*7919u)%65521u);
  pool.push_back(scattered);

  std::vector<IOMemoryDescriptor> frames;
  frames.reserve(30);
  for(unsigned f=0;f<30;++f){
    frames.push_back(pool[f%3]);
    assert(piano_video_native_output_arm(h.sid, f+1, &frames.back(), 1000u+f)==0);
    h.owner.armed=-1;
  }
  assert(gDirectStats.installs==3 && gDirectStats.reuses==27);
  assert(gCleanCalls==3 && gMapCreates==3 && gMapsLive==3 && gBringup.hw.tlbSyncs==3);
  for(unsigned f=0;f<30;++f){
    if(f<3)assert(frames[f].wires==1 && frames[f].refs==2);
    else assert(frames[f].wires==0 && frames[f].refs==1);
  }
  h.releaseAll();
  for(auto &d : frames)assert(d.wires==0 && d.refs==1);
}

// Case 3: Mode 1 cleans on every arm (both install and reuse), while still reusing the existing slot and map.
static void testMode1StillCleansOnReuse(bool pixelBank)
{
  Harness h;
  h.init(pixelBank, 1, 4);

  auto A=IOMemoryDescriptor::contiguous(0xa00000000ull, h.bytes, 4096);
  auto B=IOMemoryDescriptor::contiguous(0xa00000000ull, h.bytes, 4096);

  assert(piano_video_native_output_arm(h.sid, 1, &A, 7)==0);
  const unsigned slotA=h.owner.tx.armed;
  const uintptr_t vaA=h.owner.targets[slotA].map->getVirtualAddress();
  assert(gDirectStats.installs==1 && gDirectStats.reuses==0);
  assert(gCleanCalls==1 && gLastCleanVa==vaA && gMapCreates==1);
  h.owner.armed=-1;

  gLastCleanVa=0;
  assert(piano_video_native_output_arm(h.sid, 2, &B, 8)==0);
  assert(h.owner.tx.armed==slotA);
  assert(gDirectStats.installs==1 && gDirectStats.reuses==1);
  assert(gMapCreates==1 && gMapsLive==1 && gBringup.hw.tlbSyncs==1);
  assert(gCleanCalls==2 && gLastCleanVa==vaA);
  assert(B.wires==0 && B.refs==1 && A.wires==1 && A.refs==2);
  h.owner.armed=-1;

  h.releaseAll();
  assert(A.wires==0 && A.refs==1 && B.wires==0 && B.refs==1);
}

// Case 4: LRU eviction, busy slots, and descriptor/retarget refusals preserve existing slots and invariants.
static void testEvictionBusyAndRefusal(bool pixelBank)
{
  Harness h;
  h.init(pixelBank, 2, 3); // slot 0 arena; slots 1 and 2 direct

  auto X=IOMemoryDescriptor::contiguous(0xa00000000ull, h.bytes, 4096);
  auto Y=IOMemoryDescriptor::contiguous(0xa10000000ull, h.bytes, 4096);
  auto X2=IOMemoryDescriptor::contiguous(0xa00000000ull, h.bytes, 4096);
  auto Z=IOMemoryDescriptor::contiguous(0xa20000000ull, h.bytes, 4096);
  auto X3=IOMemoryDescriptor::contiguous(0xa00000000ull, h.bytes, 4096);
  auto X4=IOMemoryDescriptor::contiguous(0xa00000000ull, h.bytes, 4096);

  assert(piano_video_native_output_arm(h.sid, 1, &X, 1)==0);
  const unsigned slotX=h.owner.tx.armed;
  h.owner.armed=-1;
  assert(piano_video_native_output_arm(h.sid, 2, &Y, 2)==0);
  const unsigned slotY=h.owner.tx.armed;
  assert(slotX!=slotY);
  h.owner.armed=-1;
  assert(gDirectStats.installs==2 && gDirectStats.reuses==0);

  // Reuse X -> refreshes slotX's LRU stamp so slotY is LRU.
  assert(piano_video_native_output_arm(h.sid, 3, &X2, 3)==0);
  assert(h.owner.tx.armed==slotX && gDirectStats.reuses==1 && gDirectStats.installs==2);
  assert(X2.wires==0 && X2.refs==1);
  h.owner.armed=-1;

  // Z evicts LRU slotY (Y unwired/released; X remains resident in slotX).
  assert(piano_video_native_output_arm(h.sid, 4, &Z, 4)==0);
  assert(h.owner.tx.armed==slotY && gDirectStats.installs==3 && gDirectStats.reuses==1);
  assert(Y.wires==0 && Y.refs==1 && X.wires==1 && Z.wires==1);
  h.owner.armed=-1;

  // X still reuses slotX after eviction of slotY.
  assert(piano_video_native_output_arm(h.sid, 5, &X3, 5)==0);
  assert(h.owner.tx.armed==slotX && gDirectStats.reuses==2 && gDirectStats.installs==3);
  h.owner.armed=-1;

  // Busy slotX: arming same layout X cannot pick busy slotX; must install into free slotY instead.
  h.owner.loans[slotX]=&X;
  assert(piano_video_native_output_arm(h.sid, 6, &X4, 6)==0);
  assert(h.owner.tx.armed==slotY && gDirectStats.installs==4 && gDirectStats.reuses==2);
  assert(Z.wires==0 && Z.refs==1 && X4.wires==1 && X4.refs==2);
  h.owner.armed=-1;

  // All direct slots busy -> refuses to arena slot 0, leaves descriptor unwired.
  h.owner.loans[slotY]=&X4;
  auto Blocked=IOMemoryDescriptor::contiguous(0xa30000000ull, h.bytes, 4096);
  const uint64_t refusedBefore=gDirectStats.refusedMemory;
  assert(piano_video_native_output_arm(h.sid, 7, &Blocked, 7)==1);
  assert(h.owner.tx.armed==0 && gDirectStats.refusedMemory==refusedBefore+1);
  assert(Blocked.wires==0 && Blocked.refs==1);
  h.owner.armed=-1;
  h.owner.loans[slotX]=nullptr;
  h.owner.loans[slotY]=nullptr;

  // Short segment refusal -> arena slot 0, existing slots intact.
  auto BadSeg=IOMemoryDescriptor::contiguous(0xa40000000ull, h.bytes, 4096);
  BadSeg.forceShortAt=true;
  BadSeg.shortPageIndex=3;
  const uint64_t refusedBeforeSeg=gDirectStats.refusedMemory;
  const uint64_t cleanBeforeRefusal=gCleanCalls;
  assert(piano_video_native_output_arm(h.sid, 8, &BadSeg, 8)==1);
  assert(h.owner.tx.armed==0 && gDirectStats.refusedMemory==refusedBeforeSeg+1);
  assert(BadSeg.wires==0 && BadSeg.refs==1 && gCleanCalls==cleanBeforeRefusal);
  h.owner.armed=-1;

  // Unmanaged carveout page -> retargetRaw refuses (leaves==0), arena slot 0, existing slots intact.
  auto BadPa=IOMemoryDescriptor::contiguous(0xa50000000ull, h.bytes, 4096);
  BadPa.pages[2]=0x9c300000ull;
  const uint64_t fallbacksBefore=gDirectStats.retargetFallbacks;
  assert(piano_video_native_output_arm(h.sid, 9, &BadPa, 9)==1);
  assert(h.owner.tx.armed==0 && gDirectStats.retargetFallbacks==fallbacksBefore+1);
  assert(BadPa.wires==0 && BadPa.refs==1 && gCleanCalls==cleanBeforeRefusal);
  h.owner.armed=-1;

  // Existing slotX still reuses cleanly after refusals.
  auto X5=IOMemoryDescriptor::contiguous(0xa00000000ull, h.bytes, 4096);
  assert(piano_video_native_output_arm(h.sid, 10, &X5, 10)==0);
  assert(h.owner.tx.armed==slotX && gDirectStats.reuses==3 && gCleanCalls==cleanBeforeRefusal);
  assert(X5.wires==0 && X5.refs==1);
  h.owner.armed=-1;

  h.releaseAll();
  assert(X.wires==0 && X.refs==1 && X4.wires==0 && X4.refs==1);
}

int main()
{
  testram::bind();
  for(bool pixelBank : {false, true}){
    testIdentityAndGuards(pixelBank, 4096);
    testIdentityAndGuards(pixelBank, 16384);
    testPoolCycling(pixelBank);
    testMode1StillCleansOnReuse(pixelBank);
    testEvictionBusyAndRefusal(pixelBank);
  }
  std::puts("direct identity reuse PASS: physical layout key, cross-surfaceID reuse, per-page guard, pool cycling, mode 1, eviction and busy slots across both banks");
}
''')
binary = build / 'direct_identity_reuse_host'
checks = ['-O2'] if os.environ.get('PIANO_VIDEO_HOST_RELEASE') == '1' else [
    '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', *checks,
                '-I', str(video), '-I', str(video / 'tests'), '-I', str(video.parent / 'include'), str(unit), '-o', str(binary)], check=True)
subprocess.run([str(binary)], check=True)
