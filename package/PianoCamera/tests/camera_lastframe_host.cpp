// SPDX-License-Identifier: GPL-2.0-or-later
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I package/PianoCamera package/PianoCamera/tests/camera_lastframe_host.cpp -o /tmp/camera_lastframe_host && /tmp/camera_lastframe_host
// The ABI 1 last frame's buffer as a lease (CameraLastFrame.h; PianoCamera.cpp: serve's loop and its idle deadline sleep,
// sequence's two ends of a capture, rawAllocate, rawExpireLocked, and the user client's memory type 0 and free). The lease is
// production code; modeled are the descriptor (live buffers are counted), the service lock, the clock and the deadline sleep,
// a capture (allocate when the lease has none, copy the frame, keep it) and client connections (map, close). What the policy
// asks for (POLICY-system-memory.md gap C1): no buffer before the first capture, one after, released after the idle time when
// nothing maps it, kept while a connection maps it, a new one at the next capture. Scripted first, then with threads.
#include "../CameraLastFrame.h"
#include "../PianoCameraABI.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

namespace {
using pianocamera::lastframe::Expire;
using pianocamera::lastframe::Lease;

constexpr uint64_t kIdle = pianocamera::lastframe::kIdleMs;   // the model's clock ticks once per millisecond
static_assert(kIdle == 30000);
constexpr uint64_t kRearFrame = 3110400, kFrontFrame = 4080ull * 1836;   // 1080p NV12 and the front's RAW10 line count x stride

enum class Rc { success, noMemory, badArgument };

// PianoCameraFrameInfo's three fields the lease touches; status 1 is "no capture yet" (serve).
struct Info {
  uint32_t status = 1;
  uint64_t bytes = 0;
  uint32_t sequence = 0;
};

struct Conn {
  bool closed = false, rawMapped = false;   // closed_, rawMapped_
};

// The kext's state under gServeLock, and its calls in the kernel's order. A "descriptor" is a shared_ptr token: `live` counts
// the descriptors not yet released, so a release under a mapping or a leak would show.
struct Kext {
  Lease lease;
  Info info;
  std::shared_ptr<int> rawMem;   // gRawMem
  unsigned live = 0;
  uint64_t now = 1000, kept = 0;   // mach_absolute_time; the bytes frameReady copied
  unsigned wakes = 0;              // IOLockWakeup(&gRequestPending) from a connection's free
  unsigned keptLines = 0;

