// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of PianoRam.h (the driver's physical-address domain, IMPL-WP3.md): the managed predicate over a modelled unit, the
// firmware-reserved answer for a deliberate carve-out mapping, the probed-top gate arithmetic, and the firmware table against the
// measured running DT.
//   c++ -std=c++20 -Wall -Wextra -Werror -I.. piano_ram_host.cpp -o /tmp/piano_ram_host && /tmp/piano_ram_host
// The kernel half of PianoRam.h (gate(), the KPI bound) is compiled too, over the doubles of the kernel's answers further down.
#define PIANO_RAM_KERNEL_HALF 1
#include <stdint.h>
using ppnum_t = unsigned int;
#include "PianoRam.h"

#include <algorithm>
#include <cstdio>
#include <string_view>
#include <vector>

using namespace pianoram;
using namespace std::literals;

static int failures = 0;
#define CHECK(c)                                                                 \
  do {                                                                           \
    if (!(c)) {                                                                  \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
      ++failures;                                                                \
    }                                                                            \
  } while (0)

// ------------------------------------------------------------------------------------------------------ a modelled unit
// What the loader hands the kernel on the unified plan: the window (base, size) with its excluded ranges and the adopted runs
// of the DRAM outside it (k27 0130/0131: a page is managed inside the window unless excluded, or inside an adopted run).
struct Unit {
  uint64_t windowBase = 0, windowSize = 0, dramBase = 0, dramSize = 0;
  std::vector<Range> excluded, adopted;
  bool managedPage(uint64_t pn) const
  {
    const uint64_t pa = pn << 12;
    if (pa >= windowBase && pa - windowBase < windowSize) {
      for (const Range &r : excluded)
        if (pa >= r.base && pa < r.end()) return false;
      return true;
    }
    for (const Range &r : adopted)
      if (pa >= r.base && pa < r.end()) return true;
    return false;
  }
};

// The EFI runtime slabs of the measured boot (docs/extra-ram.md: 3 today, 6 MiB): RAM the DT grants, which the final EFI map
// keeps for runtime services, so the post-EBS phase does not list them and the kernel never adopts them: nobody's.
static const Range kRuntimeSlabs[] = {{0xa7600000ull, 0x200000ull}, {0xd3c00000ull, 0x200000ull}, {0xd3e00000ull, 0x200000ull}};

// The reserved-memory rows the DT lists INSIDE its own RAM rows (disabled subsystems whose load area ABL keeps): page-rounded
// outward, as the loader holds them, so the page they share with RAM is not free either.
static std::vector<Range> kHeldInsideRam()
{
  std::vector<Range> v;
  for (const FirmwareRange &r : kFirmwareRanges)
    if (r.base < 0x100000000ull) v.push_back({r.base & ~uint64_t(4095), ((r.end + 4095) & ~uint64_t(4095)) - (r.base & ~uint64_t(4095))});
  return v;
}

// runs minus the held ranges: the adopted runs of region0 as the loader lists them (free = granted - held, page-rounded inward).
static std::vector<Range> cut(std::vector<Range> runs, std::vector<Range> held)
{
  std::sort(held.begin(), held.end(), [](const Range &a, const Range &b) { return a.base < b.base; });
  std::vector<Range> out;
  for (const Range &r : runs) {
    uint64_t at = r.base;
    for (const Range &k : held) {
      if (k.end() <= at) continue;          // before this run's remainder
      if (k.base >= r.end()) break;         // sorted: the rest is past the run
      if (k.base > at) out.push_back({at, k.base - at});
      at = k.end() > at ? k.end() : at;
    }
    if (at < r.end()) out.push_back({at, r.end() - at});
  }
  return out;
}

// pad1, the measured 16 GB map (docs/hyp-evidence/memory-map-running-dt.txt): region1 from 0x880000000, three holes excluded,
// /memory 15.19 GiB. The RAM rows of region0 the final EFI map calls conventional are adopted, less every reserved row inside them.
static Unit pad1()
{
  Unit u;
  u.dramBase = 0x80000000ull;
  // /chosen dram-base, dram-size: the whole probed span, the gap between the regions included (gDramBase + gDramSize is the top).
  u.dramSize = 0xb80000000ull;   // .. 0xc00000000: the banks 2 + 6 + 8 GiB
  u.windowBase = 0x880000000ull;
  u.windowSize = 0x380000000ull;
  u.excluded = {{0x8af6fd000ull, 0x903000ull}, {0x8b5500000ull, 0x200000ull}, {0x8b7500000ull, 0x8b00000ull}};
  // {base, bytes} of every "RAM memory" row of region0 below 4 GiB (the DT lists two overlapping rows around 0xa3900000: the
  // union is what is granted).
  std::vector<Range> held(kRuntimeSlabs, kRuntimeSlabs + 3);
  held.push_back({0xa3400000ull, 0x100000ull});   // the FD row's last MiB: the loader's board row holds it with ramoops and Display_Demura
  const std::vector<Range> inside = kHeldInsideRam();
  held.insert(held.end(), inside.begin(), inside.end());
  u.adopted = cut({{0x81960000ull, 0xa0000ull},   {0x81a40000ull, 0x1c0000ull}, {0x81cf4800ull, 0xb800ull},   {0x82460000ull, 0x40000ull},
                   {0x84800000ull, 0x200000ull},  {0x89d80000ull, 0x11280000ull}, {0x9ee00000ull, 0x19200000ull}, {0xa3900000ull, 0x14700000ull},
                   {0xbd980000ull, 0x174a3000ull}, {0xd5100000ull, 0x2f00000ull}, {0xe3720000ull, 0x100e0000ull}, {0xfc400000ull, 0x400000ull},
                   {0xff300000ull, 0x500000ull}}, held);
  return u;
}

// pad2, a 24 GB unit: the same low bank, region1 to 0xe00000000 (PR #15's top).
static Unit pad2()
{
  Unit u = pad1();
  u.dramSize = 0xd80000000ull;   // .. 0xe00000000
  u.windowSize = 0x580000000ull;
  return u;
}

// Today's boot (the L2 ladder: an old ESP + the new FD, or today's ESP): one window at 0x8c0004000, nothing adopted.
static Unit today()
{
  Unit u;
  u.dramBase = 0x8c0000000ull;
  u.dramSize = 0x340000000ull;
  u.windowBase = 0x8c0004000ull;
  u.windowSize = 0x33fe00000ull;
  return u;
}

