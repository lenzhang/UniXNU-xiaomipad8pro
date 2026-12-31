// SPDX-License-Identifier: BSD-2-Clause-Patent
// What ../PianoDevauth.cpp uses of the kernel, for devauth_service_host.cpp: threads and locks are pthreads, a contiguous buffer has a
// made-up physical address the test can look up, and time passes kHostSpeed times faster.
#ifndef DEVAUTH_KERNEL_H
#define DEVAUTH_KERNEL_H
#include <pthread.h>
#include <atomic>
#include <cassert>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <strings.h>
#include <unistd.h>

constexpr unsigned kHostSpeed = 20;
void hostLog(const char *line);
void hostToPoc(const void *start, size_t length);
extern std::atomic<unsigned> hostSleptMs, hostAllocations, hostFailAllocation, hostFailData;   // hostFailData: IOMallocData calls still to fail; hostFailAllocation: the 1-based contiguous allocation that fails
extern std::atomic<long> hostHeap;                                  // bytes of IOMalloc not given back

__attribute__((format(printf, 1, 2))) inline void IOLog(const char *fmt, ...)
{
  char line[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  hostLog(line);
}
inline void IOSleep(unsigned ms) { hostSleptMs += ms; usleep(ms * 1000 / kHostSpeed); }
inline void IODelay(unsigned) {}
inline uint64_t hostTime()
{
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t(t.tv_sec) * 1000000000 + uint64_t(t.tv_nsec)) * kHostSpeed;
}
#define mach_absolute_time hostTime
inline void hostNanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
#define absolutetime_to_nanoseconds hostNanoseconds

inline void *hostAlloc(size_t n) { hostHeap += long(n); void *p = malloc(n); if (p) memset(p, 0xa5, n); return p; }   // as the kernel: not cleared
inline void hostFree(void *p, size_t n) { hostHeap -= long(n); free(p); }
#define IOMallocType(T) static_cast<T *>(hostAlloc(sizeof(T)))
#define IOFreeType(p, T) hostFree(p, sizeof(T))
extern std::atomic<size_t> hostFailSize;   // the next IOMallocData of this size fails
inline void *hostAllocData(size_t n)
{
  if (hostFailData) { --hostFailData; return nullptr; }
  if (hostFailSize == n) { hostFailSize = 0; return nullptr; }
  return hostAlloc(n);
}
#define IOMallocData hostAllocData
#define IOFreeData hostFree

struct IOLock { pthread_mutex_t mutex; pthread_cond_t event; };
inline IOLock *IOLockAlloc()
{
  auto *l = static_cast<IOLock *>(malloc(sizeof(IOLock)));
  pthread_mutexattr_t a;
  pthread_mutexattr_init(&a);
  pthread_mutexattr_settype(&a, PTHREAD_MUTEX_ERRORCHECK);   // a second lock by the same thread is caught
  pthread_mutex_init(&l->mutex, &a);
  pthread_cond_init(&l->event, nullptr);
  return l;
}
inline void IOLockFree(IOLock *l) { free(l); }
inline void IOLockLock(IOLock *l) { if (pthread_mutex_lock(&l->mutex)) abort(); }
inline void IOLockUnlock(IOLock *l) { if (pthread_mutex_unlock(&l->mutex)) abort(); }
#define THREAD_UNINT 0
inline int IOLockSleep(IOLock *l, void *, int) { return pthread_cond_wait(&l->event, &l->mutex); }
inline void IOLockWakeup(IOLock *l, void *, bool) { pthread_cond_broadcast(&l->event); }

using HostThread = pthread_t;
#define thread_t HostThread
#define THREAD_NULL HostThread{}
#define wait_result_t int
#define KERN_SUCCESS 0
struct HostThreadStart { void (*entry)(void *, int); void *context; };
inline void *hostThreadMain(void *p)
{
  const HostThreadStart s = *static_cast<HostThreadStart *>(p);
  delete static_cast<HostThreadStart *>(p);
  s.entry(s.context, 0);
  return nullptr;
}
inline int hostThreadStart(void (*entry)(void *, int), void *context, pthread_t *thread)
{
  return pthread_create(thread, nullptr, hostThreadMain, new HostThreadStart{entry, context});
}
#define kernel_thread_start hostThreadStart
#define thread_deallocate pthread_detach
#define current_thread pthread_self
inline void hostThreadName(pthread_t, const char *) {}
#define thread_set_thread_name hostThreadName

using IOByteCount = uint64_t;
using IOOptionBits = uint32_t;
#define kernel_task nullptr
enum { kIOReturnSuccess = 0, kIODirectionInOut = 3, kIOMemoryPhysicallyContiguous = 0x10, kIOMemoryMapperNone = 0x800 };
class IOBufferMemoryDescriptor {
public:
  static constexpr unsigned kMost = 16;
  static inline IOBufferMemoryDescriptor *all[kMost];
  uint64_t pa = 0;
  size_t bytes = 0;
  void *va = nullptr;
  int prepared = 0;
  static IOBufferMemoryDescriptor *inTaskWithPhysicalMask(void *, IOOptionBits options, size_t bytes, uint64_t mask)
  {
    assert((options & kIOMemoryPhysicallyContiguous) && bytes && !(bytes & 4095));
    if (++hostAllocations >= hostFailAllocation && hostFailAllocation) return nullptr;
    for (unsigned i = 0; i < kMost; ++i) {
      if (all[i]) continue;
      auto *m = new IOBufferMemoryDescriptor;
      m->pa = 0x90000000ull + i * 0x1000000ull;
      assert(!(m->pa & ~mask));
      m->bytes = bytes;
      m->va = aligned_alloc(4096, bytes);
      return all[i] = m;
    }
    return nullptr;
  }
  int prepare() { ++prepared; return kIOReturnSuccess; }
  void complete() { --prepared; }
  void release()
  {
    assert(!prepared);
    for (auto &m : all) if (m == this) m = nullptr;
    free(va);
    delete this;
  }
  uint64_t getPhysicalSegment(uint64_t offset, IOByteCount *length, uint32_t) { *length = bytes - offset; return pa + offset; }
  void *getBytesNoCopy() { return va; }
  static uint8_t *at(uint64_t pa, uint64_t bytes)   // the memory at a physical address, as the secure world finds it
  {
    for (auto *m : all) if (m && pa >= m->pa && pa + bytes <= m->pa + m->bytes) return static_cast<uint8_t *>(m->va) + (pa - m->pa);
    return nullptr;
  }
};
#endif
