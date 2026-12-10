// SPDX-License-Identifier: MIT
// Run Turnip's actual cache and retirement functions against a deterministic native peer.
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <pthread.h>
#include <set>
#include <vector>

using VkResult = int;
using kern_return_t = int;
constexpr VkResult VK_SUCCESS = 0, VK_NOT_READY = 1, VK_TIMEOUT = 2, VK_ERROR_DEVICE_LOST = -4;
constexpr int KERN_SUCCESS = 0, kIOReturnBusy = 2, kIOReturnNotReady = 6;
enum { NativeAdrenoPurgeableNonVolatile = 2, NativeAdrenoPurgeableVolatile, NativeAdrenoPurgeableEmpty };

#include "cache_declarations.inc"

struct tu_device {int vk = 0; void *darwin_retire = nullptr;};
/* The queue itself (a ring of `capacity` records, grown when full) and the state darwin_reap_locked and darwin_retire_push keep. */
struct darwin_retire_state {
   pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
   darwin_cached_bo *cache = nullptr;
   unsigned cache_count = 0, cache_capacity = 0;
   uint64_t cache_bytes = 0, small_bytes = 0, cache_stamp = 0, last_alloc_ns = 0;
   bool cache_flushing = false;
   darwin_bo_cache_stats cache_stats = {};
   darwin_retired_bo *entries = (darwin_retired_bo *)calloc(2, sizeof(darwin_retired_bo));
   unsigned count = 0, head = 0, capacity = 2, reaped = 0;
   uint64_t enqueued = 0, pending_bytes = 0, backpressure = 0;
   VkResult failure = VK_SUCCESS;
   ~darwin_retire_state() { free(cache); free(entries); pthread_mutex_destroy(&lock); }
};

static unsigned purge_calls, release_calls, busy_releases;
static uint32_t state;
static int purge_result;
static VkResult fence_result;
static bool tu_darwin_purgeable_available() { return true; }
static bool darwin_small(uint64_t size) { return size <= 1024 * 1024; }
static uint64_t darwin_cache_small_budget() { return 8 * 1024 * 1024; }
static uint64_t darwin_cache_budget() { return 64 * 1024 * 1024; }
static uint64_t os_time_get_nano() { return 100; }
static void darwin_cache_log(darwin_retire_state *) {}
static void darwin_trim_arm(darwin_retire_state *) {}
static bool darwin_cs_put(tu_device *, darwin_retire_state *, const darwin_retired_bo *) { return false; }
static VkResult vk_device_set_lost(int *, const char *, ...) { return VK_ERROR_DEVICE_LOST; }
static struct { pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER; uint32_t last_fence = 0; } dw;

/* ---- the native peer of the sustained tests (0028) -------------------------------------------------------------------------
 * A kernel with the bounded-retirement rule, the CP driven by the test, and jobs the client keeps in flight. A BO whose release
 * (purge Volatile, or free) is asked for while the window has work gets a snapshot, the newest job executing at that first refusal;
 * the kernel answers Busy while a job of that snapshot still executes and lets the BO go once the CP passed it, although jobs
 * submitted later execute (with `reviewed`: while ANY job executes, the rule the adversarial review saw, which never let go under
 * back-to-back submissions). A purge is the kernel's other rule, which never changed: refused while any job executes, and the
 * BO stays mapped and its user's (no snapshot is kept for a retry). `stubborn`: the kernel keeps every BO whatever completed (a
 * lease, not a fence). `stalled`: the CP
 * does not advance, so a wait times out. A BO is never let go while a job of its snapshot executes: `violations` counts. */
