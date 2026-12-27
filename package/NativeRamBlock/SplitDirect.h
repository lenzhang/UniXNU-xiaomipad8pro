// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "DirectDisk.h"

// data-store-split=N: one large request served with up to N store commands in flight instead of a serial chain.
//
// directDiskIOWithPolicy issues one run, waits for it, copies, and only then issues the next. Here each run has its own lane and
// starts without waiting for the previous one. Runs retire in start order. For staged runs, a read copies into the request buffer
// when it retires and a write copies from the buffer before it starts.
//
// Only whole-page requests take this path, and only writes whose policy has no per-run durability step (cached overwrites and the
// batch mode's first touches): the write-through path (data FUA, then bitmap FUA) keeps its serial order.
//
//   Store:  int beginRead(lane, block, count, dst)   1 the command is in flight; 0 not started (no free transport slot, or the
//                                                    stage cannot be lent to the controller): nothing happened; -1 failed
//           bool endRead(lane)                       waits for the lane's command; false: failed
//           bool read(block, count, dst)             the synchronous command (used only with no lane in flight)
//   Stages: uint8_t *take(lane, &pages, wait)        memory for the lane's run, `pages` lowered to what it holds. wait: this request has
//                                                    no command in flight, so it may wait; null: there will be none. Otherwise null:
//                                                    none to spare now
//           uint8_t *data(lane)                      what the lane has
//           void give(lane, synchronous)             the lane's command (or the synchronous one, or none) is done with it
//   Policy: bool has(page); bool write(first, count, data)   as DirectDisk.h
//           int begin(lane, first, count, data); bool end(lane, first, count, keep)   a write run's two halves; `keep` false after
//                                                    an earlier run failed: wait for the command, publish nothing
//
// A lane that was started is always ended before this returns, whatever failed: its stage may be the controller's until then.
// Returns the bytes completed from the start of the request without a gap; a run after the first failure is never reported.
struct DirectSplit {
  // UniXNU-piano 2026-11-29 (ufs-slots): was 8. A lane past the first takes a UFS slot only while more than native-ufs-slot-reserve
  // are free (the store passes it as a spare command), so many lanes never crowd out the other requests' commands.
  static constexpr unsigned kMaxLanes = 31;

  // One 4 KiB page may need one PRD even when the buffer is virtually contiguous: 1024 pages (4 MiB), the transport's
  // kMaxPrds/kXferMax. The Data disk advertises and splits up to 8 MiB requests (kDirectMaxIoPages; sizing adapted from
  // Snapdragon8Elite-Hackintosh fef96b1, MIT, see NOTICE.md); a run still stays within one command's PRDT (maxRunPages)
  // and the stage/lane capacity decides its actual size.
  static constexpr uint32_t kUfsMaxLendablePages = 1024;
  static constexpr uint32_t kDirectMaxIoPages = 2048;   // 8 MiB request limit; up to 8 lanes of 1 MiB at split=8
  static constexpr uint32_t kUfsMaxSegmentBytes = 256U << 10;
  static constexpr uint32_t kTargetMinPages = 64;

  static uint32_t maxRunPages(uint32_t lanePages) {
    return lanePages < kUfsMaxLendablePages ? lanePages : kUfsMaxLendablePages;
  }

  // Target no more than one lane per 256 KiB. A 1 MiB request gets four
  // 256 KiB runs, and a 4 MiB request gets eight 512 KiB runs at eight lanes.
  // The memory a lane gets can still make its run smaller.
  static uint32_t runPagesFor(uint32_t lanePages, uint64_t length, unsigned lanes) {
    const uint32_t cap = maxRunPages(lanePages);
    const uint64_t pages = length / 4096;
    if (pages / kTargetMinPages < lanes) lanes = static_cast<unsigned>(pages / kTargetMinPages);
    if (lanes < 2) return cap;
    const uint64_t pagesPerLane = pages / lanes + (pages % lanes != 0);
    return pagesPerLane < cap ? static_cast<uint32_t>(pagesPerLane) : cap;
  }

  // Whole pages and at least two runs: anything else has nothing to overlap.
  static bool worthwhile(uint64_t offset, uint64_t length, uint32_t runPages, unsigned lanes) {
    return lanes > 1 && runPages && !(offset & 4095) && !(length & 4095) && length > (uint64_t) runPages * 4096;
  }

