#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Test what makes a page fault and a new address space cheaper (k27 0236, 0237) with the kernel's own code.

The changed functions are cut out of the patched tree and compiled for the host under ASan and UBSan: the fill of a
program's whole page (fault-cost/fill.c), and the walk of the shared region against the one it replaces
(fault-cost/nest.c). Each has controls: with one line changed the same test must fail.

    test-k27-fault-cost.py [--xnu TREE] [unittest arguments]

TREE: a patched XNU source tree; by default the files needed are staged from the local mirror (k27_xnu_input.py).
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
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

NEEDED = ['osfmk/vm/vm_fault.c', 'osfmk/vm/vm_object.c', 'osfmk/vm/vm_external.h', 'osfmk/arm/pmap/pmap.c']


def cut(text, start, end):
    if text.count(start) != 1:
        raise ValueError(f'{text.count(start)} times in the source: {start!r}')
    i = text.index(start)
    return text[i:text.index(end, i) + len(end)]


class FaultCost(unittest.TestCase):
    xnu = None

    def source(self, path):
        return (self.xnu / path).read_text()

    def passes(self, test, headers):
        """True when the test passes; a compiler error is an error of the test itself."""
        with tempfile.TemporaryDirectory(prefix='fault-cost-') as scratch:
            for name, text in headers.items():
                (Path(scratch) / name).write_text(text)
            binary = Path(scratch) / 'test'
            subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function',
                            '-Wno-unused-parameter', '-Wno-unused-but-set-variable', '-Wno-unused-variable', '-fsanitize=address,undefined',
                            '-fno-sanitize-recover=all', '-I', scratch, HERE / 'fault-cost' / test, '-o', binary], check=True)
            result = subprocess.run([binary], capture_output=True, text=True, timeout=120)
            self.said = result.stdout.strip()
            return result.returncode == 0

    def controls(self, test, make, code, changes):
        """Each change of the code must make the test fail."""
        def one(change):
            old, new = change
            self.assertIn(old, code)
            return change, self.passes(test, make(code.replace(old, new, 1)))
        with ThreadPoolExecutor(4) as pool:
            for change, passed in pool.map(one, changes):
                self.assertFalse(passed, change)

    def test_fill(self):
        code = cut(self.source('osfmk/vm/vm_fault.c'), 'static bool\npiano_fillable(', '\n}\n\n/*\n * A block of contiguous')
        code = code[:code.rindex('/*')]
        # Whether the pager must be asked is the kernel's own code too: a model of it once hid that nothing was ever filled.
        ask = cut(self.source('osfmk/vm/vm_fault.c'), '#define MUST_ASK_PAGER(', 'VM_EXTERNAL_STATE_ABSENT)\n')
        state = cut(self.source('osfmk/vm/vm_object.c'), 'vm_object_compressor_pager_state_get(\n\tvm_object_t        object,', '\n}\n')
        states = ''.join(re.findall(r'#define\s+VM_EXTERNAL_STATE_\w+\s+\d+\n', self.source('osfmk/vm/vm_external.h')))
        make = lambda text: {'fill.h': text, 'states.h': states, 'pager.h': f'static vm_external_state_t\n{state}\n{ask}'}
        self.assertTrue(self.passes('fill.c', make(code)), getattr(self, 'said', ''))
        flags = re.findall(r'(?:e|o|info)->\w+(?= \|\|)|!o->\w+(?= \|\|)', code)
        self.assertGreater(len(flags), 30)
        self.controls('fill.c', make, code, [(flag + ' ||', 'false ||') for flag in flags] + [
            ('prot != VM_PROT_DEFAULT', 'false'), ('vm_page_free_count > vm_page_free_target', 'true'),
            ('last->vmp_offset != offset - PAGE_SIZE) {\n\t\t\treturn false;', '0) {\n\t\t\treturn false;'),
            ('offset < VME_OFFSET(e) + PAGE_SIZE', 'false'), ('last = (vm_page_t)vm_page_queue_prev(&last->vmp_listq);', ''),
            ('o + PAGE_SIZE > object->vo_size ||', ''), ('o + PAGE_SIZE > entry_end ||', ''),
            ('vm_page_lookup(object, o) != VM_PAGE_NULL ||', ''), ('MUST_ASK_PAGER(object, o, paged)', '((paged = 0))'),
            ('object->pager_created && ', ''),
            ('d = PAGE_SIZE;', 'd = 2 * PAGE_SIZE;'), ('PMAP_OPTIONS_NOWAIT', '0'), (' | VM_PAGE_GRAB_NOPAGEWAIT', ''),
            ('vm_page_wakeup_done(object, m);', ''), ('m->vmp_pmapped = TRUE;', ''),
            ('if (kr != KERN_SUCCESS) {', 'if (0) {')])

    def test_fill_is_reached_only_by_a_plain_write(self):
        """The one call: before the faulting page is taken, never for a wired, foreign or read fault."""
        text = self.source('osfmk/vm/vm_fault.c')
        call = text.index('piano_fill_user_page(map, entry,')
        self.assertEqual(text.count('piano_fill_user_page('), 2)
        guard = text[text.rindex('if (', 0, call):call]
        for word in ('fault_type & VM_PROT_WRITE', 'fault_type == caller_prot', '!caller_pmap', '!physpage_p', '!wired', '!top_object',
                     '!map->no_zero_fill', 'map == original_map', 'real_map == map', '!vml_ctx_for_vaddr', 'pmap != kernel_pmap',
                     '!grab_options', '!resilient_media_retry', '!rtfault'):
            self.assertIn(word, guard)
        self.assertTrue(text[call:].split(';', 1)[1].lstrip(' \t\n}').startswith('m = vm_page_grab_options(grab_options |'))

    def test_nest(self):
        text = self.source('osfmk/arm/pmap/pmap.c')
        step = cut(text, 'static inline tt_entry_t *\npiano_next_twig(', '\n}\n')
        loops = [cut(text, f'MARK_AS_PMAP_TEXT vm_map_offset_t\n{name}(', '\n}\n') for name in ('pmap_nest_internal', 'pmap_unnest_options_internal')]
        code = '\n'.join([step] + loops)
        old, n = re.subn(r'piano_next_twig\((\w+), \w+, (\w+)\)', r'pmap_tte(\1, \2)', '\n'.join(loops))
        self.assertEqual(n, 4)
        old = re.sub(r'\b(pmap_nest_internal|pmap_unnest_options_internal)\(', r'old_\1(', old)
        make = lambda text: {'new.h': text, 'old.h': old}
        self.assertTrue(self.passes('nest.c', make(code)), getattr(self, 'said', ''))
        print(self.said)
        self.controls('nest.c', make, code, [
            ('!= 0) {\n\t\treturn prev + 1;', '>= 0) {\n\t\treturn prev + 1;'), ('return prev + 1;', 'return prev;'), ('addr < pmap->max &&', ''),
            ('stte_p = TT_ENTRY_NULL;\n\t\t\tpmap_unlock(subord', 'pmap_unlock(subord'),
            ('stte_p = TT_ENTRY_NULL;\n\tpmap_unlock(subord', 'pmap_unlock(subord')])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--xnu', type=Path)
    args, remaining = parser.parse_known_args()
    with tempfile.TemporaryDirectory(prefix='fault-cost-xnu-') as temporary:
        FaultCost.xnu = k27_xnu_input.resolve_xnu(args.xnu, NEEDED, temporary)
        if FaultCost.xnu is None:
            print('SKIP: no patched XNU tree and no local mirror to stage one from')
            sys.exit(0)
        unittest.main(argv=[__file__, *remaining])
