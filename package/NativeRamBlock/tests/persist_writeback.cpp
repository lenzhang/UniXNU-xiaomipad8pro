// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../BatchPublish.h"
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

namespace {

constexpr uint64_t kTestPages = 64;
constexpr uint64_t kSeedBytes = kTestPages * 4096;

struct FakeSeed {
  uint64_t bytes = kSeedBytes;
  uint8_t pages[kTestPages][4096];

  FakeSeed ()
  {
    for (uint64_t i = 0; i < kTestPages; ++i) {
      memset (pages[i], static_cast<int> (0x10 + (i & 0x3F)), 4096);
    }
  }

  const uint8_t *find (uint64_t index) const
  {
    return index < kTestPages ? pages[index] : nullptr;
  }
};

// Simulates a UFS LUN with persistent NAND (`nand`) and a volatile write cache (`vcache`).
// Non-FUA writes enter `vcache`; reads see `vcache` over `nand`; `sync()` commits `vcache` to `nand`.
struct VolatileCacheDevice {
  uint64_t totalBlocks = 0;
  uint64_t bitmapBlockCount = 0;
  std::vector<uint8_t> nand;
  std::map<uint64_t, std::vector<uint8_t>> vcache;

  enum class OpKind { Sync, WriteFua, WriteCached };
  struct LogEntry {
    OpKind kind;
    uint64_t block;
    uint32_t count;
  };
  std::vector<LogEntry> log;

  bool failNextSync = false;
  bool failSecondSync = false;
  bool failNextBitmapWrite = false;
  unsigned syncsSinceArm = 0;

  explicit VolatileCacheDevice (uint64_t pages)
  {
    bitmapBlockCount = persist::bitmapBlocks (pages);
    totalBlocks = persist::windowBlocks (pages);
    // Pre-fill NAND page area with stale pre-existing garbage (0xDE) / UNMAP zeros (0x00)
    // to catch any bitmap bit that reaches NAND ahead of its data page.
    nand.assign (static_cast<size_t> (totalBlocks * 4096), 0xDE);
    memset (nand.data (), 0, static_cast<size_t> ((1 + bitmapBlockCount) * 4096));
    // Mark even pages as UNMAP zeros in the store area.
    for (uint64_t i = 0; i < pages; i += 2) {
      const uint64_t blk = persist::pageBlock (pages, i);
      memset (&nand[static_cast<size_t> (blk * 4096)], 0x00, 4096);
    }
  }

  bool read (uint64_t block, uint32_t count, void *dst) const
  {
    if (block + count > totalBlocks) return false;
    auto *out = static_cast<uint8_t *> (dst);
    for (uint32_t k = 0; k < count; ++k) {
      const uint64_t b = block + k;
      auto it = vcache.find (b);
      if (it != vcache.end ()) memcpy (out + k * 4096ULL, it->second.data (), 4096);
      else memcpy (out + k * 4096ULL, &nand[static_cast<size_t> (b * 4096)], 4096);
    }
    return true;
  }

  bool write (uint64_t block, uint32_t count, const void *src, bool fua)
  {
    if (block + count > totalBlocks) return false;
    if (failNextBitmapWrite && block >= 1 && block <= bitmapBlockCount) {
      failNextBitmapWrite = false;
      return false;
    }
    log.push_back ({ fua ? OpKind::WriteFua : OpKind::WriteCached, block, count });
    const auto *in = static_cast<const uint8_t *> (src);
    for (uint32_t k = 0; k < count; ++k) {
      const uint64_t b = block + k;
      if (fua) {
        memcpy (&nand[static_cast<size_t> (b * 4096)], in + k * 4096ULL, 4096);
        vcache.erase (b);
      } else {
        auto &slot = vcache[b];
        slot.assign (in + k * 4096ULL, in + (k + 1) * 4096ULL);
      }
    }
    return true;
  }

  bool sync ()
  {
    ++syncsSinceArm;
    if (failNextSync) {
      failNextSync = false;
      return false;
    }
    if (failSecondSync && syncsSinceArm == 2) {
      failSecondSync = false;
      return false;
    }
    log.push_back ({ OpKind::Sync, 0, 0 });
    for (const auto &kv : vcache) {
      memcpy (&nand[static_cast<size_t> (kv.first * 4096)], kv.second.data (), 4096);
    }
    vcache.clear ();
    return true;
  }

  // Worst-case power-loss / reset reordering: device evicts any cached bitmap blocks to NAND
  // while losing all cached data blocks.
  void resetReorderBitmapFirst ()
  {
    for (const auto &kv : vcache) {
      if (kv.first >= 1 && kv.first <= bitmapBlockCount) {
        memcpy (&nand[static_cast<size_t> (kv.first * 4096)], kv.second.data (), 4096);
      }
    }
    vcache.clear ();
  }

