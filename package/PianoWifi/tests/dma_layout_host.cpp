// SPDX-License-Identifier: BSD-2-Clause-Patent
// c++ -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all dma_layout_host.cpp -o /tmp/dma_layout_host && /tmp/dma_layout_host
#include "../WifiCal.h"
#include "../WifiDmaLayout.h"
#include <cassert>
#include <cstdio>
#include <vector>

using namespace pianowifi;

static uint32_t exercise(DmaConfig c, uint64_t base, bool dpFirst, bool calTail,
                         uint32_t fixedWindow = 0, uint32_t *usedBytes = nullptr)
{
  const uint32_t capacity = fixedWindow ? fixedWindow : dmaWindowBytes(c);
  assert(capacity && capacity % kIovaBlockBytes == 0);
  std::vector<uint8_t> backing(capacity);
  Arena arena;
  arenaInit(arena, backing.data(), base, capacity);
  auto alloc = [&](uint32_t bytes, uint32_t count = 1) {
    uint8_t *last = nullptr;
    for (uint32_t i = 0; i < count; ++i) {
      uint64_t bus = 0;
      last = arenaAlloc(arena, bytes, &bus);
      assert(last && bus % arenaAlign(bytes) == 0 && bus + bytes <= base + capacity);
    }
    return last;
  };
  alloc(kMhiSblBytes);
  alloc(kMhiSegBytes, c.imageSegments);
  alloc(4096);
  MhiContexts ctx;
  uint8_t *context = alloc(kMhiContextBytes);
  assert(mhiContextsPlan(ctx, context, base + uint64_t(context - backing.data()), kMhiContextBytes));
  if (c.crashDump) {
    Rddm rddm;
    assert(rddmPlan(rddm, arena, kRddmBytes));
  }
  if (c.msiSink) alloc(4096);
  WifiCalDb db;
  if (c.level >= 5) {
    Ipcr ipcr;
    assert(ipcrPlan(ipcr, arena, ctx));
    alloc(kDmaHostDdrBytes);
    if (calTail) {
      assert(wifiCalDbRegion(db, arena, kDmaCalDbBytes, false, nullptr));
      std::vector<uint8_t> saved(db.bytes, 0x97);
      assert(!wifiCalRestore(db, saved.data(), db.bytes - 1) && !db.va[0]);
      assert(wifiCalRestore(db, saved.data(), uint32_t(saved.size())));
      assert(db.va[0] == 0x97 && db.va[db.bytes - 1] == 0x97);
    } else {
      alloc(kDmaCalDbBytes);
    }
    alloc(kDmaLpassBytes);
    alloc(kWlfwChunkLimit);
    if (c.phyBytes) alloc(c.phyBytes);
    if (c.auxBytes) alloc(c.auxBytes);
  }
  if (c.mode && c.level >= 6) {
    Ce ce;
    assert(cePlan(ce, arena, c.rx ? kCePipeMaskWithHtt : kCePipeMaskLevel6));
    HttRx rx;
    if (c.rx) assert(httPlan(rx, arena, false));
    Dp dp;
    if (c.rx && c.dp && c.level >= 8 && dpFirst) assert(dpPlan(dp, arena, &rx));
    if (c.level >= 7) {
      alloc(kAssocFrameBytes, kAssocFrameBuffers);
      alloc(stadetail::kStaReoqBytes);
      if (c.reoPool) alloc(kReoPoolBytes);
      if (c.level >= 8) {
        alloc(kConnProbeTries * kConnApProbeBytes);
        alloc(kSaQuerySlotBytes);
        if (c.awdl) {
          alloc(kAwdlMgmtTxSlotBytes, kAwdlMgmtTxSlots);
          alloc(kAwdlDataTxSlotBytes, kAwdlDataTxSlots);
        }
      }
    }
    if (c.rx && c.dp && c.level >= 8 && !dpFirst) assert(dpPlan(dp, arena, &rx));
    if (c.level >= 7) alloc(stadetail::kStaReoqBytes);
  }
  assert(!arena.failures && arena.used <= arena.bytes);
  const uint32_t used = arena.used;
  if (usedBytes) *usedBytes = used;
  uint64_t untouchedBus = 42;
  assert(!arenaAlloc(arena, capacity, &untouchedBus));
  assert(arena.used == used && untouchedBus == 42 && arena.failures == 1);
  return capacity;
}

