#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Test encrypted swap, its budget and the compressor's sizing (k27 0197 to 0200) with the kernel's own code.

The options come from the tree's config/MASTER files as XNU's config tool reads them, and the C of the tree is built
with them: osfmk/vm/vm_compressor_backing_store.c as a whole (piano-swap/test_swap_backing.c), the compressor's claim on
the kernel VA with its caller in vm_kern.c (piano-swap/test_compressor_claim.c), vm_page_free_reserve(), and the policy
header with its upstream test (piano-swap/test_vm_compressor_kva.c). The disk, the clock and the cipher are stand-ins.

    test-piano-swap.py [--xnu TREE] [unittest arguments]

TREE: a patched XNU source tree; by default the files needed are staged from the local mirror (k27_xnu_input.py).
"""

import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import k27_xnu_input  # noqa: E402

VM = 'osfmk/vm/'
REAL_HEADERS = ('vm/vm_compressor_xnu.h', 'vm/vm_compressor_internal.h', 'vm/vm_compressor_backing_store_xnu.h',
                'kern/queue.h')
NEEDED = ['config/MASTER', 'config/MASTER.arm64.bcm2837', 'config/MASTER.arm64.MacOSX', 'bsd/vm/vm_unix.c',
          VM + 'vm_compressor.c', VM + 'vm_compressor_backing_store.c', VM + 'vm_compressor_backing_store_internal.h',
          VM + 'vm_kern.c', VM + 'vm_pageout.c', VM + 'piano_vm_budget.h', VM + 'vm_compressor_kva_policy.h',
          *(f'osfmk/{name}' for name in REAL_HEADERS)]
KIB, MIB, GIB, PAGE = 1 << 10, 1 << 20, 1 << 30, 4096
SEG_BUF, SEG_ALLOC = 64 * KIB, 64 * KIB + PAGE

# What each unit's kernel manages, in bytes: the two pads as they boot, and the README's table of the row of 0137.
PAD1, PAD2 = 14872989696, 24741318656
UNITS = [mib * MIB for mib in (5116, 6664, 7264, 9212, 10760, 11360, 13308, 14856, 15456, 23048, 23648)] + [PAD1, PAD2]

# The kernel map's window after k27 0142 and the claims beside the compressor's: the model of kmem-window-check.c.
WINDOW = ((0xfffffffbffffffff & 0xffffffffc0000000) - 32 * KIB) - (0xfffffff000000000 + 8 * MIB) - 512 * PAGE


def other_claims(max_mem):
    """Every claim but the compressor's and kmem_io (which kmem_add_extra_claims() adds itself)."""
    def pages(size):
        return (size + PAGE - 1) & ~(PAGE - 1)
    zones = min(max(max_mem // 4 + max_mem // 8, 120586240), max_mem // 2, 8 * GIB) & ~(PAGE - 1)
    return (12 * GIB + pages(12 * GIB // PAGE * 64) + 128 * KIB + pages(zones // 128)       # zones, zone_meta
            + 33 * (MIB + 2 * PAGE) + pages((16384 + 8192 + 2048) * 512)                    # bsd_pageable, bufferhdr
            + (128 if max_mem < 16 * GIB else 256) * MIB + 40 * MIB)                        # mb, the ipc maps


def groups_of(text):
    return {m.group(1): m.group(2).split() for m in re.finditer(r'(?m)^#\s+(\w+)\s*=\s*\[([^\]]*)\]', text)}


def options(tree, config='DEVELOPMENT'):
    """{macro: value or None} that XNU's config tool gives the port's kernel configuration."""
    lines, stack = [], []
    for line in (tree / 'config/MASTER.arm64.bcm2837').read_text().splitlines():
        directive = re.match(r'#(if|ifdef|ifndef|else|endif)\b', line)
        if directive:                       # every symbol of the file's conditionals is undefined in this build
            word = directive.group(1)
            if word == 'endif':
                stack.pop()
            elif word == 'else':
                stack[-1] = not stack[-1]
            else:
                stack.append(word == 'ifndef' or '!' in line)
        elif all(stack):
            lines.append(line)
    groups, tags = groups_of('\n'.join(lines)), set()

    def expand(name):
        for word in groups[name]:
            if word in groups:
                expand(word)
            else:
                tags.add(word)
    expand(config)
    out = {}
    for line in (tree / 'config/MASTER').read_text().splitlines() + lines:
        option = re.match(r'options\s+(\w+)(?:\s*=\s*("[^"]*"|\S+))?[^#]*(?:#.*?<([^>]*)>)?', line)
        if not option:
            continue
        name, value, selector = option.groups()
        if not selector or any(all((tag[1:] not in tags) if tag.startswith('!') else tag in tags
                                   for tag in alternative.split(','))
                               for alternative in selector.replace(' ', '').split('|')):
            out[name] = value.strip('"') if value else None
    return out


def function(text, head):
    """One function of a kernel file, from its head to the brace that closes it at column 0."""
    start = text.index(head)
    return text[start:text.index('\n}\n', start) + 3]


class SwapTest(unittest.TestCase):
    xnu = scratch = None
    binaries = {}

    def read(self, path):
        return (self.xnu / path).read_text()

    def flags(self):
        wanted = ('CONFIG_JETSAM', 'CONFIG_FREEZE', 'ENCRYPTED_SWAP', 'CONFIG_THREAD_GROUPS', 'HIBERNATION')
        return [f'-D{name}=1' for name in options(self.xnu) if name in wanted]

    def build(self, source, parts=None, extra=()):
        """The test program SOURCE of piano-swap/, built once, with PARTS ({file name: text}) beside it."""
        if source in self.binaries:
            return self.binaries[source]
        out = self.scratch / Path(source).stem
        stubs = out / 'stubs'
        stubs.mkdir(parents=True)
        for name, text in (parts or {}).items():
            (out / name).write_text(text)
        texts = [self.read(VM + 'vm_compressor_backing_store.c'), self.read(VM + 'vm_compressor_backing_store_internal.h'),
                 *(self.read(f'osfmk/{name}') for name in REAL_HEADERS)]
        host = ('stdbool.h', 'stdint.h', 'string.h', 'sys/cdefs.h')
        for name in {n for text in texts for n in re.findall(r'#\s*include <([^>]+)>', text)} - set(host):
            (stubs / name).parent.mkdir(parents=True, exist_ok=True)
            (stubs / name).write_text(self.read(f'osfmk/{name}') if name in REAL_HEADERS else '')
        (stubs / 'vm/piano_vm_budget.h').write_text(self.read(VM + 'piano_vm_budget.h'))
        binary = out / 'test'
        subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O1', '-Wall', '-Werror', '-Wno-unused-function',
                        '-Wno-unused-variable', '-Wno-unused-but-set-variable', '-Wno-c23-extensions',
                        '-Wno-unknown-warning-option', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-DMACH_KERNEL_PRIVATE', '-DXNU_KERNEL_PRIVATE', '-DKERNEL_PRIVATE', '-DXNU_TARGET_OS_OSX=1',
                        '-DDEVELOPMENT=1', '-DMACH_ASSERT=1', *self.flags(), *extra, '-I', HERE / 'piano-swap', '-I', out,
                        '-I', self.xnu / 'osfmk/vm', '-I', stubs, HERE / 'piano-swap' / source, '-o', binary], check=True)
        self.binaries[source] = binary
        return binary


class OptionsTests(SwapTest):
    def test_the_vm_options_are_a_macs(self):
        """VM_BASE is MASTER.arm64.MacOSX's, word for word."""
        mac = groups_of(self.read('config/MASTER.arm64.MacOSX'))['VM_BASE']
        port = groups_of(self.read('config/MASTER.arm64.bcm2837'))['VM_BASE']
        self.assertEqual([word for word in port if not word.startswith('VM_')],
                         [word for word in mac if not word.startswith('VM_')])

    def test_swap_encryption_is_built_and_the_ios_memory_options_are_not(self):
        built = options(self.xnu)
        for name in ('ENCRYPTED_SWAP', 'VM_PRESSURE_EVENTS', 'CONFIG_MEMORYSTATUS', 'CONFIG_DEFERRED_RECLAIM', 'CONFIG_CODE_DECRYPTION'):
            self.assertIn(name, built)
        for name in ('CONFIG_JETSAM', 'CONFIG_FREEZE', 'CONFIG_VPS_DYNAMIC_PRIO', 'CONFIG_PHANTOM_CACHE',
                     'CONFIG_SECLUDED_MEMORY', 'CHECK_CS_VALIDATION_BITMAP', 'CONFIG_MAP_RANGES'):
            self.assertNotIn(name, built)

    def test_nothing_switches_the_desktop_values_off(self):
        pageout = self.read(VM + 'vm_pageout.c')
        self.assertNotIn('piano-vm-pageout-balance', pageout)
        self.assertNotIn('piano-vm-4k-free-limits', pageout)

    def test_any_process_cannot_suspend_its_footprint(self):
        """k27 0200: vm.footprint_suspend is in DEBUG kernels only."""
        text = self.read('bsd/vm/vm_unix.c')
        guard = text.rindex('\n#if', 0, text.index('sysctl_vm_footprint_suspend SYSCTL_HANDLER_ARGS'))
        self.assertEqual(text[guard + 1:text.index('\n', guard + 1)], '#if __arm64__ && DEBUG')


class BackingStoreTests(SwapTest):
    """The kernel's swap files: piano-swap/test_swap_backing.c, one process a case."""

    def case(self, name):
        text = self.read(VM + 'vm_compressor.c')
        part = ''.join(function(text, head) for head in ('void\nc_seg_switch_state(', 'void\nc_seg_swapin_requeue(',
                                                         'int\nc_seg_swapin('))
        binary = self.build('test_swap_backing.c', {'compressor_part.h': part})
        result = subprocess.run([binary, name], capture_output=True, text=True, timeout=120)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_no_readable_page_reaches_the_disk_and_every_page_comes_back(self):
        self.case('protected')

    def test_equal_pages_are_not_equal_on_the_disk(self):
        self.case('tweak')

    def test_a_failed_write_leaves_the_segment_readable_in_memory(self):
        self.case('write-failure')

    def test_without_a_cipher_or_a_key_nothing_is_written(self):
        self.case('no-cipher')

    def test_the_files_grow_to_a_hundred(self):
        self.case('growth')

    def test_no_writable_volume_then_a_full_one_then_swap(self):
        self.case('no-backing')

    def test_files_are_reclaimed_and_their_segments_moved(self):
        self.case('reclaim')

    def test_nothing_is_written_before_launchd_enables_swap(self):
        self.case('not-enabled')

    def test_the_swapout_tier_follows_the_memory_left(self):
        self.case('pressure')


class CompressorClaimTests(SwapTest):
    """The pool and its claim on the kernel VA: piano-swap/test_compressor_claim.c."""

    def claim(self, max_mem, window=WINDOW, others=None, limit=0):
        text, kern = self.read(VM + 'vm_compressor.c'), self.read(VM + 'vm_kern.c')
        part = function(text, 'static void\nvm_compressor_set_size(void)\n{')
        if 'vm_compressor_fit_kva(vm_map_size_t avail_va)' in text:
            part = '#include "vm_compressor_kva_policy.h"\n' + part + function(text, 'vm_map_size_t\nvm_compressor_fit_kva(')
        files = re.findall(r'(?m)^#define VM_MAX_SWAP_FILE_NUM\s+(\d+)', self.read(VM + 'vm_compressor_backing_store.c'))[-1]
        binary = self.build('test_compressor_claim.c', {
            'claim_part.h': part, 'claim_kern_part.h': 'static ' + function(kern, 'void\nkmem_add_extra_claims(')},
            [f'-DVM_MAX_SWAP_FILE_NUM={files}ULL'])
        out = subprocess.run([binary, str(max_mem), str(window), str(other_claims(max_mem) if others is None else others),
                              str(limit)], capture_output=True, text=True)
        self.assertEqual(out.returncode, 0, out.stderr)
        return dict(zip(('segments', 'nearing', 'pages', 'size', 'pointers', 'data'), map(int, out.stdout.split())))

    @staticmethod
    def available(max_mem):
        return WINDOW - other_claims(max_mem) - GIB

    def test_the_upstream_policy_test(self):
        header = self.xnu / VM / 'vm_compressor_kva_policy.h'
        self.assertTrue(header.is_file())
        with tempfile.TemporaryDirectory(prefix='piano-kva-') as scratch:
            binary = Path(scratch) / 'test'
            subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I', header.parent,
                            HERE / 'piano-swap/test_vm_compressor_kva.c', '-o', binary], check=True)
            subprocess.run([binary], check=True)

    def test_the_pool_is_half_of_the_va_or_the_memory_managed(self):
        for max_mem in UNITS:
            with self.subTest(max_mem=max_mem):
                got, half = self.claim(max_mem), self.available(max_mem) // 2
                floor = max_mem // SEG_ALLOC
                self.assertGreaterEqual(got['segments'], floor)
                if got['segments'] > floor:
                    self.assertLessEqual(got['size'], half)
                    self.assertGreater(got['size'] + 2 * SEG_ALLOC, half)       # and nothing of the half is left over
                self.assertLess(got['segments'], 1 << 22)                       # c_slot_mapping.s_cseg
                self.assertEqual(got['nearing'], got['segments'] * 98 // 100)
                self.assertGreaterEqual(got['pages'], max_mem // PAGE)

    def test_the_two_pads(self):
        """The 16 GB unit's in-core pool grows; the 24 GB unit keeps the one the E3 climb (242,435 segments) needs."""
        pad1, pad2 = self.claim(PAD1), self.claim(PAD2)
        self.assertGreater(pad1['nearing'], PAD1 // SEG_ALLOC)
        self.assertEqual(pad2['segments'], 355315)
        self.assertGreater(pad2['nearing'], 242435)

    def test_the_volatile_data_disk_still_fits_the_data_range(self):
        """NativeRamBlock's budget on a volatile Data volume: a quarter of the memory managed, 256 MiB to 2 GiB."""
        for max_mem in UNITS:
            with self.subTest(max_mem=max_mem):
                self.assertGreater(self.claim(max_mem)['data'], min(max(max_mem // 4, 256 * MIB), 2 * GIB) * 3 // 2)

    def test_a_window_the_floor_does_not_fit_gets_half(self):
        others = other_claims(PAD2)
        window = others + GIB + PAD2                                            # the pool alone would take it all
        got = self.claim(PAD2, window=window, others=others)
        self.assertLessEqual(got['size'], PAD2 // 2)
        self.assertGreater(got['data'], 0)

    def test_the_boot_argument_still_pins_the_pool(self):
        self.assertEqual(self.claim(PAD1, limit=1572864)['segments'], 6 * GIB // SEG_ALLOC)


class ReserveTests(SwapTest):
    def test_the_reserves_have_the_bytes_of_a_16k_mac(self):
        """k27 0199: the compressor's reserve is 2 MiB and the three limits 4x their page counts, on 4 KiB pages."""
        pageout, header = self.read(VM + 'vm_pageout.c'), self.read(VM + 'vm_compressor_xnu.h')
        limits = header[header.index('#if !XNU_TARGET_OS_OSX\n#define COMPRESSOR_FREE_RESERVED_LIMIT'):]
        limits = limits[:limits.index('#endif /* !XNU_TARGET_OS_OSX */') + len('#endif')]
        program = r'''
#include <assert.h>
#include <stdbool.h>
#define XNU_TARGET_OS_OSX 1
#undef __arm64__
#define __arm64__ 1
static int PAGE_SHIFT;
static const bool piano_vm_4k_free_limits = true, VM_CONFIG_COMPRESSOR_IS_PRESENT = true;
#define VM_PAGE_FREE_RESERVED_LIMIT 1700
#define VM_PAGE_FREE_MIN_LIMIT 3500
#define VM_PAGE_FREE_TARGET_LIMIT 4000
#define VM_PAGE_FREE_MIN(n) (10 + (n) / 100)
#define VM_PAGE_FREE_TARGET(n) (15 + (n) / 80)
static struct { int vm_page_free_count_init; } vm_pageout_state;
static unsigned int vm_page_free_reserved, vm_page_free_min, vm_page_free_target, vm_page_throttle_limit;
''' + limits + '\nstatic void\n' + function(pageout, 'vm_page_free_reserve(\n\tint pages)\n{') + r'''
static void check(int shift, unsigned scale) {
    PAGE_SHIFT = shift;
    vm_page_free_reserved = 0;
    vm_pageout_state.vm_page_free_count_init = 3600000 / (shift == 14 ? 4 : 1);
    vm_page_free_reserve(5);
    assert(vm_page_free_reserved == 5 + 128 * scale);           /* 2 MiB and the five pages asked for */
    vm_page_free_reserve(100000);
    assert(vm_page_free_reserved == (1700 + 128) * scale);
    assert(vm_page_free_min <= 3500 * scale && vm_page_free_target <= 4000 * scale + 5);
}
int main(void) { check(12, 4); check(14, 1); }
'''
        with tempfile.TemporaryDirectory(prefix='piano-reserve-') as scratch:
            binary = Path(scratch) / 'test'
            subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-O1', '-fsanitize=undefined', '-fno-sanitize-recover=all',
                            '-x', 'c', '-', '-o', binary], input=program, text=True, check=True)
            subprocess.run([binary], check=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--xnu', type=Path)
    args, remaining = parser.parse_known_args()
    with tempfile.TemporaryDirectory(prefix='piano-swap-') as temporary:
        SwapTest.scratch = Path(temporary) / 'build'
        SwapTest.xnu = k27_xnu_input.resolve_xnu(args.xnu, NEEDED, temporary)
        if SwapTest.xnu is None:
            print('SKIP: no patched XNU tree and no local mirror to stage one from')
            sys.exit(0)
        unittest.main(argv=[__file__, *remaining])
