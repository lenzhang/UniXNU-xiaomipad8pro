// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang.
// The driver's physical-address domain (DESIGN-unified-memory.md §1.4, IMPL-WP3.md). The memory XNU manages is probed at every boot
// (DarwinBoot 0006, k27 0130-0138): region1 is one window with the firmware's holes excluded, the free DRAM below it (region0) is
// adopted page by page, and a unit never seen before brings another size. So no driver compares an address with a window constant
// any more; it asks the kernel. This header is the one place that asks.
//
// The kernel side is the KPI of k27 0136 (osfmk/arm64/piano_vm_kpi.h; the names and values must agree):
//   piano_ram_page_managed(ppnum_t)   the page is memory the VM manages: inside the probed window and not an excluded range, or
//                                      an adopted page of the DRAM outside the window. Firmware memory, carve-outs, a run the loader
//                                      listed and the probe refused, and the address-space gap answer false.
//   piano_vm_pressure_register_class/unregister(fn, ref, cls)   the VM's pressure calls (at most 16 handlers; PIANO_VM_PRESSURE_*
//                                      below): one pass calls the classes in the order CACHE, BACKGROUND, FOREGROUND,
//                                      RENDER_SERVER, and inside a class the order of registration. register(fn, ref) is the ABI
//                                      of before the classes and means FOREGROUND.
// plus what 0134 added for the kernel's own users:
//   isphysmem(pa)        the PA has a kernel linear (aperture) mapping: the window's pages and the adopted ones, never device memory.
//                        This is what makes phystokv() and ml_phys_* safe; `managed` alone does not (an adopted page is managed and is
//                        mapped, but a managed page's aperture mapping is a different question from its ownership).
//   is_dram_addr(pa)     the PA is inside a DDR bank the loader probed (gDramBase/gDramSize, darwinboot-dram-banks).
//   gDramBase, gDramSize  the probed DRAM (gDramSize is the SUM of the banks, not a span): with vm_last_phys and vm_outside_last_phys
//                        (k27 0131, the ends of the memory the VM manages) they give the top an SMMU output-size gate must reach.
// and what 0139 added for the memory policy's ledger and synchronous reclaim (POLICY-system-memory.md 2.4, 2.6):
//   piano_vm_pressure_register_bytes(fn, ref, cls)   a handler that returns the bytes it released; the two register functions
//                                      above keep their ABI and their handler (void: it counts 0).
//   piano_vm_pressure_reclaim(below_class, want)     a driver whose allocation failed runs the classes below its own on its own
//                                      thread and retries once; it replaces a call into another driver (PianoVideo used to ask
//                                      PianoA830 through "piano-gpu-reclaim-memory").
//   piano_mem_ledger_register(row)        the driver's row of machdep.piano_mem (PianoMem.h), filled from its counters.
// and 0174:
//   piano_memory_wimg_generation(memory)  a value that changes when the VM changes the cache attribute of a page of prepared memory.
//
// Three questions, three answers:
//   managed      may this page be given to hardware (scanout, a DMA arena, an SMMU leaf)?   pageManaged()
//   fw-reserved  may this fixed range be mapped as a device carve-out (the cdsp slice, the splash)?  no page of it managed, and it
//                lies in the firmware's own list below (a name for the refusal)                       firmwareReserved()
//   probed top   does the SMMU's output size reach every managed page?                               PaGate: max(gDramBase + gDramSize, vm_last_phys, vm_outside_last_phys)
//   held name    what is this page of the DRAM below 4 GiB the VM does not manage?                      heldName(): a firmware
//                row's name, or `unnamed`; a region1 hole from the probed plan's own excluded list         unmanagedName()
//
// The pure half (no IOKit; host tests: tests/piano_ram_host.cpp) is parameterised by the predicate, so a host test models any
// unit: pages at 0x9ee00000 (region0, adopted), 0x880000000 (region1 below the old 0x8c0000000 window) and 0xdff000000 (the 24 GB
// top) are managed, a firmware carve-out is not. The kernel half (KERNEL) binds the predicate to the KPI; a driver's host test
// compiles the same half with PIANO_RAM_KERNEL_HALF over doubles of the kernel's four answers.
#ifndef PIANO_RAM_H
#define PIANO_RAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The levels and the reasons of a pressure call (the values of XNU's vm_pressure_level_t; the reasons are ours). */
#define PIANO_VM_PRESSURE_NORMAL    0u
#define PIANO_VM_PRESSURE_WARNING   1u
#define PIANO_VM_PRESSURE_URGENT    2u
#define PIANO_VM_PRESSURE_CRITICAL  3u
#define PIANO_VM_PRESSURE_LEVEL_CHANGE   0x1u   /* the level changed since the last call */
#define PIANO_VM_PRESSURE_WIRED_SHORTAGE 0x2u   /* a thread wiring memory is waiting for pages */
#define PIANO_VM_PRESSURE_SYNCHRONOUS   0x4u   /* k27 0139: this pass is a driver's piano_vm_pressure_reclaim, on its own thread */