// ------------------------------------------------------------------------------------------------ the kernel half's top
// PianoRam.h's kernel half (PIANO_RAM_KERNEL_HALF, defined above the include) over doubles of the kernel's answers.
static const Unit *gKernelUnit = nullptr;   // the unit piano_ram_page_managed answers for
extern "C" {
uint64_t gDramBase = 0, gDramSize = 0, vm_last_phys = 0, vm_outside_last_phys = 0;
bool piano_ram_page_managed(ppnum_t pn) { return gKernelUnit && gKernelUnit->managedPage(pn); }
int arm_aperture_contains_pa(unsigned long long pa) { return gKernelUnit && gKernelUnit->managedPage(pa >> 12); }
int arm_is_dram_address(uint64_t pa) { return pa >= gDramBase && pa < gDramBase + gDramSize; }
}

static void kernelState(const Unit *u, uint64_t base, uint64_t size, uint64_t last, uint64_t outsideLast)
{
  gKernelUnit = u;
  gDramBase = base;
  gDramSize = size;
  vm_last_phys = last;
  vm_outside_last_phys = outsideLast;
}

// The probed top as kernel A hands it: DarwinBoot 0006 publishes dram-size = the SUM of the DDR banks, from the first bank's base.
static void testKernelTop()
{
  const Unit p2 = pad2();
  // (1) pad2 under kernel A (efdbc228): base 0x80000000, size = 24 GiB = 0x600000000, so base + size = 0x680000000 lies BELOW the
  // window (0x880000000..0xe00000000). The top follows the VM: the window's end, which is past the video table page of the tablet
  // capture (0x8e40c4000), every managed page, and the page the old top refused.
  const uint64_t windowEnd = p2.windowBase + p2.windowSize;
  kernelState(&p2, 0x80000000ull, 0x600000000ull, windowEnd, 0x100000000ull /* the adopted run below the window */);
  CHECK(gDramBase + gDramSize == 0x680000000ull);   // the step-2 capture's "DRAM top 0x680000000 (probed)"
  CHECK(gate().top == windowEnd && gate().top >= vm_last_phys && gate().top > gDramBase + gDramSize);
  CHECK(belowTop(gate(), 0x8e40c4000ull) && !belowTop(PaGate{gDramBase + gDramSize}, 0x8e40c4000ull));   // the table page, fails before
  CHECK(belowTop(gate(), 0xdfffff000ull) && pageManaged(0xdfffff000ull) && !belowTop(gate(), windowEnd));
  CHECK(gate().covers(36) && !gate().covers(35) && !gateWhy(gate(), 36));
  // Every page the VM manages lies under the top (the point of the gate), on every modelled unit that has a window.
  for (uint64_t pa = p2.windowBase; pa < windowEnd; pa += 0x1000000ull)
    if (pageManaged(pa)) CHECK(belowTop(gate(), pa));
  for (const Range &r : p2.adopted) CHECK(belowTop(gate(), r.base) && belowTop(gate(), r.end() - kPage));
  // pad1 under kernel A: banks 2 + 6 + 8 GiB sum to 16 GiB (0x400000000): base + size = 0x480000000, below the window again.
  const Unit p1 = pad1();
  kernelState(&p1, 0x80000000ull, 0x400000000ull, p1.windowBase + p1.windowSize, 0x100000000ull);
  CHECK(gate().top == 0xc00000000ull && belowTop(gate(), 0x8e40c4000ull));
  // (2) the r5u9z shape: one window ending at 0xc00000000 and base + size = 0x8c0000000 + 0x340000000 = 0xc00000000: unchanged.
  const Unit t = today();
  kernelState(&t, 0x8c0000000ull, 0x340000000ull, 0xc00000000ull, 0);
  CHECK(gate().top == 0xc00000000ull);
  kernelState(&t, 0x8c0000000ull, 0x340000000ull, 0xc00000000ull, 0x100000000ull);
  CHECK(gate().top == 0xc00000000ull);
  // The window's end below base + size (a window that stops short of the span): base + size still wins.
  kernelState(&t, 0x8c0000000ull, 0x340000000ull, 0xbffe04000ull, 0);
  CHECK(gate().top == 0xc00000000ull);
  // (3) never lower than base + size, whatever the VM's ends say (including 0: a kernel before 0131 would export neither).
  const uint64_t bases[] = {0x80000000ull, 0x8c0000000ull, 0x880000000ull}, sizes[] = {0x1000ull, 0x340000000ull, 0x600000000ull, 0xd80000000ull};
  const uint64_t lasts[] = {0, 0x1000ull, 0x680000000ull, 0xc00000000ull, 0xe00000000ull, UINT64_MAX};
  for (uint64_t b : bases)
    for (uint64_t sz : sizes)
      for (uint64_t last : lasts)
        for (uint64_t outside : lasts) {
          kernelState(&p2, b, sz, last, outside);
          const PaGate g = gate();
          if (sz > UINT64_MAX - b) CHECK(!g.top);
          else CHECK(g.top >= b + sz && g.top >= last && g.top >= outside && (g.top == b + sz || g.top == last || g.top == outside));
        }
  // The adopted outside run alone can be the highest end.
  kernelState(&p2, 0x80000000ull, 0x10000000ull, 0, 0x100000000ull);
  CHECK(gate().top == 0x100000000ull);
  // (4) a non-RAM page still answers unmanaged: a firmware carve-out, a region1 hole, the splash, the page at the top and an address
  // above it; the higher top changes only what belowTop admits, never the KPI.
  kernelState(&p2, 0x80000000ull, 0x600000000ull, windowEnd, 0x100000000ull);
  for (uint64_t pa : std::initializer_list<uint64_t>{0x9c300000ull, 0x9d200000ull, 0xfc800000ull, 0x8af700000ull, 0x8b8000000ull, 0x100000000ull, windowEnd, windowEnd + kPage, 0x8c0000000ull - kPage})
    CHECK(!pageManaged(pa) && !rangeManaged(pa, kPage) && !bytesManaged(pa, 1));
  CHECK(pageManaged(0x8e40c4000ull) && pageManaged(0x9ee00000ull) && pageManaged(0x880000000ull) && !pageManaged(0x8e40c4001ull));
  CHECK(!linearMapped(0xfc800000ull) && linearMapped(0x8e40c4000ull));
  // (5) the overflow refusal and the unprobed refusal stay: size > UINT64_MAX - base, size 0.
  kernelState(&p2, 0x80000000ull, UINT64_MAX - 0x7fffffffull, windowEnd, 0x100000000ull);
  CHECK(gate().top == 0);
  kernelState(&p2, 0x80000000ull, UINT64_MAX - 0x80000000ull, 0, 0);
  CHECK(gate().top == UINT64_MAX);   // exactly representable: base + size = UINT64_MAX
  kernelState(&p2, 0x80000000ull, 0, windowEnd, 0x100000000ull);
  CHECK(gate().top == 0 && !gate().covers(48));
  kernelState(nullptr, 0, 0, 0, 0);
  std::printf("kernel top: pad2/pad1 under kernel A reach the window (0x8e40c4000 under the top), r5u9z unchanged, never below base + size, "
              "non-RAM unmanaged, overflow refused\n");
}

