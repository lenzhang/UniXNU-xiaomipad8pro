#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Test the 16 KiB pages of 64-bit processes on the 4 KiB kernel (k27 0215 to 0223, 0242) with the kernel's own code.

The functions the patches add or change are cut out of the patched tree and compiled for the host under ASan and UBSan:
what a fault locks (user-pages/test_fault_range.c), what lies behind an object's or a file's end and copies between maps
(user-pages/test_page_ends.c), madvise, mincore, the counts of pages and contiguous device memory
(user-pages/test_user_calls.c). Each has a control: the same test must fail with the line of before the patch. The page
sizes the kernel gives out and the units of its page counts are read from the sources.

    test-k27-user-pages.py [--xnu TREE] [unittest arguments]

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

NEEDED = ['bsd/kern/kern_mman.c', 'bsd/kern/kern_sysctl.c', 'bsd/kern/mach_loader.c', 'bsd/kern/ubc_subr.c', 'bsd/kern/sysv_shm.c',
          'bsd/vfs/vfs_cluster.c', 'bsd/vm/vm_unix.c', 'bsd/vm/vnode_pager.c', 'osfmk/arm/arm_init.c', 'osfmk/arm/commpage/commpage.c', 'osfmk/kern/host.c',
          'osfmk/ipc/ipc_kmsg.c', 'osfmk/mach/vm_param.h', 'osfmk/vm/vm_fault.c', 'osfmk/vm/vm_map.c', 'osfmk/vm/vm_map.h',
          'osfmk/vm/vm_map_store.c', 'osfmk/vm/vm_object.c', 'osfmk/vm/vm_shared_region.c']


def once(text, old, new):
    """The text with `old`, which it holds exactly once, replaced: a control's line of before the patch."""
    if text.count(old) != 1:
        raise ValueError(f'{text.count(old)} times in the source: {old!r}')
    return text.replace(old, new)