/* The arbitration classes of a pressure handler (ADDENDUM-arbitration.md 2): when several clients want pages at once, one pass
 * calls every handler of the cache class, then the background class, then the foreground class, then the render-server class;
 * inside a class, the order of registration. Who belongs where:
 *   CACHE         what a client may lose without noticing: a video session's decayed arena backing (PianoVideo), the GPU's
 *                 Volatile BOs (PianoA830).
 *   BACKGROUND    what a background client holds while it waits: hidden GPU connections' parked-eligible BOs (PianoA830), the
 *                 camera's idle frame backing (PianoCamera); the wallpaper decode parks on its still by itself.
 *   FOREGROUND    a live client's own caches only: nothing a working client is using. The class register(fn, ref) means.
 *   RENDER_SERVER WindowServer's GPU connection, after every other handler whatever its activity (PianoA830).
 * A handler runs with no VM lock held and no lock of the kernel's table: on the kernel's pressure thread, or on the thread of a driver
 * that asked for a synchronous pass (piano_vm_pressure_reclaim). It takes its own locks by try-lock only, never waits for a lock a
 * thread wiring memory may hold (or one the driver whose thread runs the pass may hold), and never frees backing its hardware is
 * writing. */
#define PIANO_VM_PRESSURE_CLASS_CACHE         0u
#define PIANO_VM_PRESSURE_CLASS_BACKGROUND    1u
#define PIANO_VM_PRESSURE_CLASS_FOREGROUND    2u
#define PIANO_VM_PRESSURE_CLASS_RENDER_SERVER 3u
#define PIANO_VM_PRESSURE_CLASS_COUNT         4u   /* the first value that is no class */

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
namespace pianoram {

constexpr uint64_t kPage = 4096;

/* A physical range [base, base + bytes). */
struct Range {
  uint64_t base, bytes;
  uint64_t end() const { return base + bytes; }
};

/* Whole 4 KiB pages, no wrap. */
inline bool pageAligned(uint64_t pa) { return !(pa & (kPage - 1)); }
inline bool rangeOk(uint64_t pa, uint64_t bytes) { return bytes && pageAligned(pa) && pageAligned(bytes) && bytes <= UINT64_MAX - pa; }
inline bool overlaps(uint64_t a, uint64_t ae, uint64_t b, uint64_t be) { return a < be && b < ae; }

/* The page number of a page-aligned PA. */
inline uint64_t pageOf(uint64_t pa) { return pa >> 12; }

/* =====================================================================================================================
 * The firmware's own memory, by name. Every row is a reserved-memory region or a firmware hole of the measured running DT
 * (docs/hyp-evidence/memory-map-running-dt.txt, 2026-11-10) that a driver names in a refusal, a boot line or a deliberate mapping.
 * None of these pages is managed on a unit whose loader refuses the PIL adoption: the loader excludes them from the window or never
 * adopts them, so pageManaged() is false on every row by construction (tests/piano_ram_host.cpp pins the model to it). One row is
 * conditional, "mpss (disabled)": the modem is disabled on this unit, so DarwinBoot 0006 hands its load area (with the rest of the
 * modem span and the pil-tail, 88064 pages in all) to the VM when the mpss node says status = "disabled", the ADSP reads stopped and
 * the inherited-DMA list is known; on every other boot it stays the firmware's. Either way it has ONE owner: a page the VM manages
 * is refused as a carve-out (firmwareReserved / rangeUnmanaged below), and a page a driver maps as one is not the VM's. The table is for the driver that maps a carve-out on
 * purpose and must say what it touched, and for the cross-check a refusal prints. It is NOT the source of truth and must not grow
 * into one: a new unit's map is the probe's business (DarwinBoot 0006), not a row here.
 *   Region0 only. Every row lies below 4 GiB, the bank that is the same on every unit. Region1's holes are NOT rows: they
 *   are per-unit (pad2's are 13.02 + 2 + 203 MiB where pad1's are 9.02 + 2 + 139 MiB), the probed plan's excluded list
 *   is their source (/chosen/darwinboot-memory-excluded, DarwinBoot 0006; the kernel keeps it as its excluded ranges,
 *   k27 0130), and a page of one is named from that list (unmanagedName below), never from a constant of another unit.
 *   kind: 1 a subsystem load area the PAS/TZ image loader fixes (video, camera, cvp, adsp; never started or stopped by us),
 *         2 the DSP's own carve-out (PianoDspMemory.h splits it),
 *         3 firmware that must survive a reset (ramoops, the boot log, the panel's calibration),
 *         4 the boot framebuffer ABL scans out until our first flip (NativeGopDisplay, PianoDpu),
 *         5 anything else the hypervisor, TZ, AOP or another VM owns.
 * ===================================================================================================================== */
struct FirmwareRange {
  uint64_t base, end;
  uint8_t kind;
  const char *name;
};
enum FirmwareKind : uint8_t { FwLoader = 1, FwDsp = 2, FwPersist = 3, FwSplash = 4, FwOther = 5 };

inline constexpr FirmwareRange kFirmwareRanges[] = {
    // ---- region0, the 2 GiB bank at 0x80000000 (SoC/board firmware: the same on every SKU; the table ends with it) ----
    {0x80000000ull, 0x81200000ull, FwOther, "gunyah-hyp"},
    {0x81200000ull, 0x81400000ull, FwOther, "cpucp"},
    {0x81400000ull, 0x81960000ull, FwOther, "a firmware hole"},
    {0x81a00000ull, 0x81a40000ull, FwOther, "xbl-dtlog"},
    {0x81c00000ull, 0x81c60000ull, FwOther, "aop-image"},
    {0x81c60000ull, 0x81c80000ull, FwOther, "aop-cmd-db"},
    {0x81c80000ull, 0x81cf4000ull, FwOther, "aop-tme-uefi-merged"},
    {0x81cf4000ull, 0x81cf5000ull, FwOther, "display-dump (2 KiB; the page it shares with RAM is held, as the loader rounds it)"},
    {0x81d00000ull, 0x81f00000ull, FwOther, "smem"},
    {0x81f00000ull, 0x82000000ull, FwOther, "pdp-ns-shared"},
    {0x82000000ull, 0x82380000ull, FwOther, "cpucp-scandump"},
    {0x82380000ull, 0x823a0000ull, FwOther, "adsp-mhi"},
    {0x823a0000ull, 0x823e0000ull, FwOther, "soccp-sdi"},
    {0x823e0000ull, 0x82460000ull, FwOther, "pmic-minii-dump"},
    {0x824a0000ull, 0x825a0000ull, FwOther, "pvmfw"},
    {0x825a0000ull, 0x82600000ull, FwOther, "a firmware hole"},
    {0x82600000ull, 0x82700000ull, FwOther, "global-sync"},
    {0x82700000ull, 0x82800000ull, FwOther, "tz-stat"},
    {0x82800000ull, 0x84800000ull, FwOther, "qdss"},
    {0x84a00000ull, 0x89300000ull, FwOther, "dsm-partition-1"},
    {0x89300000ull, 0x89d80000ull, FwOther, "dsm-partition-2"},
    {0x8ba00000ull, 0x9b000000ull, FwOther, "mpss (disabled; the VM's when the loader's PIL gates pass)"},
    {0x9b000000ull, 0x9b080000ull, FwOther, "q6-mpss-dtb"},
    {0x9b080000ull, 0x9b090000ull, FwOther, "ipa-fw"},
    {0x9b090000ull, 0x9b09a000ull, FwOther, "ipa-gsi"},
    {0x9b09a000ull, 0x9b09c000ull, FwOther, "gpu-micro-code (the GPU's ZAP)"},
    {0x9b09c000ull, 0x9b0a0000ull, FwOther, "reserved@9b09c000"},
    {0x9b0a0000ull, 0x9b280000ull, FwOther, "spss"},
    {0x9b280000ull, 0x9b2c0000ull, FwOther, "spu-tz-shared"},
    {0x9b2c0000ull, 0x9b300000ull, FwOther, "spu-modem-shared"},
    {0x9b300000ull, 0x9bb00000ull, FwLoader, "camera"},
    {0x9bb00000ull, 0x9c300000ull, FwLoader, "camera-2"},
    {0x9c300000ull, 0x9cb00000ull, FwLoader, "video (PianoVideo's firmware)"},
    {0x9cb00000ull, 0x9d200000ull, FwLoader, "cvp (the native console mailbox)"},
    {0x9d200000ull, 0x9eb00000ull, FwDsp, "cdsp (reserved for its PAS loader at remoteproc@32300000)"},
    {0x9eb00000ull, 0x9eb80000ull, FwOther, "q6-cdsp-dtb"},
    {0x9eb80000ull, 0x9ec00000ull, FwOther, "reserved@9eb80000"},
    {0x9ec00000ull, 0x9ed80000ull, FwOther, "soccp"},
    {0x9ed80000ull, 0x9ee00000ull, FwOther, "q6-adsp-dtb"},
    {0xa3500000ull, 0xa3900000ull, FwPersist, "ramoops"},
    {0xb8000000ull, 0xb8200000ull, FwOther, "xbl-ramdump"},
    {0xb8200000ull, 0xbd980000ull, FwLoader, "adspslpi (the ADSP's image)"},
    {0xd4e23000ull, 0xd5100000ull, FwOther, "hwfence-shbuf"},
    {0xd8000000ull, 0xd8600000ull, FwOther, "tz-merged"},
    {0xd8600000ull, 0xe3720000ull, FwOther, "a firmware hole"},
    {0xf3800000ull, 0xf8800000ull, FwOther, "trust-ui-vm"},
    {0xf8800000ull, 0xfc000000ull, FwOther, "oem-vm"},
    {0xfc000000ull, 0xfc400000ull, FwOther, "vm-shared"},
    {0xfc800000ull, 0xff300000ull, FwSplash, "splash_region (the boot framebuffer)"},
    {0xff800000ull, 0x100000000ull, FwOther, "llcc-lpi"},
};
constexpr unsigned kFirmwareRangeCount = sizeof kFirmwareRanges / sizeof kFirmwareRanges[0];

/* The firmware range pa lies in, nullptr when none does. */
inline const FirmwareRange *firmwareRange(uint64_t pa)
{
  for (const FirmwareRange &r : kFirmwareRanges)
    if (pa >= r.base && pa < r.end) return &r;
  return nullptr;
}

/* The first firmware range [pa, pa + bytes) touches, for diagnostics. */
inline const FirmwareRange *firmwareRangeOf(uint64_t pa, uint64_t bytes)
{
  if (!bytes || bytes > UINT64_MAX - pa) return nullptr;
  for (const FirmwareRange &r : kFirmwareRanges)
    if (overlaps(pa, pa + bytes, r.base, r.end)) return &r;
  return nullptr;
}

/* =====================================================================================================================
 * A held run of the probed plan, named. DarwinBoot 0006 publishes in /chosen/darwinboot-memory-held the DRAM below 4 GiB the
 * VM does not manage (the low bank less the adopted outside runs), run by run, each with the EFI type the final map showed
 * over it (MemoryPlan.h MemoryPlanHeld; k27 0143 prints the lines). "Each kept reservation needs a written hardware reason"
 * (owner decision 12-08) is checked here, run by run: the rows above are the written reasons, and a run no row holds is
 * said to be `unnamed` - never a guess, never the name of a neighbour. The list carries no name itself: a name is this
 * table's or nothing.
 * ===================================================================================================================== */
struct HeldParts {
  uint64_t inRows;                /* bytes of the run that lie in firmware rows */
  uint64_t unnamed;               /* bytes of the run no row names */
  unsigned rows;                  /* the rows the run touches */
  const FirmwareRange *row;       /* the one row that holds the whole run, nullptr when there is none */
};

/* What the table says over the whole-page range [base, base + bytes): an empty or wrapping range is all unnamed. */
inline HeldParts heldParts(uint64_t base, uint64_t bytes)
{
  HeldParts p{0, 0, 0, nullptr};
  if (!bytes || bytes > UINT64_MAX - base) return p;
  for (const FirmwareRange &r : kFirmwareRanges) {
    if (r.end <= base) continue;
    if (r.base >= base + bytes) break;
    const uint64_t low = base > r.base ? base : r.base, high = base + bytes < r.end ? base + bytes : r.end;
    p.inRows += high - low;
    ++p.rows;
  }
  p.unnamed = bytes - p.inRows;
  const FirmwareRange *whole = firmwareRange(base);
  if (whole && bytes <= whole->end - base) p.row = whole;
  return p;
}

/* What a held run prints with: its one row's name; `firmware rows` where rows cover it whole but more than one;
 * `partly unnamed` where rows cover part of it; `unnamed` where no row holds a byte of it. */
inline const char *heldName(uint64_t base, uint64_t bytes)
{
  const HeldParts p = heldParts(base, bytes);
  if (p.row) return p.row->name;
  if (!p.inRows) return "unnamed";
  return p.unnamed ? "partly unnamed" : "firmware rows";
}

/* One record of /chosen/darwinboot-memory-held: 17 bytes (a u64 base, a u64 size and the EFI type byte), little-endian, as
 * DarwinBoot's MemoryPlanEncodeHeld writes it and k27 0143 reads it. 32 records; the unused ones are zero. */
struct HeldRun {
  uint64_t base, bytes;
  uint8_t type;
};
constexpr unsigned kHeldRecord = 17, kHeldSlots = 32, kHeldBytes = kHeldRecord * kHeldSlots;
enum HeldType : uint8_t { HeldNone = 0xff, HeldMixed = 0xfe, HeldRuntime = 0x80 };

/* Record `index` of the property (its bytes and their count as the device tree carries them): false when there is no such
 * record - a malformed property, a zeroed record past the list, or the one record (base 0) that says the list did not fit.
 * The type byte is the final EFI map's own answer: a memory type, | HeldRuntime when every descriptor over the run is
 * EFI_RUNTIME, HeldMixed where the map says more than one thing or describes the run only partly, HeldNone where it has
 * no descriptor over it. */
inline bool heldAt(const void *property, size_t bytes, unsigned index, HeldRun &out)
{
  if (!property || index >= kHeldSlots || bytes != kHeldBytes) return false;
  const uint8_t *record = static_cast<const uint8_t *>(property) + kHeldRecord * index;
  HeldRun run{};
  __builtin_memcpy(&run.base, record, sizeof run.base);
  __builtin_memcpy(&run.bytes, record + sizeof run.base, sizeof run.bytes);
  run.type = record[kHeldRecord - 1];
  if (!run.base || !run.bytes || run.base + run.bytes < run.base) return false;
  out = run;
  return true;
}

/* What an unmanaged page of the DRAM prints with. `excluded` answers whether the probed plan's own excluded list holds the
 * page (a region1 hole: per-unit, the list is the source); a page of a held run takes its row's name or `unnamed`. */
template <class Excluded>
inline const char *unmanagedName(uint64_t pa, Excluded excluded)
{
  return excluded(pa) ? "region1 hole (the probed plan's excluded list)" : heldName(pa, kPage);
}

/* =====================================================================================================================
 * The predicate as the pure half takes it: anything callable as bool(uint64_t page). The host tests model a unit with it; the
 * kernel half binds it to piano_ram_page_managed.
 * ===================================================================================================================== */
template <class Managed>
inline bool pageManaged(uint64_t pa, Managed managed)
{
  return pageAligned(pa) && managed(pageOf(pa));
}

/* Every page of [pa, pa + bytes) is managed (a whole-page range). False for an empty, unaligned or wrapping range. */
template <class Managed>
inline bool rangeManaged(uint64_t pa, uint64_t bytes, Managed managed)
{
  if (!rangeOk(pa, bytes)) return false;
  for (uint64_t p = pa; p < pa + bytes; p += kPage)
    if (!managed(pageOf(p))) return false;
  return true;
}

/* Check all backing pages of a boot payload, including any partially occupied first or last page. */
template <class Managed>
inline bool bytesManaged(uint64_t pa, uint64_t bytes, Managed managed)
{
  if (!bytes || bytes - 1 > UINT64_MAX - pa) return false;
  const uint64_t last = pageOf(pa + (bytes - 1));
  for (uint64_t page = pageOf(pa); page <= last; ++page)
    if (!managed(page)) return false;
  return true;
}

/* Verify the VM has no ownership of a range already identified as a device carve-out. */
template <class Managed>
inline bool rangeUnmanaged(uint64_t pa, uint64_t bytes, Managed managed)
{
  if (!rangeOk(pa, bytes)) return false;
  for (uint64_t p = pa; p < pa + bytes; p += kPage)
    if (managed(pageOf(p))) return false;
  return true;
}

/* A deliberate carve-out mapping must fit within one named reservation. The loader's FDT and never-list prevent adoption,
 * and the kernel verifies that the reservation is still outside the VM's ownership. */
template <class Managed>
inline bool firmwareReserved(uint64_t pa, uint64_t bytes, Managed managed, const char **which = nullptr, const char **why = nullptr)
{
  const FirmwareRange *r = nullptr;
  const char *w = nullptr;
  if (!rangeOk(pa, bytes)) w = "not whole 4 KiB pages";
  else if (!rangeUnmanaged(pa, bytes, managed)) w = "XNU manages a page of it";
  else {
    r = firmwareRange(pa);
    if (!r || bytes > r->end - pa) w = "not contained in a board firmware reservation";
  }
  if (why) *why = w;
  if (which) *which = w ? nullptr : r->name;
  return !w;
}

/* =====================================================================================================================
 * The probed top. An SMMU's output size (IDR2.OAS, or the bank's TCR2 PASize / TCR PS) must reach every page a driver may hand
 * it: the probed DRAM top, dram-base + dram-size, and never a constant. PaGate is the arithmetic over (pasize bits), the encoding
 * the SMMU drivers already use (kPaBits[pasize]); a 0 top (a kernel without the probe) is refused rather than guessed.
 * ===================================================================================================================== */
struct PaGate {
  uint64_t top;   /* exclusive: the first address past the DRAM */

