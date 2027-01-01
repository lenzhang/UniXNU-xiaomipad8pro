// SPDX-License-Identifier: BSD-2-Clause-Patent
// What PianoCpuIcc.cpp takes from the kernel, for cpu_icc_host.cpp: a clock and thread calls that the test moves, memory that is the
// command DB's and the RSC's.
#pragma once
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

namespace host {
inline uint64_t now = 1000000, spinning, sleeping;       // ns; the locks held
inline unsigned allocations, failAt;                     // the failAt-th allocation fails (0: none)
inline bool refused() { return ++allocations == failAt; }
inline int live;                                         // what start() still holds
void *window(uint64_t base, uint32_t bytes);             // cpu_icc_host.cpp
}

// ---- boot arguments and the log
using boolean_t = int;
namespace host {
inline uint32_t ddrSkip, ddrMax;                         // piano-ddr-skip and piano-ddr-max, 0: not on the line
inline std::string log;
}
extern "C" inline boolean_t PE_parse_boot_argn(const char *name, void *value, int size)
{
  assert(size == 4);
  const uint32_t given = !std::strcmp(name, "piano-ddr-skip") ? host::ddrSkip : !std::strcmp(name, "piano-ddr-max") ? host::ddrMax : 0;
  if (given) std::memcpy(value, &given, 4);
  return given != 0;
}
template <class... A> [[gnu::noinline]] void IOLog(const char *format, A... a)
{
  char line[256];
  std::snprintf(line, sizeof line, format, a...);
  host::log += line;
}

// ---- memory
constexpr unsigned kIOMapAnywhere = 1, kIOMapInhibitCache = 2;
struct IOMemoryMap {
  void *at;
  uintptr_t getVirtualAddress() const { return reinterpret_cast<uintptr_t>(at); }
  void release() { --host::live; delete this; }
};
struct IODeviceMemory {
  uint64_t base;
  uint32_t bytes;
  static IODeviceMemory *withRange(uint64_t base, uint32_t bytes) { return new IODeviceMemory{base, bytes}; }
  IOMemoryMap *map(unsigned)
  {
    if (host::refused()) return nullptr;
    ++host::live;
    return new IOMemoryMap{host::window(base, bytes)};
  }
  void release() { delete this; }
};
inline void *IOMallocData(size_t n) { return std::malloc(n); }
inline void IOFreeData(void *p, size_t) { std::free(p); }
inline void IODelay(unsigned us) { host::now += us * 1000ull; }
inline void IOSleep(unsigned ms) { assert(!host::spinning); host::now += ms * 1000000ull; }

// ---- locks
struct IOLock { bool held = false; };
struct IOSimpleLock { bool held = false; };
using IOInterruptState = unsigned;
inline IOLock *IOLockAlloc() { return host::refused() ? nullptr : (++host::live, new IOLock); }
inline void IOLockFree(IOLock *l) { --host::live; delete l; }
inline void IOLockLock(IOLock *l) { assert(!host::spinning && !l->held); l->held = true; }
inline void IOLockUnlock(IOLock *l) { assert(l->held); l->held = false; }
inline IOSimpleLock *IOSimpleLockAlloc() { return host::refused() ? nullptr : (++host::live, new IOSimpleLock); }
inline void IOSimpleLockFree(IOSimpleLock *l) { --host::live; delete l; }
inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l)
{
  assert(!l->held);
  l->held = true;
  ++host::spinning;
  return 7;
}
inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState state)
{
  assert(l->held && state == 7);
  l->held = false;
  --host::spinning;
}

// ---- time and thread calls
constexpr uint32_t kMillisecondScale = 1000000;
inline uint64_t mach_absolute_time() { return host::now; }
inline void clock_interval_to_absolutetime_interval(uint32_t n, uint32_t scale, uint64_t *t) { *t = uint64_t(n) * scale; }
using thread_call_param_t = void *;
struct thread_call { void (*function)(void *, void *); uint64_t at = UINT64_MAX; };
using thread_call_t = thread_call *;
constexpr int THREAD_CALL_PRIORITY_HIGH = 0, THREAD_CALL_OPTIONS_ONCE = 1;
inline thread_call_t hostCalls[2];
inline thread_call_t thread_call_allocate_with_options(void (*f)(void *, void *), void *, int, int)
{
  if (host::refused()) return nullptr;
  ++host::live;
  auto *c = new thread_call{f};
  (hostCalls[0] ? hostCalls[1] : hostCalls[0]) = c;
  return c;
}
inline bool thread_call_free(thread_call_t c)
{
  for (auto &h : hostCalls) if (h == c) h = nullptr;
  --host::live;
  delete c;
  return true;
}
inline bool thread_call_enter(thread_call_t c) { assert(!host::spinning); c->at = host::now; return false; }
inline bool thread_call_enter_delayed(thread_call_t c, uint64_t at) { c->at = at; return false; }   // under the votes' lock, as the kernel allows
inline bool thread_call_cancel(thread_call_t c) { c->at = UINT64_MAX; return true; }
