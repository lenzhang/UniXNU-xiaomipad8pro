# SPDX-License-Identifier: GPL-2.0-or-later
"""Count the pages the kext's own dmaAlloc, dmaAllocDirect and dmaFree (PianoCamera.cpp, extracted as they are) keep wired: before
the first frame, while a stream runs, after each way it can end and after the last one."""
import os
from pathlib import Path
import subprocess
import sys

tests = Path(__file__).resolve().parent
camera = tests.parent
build = Path(sys.argv[1]).resolve()
source = (camera / 'PianoCamera.cpp').read_text()
start = source.rindex('  static uint64_t backingPage(')
ops = source[start:source.index('  static void cacheLines(', start)]
unit = build / 'dma_lifetime_host.cpp'
unit.write_text('''
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "CameraStream.h"
#include "CameraRing.h"
using namespace pianocamera;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\\n", __LINE__, #x); std::exit(1); } } while (0)
using IOReturn = int;
using IOByteCount = uint64_t;
using IOOptionBits = uint32_t;
constexpr int kIOReturnSuccess = 0;
constexpr uint32_t kIODirectionInOut = 3, kIOMemoryMapperNone = 0x800, kIOMemoryPhysicallyContiguous = 0x10;
#undef PAGE_SIZE
constexpr uint64_t PAGE_SIZE = 16384;
[[maybe_unused]] constexpr int kMillisecondScale = 1000000;
void *kernel_task;
uint64_t now = 1000;
uint64_t mach_absolute_time() { return now; }
void clock_interval_to_deadline(uint32_t n, uint32_t scale, uint64_t *at) { *at = now + uint64_t(n) * scale; }
uint64_t wired, peak;
unsigned live, contiguous, refuse;
// Pages at scattered addresses: no two neighbours in the buffer are neighbours in memory.
struct IOBufferMemoryDescriptor {
  std::vector<uint8_t> bytes;
  unsigned wires = 0, refs = 1;
  static IOBufferMemoryDescriptor *inTaskWithOptions(void *, IOOptionBits options, uint64_t n, uint64_t)
  {
    if (refuse && !--refuse) return nullptr;
    contiguous += (options & kIOMemoryPhysicallyContiguous) != 0;
    ++live;
    auto *m = new IOBufferMemoryDescriptor;
    m->bytes.resize(n);
    return m;
  }
  static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(void *task, IOOptionBits options, uint64_t n, uint64_t) { return inTaskWithOptions(task, options, n, 0); }
  int prepare() { if (!wires++) { wired += bytes.size(); if (wired > peak) peak = wired; } return 0; }
  int complete() { CHECK(wires); if (!--wires) wired -= bytes.size(); return 0; }
  void retain() { ++refs; }
  void release() { if (--refs) return; CHECK(!wires); --live; delete this; }
  void *getBytesNoCopy() { return bytes.data(); }
  uint64_t getPhysicalSegment(uint64_t off, IOByteCount *n, uint32_t)
  {
    *n = PAGE_SIZE - off % PAGE_SIZE;
    if (contiguous) *n = bytes.size() - off;
    return 0x880000000ull + 2 * (off - off % PAGE_SIZE) + off % PAGE_SIZE;
  }
};
namespace pianoram { bool pageManaged(uint64_t pa) { return pa != 0; } bool rangeManaged(uint64_t pa, uint64_t) { return pa != 0; } }
void note(const char *, ...) {}
void stackCheck(const char *) {}
IOBufferMemoryDescriptor *gLiveMemory;
struct Ops {
''' + ops + '''
''' + ('  DmaLease dmaLease;\n  bool keepIdleDma = true;\n' if 'dmaLease' in ops else '') + '''
};
template <class O> void giveBack(O &ops, Dma &d)
{
  if constexpr (requires { ops.dmaFree(d, true); }) ops.dmaFree(d, true);   // before 2026-12-27: with whether it may be kept
  else ops.dmaFree(d);
}
uint64_t tables(uint64_t window) { return (iova::tableBytes(uint32_t(window)) + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1); }

int main()
{
  static Ops ops;
  constexpr uint64_t front = 8u << 20, rear = 16u << 20;
  CHECK(!wired && !live);   // nothing before the first stream
  // Photos, front and rear by turns; the third gets no table pages, then no frame.
  uint64_t most = 0;
  for (uint64_t bytes : {front, rear, front}) {
    Dma d;
    CHECK(ops.dmaAlloc(bytes, true, d) && d.cpu && d.tables && d.bytes == bytes);
    if (bytes + tables(bytes) > most) most = bytes + tables(bytes);
    CHECK(wired == bytes + tables(bytes) && live == 2);
    giveBack(ops, d);
    CHECK(!d.cpu && !d.cookie);
    if (wired) {
      std::printf("FAIL: %llu bytes stay wired after the stream of %llu bytes ended\\n", (unsigned long long)wired, (unsigned long long)bytes);
      return 1;
    }
    CHECK(!live);
  }
  CHECK(peak == most && !contiguous);
  for (unsigned at : {1u, 2u}) {
    Dma d;
    refuse = at;
    CHECK(!ops.dmaAlloc(front, true, d) && !d.cookie && !wired && !live);
    refuse = 0;
  }
  // A direct stream: its private pages beside the client's ring, which outlives neither.
  gLiveMemory = IOBufferMemoryDescriptor::inTaskWithOptions(nullptr, 0, kLiveRingBytes, 0);
  {
    Dma d;
    CHECK(ops.dmaAllocDirect(uint32_t(front), uint32_t(kLiveRingBytes + front), d) && d.sharedCpu);
    CHECK(wired == kLiveRingBytes + front + tables(kLiveRingBytes + front));
    gLiveMemory->release();   // the client is gone first (its cancellation): the stream still holds the ring
    CHECK(live == 3);
    giveBack(ops, d);
    CHECK(!wired && !live);
  }
  // Every page the frame and the tables hand out is its own.
  Dma d;
  CHECK(ops.dmaAlloc(rear, true, d) && Ops::dmaPage(d, 0) + 4096 == Ops::dmaPage(d, 4096));
  CHECK(Ops::dmaPage(d, uint32_t(PAGE_SIZE)) != Ops::dmaPage(d, 0) + PAGE_SIZE);
  giveBack(ops, d);
  CHECK(!wired && !live);
  std::printf("camera memory PASS: nothing wired before, between and after streams; at most %llu bytes for a photo\\n", (unsigned long long)most);
}
''')
binary = build / 'dma_lifetime_host'
subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                '-fno-sanitize-recover=all', '-I', camera, *(f'-I{camera.parent / d}' for d in ('PianoPower', 'PianoKeyboard', 'include')),
                '-I', build, unit, '-o', binary], check=True)
subprocess.run([binary], check=True)