  // kDirect tries reads into the request's pages first. Result 2 (pages
  // cannot be lent) uses a stage. Writes always copy into a private stage.
  template<bool kDirect = false, class Seed, class Store, class Stages, class Buf, class Policy>
  static uint64_t run(const Seed &seed, persist::Overlay &ov, Store &store, Stages &stages, unsigned lanes, uint32_t runPages,
                      bool write, uint64_t offset, uint64_t length, Buf &buf, bool *storeError, Policy &policy)
  {
    static const uint8_t zero[4096] = {};
    *storeError = false;
    if (!worthwhile(offset, length, runPages, lanes) || lanes > kMaxLanes) return 0;
    if (offset > seed.bytes || length > seed.bytes - offset) return 0;
    if (!ov.active || (write && ov.readOnly)) return 0;
    const uint64_t lastIndex = (offset + length - 1) / 4096;
    if (lastIndex >= ov.pages) return 0;

    struct Flight { uint64_t at, index; uint32_t pages; unsigned lane; bool direct; } flight[kMaxLanes];
    unsigned head = 0, count = 0, freeLanes = (1U << lanes) - 1;
    uint64_t good = length;   // the request is complete up to here unless something fails earlier
    auto fail = [&](uint64_t at, bool store) {
      if (at < good) good = at;
      if (store) *storeError = true;
    };
    auto retire = [&] {
      const Flight f = flight[head];
      head = (head + 1) % kMaxLanes;
      --count;
      freeLanes |= 1U << f.lane;
      const uint64_t bytes = (uint64_t) f.pages * 4096;
      if (write) {
        if (!policy.end(f.lane, f.index, f.pages, good > f.at)) fail(f.at, true);
      } else if (!store.endRead(f.lane)) {
        fail(f.at, true);
      } else if (good > f.at && !f.direct) {
        const uint64_t got = buf.copy(f.at, stages.data(f.lane), bytes);
        if (got != bytes) fail(f.at + got, false);
      }
      if (!f.direct) stages.give(f.lane, false);
    };

    uint64_t done = 0;
    while (done < length && good == length) {
      const uint64_t index = (offset + done) / 4096;
      if (!write && !policy.has(index)) {
        // A page the store does not hold: the seed's (or zero), copied at once. It needs no lane and no order.
        const uint8_t *page = ov.selfContained ? nullptr : seed.find(index);
        const uint64_t got = buf.copy(done, page ? page : zero, 4096);
        if (got != 4096) { fail(done + got, false); break; }
        done += 4096;
        continue;
      }
      uint32_t n = 1;
      if (write) while (n < runPages && (uint64_t) (n + 1) * 4096 <= length - done) ++n;
      else while (n < runPages && index + n <= lastIndex && policy.has(index + n)) ++n;
      uint64_t bytes = (uint64_t) n * 4096;
      if (!freeLanes) { retire(); continue; }
      const unsigned lane = static_cast<unsigned>(__builtin_ctz(freeLanes));
      int started = 2;
      bool direct = false, staged = false;
      // The run's private memory, with a write's data in it. Holding commands in flight, this thread only takes what is to spare.
      auto stage = [&] {
        uint32_t room = n;
        uint8_t *const memory = stages.take(lane, &room, !count);
        if (!memory) return false;
        staged = true;
        n = room;
        bytes = (uint64_t) n * 4096;
        return !write || buf.read(done, memory, bytes) == bytes;
      };
      if constexpr (kDirect) {
        if (!write) {
          started = store.beginReadAt(lane, persist::pageBlock(ov.pages, index), n, done);
          direct = started == 1;
        }
      }
      if (started == 2) {
        if (!stage()) {
          if (!staged && count) { retire(); continue; }
          fail(done, !staged);
          if (staged) stages.give(lane, false);
          break;
        }
        started = write ? policy.begin(lane, index, n, stages.data(lane))
                        : store.beginRead(lane, persist::pageBlock(ov.pages, index), n, stages.data(lane));
      }
      if (started > 0) {
        freeLanes &= ~(1U << lane);
        flight[(head + count) % kMaxLanes] = {done, index, n, lane, direct};
        ++count;
        done += bytes;
        continue;
      }
      if (started < 0 || count) {
        if (staged) stages.give(lane, false);
        if (started < 0) { fail(done, true); break; }
        // Not started. With commands of this request in flight, wait for the oldest and try again: its transport slot becomes free,
        // and this thread never sleeps for a slot while it holds others. With none in flight, run this one synchronously.
        retire();
        continue;
      }
      bool ok = staged || stage();
      if (!ok) {
        fail(done, !staged);
      } else if (!(ok = write ? policy.write(index, n, stages.data(lane))
                              : store.read(persist::pageBlock(ov.pages, index), n, stages.data(lane)))) {
        fail(done, true);
      } else if (!write) {
        const uint64_t got = buf.copy(done, stages.data(lane), bytes);
        if (!(ok = got == bytes)) fail(done + got, false);
      }
      if (staged) stages.give(lane, true);
      if (!ok) break;
      done += bytes;
    }
    while (count) retire();
    return good < done ? good : done;
  }
};
