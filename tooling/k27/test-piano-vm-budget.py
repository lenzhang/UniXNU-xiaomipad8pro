#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Test the memory budgets of k27 0137 (shares of the memory the VM manages) and the compressor pool of k27 0146
(XNU's own ladder again) at 8, 12, 16 and 24 GB.

The patches' own code runs: the header vm/piano_vm_budget.h as the series leaves it, and the two places that used it
(k27 0124's idle compressor budget in vm_pageout.c and the compressor pool in vm_compressor.c) taken from the patched
source, applied either to a fixture or, with --xnu, to copies from a read-only XNU source tree: one through k27 0136,
or one that already carries these patches.
"""

import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
PATCH = REPO / 'patches/k27/0137-k27-memory-budgets-shares-of-managed-memory.patch'
POOL_PATCHES = sorted((REPO / 'patches/k27').glob('0146-k27-*.patch'))    # the pool back to XNU's own ladder
HEADER = Path('osfmk/vm/piano_vm_budget.h')
PAGEOUT = Path('osfmk/vm/vm_pageout.c')
COMPRESSOR = Path('osfmk/vm/vm_compressor.c')
MIB, GiB, PAGE = 1 << 20, 1 << 30, 4096

# What each unit's kernel manages (max_mem), in MiB: today's fixed row, then the probed window without and with the
# FD rows that become boot-services data (patches/k27/README.md, the row of 0137).
UNITS = {
    8: (5116, 6664, 7264),
    12: (9212, 10760, 11360),
    16: (13308, 14856, 15456),
    24: (13308, 23048, 23648),    # today the 24 GB unit boots the 16g row
}
REFERENCE_MIB = 13308             # the 16g window the absolute budgets were tuned on (hw.memsize 13954449408)
TARGET_MIB, CAP_MIB = 3200, 1024
PIN_PAGES = 1572864               # the 16g line's vm_compression_limit: 6 GiB in 4 KiB pages


def ladder(max_mem):
    """XNU's own compressor pool (vm_compressor_set_size, XNU_TARGET_OS_OSX) when no boot argument pins it."""
    if max_mem <= 4 * GiB:
        return 16 * max_mem
    if max_mem <= 8 * GiB:
        return 8 * max_mem
    if max_mem <= 32 * GiB:
        return 4 * max_mem
    return 2 * max_mem


# What a pool reserves in the kernel map at init, on a 4 KiB page kernel: one kmem claim of compressor_size
# (vm_compressor.c: KMEM_RANGE_REGISTER_DYNAMIC(compressor)). kmem_range_init panics for a claim the window cannot hold.
C_SEG_BUFSIZE = 65536                       # C_SEG_BUFSIZE_DEFAULT on arm64 OSX (sysctl vm.compressor_segment_buffer_size)
C_SEG_ALLOC = C_SEG_BUFSIZE + PAGE          # c_seg_allocsize (sysctl vm.compressor_segment_alloc_size: 69632)
S_CSEG_BITS = 22                            # c_slot_mapping.s_cseg: CONFIG_TRACK_UNMODIFIED_ANON_PAGES is not built in
E3_CLIMB_PAGES = 3878950                    # about 14.8 GiB of incompressible anon at the E3 climb (REA-e3-swap-pool-size)

# The kernel map's kmem window after k27 0142, at most: [the low globals + 8 MiB, VREGION1_START). 4 KiB pages, no
# ARM_LARGE_MEMORY and no KTRR/CTRR: the kernel's compile recipe defines none of them.
VM_MAX_KERNEL_ADDRESS = 0xfffffffbffffffff           # osfmk/mach/arm/vm_param.h
CPUWINDOWS_BASE_MASK = 0xFFFFFFFFFFD00000            # osfmk/arm/cpu_data_internal.h
LOW_GLOBAL_BASE = 0xfffffff000000000                 # osfmk/arm/pmap/pmap.h
LOW_GLOBAL_VR = 8 << 20                              # pmap_virtual_region(), region 2 on 4 KiB pages
KMEM_WINDOW = (VM_MAX_KERNEL_ADDRESS & CPUWINDOWS_BASE_MASK) - (LOW_GLOBAL_BASE + LOW_GLOBAL_VR)
ZONES_VA = 12 << 30                                   # osfmk/kern/zalloc.c: ZONE_MAP_VA_SIZE
KMEM_IO = 1 << 30                                     # osfmk/vm/vm_kern.c: kmem_add_extra_claims()


# The two pads as they boot today (REA-e3-swap-pool-size): max_mem in bytes, and k27 0137's c_segments_limit there.
PAD1_MAX_MEM = 3631101 * PAGE             # the live vm.compressor_segment_pages_compressed_limit: max_mem / 4096
PAD2_MAX_MEM = 24741318656                # hw.memsize of the 24 GB unit
PADS = (('pad1', PAD1_MAX_MEM, 98611), ('pad2', PAD2_MAX_MEM, 164040))


def round_page(size):
    return (size + PAGE - 1) & ~(PAGE - 1)


def segments(pool):
    """c_segments_limit: the pool's segments at 69,632 bytes a segment."""
    return pool // C_SEG_ALLOC


def claim(pool, reserve=0):
    """compressor_size, the kmem claim of a pool: the c_segments array (16 bytes a segment), c_buffers, one segment."""
    count = segments(pool) + reserve
    return round_page(16 * count) + round_page(C_SEG_ALLOC * count) + C_SEG_BUFSIZE


HARNESS = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define counter_load(c) (*(c))

uint64_t max_mem;
bool piano_vm_budget;
unsigned int page_shift;
unsigned long vm_page_wire_count, vm_page_pageable_internal_count, vm_page_purgeable_count;
unsigned long vm_page_compressor_count;
unsigned int vm_page_free_count = 1 << 20, vm_page_free_target = 4000;
uint32_t vm_compression_limit;
uint64_t compressor_pool_size;
struct { unsigned long pgo_laundry; } vm_pageout_queue_internal = { 0 };
#define PAGE_SHIFT page_shift
#define VM_PAGE_COMPRESSOR_COUNT vm_page_compressor_count
#define vm_compressor_low_on_space() false
#define vm_compressor_out_of_space() false
#define hibernation_vmqueues_inspection false
#define hibernate_cleaning_in_progress false
#define VM_CONFIG_SWAP_IS_ACTIVE false
#define ptoa_64(pages) ((uint64_t)(pages) << PAGE_SHIFT)

#include "piano_vm_budget.h"

#include "pageout_part.h"

static void
pool_as_the_kernel_decides(void)
{
#include "compressor_part.h"
}

int main(int argc, char **argv)
{
	unsigned long used, compressed;
	if (argc != 7) {
		return 2;
	}
	max_mem = strtoull(argv[1], NULL, 10);
	page_shift = (unsigned int)atoi(argv[2]);
	piano_vm_budget = atoi(argv[3]) != 0;
	used = strtoul(argv[4], NULL, 10);
	compressed = strtoul(argv[5], NULL, 10);
	vm_compression_limit = (uint32_t)strtoul(argv[6], NULL, 10);
	vm_page_wire_count = used;
	vm_page_compressor_count = compressed;
	pool_as_the_kernel_decides();
	printf("%llu %llu %llu %zu\n",
	    (unsigned long long)vm_pageout_idle_compress_target(),
	    (unsigned long long)vm_pageout_idle_compress_cap(),
	    (unsigned long long)compressor_pool_size,
	    vm_pageout_idle_compress_budget(1u << 20));
	return 0;
}
'''


# The head of k27 0124's budget function, which k27 0137's hunk of it does not carry (fixture mode only).
BUDGET_HEAD = '''static size_t
vm_pageout_idle_compress_budget(size_t remaining)
{
\tif (hibernation_vmqueues_inspection || hibernate_cleaning_in_progress ||
\t    VM_CONFIG_SWAP_IS_ACTIVE || vm_page_free_count < vm_page_free_target ||
\t    vm_compressor_low_on_space() || vm_compressor_out_of_space()) {
\t\treturn 0;
\t}

\tconst uint64_t internal = vm_page_pageable_internal_count;
\tconst uint64_t purgeable = counter_load(&vm_page_purgeable_count);
\tconst uint64_t compressed = VM_PAGE_COMPRESSOR_COUNT;
'''
BUDGET_TAIL = '''\treturn MIN(MIN(remaining, PIANO_IDLE_COMPRESS_CHUNK_PAGES), cap - compressed - in_flight);
}
'''


# The rest of vm_compressor_set_size()'s pool decision below the ladder's first branch (XNU's own; fixture mode only).
COMPRESSOR_TAIL = '''\t\t} else if (max_mem <= (32ULL * 1024ULL * 1024ULL * 1024ULL)) {
\t\t\tcompressor_pool_size = 4ULL * max_mem;
\t\t} else {
\t\t\tcompressor_pool_size = 2ULL * max_mem;
\t\t}
\t}
'''

# The boot argument's pin, ahead of the ladder: XNU's own lines, which neither patch carries (fixture mode only).
PIN_BLOCK = '''\tif (vm_compression_limit) {
\t\tcompressor_pool_size = ptoa_64(vm_compression_limit);
\t}
'''


def pre_image(section, tail=None):
    """The pre-image of a patch section's hunks, stitched with the lines git apply does not carry."""
    old, budget = [], False
    heading = None
    for line in section.splitlines(keepends=True):
        if line.startswith('@@'):
            heading = line
            if heading.rstrip().endswith('vm_pageout_idle_compress_budget(size_t remaining)'):
                old.append(BUDGET_HEAD)
                budget = True
        elif heading and line[:1] in (' ', '-'):
            old.append(line[1:])
    if budget:
        old.append(BUDGET_TAIL)      # k27 0137's last hunk of the function ends at its `if`
    if tail:
        old.append(tail)
    return ''.join(old)


def patched_files(xnu, workspace):
    """{path: text} of the three files as k27 0137 and the pool patch leave them."""
    text = PATCH.read_text()
    sections = re.split(r'(?m)^diff --git ', text)[1:]
    for section in sections:
        first = section.split('\n', 1)[0]
        name = Path(first.split(' b/', 1)[1])
        target = workspace / name
        target.parent.mkdir(parents=True, exist_ok=True)
        if not xnu:
            if name == HEADER:
                continue             # a fixture has no tree: k27 0137 creates the header
            # the pre-image of each hunk, stitched: enough for git apply, which places them by context
            target.write_text(pre_image(section, COMPRESSOR_TAIL if name == COMPRESSOR else None))
        elif (xnu / name).is_file():
            target.write_bytes((xnu / name).read_bytes())     # a tree through k27 0136 has no header yet: 0137 creates it
    carried = xnu is not None and (xnu / HEADER).is_file()     # the tree has k27 0137: only the pool patches are left
    for patch in POOL_PATCHES if carried else (PATCH, *POOL_PATCHES):
        command = ['git', '--git-dir=/dev/null', 'apply', '--whitespace=error-all']
        if subprocess.run([*command, '--reverse', '--check', patch], cwd=workspace,
                          capture_output=True).returncode == 0:
            continue                 # the tree already carries this patch
        subprocess.run([*command, patch], cwd=workspace, check=True)
    return {name: (workspace / name).read_text() for name in (HEADER, PAGEOUT, COMPRESSOR)}


def between(text, start, end_marker, last=None):
    """text from `start` to the first `end_marker` after `last` (when given): a whole function or two."""
    at = text.index(start)
    return text[at:text.index(end_marker, text.index(last, at) if last else at) + len(end_marker)]


def budgeted(pageout):
    """The idle compressor's macros, its two budget helpers and its budget function, from the patched vm_pageout.c."""
    macros = ''.join(re.findall(r'(?m)^#define PIANO_IDLE_COMPRESS_\w+ +\w+u\n', pageout))
    helpers = between(pageout, '/* In pages: the target and the cap', '\n}\n', 'vm_pageout_idle_compress_cap(void)')
    budget = between(pageout, 'static size_t\nvm_pageout_idle_compress_budget(size_t remaining)\n{\n', '\n}\n')
    assert budget.count('vm_pageout_idle_compress_target()') == 1 and budget.count('vm_pageout_idle_compress_cap()') == 1
    return macros + helpers + budget


# How the pool's block opens when no patch overrides XNU's ladder (k27 0146); k27 0137 opened it with `if (piano_vm_budget) {`.
LADDER_HEAD = '\tif (vm_compression_limit == 0) {\n\t\tif (max_mem <= (4ULL * 1024ULL * 1024ULL * 1024ULL)) {\n'


def pool(compressor):
    """vm_compressor_set_size()'s `if (vm_compression_limit == 0)` block, braces balanced."""
    text = compressor
    start = text.index('\tif (vm_compression_limit == 0) {\n')
    depth, at = 0, start
    while True:
        char = text[at]
        if char == '{':
            depth += 1
        elif char == '}':
            depth -= 1
            if depth == 0:
                return text[start:at + 1] + '\n'
        at += 1


def pin(compressor):
    """The stock lines that take the boot argument's pin, ahead of the ladder (the real file only)."""
    return between(compressor, '\tif (vm_compression_limit) {\n', '\t}\n')


def compile_harness(workspace, files, sanitizers, pin_text):
    workspace.mkdir()
    (workspace / HEADER.name).write_text(files[HEADER])
    (workspace / 'pageout_part.h').write_text(budgeted(files[PAGEOUT]))
    (workspace / 'compressor_part.h').write_text(pin_text + '\n' + pool(files[COMPRESSOR]))
    (workspace / 'test.c').write_text(HARNESS)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', *sanitizers,
                    'test.c', '-o', 'test'], cwd=workspace, check=True)
    return workspace / 'test'


def run(executable, max_mem, budget=1, used=0, compressed=0, shift=12, pin_pages=0):
    out = subprocess.check_output([executable, str(max_mem), str(shift), str(budget), str(used), str(compressed),
                                   str(pin_pages)], text=True)
    return tuple(int(value) for value in out.split())


class BudgetTests(unittest.TestCase):
    executable = None
    xnu = False

    def test_the_16g_unit_keeps_todays_numbers(self):
        """The regression identity: at the 16g window the idle compressor's budgets are the values they had as constants."""
        max_mem = REFERENCE_MIB * MIB
        target, cap, pool_size, _ = run(self.executable, max_mem)
        self.assertEqual((target, cap), (TARGET_MIB * MIB >> 12, CAP_MIB * MIB >> 12))
        self.assertEqual(pool_size, ladder(max_mem))           # and the pool is XNU's there as everywhere (k27 0146)
        self.assertEqual(run(self.executable, max_mem, budget=0)[:2], (target, cap))

    def test_every_unit_follows_its_managed_memory(self):
        for gb, rows in UNITS.items():
            for max_mem_mib in rows:
                max_mem = max_mem_mib * MIB
                with self.subTest(gb=gb, max_mem_mib=max_mem_mib):
                    target, cap, pool_size, _ = run(self.executable, max_mem)
                    self.assertEqual(target, max_mem * TARGET_MIB // (REFERENCE_MIB * 4096))
                    self.assertEqual(cap, max_mem * CAP_MIB // (REFERENCE_MIB * 4096))
                    self.assertEqual(pool_size, ladder(max_mem))

    def test_the_pool_is_xnus_ladder_on_the_8_12_16_and_24_gb_table(self):
        """patches/k27/README.md's table: above 8 GiB of managed memory the stock ladder gives 4x of it; the switch is mute."""
        for gb, rows in UNITS.items():
            for max_mem_mib in rows:
                max_mem = max_mem_mib * MIB
                with self.subTest(gb=gb, max_mem_mib=max_mem_mib):
                    pool_size = run(self.executable, max_mem)[2]
                    self.assertEqual(pool_size, ladder(max_mem))
                    self.assertEqual(run(self.executable, max_mem, budget=0)[2], pool_size)

    def test_the_ladder_takes_each_branch_at_its_bound(self):
        """16x up to 4 GiB, 8x up to 8 GiB, 4x up to 32 GiB, 2x above: a bound itself is still the lower branch."""
        self.assertEqual(run(self.executable, 512 * MIB)[2], 16 * 512 * MIB)       # XNU's ladder has no floor
        for max_mem, times in ((4 * GiB, 16), (4 * GiB + PAGE, 8), (8 * GiB, 8), (8 * GiB + PAGE, 4),
                               (32 * GiB, 4), (32 * GiB + PAGE, 2)):
            with self.subTest(max_mem=max_mem):
                self.assertEqual(run(self.executable, max_mem)[2], times * max_mem)
        self.assertEqual(run(self.executable, 1 << 50)[2], 2 << 50)               # no overflow

    def test_the_boot_argument_pin_still_wins(self):
        """vm_compression_limit=N (pages) pins the pool to N pages on every unit and with either switch: the A/B control."""
        for gb, rows in UNITS.items():
            for max_mem_mib in rows:
                for budget in (0, 1):
                    with self.subTest(gb=gb, max_mem_mib=max_mem_mib, budget=budget):
                        self.assertEqual(run(self.executable, max_mem_mib * MIB, budget=budget,
                                             pin_pages=PIN_PAGES)[2], PIN_PAGES * PAGE)
        self.assertEqual(run(self.executable, 512 * MIB, pin_pages=PIN_PAGES)[2], PIN_PAGES * PAGE)   # under the ladder too
        self.assertEqual(run(self.executable, PAD2_MAX_MEM, pin_pages=2796203)[2], 2796203 * PAGE)    # the E3 control arm
        if self.xnu:                                            # the real file: the pin first, the ladder under `== 0`
            self.assertIn(PIN_BLOCK, self.files[COMPRESSOR])

    def test_the_idle_compressor_budget_uses_the_scaled_target_and_cap(self):
        max_mem = UNITS[24][2] * MIB
        target, cap, _, _ = run(self.executable, max_mem)
        self.assertGreater(target, TARGET_MIB * MIB >> 12)
        # Not past the target: no work. Past it: the chunk, minus what the pool holds beyond the cap.
        self.assertEqual(run(self.executable, max_mem, used=target, compressed=0)[3], 0)
        self.assertEqual(run(self.executable, max_mem, used=target + 1, compressed=0)[3], 4096)
        self.assertEqual(run(self.executable, max_mem, used=target + 1, compressed=cap - 1000)[3], 1000)
        self.assertEqual(run(self.executable, max_mem, used=target + 1, compressed=cap)[3], 0)

    def test_the_switch_is_the_course_before_the_patch(self):
        for gb, rows in UNITS.items():
            max_mem = rows[-1] * MIB
            fixed_target, fixed_cap, ladder_pool, _ = run(self.executable, max_mem, budget=0)
            self.assertEqual((fixed_target, fixed_cap), (TARGET_MIB * MIB >> 12, CAP_MIB * MIB >> 12))
            self.assertEqual(ladder_pool, ladder(max_mem))        # XNU's own ladder, as before
            self.assertEqual(run(self.executable, max_mem)[2], ladder_pool)   # and since k27 0146 with the switch on too

    def test_the_patches_replace_only_the_idle_budgets(self):
        pageout = self.files[PAGEOUT]
        self.assertIn('#include <vm/piano_vm_budget.h>', pageout)
        self.assertIn('TUNABLE(bool, piano_vm_budget, "piano-vm-budget", true);', pageout)
        self.assertNotIn('(uint64_t)PIANO_IDLE_COMPRESS_TARGET_MIB << 20) >> PAGE_SHIFT):\n\t\treturn 0;',
                         pageout)
        compressor = self.files[COMPRESSOR]
        pool_block = pool(compressor)
        self.assertTrue(pool_block.startswith(LADDER_HEAD), pool_block)       # no override: the ladder decides
        self.assertEqual(pool_block.rstrip().endswith('compressor_pool_size = 2ULL * max_mem;\n\t\t}\n\t}'), True)
        for gone in ('piano_vm_compressor_pool_default', 'piano_vm_budget', 'vm/piano_vm_budget.h'):
            self.assertNotIn(gone, compressor)                   # k27 0146: vm_compressor.c is stock again

    def test_the_header_states_the_reference_and_the_idle_shares(self):
        header = self.files[HEADER]
        self.assertIn('#define PIANO_VM_BUDGET_REFERENCE_MIB 13308ull', header)
        self.assertEqual(REFERENCE_MIB * MIB, 13954449408)
        self.assertEqual(re.findall(r'#include <([^>]+)>', header), ['stdint.h'])   # no kernel header
        for name, value in (('IDLE_COMPRESS_TARGET_MIB', TARGET_MIB), ('IDLE_COMPRESS_CAP_MIB', CAP_MIB)):
            self.assertIn(f'#define PIANO_VM_BUDGET_{name} {value}ull', header)
        self.assertNotIn('COMPRESSOR_POOL', header)              # the pool's function and constants are gone (k27 0146)

    # What the pool costs: segments of the slot mapping's index, and kernel map for the submap.

    def test_the_segments_fit_the_slot_index_and_hold_the_e3_climb(self):
        """The ladder's c_segments_limit on both pads, in s_cseg, above the climb that met k27 0137's ceiling."""
        e3_segments = -(-E3_CLIMB_PAGES // (C_SEG_BUFSIZE // PAGE))      # incompressible: 16 pages of 4 KiB a segment
        self.assertEqual(e3_segments, 242435)
        for pad, max_mem, under_0137 in PADS:
            with self.subTest(pad=pad):
                count = segments(run(self.executable, max_mem)[2])
                self.assertLessEqual(count, (1 << S_CSEG_BITS) - 1)
                self.assertGreaterEqual(count, e3_segments)      # 164,040 was not: the wall of 2026-12-10
                self.assertLess(under_0137, e3_segments)
                self.assertEqual(count, {'pad1': 854376, 'pad2': 1421261}[pad])

    def test_the_pool_reservation_fits_the_kernel_map(self):
        """The pool is a kmem claim at init. The claims of the zones and kmem_io come out of the same window."""
        for gb, rows in UNITS.items():
            for max_mem_mib in rows:
                max_mem = max_mem_mib * MIB
                with self.subTest(gb=gb, max_mem_mib=max_mem_mib):
                    reserved = claim(run(self.executable, max_mem)[2])
                    needed, window = reserved + ZONES_VA + KMEM_IO, KMEM_WINDOW
                    self.assertLessEqual(needed, window,
                                         f'{max_mem_mib} MiB managed: the pool reserves {reserved / GiB:.2f} GiB'
                                         f' for the compressor; with the zones and kmem_io {needed / GiB:.2f} GiB'
                                         f' in a window of at most {window / GiB:.2f} GiB: kmem_range_init would panic')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', type=Path, nargs='?',
                        help='read-only XNU source through k27 0136, or one that already carries k27 0137 and the pool patch')
    parser.add_argument('--sanitize', action='store_true', help='build with ASan and UBSan')
    args = parser.parse_args()
    sanitizers = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if args.sanitize else []
    with tempfile.TemporaryDirectory(prefix='piano-vm-budget-') as scratch:
        workspace = Path(scratch)
        xnu = args.xnu.resolve(strict=True) if args.xnu else None
        files = patched_files(xnu, workspace / 'tree')
        BudgetTests.files = files
        BudgetTests.xnu = xnu is not None
        BudgetTests.executable = compile_harness(workspace / 'harness', files, sanitizers,
                                                 pin(files[COMPRESSOR]) if xnu else PIN_BLOCK)
        unittest.main(argv=[__file__], verbosity=2)


if __name__ == '__main__':
    main()
