// SPDX-License-Identifier: MIT
// Run Turnip's actual cache and retirement functions against a deterministic native peer.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <pthread.h>

using VkResult = int;
using kern_return_t = int;
constexpr VkResult VK_SUCCESS = 0, VK_NOT_READY = 1, VK_TIMEOUT = 2;
constexpr int KERN_SUCCESS = 0, kIOReturnBusy = 2, kIOReturnNotReady = 6;
enum { NativeAdrenoPurgeableNonVolatile = 2, NativeAdrenoPurgeableVolatile, NativeAdrenoPurgeableEmpty };

#include "cache_declarations.inc"

struct tu_device {};
struct darwin_retire_state {
   pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
   darwin_cached_bo *cache = nullptr;
   unsigned cache_count = 0, cache_capacity = 0;
   uint64_t cache_bytes = 0, small_bytes = 0, cache_stamp = 0, last_alloc_ns = 0;
   bool cache_flushing = false;
   darwin_bo_cache_stats cache_stats = {};
   darwin_retired_bo entries[2] = {};
   unsigned count = 0, head = 0, capacity = 2, reaped = 0;
   VkResult failure = VK_SUCCESS;
   ~darwin_retire_state() { free(cache); pthread_mutex_destroy(&lock); }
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
static VkResult dw_wait_fence_raw(tu_device *, uint32_t, uint64_t) { return fence_result; }

static VkResult darwin_drop_cpu_lease(tu_device *, uint64_t, void **mapping, uint32_t *token)
{
   *mapping = nullptr;
   *token = 0;
   return VK_SUCCESS;
}

static VkResult darwin_release_native(tu_device *dev, uint64_t handle, uint64_t, uint64_t, void **mapping, uint32_t *token)
{
   ++release_calls;
   darwin_drop_cpu_lease(dev, handle, mapping, token);
   if (busy_releases) {
      --busy_releases;
      return VK_NOT_READY;
   }
   return VK_SUCCESS;
}

static int darwin_bo_purgeable(uint64_t, uint32_t next, uint32_t *previous)
{
   ++purge_calls;
   if (purge_result)
      return purge_result;
   *previous = state;
   state = next;
   return KERN_SUCCESS;
}

#include "cache_backend.inc"

static bool defer_busy_purge(int status)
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
   if (deferred) {
      purge_result = KERN_SUCCESS;
      assert(darwin_reap_locked(&dev, &retire) == VK_SUCCESS);
      assert(!retire.count && !release_calls && retire.cache_count == 1 && retire.cache_bytes == heap_size);
   }
   pthread_mutex_unlock(&retire.lock);
   return deferred;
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

int main()
{
   const bool busy = defer_busy_purge(kIOReturnBusy);
   const bool not_ready = defer_busy_purge(kIOReturnNotReady);
   const bool withheld = keep_discarded_entry_unavailable();
   std::printf("%s Busy purge keeps the retired BO and IOVA pending\n", busy ? "PASS" : "FAIL");
   std::printf("%s NotReady purge keeps the retired BO and IOVA pending\n", not_ready ? "PASS" : "FAIL");
   std::printf("%s Busy async eviction keeps discarded contents unavailable until native free\n", withheld ? "PASS" : "FAIL");
   return !(busy && not_ready && withheld);
}