struct Peer {
   bool reviewed = false, stubborn = false, stalled = false, lost = false;
   uint32_t submitted = 0, completed = 0;
   std::vector<uint32_t> jobs;                /* executing, in fence order */
   std::map<uint64_t, uint32_t> snapshot;     /* BO -> its snapshot (none until a first refusal) */
   unsigned asks = 0, refusals = 0, violations = 0, waits = 0;
   std::set<uint64_t> letGo;                 /* the BOs the kernel let go (a purge or a free), each once */
   uint32_t waited = 0;
   void submit() { jobs.push_back(dw.last_fence = ++submitted); }
   unsigned executing() {   /* the jobs the CP has not passed */
      jobs.erase(std::remove_if(jobs.begin(), jobs.end(), [this](uint32_t fence) { return fence <= completed; }), jobs.end());
      return unsigned(jobs.size());
   }
   bool keeps(uint64_t bo) {
      executing();
      if (jobs.empty())
         return false;
      uint32_t &snap = snapshot[bo];
      if (!snap)
         snap = jobs.back();
      for (uint32_t fence : jobs)
         if (reviewed || fence <= snap) {
            ++refusals;
            return true;
         }
      return false;
   }
   void let(uint64_t bo) {
      const uint32_t snap = snapshot[bo];
      for (uint32_t fence : jobs)
         if (fence <= snap)
            ++violations;
      snapshot.erase(bo);
      letGo.insert(bo);
   }
   int purge(uint64_t bo, uint32_t next, uint32_t *previous) {
      ++asks;
      (void)executing();
      if (stubborn || !jobs.empty()) {
         ++refusals;
         return kIOReturnBusy;
      }
      let(bo);
      *previous = state;
      state = next;
      return KERN_SUCCESS;
   }
   VkResult release(uint64_t bo) {
      ++asks;
      if (stubborn || keeps(bo))
         return VK_NOT_READY;
      let(bo);
      return VK_SUCCESS;
   }
   VkResult wait(uint32_t fence, uint64_t timeout) {
      if (!timeout)   /* the sweep's poll */
         return fence <= completed ? VK_SUCCESS : VK_TIMEOUT;
      ++waits;
      waited = fence;
      if (lost)
         return VK_ERROR_DEVICE_LOST;
      if (stalled)
         return VK_TIMEOUT;
      completed = std::max(completed, fence);
      return VK_SUCCESS;
   }
};
static Peer *peer;

static VkResult darwin_drop_cpu_lease(tu_device *, uint64_t, void **mapping, uint32_t *token)
{
   *mapping = nullptr;
   *token = 0;
   return VK_SUCCESS;
}

static VkResult dw_wait_fence_raw(tu_device *, uint32_t fence, uint64_t timeout)
{
   return peer ? peer->wait(fence, timeout) : fence_result;
}

static VkResult darwin_release_native(tu_device *dev, uint64_t handle, uint64_t, uint64_t, void **mapping, uint32_t *token)
{
   ++release_calls;
   darwin_drop_cpu_lease(dev, handle, mapping, token);
   if (peer)
      return peer->release(handle);
   if (busy_releases) {
      --busy_releases;
      return VK_NOT_READY;
   }
   return VK_SUCCESS;
}

static int darwin_bo_purgeable(uint64_t handle, uint32_t next, uint32_t *previous)
{
   ++purge_calls;
   if (peer)
      return peer->purge(handle, next, previous);
   if (purge_result)
      return purge_result;
   *previous = state;
   state = next;
   return KERN_SUCCESS;
}

#include "cache_backend.inc"

/* A purge the kernel answers Busy (a job of the connection is in flight and may still reach the BO; the kernel parks only an idle
 * window): the BO is not cached, it is released through the kernel's free, which is bounded (0028). NotReady (the VM waking or in
 * recovery): the BO and its IOVA stay pending for the next sweep, which then caches it. */
