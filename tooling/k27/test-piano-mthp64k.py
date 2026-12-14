#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise mthp64k through K-0169 from an applied Native4K tree with host dependencies."""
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
    data = (root / 'osfmk/arm/pmap/pmap_data.h').read_text()
    for name in ('PP_ATTR_REFFAULT', 'PP_ATTR_WIMG_MASK', 'PP_ATTR_REUSABLE', 'PP_ATTR_INTERNAL',
                 'PP_ATTR_ALTACCT', 'PP_ATTR_NOENCRYPT', 'PP_ATTR_MONITOR', 'PP_ATTR_NO_MONITOR'):
        bits += '\n' + re.search(r'^#define\s+' + name + r'\s+.*$', data, re.M)[0]
    options = section((vm / 'vm_page_internal.h').read_text(), '__options_closed_decl(vmp_release_options_t', '});')
    reg = (root / 'osfmk/arm64/proc_reg.h').read_text()
    tlb = (root / 'osfmk/arm64/tlb.h').read_text()
    for name in ('ARM_PTE_COMPRESSED_ALT', 'TLBI_ASID_SHIFT', 'TLBI_ASID_SIZE', 'TLBI_ASID_MASK',
                 'RTLBI_ADDR_SIZE', 'RTLBI_ADDR_MASK', 'RTLBI_TG', 'RTLBI_SCALE_SHIFT', 'RTLBI_NUM_SHIFT',
                 'ID_AA64ISAR0_EL1_TLB_OFFSET', 'ID_AA64ISAR0_EL1_TLB_MASK', 'ID_AA64ISAR0_EL1_TLB_RANGE'):
        bits += '\n' + re.search(r'^#define\s+' + name + r'\b.*$', reg, re.M)[0]
    bits += '\n' + re.search(r'^#define tlbi_asid.*$', tlb, re.M)[0]
    assert '#define __ARM_RANGE_TLBI__ 1' in (root / 'pexpert/pexpert/arm64/BCM2837.h').read_text()
    chunks = [bits, 'enum {' + options.split('{', 1)[1] + '};', (vm / 'piano_mthp.h').read_text(),
              section(r, 'TUNABLE_WRITEABLE(int, piano_mthp64k', 'TUNABLE_WRITEABLE(int, piano_vmfault'),
              'static int\n' + section(oid, 'sysctl_piano_mthp64k SYSCTL_HANDLER_ARGS', 'SYSCTL_PROC(_vm, OID_AUTO, piano_mthp64k'),
              section(r, '#define PIANO_RUN_CACHE', 'static inline void\nvm_page_free_queue_enter_options'),
              'static void\n' + body(r, 'vm_page_free_queue_enter_options'),
              'void\n' + body(r, 'vm_page_free_queue_enter'),
              'void\n' + body(r, 'vm_page_free_queue_remove'),
              'vm_page_list_t\n' + body(r, 'vm_page_free_queue_grab'),
              'static void\n' + body(r, 'vm_page_free_queue_steal'),
              'static void\n' + body(r, 'vm_page_free_unlocked_options'),
              'void\n' + body(r, 'vm_page_free_unlocked'),
              'void\n' + body(r, 'piano_free_rollback_run'),
              'static bool\n' + body(r, 'piano_claim_run'), 'bool\n' + body(r, 'piano_grab_run'),
              section(p, 'static bool piano_ever_hinted;', '/*\n *\tRemove a range of hardware'),
              'static void\n' + body(p, 'pmap_remove_leaf_pv'),
              'static void\n' + body(p, 'piano_unmap_run'),
              'int\n' + body(p, 'pmap_remove_range_options'),
              'static bool\n' + body(tlb, 'piano_has_range_tlbi'),
              section(tlb, '#define rtlbi_addr', '// flush_mmu_tlb_range:'),
              'static pt_entry_t\n' + body(p, 'pmap_construct_pte'),
              'static void\n' + body(p, 'piano_vm_window'),
              'static pt_entry_t *\n' + body(p, 'piano_lock_window'),
              'bool\n' + body(p, 'piano_preflight_run'),
              'bool\n' + body(p, 'piano_enter_run'),
              'static bool\n' + body(f, 'piano_private_window'),
              'static vm_page_t\n' + body(f, 'piano_fault_run')]
    return '\n'.join(chunks), p, f, r