  std::shared_ptr<int> rawExpireLocked()
  {
    const Expire e = lease.expire(now);
    if (e == Expire::kept) ++keptLines;
    if (e != Expire::released) return nullptr;
    std::shared_ptr<int> expired = rawMem;
    rawMem.reset();
    if (info.status == 0) {
      info.status = kPianoCameraFrameReleased;
      info.bytes = 0;
    }
    return expired;
  }
  // The loop's passes while the clock stands: the sleep ends at the deadline (THREAD_TIMED_OUT) and the idle buffer is
  // reaped, the lock dropped for the release. Before the deadline the thread sleeps on (the test moves the clock).
  void settle()
  {
    for (;;) {
      const uint64_t deadline = lease.deadline();
      if (!deadline || now < deadline) return;   // IOLockSleep: a request or a connection's free wakes it
      if (std::shared_ptr<int> expired = rawExpireLocked()) {
        --live;
        expired.reset();
      }
    }
  }
  bool rawAllocate(bool fail)
  {
    if (fail) return false;
    rawMem = std::make_shared<int>(0);
    ++live;
    lease.allocated();
    return true;
  }
  // serve's request, the allocation, sequence (frameReady, fillInfo) and the idle time.
  Rc capture(uint64_t frameBytes, bool failAlloc = false)
  {
    const bool allocate = lease.beginCapture();
    if (allocate && !rawAllocate(failAlloc)) {
      lease.endCapture(0);
      return Rc::noMemory;
    }
    kept = rawMem ? frameBytes : 0;
    info.status = kept ? 0u : 2u;
    info.bytes = kept;
    ++info.sequence;
    lease.endCapture(now + kIdle);
    return Rc::success;
  }
  // clientMemoryForType, memory type 0: the buffer (and the connection's hold, once) or kIOReturnBadArgument.
  Rc mapType0(Conn &c)
  {
    if (c.closed || !rawMem) return Rc::badArgument;
    if (!c.rawMapped) {
      c.rawMapped = true;
      lease.mapped();
    }
    return Rc::success;
  }
};

// free(): the connection's hold goes, and the serve loop looks again.
void free(Kext &k, Conn &c)
{
  if (!c.rawMapped) return;
  c.rawMapped = false;
  k.lease.unmapped(k.now);
  ++k.wakes;
}

void expectNoBuffer(const Kext &k)
{
  assert(!k.lease.backed() && !k.lease.deadline() && !k.rawMem && k.live == 0);
}

// The lifecycle the policy asks for, in order.
void testLifecycle()
{
  Kext k;
  Conn a;
  expectNoBuffer(k);
  assert(k.info.status == 1 && k.lease.maps() == 0 && !a.rawMapped);
  assert(k.mapType0(a) == Rc::badArgument && !a.rawMapped);   // nothing to map before the first capture
  // The first capture allocates, keeps the frame and starts the idle time.
  assert(k.capture(kRearFrame) == Rc::success);
  assert(k.lease.backed() && k.live == 1 && k.lease.allocations() == 1 && !k.lease.busy());
  assert(k.info.status == 0 && k.info.bytes == kRearFrame && k.info.sequence == 1);
  assert(k.lease.deadline() == k.now + kIdle);
  const std::shared_ptr<int> first = k.rawMem;
  assert(k.mapType0(a) == Rc::success && k.lease.maps() == 1);
  k.now += kIdle - 1;
  k.settle();
  assert(k.lease.backed() && k.live == 1 && k.lease.releases() == 0);   // one tick early: nothing
  // Kept while mapped: the idle time passes, the lease stops waiting, the frame stays in memory 0.
  ++k.now;
  k.settle();
  assert(k.lease.backed() && k.live == 1 && k.lease.releases() == 0 && k.lease.deadline() == 0 && k.keptLines == 1);
  assert(k.info.status == 0 && k.info.bytes == kRearFrame && k.rawMem == first);
  for (unsigned i = 0; i < 50; ++i) {
    k.now += 1000;
    k.settle();
  }
  assert(k.lease.backed() && k.live == 1 && k.keptLines == 1);   // no further pass waits for it
  // The next capture reuses the buffer a connection maps: no second allocation; its own idle time passes: kept again.
  assert(k.capture(kFrontFrame) == Rc::success);
  assert(k.lease.allocations() == 1 && k.live == 1 && k.rawMem == first && k.lease.deadline() == k.now + kIdle);
  assert(k.info.bytes == kFrontFrame && k.info.sequence == 2);
  k.now += kIdle;
  k.settle();
  assert(k.lease.backed() && k.live == 1 && k.keptLines == 2 && k.lease.deadline() == 0);
  // The connection is gone long after the idle time passed: due at once, released on the loop's next pass.
  k.now += 5000;
  free(k, a);
  assert(k.lease.maps() == 0 && k.lease.deadline() == k.now && k.wakes == 1);
  assert(k.lease.backed() && k.live == 1);
  k.settle();
  expectNoBuffer(k);
  assert(k.lease.releases() == 1 && k.info.status == kPianoCameraFrameReleased && k.info.bytes == 0 && k.info.sequence == 2);
  assert(k.mapType0(a) == Rc::badArgument);
  assert(first.use_count() == 1);   // the kext's reference was the last: the descriptor is gone (released outside the lock)
  // Released after the idle time with no mapping; a new buffer at the next capture.
  assert(k.capture(kRearFrame) == Rc::success && k.lease.allocations() == 2 && k.live == 1 && k.rawMem != first);
  assert(k.info.status == 0 && k.info.bytes == kRearFrame && k.info.sequence == 3);
  k.now += kIdle - 1;
  k.settle();
  assert(k.lease.backed() && k.live == 1);
  ++k.now;
  k.settle();
  expectNoBuffer(k);
  assert(k.lease.releases() == 2 && k.keptLines == 2 && k.info.status == kPianoCameraFrameReleased);
  assert(k.capture(kFrontFrame) == Rc::success && k.lease.allocations() == 3 && k.live == 1);
  assert(k.lease.allocations() == 3 && k.lease.releases() == 2);
}

// Connections: two keep it until the last is gone; one that maps inside the idle time and closes before it leaves the deadline
// alone; a second handout to one connection (an unmap calls clientMemoryForType too) adds no keeper; a closed connection maps
// nothing; with no connection at all the capture's own idle time releases the buffer.
void testConnections()
{
  {
    Kext k;
    Conn a, b;
    assert(k.capture(kRearFrame) == Rc::success);
    assert(k.mapType0(a) == Rc::success && k.mapType0(b) == Rc::success && k.mapType0(b) == Rc::success);
    assert(k.lease.maps() == 2);
    k.now += kIdle;
    k.settle();
    assert(k.lease.backed() && k.keptLines == 1 && k.lease.deadline() == 0);
    free(k, a);
    assert(k.lease.maps() == 1 && k.lease.deadline() == 0 && k.lease.backed());   // b still maps it
    k.now += 100000;
    k.settle();
    assert(k.lease.backed() && k.live == 1);
    free(k, b);
    assert(k.lease.deadline() == k.now);
    k.settle();
    expectNoBuffer(k);
    free(k, b);   // free() twice: nothing
    assert(k.lease.maps() == 0 && k.wakes == 2);
  }
  {
    Kext k;
    Conn a;
    assert(k.capture(kRearFrame) == Rc::success);
    k.now += 5000;
    assert(k.mapType0(a) == Rc::success);
    k.now += 5000;
    free(k, a);
    assert(k.lease.deadline() == k.now + 20000 && k.lease.backed());   // the idle time was still running
    k.settle();
    assert(k.lease.backed() && k.live == 1);
    k.now += 20000;
    k.settle();
    expectNoBuffer(k);
    assert(k.keptLines == 0);
  }
  {
    Kext k;
    Conn a;
    assert(k.capture(kRearFrame) == Rc::success);
    assert(k.mapType0(a) == Rc::success);
    assert(k.mapType0(a) == Rc::success);   // a second mapping of the same connection: still one keeper
    assert(k.lease.maps() == 1 && k.lease.deadline() == k.now + kIdle);
    a.closed = true;
    assert(k.mapType0(a) == Rc::badArgument);
    free(k, a);
    k.settle();
    assert(k.lease.backed() && k.live == 1 && k.lease.deadline() == k.now + kIdle);   // the idle time had not passed
    k.now += kIdle;
    k.settle();
    expectNoBuffer(k);
  }
  {
    // No connection ever maps it: the capture's own idle time releases it, and Info tells a later client so.
    Kext k;
    assert(k.capture(kRearFrame) == Rc::success);
    Conn late;
    k.now += kIdle;
    k.settle();
    assert(k.mapType0(late) == Rc::badArgument && !late.rawMapped && k.info.status == kPianoCameraFrameReleased);
  }
}

// A capture in flight owns the buffer: nothing is released under the frame copy, and a connection that goes meanwhile does not
// arm a release before the capture ends. A failed allocation fails its capture and leaves the lease as it was.
void testCaptureInFlight()
{
  Kext k;
  assert(k.capture(kRearFrame) == Rc::success);
  Conn a;
  assert(k.mapType0(a) == Rc::success);
  k.now += kIdle;
  k.settle();
  assert(k.lease.backed() && k.keptLines == 1);
  // The camera thread took the next request (beginCapture) when the connection goes.
  const bool allocate = k.lease.beginCapture();
  assert(!allocate && k.lease.busy() && k.lease.deadline() == 0);
  free(k, a);
  assert(k.lease.maps() == 0 && k.lease.deadline() == 0);   // busy: endCapture arms the idle time
  k.now += kIdle;
  k.settle();
  assert(k.lease.backed() && k.live == 1 && k.lease.releases() == 0);   // expire() never releases a busy lease
  k.lease.endCapture(k.now + kIdle);
  k.settle();
  assert(k.lease.backed() && k.lease.deadline() == k.now + kIdle);
  k.now += kIdle;
  k.settle();
  expectNoBuffer(k);
  // The first capture's allocation fails: no buffer, no deadline, the capture answers NoMemory; the next one allocates.
  Kext f;
  assert(f.capture(kRearFrame, true) == Rc::noMemory);
  expectNoBuffer(f);
  assert(!f.lease.busy() && f.info.status == 1 && f.info.sequence == 0 && f.kept == 0);
  assert(f.capture(kRearFrame) == Rc::success && f.lease.allocations() == 1 && f.live == 1);
  assert(f.info.status == 0 && f.info.sequence == 1);
  // After a release, a failed allocation leaves Info as the release left it.
  f.now += kIdle;
  f.settle();
  assert(f.capture(kFrontFrame, true) == Rc::noMemory);
  expectNoBuffer(f);
  assert(f.info.status == kPianoCameraFrameReleased && f.info.bytes == 0 && f.info.sequence == 1);
}

// The camera thread is elsewhere (an ABI 2 live session) while the idle time passes and a connection maps the frame: the
// next pass of the loop keeps it, the connection's end releases it.
void testLateMapping()
{
  Kext k;
  assert(k.capture(kRearFrame) == Rc::success);
  k.now += kIdle + 60000;   // the deadline passed with no pass of the loop
  Conn a;
  assert(k.mapType0(a) == Rc::success);
  assert(k.lease.deadline() == k.now - 60000);   // unmapped() is not called: the old deadline stands until the pass
  k.settle();
  assert(k.lease.backed() && k.keptLines == 1 && k.lease.deadline() == 0);
  k.now += 1000;
  free(k, a);
  k.settle();
  expectNoBuffer(k);
}

// A day of use from a fixed seed: captures, connections that map and go at random times, the loop's passes. Invariants after
// every step: at most one buffer, never released while a connection keeps it, no release without a buffer, every buffer
// allocated is released or is the live one, and a kept buffer is the one the next capture reuses.
void testDay()
{
  std::mt19937 rng(20261208);
  Kext k;
  std::vector<std::unique_ptr<Conn>> conns;
  unsigned captures = 0, failures = 0;
  for (unsigned step = 0; step < 20000; ++step) {
    const unsigned what = rng() % 100;
    if (what < 35) {
      const bool fail = rng() % 50 == 0;
      const Rc rc = k.capture(rng() % 2 ? kRearFrame : kFrontFrame, fail);
      if (rc == Rc::noMemory) ++failures; else ++captures;
    } else if (what < 47) {
      conns.push_back(std::make_unique<Conn>());
      Rc rc = k.mapType0(*conns.back());
      if (rc == Rc::success && rng() % 4 == 0) rc = k.mapType0(*conns.back());   // mapped twice
      (void)rc;
    } else if (what < 80 && !conns.empty()) {
      const size_t i = rng() % conns.size();
      conns[i]->closed = true;
      free(k, *conns[i]);
      conns.erase(conns.begin() + long(i));
    } else {
      k.now += 1 + rng() % 20000;
      k.settle();
    }
    assert(k.live == (k.rawMem ? 1u : 0u));
    assert(k.lease.backed() == bool(k.rawMem));
    assert(k.lease.allocations() == k.lease.releases() + k.live);
    if (k.lease.maps() && k.rawMem) assert(k.info.status == 0 || k.info.status == 2);
    if (!k.lease.maps() && !k.lease.busy() && k.rawMem) assert(k.lease.deadline() != 0);
    assert(k.info.sequence == captures);
    assert(!(k.info.status == 0) || k.rawMem);   // a frame in memory 0 means the buffer exists
  }
  // About one allocation in fifty is refused (the first capture after a release, or after a refusal).
  assert(captures > 4000 && failures > 10 && k.lease.releases() > 100 && k.keptLines > 50);
  for (auto &c : conns) free(k, *c);
  k.now += kIdle;
  k.settle();
  expectNoBuffer(k);
  assert(k.lease.maps() == 0);
  std::printf("day: %u captures, %u refused, %u leases, %u releases, %u kept passes\n", captures, failures, k.lease.allocations(),
              k.lease.releases(), k.keptLines);
}

// ------------------------------------------------------------------------------------------------ threads
using Clock = std::chrono::steady_clock;

// The serve loop and its clients with a real lock: the lease's decisions are the same under contention, the loop releases the
// idle buffer without a further request, and the next capture takes a new one. One tick is one microsecond, so the 30 s idle
// time is 30 ms: the capture client captures every ~40 ms, so most of its captures find no buffer and lease a new one.
struct Threaded {
  std::mutex lock;                 // gServeLock
  std::condition_variable request; // &gRequestPending
  Lease lease;
  std::shared_ptr<int> rawMem;
  int live = 0;
  bool pending = false, done = true, quit = false;
  unsigned connections = 0;
  std::atomic<unsigned> captures{0}, allocations{0}, releases{0}, mapRefusals{0}, mapHits{0};