// pad1's gap16 shape (k27 0131, kernel A): the adopted outside runs sit INSIDE one low span [vm_outside_first_phys,
// vm_outside_last_phys) = [0x89d80000, 0xd7e00000), below vm_first_phys; they are a bitmap, so a kept-DMA hole inside the span and
// the gaps between the runs are not adopted. The window is the high bank [0x880000000, 0xc00000000). The bank SUM (16 GiB) puts
// base + size at 0x480000000, below every window page.
static Unit gap16()
{
  Unit u;
  u.dramBase = 0x80000000ull;
  u.dramSize = 0x400000000ull;
  u.windowBase = 0x880000000ull;
  u.windowSize = 0x380000000ull;
  u.adopted = {{0x89d80000ull, 0x80000ull},   {0x89e00000ull, 0x11200000ull}, {0x9ee00000ull, 0x4600000ull},
               {0xbd980000ull, 0x17480000ull}, {0xd5200000ull, 0x2c00000ull}};
  return u;
}

static void testGap16Top()
{
  const uint64_t spanFirst = 0x89d80000ull, spanLast = 0xd7e00000ull, windowEnd = 0xc00000000ull;
  const Unit u = gap16();
  // The runs are exactly the ones of the capture and all lie inside the span, in order, with the gaps between them unadopted.
  CHECK(u.adopted.size() == 5 && u.adopted.front().base == spanFirst && u.adopted.back().end() == spanLast);
  CHECK(u.adopted[0].end() == 0x89e00000ull && u.adopted[1].end() == 0x9b000000ull && u.adopted[2].end() == 0xa3400000ull &&
        u.adopted[3].end() == 0xd4e00000ull);
  for (const Range &r : u.adopted) CHECK(r.base >= spanFirst && r.end() <= spanLast && r.base % kPage == 0 && r.bytes % kPage == 0);
  kernelState(&u, 0x80000000ull, 0x400000000ull, windowEnd, spanLast);
  CHECK(gDramBase + gDramSize == 0x480000000ull && gDramBase + gDramSize < u.windowBase);
  // The top is the highest managed PA + 1: the window end (the span ends below it).
  CHECK(gate().top == windowEnd && gate().top > spanLast && gate().covers(36) && !gateWhy(gate(), 36));
  // An adopted page answers managed and lies below the top; so does every page edge of every run.
  CHECK(pageManaged(0x9ee00000ull) && belowTop(gate(), 0x9ee00000ull));
  for (const Range &r : u.adopted) CHECK(pageManaged(r.base) && pageManaged(r.end() - kPage) && belowTop(gate(), r.end() - kPage));
  // The kept-DMA hole inside the span (not adopted), the gap between two runs, the pages just outside a run: unmanaged.
  CHECK(!pageManaged(0xd4e00000ull) && !rangeManaged(0xd4e00000ull, kPage) && !bytesManaged(0xd4e00000ull, 1));
  CHECK(!pageManaged(0xd51ff000ull) && !pageManaged(0x9b000000ull) && !pageManaged(0x9ee00000ull - kPage) && !pageManaged(0xa3400000ull));
  CHECK(!pageManaged(spanLast) && !pageManaged(spanFirst - kPage));
  // A device page and a page below the first run: unmanaged, though below the top.
  CHECK(!pageManaged(0x1c00000ull) && belowTop(gate(), 0x1c00000ull) && !rangeManaged(0x1c00000ull, kPage));
  // The window's pages are managed up to its last page; the page at the top and past it are refused by the gate and unmanaged.
  CHECK(pageManaged(0x880000000ull) && pageManaged(windowEnd - kPage) && belowTop(gate(), windowEnd - kPage));
  CHECK(!belowTop(gate(), windowEnd) && !pageManaged(windowEnd) && !belowTop(gate(), windowEnd + kPage) && !pageManaged(windowEnd + kPage));
  // With base + size as the top (before the fix) no window page and no run above 0x480000000 passes the gate.
  const PaGate old{gDramBase + gDramSize};
  CHECK(!belowTop(old, 0x880000000ull) && !belowTop(old, windowEnd - kPage) && belowTop(old, 0x9ee00000ull));
  // The window's pages and the adopted runs below it all lie under the new top.
  for (uint64_t pa = u.windowBase; pa < windowEnd; pa += 0x1000000ull) CHECK(pageManaged(pa) && belowTop(gate(), pa));
  // vm_outside_last_phys alone (no window end exported) is lower than the window; the top is then the larger of it and base + size.
  kernelState(&u, 0x80000000ull, 0x400000000ull, 0, spanLast);
  CHECK(gate().top == 0x480000000ull);
  kernelState(nullptr, 0, 0, 0, 0);
  std::printf("gap16 top: pad1 adopted runs inside the low span + high window: top = window end, adopted managed below it, holes and gaps unmanaged\n");
}

