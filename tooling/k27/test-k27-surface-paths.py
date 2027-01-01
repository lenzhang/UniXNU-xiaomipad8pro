#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Test the shorter kernel paths of k27 0231 to 0236 with the kernel's own code.

The changed functions are cut out of the patched tree and run on the host: the sequence lock of the time accounts on
real CPUs (surface-paths/seqlock.c), pmap_enter_pte() over a model of eight CPUs with a TLB each (pmap.c), and the
choice between a spin and a sleep (delay.c). Each has controls: with one line changed the same test must fail.

    test-k27-surface-paths.py [--xnu TREE] [unittest arguments]

TREE: a patched XNU source tree; by default the files needed are staged from the local mirror (k27_xnu_input.py).
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile
import unittest

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import k27_xnu_input  # noqa: E402

NEEDED = ['osfmk/arm/cpuid.c', 'osfmk/arm/pmap/pmap.c', 'osfmk/arm64/cpu.c', 'osfmk/arm64/machine_routines.c', 'osfmk/arm64/pcb.c',
          'osfmk/arm64/proc_reg.h', 'osfmk/kern/recount.c', 'osfmk/vm/vm_fault.c', 'osfmk/vm/vm_object.c',
          'osfmk/vm/vm_object_internal.h', 'pexpert/pexpert/arm64/BCM2837.h']


def cut(text, start, end):
    if text.count(start) != 1:
        raise ValueError(f'{text.count(start)} times in the source: {start!r}')
    i = text.index(start)
    return text[i:text.index(end, i) + len(end)]


