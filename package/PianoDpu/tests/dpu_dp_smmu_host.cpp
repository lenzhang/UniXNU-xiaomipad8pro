// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpuDpDma.h"
#include "RamModel.h"   // the probed PA domain (IMPL-WP3): the model bound to DpuHw.h's hooks in main()
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
using namespace pianodpu;
using namespace pianodpu::dp;
constexpr uint64_t rootPa = testram::kWindowStretch + 0x100000;
constexpr uint64_t leavesPa = testram::kWindowStretch + 0x200000;
constexpr uint64_t guardPa = testram::kWindowStretch + 0x300000;
constexpr uint64_t framePa = testram::kWindowStretch + 0x400000;
constexpr uint32_t cb = 0x23000;
constexpr unsigned bankNumber = 2;
unsigned checks;
#define CHECK(expr) do { ++checks; if (!(expr)) { std::fprintf(stderr, "%d: %s\n", __LINE__, #expr); std::abort(); } } while (0)

struct Fixture {
  std::vector<uint64_t> root = std::vector<uint64_t>(smmu::kTableBytes / 8);
  std::vector<uint64_t> leaves = std::vector<uint64_t>(kDmaTableBytes / 8, UINT64_MAX);
  smmu::BankPlan bank;
  smmu::Tables primary;
  DmaArena arena;
  std::vector<uint64_t> primarySnapshot;
  unsigned cleans = 0, writes = 0, syncs = 0, delayed = 0;
  uint32_t tlbiBase = 0;
  unsigned tlbiPages = 0, pending = 0;
  bool barrierSeen = false, timeout = false;

  explicit Fixture(smmu::Stage stage)
  {
    bank.stage = stage;
    bank.bank = bankNumber;
    bank.cb = cb;
    primary = {root.data(), rootPa, stage};
    auto clean = [](const void *, size_t) {};
    smmu::buildTables(primary, clean);
    const char *why = nullptr;
    for (unsigned slot = 0; slot < smmu::kSlots; ++slot) {
      const uint64_t panel[] = {framePa + slot * 4096};
      CHECK(smmu::mapSlot(primary, slot, panel, 1, guardPa, clean, &why));
    }
    const auto old = root;
    CHECK(!arena.reserve(primary, leaves.data(), rootPa, clean));
    CHECK(!arena.reserve(primary, leaves.data(), leavesPa + 1, clean));
    CHECK(!arena.reserve(primary, leaves.data(), testram::kWindowEnd - 4096, clean));
    const auto managed = pageManagedHook;
    pageManagedHook = [](uint64_t pa) { return pa != leavesPa + kDmaPage && testram::pageManaged(pa); };
    CHECK(!arena.reserve(primary, leaves.data(), leavesPa, clean));
    pageManagedHook = managed;
    auto &l2 = primary.page(smmu::kL2Page)[kSlotBase >> 21];
    l2 = 1;
    CHECK(!arena.reserve(primary, leaves.data(), leavesPa, clean) && l2 == 1);
    l2 = 0;
    CHECK(root == old);
    unsigned allCleans = 0;
    CHECK(arena.reserve(primary, leaves.data(), leavesPa, [&](const void *p, size_t n) {
      if (!allCleans++) CHECK(p == leaves.data() && n == kDmaTableBytes && l2 == 0);
      else CHECK(p == &l2 && n == kDmaTables * sizeof(uint64_t) && l2 == smmu::tableDesc(leavesPa));
    }));
    CHECK(allCleans == 2 && !arena.reserve(primary, leaves.data(), leavesPa, clean));
    const unsigned edge = (kSlotBase >> 21) + 512;
    for (unsigned i = 0; i < old.size(); ++i) {
      const uint64_t expected = i >= edge && i < edge + kDmaTables ?
                                smmu::tableDesc(leavesPa + uint64_t(i - edge) * 4096) : old[i];
      CHECK(root[i] == expected);
    }
    for (auto pte : leaves) CHECK(pte == 0);
    primarySnapshot = root;
  }

  Walk lookup(uint32_t iova) const
  {
    SmmuBank b{};
    b.tcr = smmu::kTcrS1;
    b.ttbr0lo = uint32_t(rootPa);
    b.ttbr0hi = uint32_t(rootPa >> 32);
    return walk(b, iova, [&](uint64_t pa) -> uint64_t {
      if (pa >= rootPa && pa - rootPa < smmu::kTableBytes) return root[(pa - rootPa) / 8];
      if (pa >= leavesPa && pa - leavesPa < kDmaTableBytes) return leaves[(pa - leavesPa) / 8];
      CHECK(false);
      return 0;
    });
  }