static bool refused_purge(int status)
{
   tu_device dev;
   darwin_retire_state retire;
   constexpr uint64_t heap_size = 4 * 1024 * 1024;
   retire.entries[0] = {1, 0x100000000, heap_size, nullptr, 0, 42, true, false, false};
   retire.count = 1;
   purge_calls = release_calls = busy_releases = 0;
   state = NativeAdrenoPurgeableNonVolatile;
   purge_result = status;
   fence_result = VK_TIMEOUT;
   pthread_mutex_lock(&retire.lock);
   assert(darwin_reap_locked(&dev, &retire) == VK_SUCCESS && !purge_calls && !release_calls);
   fence_result = VK_SUCCESS;
   assert(darwin_reap_locked(&dev, &retire) == VK_SUCCESS && purge_calls == 1);
   const bool deferred = retire.count == 1 && !release_calls && !retire.cache_count;
   const bool released = !retire.count && release_calls == 1 && !retire.cache_count;
   if (deferred) {
      purge_result = KERN_SUCCESS;
      assert(darwin_reap_locked(&dev, &retire) == VK_SUCCESS);
      assert(!retire.count && !release_calls && retire.cache_count == 1 && retire.cache_bytes == heap_size);
   } else if (released) {
      /* A Busy purge ends the caching of that BO: from now on only its free is asked, never the purge again. */
      retire.entries[0] = {2, 0x100000000, heap_size, nullptr, 0, 42, true, false, false};
      retire.count = 1;
      busy_releases = 1;
      assert(darwin_reap_locked(&dev, &retire) == VK_SUCCESS && purge_calls == 2 && release_calls == 2 && retire.count == 1);
      assert(darwin_reap_locked(&dev, &retire) == VK_SUCCESS && purge_calls == 2 && release_calls == 3 && !retire.count);
   }
   pthread_mutex_unlock(&retire.lock);
   return status == kIOReturnBusy ? released : deferred;
}

static bool keep_discarded_entry_unavailable()
{
   tu_device dev;
   darwin_retire_state retire;
   retire.entries[0] = {1, 0x100000000, 4096, nullptr, 0, 0, true, false, false};
   retire.count = 1;
   purge_result = KERN_SUCCESS;
   state = NativeAdrenoPurgeableNonVolatile;
   pthread_mutex_lock(&retire.lock);
   assert(darwin_reap_locked(&dev, &retire) == VK_SUCCESS && retire.cache_count == 1);
   state = NativeAdrenoPurgeableEmpty;
   release_calls = 0;
   busy_releases = 2;
   darwin_cached_bo out{};
   assert(!darwin_cache_get(&dev, &retire, 4096, false, false, false, &out));
   assert(state == NativeAdrenoPurgeableNonVolatile && release_calls == 1 && retire.cache_count == 1);
   assert(darwin_cache_evict_unlocked(&dev, &retire, 0) == VK_NOT_READY);
   const bool withheld = !darwin_cache_get(&dev, &retire, 4096, false, false, false, &out);
   if (withheld) {
      assert(retire.cache_bytes == 4096 && retire.small_bytes == 4096);
      assert(darwin_cache_evict_unlocked(&dev, &retire, 0) == VK_SUCCESS);
      assert(!retire.cache_count && !retire.cache_bytes && !retire.small_bytes && release_calls == 3);
   }
   pthread_mutex_unlock(&retire.lock);
   return withheld;
}

/* The queue part of darwin_bo_finish: the record of a freed BO of `bytes` joins the ring, through the actual admission. */
static void push(tu_device &dev, darwin_retire_state &retire, uint64_t bo, uint64_t bytes, bool cacheable = true)
{
   darwin_retired_bo record = {bo, 0x100000000ull + bo * bytes, bytes, nullptr, 0, 0, cacheable, false, false};
   pthread_mutex_lock(&retire.lock);
   const bool queued = darwin_retire_push(&dev, &retire, &record);
   pthread_mutex_unlock(&retire.lock);
   assert(queued);
}
static VkResult sweep(tu_device &dev, darwin_retire_state &retire)
{
   pthread_mutex_lock(&retire.lock);
   const VkResult result = darwin_reap_locked(&dev, &retire);
   pthread_mutex_unlock(&retire.lock);
   return result;
}