class SurfacePaths(unittest.TestCase):
    xnu = None

    def source(self, path):
        return (self.xnu / path).read_text()

    def passes(self, test, code, *arguments, sanitize=True):
        """True when the test passes; a compiler error is an error of the test itself."""
        with tempfile.TemporaryDirectory(prefix='surface-paths-') as scratch:
            (Path(scratch) / test).with_suffix('.h').write_text(code)
            binary = Path(scratch) / 'test'
            flags = ['-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if sanitize else ['-O2']
            subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', *flags, '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-Wno-format',
                            '-Wno-unused-but-set-variable', '-Wno-unused-variable', '-I', scratch, HERE / 'surface-paths' / test, '-o', binary], check=True)
            result = subprocess.run([binary, *arguments], capture_output=True, text=True, timeout=120)
            return result.returncode == 0, result.stdout.strip()

    def controls(self, test, code, changes, *arguments, workers=4, sanitize=True):
        """Each change of the code must make the test fail."""
        def one(change):
            self.assertIn(change[0], code)
            return change, self.passes(test, code.replace(*change, 1), *arguments, sanitize=sanitize)[0]
        with ThreadPoolExecutor(workers) as pool:
            for change, passed in pool.map(one, changes):
                self.assertFalse(passed, change)

    @unittest.skipUnless(platform.machine() == 'arm64', 'the barriers are those of arm64')
    def test_0234_sequence_lock(self):
        text = self.source('osfmk/kern/recount.c')
        code = cut(text, '// A simple sequence lock implementation.', 'static struct recount_track *\nrecount_update_start(')
        code = code[:code.rindex('OS_ALWAYS_INLINE')]
        self.assertNotIn('os_atomic_inc', code)
        passed, said = self.passes('seqlock.c', code, '2000', sanitize=False)
        print(said)
        self.assertTrue(passed, said)
        # one after the other: four CPUs each, and a mixed read is only seen on a CPU that runs
        self.controls('seqlock.c', code, [('__builtin_arm_dmb(DMB_ISHST);', ''),
                                          ('return os_atomic_load(lck, relaxed) == on_enter;', 'return on_enter || lck != NULL;'),
                                          ('os_atomic_load(lck, relaxed) + 1;', 'os_atomic_load(lck, relaxed) + 2;')], '1000', workers=1, sanitize=False)

    def test_0235_enter(self):
        text = self.source('osfmk/arm/pmap/pmap.c')
        code = cut(text, 'static inline bool\npiano_only_gains_write(', '\n}\n') + cut(text, 'pmap_enter_pte(pmap_t pmap, pt_entry_t *pte_p', '\n}\n')
        code = code.replace('\n}\npmap_enter_pte', '\n}\nstatic bool\npmap_enter_pte')
        passed, said = self.passes('pmap.c', code)
        print(said)
        self.assertTrue(passed, said)
        self.controls('pmap.c', code, [
            ('const pt_entry_t may_differ = ', 'const pt_entry_t may_differ = ARM_PTE_NX | '), ('&& !(new_pte & ARM_PTE_HINT)', ''),
            ('const pt_entry_t may_differ = ', 'const pt_entry_t may_differ = 0x0000fffffffff000ull | '),
            ('(old_pte & ARM_PTE_APMASK) == pt_attr_leaf_ro(pt_attr) && (new_pte & ARM_PTE_APMASK) == pt_attr_leaf_rw(pt_attr)', 'pt_attr != 0'),
            ('pmap->type == PMAP_TYPE_USER', 'true'), ('!((*old_pte | new_pte) & ARM_PTE_WIRED)', 'true'),
            ('if (success && *old_pte == new_pte && piano_own', 'if (false && piano_own'),
            ('} else if (piano_own && !pte_is_valid(*old_pte)) {', '} else if (piano_own) {')])

    def test_0235_protect_and_fast_fault(self):
        """The flush of a range is left out only without an entry, and the fast fault forgets before it reports success."""
        text = self.source('osfmk/arm/pmap/pmap.c')
        protect = cut(text, 'MARK_AS_PMAP_TEXT vm_map_address_t\npmap_protect_options_internal(', '\n}\n')
        self.assertEqual(protect.count('piano_mapped'), 3)
        skip, set_, test = (protect.index(x) for x in ('ARM_PTE_IS_COMPRESSED(spte, pte_p)', 'piano_mapped = true;', 'if (piano_mapped) {'))
        self.assertTrue(skip < set_ < protect.index('pvh_lock(pai)') < test)
        self.assertIn('PMAP_UPDATE_TLBS(pmap, start, va', protect[test:])
        fast = cut(text, 'arm_fast_fault_internal(\n\tpmap_t pmap,\n\tvm_map_address_t va,\n\tvm_prot_t fault_type,\n\t__unused bool was_af_fault', '\n}\n')
        enough = fast.index('result = KERN_SUCCESS;\n\t\t\t\t/* k27 0235')
        self.assertLess(enough, fast.index('piano_forget_here(pmap, va & ~(pmap_page_size - 1));'))
        local = cut(text, 'static inline void\npiano_forget_here(', '\n}\n')
        self.assertIn('"dsb nshst\\n" "tlbi vale1, %0\\n" "dsb nsh\\n" "isb"', local)

    def test_0232_delay(self):
        code = cut(self.source('osfmk/arm64/machine_routines.c'), 'boolean_t\nml_delay_should_spin(uint64_t interval)', '\n}\n')
        passed, said = self.passes('delay.c', code)
        self.assertTrue(passed, said)
        self.controls('delay.c', code, [('return interval <= short_wait;', 'return FALSE;'), ('return interval <= short_wait;', 'return TRUE;'),
                                        ('if (cdp->cpu_idle_latency) {', 'if (0) {')])

    def test_0233_looks_end_in_a_sleep(self):
        fault, copy = self.source('osfmk/vm/vm_fault.c'), self.source('osfmk/vm/vm_object.c')
        self.assertIn('mutex_pause(try_failed_count - PIANO_COPY_LOOKS_LOCK);', fault)
        self.assertIn('mutex_pause(collisions - PIANO_COPY_LOOKS_LOCK);', copy)
        busy = fault[fault.index('if (m->vmp_busy && !m->vmp_absent && !m->vmp_cleaning && !m->vmp_laundry &&'):]
        steps = [busy.index(x) for x in ('copy_looks < PIANO_COPY_LOOKS_PAGE', 'copy_looks++;', 'vm_object_unlock(cur_object);',
                                         'delay(PIANO_COPY_LOOK_US);', 'goto RetryFault;', 'vm_page_sleep(cur_object, m')]
        self.assertEqual(steps, sorted(steps))

    def test_0231_no_set_way(self):
        self.assertNotIn('platform_cache_idle_enter', self.source('osfmk/arm64/cpu.c'))
        text = self.source('osfmk/arm/cpuid.c')
        self.assertLess(text.rindex('c_bulksize_op = cpuid_cache_info_p->'), text.index('cpuid_cache_info_p->c_bulksize_op = 0;'))

    def test_0236_kernel_ssbs(self):
        self.assertIn('\n#define HAS_ARM_FEAT_SSBS2 1\n', self.source('pexpert/pexpert/arm64/BCM2837.h'))
        self.assertIn('#if __ARM_ARCH_8_5__ || HAS_ARM_FEAT_SSBS2\n#define SCTLR_DSSBS_DEFAULT       SCTLR_DSSBS\n', self.source('osfmk/arm64/proc_reg.h'))
        self.assertIn('savestate->ssbs = 1;', self.source('osfmk/arm64/pcb.c'))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--xnu', type=Path)
    args, remaining = parser.parse_known_args()
    with tempfile.TemporaryDirectory(prefix='surface-paths-xnu-') as temporary:
        SurfacePaths.xnu = k27_xnu_input.resolve_xnu(args.xnu, NEEDED, temporary)
        if SurfacePaths.xnu is None:
            print('SKIP: no patched XNU tree and no local mirror to stage one from')
            sys.exit(0)
        unittest.main(argv=[__file__, *remaining])
