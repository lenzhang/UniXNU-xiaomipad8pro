// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang.
// The system memory policy's lease contract, pure half (no IOKit; host test: tests/piano_mem_host.cpp). PROTOTYPE of the
// policy's sections 2.2 (kinds, lifecycle), 2.4 (the ledger row every driver reports) and 2.6 (the shared quiet time). Of the
// kernel half, the ledger exists (k27 0139: machdep.piano_mem, the bottom of this header); the IOBufferMemoryDescriptor
// factories behind allocate/pin/unpin and setOwnership are the implementation job this header still specifies. PianoRam.h
// answers "whose page is this"; this header answers "who holds how much, in which state, and when must it be given back".
//
// XNU is the only owner of RAM. A driver leases: it states a kind, the lease moves through one lifecycle, every byte has a
// client, and the device's address space is counted apart from its pages.
#ifndef PIANO_MEM_H
#define PIANO_MEM_H

#include <stddef.h>
#include <stdint.h>
#if defined(KERNEL)
#include <libkern/libkern.h>   // snprintf in the kernel
#else
#include <stdio.h>
#endif

namespace pianomem {

constexpr uint64_t kPage = 4096;             // the kernel's page size (a 64-bit process has 16 KiB: k27 0216, hw.pagesize)
constexpr uint64_t kLeaseFloor = 64 * 1024;  // smaller buffers are a driver's own business (rule M2)
constexpr uint64_t kLateContiguousMax = 2ull << 20;   // contiguous memory above this is taken at start only (rule M9)

// What the hardware needs of the backing (rule M2). Scattered is the default; everything else carries a reason.
enum class Kind : uint8_t { Scattered, Contiguous, Low4G, FirmwareFixed };
// Whether the pages are wired for the whole lease or only between pin() and unpin() (rule M4).
enum class Hold : uint8_t { Pageable, Wired };

// The lifecycle (section 2.2). Reserved is address space only and costs nothing.
enum class State : uint8_t { Reserved, Backed, Active, Parked, Volatile, Held, Count };
constexpr const char *kStateNames[] = {"reserved-va", "backed", "active", "parked", "volatile", "held"};

// XNU's alignment rule made a refusal: an IOBufferMemoryDescriptor aligned above the page size is physically contiguous
// (IOLib.cpp, IOKernelAllocateWithPhysicalRestrict). So only a Contiguous lease may ask for more than a page.
constexpr bool alignmentOk(Kind kind, uint64_t alignment) { return alignment && !(alignment & (alignment - 1)) && (alignment <= kPage || kind == Kind::Contiguous); }

// Why a request is refused before any allocation, nullptr when it may proceed. `early` = the driver's start has not returned.
constexpr const char *refusal(Kind kind, Hold hold, uint64_t bytes, uint64_t alignment, bool early, const char *why)
{
  if (!bytes || bytes % kPage) return "not whole pages";
  if (!alignmentOk(kind, alignment)) return "an alignment above the page size makes the buffer contiguous: lease it as Contiguous or drop the alignment";
  if (kind == Kind::Contiguous) {
    if (!why || !*why) return "a contiguous lease needs its hardware reason";
    if (hold == Hold::Pageable) return "contiguous memory cannot be pageable";
    if (bytes > kLateContiguousMax && !early) return "contiguous memory above 2 MiB is taken at start only";
  }
  if (kind == Kind::FirmwareFixed && hold == Hold::Pageable) return "a firmware range is not pageable memory";
  if (kind == Kind::Low4G && hold == Hold::Pageable) return "DSP-addressable memory is wired while the DSP may use it";
  return nullptr;
}

// The quiet time before an idle holder parks, by pressure level (XNU's vm_pressure_level_t values; PianoRam.h
// PIANO_VM_PRESSURE_*): 10 s normal, 1 s warning, 0 from urgent on or on a wired shortage. A cache uses decayMicros.
constexpr uint64_t quietMicros(uint32_t level, bool shortage) { return shortage || level >= 2 ? 0 : level == 1 ? 1000000ull : 10000000ull; }
constexpr uint64_t decayMicros(uint32_t level, bool shortage) { return shortage || level >= 1 ? 0 : 5000000ull; }

// Which transitions exist (section 2.2). Held is entered from any backed state by a fault and left only by release.
constexpr bool transitionOk(State from, State to)
{
  switch (from) {
    case State::Reserved: return to == State::Backed || to == State::Active;
    case State::Backed:   return to == State::Active || to == State::Parked || to == State::Reserved || to == State::Held;
    case State::Active:   return to == State::Parked || to == State::Backed || to == State::Reserved || to == State::Held;
    case State::Parked:   return to == State::Active || to == State::Volatile || to == State::Reserved || to == State::Held;
    case State::Volatile: return to == State::Active || to == State::Parked || to == State::Reserved;   // Reserved: XNU took the pages (Empty)
    case State::Held:     return to == State::Reserved;
    default:              return false;
  }
}

// One driver's row of the ledger (section 2.4). Plain counters: the kernel half updates them with atomics.
struct Row {
  const char *client = "";
  uint64_t bytes[size_t(State::Count)] = {};
  uint64_t tables = 0, contiguous = 0, peakActive = 0, refusedIova = 0, refusedMemory = 0, reclaimed = 0;
  uint32_t topPid = 0;
  uint64_t topBytes = 0;