# Check the call sites separately. A passing split algorithm cannot compensate
# for a caller that still takes a single PVH before trying to split.
ROUTES = {
    'pmap_remove_range_options': ('piano_unmap_run(pmap, va, cpte,', 'piano_split(pmap, cpte)', 'pvh_lock(pai)'),
    'piano_unmap_run': ('piano_break_run(', 'pmap_remove_leaf_pv(', 'piano_unlock_run('),
    'pmap_clear_refmod_range_options': ('!defined(ARM64_BOARD_CONFIG_BCM2837)', 'return false;'),
    'flush_mmu_tlb_region_asid_async': ('piano_has_range_tlbi()', 'generate_rtlbi_param(', 'flush_mmu_tlb_range_async('),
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
    'vm_page_free_queue_enter_list': ('vm_free_page_lock_spin()', 'vm_page_free_queue_enter_options(class, mem, pnum, opts)',
                                      'vm_free_page_unlock()'),
    'vm_page_free_queue_enter_options': ('VM_COUNTER_INC(&vm_page_free_count)', 'piano_return_page(mem, pnum, opts)'),
    'vm_page_free_queue_steal': ('vm_page_free_queue_remove(class, mem, pnum, VM_PAGE_NOT_ON_Q)',),
    'vm_page_free_queue_remove': ('piano_take_page(mem, pnum)', 'VM_COUNTER_DEC(&vm_page_free_count)'),
    'vm_page_free_queue_grab': ('piano_take_page(mem, VM_PAGE_GET_PHYS_PAGE(mem))', 'VM_COUNTER_SUB(&vm_page_free_count'),
    'vm_page_release': ('pmap_clear_noencrypt(', 'vm_page_free_queue_enter_list(vm_page_list_for_page(mem), options)'),
    'piano_fault_run': ('piano_preflight_run(', 'piano_grab_run(', 'vm_page_insert(', 'vm_fault_enter_prepare(',
                        'piano_enter_run(', 'rollback:', 'piano_free_rollback_run('),
    'piano_enter_run': ('piano_lock_window(pmap, va, false)', 'piano_lock_run(pa)', 'pvh_test_type(',
                        'ppattr_clear_bits(', 'pmap_construct_pte(', 'pmap_enter_pv(', 'piano_unlock_run(pa)'),
    'vm_fault_internal': ('int batch_mode = piano_mthp_mode()', 'batch_mode && PAGE_SIZE == 4096',
                          'piano_fault_run(', 'goto zero_fill_cleanup;', 'zero_fill_cleanup:',
                          'vm_fault_complete('),
}