  static uint64_t now() { return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now().time_since_epoch()).count()); }
  static Clock::time_point at(uint64_t tick) { return Clock::time_point(std::chrono::microseconds(tick)); }

  bool mapType0(bool &holder)
  {
    std::lock_guard<std::mutex> g(lock);
    if (!rawMem) {
      ++mapRefusals;
      return false;
    }
    if (!holder) {
      holder = true;
      ++connections;
      lease.mapped();
    }
    ++mapHits;
    return true;
  }
  void free(bool &holder)
  {
    std::lock_guard<std::mutex> g(lock);
    if (!holder) return;
    holder = false;
    --connections;
    lease.unmapped(now());
    request.notify_all();
  }

  // The worker: the serve loop as PianoCamera.cpp has it (the ABI 2 branch left out), the allocation outside the lock.
  void worker()
  {
    std::unique_lock<std::mutex> g(lock);
    while (!quit) {
      while (!pending || done) {
        // IOLockSleep and IOLockSleepDeadline return on every wakeup of &gRequestPending (a request, a connection's free) or at
        // the deadline: the loop reads the lease again each time.
        const uint64_t deadline = lease.deadline();
        if (!deadline) {
          request.wait(g);
        } else if (request.wait_until(g, at(deadline)) == std::cv_status::timeout) {
          if (lease.expire(now()) == Expire::released) {
            std::shared_ptr<int> expired = rawMem;
            rawMem.reset();
            --live;
            ++releases;
            g.unlock();
            expired.reset();   // the descriptor goes outside the lock
            g.lock();
          }
        }
        if (quit) return;
      }
      const bool allocate = lease.beginCapture();
      g.unlock();
      std::shared_ptr<int> fresh = allocate ? std::make_shared<int>(0) : nullptr;
      g.lock();
      if (fresh) {
        rawMem = fresh;
        ++live;
        lease.allocated();
        ++allocations;
      }
      lease.endCapture(now() + kIdle);
      ++captures;
      done = true;
      request.notify_all();
    }
  }
};

