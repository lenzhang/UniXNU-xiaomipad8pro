#!/usr/bin/env python3
"""Host binding for the production DarwinBoot MemoryPlan.h and live FDT planner.

No Python reimplementation of the memory arithmetic is kept here: tests and check-ram-window.py compile and call the exact C
header which the FD build applies. This module is host-only and touches no device.

MemoryPlan.held() is the held list DarwinBoot publishes in /chosen/darwinboot-memory-held (the DRAM below 4 GiB the VM does
not manage, with the EFI type the final map showed for each run); the constants of the property are here too, for the readers.
"""
import ctypes
import subprocess
import tempfile
from pathlib import Path

DEVICE = Path(__file__).resolve().parents[2]
SOURCE = DEVICE / 'firmware/memory'


class Range(ctypes.Structure):
    _fields_ = [('base', ctypes.c_uint64), ('size', ctypes.c_uint64)]


class EfiRange(ctypes.Structure):
    _fields_ = [('base', ctypes.c_uint64), ('size', ctypes.c_uint64), ('attribute', ctypes.c_uint64),
                ('type', ctypes.c_uint), ('pad', ctypes.c_uint)]


class Plan(ctypes.Structure):
    _fields_ = [(name, ctypes.c_uint64) for name in
                ('window_base', 'window_size', 'main_end', 'pram_base', 'dram_base', 'dram_size', 'usable',
                 'granted_bytes', 'held_bytes', 'outside_bytes', 'stranded_bytes', 'fdt_bytes')] + \
               [(name, ctypes.c_uint) for name in
                ('level', 'reason', 'bank_count', 'excluded_count', 'low_count', 'outside_count', 'kept_count', 'high_count')] + \
               [('banks', Range * 16), ('excluded', Range * 16), ('low', Range * 128), ('outside', Range * 128),
                ('kept', Range * 16), ('high', Range * 17), ('pil_mpss', Range * 2)] + \
               [('pil_mpss_count', ctypes.c_uint), ('pil_mpss_unproven', ctypes.c_uint), ('pil_gate', ctypes.c_uint)] + \
               [('pil_pages', ctypes.c_uint64), ('pil_mpss_node', ctypes.c_char * 32)]


class Held(ctypes.Structure):
    _fields_ = [('base', ctypes.c_uint64), ('size', ctypes.c_uint64), ('type', ctypes.c_uint), ('pad', ctypes.c_uint)]


MAX_HELD = 32                      # MEMORY_PLAN_MAX_HELD: 17 bytes per record (base, size, the EFI type byte)
HELD_RECORD = 17
HELD_BYTES = MAX_HELD * HELD_RECORD
HELD_NONE, HELD_MIXED, HELD_RUNTIME = 0xff, 0xfe, 0x80

TAKE = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint64, ctypes.POINTER(ctypes.c_uint64))
GIVE = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint64)
TAKEN_AS_BUILT, TAKEN_NOT = 0, 2
OUT_OF_RESOURCES = 0x8000000000000002
ADSP_STOPPED, ADSP_RUNNING, ADSP_UNKNOWN = 0, 1, 2
PIL_MPSS, PIL_ADSP, PIL_DMA, PIL_ADOPTED, PIL_GATES = 1, 2, 4, 8, 7


class Alloc(ctypes.Structure):
    _fields_ = [('context', ctypes.c_void_p), ('take', TAKE), ('give', GIVE)]


