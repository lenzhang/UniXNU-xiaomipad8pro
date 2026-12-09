// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Step 41's refusal names its check (BuildFail): each refusal of vsmmu::validTableStorage/build gives its own reason with the PA and
// the top, and the verdicts are bit-identical to the pre-diagnostic code (kept here as a reference) for a table of cases.
// c++ -std=c++20 -O2 -Wall -Wextra -Werror -I .. smmu_build_why_host.cpp -o /tmp/smmu_build_why_host && /tmp/smmu_build_why_host
#include <cstdio>
#include <cstring>
#include <vector>
#include "VideoArena.h"
#include "RamModel.h"
using namespace pianovideo;
static unsigned failures;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %u: %s\n", __LINE__, #x); ++failures; } } while (0)

// The code as it was before BuildFail: the boolean the new one must keep.
static bool oldValid(const vsmmu::Tables &t)
{
  const uint64_t top = dramTop();
  if (!t.cpu || t.pageCount < vsmmu::kTablePages || t.pageCount > vsmmu::kMaxSessionTablePages || t.pa >= top ||
      uint64_t(t.pageCount) * 4096 > top - t.pa) return false;
  for (unsigned i = 0; i < t.pageCount; ++i)
    if (!arenaPagePa(t.pa + uint64_t(i) * 4096)) return false;
  return true;
}
static bool oldBuild(const vsmmu::Tables &t, const uint64_t *pages, unsigned count, uint64_t scratch)
{
  if (!oldValid(t) || !pages || count != vsmmu::kUcPages) return false;
  for (unsigned i = 0; i < count; ++i)
    if (!arenaPagePa(pages[i])) return false;
  return arenaPagePa(scratch);
}

using R = vsmmu::BuildFail::Reason;
static constexpr uint64_t kWin = testram::kWindowStretch;   // a hole-free stretch of the window; the model's top is 0xe00000000

struct Case {
  const char *name;
  bool cpu;                 // table has a CPU mapping
  unsigned pageCount;
  uint64_t pa;
  int badUc;                // UC page index replaced by badUcPa (-1: none)
  uint64_t badUcPa;
  uint64_t scratch;
  bool nullPages;
  unsigned count;
  bool ok;
  R reason;
  unsigned index;
  uint64_t whyPa;           // the PA a refusal names
  uint64_t top;             // the top the check used
};