// unified: the three fixture addresses of the WP3 host-test row are pages the kernel manages (region0 adopted, region1 below
// the old window base, the 24 GB top); the firmware's are never managed.
static void testManaged(const char *name, const Unit &u, bool unified)
{
  auto managed = [&](uint64_t pn) { return u.managedPage(pn); };
  if (unified) {
    CHECK(pageManaged(0x9ee00000ull, managed));
    CHECK(pageManaged(0x880000000ull, managed));
    CHECK(pageManaged(0x9ee00000ull + 4096 * 12345, managed));
    CHECK(pageManaged(0x8b0000000ull, managed));
    CHECK(pageManaged(0xbff00000ull, managed));
    if (u.windowSize > 0x380000000ull) CHECK(pageManaged(0xdff000000ull, managed));
    // The RAM rows of the low bank between the carve-outs: adopted, each of them.
    CHECK(pageManaged(0x89d80000ull, managed) && pageManaged(0xbd980000ull, managed) && pageManaged(0xe3720000ull, managed) &&
          pageManaged(0x81960000ull, managed) && pageManaged(0xfc400000ull, managed) && pageManaged(0xff300000ull, managed));
    // Firmware memory is never managed: the three region1 holes, the splash, the cdsp carve-out, the video load area, a hole of
    // the low bank, the reserved rows inside RAM rows, the EFI runtime slabs, and the address-space gap between the two regions.
    for (uint64_t pa : {0x8af700000ull, 0x8b5500000ull, 0x8b8000000ull, 0x8bffffff000ull, 0xfc800000ull, 0x9d200000ull, 0x9c300000ull,
                       0x80000000ull, 0x82800000ull, 0xd8600000ull, 0x8ba00000ull, 0xa3500000ull, 0xd4e23000ull, 0xa7600000ull,
                       0xd3c00000ull, 0x81cf4000ull, 0x100000000ull, 0x400000000ull, 0x0ull, 0xffffffffffffffffull})
      CHECK(!pageManaged(pa, managed));
  } else {
    // Today's boot (the L2 ladder): the window is 0x8c0004000..0xbffe04000; nothing below it and nothing at the 24 GB top.
    CHECK(pageManaged(0x8c0004000ull, managed) && pageManaged(0xbffdf4000ull, managed));
    for (uint64_t pa : {0x9ee00000ull, 0x880000000ull, 0x8b0000000ull, 0xdff000000ull, 0xfc800000ull, 0x9d200000ull, 0x8c0000000ull, 0xbffe04000ull})
      CHECK(!pageManaged(pa, managed));
  }
  // An unaligned address is never a page, managed or not.
  CHECK(!pageManaged(0x9ee00001ull, managed));
  CHECK(!pageManaged(0x9ee00800ull, managed));
  // A range is managed when every page is.
  CHECK(rangeManaged(0x9ee00000ull, 2 * kPage, managed) == unified);
  CHECK(!rangeManaged(0x9ee00000ull, 2 * kPage + 1, managed));   // not whole pages
  CHECK(!rangeManaged(0x9ee00000ull, 0, managed));
  CHECK(!rangeManaged(UINT64_MAX - 4095, 8192, managed));        // wraps
  CHECK(bytesManaged(0x9ee00000ull + 17, 4096, managed) == unified);
  CHECK(!bytesManaged(0x9edfffffull, 2, managed));
  CHECK(!bytesManaged(UINT64_MAX - 5, 7, managed));
  CHECK(!rangeManaged(0x8b54ff000ull, 2 * kPage, managed));      // the first page of a region1 hole
  // The range that ends exactly at a hole's first page is whole.
  CHECK(rangeManaged(0x8b54ff000ull, kPage, managed) == unified);
  // rangeUnmanaged is the ownership question ("does no page of this belong to the VM?"): the cdsp slice yes; a range with one
  // page in the window, or one page of the window's first page next to a hole, no (on today's boot both pages are below the
  // window: yes); an empty or unaligned range no.
  CHECK(rangeUnmanaged(0x9d200000ull, 0x800000ull, managed));
  CHECK(rangeUnmanaged(0x8b54ff000ull, 2 * kPage, managed) == !unified);
  CHECK(!rangeUnmanaged(0x9d200000ull, 0, managed) && !rangeUnmanaged(0x9d200000ull, 4097, managed));
  std::printf("managed %-6s top %#llx: %s\n", name, (unsigned long long)(u.dramBase + u.dramSize),
              unified ? "fixture pages accepted, firmware refused" : "the window only, nothing below, nothing above");
}

static void testFirmwareReserved(const char *name, const Unit &u)
{
  auto managed = [&](uint64_t pn) { return u.managedPage(pn); };
  const char *which = nullptr, *why = nullptr;
  // The cdsp carve-out's slices (PianoDspMemory.h): the sensors' arena and the audio DMA slice are deliberate mappings.
  CHECK(firmwareReserved(0x9d200000ull, 0x800000ull, managed, &which, &why) && which && std::string_view(which) == "cdsp (reserved for its PAS loader at remoteproc@32300000)"sv);
  CHECK(firmwareReserved(0x9da00000ull, 0x1000000ull, managed, &which));
  // The splash framebuffer NativeGopDisplay maps.
  CHECK(firmwareReserved(0xfc800000ull, 0x2b00000ull, managed, &which, &why));
  // A request crossing from CDSP into adjacent firmware belongs to more than one owner.
  CHECK(!firmwareReserved(0x9d200000ull, 0x1c00000ull, managed, &which, &why) && !which);
  CHECK(!firmwareReserved(0x9eaff000ull, 8192, managed));
  CHECK(!firmwareReserved(0x9d200000ull, 0x1c01000ull, managed, &which, &why) && why && std::string_view(why) == "XNU manages a page of it"sv);
  // An adopted run is not the firmware's: a driver may not claim it as a carve-out.
  CHECK(!firmwareReserved(0x9ee00000ull, 0x100000ull, managed, &which, &why) && why && std::string_view(why) == "XNU manages a page of it"sv);
  // The RAM of the low bank the EFI map keeps (not adopted, not a reserved-memory row): nobody's, so not a firmware range.
  CHECK(!firmwareReserved(0xa7600000ull, 0x100000ull, managed, &which, &why) && why && std::string_view(why) == "not contained in a board firmware reservation"sv);
  // Not whole pages, or wrapping.
  CHECK(!firmwareReserved(0x9d200000ull, 4097, managed, nullptr, &why) && why && std::string_view(why) == "not whole 4 KiB pages"sv);
  CHECK(!firmwareReserved(0x9d200000ull, 0, managed));
  CHECK(!firmwareReserved(UINT64_MAX - 4095, 8192, managed));
  // On today's boot the carve-outs answer the same: none of them is in the window.
  const Unit t = today();
  auto tm = [&](uint64_t pn) { return t.managedPage(pn); };
  CHECK(firmwareReserved(0x9d200000ull, 0x800000ull, tm));
  CHECK(firmwareReserved(0xfc800000ull, 0x2b00000ull, tm));
  CHECK(!firmwareReserved(0x8c0004000ull, kPage, tm));
  std::printf("fw-reserved %-6s: carve-outs named, a managed page refused\n", name);
}