def check_routes(pmap, fault, resident):
    for name, tokens in ROUTES.items():
        if name.startswith('vm_page_'):
            source = resident
        elif name in ('piano_fault_run', 'vm_fault_internal'):
            source = fault
        else:
            source = pmap
        code = body(source, name)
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
    # SPDX-SnippetBegin
    # SPDX-License-Identifier: MIT
    ('MAX(vm_page_free_min, vm_page_free_reserved)',
     'MAX(vm_page_free_target, MAX(vm_page_free_min, vm_page_free_reserved))'),
    ('vm_page_free_count - floor < 16', 'vm_page_free_count - floor < 15'),
    ('vm_page_free_count - floor < 16', 'vm_page_free_count - floor <= 16'),
    ('vm_page_free_queue_has_any_waiters() && vm_page_free_count < vm_page_free_target',
     'vm_page_free_queue_has_any_waiters()'),
    ('vm_page_free_count < vm_page_free_target', 'vm_page_free_count <= vm_page_free_target'),
    ('vm_page_free_count <= floor || ', ''),
    ('vm_page_free_count - floor < 16', 'vm_page_free_count < floor + 16'),
    ('piano_mthp_count(MTHP_pressure);', '(void)0;'),
    # SPDX-SnippetEnd
    ('m->vmp_q_state != VM_PAGE_ON_FREE_Q', 'false'),
    ('base & 15', 'base & 0'),
    ('bzero_phys(ptoa(VM_PAGE_GET_PHYS_PAGE(pages[0])), 65536)', 'bzero_phys(65536, 4096)'),
    ('piano_free_rollback_run(pages);', '(void)0;'),
    ('pages[i], VMP_RELEASE_NO_RUN_HINT', 'pages[i], VMP_RELEASE_NONE'),
    ('VMP_RELEASE_SKIP_FREE_CHECK | opts', 'VMP_RELEASE_SKIP_FREE_CHECK'),
    ('opts & VMP_RELEASE_NO_RUN_HINT', 'false'),
    ('__improbable(*occ >= 16)', 'false'),
    ('__improbable(!*occ)', 'false'),
    ('++*occ != 16', '++*occ != 15'),
    ('(*occ)-- == 16', '(*occ) == 16'),
    ('piano_take_page(mem, pnum);', '(void)0;'),
    ('piano_take_page(mem, VM_PAGE_GET_PHYS_PAGE(mem));', '(void)0;'),
    ('piano_blk_free[piano_block(base)] == 16', 'true'),
    ('piano_full[block >> 6] |=', 'piano_full[block >> 6] &='),
    ('piano_full[block >> 6] &= ~', 'piano_full[block >> 6] |= '),
    ('mem == vm_page_get(pn - vm_pages_first_pnum)', 'true'),
    ('pn & ~15u;', 'pn;'),
    ('piano_runs[piano_run_head]', 'piano_runs[(piano_run_tail + PIANO_RUN_CACHE - 1) % PIANO_RUN_CACHE]'),
    ('piano_run_head + 1', 'piano_run_head + 0'),
    ('piano_cursor = block + 1;', 'piano_cursor = block;'),
    ('epte - cpte >= 16', 'epte - cpte > 16'),
    ('epte - cpte >= 16', 'epte - cpte >= 15'),
    ('pa_index(pa + i * 4096), false,', 'pa_index(pa + i * 4096), true,'),
    ('pmap_remove_leaf_pv(pmap, cpte, pai, true,', 'pmap_remove_leaf_pv(pmap, cpte, pai, false,'),
    ('ppattr_clear_altacct(pai);', '(void)0;'),
    ('(*num_reusable)++;', '(*num_internal)++;'),
    ('(*num_external)++;', '(void)0;'),
    ('(*num_alt_internal)++;', '(void)0;'),
    ('va += 15 * 4096;', 'va += 14 * 4096;'),
    ('refcnt -= 16;', 'refcnt -= 15;'),
    ('num_removed += 16;', 'num_removed += 15;'),
    ('piano_mthp_count(MTHP_unmap_fast);', '(void)0;'),
    ('pmap_remove_leaf_pv(pmap, group + i,', 'pmap_remove_leaf_pv(pmap, group,'),
    ('piano_unlock_run(pa);\n\tpiano_mthp_count(MTHP_unmap_fast)', 'piano_mthp_count(MTHP_unmap_fast)'),
    ('RTLBI_TG(pmap_page_shift)', '0'),
    ('rtlbi_num(num)', 'rtlbi_num(num + 1)'),
    ('!piano_preflight_run(pmap, base)', 'false'),
    ('pmap, va, PMAP_OPTIONS_NOWAIT,', 'pmap, va, 0,'),
    ('piano_lock_window(pmap, va, false)', 'piano_lock_window(pmap, va, true)'),
    ('os_atomic_load(group + i, relaxed) != ARM_PTE_EMPTY', 'false'),
    ('pmap_lock_preempt(pmap, PMAP_LOCK_EXCLUSIVE)', 'pmap_try_lock(pmap, PMAP_LOCK_EXCLUSIVE)'),
    ('pvh_get_flags(pai_to_pvh(pai)) & ~PVH_FLAG_LOCK', 'false'),
    ('flags & ~(PP_ATTR_WIMG_MASK | stale)', 'false'),
    ('pmap_cache_attributes(pn + i) != VM_WIMG_DEFAULT', 'false'),
    ('ppattr_clear_bits(pa_index(pa + i * 4096), stale);', '(void)0;'),
    *[('4096), stale);', f'4096), stale & ~PP_ATTR_{bit});')
      for bit in ('REFFAULT', 'MODFAULT', 'REFERENCED', 'MODIFIED', 'REUSABLE')],
    *[(f'piano_mthp_count(MTHP_{event});', '(void)0;')
      for event in ('prep_fail', 'pmap_busy', 'pvh_busy', 'occupied', 'no_table', 'sanitized', 'expanded')],
    ('!pvh_test_type(pai_to_pvh(pai), PVH_TYPE_NULL)', 'false'),
    ('OSAddAtomic16(16,', 'OSAddAtomic16(15,'),
    ('task_ledgers.internal, 65536', 'task_ledgers.internal, 4096'),
    ('leaves[i] | (hint ? ARM_PTE_HINT : 0)', 'leaves[i]'),
    ('saved[i] = pte & ~ARM_PTE_HINT', 'saved[i] = pte'),
    ('saved[i] = pte & ~ARM_PTE_HINT', 'saved[i] = pte & ~(ARM_PTE_AF | ARM_PTE_HINT)'),
    ('va + 65536, false, true', 'va + 4096, false, true'),
    ('FLUSH_PTE_STRONG();\n\tPMAP_UPDATE_TLBS', 'PMAP_UPDATE_TLBS'),
    ('group + i, ARM_PTE_EMPTY, relaxed', 'group + i, group[i], relaxed'),
    ('piano_lock_run(pa);', '(void)0;'),
    ('piano_split(owner, leaf);', 'return;'),
    ('ppattr_pa_set_bits(phys, bits[i]);', '(void)0;'),
]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', type=Path)
    code, pmap, fault, resident = extract(parser.parse_args().xnu)
    check_routes(pmap, fault, resident)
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
        split = section(code, 'static bool piano_ever_hinted;', 'static void\npmap_remove_leaf_pv')
        (tmp / 'window.h').write_text(section(code, 'static pt_entry_t *\npiano_lock_window', 'bool\npiano_enter_run'))
        (tmp / 'fifo.h').write_text(section(code, '#define PIANO_RUN_CACHE', 'static void\nvm_page_free_queue_enter_options'))
        (tmp / 'split.h').write_text(code[:code.index('/* SPDX-License-Identifier:')] + split)
        # UBSan alone permits unsigned wrap. Restrict this extra pass to the
        # watermark cases since the PVH unlock loop intentionally uses i-- > 0.
        run(code, ['-O1', '-DMTHP_WATERMARK_ONLY', '-fsanitize=unsigned-integer-overflow',
                   '-fno-sanitize-recover=all'], 0)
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