  // A lease of `n` bytes moves between states. False (and no change) for a transition the lifecycle does not have or an
  // underflow: an accounting bug the driver must not hide.
  bool move(State from, State to, uint64_t n)
  {
    if (from == to || !transitionOk(from, to) || bytes[size_t(from)] < n) return false;
    bytes[size_t(from)] -= n;
    bytes[size_t(to)] += n;
    if (bytes[size_t(State::Active)] > peakActive) peakActive = bytes[size_t(State::Active)];
    return true;
  }
  void reserve(uint64_t n) { bytes[size_t(State::Reserved)] += n; }
  bool unreserve(uint64_t n) { if (bytes[size_t(State::Reserved)] < n) return false; bytes[size_t(State::Reserved)] -= n; return true; }
  // Pages the pool gets back when this driver is asked: what a pressure pass may still take.
  uint64_t reclaimable() const { return bytes[size_t(State::Backed)] + bytes[size_t(State::Parked)] + bytes[size_t(State::Volatile)]; }
  // Pool memory the driver occupies now (address space and firmware ranges are not memory).
  uint64_t resident() const { return reclaimable() + bytes[size_t(State::Active)] + bytes[size_t(State::Held)] + tables; }

  // The row as machdep.piano_mem prints it: the same columns for every driver.
  int line(char *out, size_t size) const
  {
    return snprintf(out, size, "client=%s reserved-va=%llu backed=%llu active=%llu parked=%llu volatile=%llu held=%llu tables=%llu "
                    "contiguous=%llu peak-active=%llu refused-iova=%llu refused-memory=%llu reclaimed=%llu top=%u:%llu",
                    client, (unsigned long long)bytes[0], (unsigned long long)bytes[1], (unsigned long long)bytes[2],
                    (unsigned long long)bytes[3], (unsigned long long)bytes[4], (unsigned long long)bytes[5],
                    (unsigned long long)tables, (unsigned long long)contiguous, (unsigned long long)peakActive,
                    (unsigned long long)refusedIova, (unsigned long long)refusedMemory, (unsigned long long)reclaimed, topPid,
                    (unsigned long long)topBytes);
  }
};

// The tablet gate of section 2.8 for an idle desktop: nothing active or held in an on-demand driver, contiguous at its floor.
constexpr bool idleOk(const Row &r, uint64_t contiguousFloor) { return !r.bytes[size_t(State::Active)] && !r.bytes[size_t(State::Held)] && r.contiguous <= contiguousFloor; }

}  // namespace pianomem

// =======================================================================================================================
// The kernel half (k27 0139): the row as the kernel prints it. machdep.piano_mem lists every row a driver registers, the same
// columns for all (osfmk/arm64/piano_vm_kpi.h, struct piano_mem_row; the layout and the text must agree, which
// tests/vm_pressure_host.cpp proves against the kernel's own header). The driver owns the row: it registers it once at start,
// fills it from its counters with plain 64-bit stores (the kernel copies the row whole; no decision reads one), and unregisters
// it before the memory goes. A kext compiles this half (KERNEL); a host test with PIANO_MEM_KERNEL_HALF over a kern_return_t
// stub. The lease factories, pin/unpin and setOwnership of the pure half above are still to be built.
// =======================================================================================================================
#if (defined(KERNEL) || defined(PIANO_MEM_KERNEL_HALF)) && defined(__cplusplus)
#if defined(KERNEL)
#include <libkern/libkern.h>
#include <mach/kern_return.h>
/* As PianoRam.h makes the pressure KPI's declarations for a kext (compiled against the k27 tree's headers, which predate the series). */
extern "C" {
// KERN_NO_SPACE when 16 rows are registered, KERN_ALREADY_IN_SET for a row again, KERN_INVALID_ARGUMENT for no row or no client.
kern_return_t piano_mem_ledger_register(pianomem::Row *row);
kern_return_t piano_mem_ledger_unregister(pianomem::Row *row);
}
#endif
namespace pianomem {
static_assert(sizeof(Row) == 120 && offsetof(Row, bytes) == 8 && offsetof(Row, tables) == 56 && offsetof(Row, reclaimed) == 96 &&
              offsetof(Row, topPid) == 104 && offsetof(Row, topBytes) == 112, "the row is the kernel's struct piano_mem_row");
static_assert(size_t(State::Count) == 6, "the kernel's PIANO_MEM_STATES");
}  // namespace pianomem
#endif

#endif