  void expect(unsigned slot, unsigned pages)
  {
    CHECK(pending == 0 && !barrierSeen);
    tlbiBase = slotIova(slot);
    tlbiPages = pages;
  }
  void clean(const void *p, size_t bytes)
  {
    const auto *pte = static_cast<const uint64_t *>(p);
    CHECK(!pending && root == primarySnapshot);
    CHECK(pte == leaves.data() + (tlbiBase - kSlotBase) / kDmaPage && bytes == tlbiPages * sizeof(uint64_t));
    ++cleans;
  }
  void wr64(uint32_t reg, uint64_t value)
  {
    const bool s1 = bank.stage == smmu::Stage::s1;
    CHECK(reg == cb + (s1 ? smmu::kTlbival : smmu::kTlbiipas2l));
    CHECK(value == ((s1 ? uint64_t(bankNumber) << 48 : 0) | ((tlbiBase >> 12) + pending)));
    CHECK(!barrierSeen && pending++ < tlbiPages);
    ++writes;
  }
  void barrier()
  {
    CHECK(pending == tlbiPages && root == primarySnapshot);
    barrierSeen = true;
  }
  void wr(uint32_t reg, uint32_t value)
  {
    CHECK(barrierSeen && reg == cb + smmu::kTlbSync && value == UINT32_MAX);
    barrierSeen = false;
    pending = 0;
    ++syncs;
  }
  uint32_t rd(uint32_t reg)
  {
    CHECK(reg == cb + smmu::kTlbStatus);
    return timeout;
  }
  void delayUs(unsigned us) { CHECK(us == 1); ++delayed; }
};

void boundaries(smmu::Stage stage)
{
  Fixture f(stage);
  std::vector<uint64_t> pages(kMaxPages, framePa);
  CHECK(!f.arena.map(kSlotCount, pages.data(), 1, f.bank, f));
  CHECK(!f.arena.map(0, nullptr, 1, f.bank, f));
  CHECK(!f.arena.map(0, pages.data(), 0, f.bank, f));
  CHECK(!f.arena.map(0, pages.data(), kMaxPages + 1, f.bank, f));
  // Unaligned, below the window (a region1 hole) and at the probed top are refused; so is every firmware address.
  for (const uint64_t bad : {framePa + 1, uint64_t(testram::kWindowStretch - 4096), uint64_t(testram::kWindowEnd)}) {
    pages.back() = bad;
    CHECK(!f.arena.map(0, pages.data(), kMaxPages, f.bank, f));
  }
  for (const uint64_t fw : testram::kFirmwarePages) {
    pages.back() = fw;
    CHECK(!f.arena.map(0, pages.data(), kMaxPages, f.bank, f));
  }
  // The fixture pages of the WP3 row: adopted region0, region1 below the old window base, and the 24 GB top are accepted.
  pages[0] = testram::kRegion0Page;
  pages[1] = testram::kRegion1Page;
  pages.back() = testram::kTopPage;
  CHECK(!f.arena.owns(0) && !f.cleans && !f.writes && !f.syncs);
  f.expect(0, kMaxPages);
  CHECK(f.arena.map(0, pages.data(), unsigned(pages.size()), f.bank, f));
  CHECK(!f.arena.map(0, pages.data(), 1, f.bank, f));
  // MMU-500 leaves a global entry alive on TLBIVAL (erratum 752357): every stage-1 leaf here is not-global. Stage 2 has no such bit.
  for (unsigned i = 1; i <= kMaxPages; ++i) CHECK(bool(f.leaves[i] >> 11 & 1) == (stage == smmu::Stage::s1));
  CHECK(!f.lookup(slotIova(0) - 1).ok);
  CHECK(f.lookup(slotIova(0)).pa == pages[0]);
  CHECK(f.lookup(slotIova(0) + kDmaPage).pa == pages[1]);
  CHECK(f.lookup(slotIova(0) + (kMaxPages - 1) * kDmaPage).pa == pages.back());
  CHECK(!f.lookup(slotIova(0) + kMaxPages * kDmaPage).ok);
  CHECK(!f.lookup(slotIova(1) - 1).ok);
  const auto ptes = f.leaves;
  CHECK(!f.arena.retire(false, f.bank, f) && f.arena.owns(0));
  CHECK(f.leaves == ptes && f.syncs == 1);
  f.timeout = true;
  CHECK(!f.arena.retire(true, f.bank, f) && f.arena.owns(0));
  CHECK(!f.lookup(slotIova(0)).ok && f.delayed == 5000 && f.cleans == 2);
  CHECK(!f.arena.map(0, pages.data(), 1, f.bank, f));
  f.timeout = false;
  CHECK(f.arena.retire(true, f.bank, f) && !f.arena.owns(0));
  CHECK(f.cleans == 2 && f.syncs == 3 && f.root == f.primarySnapshot);
  CHECK(f.lookup(kSplash).pa == kSplash);
  for (unsigned i = 0; i < smmu::kSlots; ++i) {
    CHECK(f.lookup(smmu::slotIova(i)).pa == framePa + i * 4096);
    CHECK(f.lookup(smmu::slotIova(i) + kDmaPage).pa == guardPa);
  }

  // A failed publish also keeps the span until a synchronized cleanup, even
  // when the attempt never reached any fetch pipe.
  f.expect(1, 1);
  f.timeout = true;
  CHECK(!f.arena.map(1, pages.data(), 1, f.bank, f) && f.arena.owns(1));
  CHECK(f.lookup(slotIova(1)).pa == pages[0]);
  CHECK(!smmu::descWritable(stage, f.leaves[kSlotPages + 1]));
  CHECK(!f.lookup(slotIova(1) + kDmaPage).ok);
  f.timeout = false;
  CHECK(f.arena.retire(true, f.bank, f) && !f.arena.owns(1));
  CHECK(!f.lookup(slotIova(1)).ok && f.root == f.primarySnapshot);
}
}  // namespace

int main()
{
  testram::bind();   // the probed PA domain, before any page is offered to the arena
  boundaries(smmu::Stage::s1);
  boundaries(smmu::Stage::s2);
  std::printf("PianoDpu shared MDSS SMMU: %u checks, 0 failures\n", checks);
}