static void casesTest()
{
  std::vector<uint64_t> mem(vsmmu::kMaxSessionTablePages * 512);
  std::vector<uint64_t> uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kWin + 0x10000000ull + 0x2000ull * i;
  const uint64_t okScratch = kWin + 0x3000000, kTop = testram::kWindowEnd;
  const unsigned T = vsmmu::kTablePages;
  const uint64_t good = kWin + 0x40000000ull;
  const uint64_t hole = 0x8af6fd000ull;   // a firmware hole inside the window: below the top, not managed
  const Case cases[] = {
      {"all ok", true, T, good, -1, 0, okScratch, false, vsmmu::kUcPages, true, R::None, 0, 0, 0},
      {"all ok, session-size table", true, vsmmu::kMaxSessionTablePages, good, -1, 0, okScratch, false, vsmmu::kUcPages, true, R::None, 0, 0, 0},
      {"cpu null", false, T, good, -1, 0, okScratch, false, vsmmu::kUcPages, false, R::Cpu, 0, good, kTop},
      {"page count low", true, T - 1, good, -1, 0, okScratch, false, vsmmu::kUcPages, false, R::PageCount, T - 1, good, kTop},
      {"page count zero", true, 0, good, -1, 0, okScratch, false, vsmmu::kUcPages, false, R::PageCount, 0, good, kTop},
      {"page count high", true, vsmmu::kMaxSessionTablePages + 1, good, -1, 0, okScratch, false, vsmmu::kUcPages, false, R::PageCount,
       vsmmu::kMaxSessionTablePages + 1, good, kTop},
      // The step-2 failure: a table in the window above a top that is only base + bank sum (0x680000000 on the 24 GiB unit).
      {"pa at the top", true, T, kTop, -1, 0, okScratch, false, vsmmu::kUcPages, false, R::TopBound, T, kTop, kTop},
      {"pa above the top", true, T, kTop + 0x1000, -1, 0, okScratch, false, vsmmu::kUcPages, false, R::TopBound, T,
       kTop + 0x1000, kTop},
      {"pa+size past the top", true, T, kTop - 3 * 4096, -1, 0, okScratch, false, vsmmu::kUcPages, false, R::TopFit, T, kTop - 3 * 4096, kTop},
      {"table page not managed", true, T, hole - 2 * 4096, -1, 0, okScratch, false, vsmmu::kUcPages, false, R::TablePage, 2, hole, kTop},
      {"first table page not managed", true, T, hole, -1, 0, okScratch, false, vsmmu::kUcPages, false, R::TablePage, 0, hole, kTop},
      {"UC page not managed", true, T, good, 5, 0x9d200000ull, okScratch, false, vsmmu::kUcPages, false, R::UcPage, 5, 0x9d200000ull, kTop},
      {"UC page unaligned", true, T, good, 7, uc[7] + 1, okScratch, false, vsmmu::kUcPages, false, R::UcPage, 7, uc[7] + 1, kTop},
      {"scratch not managed", true, T, good, -1, 0, 0xfc800000ull, false, vsmmu::kUcPages, false, R::Scratch, 0, 0xfc800000ull, kTop},
      {"no pages", true, T, good, -1, 0, okScratch, true, vsmmu::kUcPages, false, R::Count, vsmmu::kUcPages, good, kTop},
      {"count short", true, T, good, -1, 0, okScratch, false, vsmmu::kUcPages - 1, false, R::Count, vsmmu::kUcPages - 1, good, kTop},
  };
  for (const Case &c : cases) {
    std::vector<uint64_t> pages = uc;
    if (c.badUc >= 0) pages[unsigned(c.badUc)] = c.badUcPa;
    vsmmu::Tables t{c.cpu ? mem.data() : nullptr, c.pa, c.pageCount};
    const uint64_t *p = c.nullPages ? nullptr : pages.data();
    const bool want = oldBuild(t, p, c.count, c.scratch);
    CHECK(want == c.ok);   // the table's own expectation of the old verdict
    vsmmu::BuildFail why;
    why.reason = R::Count;   // a stale value must be cleared on success
    const bool got = vsmmu::build(t, p, c.count, c.scratch, &why);
    if (got != want || why.reason != c.reason || why.index != c.index || why.pa != c.whyPa || why.top != (c.ok ? 0 : c.top)) {
      std::printf("case \"%s\": got %d want %d; reason %s index %u pa %#llx top %#llx\n", c.name, got, want, vsmmu::buildFailName(why.reason),
                  why.index, (unsigned long long)why.pa, (unsigned long long)why.top);
      ++failures;
    }
    // No out parameter: the same verdict. validTableStorage alone: the same verdict as the old code, and the same reason for a table refusal.
    vsmmu::Tables t2 = t;
    CHECK(vsmmu::build(t2, p, c.count, c.scratch) == want);
    vsmmu::BuildFail vwhy;
    const bool vgot = vsmmu::validTableStorage(t, &vwhy);
    CHECK(vgot == oldValid(t) && vsmmu::validTableStorage(t) == oldValid(t));
    if (!vgot) CHECK(vwhy.reason == c.reason && vwhy.index == c.index && vwhy.pa == c.whyPa && vwhy.top == c.top);
    else CHECK(vwhy.reason == R::None && vwhy.top == 0 && vwhy.pa == 0);
    // A refused build leaves the table words as they were (zero here); only a success writes.
    if (!got) CHECK(mem[0] == 0 && mem[512] == 0);
    else std::memset(mem.data(), 0, mem.size() * sizeof mem[0]);
  }
}

static void namesTest()
{
  const char *seen[9];
  unsigned n = 0;
  for (unsigned r = 0; r <= unsigned(R::Count); ++r) {
    const char *name = vsmmu::buildFailName(R(r));
    CHECK(name && *name);
    for (unsigned i = 0; i < n; ++i) CHECK(std::strcmp(seen[i], name) != 0);   // every reason has its own string
    seen[n++] = name;
  }
  CHECK(std::strcmp(vsmmu::buildFailName(R::None), "none") == 0 && std::strcmp(vsmmu::buildFailName(R::TopBound), "top-bound") == 0);
}

// The probed top below the table's storage: the refusal names the top-bound check with both numbers (the pad2 kernel-A shape).
static void lowTopTest()
{
  std::vector<uint64_t> mem(vsmmu::kTablePages * 512), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kWin + 0x10000000ull + 0x2000ull * i;
  vsmmu::Tables t{mem.data(), 0x8e40c4000ull, vsmmu::kTablePages};
  static uint64_t top;
  top = 0x680000000ull;
  dramTopHook = [] { return top; };
  vsmmu::BuildFail why;
  CHECK(!vsmmu::build(t, uc.data(), vsmmu::kUcPages, kWin + 0x3000000, &why));
  CHECK(why.reason == R::TopBound && why.pa == 0x8e40c4000ull && why.top == 0x680000000ull);
  top = 0xc00000000ull;   // a top that holds the table passes
  CHECK(vsmmu::build(t, uc.data(), vsmmu::kUcPages, kWin + 0x3000000, &why) && why.reason == R::None);
  testram::bind();
}

int main()
{
  testram::bind();
  casesTest();
  namesTest();
  lowTopTest();
  if (failures) {
    std::printf("%u failure(s)\n", failures);
    return 1;
  }
  std::puts("smmu_build_why_host: ok");
  return 0;
}