static void testGate()
{
  // The probed tops of the four sizes, in address bits: 8 GB 0xa00000000 (35 bits + 1 = 36), 12 GB 0xb00000000, 16 GB 0xc00000000
  // (bit 35 set: 48 GiB), 24 GB 0xe00000000 (56 GiB). reach(bits) = 2^bits - 1: the top is covered when top - 1 <= reach. Every
  // SKU's whole DRAM lies under 2^36 (the 24 GB unit ends at 56 GiB), so a 36-bit output (OAS 1) reaches all four; only the
  // 32-bit output reaches none. The old constants never said this: they refused an OAS below 1 by a window constant.
  PaGate g16{0xc00000000ull}, g24{0xe00000000ull}, g8{0xa00000000ull}, g12{0xb00000000ull};
  for (PaGate g : {g8, g12, g16, g24}) CHECK(g.covers(36) && g.covers(40) && g.covers(42) && g.covers(44) && g.covers(48) && g.covers(64));
  for (PaGate g : {g8, g12, g16, g24}) CHECK(!g.covers(35) && !g.covers(32) && !g.covers(0));
  CHECK(!g8.covers(35) && g8.covers(36));   // 0x9ffffffff has bit 35 set: 36 bits
  CHECK(!g12.covers(35) && g12.covers(36));
  CHECK(!g16.covers(35) && g16.covers(36));
  CHECK(!g24.covers(35) && g24.covers(36));
  CHECK(g24.covers(36) && (uint64_t(0xe00000000ull - 1) >> 36) == 0);
  // A 32-bit output reaches nothing: the 32-bit refusal is a special case of the same gate.
  CHECK(PaGate::reachOf(0) == 0 && PaGate::paLimit(0) == 0 && PaGate::reachOf(32) == 0xffffffffull && PaGate::paLimit(32) == 0x100000000ull);
  CHECK(PaGate::reachOf(64) == UINT64_MAX && PaGate::paLimit(64) == UINT64_MAX && PaGate::reachOf(63) == 0x7fffffffffffffffull);
  CHECK(!PaGate{0xc00000000ull}.covers(31) && !PaGate{0}.covers(48));
  // The encoding the SMMU drivers use: OAS 0 = 32 bits, 1 = 36, 2 = 40, 3 = 42, 4 = 44, 5 = 48 (kPaBits). Every SKU is reached
  // from OAS 1 on.
  constexpr unsigned kPaBits[6] = {32, 36, 40, 42, 44, 48};
  for (unsigned oas = 0; oas < 6; ++oas) {
    CHECK(g16.covers(kPaBits[oas]) == (oas >= 1));
    CHECK(g8.covers(kPaBits[oas]) == (oas >= 1));
    CHECK(g24.covers(kPaBits[oas]) == (oas >= 1));
  }
  // fits: a leaf under the output size. 40 bits reach 1 TiB: every probed page fits, and only a range that runs past
  // 0x10000000000 does not. 36 bits reach 64 GiB: the 24 GB top's last page fits, two pages from 0xffffff000 do not.
  CHECK(PaGate::fits(0x880000000ull, 0x400000ull, 40) && PaGate::fits(0xdff000000ull, kPage, 40) && PaGate::fits(0xdffff000ull, 8192, 40));
  CHECK(PaGate::fits(0xfffffff000ull, kPage, 40) && !PaGate::fits(0xfffffff000ull, 8192, 40) && !PaGate::fits(0x10000000000ull, kPage, 40));
  CHECK(PaGate::fits(0xdffff000ull, 8192, 36) && PaGate::fits(0xffffff000ull, kPage, 36) && !PaGate::fits(0xffffff000ull, 8192, 36) &&
        !PaGate::fits(0x1000000000ull, kPage, 36));
  CHECK(PaGate::fits(0x880000000ull, kPage, 36) && !PaGate::fits(0x1000000000ull, kPage, 36));
  CHECK(!PaGate::fits(0x100000000ull, kPage, 32) && PaGate::fits(0xfffff000ull, kPage, 32) && !PaGate::fits(0xfffff000ull, 8192, 32));
  CHECK(!PaGate::fits(0x0ull, kPage, 0));
  CHECK(!PaGate::fits(UINT64_MAX - 4095, 8192, 64));
  // belowTop: under the probed top (what a 36-bit output reaches); the DDR banks themselves are the kernel's is_dram_addr,
  // which knows the gap between the regions. A top of 0 is the refusal.
  CHECK(belowTop(g16, 0x9ee00000ull) && belowTop(g16, 0xbff00000ull) && !belowTop(g16, 0xc00000000ull));
  CHECK(!belowTop(PaGate{0}, 0x8c0000000ull));
  // gateWhy names the refusal.
  CHECK(!gateWhy(g16, 36) && gateWhy(g16, 35) && gateWhy(g16, 0) && gateWhy(PaGate{0}, 48));
  std::printf("gate: the probed top, 8/12/16/24 GB, every OAS encoding\n");
}