/* The review's P1.1, sustained: two jobs of the window execute at every step, each submitted before the older completed, and
 * every turn frees a BO no job lists. The BO of the turn before asks while the next job executes (its own fence completed), is
 * kept by the kernel (Busy: its snapshot is that job) and is let go one snapshot later while a job submitted after the request
 * executes: never in an idle gap. 1000 turns. Bounded kernel (reviewed false): the queue holds yesterday's BO and today's, two
 * records and 8 KiB, all 1000 turns; nothing ever waits. The reviewed rule: nothing is let go, the queue grows by one each turn. */
static bool sustainedPipelined(bool reviewed)
{
   tu_device dev;
   darwin_retire_state retire;
   Peer p;
   p.reviewed = reviewed;
   peer = &p;
   p.submit();
   uint32_t older = p.submitted;
   constexpr unsigned turns = 1000;
   unsigned peak = 0;
   uint64_t peakBytes = 0;
   for (unsigned turn = 1; turn <= turns; ++turn) {
      p.submit();                        /* A: in before the older job completed: two execute */
      const uint32_t a = p.submitted;
      push(dev, retire, turn, 4096);     /* BO of the turn, its last use A. In its sweep the BO of two turns ago went (the CP
                                             passed its snapshot); yesterday's BO asks while both jobs execute */
      const unsigned asking = retire.count;
      assert(p.executing() == 2);
      if (!reviewed)
         assert(asking == (turn == 1 ? 1u : 2u));   /* yesterday's BO was kept: Busy, its snapshot the newer job */
      p.completed = older;
      assert(sweep(dev, retire) == VK_SUCCESS);     /* the older job passed: yesterday's BO is kept, its snapshot is A */
      assert(retire.count == asking);
      p.submit();                        /* B: after the request */
      const uint32_t b = p.submitted;
      p.completed = a;                   /* the CP passes the snapshot while B executes: the next turn's sweep lets it go */
      assert(p.executing() == 1);        /* no idle gap, at any step */
      peak = std::max(peak, asking);
      peakBytes = std::max(peakBytes, retire.pending_bytes);
      older = b;
   }
   assert(retire.backpressure == 0 && p.waits == 0 && p.violations == 0);
   if (reviewed) {
      assert(retire.count == turns && p.letGo.empty());
   } else {
      assert(peak == 2 && peakBytes == 8192 && p.letGo.size() == turns - 2 && p.refusals == 3 * (turns - 1) &&
             retire.reaped == turns - 2);   /* per BO: the Busy purge, then the two refused frees */
   }
   p.completed = p.submitted;
   assert(sweep(dev, retire) == VK_SUCCESS);     /* the window idle at last: the reviewed rule lets go too */
   assert(!retire.count && p.letGo.size() == turns && retire.reaped == turns && p.violations == 0);
   peer = nullptr;
   return true;
}

/* The count cap under a stalled GPU: DARWIN_RETIRE_CAP records queue without a wait, the next free waits DARWIN_RETIRE_WAIT_SLICES
 * slices for the oldest record's fence and, the CP having moved not at all, the ring takes ONE record; once the CP moves again the
 * next free's two waits (the oldest fence, then the fence the kernel keeps that BO behind) let all of it go. */
static void countCap()
{
   tu_device dev;
   darwin_retire_state retire;
   Peer p;
   p.stalled = true;
   peer = &p;
   for (uint64_t i = 1; i <= DARWIN_RETIRE_CAP; ++i) {
      p.submit();
      push(dev, retire, i, 4096);
   }
   assert(retire.count == DARWIN_RETIRE_CAP && retire.capacity == DARWIN_RETIRE_CAP && !p.waits && !retire.backpressure);
   p.submit();
   push(dev, retire, DARWIN_RETIRE_CAP + 1, 4096);
   assert(p.waits == DARWIN_RETIRE_WAIT_SLICES && p.waited == 1);
   assert(retire.backpressure == DARWIN_RETIRE_WAIT_SLICES);
   assert(retire.count == DARWIN_RETIRE_CAP + 1 && retire.capacity == DARWIN_RETIRE_CAP + 1);
   p.stalled = false;
   p.submit();
   push(dev, retire, DARWIN_RETIRE_CAP + 2, 4096);
   assert(p.waits == DARWIN_RETIRE_WAIT_SLICES + 2 && p.waited == DARWIN_RETIRE_CAP + 2 && !retire.count && !retire.pending_bytes);
   assert(retire.backpressure == DARWIN_RETIRE_WAIT_SLICES + 2 && p.letGo.size() == DARWIN_RETIRE_CAP + 2 && p.violations == 0);
   peer = nullptr;
}