void testThreads()
{
  Threaded t;
  std::thread worker([&] { t.worker(); });
  std::vector<std::thread> clients;
  for (unsigned c = 0; c < 3; ++c) {
    clients.emplace_back([&, c] {
      std::mt19937 rng(1000 + c);
      const bool capturer = c == 0;   // one client captures; two map the last frame and let it go
      bool holder = false;
      for (unsigned i = 0; i < 400; ++i) {
        std::this_thread::sleep_for(std::chrono::microseconds(rng() % (capturer ? 4000 : 3000)));
        {
          std::lock_guard<std::mutex> g(t.lock);
          assert(t.live == (t.rawMem ? 1 : 0) && t.lease.backed() == bool(t.rawMem));
          assert(t.lease.maps() == t.connections);
          assert(t.lease.allocations() == t.releases + unsigned(t.live));
          if (t.rawMem && !t.lease.busy() && !t.lease.maps()) assert(t.lease.deadline() != 0);
        }
        const unsigned what = rng() % 20;
        if (capturer && what == 0) {
          std::unique_lock<std::mutex> g(t.lock);
          if (t.pending && !t.done) continue;   // kIOReturnBusy
          t.pending = true;
          t.done = false;
          t.request.notify_all();
          t.request.wait_for(g, std::chrono::seconds(2), [&] { return t.done; });
          assert(t.done);
        } else if (!capturer && what == 0) {
          if (t.mapType0(holder)) ++t.mapHits;   // a short look at the frame, then let it go
        } else if (!capturer) {
          t.free(holder);
        }
      }
      t.free(holder);
    });
  }
  for (auto &c : clients) c.join();
  {
    std::lock_guard<std::mutex> g(t.lock);
    assert(t.lease.maps() == 0 && t.connections == 0);
  }
  // No client is left: the buffer goes back by the idle time alone, the loop waking on its own deadline.
  const auto waitUntil = Clock::now() + std::chrono::seconds(3);
  bool released = false;
  while (Clock::now() < waitUntil && !released) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    std::lock_guard<std::mutex> g(t.lock);
    released = !t.rawMem && t.lease.deadline() == 0;
  }
  bool late = false;
  {
    std::lock_guard<std::mutex> g(t.lock);
    assert(released && t.live == 0 && !t.lease.backed() && t.lease.maps() == 0);
    assert(t.lease.allocations() == t.releases && t.lease.allocations() > 0);
  }
  assert(!t.mapType0(late) && !late);   // memory type 0 with no buffer: kIOReturnBadArgument, and no keeper
  {
    std::lock_guard<std::mutex> g(t.lock);
    t.quit = true;
    t.request.notify_all();
  }
  worker.join();
  std::printf("threads: %u captures, %u leases and releases, %u maps, %u map refusals\n", t.captures.load(), t.allocations.load(),
              t.mapHits.load(), t.mapRefusals.load());
  assert(t.mapHits > 0 && t.mapRefusals > 0 && t.captures > 10 && t.allocations > 5);
}
}  // namespace

int main()
{
  testLifecycle();
  testConnections();
  testCaptureInFlight();
  testLateMapping();
  testDay();
  testThreads();
  std::printf("camera last frame: all passed\n");
  return 0;
}