int main()
{
  DmaConfig c{4, 13, 200000, 300000, true, true, true, true, true, true};
  const uint32_t l4 = exercise(c, kIovaWindowBase, false, false);
  assert(l4 < (24u << 20));
  c.crashDump = false;
  assert(exercise(c, kIovaWindowBase, false, false) < l4);
  c.crashDump = true;
  c.level = 5;
  const uint32_t l5 = exercise(c, kIovaWindowBase, false, false);
  c.level = 6;
  const uint32_t l6 = exercise(c, kIovaWindowBase, false, true);
  c.level = 7;
  const uint32_t l7 = exercise(c, kIovaWindowBase, false, false);
  c.level = 8;
  const uint32_t l8 = exercise(c, kIovaWindowBase, true, true);
  assert(l4 < l5 && l5 <= l6 && l6 <= l7 && l7 <= l8 && l8 < (64u << 20));
  assert(exercise(c, 0x9ee00000, false, true) == l8);   // alternate alignment in the physical bypass path
  c.rx = c.dp = c.reoPool = false;
  const uint32_t l8RingsOff = exercise(c, kIovaWindowBase, false, false);
  assert(l8RingsOff < l8);   // the rings are the data path's and the receive side's own bytes (WifiDp.h, WifiHw.h)
  c.imageSegments = kMhiMaxSegments;
  const uint32_t l8MaxSegments = exercise(c, kIovaWindowBase, false, false);
  assert(l8MaxSegments > l8RingsOff && l8MaxSegments < (64u << 20));   // the firmware's own segments grow the window
  c.imageSegments = kMhiMaxSegments + 1;
  assert(!dmaWindowBytes(c));
  c.imageSegments = 1;
  c.phyBytes = UINT32_MAX;
  assert(!dmaWindowBytes(c));
  c.level = 3;
  assert(!dmaWindowBytes(c));

  // OS4.0.5 pinned AMSS, PHY and AUX sizes, including the modeled WLFW retry region, RDDM, and the REO pool.
  constexpr uint32_t imageSegments = (6930496 - kMhiSblBytes + kMhiSegBytes - 1) / kMhiSegBytes;
  const DmaConfig production{8, imageSegments, 290816, 61440, true, true, true, true, true, true};
  // The window the driver takes for this firmware: piano-wifi-dma's value, or the computed one (PianoWifi.cpp:2636) — 60 MiB
  // with these ring depths, inside the 64 MiB the SMMU window is cut to. The two capacities are the ones the images boot with.
  for (uint32_t mib : {50u, 58u}) {
    const uint32_t capacity = mib << 20;
    uint32_t mostUsed = 0;
    for (uint64_t base : {uint64_t(kIovaWindowBase), uint64_t(0x9ee00000)})
      for (bool dpFirst : {false, true})
        for (bool calTail : {false, true}) {
          uint32_t used = 0;
          exercise(production, base, dpFirst, calTail, capacity, &used);
          if (used > mostUsed) mostUsed = used;
        }
    printf("probe %u MiB: uses at most %u bytes, %u spare\n", mib, mostUsed, capacity - mostUsed);
    assert(capacity - mostUsed >= (2u << 20));
  }
  // AWDL M1+M2 enabled (piano-wifi-awdl=1: 4*2 KiB mgmt + 16*2 KiB data = 40 KiB) fits comfortably in the 50 MiB window.
  {
    uint32_t usedOff = 0, usedAwdl = 0;
    exercise(production, kIovaWindowBase, true, true, 50u << 20, &usedOff);
    DmaConfig prodAwdl = production;
    prodAwdl.awdl = true;
    exercise(prodAwdl, kIovaWindowBase, true, true, 50u << 20, &usedAwdl);
    assert(usedAwdl > usedOff && usedAwdl - usedOff <= 64u * 1024u);
    assert(usedAwdl < (50u << 20) - (2u << 20));
  }

  printf("wifi DMA layout: levels 4-8 use %u/%u/%u/%u/%u MiB with the fixture firmware and enabled rings\n",
         l4 >> 20, l5 >> 20, l6 >> 20, l7 >> 20, l8 >> 20);
}
