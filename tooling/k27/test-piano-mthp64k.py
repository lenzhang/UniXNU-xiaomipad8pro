#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise K-0158 from an applied Native4K tree, with instrumented host dependencies."""
import argparse
from pathlib import Path
import re
import runpy
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent


def body(text, name):
    match = re.search(r'^' + name + r'\([^;]*?\n\{.*?^\}', text, re.M | re.S)
    if not match:
        raise ValueError(name)
    return match[0]


def section(text, start, end):
    i = text.index(start)
    return text[i:text.index(end, i)]


def extract(root):
    bits, _, _ = runpy.run_path(str(HERE / 'test-piano-contpte.py'))['extract'](root)
    vm = root / 'osfmk/vm'
    r = (vm / 'vm_resident.c').read_text()
    f = (vm / 'vm_fault.c').read_text()
    p = (root / 'osfmk/arm/pmap/pmap.c').read_text()
    oid = (root / 'bsd/dev/arm64/sysctl.c').read_text()
    chunks = [bits, (vm / 'piano_mthp.h').read_text(),
              section(r, 'TUNABLE_WRITEABLE(int, piano_mthp64k', 'TUNABLE_WRITEABLE(int, piano_vmfault'),
              'static int\n' + section(oid, 'sysctl_piano_mthp64k SYSCTL_HANDLER_ARGS', 'SYSCTL_PROC(_vm, OID_AUTO, piano_mthp64k'),
              section(r, '#define PIANO_RUN_CACHE', '__attribute__((always_inline))'),
              'static bool\n' + body(r, 'piano_claim_run'), 'bool\n' + body(r, 'piano_grab_run'),
              section(p, 'static bool piano_ever_hinted;', '/*\n *\tRemove a range of hardware'),
              'static pt_entry_t\n' + body(p, 'pmap_construct_pte'),
              'static void\n' + body(p, 'piano_vm_window'),
              'bool\n' + body(p, 'piano_enter_run'),
              'static bool\n' + body(f, 'piano_private_window'),
              'static vm_page_t\n' + body(f, 'piano_fault_run')]
    return '\n'.join(chunks), p, f


# Check the call sites separately. A passing split algorithm cannot compensate
# for a caller that still takes a single PVH before trying to split.
ROUTES = {
    'pmap_remove_range_options': ('piano_split(pmap, cpte)', 'pvh_lock(pai)'),
    'pmap_protect_options_internal': ('piano_split(pmap, pte_p)', 'pvh_lock(pai)'),
    'pmap_change_wiring_internal': ('piano_split(pmap, pte_p)', 'pvh_lock(pa_index(pa))'),
    'pmap_enter_options_internal': ('spte & ARM_PTE_HINT', 'pmap_lock_shared_to_exclusive',
                                    'piano_split(pmap, pte_p)', 'pmap_enter_pte('),
    'pmap_page_protect_options_with_flush_range': ('piano_lock_for_update(pai)', '->inflight_disconnect',
                                                   'write_pte_fast('),
    'arm_force_fast_fault_with_flush_range': ('piano_lock_for_update(pai)', 'write_pte_fast('),
    'arm_clear_fast_fault': ('spte & ARM_PTE_HINT', 'goto cff_skip_pve_pass1;', 'write_pte_fast('),
    'pmap_update_compressor_page_internal': ('piano_lock_for_update(pai)', 'pmap_update_cache_attributes_locked'),
    'pmap_batch_set_cache_attributes_internal': ('piano_lock_for_update(pai)', 'pmap_update_cache_attributes_locked'),
    'pmap_set_cache_attributes_priv': ('piano_lock_for_update(pai)', 'pmap_update_cache_attributes_locked'),
    'pmap_disconnect_options': ('pmap_page_protect_options(',),
    'vm_fault_internal': ('int batch_mode = piano_mthp_mode()', 'batch_mode && PAGE_SIZE == 4096',
                          'piano_fault_run(', 'goto zero_fill_cleanup;', 'zero_fill_cleanup:',
                          'vm_fault_complete('),
}


