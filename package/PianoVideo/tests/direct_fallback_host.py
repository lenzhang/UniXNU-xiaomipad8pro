# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Drive the production native arm and release functions with a modeled video bank."""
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


unit = build / 'direct_fallback.cpp'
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
void cleanToPoc(const uint8_t *, uint64_t) {}
void IOFreeData(void *p, size_t) { delete[] static_cast<uint64_t *>(p); }

struct IOMemoryMap {
  uint64_t length;
  uint64_t getLength() { return length; }
  uintptr_t getVirtualAddress() { return 0; }
  void release() { delete this; }
};
class IOMemoryDescriptor {
public:
  uint64_t page, length;
  unsigned refs=1, wires=0;
  uint64_t getLength() { return length; }
  void retain() { ++refs; }
  void release() { assert(refs>1); --refs; }
  int prepare() { ++wires; return 0; }
  void complete() { assert(wires); --wires; }
  uint64_t getPhysicalSegment(uint64_t offset, IOByteCount *span, int) {
    assert(wires&&offset<length);
    if(span)*span=4096;
    return page+offset;
  }
  IOMemoryMap *createMappingInTask(void *, unsigned, int) { return new IOMemoryMap{length}; }
};

struct KernelHw {
  bool timeout=false;
  uint32_t cb=0x10000;
  void wr(uint64_t addr, uint32_t val) {
    assert(val==0xffffffffu&&(addr==kSmmu+cb+vsmmu::kTlbiAll||addr==kSmmu+cb+vsmmu::kTlbSync));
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
// The core-op lock and the response dispatcher the extracted owner/destructor and entry points name (video-multi b/1, b/2);
// this model drives one session at a time, so the lock is trivial and every attach succeeds.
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
  struct { unsigned n=2; } psc;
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
// The production slot registry (VideoStreamState.h): one lease and one owner per live session.
stream::NativeSlots<NativeOwner> gNative;
''' + section(source, 'namespace {\nuint64_t directKey', 'extern "C" void piano_video_direct_report')
    + section(source, 'extern "C" int piano_video_native_output_arm', 'extern "C" void piano_video_native_cancel')
    + '''
static void run(bool oldMapping, bool restoreTimeout, bool pixelBank)
{
  auto &core=gBringup;
  NativeOwner owner;
  auto &layout=owner.mem.layout;
  layout.rawSlots=2;   // one direct slot beside the arena's slot 0: every install retargets that slot
  assert(layout.init(320,240));
  ArenaIova iova;
  if(pixelBank)assert(layout.splitBanks(true)&&iova.placeLayout(layout));
  const unsigned count=vsmmu::sessionTablePages(layout.runBytes(0));
  std::vector<uint64_t> words(count*512), arena(layout.backedBytes()/4096), uc(vsmmu::kUcPages);
  std::vector<uint64_t> pixelWords(pixelBank ? vsmmu::kPixelTablePages*512 : 0);
  for(unsigned i=0;i<arena.size();++i)arena[i]=0x900000000ull+4096ull*i;
  for(unsigned i=0;i<uc.size();++i)uc[i]=0x8d0000000ull+4096ull*i;
  core.tables={words.data(),0x8e0000000ull,count};
  core.dma.pixel={pixelWords.data(),0x8e2000000ull,vsmmu::kPixelTablePages,true};
  core.hw.cb=pixelBank?core.pixelPlan.cb():core.plan.cb();
  owner.mem.arena.arenaPages=arena.data();
  assert(vsmmu::build(core.tables,uc.data(),unsigned(uc.size()),0x8e1000000ull));
  if(pixelBank)assert(vsmmu::build(core.dma.pixel,nullptr,0,0));
  assert(buildArena(core.tables,layout,arena.data(),nullptr,nullptr,&core.dma.pixel));
  const auto pristine=words;
  const auto pixelPristine=pixelWords;
  const Buffer &slot0=*layout.find(Raw,0),&slot1=*layout.find(Raw,1);
  gNative={};gDirectStats={};
  uint32_t sid;
  unsigned phase=0;
  assert(!gNative.acquire(&sid,&phase));
  gNative.owner[gNative.find(sid)]=&owner;
  const uint64_t bytes=layout.rawBytes();
  owner.directMode=2;owner.plannedStride=layout.picStride();owner.plannedScanlines=layout.picScanlines();
  owner.directPageCap=bytes/4096;owner.directPages=new uint64_t[owner.directPageCap];
  IOMemoryDescriptor old{0xa00000000ull,bytes}, next{0xa10000000ull,bytes}, later{0xa20000000ull,bytes};
  core.hw.timeout=false;
  if(oldMapping){
    assert(!piano_video_native_output_arm(sid,1,&old,41)&&owner.tx.armed==1&&old.wires==1);
    owner.armed=-1; // the worker consumed the first FBD and returned its loan
  }
  core.hw.timeout=true;
  const unsigned previousArm=owner.tx.armed;
  const int failed=piano_video_native_output_arm(sid,2,&next,42);
  assert(failed==kErrSmmu&&owner.tx.r.error==kErrSmmu&&owner.tx.armed==previousArm);
  assert(next.wires==1&&next.refs==2&&old.wires==unsigned(oldMapping));
  const auto &table=pixelBank?core.dma.pixel:core.tables;
  assert(vsmmu::walk(table,slot0.iova())==arena[slot0.off/4096]);
  assert(vsmmu::walk(table,slot1.iova())==next.page);
  assert(piano_video_native_output_arm(sid,3,&later,43)==kErrSmmu&&owner.tx.armed==previousArm&&!later.wires);
  assert(next.wires==1&&gDirectStats.tlbFailures==1);
  core.hw.timeout=restoreTimeout;
  const int rc=directRelease(owner); // native close has confirmed the HFI fence
  assert(words==pristine&&pixelWords==pixelPristine);
  if(restoreTimeout){
    assert(rc==kErrSmmu&&next.wires==1&&old.wires==unsigned(oldMapping));
    assert(gDirectStats.leaked==1&&!gDirectStats.restored);
    // Simulate reboot of the model by confirming the invalidation now.
    core.hw.timeout=false;assert(!directRelease(owner));
  }else assert(!rc&&!gDirectStats.leaked);
  assert(!next.wires&&!old.wires&&next.refs==1&&old.refs==1&&gDirectStats.restored==1);
}

int main()
{
  testram::bind();
  for(bool pixelBank:{false,true})
    for(bool oldMapping:{false,true})
      for(bool restoreTimeout:{false,true})run(oldMapping,restoreTimeout,pixelBank);
  std::puts("direct retarget failure PASS: eight install/eviction and restore-timeout combinations across both banks");
}
''')
binary = build / 'direct_fallback_host'
checks = ['-O2'] if os.environ.get('PIANO_VIDEO_HOST_RELEASE') == '1' else [
    '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', *checks,
                '-I', str(video), '-I', str(video / 'tests'), '-I', str(video.parent / 'include'), str(unit), '-o', str(binary)], check=True)
subprocess.run([str(binary)], check=True)