class UserPages(unittest.TestCase):
    xnu = None

    def source(self, path):
        return (self.xnu / path).read_text()

    def function(self, path, name):
        """A function's definition, from its return type to the closing brace."""
        found = re.findall(r'^[^\n#/{};]*\n(?:kern_return_t\n)?' + name + r'\([^;{]*?\)\n\{\n.*?^\}\n', self.source(path), re.M | re.S)
        self.assertEqual(len(found), 1, f'{name} in {path}')
        return found[0]

    def run_c(self, test, headers):
        """True when the test passes; a compiler error is an error of the test itself."""
        with tempfile.TemporaryDirectory(prefix='user-pages-') as scratch:
            for name, text in headers.items():
                (Path(scratch) / name).write_text(text)
            binary = Path(scratch) / 'test'
            subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-sanitize-recover=all', f'-I{scratch}', HERE / 'user-pages' / test,
                            '-o', binary], check=True)
            return subprocess.run([binary], capture_output=True).returncode == 0

    def test_a_fault_locks_one_kernel_page(self):
        lookup = self.source('osfmk/vm/vm_fault.c')
        lookup = lookup[lookup.index('\nvm_map_lookup_object_and_lock_entry('):]
        end = re.search(r'vm_map_range_sh_lock\(ctx, &tmp_map, vaddr,\s*(vaddr \+ [^,;]*), flags\);', lookup).group(1)
        text = 'static inline uint64_t lock_end(uint64_t vaddr, uint64_t fault_page_mask) { (void)fault_page_mask; return %s; }\n'
        self.assertTrue(self.run_c('test_fault_range.c', {'range.h': text % end}))
        self.assertFalse(self.run_c('test_fault_range.c', {'range.h': text % 'vaddr + 16384'}))

    def test_ends_of_objects_files_and_copies(self):
        fill = self.function('osfmk/vm/vm_map.c', 'vm_map_enter_fill_last_page')
        after = self.function('bsd/vm/vnode_pager.c', 'vnode_pagein_after_end')
        trim = self.function('osfmk/vm/vm_map.c', 'vm_map_copy_trim_to_target')
        run = lambda *parts: self.run_c('test_page_ends.c', {'ends.h': '\n'.join(parts)})
        clean = self.function('bsd/vfs/vfs_cluster.c', 'cluster_pageout_after_end')
        self.assertTrue(run(fill, after, clean, trim))
        self.assertFalse(run(once(fill, 'vm_object_set_size(object, end, end);',
                                  'vm_object_set_size(object, object->vo_size, object->vo_size);'), after, clean, trim))
        self.assertFalse(run(fill, once(after, 'f_offset < round_page_64(end) ||', 'true ||'), clean, trim))
        self.assertFalse(run(fill, after, once(clean, 'f_offset < page_end ?', 'false ?'), trim))
        self.assertFalse(run(fill, after, clean, once(trim, 'if (data_end < end) {', 'if (data_end < end && !size) {')))

    def test_the_callers_of_those(self):
        vm_map = self.source('osfmk/vm/vm_map.c')
        self.assertEqual(vm_map.count('vm_map_enter_fill_last_page(map, object,'), 1)
        self.assertEqual(vm_map.count('vm_map_copy_trim_to_target(copy, dst_map);'), 1)
        self.assertIn('size = VM_MAP_ROUND_PAGE(copy_map->size, MAX(PAGE_MASK, VM_MAP_PAGE_MASK(target_map)));', vm_map)
        self.assertIn('if (vnode_pagein_after_end(vp, f_offset + upl_offset, &error)) {', self.source('bsd/vm/vnode_pager.c'))
        pageout = self.function('bsd/vfs/vfs_cluster.c', 'cluster_pageout_ext')
        self.assertEqual(pageout.count('cluster_pageout_after_end('), 2)
        self.assertNotIn('f_offset >= filesize ||', pageout)
        self.assertIn('olastpgend = (osize + PAGE_MAX_MASK) & ~(off_t)PAGE_MAX_MASK;', self.source('bsd/kern/ubc_subr.c'))
        self.assertIn('object->vo_size + PAGE_MAX_SIZE - PAGE_SIZE;', self.source('osfmk/vm/vm_object.c'))
        self.assertIn('vm_map_trunc_page(copy->offset, VM_MAP_PAGE_MASK(map)) != copy->offset', self.source('osfmk/ipc/ipc_kmsg.c'))
        self.assertIn('total_size = vm_map_round_page(total_size, vm_map_page_mask(current_map()));', self.source('bsd/kern/sysv_shm.c'))

    def test_calls_of_a_process(self):
        param = self.source('osfmk/mach/vm_param.h')
        macros = param[param.index('#define VM_USER_PAGES(count)'):param.index('#include <kern/debug.h>',
                                                                              param.index('#define VM_USER_PAGES(count)'))]
        mman, fault = 'bsd/kern/kern_mman.c', 'osfmk/vm/vm_fault.c'
        advise, check, mincore = (self.function(mman, f) for f in ('madvise_sanitize', 'mincore_sanitize', 'mincore'))
        end = self.function(fault, 'vm_fault_block_to_object_end')
        found = re.findall(r'^\t\} else (\{\n\t\tvm_map_offset_t laddr, ldelta, hdelta;\n.*?^\t\}\n)', self.source(fault), re.M | re.S)
        self.assertEqual(len(found), 1, 'the branch of vm_fault_internal() that maps a block')
        block = found[0]
        self.assertEqual(block.count('pmap_map_block_addr('), 1)

        def run(advise=advise, mincore=mincore, end=end, block=block):
            return self.run_c('test_user_calls.c', {'calls.h': '\n'.join((macros, advise, check, mincore, end)), 'block.h': block})
        self.assertTrue(run())
        self.assertFalse(run(advise=once(advise, 'MIN(vm_map_page_mask(user_map), PAGE_MASK)', 'vm_map_page_mask(user_map)')))
        kernel_pages = once(once(mincore, 'effective_page_shift = vm_map_page_shift(map);', 'effective_page_shift = PAGE_SHIFT;'),
                            'effective_page_size = vm_map_page_size(map);', 'effective_page_size = PAGE_SIZE;')
        self.assertFalse(run(mincore=kernel_pages))
        self.assertFalse(run(end=once(end, 'MIN(*length, object_size - offset)', '*length')))    # up to the entry's end
        # Behind the object: its neighbour's memory mapped; nothing mapped and no error, a fault without end; the error not heard.
        refused = 'return KERN_MEMORY_ERROR;'
        self.assertFalse(run(end=once(end, refused, 'return KERN_SUCCESS;')))
        self.assertFalse(run(end=once(end, refused, '{ *length = 0; return KERN_SUCCESS; }')))
        self.assertFalse(run(block=once(block, """if (kr != KERN_SUCCESS) {
			goto cleanup;
		}

		if (!object->pager_created &&""", 'if (!object->pager_created &&')))

    def test_the_page_sizes_given_out(self):
        loader = self.source('bsd/kern/mach_loader.c')
        region = self.source('osfmk/vm/vm_shared_region.c')
        commpage = self.source('osfmk/arm/commpage/commpage.c')
        for name, text in (('mach_loader.c', loader), ('vm_shared_region.c', region)):
            self.assertIn('vm_map_pageshift = SIXTEENK_PAGE_SHIFT;', text, name)
            self.assertNotIn('!defined(APPLE_ARM64_ARCH_FAMILY) && !__ARM_16K_PG__', text, name)
        self.assertRegex(self.source('osfmk/arm/arm_init.c'), r'page_shift_user32 = PAGE_MAX_SHIFT;')
        for word, value in (('USER_PAGE_SHIFT_64_LEGACY', 'SIXTEENK_PAGE_SHIFT'), ('USER_PAGE_SHIFT_64', 'SIXTEENK_PAGE_SHIFT'),
                            ('KERNEL_PAGE_SHIFT_LEGACY', 'PAGE_MAX_SHIFT'), ('KERNEL_PAGE_SHIFT', 'PAGE_MAX_SHIFT')):
            self.assertEqual(re.findall(r'\(_COMM_PAGE_' + word + r' \+ \w+\)\) = \(uint8_t\) (\w+);', commpage), [value], word)
        for path in ('bsd/kern/mach_loader.c', 'osfmk/vm/vm_map.c', 'osfmk/vm/vm_map.h'):
            self.assertNotIn('piano_user_align16', self.source(path), path)      # 0091, which 0216 replaces
        store = self.function('osfmk/vm/vm_map_store.c', 'vm_map_store_find_space_random')
        self.assertIn('address = (address + mask) & ~mask;', store)              # and what stays of it

    def test_counts_of_pages_are_in_user_pages(self):
        """No count of the kernel's pages leaves through vm.*; a tool multiplies them by hw.pagesize."""
        unix, control = self.source('bsd/vm/vm_unix.c'), self.source('bsd/kern/kern_sysctl.c')
        raw = re.compile(r'SYSCTL_(?:U?INT|QUAD|SCALABLE_COUNTER)\(_vm(?:_compressor)?,(?: OID_AUTO,)? '
                         r'((?:vm_)?pages?_\w*count\w*|pages|pages_\w+)\b')
        # Totals of pages ever taken and the background queue: nothing sizes memory by them, and upstream left them too.
        allowed = {'lopage_free_count', 'pages_deactivated_behind', 'vm_page_background_count', 'vm_page_background_promoted_count',
                   'vm_page_background_internal_count', 'vm_page_background_external_count', 'pages_grabbed', 'pages_grabbed_upl',
                   'pages_grabbed_iopl', 'pages_grabbed_kern'}
        self.assertEqual(set(raw.findall(unix) + raw.findall(control)) - allowed, set())
        for name in ('page_wire_count', 'page_stolen_count', 'page_swapped_count', 'page_free_count', 'pages', 'pages_excluded'):
            self.assertEqual(len(re.findall(r'SYSCTL_USER_PAGES\(_vm, ' + name + r', ', unix)), 1, name)
        self.assertRegex(unix, r'SYSCTL_PROC\(_vm, OID_AUTO, vm_page_internal_count,[^;]*sysctl_user_pages_counter')

    def test_signatures_are_hashed_on_six_threads(self):
        text = self.source('bsd/kern/ubc_subr.c')
        self.assertEqual(text.count('TUNABLE(uint32_t, cs_native4k_threads, "cs-native4k-threads", 6);'), 1)
        self.assertEqual(text.count('TUNABLE(uint32_t, cs_native4k_skip, "cs-native4k-skip", 0);'), 1)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--xnu', type=Path)
    args, remaining = parser.parse_known_args()
    with tempfile.TemporaryDirectory(prefix='user-pages-xnu-') as temporary:
        UserPages.xnu = k27_xnu_input.resolve_xnu(args.xnu, NEEDED, temporary)
        if UserPages.xnu is None:
            print('SKIP: no patched XNU tree and no local mirror to stage one from')
            sys.exit(0)
        unittest.main(argv=[__file__, *remaining])
