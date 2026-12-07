#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Test the memory budgets of k27 0137 (shares of the memory the VM manages) at 8, 12, 16 and 24 GB.

The patch's own code runs: its header vm/piano_vm_budget.h as it is, and the two places that use it (k27 0124's idle
compressor budget in vm_pageout.c and the compressor pool in vm_compressor.c) taken from the patched source, applied
either to a fixture or, with --xnu, to a read-only XNU source tree through k27 0136.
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
HEADER = Path('osfmk/vm/piano_vm_budget.h')
PAGEOUT = Path('osfmk/vm/vm_pageout.c')
COMPRESSOR = Path('osfmk/vm/vm_compressor.c')
MIB = 1 << 20

# What each unit's kernel manages (max_mem), in MiB: today's fixed row, then the probed window without and with the
# FD rows that become boot-services data (patches/k27/README.md, the row of 0137).
UNITS = {
    8: (5116, 6664, 7264),
    12: (9212, 10760, 11360),
    16: (13308, 14856, 15456),
    24: (13308, 23048, 23648),    # today the 24 GB unit boots the 16g row
}
REFERENCE_MIB = 13308             # the 16g window the absolute budgets were tuned on (hw.memsize 13954449408)
TARGET_MIB, CAP_MIB, POOL_MIB, POOL_MIN = 3200, 1024, 6144, 2 << 30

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
	if (argc != 6) {
		return 2;
	}
	max_mem = strtoull(argv[1], NULL, 10);
	page_shift = (unsigned int)atoi(argv[2]);
	piano_vm_budget = atoi(argv[3]) != 0;
	used = strtoul(argv[4], NULL, 10);
	compressed = strtoul(argv[5], NULL, 10);
	vm_page_wire_count = used;
	vm_page_compressor_count = compressed;
	vm_compression_limit = 0;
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