/* The byte cap: two records of 100 MiB queue, the third (300 MiB past 256) waits the whole budget stalled and takes one record
 * more; with the CP moving, two waits let all of it go, the new record included. The first record always fits. */
static void byteCap()
{
   tu_device dev;
   darwin_retire_state retire;
   Peer p;
   p.stalled = true;
   peer = &p;
   constexpr uint64_t mib = 1ull << 20, big = 100 * mib;
   assert(DARWIN_RETIRE_PENDING_BYTES == 256 * mib && DARWIN_RETIRE_CAP == 1024 && DARWIN_RETIRE_WAIT_SLICES == 8 &&
          DARWIN_RETIRE_WAIT_SLICE_NS == 250000000ull);
   for (uint64_t i = 1; i <= 2; ++i) {
      p.submit();
      push(dev, retire, i, big, false);
   }
   assert(retire.count == 2 && retire.pending_bytes == 2 * big && !p.waits);
   p.submit();
   push(dev, retire, 3, big, false);
   assert(p.waits == DARWIN_RETIRE_WAIT_SLICES && p.waited == 1 && retire.count == 3 && retire.capacity == 4);
   assert(retire.pending_bytes == 3 * big);
   p.stalled = false;
   p.submit();
   push(dev, retire, 4, big, false);
   assert(p.waits == DARWIN_RETIRE_WAIT_SLICES + 2 && !retire.count && !retire.pending_bytes);
   assert(sweep(dev, retire) == VK_SUCCESS && !retire.count && p.violations == 0 && p.letGo.size() == 4);
   darwin_retire_state first;
   Peer q;
   peer = &q;
   q.submit();
   push(dev, first, 1, 1024 * mib, false);   /* an empty queue: no cap, no wait */
   assert(first.count == 1 && !q.waits && !first.backpressure);
   peer = nullptr;
}

/* A kernel that keeps a BO for another reason (a lease), its fence completed: a free at the cap waits ONCE (never the eight
 * slices) and the ring takes one record; a fence wait that loses the device fails the push and keeps the record out. */
static void keptForAnotherReason()
{
   tu_device dev;
   darwin_retire_state retire;
   Peer p;
   p.stubborn = true;
   peer = &p;
   for (uint64_t i = 1; i <= DARWIN_RETIRE_CAP; ++i) {
      p.submit();
      p.completed = p.submitted;
      push(dev, retire, i, 4096);
   }
   assert(retire.count == DARWIN_RETIRE_CAP && !p.waits);
   p.submit();
   p.completed = p.submitted;
   push(dev, retire, DARWIN_RETIRE_CAP + 1, 4096);
   assert(p.waits == 1 && retire.backpressure == 1 && retire.count == DARWIN_RETIRE_CAP + 1);
   p.submit();
   p.completed = p.submitted;
   push(dev, retire, DARWIN_RETIRE_CAP + 2, 4096);
   assert(p.waits == 2 && retire.backpressure == 2 && retire.count == DARWIN_RETIRE_CAP + 2);
   p.lost = true;
   p.submit();
   p.completed = p.submitted;
   darwin_retired_bo record = {DARWIN_RETIRE_CAP + 3, 0x100000000ull, 4096, nullptr, 0, 0, true, false, false};
   pthread_mutex_lock(&retire.lock);
   const bool queued = darwin_retire_push(&dev, &retire, &record);
   pthread_mutex_unlock(&retire.lock);
   assert(!queued && p.waits == 3 && retire.failure == VK_ERROR_DEVICE_LOST && retire.count == DARWIN_RETIRE_CAP + 2);
   assert(p.violations == 0 && p.letGo.empty());
   /* The drain of a capacity retry: nothing after a loss, nothing without a record, one wait for what the oldest record is kept
    * behind. */
   darwin_retire_state other;
   Peer q;
   peer = &q;
   dev.darwin_retire = &retire;
   darwin_retire_drain(&dev);
   dev.darwin_retire = &other;
   darwin_retire_drain(&dev);
   assert(!q.waits);
   other.entries[0] = {7, 0x100000000ull, 4096, nullptr, 0, 5, true, false, false};
   other.entries[0].held = 9;
   other.count = 1;
   darwin_retire_drain(&dev);
   assert(q.waits == 1 && q.waited == 9 && other.backpressure == 1);
   other.failure = VK_ERROR_DEVICE_LOST;
   darwin_retire_drain(&dev);
   assert(q.waits == 1);
   peer = nullptr;
}

