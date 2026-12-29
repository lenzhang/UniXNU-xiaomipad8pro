# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Aerial lock-screen rotation across three live sessions: a 12-surface pool per session (36 unique surfaces > 32)
over the real 3840x2176 Main10 layouts. Before the direct RAW pool was restored, each layout had 4 RAW slots (3 direct);
the cyclic rotation then missed every frame. With the pixel-window-sized pool it installs once per surface and reuses."""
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


session_memory = section((video / 'VideoSession.h').read_text(), "// One session's arena backing", 'namespace session\n')
unit = build / 'direct_aerial_slots.cpp'
unit.write_text('''
#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>
#include "VideoDecodeControls.h"
#include "VideoDirect.h"
#include "vt/PianoVideoNative.h"
#include "VideoStreamState.h"
#include "RamModel.h"

using namespace pianovideo;
using namespace pianovideo::session;
using IOByteCount = uint64_t;
constexpr int kIOReturnSuccess=0, kIOMapAnywhere=0, kIOMemoryMapperNone=0;
#define OSSafeReleaseNULL(p) do { (p)->release(); (p)=nullptr; } while (0)
void *kernel_task=nullptr;
void note(const char *, ...) {}
uint64_t nowUs() { return 1; }

static uint64_t gCleanCalls=0, gCleanBytes=0, gMapCreates=0, gMapsLive=0, gNextMapVa=0x100000000ull;
void cleanToPoc(const uint8_t *, uint64_t bytes) { ++gCleanCalls; gCleanBytes+=bytes; }
void IOFreeData(void *p, size_t) { delete[] static_cast<uint64_t *>(p); }

struct IOMemoryMap {
  uint64_t length; uintptr_t va;
  uint64_t getLength() { return length; }
  uintptr_t getVirtualAddress() { return va; }
  void release() { --gMapsLive; delete this; }
};
class IOMemoryDescriptor {
public:
  std::vector<uint64_t> pages;
  uint64_t length=0, segmentSpan=4096;
  unsigned refs=1, wires=0;
  uint64_t getLength() { return length; }
  void retain() { ++refs; }
  void release() { assert(refs>1); --refs; }
  int prepare() { ++wires; return 0; }
  void complete() { assert(wires); --wires; }
  uint64_t getPhysicalSegment(uint64_t offset, IOByteCount *span, int) {
    assert(wires && offset<length && !(offset&4095));
    const unsigned idx=unsigned(offset/4096);
    uint64_t run=4096;
    while(run<segmentSpan && idx+run/4096<pages.size() && pages[idx+run/4096]==pages[idx]+run) run+=4096;
    if(span)*span=run;
    return pages[idx];
  }
  IOMemoryMap *createMappingInTask(void *, unsigned, int) {
    ++gMapCreates; ++gMapsLive;
    const uintptr_t va=gNextMapVa; gNextMapVa+=0x10000000ull;
    return new IOMemoryMap{length, va};
  }
};

struct KernelHw {
  bool timeout=false;
  uint32_t cb=0x20000;
  uint64_t tlbSyncs=0;
  void wr(uint64_t addr, uint32_t val) {
    assert(val==0xffffffffu && (addr==kSmmu+cb+vsmmu::kTlbiAll || addr==kSmmu+cb+vsmmu::kTlbSync));
    if(addr==kSmmu+cb+vsmmu::kTlbSync) ++tlbSyncs;
  }
  uint32_t rd(uint64_t addr) { assert(addr==kSmmu+cb+vsmmu::kTlbStatus); return timeout; }
  void delayUs(unsigned) {}
  void note(const char *, ...) {}
  void cleanToPoc(const uint64_t *, uint64_t) {}
};
template<class Hw> struct Bringup {
  Hw hw; WriteLog writes; Ops<Hw> ops{hw,writes};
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
  struct { unsigned n=8; } psc;
  struct { bool rawHeld[stream::Raws]={}; } ledger;
  SelfTest(Core &, Layout &) {}
  int fail(int code) { return r.error=code; }
  bool qualificationTrace() const { return false; }
  int armOutput(unsigned i, bool) { armed=i; return 0; }
  unsigned armed=~0u;
};
}
}
''' + section(source, 'struct DirectTarget {', '} gDirectStats;') + '''} gDirectStats;
stream::NativeSlots<NativeOwner> gNative;
''' + section(source, 'namespace {\nuint64_t directKey', 'extern "C" void piano_video_direct_report')
    + section(source, 'extern "C" int piano_video_native_output_arm', 'extern "C" void piano_video_native_cancel')
    + '''
struct Totals { uint64_t installs=0, reuses=0, clean=0, syncs=0, maps=0; unsigned slots=0, rawCount=0; };

static Totals run(unsigned requestedRaw, unsigned frames, unsigned poolSize)
{
  enum { Sessions = 3 };
  gCleanCalls=0; gCleanBytes=0; gMapCreates=0; gMapsLive=0; gNextMapVa=0x100000000ull;
  gBringup.hw.timeout=false; gBringup.hw.tlbSyncs=0;
  gNative={}; gDirectStats={};

  std::unique_ptr<NativeOwner> owners[Sessions];
  std::vector<uint64_t> arenaWords[Sessions];
  std::vector<uint64_t> surfaces[Sessions][12];
  unsigned long surfacePages=0;
  ArenaIova iova;
  for (unsigned s=0; s<Sessions; ++s) {
    owners[s]=std::make_unique<NativeOwner>();
    auto &layout=owners[s]->mem.layout;
    layout.decoderInputs=stream::Inputs;
    layout.minDpb=6;                 // the aerial's SPS DPB (HEVC fixture fAerial): dpbCount 10
    layout.rawSlots=requestedRaw;    // 0: the copy layout's four RAW slots (three direct) as before
    assert(layout.initHevc(3840,2176,10));
    assert(layout.splitBanks(true) && iova.placeLayout(layout));
  }
  std::vector<uint64_t> primary(vsmmu::kMaxSessionTablePages*512), pixel(vsmmu::kPixelTablePages*512), uc(vsmmu::kUcPages);
  for(unsigned i=0;i<uc.size();++i) uc[i]=0x8d0000000ull+4096ull*i;
  gBringup.tables={primary.data(),0x8e0000000ull,vsmmu::kMaxSessionTablePages};
  gBringup.dma.pixel={pixel.data(),0x8e2000000ull,vsmmu::kPixelTablePages,true};
  gBringup.hw.cb=gBringup.pixelPlan.cb();
  assert(vsmmu::build(gBringup.tables,uc.data(),unsigned(uc.size()),0x8e1000000ull));
  assert(vsmmu::build(gBringup.dma.pixel,nullptr,0,0));

  uint32_t sid[Sessions];
  for (unsigned s=0; s<Sessions; ++s) {
    NativeOwner &o=*owners[s];
    auto &layout=o.mem.layout;
    assert(layout.rawCount>=4 && directSlotCount(layout)==layout.rawCount);
    arenaWords[s].resize(layout.backedBytes()/4096);
    for(unsigned i=0;i<arenaWords[s].size();++i)
      arenaWords[s][i]=0x900000000ull+uint64_t(s)*0x20000000ull+4096ull*i;
    o.mem.arena.arenaPages=arenaWords[s].data();
    assert(buildArena(gBringup.tables,layout,o.mem.arena.arenaPages,nullptr,nullptr,&gBringup.dma.pixel));
    unsigned phase=0;
    assert(!gNative.acquire(&sid[s],&phase));
    gNative.owner[gNative.find(sid[s])]=&o;
    o.tx.psc.n=8;                    // the aerial's firmware N
    o.directMode=2;
    o.plannedStride=layout.picStride(); o.plannedScanlines=layout.picScanlines();
    surfacePages=unsigned(layout.rawBytes()/4096);
    o.directPageCap=surfacePages;
    o.directPages=new uint64_t[o.directPageCap];
  }
  // Three independent 4K Main10 pools: 12 distinct physical layouts each (36 unique surfaces > 32).
  for (unsigned s=0; s<Sessions; ++s) {
    for (unsigned v=0; v<poolSize; ++v) {
      surfaces[s][v].resize(surfacePages);
      const uint64_t base=0xa00000000ull+uint64_t(s)*0x20000000ull+uint64_t(v)*0x2000000ull;
      for(unsigned i=0;i<surfacePages;++i) surfaces[s][v][i]=base+4096ull*i;
    }
  }
  // One descriptor per pool surface (IOMemoryDescriptor is the test's plain container here).
  struct Desc {
    IOMemoryDescriptor d;
    void init(const std::vector<uint64_t> &p, uint64_t bytes) {
      d.pages=p; d.length=bytes; d.segmentSpan=16384;
    }
  };
  std::vector<Desc> descs[Sessions];
  for (unsigned s=0; s<Sessions; ++s) {
    descs[s].resize(poolSize);
    for (unsigned v=0; v<poolSize; ++v)
      descs[s][v].init(surfaces[s][v], owners[s]->mem.layout.rawBytes());
  }
  const std::vector<uint64_t> pixelPristine=pixel, primaryPristine=primary;
  uint64_t token=1; uint32_t surfaceID=100;
  for (unsigned f=0; f<frames; ++f) {
    for (unsigned s=0; s<Sessions; ++s) {
      NativeOwner &o=*owners[s];
      o.armed=-1;   // the previous FBD was consumed and its loan returned before this arm
      const int rc=piano_video_native_output_arm(sid[s],token++,&descs[s][f%poolSize].d,surfaceID++);
      assert(rc==0);
      const unsigned armed=o.tx.armed;
      assert(armed>=1 && armed<o.mem.layout.rawCount);
    }
  }
  Totals t;
  t.installs=gDirectStats.installs; t.reuses=gDirectStats.reuses;
  t.clean=gCleanCalls; t.syncs=gBringup.hw.tlbSyncs; t.maps=gMapCreates;
  t.slots=unsigned(directSlotCount(owners[0]->mem.layout));
  t.rawCount=owners[0]->mem.layout.rawCount;
  assert(t.installs+t.reuses==uint64_t(frames)*Sessions);
  for (unsigned s=0; s<Sessions; ++s) {
    assert(!directRelease(*owners[s]));
    assert(iova.releaseLayout(owners[s]->mem.layout));
  }
  assert(gMapsLive==0);
  assert(pixel==pixelPristine && primary==primaryPristine);
  return t;
}

int main()
{
  testram::bind();
  // Before: the copy layout's four RAW slots (three direct) over a 12-surface rotation per session.
  const Totals before=run(0, 300, 12);
  assert(before.slots==4 && before.rawCount==4);
  assert(before.installs==900 && before.reuses==0 && before.clean==900 && before.syncs==900);
  // After: the direct pool (pixel window, room for four concurrent 4K sessions), psc.n 8 does not clamp it.
  const Totals after=run(DirectSlots::Max, 300, 12);
  assert(after.rawCount>12 && after.slots>8);
  assert(after.installs==36 && after.reuses==864 && after.clean==36 && after.syncs==36 && after.maps==36);
  std::printf("direct aerial slots: before %u direct of %u RAW: installs %llu reuses %llu miss %.1f%% clean %llu tlb %llu\\n",
    before.rawCount-1, before.rawCount, (unsigned long long)before.installs, (unsigned long long)before.reuses,
    100.0*before.installs/double(before.installs+before.reuses), (unsigned long long)before.clean, (unsigned long long)before.syncs);
  std::printf("direct aerial slots: after  %u direct of %u RAW: installs %llu reuses %llu miss %.1f%% clean %llu tlb %llu\\n",
    after.rawCount-1, after.rawCount, (unsigned long long)after.installs, (unsigned long long)after.reuses,
    100.0*after.installs/double(after.installs+after.reuses), (unsigned long long)after.clean, (unsigned long long)after.syncs);
  return 0;
}
''')
checks = ['-O2'] if os.environ.get('PIANO_VIDEO_HOST_RELEASE') == '1' else [
    '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', *checks,
                '-I', str(video), '-I', str(video / 'tests'), '-I', str(video.parent / 'include'), str(unit), '-o', str(build / 'direct_aerial_slots_host')], check=True)
subprocess.run([str(build / 'direct_aerial_slots_host')], check=True)