# The rest of vm_compressor_set_size()'s pool decision below k27 0137's hunk (XNU's own ladder; fixture mode only).
COMPRESSOR_TAIL = '''\t\t} else if (max_mem <= (32ULL * 1024ULL * 1024ULL * 1024ULL)) {
\t\t\tcompressor_pool_size = 4ULL * max_mem;
\t\t} else {
\t\t\tcompressor_pool_size = 2ULL * max_mem;
\t\t}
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
    """{path: text} of the three files as k27 0137 leaves them."""
    text = PATCH.read_text()
    sections = re.split(r'(?m)^diff --git ', text)[1:]
    files = {}
    for section in sections:
        first = section.split('\n', 1)[0]
        name = Path(first.split(' b/', 1)[1])
        if name == HEADER:
            files[name] = ''.join(line[1:] for line in section.splitlines(keepends=True)
                                  if line.startswith('+') and not line.startswith('+++'))
            continue
        target = workspace / name
        target.parent.mkdir(parents=True, exist_ok=True)
        if xnu:
            target.write_bytes((xnu / name).read_bytes())
        else:
            # the pre-image of each hunk, stitched: enough for git apply, which places them by context
            target.write_text(pre_image(section, COMPRESSOR_TAIL if name == COMPRESSOR else None))
    subprocess.run(['git', '--git-dir=/dev/null', 'apply', '--whitespace=error-all', PATCH],
                   cwd=workspace, check=True)
    for name in (PAGEOUT, COMPRESSOR):
        files[name] = (workspace / name).read_text()
    return files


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


def pool(compressor):
    """vm_compressor_set_size()'s `if (vm_compression_limit == 0)` block, braces balanced."""
    text = compressor
    start = text.index('\tif (vm_compression_limit == 0) {\n\t\tif (piano_vm_budget) {')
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


def compile_harness(workspace, files, sanitizers):
    workspace.mkdir()
    (workspace / HEADER.name).write_text(files[HEADER])
    (workspace / 'pageout_part.h').write_text(budgeted(files[PAGEOUT]))
    (workspace / 'compressor_part.h').write_text(pool(files[COMPRESSOR]))
    (workspace / 'test.c').write_text(HARNESS)
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', *sanitizers,
                    'test.c', '-o', 'test'], cwd=workspace, check=True)
    return workspace / 'test'


def run(executable, max_mem, budget=1, used=0, compressed=0, shift=12):
    out = subprocess.check_output([executable, str(max_mem), str(shift), str(budget), str(used), str(compressed)],
                                  text=True)
    return tuple(int(value) for value in out.split())


class BudgetTests(unittest.TestCase):
    executable = None
    xnu = False

    def test_the_16g_unit_keeps_todays_numbers(self):
        """The regression identity: at the 16g window every budget is the value it had as a constant."""
        max_mem = REFERENCE_MIB * MIB
        target, cap, pool_size, _ = run(self.executable, max_mem)
        self.assertEqual((target, cap), (TARGET_MIB * MIB >> 12, CAP_MIB * MIB >> 12))
        self.assertEqual(pool_size, 1572864 * 4096)            # vm_compression_limit's 6 GiB, to the byte
        self.assertEqual(run(self.executable, max_mem, budget=0)[:2], (target, cap))

    def test_every_unit_follows_its_managed_memory(self):
        for gb, rows in UNITS.items():
            for max_mem_mib in rows:
                max_mem = max_mem_mib * MIB
                with self.subTest(gb=gb, max_mem_mib=max_mem_mib):
                    target, cap, pool_size, _ = run(self.executable, max_mem)
                    self.assertEqual(target, max_mem * TARGET_MIB // (REFERENCE_MIB * 4096))
                    self.assertEqual(cap, max_mem * CAP_MIB // (REFERENCE_MIB * 4096))
                    expected_pool = max(max_mem * POOL_MIB // REFERENCE_MIB, POOL_MIN)
                    self.assertEqual(pool_size, expected_pool)
                    self.assertGreaterEqual(pool_size, POOL_MIN)

    def test_small_units_get_the_least_pool_and_large_ones_more(self):
        small = run(self.executable, 512 * MIB)
        self.assertEqual(small[2], POOL_MIN)
        self.assertEqual(small[0], 512 * MIB * TARGET_MIB // (REFERENCE_MIB * 4096))
        last = [0, 0, 0]
        for max_mem_mib in range(512, 32768, 257):
            now = list(run(self.executable, max_mem_mib * MIB)[:3])
            self.assertGreaterEqual(now, last)                  # monotone in the memory managed
            last = now
        self.assertEqual(run(self.executable, 1 << 50)[2], (1 << 50) * POOL_MIB // REFERENCE_MIB)   # no overflow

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
            scaled = 16 if max_mem <= 4 << 30 else 8 if max_mem <= 8 << 30 else 4 if max_mem <= 32 << 30 else 2
            self.assertEqual(ladder_pool, scaled * max_mem)      # XNU's own ladder, as before

    def test_the_patch_replaces_only_the_two_absolute_budgets(self):
        pageout = self.files[PAGEOUT]
        self.assertIn('#include <vm/piano_vm_budget.h>', pageout)
        self.assertIn('TUNABLE(bool, piano_vm_budget, "piano-vm-budget", true);', pageout)
        self.assertNotIn('(uint64_t)PIANO_IDLE_COMPRESS_TARGET_MIB << 20) >> PAGE_SHIFT):\n\t\treturn 0;',
                         pageout)
        pool_block = pool(self.files[COMPRESSOR])
        self.assertTrue(pool_block.startswith('\tif (vm_compression_limit == 0) {\n\t\tif (piano_vm_budget) {\n'))
        self.assertEqual(pool_block.count('compressor_pool_size = piano_vm_compressor_pool_default(max_mem);'), 1)
        self.assertEqual(pool_block.rstrip().endswith('compressor_pool_size = 2ULL * max_mem;\n\t\t}\n\t}'), True)
        if self.xnu:                                            # outside the patch's context: the real file only
            self.assertIn('if (vm_compression_limit) {\n\t\tcompressor_pool_size = ptoa_64(vm_compression_limit);\n\t}',
                          self.files[COMPRESSOR])                 # a boot-argument pin still wins

    def test_the_header_states_the_reference_and_the_shares(self):
        header = self.files[HEADER]
        self.assertIn('#define PIANO_VM_BUDGET_REFERENCE_MIB 13308ull', header)
        self.assertEqual(REFERENCE_MIB * MIB, 13954449408)
        self.assertEqual(re.findall(r'#include <([^>]+)>', header), ['stdint.h'])   # no kernel header
        for name, value in (('IDLE_COMPRESS_TARGET_MIB', TARGET_MIB), ('IDLE_COMPRESS_CAP_MIB', CAP_MIB),
                            ('COMPRESSOR_POOL_MIB', POOL_MIB)):
            self.assertIn(f'#define PIANO_VM_BUDGET_{name} {value}ull', header)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', type=Path, nargs='?', help='read-only XNU source through k27 0136')
    parser.add_argument('--sanitize', action='store_true', help='build with ASan and UBSan')
    args = parser.parse_args()
    sanitizers = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if args.sanitize else []
    with tempfile.TemporaryDirectory(prefix='piano-vm-budget-') as scratch:
        workspace = Path(scratch)
        files = patched_files(args.xnu.resolve(strict=True) if args.xnu else None, workspace / 'tree')
        BudgetTests.files = files
        BudgetTests.xnu = args.xnu is not None
        BudgetTests.executable = compile_harness(workspace / 'harness', files, sanitizers)
        unittest.main(argv=[__file__], verbosity=2)


if __name__ == '__main__':
    main()
