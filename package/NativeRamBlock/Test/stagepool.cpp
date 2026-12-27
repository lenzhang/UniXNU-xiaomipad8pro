// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano: StagePool.h alone: what is refused, who waits, what collects a waiter's memory, and memory a command may still own.
// The pool inside the whole driver: staging-lifetime.cpp.
#include "../StagePool.h"

#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <random>
#include <set>
#include <thread>
#include <vector>

namespace {
using Pool = DirectStagePool;
constexpr uint32_t kUnit = Pool::kUnitPages, kChunk = Pool::kChunkPages;

struct Memory {
  std::vector<std::vector<uint8_t>> chunk = std::vector<std::vector<uint8_t>>(Pool::kChunks, std::vector<uint8_t>(kChunk * persist::kBlock));
  Pool pool;
  explicit Memory(unsigned count = Pool::kChunks) { for (unsigned c = 0; c < count; ++c) pool.add(chunk[c].data()); }
};
// One thread: a wait that nothing ends is a failure.
struct Env {
  Pool &pool;
  std::vector<Pool::Lease> pending;   // writes past their completion
  unsigned wakes = 0;
  bool reap() {
    if (pending.empty()) return false;
    pool.give(*this, pending.back(), false);
    pending.pop_back();
    return true;
  }
  void wait() { assert(!"waits with nothing to wait for"); }
  void wake() { ++wakes; }
};

void rules() {
  Memory m;
  Pool &pool = m.pool;
  Env env{pool, {}};
  assert(pool.units() == 40);
  // Four further megabytes are to spare; the last one is kept for a request's first stage.
  std::vector<Pool::Lease> lanes;
  for (unsigned k = 0; k < 4; ++k) {
    lanes.push_back(pool.take(kChunk, true));
    assert(lanes.back() && lanes.back().pages == kChunk);
  }
  assert(!pool.take(kUnit, true) && !pool.take(1, true));
  Pool::Lease first = pool.take(kChunk, false);
  assert(first && first.pages == kChunk && pool.used == 40 && pool.peak == 40);
  assert(!pool.take(1, false));
  // With part of a chunk free a first stage is smaller, never refused.
  pool.give(env, first, false);
  Pool::Lease small = pool.take(3, false), next = pool.take(kChunk, false), rest = pool.take(kChunk, false);
  assert(small.pages == 3 && next.pages == kChunk / 2 && rest.pages == kChunk / 4);
  // Nothing free: a waiter collects the pending writes first.
  env.pending.push_back(small);
  assert(!pool.waits);
  pool.take(kUnit, false);   // the last unit
  Pool::Lease waited = pool.takeWaiting(env, kChunk);
  assert(waited && waited.pages == kUnit && env.pending.empty() && pool.waits == 1 && !pool.waiting);
}

void lost() {
  Memory m{1};
  Pool &pool = m.pool;
  Env env{pool, {}};
  Pool::Lease a = pool.take(kChunk / 2, false), b = pool.take(kChunk / 2, false);
  const uint8_t *const owned = a.data;
  pool.give(env, a, true);
  pool.give(env, b, false);
  assert(!a && !b && pool.used == 4 && pool.usable());
  for (unsigned k = 0; k < 100; ++k) {
    Pool::Lease lease = pool.takeWaiting(env, kChunk);
    assert(lease.pages == kChunk / 2 && lease.data != owned);
    pool.give(env, lease, k == 99);
  }
  assert(!pool.usable() && !pool.takeWaiting(env, 1));   // all of it lost: no memory, and no wait
  unsigned freed = 0;
  pool.release([&](uint8_t *) { ++freed; });
  assert(!freed);
}

// Threads with a stage each and further ones when to spare: nobody owns another's memory, everybody ends.
void threads() {
  Memory m{2};
  std::mutex gate;
  std::condition_variable sleepers;
  struct Gate {
    std::mutex &gate;
    std::condition_variable &sleepers;
    bool reap() { return false; }
    void wait() {
      std::unique_lock<std::mutex> hold(gate, std::adopt_lock);
      sleepers.wait(hold);
      hold.release();
    }
    void wake() { sleepers.notify_all(); }
  } env{gate, sleepers};
  std::vector<std::thread> clients;
  for (unsigned id = 1; id <= 31; ++id)
    clients.emplace_back([&, id] {
      std::mt19937 rng{id};
      for (unsigned k = 0; k < 200; ++k) {
        std::vector<Pool::Lease> held;
        for (unsigned lane = 0; lane < 3; ++lane) {
          gate.lock();
          Pool::Lease lease = lane ? m.pool.take(kUnit << rng() % 3, true) : m.pool.takeWaiting(env, 1 + rng() % kChunk);
          gate.unlock();
          if (!lease) break;
          for (uint32_t page = 0; page < lease.pages; ++page) lease.data[page * persist::kBlock] = static_cast<uint8_t>(id);
          held.push_back(lease);
        }
        assert(!held.empty());
        std::this_thread::yield();
        for (Pool::Lease &lease : held) {
          for (uint32_t page = 0; page < lease.pages; ++page) assert(lease.data[page * persist::kBlock] == id);
          gate.lock();
          m.pool.give(env, lease, false);
          gate.unlock();
        }
      }
    });
  for (auto &t : clients) t.join();
  assert(!m.pool.used && !m.pool.waiting && m.pool.peak <= m.pool.units() && m.pool.waits);
  printf("OK stagepool: spare and first stages, collection by a waiter, lost memory never lent; 31 threads on 2 MiB, %llu waits, all served\n",
         static_cast<unsigned long long>(m.pool.waits));
}
}  // namespace

int main()
{
  rules();
  lost();
  threads();
}