  // Power loss that drops all uncommitted volatile cache.
  void resetDropCache () { vcache.clear (); }
};

struct FuaOps {
  VolatileCacheDevice &dev;
  bool read (uint64_t b, uint32_t n, void *d) { return dev.read (b, n, d); }
  bool write (uint64_t b, uint32_t n, const void *s) { return dev.write (b, n, s, true); }
  bool sync () { return dev.sync (); }
};

static void readLogicalPage (const FakeSeed &seed, const persist::Overlay &ov, const VolatileCacheDevice &dev,
                             uint64_t pageIndex, uint8_t out[4096])
{
  if (ov.has (pageIndex)) {
    assert (dev.read (persist::pageBlock (ov.pages, pageIndex), 1, out));
  } else {
    if (ov.selfContained) memset (out, 0, 4096);
    else memcpy (out, seed.find (pageIndex), 4096);
  }
}

// The flush contract APFS relies on, at every point a reset can hit: after each device command of a random run of page writes
// (new pages and overwrites, written cached and marked in the deferred bitmap as the driver does) and flushes (DirectWriteState::flush), the
// device is reset with any subset of its volatile cache reaching NAND. Reopened, every page must read what it held at the last
// flush that completed before the reset, or a value written to it after that flush; the stale NAND under the store (0xDE, unmap
// zeros) must never show.
static void testResetAtEveryCommandKeepsWhatAFlushCompleted ()
{
  FakeSeed seed;
  uint8_t seedHash[32] = {};
  for (unsigned i = 0; i < 32; ++i) seedHash[i] = static_cast<uint8_t> (0x40 + i);
  constexpr uint64_t kPages = kTestPages;
  uint64_t rng = 0x9E3779B97F4A7C15ULL;
  auto next = [&] () { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; };

  for (unsigned run = 0; run < 4; ++run) {
    VolatileCacheDevice dev (kPages);
    FuaOps fua { dev };
    std::vector<uint8_t> bits (static_cast<size_t> (persist::bitmapBlocks (kPages) * 4096), 0);
    std::vector<uint8_t> dirty (static_cast<size_t> (DirectBatch::dirtyBytes (persist::bitmapBlocks (kPages))), 0);
    persist::Overlay ov;
    DirectBatch batch;
    DirectWriteState state;
    uint8_t snapshot[4096];
    batch.configure (dirty.data (), persist::bitmapBlocks (kPages), 0);
    // Alternate legacy seed and bound system store through exactly the same publication machinery.
    const bool system = run & 1;
    const uint64_t bind = system ? 37713919 : 0;   // layout_pad2, installed pool window
    const auto policy = system ? persist::OpenPolicy::System : persist::OpenPolicy::Normal;
    if (system) persist::encodeHeader (dev.nand.data (), kPages, seedHash, 1, persist::kSystem | persist::kSelfContained, 0, bind);
    assert (ov.open (fua, kPages, seedHash, false, bits.data (), false, 0, bind, bind, policy) ==
            (system ? persist::Open::Resumed : persist::Open::Fresh));

    // What each page may read after a reset: its value at the last completed flush, or one written since.
    std::vector<uint8_t> flushed (kPages), current (kPages);
    std::vector<std::vector<uint8_t>> since (kPages);
    for (uint64_t i = 0; i < kPages; ++i) flushed[i] = current[i] = system ? 0 : seed.find (i)[0];
    struct Point {
      VolatileCacheDevice dev;
      std::vector<uint8_t> flushed;
      std::vector<std::vector<uint8_t>> since;
    };
    std::vector<Point> points;
    auto snap = [&] () { points.push_back ({ dev, flushed, since }); };
    struct SnapOps {
      VolatileCacheDevice &dev;
      std::function<void ()> snap;
      bool publish (uint64_t b, const void *s) { const bool ok = dev.write (b, 1, s, true); snap (); return ok; }
      bool sync () { const bool ok = dev.sync (); snap (); return ok; }
    } ops { dev, snap };

    uint8_t value = 0x60;
    for (unsigned op = 0; op < 48; ++op) {
      if (next () % 5 == 0) {
        assert (state.flush (ops, [&] { return batch.publish (ov, ops, snapshot); }));
        flushed = current;
        for (auto &s : since) s.clear ();
        continue;
      }
      const uint64_t page = next () % kPages;
      uint8_t data[4096];
      memset (data, ++value, sizeof data);
      since[page].push_back (value);   // a write in flight may reach the medium before its completion
      assert (dev.write (persist::pageBlock (kPages, page), 1, data, false));
      snap ();
      state.markCached ();
      batch.note (ov, state, page, 1);
      current[page] = value;
    }

    for (const Point &point : points) {
      std::vector<uint64_t> cached;
      for (const auto &kv : point.dev.vcache) cached.push_back (kv.first);
      const unsigned subsets = cached.size () <= 10 ? 1U << cached.size () : 256U;
      for (unsigned s = 0; s < subsets; ++s) {
        VolatileCacheDevice crashed = point.dev;
        for (size_t k = 0; k < cached.size (); ++k) {
          const bool reaches = cached.size () <= 10 ? ((s >> k) & 1U) : (next () & 1U);
          if (reaches) memcpy (&crashed.nand[static_cast<size_t> (cached[k] * 4096)], crashed.vcache[cached[k]].data (), 4096);
        }
        crashed.resetDropCache ();
        FuaOps reopenedOps { crashed };
        std::vector<uint8_t> rbits (bits.size (), 0);
        persist::Overlay reopened;
        assert (reopened.open (reopenedOps, kPages, seedHash, false, rbits.data (), false, 0, bind, bind, policy) ==
                persist::Open::Resumed);
        assert (reopened.system == system && reopened.boundLba == bind);
        for (uint64_t i = 0; i < kPages; ++i) {
          uint8_t page[4096];
          readLogicalPage (seed, reopened, crashed, i, page);
          bool allowed = page[0] == point.flushed[i];
          for (uint8_t v : point.since[i]) allowed = allowed || page[0] == v;
          assert (allowed);
          for (unsigned b = 1; b < 4096; ++b) assert (page[b] == page[0]);
        }
      }
    }
  }
}
} // namespace
int main () { testResetAtEveryCommandKeepsWhatAFlushCompleted (); puts ("persist_writeback: ok"); }
