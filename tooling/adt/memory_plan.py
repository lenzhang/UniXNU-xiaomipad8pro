#!/usr/bin/env python3
"""Host binding for the production DarwinBoot MemoryPlan.h stored in patch 0006.

No Python reimplementation of the memory arithmetic is kept here: tests and check-ram-window.py compile and call the exact C
header which the FD build applies. This module is host-only and touches no device.
"""
import ctypes
import subprocess
import tempfile
from pathlib import Path

DEVICE = Path(__file__).resolve().parents[2]
PATCH = DEVICE / 'firmware/patches/darwinboot/0006-DarwinBoot-probed-unified-memory-plan.patch'


def extract_header(patch=PATCH):
    lines = Path(patch).read_text().splitlines(keepends=True)
    start = lines.index('diff --git a/DarwinBootPkg/Driver/MemoryPlan.h b/DarwinBootPkg/Driver/MemoryPlan.h\n')
    out, in_hunk = [], False
    for line in lines[start + 1:]:
        if line.startswith('diff --git '):
            break
        if line.startswith('@@ '):
            in_hunk = True
            continue
        if in_hunk and line.startswith('+') and not line.startswith('+++'):
            out.append(line[1:])
    text = ''.join(out)
    if '#ifndef DARWINBOOT_MEMORY_PLAN_H' not in text or not text.rstrip().endswith('#endif'):
        raise ValueError(f'{patch}: cannot extract the new MemoryPlan.h')
    return text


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
                ('kept', Range * 16), ('high', Range * 17)]


class MemoryPlan:
    def __init__(self):
        self._tmp = tempfile.TemporaryDirectory(prefix='piano-memory-plan-')
        root = Path(self._tmp.name)
        (root / 'MemoryPlan.h').write_text(extract_header())
        (root / 'binding.c').write_text(r'''
#include <stddef.h>
#include "MemoryPlan.h"
size_t mp_plan_size(void) { return sizeof(MEMORY_PLAN); }
size_t mp_efi_size(void) { return sizeof(MEMORY_PLAN_EFI_RANGE); }
void mp_build(MEMORY_PLAN *plan, const unsigned char *fdt, MEMORY_PLAN_U64 fdt_bytes, MEMORY_PLAN_U64 fdt_address,
              const MEMORY_PLAN_EFI_RANGE *map, unsigned int count, MEMORY_PLAN_U64 used, MEMORY_PLAN_U64 offset) {
  MemoryPlanBuild(plan, fdt, fdt_bytes, fdt_address, map, count, used, offset);
}
int mp_finalize(MEMORY_PLAN *plan, const MEMORY_PLAN_EFI_RANGE *map, unsigned int count,
                const MEMORY_PLAN_RANGE *dma, int dma_count) {
  return MemoryPlanFinalize(plan, map, count, dma, dma_count);
}
''')
        library = root / 'binding.dylib'
        subprocess.run(['clang', '-O2', '-Wall', '-Wextra', '-Werror', '-shared', '-fPIC', '-I', str(root),
                        str(root / 'binding.c'), '-o', str(library)], check=True)
        self.lib = ctypes.CDLL(str(library))
        self.lib.mp_plan_size.restype = ctypes.c_size_t
        self.lib.mp_efi_size.restype = ctypes.c_size_t
        assert self.lib.mp_plan_size() == ctypes.sizeof(Plan), (self.lib.mp_plan_size(), ctypes.sizeof(Plan))
        assert self.lib.mp_efi_size() == ctypes.sizeof(EfiRange)
        self.lib.mp_build.argtypes = [ctypes.POINTER(Plan), ctypes.c_void_p, ctypes.c_uint64, ctypes.c_uint64,
                                      ctypes.POINTER(EfiRange), ctypes.c_uint, ctypes.c_uint64, ctypes.c_uint64]
        self.lib.mp_finalize.argtypes = [ctypes.POINTER(Plan), ctypes.POINTER(EfiRange), ctypes.c_uint,
                                         ctypes.POINTER(Range), ctypes.c_int]
        self.lib.mp_finalize.restype = ctypes.c_int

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

    def finalize(self, plan, efi, dma=None):
        descriptors = self.efi(efi)
        if dma is None:
            records, count = None, -1
        else:
            records = (Range * len(dma))(*(Range(base, size) for base, size in dma))
            count = len(dma)
        return self.lib.mp_finalize(ctypes.byref(plan), descriptors, len(descriptors), records, count)


def ranges(plan, name):
    count_name = {'banks': 'bank_count', 'excluded': 'excluded_count', 'low': 'low_count',
                  'outside': 'outside_count', 'kept': 'kept_count', 'high': 'high_count'}[name]
    return [(row.base, row.size) for row in getattr(plan, name)[:getattr(plan, count_name)]]