  /* The last PA the output size reaches. Zero bits indicates an invalid size. */
  static constexpr uint64_t reachOf(unsigned bits) { return bits >= 64 ? UINT64_MAX : (uint64_t(1) << bits) - 1; }

  /* Whether the output reaches all of the probed DRAM. */
  constexpr bool covers(unsigned bits) const { return top && bits && top - 1 <= reachOf(bits); }

  /* The exclusive PA limit for the output size. */
  static constexpr uint64_t paLimit(unsigned bits) { return !bits ? 0 : bits >= 64 ? UINT64_MAX : uint64_t(1) << bits; }

  /* Whether [pa, pa + bytes) lies under an output of `bits` bits (whole bytes; no wrap). */
  static constexpr bool fits(uint64_t pa, uint64_t bytes, unsigned bits) { return bytes <= UINT64_MAX - pa && pa + bytes <= paLimit(bits); }
};

/* Under the probed top: what an output that covers the top reaches. (The DDR banks themselves, the gap between the regions
 * included, are the kernel's is_dram_addr: dram() in the kernel half.) */
inline bool belowTop(const PaGate &g, uint64_t pa) { return g.top && pa < g.top; }

/* The refusal a gate prints when the output size is short. */
inline const char *gateWhy(const PaGate &g, unsigned bits)
{
  if (!g.top) return "the DRAM top was not probed";
  return !bits                  ? "the SMMU's output size is invalid"
         : !g.covers(bits)       ? "the SMMU's output size does not reach the probed DRAM top"
                                 : nullptr;
}

}  // namespace pianoram
#endif