// The firmware table against the measured map: every reserved row of region0 is a row (the UEFI rows the DT does not name are
// the loader's business, in DarwinBoot's plan, not here; region1's holes are not rows: they are per-unit), rows are sorted and
// disjoint, and the DT's RAM rows are not in it.
static void testTableShape()
{
  for (unsigned i = 0; i < kFirmwareRangeCount; ++i) {
    const auto &r = kFirmwareRanges[i];
    CHECK(r.base < r.end && !(r.base & 0xfff) && !(r.end & 0xfff));
    CHECK(r.kind >= FwLoader && r.kind <= FwOther && r.name);
    if (i) CHECK(kFirmwareRanges[i - 1].end <= r.base);   // sorted, disjoint
  }
  // Named rows of the measured DT the drivers rely on.
  CHECK(firmwareRange(0x9c300000ull) && firmwareRange(0x9c300000ull)->kind == FwLoader);   // video
  CHECK(firmwareRange(0x9cb00000ull) && firmwareRange(0x9cb00000ull)->kind == FwLoader);   // cvp
  CHECK(firmwareRange(0xb8200000ull) && firmwareRange(0xb8200000ull)->kind == FwLoader);   // adsp
  CHECK(firmwareRange(0x9d200000ull) && firmwareRange(0x9d200000ull)->kind == FwDsp);      // cdsp
  CHECK(firmwareRange(0xa3500000ull) && firmwareRange(0xa3500000ull)->kind == FwPersist);  // ramoops
  CHECK(firmwareRange(0xfc800000ull) && firmwareRange(0xfc800000ull)->kind == FwSplash);   // splash
  // RAM rows are not firmware rows.
  CHECK(!firmwareRange(0x9ee00000ull) && !firmwareRange(0x89d80000ull) && !firmwareRange(0x8b0000000ull) && !firmwareRange(0x8c0000000ull));
  // Region1's holes are not rows: they are per-unit (pad2's first hole starts at 0x8af2fc000, 4 MiB below pad1's 0x8af6fd000,
  // where a row that said "9 MiB" named nothing of pad2's), the probed plan's excluded list is their source (unmanagedName,
  // testHeldNames). The table is region0's, the bank that is the same on every unit.
  CHECK(!firmwareRange(0x8af6fd000ull) && !firmwareRange(0x8af2fc000ull) && !firmwareRange(0x8bfffff000ull));
  for (const FirmwareRange &r : kFirmwareRanges) CHECK(r.end <= 0x100000000ull);
  // The RAM rows of region0 the map grants: none is in the table (an adopted page must never be refused as firmware).
  const Unit u = pad1();
  for (const Range &r : u.adopted)
    for (uint64_t pa = r.base; pa < r.end(); pa += 2 << 20) {
      const FirmwareRange *f = firmwareRange(pa);
      if (f) std::fprintf(stderr, "adopted %#llx is a firmware row: %s\n", (unsigned long long)pa, f->name);
      CHECK(!f);
    }
  // Every firmware row is unmanaged on the model: the loader excludes them.
  for (const FirmwareRange &r : kFirmwareRanges) {
    for (uint64_t pa = r.base; pa < r.end; pa += kPage) {
      if (u.managedPage(pageOf(pa))) std::fprintf(stderr, "firmware row %s has a managed page at %#llx\n", r.name, (unsigned long long)pa);
      CHECK(!u.managedPage(pageOf(pa)));
    }
  }
  // firmwareRangeOf: the first range a mapping touches (one that straddles two rows names the lower one).
  CHECK(firmwareRangeOf(0x9d1ff000ull, 8192) == firmwareRange(0x9cb00000ull));
  CHECK(firmwareRangeOf(0x9d200000ull, 8192) == firmwareRange(0x9d200000ull));
  CHECK(firmwareRangeOf(0x9d2ff000ull, 8192) == firmwareRange(0x9d200000ull));
  CHECK(firmwareRangeOf(0x9eaff000ull, 8192) == firmwareRange(0x9d200000ull));   // cdsp's last page and the dtb row's first
  CHECK(firmwareRangeOf(0x9ebff000ull, 8192) == firmwareRange(0x9eb80000ull));
  CHECK(firmwareRangeOf(0x9edff000ull, 8192) == firmwareRange(0x9ed80000ull));
  CHECK(firmwareRangeOf(0x9ee00000ull, 0x100000ull) == nullptr);
  std::printf("table: %d firmware rows, sorted, disjoint, unmanaged on the model\n", kFirmwareRangeCount);
}

// The PIL adoption (DarwinBoot 0006, REA-mem-pil-344): the modem span 0x89e00000..0x9b000000 (the disabled mpss row inside it) and
// the pil-tail 0x9ee00000..0xa3400000 are the VM's - 88064 pages - on a boot whose three gates pass, and the firmware's (today's
// model: pad1()) on every other boot. The node zone, the 1 MiB at the row's end and ramoops stay out either way. One owner per page:
// the VM's pages are never a carve-out a driver may map, the firmware's never managed.
static Unit pad1Pil()
{
  Unit u = pad1();
  std::vector<Range> adopted;
  for (const Range &r : u.adopted) {                           // pad1's model, less what the two spans cover ...
    if (r.end() <= 0x89e00000ull || r.base >= 0xa3500000ull) { adopted.push_back(r); continue; }
    for (const Range &piece : cut({r}, {{0x89e00000ull, 0x9b000000ull - 0x89e00000ull}, {0x9ee00000ull, 0xa3500000ull - 0x9ee00000ull}})) adopted.push_back(piece);
  }
  adopted.push_back({0x89e00000ull, 0x9b000000ull - 0x89e00000ull});             // ... and the two spans whole, the mpss row inside the first
  adopted.push_back({0x9ee00000ull, 0xa3400000ull - 0x9ee00000ull});
  u.adopted = adopted;
  return u;
}

