// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpSm8750Kernel.h"
#include "DpSm8750.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include "PianoMmVotes.h"
#include "PianoUsbHw.h"
#include "PianoUsbcPort.h"
#include "../PianoA830/adreno830/platform/sm8750/Sm8750Rpmh.h"

extern "C" {
extern volatile uint32_t piano_mm_votes_owner;
extern volatile uint32_t piano_mm_votes[PIANO_MM_WORDS];
}

namespace pianodp {
namespace {

constexpr uint32_t kTag = 0x44503041; // DP0A
constexpr uint32_t kMmcxHbr2 = 0xc0; // DT dp_opp_table: SVS_L1
constexpr uint32_t kMmcxPanelFloor = 0x140; // existing firmware panel floor (PianoMmVotes.h)
constexpr uint32_t kMxHbr3 = 0x180; // TURBO, the 3 nm PLL at 8.1 Gbit/s

struct Page {
  uint64_t base;
  IOMemoryMap *map;
};
Page gPages[32];
unsigned gPageCount;
IOMemoryMap *gRpmhMap;
Sm8750RpmhArc gMmcx, gMxc;
bool gMmcxRequested, gMmcxUncertain, gMxcRequested, gMxcUncertain;

IOMemoryMap *mapRange(uint64_t pa, uint64_t size)
{
  IODeviceMemory *memory = IODeviceMemory::withRange(pa, size);
  IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (memory) memory->release();
  return map;
}

uintptr_t address(uint64_t reg)
{
  const uint64_t base = reg & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].base == base) return gPages[i].map->getVirtualAddress() + (reg - base);
  if (gPageCount == sizeof gPages / sizeof gPages[0]) return 0;
  auto *map = mapRange(base, 0x1000);
  if (!map) return 0;
  gPages[gPageCount++] = {base, map};
  return map->getVirtualAddress() + (reg - base);
}

uint32_t load(uintptr_t va)
{
  uint32_t word;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(word) : "r"(va) : "memory");
  return word;
}

void store(uintptr_t va, uint32_t word)
{
  __asm__ volatile("str %w0, [%1]; dsb osh" :: "r"(word), "r"(va) : "memory");
}

uint32_t read(void *, uint64_t reg)
{
  const uintptr_t va = address(reg);
  return va ? load(va) : UINT32_MAX;
}

void write(void *, uint64_t reg, uint32_t word)
{
  if (const uintptr_t va = address(reg)) store(va, word);
}

void delay(void *, unsigned us)
{
  if (us >= 1000) IOSleep(us / 1000);
  if (us % 1000) IODelay(us % 1000);
}

uint32_t rpmhLoad(void *base, uint32_t off) { return load(uintptr_t(base) + off); }
void rpmhStore(void *base, uint32_t off, uint32_t word) { store(uintptr_t(base) + off, word); }

bool loadMmcx()
{
  if (gRpmhMap) return true;
  auto *db = static_cast<Sm8750CmdDb *>(IOMallocData(sizeof(Sm8750CmdDb)));
  if (!db) return false;
  auto *map = mapRange(pianohw::kCmdDb, Sm8750CmdDbBytes);
  bool ok = false, mx = false;
  if (map) {
    const Sm8750RpmhIo io{reinterpret_cast<void *>(map->getVirtualAddress()), rpmhLoad, nullptr, nullptr};
    unsigned count = 0, mxCount = 0;
    ok = !Sm8750CmdDbCopy(&io, db) &&
         !Sm8750CmdDbArc(db, "mmcx.lvl", &gMmcx.addr, gMmcx.vlvl, &count);
    if (ok) gMmcx.count = uint8_t(count);
    mx = ok && !Sm8750CmdDbArc(db, "mxc.lvl", &gMxc.addr, gMxc.vlvl, &mxCount);
    if (mx) gMxc.count = uint8_t(mxCount);
    map->release();
  }
  IOFreeData(db, sizeof(Sm8750CmdDb));
  gMmcx.present = ok;
  gMxc.present = mx;
  if (ok) gRpmhMap = mapRange(pianohw::kRscDrv2, pianohw::kRscDrv2Bytes);
  return gRpmhMap != nullptr;
}

Sm8750RpmhIo rpmhIo()
{
  return {reinterpret_cast<void *>(gRpmhMap->getVirtualAddress()), rpmhLoad, rpmhStore, delay};
}