/* =======================================================================================================================
 * The kernel half: the KPI bound. A kext compiles this (KERNEL) with the kernel's own mach headers, which carry isphysmem and
 * is_dram_addr since k27 0134 (osfmk/mach/arm/vm_param.h: arm_aperture_contains_pa, arm_is_dram_address) and gDramBase/gDramSize.
 * A host test compiles the same half with PIANO_RAM_KERNEL_HALF and its own extern "C" doubles of the kernel answers below.
 * ======================================================================================================================= */
#if (defined(KERNEL) || defined(PIANO_RAM_KERNEL_HALF)) && defined(__cplusplus)
#if defined(KERNEL)
#include <mach/kern_return.h>
#include <mach/mach_types.h>   /* ppnum_t */
#endif
/* The kernel's own answers of k27 0134 (osfmk/mach/arm/vm_param.h declares them there, but a kext compiles against the k27
 * tree's headers, which predate the series: the declarations are made here, over the symbols the linked WP1 kernel exports).
 * A host test (PIANO_RAM_KERNEL_HALF) supplies doubles of the same names; kern_return_t and ppnum_t come from its
 * kernel-header fixture. */
extern "C" {
extern uint64_t gDramBase, gDramSize;                       /* /chosen dram-base, dram-size (arm_init): the probed DRAM */
extern uint64_t vm_last_phys, vm_outside_last_phys;          /* k27 0131: the exclusive ends of the VM window and of the adopted outside run
                                                                (pmap_paddr_t is 64-bit); both exported by kernel A (efdbc228) and K5 (390b0816) */
extern int arm_aperture_contains_pa(unsigned long long addr); /* the PA has a kernel linear (aperture) mapping */
extern int arm_is_dram_address(uint64_t addr);               /* the PA is inside a probed DDR bank */
}
#ifndef isphysmem
#define isphysmem(a) arm_aperture_contains_pa((unsigned long long)(a))
#endif
#ifndef is_dram_addr
#define is_dram_addr(addr) arm_is_dram_address((uint64_t)(addr))
#endif