/* With both caps switched off (TU_DARWIN_RETIRE_CAP=0, TU_DARWIN_RETIRE_PENDING_MB=0): 5000 records queue behind a stalled CP
 * with no wait, the ring doubling as before. */
static void noCaps()
{
   assert(!darwin_retire_cap() && !darwin_retire_pending_budget());
   tu_device dev;
   darwin_retire_state retire;
   Peer p;
   p.stalled = true;
   peer = &p;
   for (uint64_t i = 1; i <= 5000; ++i) {
      p.submit();
      push(dev, retire, i, 1024 * 1024);
   }
   assert(retire.count == 5000 && retire.capacity == 8192 && !p.waits && !retire.backpressure);
   peer = nullptr;
   std::puts("PASS caps off (TU_DARWIN_RETIRE_CAP=0, TU_DARWIN_RETIRE_PENDING_MB=0): 5000 records queue, no wait, the ring doubles");
}

int main(int argc, char **argv)
{
   if (argc > 1 && !std::strcmp(argv[1], "nocaps")) {
      noCaps();
      return 0;
   }
   const bool busy = refused_purge(kIOReturnBusy);
   const bool not_ready = refused_purge(kIOReturnNotReady);
   const bool withheld = keep_discarded_entry_unavailable();
   const bool sustained = (sustainedPipelined(false), true);
   const bool reviewed = (sustainedPipelined(true), true);
   countCap();
   byteCap();
   keptForAnotherReason();
   std::printf("%s Busy purge releases the retired BO and its IOVA instead of caching it (the kernel parks only an idle window)\n",
               busy ? "PASS" : "FAIL");
   std::printf("%s NotReady purge keeps the retired BO and IOVA pending\n", not_ready ? "PASS" : "FAIL");
   std::printf("%s Busy async eviction keeps discarded contents unavailable until native free\n", withheld ? "PASS" : "FAIL");
   std::printf("%s sustained 2-job pipeline (1000 turns, two jobs always in flight, every BO an unlisted one): each BO kept while "
               "the job of its snapshot executes, let go one snapshot later in no idle gap; queue <= 2 records / 8 KiB, all 1000 let go, "
               "0 waits, 0 releases while a job of the snapshot executed\n", sustained ? "PASS" : "FAIL");
   std::printf("%s the reviewed kernel's rule under the same 1000 turns: 0 let go, the queue grew to 1000 records (the growth "
               "P1.1 names)\n", reviewed ? "PASS" : "FAIL");
   std::printf("PASS count cap %u under a stalled CP: 8 slices of 250 ms, then one record more; CP moving: 2 waits let all go\n", DARWIN_RETIRE_CAP);
   std::puts("PASS byte cap 256 MiB: 300 MiB waits the budget stalled, one record more; 2 waits let all go; the first record always fits");
   std::puts("PASS kept for another reason: one wait per free at the cap, one record more; a lost fence wait fails the push; the "
             "capacity retry's drain waits once behind the held fence");
   return !(busy && not_ready && withheld && sustained && reviewed);
}