static void testPilAdoption()
{
  const Unit refused = pad1(), pil = pad1Pil();
  auto managedRefused = [&](uint64_t pn) { return refused.managedPage(pn); };
  auto managedPil = [&](uint64_t pn) { return pil.managedPage(pn); };
  // The mpss row is the DT's node: reg 0x8ba00000 + 0xf600000, one row of the table, inside the modem span.
  const FirmwareRange *mpss = firmwareRange(0x8ba00000ull);
  CHECK(mpss && mpss->base == 0x8ba00000ull && mpss->end == 0x8ba00000ull + 0xf600000ull && mpss->kind == FwOther);
  CHECK(mpss && std::string_view(mpss->name).substr(0, 4) == "mpss"sv);
  CHECK(firmwareRange(0x8ba00000ull - kPage) == nullptr && firmwareRange(0x9b000000ull) != mpss);
  // The gates only ever add pages of the two spans: every page below 4 GiB is managed alike, but those of the spans.
  uint64_t added = 0;
  for (uint64_t pa = 0x80000000ull; pa < 0x100000000ull; pa += kPage) {
    const bool inSpan = (pa >= 0x89e00000ull && pa < 0x9b000000ull) || (pa >= 0x9ee00000ull && pa < 0xa3400000ull);
    const bool r = managedRefused(pageOf(pa)), p = managedPil(pageOf(pa));
    if (!inSpan) CHECK(r == p);
    if (inSpan) CHECK(p);                                   // the adopted spans are whole
    if (p && !r) ++added;
  }
  // The mpss row's 245 MiB are new in every case; the type-0 pages of the spans are what today's model already called adopted.
  CHECK(added >= 0xf600000ull / kPage);
  // The mpss row: firmware-held when the gates refuse, the VM's when they pass; one owner either way.
  for (uint64_t pa : {0x8ba00000ull, 0x92000000ull, 0x9afff000ull}) {
    CHECK(!pageManaged(pa, managedRefused) && pageManaged(pa, managedPil));
    CHECK(firmwareReserved(pa, kPage, managedRefused) && !firmwareReserved(pa, kPage, managedPil));
  }
  const char *why = nullptr;
  CHECK(!firmwareReserved(0x8ba00000ull, 0xf600000ull, managedPil, nullptr, &why) && why && std::string_view(why) == "XNU manages a page of it"sv);
  CHECK(firmwareReserved(0x8ba00000ull, 0xf600000ull, managedRefused));
  // The reverse direction: a driver arena over a span is refused when the VM owns it, and may be taken when the VM does not.
  CHECK(!rangeUnmanaged(0x89e00000ull, 0x9b000000ull - 0x89e00000ull, managedPil));
  CHECK(!rangeUnmanaged(0x9ee00000ull, 0xa3400000ull - 0x9ee00000ull, managedPil));
  CHECK(rangeUnmanaged(0x8ba00000ull, 0xf600000ull, managedRefused));
  CHECK(rangeManaged(0x8ba00000ull, 0xf600000ull, managedPil) && !rangeManaged(0x8ba00000ull, 0xf600000ull, managedRefused));
  // Whatever the gates say, the node zone, the remainder at the row's end and ramoops are never managed.
  for (const Unit *u : {&refused, &pil}) {
    for (uint64_t pa = 0x9b000000ull; pa < 0x9ee00000ull; pa += kPage) CHECK(!u->managedPage(pageOf(pa)));
    for (uint64_t pa = 0xa3400000ull; pa < 0xa3900000ull; pa += kPage) CHECK(!u->managedPage(pageOf(pa)));
  }
  std::printf("pil: the modem span and the pil-tail are the VM's (mpss row \"%s\") or the firmware's, one owner; node zone, remainder, ramoops never\n",
              mpss ? mpss->name : "?");
}

// ------------------------------------------------------------------------------------------------ the held list, named
// The measured 24 GB unit's step-3 RAM console (the `adopted` rows of tooling/adt/fixtures/24g-pad2-measured.json; test-memory-plan.py
// checks this copy against that file): the 22 runs of the low bank the kernel adopted. What the bank holds besides them is the
// held list DarwinBoot 0006 publishes (/chosen/darwinboot-memory-held, k27 0143 prints it): heldListOf is its arithmetic.
static const Range kPad2Adopted[] = {
    {0x81a40000ull, 0x1c0000ull}, {0x81cf5000ull, 0xb000ull},   {0x82460000ull, 0x40000ull},   {0x84800000ull, 0x200000ull},
    {0x89d80000ull, 0x80000ull},  {0x89e00000ull, 0x11200000ull}, {0x9ee00000ull, 0x4600000ull}, {0xa7000000ull, 0x601000ull},
    {0xa7602000ull, 0x3000ull},   {0xa760d000ull, 0x109f3000ull}, {0xbd980000ull, 0x1549f000ull}, {0xd2e20000ull, 0xd96000ull},
    {0xd3c16000ull, 0x25000ull},  {0xd3cfb000ull, 0x5a000ull},   {0xd3dc5000ull, 0x103b000ull}, {0xd5200000ull, 0x1147000ull},
    {0xd6367000ull, 0x38000ull},  {0xd640f000ull, 0xc3000ull},   {0xd64d4000ull, 0x199000ull},  {0xd673d000ull, 0x552000ull},
    {0xd6e51000ull, 0xfaf000ull}, {0xe3720000ull, 0x100e0000ull},
};

// The low bank less its adopted runs (ascending): the held runs, as maximal runs.
static std::vector<Range> heldListOf(const Range *adopted, size_t count)
{
  std::vector<Range> held;
  uint64_t cursor = 0x80000000ull;
  for (size_t i = 0; i < count; ++i) {
    if (adopted[i].base > cursor) held.push_back({cursor, adopted[i].base - cursor});
    if (adopted[i].end() > cursor) cursor = adopted[i].end();
  }
  held.push_back({cursor, 0x100000000ull - cursor});
  return held;
}