class MemoryPlan:
    def __init__(self):
        with tempfile.TemporaryDirectory(prefix='piano-memory-plan-') as folder:
            self._load(Path(folder))

    def _load(self, root):
        (root / 'binding.c').write_text(r'''
#include <stddef.h>
#include "MemoryPlan.h"
#include "PianoBoard.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t UINT8;
typedef uint32_t UINT32;
typedef size_t UINTN;
typedef char CHAR8;
typedef int BOOLEAN;
typedef void VOID;
#define TRUE 1
#define FALSE 0
#define MAX_UINTN SIZE_MAX
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define CompareMem memcmp
#define ZeroMem(p,n) memset(p,0,n)
#define CopyMem memmove
#include "PianoMemoryAdt.inc"
size_t mp_prepared_size(const unsigned char *adt, size_t size) {
  if (size > SIZE_MAX - DARWIN_ADT_EXTRA_BYTES) return 0;
  size_t capacity = size + DARWIN_ADT_EXTRA_BYTES;
  unsigned char *copy = malloc(capacity);
  if (!copy) return 0;
  memcpy(copy, adt, size);
  if (!PianoMemoryAdt(copy, &size, capacity)) size = 0;
  free(copy);
  return size;
}
size_t mp_plan_size(void) { return sizeof(MEMORY_PLAN); }
size_t mp_efi_size(void) { return sizeof(MEMORY_PLAN_EFI_RANGE); }
size_t mp_alloc_size(void) { return sizeof(MEMORY_PLAN_ALLOC); }
void mp_build(MEMORY_PLAN *plan, const unsigned char *fdt, MEMORY_PLAN_U64 fdt_bytes, MEMORY_PLAN_U64 fdt_address,
              const MEMORY_PLAN_EFI_RANGE *map, unsigned int count, MEMORY_PLAN_U64 used, MEMORY_PLAN_U64 offset) {
  MemoryPlanBuild(plan, fdt, fdt_bytes, fdt_address, map, count, used, offset);
}
int mp_finalize(MEMORY_PLAN *plan, const MEMORY_PLAN_EFI_RANGE *map, unsigned int count,
                const MEMORY_PLAN_RANGE *dma, int dma_count) {
  return MemoryPlanFinalize(plan, map, count, dma, dma_count);
}
int mp_finalize_pil(MEMORY_PLAN *plan, const MEMORY_PLAN_EFI_RANGE *map, unsigned int count,
                    const MEMORY_PLAN_RANGE *dma, int dma_count, unsigned int adsp) {
  return MemoryPlanFinalizePil(plan, map, count, dma, dma_count, adsp);
}
int mp_finalize_pil_mpss(MEMORY_PLAN *plan, const MEMORY_PLAN_EFI_RANGE *map, unsigned int count,
                         const MEMORY_PLAN_RANGE *dma, int dma_count, unsigned int adsp, unsigned int mpss) {
  return MemoryPlanFinalizePilMpss(plan, map, count, dma, dma_count, adsp, mpss);
}
void mp_reserve_fastrpc(MEMORY_PLAN *plan, int dma_count, MEMORY_PLAN_RANGE *out) {
  *out = MemoryPlanReserveFastrpc(plan, dma_count);
}
int mp_preflight(MEMORY_PLAN *plan, const unsigned char *fdt, size_t bytes, MEMORY_PLAN_U64 used) {
  struct em_memory_layout layout;
  if (!em_parse_fdt(fdt, bytes, 0, &layout)) return 0;
  if (!layout.piano_compatible) return -1;
  // Only the heap is a required low grant. Use the pianoPkg DXE_Heap
  // envelope, the only low allocation SEC must find by name.
  const struct em_base_region heap = {0xbd930000, 0xd7f00000, EM_BASE_DXE_HEAP, 0};
  struct em_fd_plan fd;
  if (!em_build_fd_plan(&layout, &heap, 1, PIANO_RAMOOPS_BASE, PIANO_RAMOOPS_END, &fd)) return 0;
  MemoryPlanPlace(plan, &layout, NULL, 0, used);
  return plan->level == MEMORY_PLAN_LEVEL_L0;
}
unsigned int mp_take(MEMORY_PLAN *plan, const MEMORY_PLAN_EFI_RANGE *map, unsigned int count, MEMORY_PLAN_U64 offset,
                     MEMORY_PLAN_ALLOC *alloc, unsigned int *held, unsigned int *refused,
                     MEMORY_PLAN_U64 *refused_status, MEMORY_PLAN_U64 *status) {
  MEMORY_PLAN_TAKE take;
  unsigned int outcome = MemoryPlanTake(plan, map, count, offset, alloc, &take);
  *held = take.count; *refused = take.refused; *refused_status = take.refused_status; *status = take.status;
  return outcome;
}
/* The five placeholder properties of /chosen as DarwinBoot's MemoryPlanAdtWrite encodes them (the window, dram and /pram
   words are plain WriteUnaligned64 calls of plan->window_size, dram_base, dram_size and pram_base). */
void mp_encode(const MEMORY_PLAN *plan, unsigned char *banks, unsigned char *excluded, unsigned char *outside,
               unsigned char *kept, unsigned char *summary) {
  MemoryPlanEncodeRanges(plan->banks, plan->bank_count, MEMORY_PLAN_MAX_BANKS, banks);
  MemoryPlanEncodeRanges(plan->excluded, plan->excluded_count, MEMORY_PLAN_MAX_EXCLUDED, excluded);
  MemoryPlanEncodeRanges(plan->outside, plan->outside_count, MEMORY_PLAN_MAX_OUTSIDE, outside);
  MemoryPlanEncodeRanges(plan->kept, plan->kept_count, MEMORY_PLAN_MAX_KEPT, kept);
  MemoryPlanEncodeSummary(plan, summary);
}
/* The held list (/chosen/darwinboot-memory-held): the low banks less the adopted outside runs, one EFI type per run. */
unsigned int mp_held_bytes(void) { return MEMORY_PLAN_HELD_BYTES; }
int mp_held(MEMORY_PLAN *plan, const MEMORY_PLAN_EFI_RANGE *map, unsigned int count, MEMORY_PLAN_HELD *out, unsigned int cap,
            unsigned int *n, unsigned int *total) {
  return MemoryPlanHeld(plan, map, count, out, cap, n, total);
}
void mp_encode_held(const MEMORY_PLAN_HELD *rows, unsigned int count, unsigned char *out) {
  MemoryPlanEncodeHeld(rows, count, out);
}
''')
        library = root / 'binding.dylib'
        subprocess.run(['clang', '-O2', '-Wall', '-Wextra', '-Werror', '-shared', '-fPIC', '-I', str(SOURCE),
                        str(SOURCE / 'PianoMemoryFdt.c'),
                        str(root / 'binding.c'), '-o', str(library)], check=True)
        self.lib = ctypes.CDLL(str(library))
        self.lib.mp_plan_size.restype = ctypes.c_size_t
        self.lib.mp_efi_size.restype = ctypes.c_size_t
        self.lib.mp_alloc_size.restype = ctypes.c_size_t
        assert self.lib.mp_plan_size() == ctypes.sizeof(Plan), (self.lib.mp_plan_size(), ctypes.sizeof(Plan))
        assert self.lib.mp_efi_size() == ctypes.sizeof(EfiRange)
        assert self.lib.mp_alloc_size() == ctypes.sizeof(Alloc), (self.lib.mp_alloc_size(), ctypes.sizeof(Alloc))
        self.lib.mp_prepared_size.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
        self.lib.mp_prepared_size.restype = ctypes.c_size_t
        self.lib.mp_build.argtypes = [ctypes.POINTER(Plan), ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint64,
                                      ctypes.POINTER(EfiRange), ctypes.c_uint, ctypes.c_uint64, ctypes.c_uint64]
        self.lib.mp_finalize.argtypes = [ctypes.POINTER(Plan), ctypes.POINTER(EfiRange), ctypes.c_uint,
                                         ctypes.POINTER(Range), ctypes.c_int]
        self.lib.mp_finalize.restype = ctypes.c_int
        self.lib.mp_finalize_pil.argtypes = [ctypes.POINTER(Plan), ctypes.POINTER(EfiRange), ctypes.c_uint,
                                             ctypes.POINTER(Range), ctypes.c_int, ctypes.c_uint]
        self.lib.mp_finalize_pil.restype = ctypes.c_int
        self.lib.mp_finalize_pil_mpss.argtypes = [ctypes.POINTER(Plan), ctypes.POINTER(EfiRange), ctypes.c_uint,
                                                  ctypes.POINTER(Range), ctypes.c_int, ctypes.c_uint, ctypes.c_uint]
        self.lib.mp_finalize_pil_mpss.restype = ctypes.c_int
        self.lib.mp_reserve_fastrpc.argtypes = [ctypes.POINTER(Plan), ctypes.c_int, ctypes.POINTER(Range)]
        self.lib.mp_preflight.argtypes = [ctypes.POINTER(Plan), ctypes.c_void_p, ctypes.c_size_t, ctypes.c_uint64]
        self.lib.mp_preflight.restype = ctypes.c_int
        self.lib.mp_take.argtypes = [ctypes.POINTER(Plan), ctypes.POINTER(EfiRange), ctypes.c_uint, ctypes.c_uint64,
                                     ctypes.POINTER(Alloc), ctypes.POINTER(ctypes.c_uint), ctypes.POINTER(ctypes.c_uint),
                                     ctypes.POINTER(ctypes.c_uint64), ctypes.POINTER(ctypes.c_uint64)]
        self.lib.mp_take.restype = ctypes.c_uint
        self.lib.mp_encode.argtypes = [ctypes.POINTER(Plan)] + [ctypes.c_void_p] * 5
        self.lib.mp_held_bytes.restype = ctypes.c_uint
        assert self.lib.mp_held_bytes() == HELD_BYTES, 'the header\'s held-list property size'
        self.lib.mp_held.argtypes = [ctypes.POINTER(Plan), ctypes.POINTER(EfiRange), ctypes.c_uint, ctypes.POINTER(Held),
                                     ctypes.c_uint, ctypes.POINTER(ctypes.c_uint), ctypes.POINTER(ctypes.c_uint)]
        self.lib.mp_held.restype = ctypes.c_int
        self.lib.mp_encode_held.argtypes = [ctypes.POINTER(Held), ctypes.c_uint, ctypes.c_void_p]

    @staticmethod
    def efi(rows):
        converted = []
        for row in rows:
            base, size, kind = row[:3]
            attribute = row[3] if len(row) > 3 else 0
            converted.append(EfiRange(base, size, attribute, kind, 0))
        return (EfiRange * len(converted))(*converted)

    def build(self, fdt, fdt_address, efi, used, kernel_offset=0):
        plan = Plan()
        descriptors = self.efi(efi)
        data = ctypes.create_string_buffer(bytes(fdt)) if fdt is not None else None
        self.lib.mp_build(ctypes.byref(plan), data, len(fdt) if fdt is not None else 0, fdt_address,
                          descriptors, len(descriptors), used, kernel_offset)
        return plan

    def prepared_size(self, adt):
        """Byte count used for payload placement after the loader prepares /chosen and /pram."""
        size = self.lib.mp_prepared_size(bytes(adt), len(adt))
        if not size:
            raise ValueError("Cannot prepare the memory properties in this ADT")
        return size

    def preflight(self, fdt, used=0):
        """Plan the maintenance FDT before installation. EFI ownership is resolved at boot."""
        plan = Plan()
        result = self.lib.mp_preflight(ctypes.byref(plan), bytes(fdt), len(fdt), used)
        if result < 0:
            raise ValueError("The maintenance FDT does not identify xiaomi,piano")
        if not result:
            raise ValueError("No live Piano memory layout from the maintenance FDT")
        return plan

    def finalize(self, plan, efi, dma=None):
        """Publish only final non-runtime EFI grants, minus inherited DMA."""
        descriptors = self.efi(efi)
        if dma is None:
            records, count = None, -1
        else:
            records = (Range * len(dma))(*(Range(base, size) for base, size in dma))
            count = len(dma)
        return self.lib.mp_finalize(ctypes.byref(plan), descriptors, len(descriptors), records, count)

    def finalize_pil(self, plan, efi, dma=None, adsp=ADSP_STOPPED, mpss=None):
        """Publish the outside runs with the PIL gates (MemoryPlanFinalizePilMpss): `adsp` is the ADSP-state verdict and `mpss`
        the MPSS survey verdict; an `mpss` of None calls MemoryPlanFinalizePil (stock-name rows fail closed)."""
        descriptors = self.efi(efi)
        if dma is None:
            records, count = None, -1
        else:
            records = (Range * len(dma))(*(Range(base, size) for base, size in dma))
            count = len(dma)
        if mpss is None:
            return self.lib.mp_finalize_pil(ctypes.byref(plan), descriptors, len(descriptors), records, count, adsp)
        return self.lib.mp_finalize_pil_mpss(ctypes.byref(plan), descriptors, len(descriptors), records, count, adsp, mpss)

    def reserve_fastrpc(self, plan, dma_count=0):
        """Carve the FastRPC low-DMA arena from the finalized outside runs; returns (base, size) or (0, 0)."""
        out = Range()
        self.lib.mp_reserve_fastrpc(ctypes.byref(plan), dma_count, ctypes.byref(out))
        return out.base, out.size

    def take(self, plan, efi, refuse=(), kernel_offset=0):
        """Phase A through a firmware that refuses every run whose base is in `refuse` (EFI_OUT_OF_RESOURCES).
        Returns (outcome, held, refused, refused_status, status, calls); calls lists ('take', base, size), ('give', base, size) in the order the firmware and the panel saw them."""
        refusals, calls = set(refuse), []

        @TAKE
        def on_take(_context, base, size, status):
            calls.append(('take', base, size))
            if base in refusals:
                status[0] = OUT_OF_RESOURCES
                return 0
            return 1

        @GIVE
        def on_give(_context, base, size):
            calls.append(('give', base, size))

        alloc = Alloc(None, on_take, on_give)
        descriptors = self.efi(efi)
        held, refused, refused_status, status = ctypes.c_uint(), ctypes.c_uint(), ctypes.c_uint64(), ctypes.c_uint64()
        outcome = self.lib.mp_take(ctypes.byref(plan), descriptors, len(descriptors), kernel_offset, ctypes.byref(alloc),
                                   ctypes.byref(held), ctypes.byref(refused), ctypes.byref(refused_status), ctypes.byref(status))
        return outcome, held.value, refused.value, refused_status.value, status.value, calls

    def encode(self, plan):
        """The placeholder properties of /chosen for `plan`: (banks 256 B, excluded 256 B, outside 2048 B, kept 256 B, summary 80 B)."""
        buffers = [ctypes.create_string_buffer(size) for size in (16 * 16, 16 * 16, 128 * 16, 16 * 16, 80)]
        self.lib.mp_encode(ctypes.byref(plan), *[ctypes.cast(buffer, ctypes.c_void_p) for buffer in buffers])
        return [buffer.raw for buffer in buffers]

    def held(self, plan, efi):
        """The held list of `plan` over the final map `efi` (MemoryPlanHeld): the DRAM below 4 GiB less the adopted outside
        runs, [(base, size, type)] ascending, and the number of held runs. The type is the map's own answer per run: the EFI
        memory type, | HELD_RUNTIME when every descriptor over the run is EFI_RUNTIME, HELD_MIXED where the map says more than
        one thing or describes the run only partly, HELD_NONE where it has no descriptor over the run. None: no list to publish
        (not an L0 plan, a malformed map, an outside list that is not sorted and disjoint). A list over MAX_HELD is never
        truncated: [(0, N, HELD_NONE)] says N runs are held and lists none."""
        descriptors = self.efi(efi)
        rows, count, total = (Held * MAX_HELD)(), ctypes.c_uint(), ctypes.c_uint()
        if not self.lib.mp_held(ctypes.byref(plan), descriptors, len(descriptors), rows, MAX_HELD,
                                ctypes.byref(count), ctypes.byref(total)):
            return None
        return [(row.base, row.size, row.type) for row in rows[:count.value]], total.value

    def encode_held(self, rows):
        """/chosen/darwinboot-memory-held for `rows` ([(base, size, type)], the rows `held` returns): HELD_BYTES."""
        buffer = ctypes.create_string_buffer(HELD_BYTES + 1)
        raw, count = (Held * MAX_HELD)(), min(len(rows), MAX_HELD)
        for index in range(count):
            raw[index] = Held(rows[index][0], rows[index][1], rows[index][2], 0)
        self.lib.mp_encode_held(raw, count, ctypes.cast(buffer, ctypes.c_void_p))
        return buffer.raw[:HELD_BYTES]


def ranges(plan, name):
    count_name = {'banks': 'bank_count', 'excluded': 'excluded_count', 'low': 'low_count',
                  'outside': 'outside_count', 'kept': 'kept_count', 'high': 'high_count'}[name]
    return [(row.base, row.size) for row in getattr(plan, name)[:getattr(plan, count_name)]]