def check_routes(pmap, fault):
    for name, tokens in ROUTES.items():
        code = body(fault if name.startswith('vm_') else pmap, name)
        def verify(s):
            pos = 0
            for token in tokens:
                pos = s.index(token, pos) + len(token)
        verify(code)
        try:
            verify(code.replace(tokens[0], '/* bypass */'))
        except ValueError:
            continue
        raise AssertionError(name)


MUTATIONS = [
    ('mode == 3;', 'mode == 2;'),
    ('value, relaxed);', '0, relaxed);'),
    ('e->vme_end - base < 65536', 'false'),
    ('base < e->vme_start', 'false'),
    ('o->vo_size - (offset - delta) < 65536', 'false'),
    ('!o->shadow &&', ''), ('!o->vo_copy &&', ''), ('e->needs_copy ||', ''),
    ('!o->paging_in_progress &&', ''), ('e->wired_count ||', ''),
    ('vm_page_lookup(object, start + i * 4096)', 'false'),
    ('vm_page_free_count - floor < 16', 'false'),
    ('vm_page_free_queue_has_any_waiters()', 'false'),
    ('m->vmp_q_state != VM_PAGE_ON_FREE_Q', 'false'),
    ('base & 15', 'base & 0'),
    ('bzero_phys(ptoa(VM_PAGE_GET_PHYS_PAGE(pages[0])), 65536)', 'bzero_phys(65536, 4096)'),
    ('VM_PAGE_FREE(pages[i]);', '(void)0;'),
    ('group[i] != ARM_PTE_EMPTY', 'false'),
    ('!pvh_test_type(pai_to_pvh(pai), PVH_TYPE_NULL)', 'false'),
    ('OSAddAtomic16(16,', 'OSAddAtomic16(15,'),
    ('task_ledgers.internal, 65536', 'task_ledgers.internal, 4096'),
    ('leaves[i] | (hint ? ARM_PTE_HINT : 0)', 'leaves[i]'),
    ('saved[i] = pte & ~ARM_PTE_HINT', 'saved[i] = pte'),
    ('saved[i] = pte & ~ARM_PTE_HINT', 'saved[i] = pte & ~(ARM_PTE_AF | ARM_PTE_HINT)'),
    ('va + 65536, false, true', 'va + 4096, false, true'),
    ('FLUSH_PTE_STRONG();\n\tPMAP_UPDATE_TLBS', 'PMAP_UPDATE_TLBS'),
    ('group + i, ARM_PTE_EMPTY, relaxed', 'group + i, saved[i], relaxed'),
    ('piano_lock_run(pa);', '(void)0;'),
    ('piano_split(owner, leaf);', 'return;'),
    ('ppattr_pa_set_bits(phys, bits[i]);', '(void)0;'),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', type=Path)
    code, pmap, fault = extract(parser.parse_args().xnu)
    check_routes(pmap, fault)
    with tempfile.TemporaryDirectory() as d:
        tmp = Path(d)
        def run(src, flags, expected):
            (tmp / 'kernel.h').write_text(src)
            subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                            '-Wno-unused-parameter', '-Wno-unused-function', '-Wno-unused-variable',
                            *flags, '-I', tmp, HERE / 'piano-contpte/mthp.c', '-o', tmp / 'test'], check=True)
            result = subprocess.run([tmp / 'test'], capture_output=True, text=True, timeout=10)
            if result.returncode != expected:
                raise AssertionError((result.returncode, result.stdout, result.stderr))
            if not expected:
                print(flags[0], result.stdout.strip())
        split = section(code, 'static bool piano_ever_hinted;', 'static pt_entry_t\npmap_construct_pte')
        (tmp / 'split.h').write_text(code[:code.index('/* SPDX-License-Identifier:')] + split)
        for flags in (['-O2'], ['-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']):
            run(code, flags, 0)
            subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-pthread',
                            *flags, '-I', tmp, HERE / 'piano-contpte/mthp-race.c', '-o', tmp / 'race'],
                           check=True)
            subprocess.run([tmp / 'race'], check=True, timeout=30)
        for old, new in MUTATIONS:
            if old not in code:
                raise AssertionError(old)
            try:
                run(code.replace(old, new, 1), ['-O2'], 42)
            except AssertionError as err:
                raise AssertionError(old) from err
        print(f'{len(MUTATIONS)} executable mutations and {len(ROUTES)} route bypasses detected')


if __name__ == '__main__':
    main()