// "Each kept reservation needs a written hardware reason": every held run of the measured unit is named by a row of the table, or
// is `unnamed`, or says that rows cover only part of it - never a guess. The audit's own split of this list (STATUS-20261210
// section C): 685.3 MiB carry a named firmware row, 73.5 MiB (the 55 MiB at 0xa3900000, 9 MiB around the splash, 2 MiB of
// Piano_Log's slab, the small runs between the heap runs, the kept DMA pages) do not.
static void testHeldNames()
{
  using namespace std::literals;
  const std::vector<Range> held = heldListOf(kPad2Adopted, sizeof kPad2Adopted / sizeof kPad2Adopted[0]);
  uint64_t named = 0, unnamed = 0, bytes = 0;
  unsigned pieces = 0, oneRow = 0, rows = 0, partly = 0, noRow = 0;
  CHECK(held.size() == 22);
  for (const Range &r : held) {
    const HeldParts p = heldParts(r.base, r.bytes);
    const std::string_view name = heldName(r.base, r.bytes);
    CHECK(p.inRows + p.unnamed == r.bytes && !name.empty());
    CHECK((p.inRows != 0) == (name != "unnamed"sv));
    CHECK(p.unnamed == 0 || name != "firmware rows"sv);
    CHECK(!p.row || (p.rows == 1 && name == p.row->name));
    named += p.inRows;
    unnamed += p.unnamed;
    bytes += r.bytes;
    pieces += p.rows;
    oneRow += p.row != nullptr;
    rows += p.inRows != 0 && p.unnamed == 0;
    partly += p.inRows != 0 && p.unnamed != 0;
    noRow += p.inRows == 0;
  }
  CHECK(named == 718610432ull && unnamed == 77074432ull && bytes == 795684864ull);
  CHECK(pieces == 49 && oneRow == 0 && rows == 6 && partly == 5 && noRow == 11);
  // The node zone between the two PIL spans is seventeen rows; the 60 MiB behind the pil-tail is ramoops and 55 MiB no row
  // names; the runtime page and the kept DMA page are nobody's.
  const HeldParts zone = heldParts(0x9b000000ull, 0x9ee00000ull - 0x9b000000ull);
  CHECK(zone.rows == 17 && zone.unnamed == 0 && zone.row == nullptr && heldName(0x9b000000ull, 0x9ee00000ull - 0x9b000000ull) == "firmware rows"sv);
  const HeldParts tail = heldParts(0xa3400000ull, 0x3c00000ull);
  CHECK(tail.row == nullptr && tail.rows == 1 && tail.inRows == 0x400000ull && tail.unnamed == 0x3800000ull &&
        heldName(0xa3400000ull, 0x3c00000ull) == "partly unnamed"sv);
  CHECK(heldParts(0xa3900000ull, 0x3700000ull).inRows == 0 && heldName(0xa7601000ull, kPage) == "unnamed"sv && heldName(0xd2e1f000ull, kPage) == "unnamed"sv);
  // A run inside one row carries its name; one that rows cover whole through several carries theirs; an empty or a wrapping
  // range is all unnamed.
  CHECK(heldName(0x9d201000ull, kPage) == "cdsp (reserved for its PAS loader at remoteproc@32300000)"sv);
  CHECK(heldParts(0x9d201000ull, kPage).row == firmwareRange(0x9d200000ull));
  CHECK(heldName(0x9d200000ull, 0x1c00000ull) == "firmware rows"sv && heldParts(0x9d200000ull, 0x1c00000ull).rows == 5);
  CHECK(heldName(0x9d200000ull, 0) == "unnamed"sv && heldName(UINT64_MAX - 4095, 8192) == "unnamed"sv && heldName(0x9d200000ull, 0) == "unnamed"sv);
  CHECK(heldParts(0x9d200000ull, 0).inRows == 0 && heldParts(UINT64_MAX - 4095, 8192).unnamed == 0);
  // The property: 17-byte records (a u64 base, a u64 size, the type byte), as DarwinBoot encodes and k27 0143 reads them.
  {
    unsigned char property[kHeldBytes] = {};
    const HeldRun runs[3] = {{0x80000000ull, 0x1a40000ull, HeldNone}, {0x81c00000ull, 0xf5000ull, 7u | HeldRuntime}, {0xa3400000ull, 0x3c00000ull, HeldMixed}};
    for (unsigned i = 0; i < 3; ++i) {
      __builtin_memcpy(property + kHeldRecord * i, &runs[i].base, 8);
      __builtin_memcpy(property + kHeldRecord * i + 8, &runs[i].bytes, 8);
      property[kHeldRecord * i + 16] = runs[i].type;
    }
    HeldRun run{};
    const char *const names[3] = {"partly unnamed", "firmware rows", "partly unnamed"};
    unsigned n = 0;
    for (unsigned i = 0; heldAt(property, sizeof property, i, run); ++i, ++n) {
      CHECK(run.base == runs[i].base && run.bytes == runs[i].bytes && run.type == runs[i].type);
      CHECK(heldName(run.base, run.bytes) == std::string_view(names[i]));
    }
    CHECK(n == 3);   // a zeroed record ends the list
    CHECK(!heldAt(property, sizeof property - 1, 0, run) && !heldAt(property, sizeof property, kHeldSlots, run) && !heldAt(nullptr, kHeldBytes, 0, run));
    const uint64_t none = 0, thirty_three = 33;         // the one record that says the list did not fit is not a run
    __builtin_memcpy(property, &none, 8);
    __builtin_memcpy(property + 8, &thirty_three, 8);
    CHECK(!heldAt(property, sizeof property, 0, run));
  }
  // Region1's holes are the probed plan's own: each unit's list names its pages, a row never has to.
  {
    const auto pad2 = [](uint64_t pa) {
      return (pa >= 0x8af2fc000ull && pa < 0x8b0000000ull) || (pa >= 0x8b1500000ull && pa < 0x8b1700000ull) || (pa >= 0x8b3500000ull && pa < 0x8c0000000ull);
    };
    const auto pad1 = [](uint64_t pa) { return pa >= 0x8af6fd000ull && pa < 0x8b0000000ull; };
    const auto none = [](uint64_t) { return false; };
    const std::string_view hole = "region1 hole (the probed plan's excluded list)"sv;
    CHECK(unmanagedName(0x8af2fc000ull, pad2) == hole && unmanagedName(0x8c0000000ull - kPage, pad2) == hole);
    CHECK(unmanagedName(0x8af700000ull, pad1) == hole);
    CHECK(unmanagedName(0x8af2fc000ull, pad1) == "unnamed"sv);   // pad1's list does not hold it, and no row claims it
    CHECK(unmanagedName(0xd8700000ull, none) == "a firmware hole"sv && unmanagedName(0xa3900000ull, none) == "unnamed"sv);
  }
  std::printf("held: the measured unit's 22 runs, %.1f MiB named by %u pieces of the table, %.1f MiB unnamed "
              "(%u runs with no row, %u partly named, none inside one row alone)\n",
              (double)named / 1048576.0, pieces, (double)unnamed / 1048576.0, noRow, partly);
}

int main()
{
  testManaged("pad1", pad1(), true);
  testManaged("pad2", pad2(), true);
  testManaged("today", today(), false);
  testFirmwareReserved("pad1", pad1());
  testGate();
  testTableShape();
  testPilAdoption();
  testHeldNames();
  testKernelTop();
  testGap16Top();
  if (failures) {
    std::fprintf(stderr, "piano_ram_host: %d failures\n", failures);
    return 1;
  }
  std::printf("piano_ram_host: ok\n");
  return 0;
}