/* ---- the KPI, as the kernel exports it (k27 0136, 0139 and 0174, osfmk/arm64/piano_vm_kpi.h). A kext links these symbols;
 * check-kext-imports.py proves it. ---- */
#if defined(KERNEL)
class IOMemoryDescriptor;
#endif
extern "C" {
bool piano_ram_page_managed(ppnum_t pn);
#if defined(KERNEL)
/* The handler of the ABI of before k27 0139: it returns nothing, so it counts 0 - it frees on the driver's own thread, or only notes
 * the request (the camera's wake, the Wi-Fi ladder's answer). */
typedef void (*piano_vm_pressure_fn)(void *ref, uint32_t reasons, uint32_t level);
/* The handler of k27 0139: the bytes the call released to the pool (purged, or unwired for the VM to take), 0 when it released
 * nothing now. The kernel's ledger (reclaimed=) and a synchronous caller's stop read it. */
typedef uint64_t (*piano_vm_pressure_bytes_fn)(void *ref, uint32_t reasons, uint32_t level);
kern_return_t piano_vm_pressure_register_class(piano_vm_pressure_fn fn, void *ref, uint32_t cls);   /* cls: PIANO_VM_PRESSURE_CLASS_*; an unknown class is KERN_INVALID_ARGUMENT */
kern_return_t piano_vm_pressure_register(piano_vm_pressure_fn fn, void *ref);                     /* the foreground class */
kern_return_t piano_vm_pressure_register_bytes(piano_vm_pressure_bytes_fn fn, void *ref, uint32_t cls);   /* k27 0139 */
kern_return_t piano_vm_pressure_unregister(piano_vm_pressure_fn fn, void *ref);
/* A handler registered by piano_vm_pressure_register_bytes is unregistered by the pointer it was registered with. */
inline kern_return_t piano_vm_pressure_unregister_bytes(piano_vm_pressure_bytes_fn fn, void *ref)
{
  piano_vm_pressure_fn pointer;
  __builtin_memcpy(&pointer, &fn, sizeof pointer);
  return piano_vm_pressure_unregister(pointer, ref);
}
/* k27 0139: a driver whose allocation failed (want bytes) asks for the classes below its own class, once, from its own thread,
 * which may sleep (it waits for a pass in flight; a handler may sleep). Returns the bytes the handlers reported; 0 and nothing is
 * called for want 0, for a class that is not one, and from inside a handler (refused and counted). No handler waits for the caller:
 * the pass holds no lock across a call and the handlers take their own locks by try-lock only. The caller retries once and counts
 * its ledger row's refused-memory= when that fails too. */
uint64_t piano_vm_pressure_reclaim(uint32_t below_class, uint64_t want_bytes);
/* k27 0174: the generation of the cache attributes of the memory the descriptor has prepared. Two equal values other than 0, read
 * under one prepare(), mean that the VM changed the attribute of none of its pages in between; 0 is no answer (not prepared, no VM
 * object's own memory, exchanged with another object's, or being changed). Read it before the pages' attributes, and keep what they were
 * with the value read before. It takes no lock. Not counted: the attribute of a page a driver sets itself (pmap_set_cache_attributes) or
 * changes by mapping its physical address. */
uint64_t piano_memory_wimg_generation(IOMemoryDescriptor *memory);
#endif
}

