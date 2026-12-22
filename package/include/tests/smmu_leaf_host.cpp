// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoSmmuLeaf.h: the words, and what they mean to a TLB shared by two banks. The model matches entries as ARM IHI 0062D.c table
// 2-5 allows (one VMID, no bank number in the tag) and drops them as MMU-500 with erratum 752357 does.
#include "PianoSmmuLeaf.h"
#include <cstdio>
#include <vector>

using namespace pianosmmu;
static unsigned checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

struct Tlb {
  struct Entry { uint64_t page, leaf; uint16_t asid; };
  std::vector<Entry> entries;
  static bool global(uint64_t leaf) { return !(leaf >> 11 & 1); }
  // An access of the bank: a hit, else its own table's leaf is cached.
  uint64_t access(unsigned bank, uint64_t iova, uint64_t own)
  {
    for (const auto &e : entries)
      if (e.page == iova >> 12 && (global(e.leaf) || e.asid == ttbrHigh(0, bank) >> 16)) return e.leaf & kLeafOut;
    entries.push_back({iova >> 12, own, uint16_t(ttbrHigh(0, bank) >> 16)});
    return own & kLeafOut;
  }
  void tlbival(uint64_t operand)
  {
    std::erase_if(entries, [&](const Entry &e) {
      return !global(e.leaf) && e.asid == operand >> 48 && e.page == (operand & 0xfffffffffffull);
    });
  }
};

int main()
{
  constexpr uint64_t first = 0x8d0001000ull, second = 0xb4a300000ull, iova = 0x20000000;
  // The descriptor words: Linux's for a non-coherent executable page, and each attribute in its own bits.
  static_assert(stage1Page(first, kLeafReadWrite | kLeafOuterShareable) == (first | 0xe43));
  static_assert(stage1Block(0x80000000, kLeafReadWrite | kLeafInnerShareable) == 0x80000f41);
  static_assert(stage1Page(first, kLeafReadOnly | kLeafNoExecute) == (first | 0xcc3 | 3ull << 53));
  static_assert(stage1Page(first | 0xfff, 0) == (first | 0xc03));
  static_assert(ttbrHigh(0x8a9f94000ull, 79) == 0x004f0008);
  static_assert(tlbiVa(0x12345678, 2) == (2ull << 48 | 0x12345));
  for (unsigned a = 0; a < 128; ++a)
    for (unsigned b = 0; b < a; ++b) CHECK(bankAsid(a) != bankAsid(b));
  { // Two banks at one input address: each gets its own page, in either order.
    Tlb tlb;
    CHECK(tlb.access(79, iova, stage1Page(first, kLeafReadWrite)) == first);
    CHECK(tlb.access(78, iova, stage1Page(second, kLeafReadWrite)) == second);
    CHECK(tlb.access(79, iova, 0) == first && tlb.access(78, iova, 0) == second);
    // One bank's invalidation removes its entry and only its entry.
    tlb.tlbival(tlbiVa(iova, 79));
    CHECK(tlb.access(78, iova, 0) == second);
    CHECK(tlb.access(79, iova, stage1Page(second + 4096, kLeafReadWrite)) == second + 4096);
  }
  { // The known positive: the global word the drivers used to write gives the wrong page, and TLBIVAL leaves it there.
    constexpr uint64_t global = first | 0x443;
    Tlb tlb;
    CHECK(tlb.access(79, iova, global) == first);
    CHECK(tlb.access(78, iova, stage1Page(second, kLeafReadWrite)) == first);
    tlb.tlbival(tlbiVa(iova, 79));
    CHECK(tlb.access(79, iova, stage1Page(second, kLeafReadWrite)) == first);
  }
  std::printf("PianoSmmuLeaf: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}