bool voteMmcx(void *, bool on)
{
  if (gMmcxUncertain) return false;
  if (!on && !gMmcxRequested) return true;
  if (!loadMmcx()) return false;
  static const PianoMmVotesOps ops{
    nullptr,
    [](void *, unsigned resource) { return resource == PIANO_MM_MMCX ? gMmcx.addr : 0u; },
    [](void *, unsigned resource, uint32_t value, uint32_t *level) {
      return resource == PIANO_MM_MMCX ? Sm8750RpmhArcLevel(&gMmcx, value, level) : int(Sm8750RpmhArgument);
    },
    [](void *, const PianoMmCmd *commands, unsigned count) {
      if (count != 1) return int(Sm8750RpmhArgument);
      const Sm8750RpmhCmd cmd{commands[0].addr, commands[0].data};
      const auto io = rpmhIo();
      Sm8750RpmhResult result{};
      const int rc = Sm8750RpmhWriteActive(&io, &cmd, 1, 1, &result);
      gMmcxUncertain = rc == Sm8750RpmhTimeout || rc == Sm8750RpmhIoError;
      return rc;
    },
    [](void *, uint32_t ms) { IOSleep(ms); },
    nullptr,
  };
  PianoMmVotes vote{};
  vote.words = piano_mm_votes;
  vote.lock = &piano_mm_votes_owner;
  vote.tag = kTag;
  vote.client = PIANO_MM_DISPLAY;
  vote.bound_ms = 100;
  vote.floor[PIANO_MM_MMCX] = kMmcxPanelFloor;
  vote.ops = &ops;
  const uint32_t needs[PIANO_MM_RESOURCES] = {0, on ? kMmcxHbr2 : 0u, 0};
  if (piano_mm_votes_update(&vote, 1u << PIANO_MM_MMCX, needs) != PianoMmOk) return false;
  gMmcxRequested = gMmcxRequested || on;
  const auto io = rpmhIo();
  Sm8750RpmhResult result{};
  uint32_t actual = UINT32_MAX;
  const int rc = Sm8750RpmhReadActive(&io, gMmcx.addr, &actual, &result);
  // Other broker users can change their own needs after the update. This
  // client's requirement is covered by the permanent panel floor.
  const bool ok = !rc && actual < gMmcx.count && gMmcx.vlvl[actual] >= kMmcxPanelFloor;
  if (ok && !on) gMmcxRequested = false;
  return ok;
}

bool voteMx(void *, bool turbo)
{
  if (gMxcUncertain) return false;
  if (!turbo && !gMxcRequested) return true;
  if (!loadMmcx() || !gMxc.present) return false;
  static const PianoMmVotesOps ops{
    nullptr,
    [](void *, unsigned resource) { return resource == PIANO_MM_MXC ? gMxc.addr : 0u; },
    [](void *, unsigned resource, uint32_t value, uint32_t *level) {
      return resource == PIANO_MM_MXC ? Sm8750RpmhArcLevel(&gMxc, value, level) : int(Sm8750RpmhArgument);
    },
    [](void *, const PianoMmCmd *commands, unsigned count) {
      if (count != 1) return int(Sm8750RpmhArgument);
      const Sm8750RpmhCmd cmd{commands[0].addr, commands[0].data};
      const auto io = rpmhIo();
      Sm8750RpmhResult result{};
      const int rc = Sm8750RpmhWriteActive(&io, &cmd, 1, 1, &result);
      gMxcUncertain = rc == Sm8750RpmhTimeout || rc == Sm8750RpmhIoError;
      return rc;
    },
    [](void *, uint32_t ms) { IOSleep(ms); },
    nullptr,
  };
  PianoMmVotes vote{};
  vote.words = piano_mm_votes;
  vote.lock = &piano_mm_votes_owner;
  vote.tag = kTag;
  vote.client = PIANO_MM_DISPLAY;
  vote.bound_ms = 100;
  vote.ops = &ops;
  const uint32_t needs[PIANO_MM_RESOURCES] = {turbo ? kMxHbr3 : 0u, 0, 0};
  if (piano_mm_votes_update(&vote, 1u << PIANO_MM_MXC, needs) != PianoMmOk) return false;
  gMxcRequested = gMxcRequested || turbo;
  const auto io = rpmhIo();
  Sm8750RpmhResult result{};
  uint32_t actual = UINT32_MAX;
  const int rc = Sm8750RpmhReadActive(&io, gMxc.addr, &actual, &result);
  const bool ok = !rc && actual < gMxc.count && (!turbo || gMxc.vlvl[actual] >= kMxHbr3);
  if (ok && !turbo) gMxcRequested = false;
  return ok;
}

bool phy(void *, bool on, uint8_t lanes, bool reversed) { return piano_port_phy(on, lanes, reversed); }

DpSm8750 gBoard({{nullptr, read, write, delay}, voteMmcx, phy, voteMx});
DpComboPhy gCombo(gBoard.ops());

} // namespace

DpSm8750 &dpBoard() { return gBoard; }

DpComboPhy &dpBoardCombo() { return gCombo; }

} // namespace pianodp
