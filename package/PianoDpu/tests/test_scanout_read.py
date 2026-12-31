#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the kernel readout and cookie release bodies with fake IOKit objects."""
from pathlib import Path
import subprocess
import tempfile

package = Path(__file__).resolve().parents[1]
source = (package / "DpuFlip.cpp").read_text()
flipper = (package / "DpuFlip.h").read_text()


def body(signature, end="\n}", text=source):
    start = text.index(signature)
    return text[start:text.index(end, start) + len(end)]


fixture = r"""
#include <cassert>
#include "DpuFlip.h"
using namespace pianodpu;
using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnBadArgument, kIOReturnNotFound, kIOReturnBusy, kIOReturnOffline,
       kIOReturnNotReadable, kernel_task, kIOMapAnywhere = 8, kIOMapReadOnly = 16 };
class OSObject { public:
  int releases = 0;
  void release() { assert(++releases == 1); }
};
class IOMemoryMap { public: int releases = 0; void release() { ++releases; } };
struct IOMemoryDescriptor : OSObject {
  int completes = 0;
  IOMemoryMap map;
  IOMemoryMap *createMappingInTask(int, int, int flags) {
    assert(flags == (kIOMapAnywhere | kIOMapReadOnly) && !releases);
    return &map;
  }
  void complete() { assert(++completes == 1 && !releases); }
};
struct IOLock { bool held = false; } gate, *gLock = &gate;
bool IOLockTryLock(IOLock *l) { if (l->held) return false; l->held = true; return true; }
void IOLockUnlock(IOLock *l) { assert(l->held); l->held = false; }
bool gPanelPaused = false;
uint64_t gPanelEpoch = UINT64_MAX;
bool flipPresentationQuarantined() { return false; }
struct {
  flip::Stats st;
  flip::Target current;
  flip::State state = flip::State::ready;
  smmu::Slots slots;
  bool directUncertain = false;
  bool needsNativeCopy() const { return false; }
""" + body("  uint32_t slotBase(unsigned slot)", "\n", flipper) + r"""
} gFlipper;
""" + body("struct Cookie {", "\n};") + r"""
int freed = 0;
void IOFree(Cookie *cookie, size_t size) {
  assert(size == sizeof(Cookie));
  ++freed;
  delete cookie;
}
struct {
""" + body("  void surfaceRelease(void *cookie)", "\n  }") + r"""
} gHw;
""" + body("IOReturn scanoutRead(") + r"""
int main()
{
  OSObject old, lease, replacement;
  IOMemoryDescriptor md, next;
  auto &slots = gFlipper.slots;
  auto *pin = new Cookie{&old, &md, &lease, true};
  slots.take(0, &old, &md, pin, 7000);
  slots.shown = 0;
  gFlipper.current = {smmu::slotIova(0) + 64, 12800, true};
  gFlipper.st.flips = UINT64_MAX;
  struct Context {
    Cookie *held;
    OSObject *next;
    IOMemoryDescriptor *md;
    int calls = 0;
  } ctx{pin, &replacement, &next};
  PianoDpuScanoutRequest read{
    [](void *arg, const OSObject *obj, IOMemoryMap *map, uint64_t offset, uint32_t stride) {
      auto &c = *static_cast<Context *>(arg);
      assert(!gate.held && map && offset == 64 && stride == 12800);
      assert(c.held->references == 2 && c.held->surface == obj);
      switch (++c.calls) {
      case 2: ++gPanelEpoch; break;
      case 3: {
        // Evict while the read is unlocked and reuse the exact same IOVA.
        assert(IOLockTryLock(gLock));
        auto &s = gFlipper.slots;
        s.clear(0);
        gHw.surfaceRelease(c.held);
        assert(!freed && !obj->releases && c.held->references == 1);
        c.held = new Cookie{c.next, c.md, nullptr, true};
        s.take(0, c.next, c.md, c.held, 7000);
        ++gFlipper.st.flips;
        IOLockUnlock(gLock);
        break;
      }
      case 4: return 42;
      case 5: gate.held = true; break;
      }
      return 0;
    }, &ctx, 0};
  PianoDpuScanoutDiagnostics d{};
  assert(scanoutRead(&read, &d) == kIOReturnSuccess && pin->references == 1);
  assert(scanoutRead(&read, &d) == kIOReturnBusy && d.busy == PianoDpuScanoutBusy::changed && !gPanelEpoch);
  assert(scanoutRead(&read, &d) == kIOReturnBusy && d.busy == PianoDpuScanoutBusy::changed);
  assert(d.before.flips == UINT64_MAX && !d.after.flips && d.before.base == d.after.base);
  assert(old.releases == 1 && md.releases == 1 && md.completes == 1 && md.map.releases == 3);
  assert(lease.releases == 1 && freed == 1);
  assert(scanoutRead(&read, &d) == kIOReturnSuccess && read.error == 42 && ctx.held->references == 1);
  assert(scanoutRead(&read, &d) == kIOReturnBusy && d.busy == PianoDpuScanoutBusy::finalLock);
  assert(scanoutRead(&read, &d) == kIOReturnBusy && d.busy == PianoDpuScanoutBusy::initialLock);
  IOLockUnlock(gLock);
  gFlipper.current.ubwc = true;
  assert(scanoutRead(&read, &d) == kIOReturnNotReadable);
  gFlipper.current.compressed = {3200, 2136, 0, 139264, 12800, 27443200, 0, 256, 139264};
  read.decode = [](void *arg, OSObject *obj, OSObject *memory, const PianoDpuCompressed &c) {
    auto &state = *static_cast<Context *>(arg);
    assert(!gate.held && state.held->references == 2 && state.held->surface == obj && state.md == memory);
    assert(c.offset == c.metaBytes && c.metaStride == 256 && !c.seed);
    switch (++state.calls) {
    case 6: return 0;
    case 7: ++gFlipper.st.flips; return 0;
    case 8: ++gPanelEpoch; return 0;
    default: return 42;
    }
  };
  assert(scanoutRead(&read, &d) == kIOReturnSuccess && !read.error && ctx.held->references == 1);
  assert(scanoutRead(&read, &d) == kIOReturnBusy && d.busy == PianoDpuScanoutBusy::changed);
  assert(scanoutRead(&read, &d) == kIOReturnBusy && d.busy == PianoDpuScanoutBusy::changed);
  assert(scanoutRead(&read, &d) == kIOReturnSuccess && read.error == 42 && ctx.held->references == 1);
  gFlipper.current.ubwc = false;
  {   // A scaled desktop larger than a window of the panel's own frames is mapped in the wide view: the offset is still the surface's.
    auto &shown = slots.slot[slots.shown];
    const auto pages = shown.pages;
    const auto target = gFlipper.current;
    shown.pages = smmu::kSlotPages + 1;
    gFlipper.current.base = smmu::mappingIova(unsigned(slots.shown), shown.pages) + 64;
    assert(gFlipper.current.base != target.base);
    PianoDpuScanoutRequest wide{[](void *, const OSObject *, IOMemoryMap *map, uint64_t offset, uint32_t) {
      return map && offset == 64 ? 0 : 7; }, nullptr, 9};
    assert(scanoutRead(&wide, nullptr) == kIOReturnSuccess && !wide.error);
    shown.pages = pages;
    gFlipper.current = target;
  }
  slots.pending = 1;
  assert(scanoutRead(&read, &d) == kIOReturnNotReadable && ctx.calls == 9);
  gHw.surfaceRelease(ctx.held);
  assert(next.map.releases == 3 && next.completes == 1 && replacement.releases == 1 && freed == 2);
  puts("scanoutRead: 12 cases, two pins retired once each");
}
"""

with tempfile.TemporaryDirectory() as tmp:
    src = Path(tmp) / "scanout.cpp"
    src.write_text(fixture)
    exe = src.with_suffix("")
    subprocess.run(["c++", "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer",
                    "-I", str(package), str(src), "-o", str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
