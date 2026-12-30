# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
"""Count the kernel metadata the kext's own dmaAlloc, wireArena and dmaFree (PianoVideo.cpp, extracted as they are) take for the
core and for one session arena: the PA list of the arena and nothing else, no matter how large, and nothing after the last free."""
import os
from pathlib import Path
import subprocess
import sys

tests = Path(__file__).resolve().parent
video = tests.parent
build = Path(sys.argv[1]).resolve()
source = (video / 'PianoVideo.cpp').read_text()


def section(first, end, after=0):
    start = source.index(first, after)
    return source[start:source.index(end, start)]


core = source.index('  void reclaimArenaMemory(')
core = source.index('\n  }\n', core) + 5
unit = build / 'arena_metadata_host.cpp'
unit.write_text('''
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <strings.h>
#include <type_traits>
#include <vector>
#include "VideoArena.h"
#include "VideoSession.h"
#include "VideoBringup.h"
#include "RamModel.h"
using namespace pianovideo;
using namespace pianovideo::session;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\\n", __LINE__, #x); std::exit(1); } } while (0)

// The kernel's metadata allocator: live and peak bytes.
std::map<void *, size_t> blocks;
size_t live, peak;
unsigned requests;
void *IOMallocData(size_t n) { void *p = std::malloc(n); blocks[p] = n; live += n; ++requests; if (live > peak) peak = live; return p; }
void *IOMallocZeroData(size_t n) { void *p = IOMallocData(n); std::memset(p, 0, n); return p; }
void IOFreeData(void *p, size_t n) { CHECK(blocks.at(p) == n); blocks.erase(p); live -= n; std::free(p); }

using IOByteCount = uint64_t;
using IOOptionBits = uint32_t;
constexpr int kIOReturnSuccess = 0, kIOMapAnywhere = 1, kIOMapWriteCombineCache = 2, kIOMemoryMapperNone = 0;
constexpr uint32_t kIODirectionInOut = 3, kIOMemoryPhysicallyContiguous = 16;
void *kernel_task;
uint64_t nextPa = testram::kWindowStretch;
unsigned descriptors;
struct IOMemoryMap { void *at; uintptr_t getVirtualAddress() { return uintptr_t(at); } void release() { delete this; } };
struct IOBufferMemoryDescriptor {
  std::vector<uint64_t> words; uint64_t pa; bool contiguous, wired = false;
  static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(void *, IOOptionBits options, uint64_t bytes, uint64_t)
  {
    auto *m = new IOBufferMemoryDescriptor{std::vector<uint64_t>(bytes / 8), nextPa, bool(options & kIOMemoryPhysicallyContiguous)};
    nextPa += (bytes + 0x3fff) & ~0x3fffull; ++descriptors;
    return m;
  }
  int prepare() { wired = true; return 0; }
  void complete() { CHECK(wired); wired = false; }
  void release() { CHECK(!wired); --descriptors; delete this; }
  void *getBytesNoCopy() { return words.data(); }
  uint64_t getPhysicalSegment(uint64_t offset, IOByteCount *span, int)
  {
    CHECK(wired && offset < words.size() * 8);
    *span = contiguous ? words.size() * 8 - offset : 4096;
    return pa + offset;
  }
  IOMemoryMap *createMappingInTask(void *, unsigned, int) { return new IOMemoryMap{words.data()}; }
};
void note(const char *, ...) {}
void cleanToPoc(const void *, uint64_t) {}

struct KernelPageApi {
  struct Page { uint64_t pa; Page *link; };
  struct Map {};
  static inline unsigned held, refuse;
  Page **handles(unsigned n) { return static_cast<Page **>(IOMallocData(n * sizeof(Page *))); }
  void freeHandles(Page **p, unsigned n) { IOFreeData(p, n * sizeof(Page *)); }
  Page *pages(unsigned n)
  {
    if (refuse) return nullptr;
    Page *head = nullptr;
    for (unsigned i = 0; i < n; ++i) { head = new Page{nextPa, head}; nextPa += 4096; ++held; }
    return head;
  }
  void pause() {}
  static Page *next(Page *p) { return p->link; }
  static void link(Page *p, Page *n) { p->link = n; }
  void unlink(Page *p) { p->link = nullptr; }
  void wire(Page *) {}
  uint64_t pa(Page *p) { return p->pa; }
  void zero(uint64_t) {}
  void orderPages(uint64_t *, unsigned) {}
  void clean(uint64_t, unsigned) {}
  bool describe(uint64_t *, unsigned) { return true; }
  void undescribe() {}
  void free(Page *p) { delete p; --held; }
  void freeList(Page *p) { while (p) { Page *n = p->link; free(p); p = n; } }
  Map *map(uint64_t, uint64_t) { return nullptr; }
  volatile uint8_t *address(Map *) { return nullptr; }
  void unmap(Map *) {}
};
using KernelStageNotes = NoStageNotes;
struct Hw {
''' + section('  struct ArenaBacking {', '  // SessionArena::view') + '''
  IOBufferMemoryDescriptor *ucMem = nullptr, *tableMem = nullptr, *pixelTableMem = nullptr;
  IOMemoryMap *ucMap = nullptr;
  bool ucPrepared = false, tablePrepared = false;
  uint32_t heldTableBytes = 0, pixelWindowMib = 0;
  void syncLedger() {}
''' + source[core:source.index('  bool refuseArena(', core)] + section('  void dmaFree(Dma &d)', '\n  }\n') + '''
  }
};
// Before 2026-12-27 wireArena also took the core, whose pages went into a hash set with the arena's.
template <class H> bool wire(H &hw, typename H::ArenaBacking &b, const Dma &d)
{
  if constexpr (requires { hw.wireArena(b, d); }) return hw.wireArena(b, d);
  else return hw.wireArena(b);
}

int main()
{
  testram::bind();
  for (bool pixel : {false, true}) {
    Hw hw;
    Dma d;
    d.session = d.wantPixel = pixel;
    live = peak = 0;
    requests = 0;
    CHECK(hw.dmaAlloc(d) && d.uc && bool(d.pixel.cpu) == pixel);
    CHECK(!requests);                    // the core: its descriptors only
    // What the hash checked and is still needed: every page the window maps is managed RAM.
    CHECK(vsmmu::build(*new vsmmu::Tables{d.tables, d.tablesPa, d.tablePages}, d.pages, vsmmu::kUcPages, d.scratch));
    d.pages[3] = testram::kFirmwarePages[0];
    CHECK(!vsmmu::build(*new vsmmu::Tables{d.tables, d.tablesPa, d.tablePages}, d.pages, vsmmu::kUcPages, d.scratch));
    for (uint32_t bytes : {16u << 20, 194u << 20, 684u << 20}) {
      auto *b = new Hw::ArenaBacking;
      b->bytes = bytes;
      peak = live;
      requests = 0;
      CHECK(wire(hw, *b, d) && KernelPageApi::held == bytes / 4096);
      const size_t lists = 2 * size_t(bytes / 4096) * 8;   // the PA list and the page handles
      if (peak != lists || requests != 2) {
        std::printf("FAIL: a %u MiB arena took %zu metadata bytes at its peak in %u requests, its lists are %zu\\n",
                    bytes >> 20, peak, requests, lists);
        return 1;
      }
      CHECK(live == lists);
      delete b;
      CHECK(!live && !KernelPageApi::held);
    }
    auto *none = new Hw::ArenaBacking;   // no pages: refused, and the lists go with the backing
    none->bytes = 16u << 20;
    KernelPageApi::refuse = 1;
    CHECK(!wire(hw, *none, d));
    KernelPageApi::refuse = 0;
    delete none;
    CHECK(!live && !KernelPageApi::held);
    hw.dmaFree(d);
    CHECK(!live && !descriptors && !d.uc && !d.pixel.cpu);
  }
  std::puts("arena metadata PASS: the core takes none, 16, 194 and 684 MiB arenas take their two page lists alone, nothing is left");
}
''')
binary = build / 'arena_metadata_host'
checks = ['-O2'] if os.environ.get('PIANO_VIDEO_HOST_RELEASE') == '1' else [
    '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', *checks, '-I', video, '-I', video.parent / 'PianoPower', '-I', tests,
                '-I', video.parent / 'include', '-I', build / 'gen', unit, '-o', binary], check=True)
subprocess.run([binary], check=True, env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'})
