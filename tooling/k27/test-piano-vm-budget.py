#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Test the memory budgets of k27 0137 (shares of the memory the VM manages) at 8, 12, 16 and 24 GB.

The patches' own code runs: the header vm/piano_vm_budget.h as the series leaves it, and k27 0124's idle compressor
budget in vm_pageout.c taken from the patched source, applied either to a fixture or, with an XNU source tree, to copies
of its files: a tree through k27 0136, or one that already carries the series. The compressor's pool, which k27 0146 had
in the same header, is XNU's own again and fitted to the kernel VA (k27 0188): test-piano-swap.py.
"""

import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

REPO = Path(__file__).resolve().parents[2]
PATCH = REPO / 'patches/k27/0137-k27-memory-budgets-shares-of-managed-memory.patch'
HEADER_PATCHES = [next((REPO / 'patches/k27').glob(f'{n}-k27-*.patch')) for n in ('0146', '0188')]    # what follows in the header
HEADER = Path('osfmk/vm/piano_vm_budget.h')
PAGEOUT = Path('osfmk/vm/vm_pageout.c')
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
TARGET_MIB, CAP_MIB = 3200, 1024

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
	printf("%llu %llu %zu\n",
	    (unsigned long long)vm_pageout_idle_compress_target(),
	    (unsigned long long)vm_pageout_idle_compress_cap(),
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


def pre_image(section):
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
    return ''.join(old)


def patched_files(xnu, workspace):
    """{path: text} of the header and vm_pageout.c as the series leaves them."""
    if xnu and (xnu / HEADER).is_file() and 'piano_vm_compressor_pool_floor' in (xnu / HEADER).read_text():
        return {name: (xnu / name).read_text() for name in (HEADER, PAGEOUT)}      # the tree carries them all
    target = workspace / PAGEOUT
    target.parent.mkdir(parents=True, exist_ok=True)
    if xnu:
        target.write_bytes((xnu / PAGEOUT).read_bytes())
    else:
        # the pre-image of 0137's hunks, stitched: enough for git apply, which places them by context
        section = next(part for part in re.split(r'(?m)^diff --git ', PATCH.read_text())[1:]
                       if part.split('\n', 1)[0].endswith(f' b/{PAGEOUT}'))
        target.write_text(pre_image(section))
    apply = ['git', '--git-dir=/dev/null', 'apply', '--whitespace=error-all', f'--include={HEADER}']
    subprocess.run([*apply, f'--include={PAGEOUT}', PATCH], cwd=workspace, check=True, env=GIT_ENV)
    for patch in HEADER_PATCHES:
        subprocess.run([*apply, patch], cwd=workspace, check=True, env=GIT_ENV)
    return {name: (workspace / name).read_text() for name in (HEADER, PAGEOUT)}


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


def compile_harness(workspace, files, sanitizers):
    workspace.mkdir()
    (workspace / HEADER.name).write_text(files[HEADER])
    (workspace / 'pageout_part.h').write_text(budgeted(files[PAGEOUT]))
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

    def test_the_16g_unit_keeps_todays_numbers(self):
        """The regression identity: at the 16g window the idle compressor's budgets are the values they had as constants."""
        max_mem = REFERENCE_MIB * MIB
        target, cap, _ = run(self.executable, max_mem)
        self.assertEqual((target, cap), (TARGET_MIB * MIB >> 12, CAP_MIB * MIB >> 12))
        self.assertEqual(run(self.executable, max_mem, budget=0)[:2], (target, cap))

    def test_every_unit_follows_its_managed_memory(self):
        for gb, rows in UNITS.items():
            for max_mem_mib in rows:
                max_mem = max_mem_mib * MIB
                with self.subTest(gb=gb, max_mem_mib=max_mem_mib):
                    target, cap, _ = run(self.executable, max_mem)
                    self.assertEqual(target, max_mem * TARGET_MIB // (REFERENCE_MIB * 4096))
                    self.assertEqual(cap, max_mem * CAP_MIB // (REFERENCE_MIB * 4096))

    def test_the_idle_compressor_budget_uses_the_scaled_target_and_cap(self):
        max_mem = UNITS[24][2] * MIB
        target, cap, _ = run(self.executable, max_mem)
        self.assertGreater(target, TARGET_MIB * MIB >> 12)
        # Not past the target: no work. Past it: the chunk, minus what the pool holds beyond the cap.
        self.assertEqual(run(self.executable, max_mem, used=target, compressed=0)[2], 0)
        self.assertEqual(run(self.executable, max_mem, used=target + 1, compressed=0)[2], 4096)
        self.assertEqual(run(self.executable, max_mem, used=target + 1, compressed=cap - 1000)[2], 1000)
        self.assertEqual(run(self.executable, max_mem, used=target + 1, compressed=cap)[2], 0)

    def test_the_switch_is_the_course_before_the_patch(self):
        for gb, rows in UNITS.items():
            max_mem = rows[-1] * MIB
            fixed_target, fixed_cap, _ = run(self.executable, max_mem, budget=0)
            self.assertEqual((fixed_target, fixed_cap), (TARGET_MIB * MIB >> 12, CAP_MIB * MIB >> 12))

    def test_the_patches_replace_only_the_idle_budgets(self):
        pageout = self.files[PAGEOUT]
        self.assertIn('#include <vm/piano_vm_budget.h>', pageout)
        self.assertIn('TUNABLE(bool, piano_vm_budget, "piano-vm-budget", true);', pageout)
        self.assertNotIn('(uint64_t)PIANO_IDLE_COMPRESS_TARGET_MIB << 20) >> PAGE_SHIFT):\n\t\treturn 0;',
                         pageout)

    def test_the_header_states_the_reference_the_idle_shares_and_the_pools_floor(self):
        header = self.files[HEADER]
        self.assertIn('#define PIANO_VM_BUDGET_REFERENCE_MIB 13308ull', header)
        self.assertEqual(REFERENCE_MIB * MIB, 13954449408)
        self.assertEqual(re.findall(r'#include <([^>]+)>', header), ['stdint.h'])   # no kernel header
        for name, value in (('IDLE_COMPRESS_TARGET_MIB', TARGET_MIB), ('IDLE_COMPRESS_CAP_MIB', CAP_MIB)):
            self.assertIn(f'#define PIANO_VM_BUDGET_{name} {value}ull', header)
        self.assertNotIn('piano_vm_compressor_pool_default', header)
        self.assertIn('piano_vm_compressor_pool_floor(uint64_t max_mem)\n{\n\treturn max_mem;\n}\n', header)
        for gone in ('COMPRESSOR_POOL', '6144', '2^51'):          # the share and its floor
            self.assertNotIn(gone, header)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', type=Path, nargs='?',
                        help='read-only XNU source through k27 0136, or one that carries the series')
    parser.add_argument('--sanitize', action='store_true', help='build with ASan and UBSan')
    args = parser.parse_args()
    sanitizers = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if args.sanitize else []
    with tempfile.TemporaryDirectory(prefix='piano-vm-budget-') as scratch:
        workspace = Path(scratch)
        xnu = args.xnu.resolve(strict=True) if args.xnu else None
        files = patched_files(xnu, workspace / 'tree')
        BudgetTests.files = files
        BudgetTests.executable = compile_harness(workspace / 'harness', files, sanitizers)
        unittest.main(argv=[__file__], verbosity=2)


if __name__ == '__main__':
    main()