namespace pianoram {

inline bool managedPageNumber(uint64_t page)
{
  return uint64_t(ppnum_t(page)) == page && piano_ram_page_managed(ppnum_t(page));
}

/* The page is memory the VM manages (the KPI). */
inline bool pageManaged(uint64_t pa) { return pageManaged(pa, managedPageNumber); }
inline bool rangeManaged(uint64_t pa, uint64_t bytes) { return rangeManaged(pa, bytes, managedPageNumber); }
inline bool bytesManaged(uint64_t pa, uint64_t bytes) { return bytesManaged(pa, bytes, managedPageNumber); }

/* The page has a kernel linear mapping: safe for phystokv() and ml_phys_*. Device memory (the firmware framebuffer a hand-off
 * imports) is not: it is mapped uncached and no cache line of it exists to maintain. */
inline bool linearMapped(uint64_t pa) { return pageAligned(pa) && isphysmem(pa); }

/* The PA is inside a DDR bank the loader probed. */
inline bool dram(uint64_t pa) { return is_dram_addr(pa); }

/* The probed top, as the OAS gates take it: the end of the memory the VM may hand to hardware, never below the loader's
 * dram-base + dram-size. dram-size is not a span: DarwinBoot 0006 publishes the SUM of the DDR banks, and the banks are discontiguous
 * (pad2, 24 GB: base 0x80000000 + 0x600000000 = 0x680000000, while the VM window lies at 0x880000000 and above), so base + size alone
 * can lie below every page the VM manages and a table page there was refused (step 41, V9c). The VM's own ends (vm_last_phys, the
 * exclusive end of the window; vm_outside_last_phys, the adopted run below it) say where the managed pages stop; the top is the
 * highest of the three. It is never lower than base + size, so no gate gets stricter, and on a kernel whose banks are contiguous
 * (window end == base + size) it is unchanged. Until the probe publishes dram-base/dram-size the kernel panics on their absence
 * (arm_init), so the top is never 0 on a booted kernel; the host model still tests that refusal. */
inline PaGate gate()
{
  if (!gDramSize || gDramSize > UINT64_MAX - gDramBase) return PaGate{0};
  uint64_t top = gDramBase + gDramSize;
  if (vm_last_phys > top) top = vm_last_phys;
  if (vm_outside_last_phys > top) top = vm_outside_last_phys;
  return PaGate{top};
}

/* Optional diagnostics for drivers that report physical address refusals. Storage is local to each kext. */
struct Refusals {
  volatile uint64_t unmanaged, managed;
};
inline Refusals &refusals()
{
  static Refusals r;
  return r;
}
inline void noteRefused(bool managed)
{
  volatile uint64_t &counter = managed ? refusals().managed : refusals().unmanaged;
  __atomic_fetch_add(&counter, 1, __ATOMIC_RELAXED);
}

}  // namespace pianoram
#endif

#endif /* PIANO_RAM_H */
