#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check patch 0163. Pass staged XNU to run the register and PFZ host model,
and --kernel FILE to audit a standalone Mach-O with the macOS tools.
"""
import argparse
from collections import Counter
import os
from pathlib import Path
import re
import subprocess
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
PATCH, = (HERE.parents[1] / 'patches/k27').glob('0163-*.patch')


def require(ok, message):
    if not ok:
        raise ValueError(message)


def replace(text, old, new):
    require(old in text, f'missing mutation site {old}')
    return text.replace(old, new, 1)


def reject_changes(check, text, mutations):
    for old, new in mutations:
        try:
            check(replace(text, old, new))
        except ValueError:
            continue
        raise ValueError(f'undetected change {old} -> {new}')
    return len(mutations)


def integration(patch):
    files = {}
    for diff in patch.split('diff --git a/')[1:]:
        files[diff.split()[0]] = '\n'.join(line[1:] for line in diff.splitlines()
                                           if line.startswith(('+', ' ')) and not line.startswith('+++'))
    arm = files['osfmk/arm/arm_init.c']
    require('MACH_DEV =       [ MACH_BASE config_arm_pfz ' in files['config/MASTER.arm64.bcm2837'], 'PFZ disabled')
    require(arm.index('PE_init_platform(FALSE, args)') < arm.index('piano_specres_bootstrap();'), 'boot args')
    require(arm.count('piano_specres_restore();') == 2, 'secondary or wake restore')
    require('if (!started) {\n\t\tpiano_specres_cpu_started();' in files['osfmk/arm/cpu_common.c'], 'first start')
    pm = files['osfmk/arm64/piano_pm.c']
    require(pm.index('PSCI_CPU_SUSPEND64') < pm.index('piano_specres_restore();') <
            pm.index('pc->pd_pending = 0;'), 'retention restore')
    mib = files['bsd/kern/kern_mib.c']
    require(mib.count('_get_cpu_capabilities() & kHasFeatSPECRES') == 2 and
            'ARM_SPECRES_FLAG(FEAT_SPECRES)' in files['osfmk/arm/arm_features.inc'], 'live sysctls')
    asm = files['osfmk/arm/commpage/commpage_asm.s']
    require(asm.count('.private_extern') == 7 and 'x15, xzr' in asm, 'PFZ helpers')
    require('x3, TPIDR_EL1' in files['osfmk/arm64/locore.s'], 'thread pointer reload')
    require('MACHDEP_TPIDR_CLUSTERID_SHIFT + 8' in files['osfmk/arm64/machine_machdep.h'], 'cluster field')
    require('InvalidatePoU_IcacheRegion' in files['osfmk/arm/commpage/commpage.c'], 'instruction sync')


def staged_source(xnu):
    kernel = xnu / 'osfmk'
    src = (kernel / 'arm/commpage/commpage.c').read_text()
    require('SCTLR_EnRCTX' not in (kernel / 'arm64/start.s').read_text(), 'early enable')
    pm = (kernel / 'arm64/piano_pm.c').read_text().split('\npiano_idle_do(')[1].split('\n}')[0]
    require(pm.count('piano_pm_call(PSCI_CPU_SUSPEND64') == 2 and
            pm.rindex('piano_pm_call(PSCI_CPU_SUSPEND64') < pm.index('piano_specres_restore();'), 'OSI retry')
    locore = (kernel / 'arm64/locore.s').read_text()
    require('NOJOP_SCTLR_KEYS SCTLR_PAC_KEYS_ENABLED' in locore and
            re.search(r'bic\s+x2, x2, x3\s+msr\s+SCTLR_EL1, x2', locore), 'keys-off return')
    require(re.search(r'EXT\(commpage_is_in_pfz64\).*?str\s+x0, \[x21, SS64_X15\]', locore, re.S),
            'delayed preemption')
    headers = '\n'.join((kernel / h).read_text() for h in ('arm64/proc_reg.h', 'arm/cpu_capabilities.h'))
    definitions = re.findall(r'^#define (?:ID_AA64ISAR1_|SCTLR_EnRCTX|kHas|BRK_666_OPCODE)[^\n]+',
                             headers + '\n' + src, re.M)
    parts = [d for d in dict.fromkeys(definitions) if not d.endswith('\\')]
    parts.append(re.search(r'^static SECURITY_READ_ONLY_LATE\(bool\) piano_specres_boot_capable;', src, re.M)[0])
    parts.append(src[src.index('static SECURITY_READ_ONLY_LATE(unsigned) piano_specres_requested'):
                     src.index('static uint64_t *\npiano_caps_address')])
    for name in ('piano_caps_address', 'piano_specres_restore', 'piano_specres_bootstrap',
                 'piano_specres_publish', 'piano_specres_cpu_started', '_get_cpu_capabilities',
                 'commpage_init_arm_optional_features_isar1', 'piano_report_pauth',
                 'commpage_text_populate', 'commpage_is_in_pfz64'):
        parts.append(re.search(r'^(?:static )?\w+ ?\*?\n' + name + r'\(.*?^}', src, re.M | re.S)[0])
    init = src.split('\tcommpage_init_cpu_capabilities();', 1)[1].split('unsigned report', 1)[0]
    parts.append('static void initial_publication(void) {\n' + init.rstrip() + '\n#endif\n}')
    return '\n'.join(parts)


def host(xnu):
    src = staged_source(xnu)
    mutations = [
        ('piano_specres_requested = 1', 'piano_specres_requested = 0'),
        ('sctlr | SCTLR_EnRCTX', 'sctlr | (1ull << 50)'),
        ('sctlr & ~SCTLR_EnRCTX', 'sctlr'),
        ('__builtin_arm_isb(ISB_SY);', '(void)0;'),
        ('if (__builtin_arm_rsr64("SCTLR_EL1") & SCTLR_EnRCTX)', 'if (true)'),
        ('== ml_get_cpu_count()', '<= ml_get_cpu_count()'),
        ('if (os_atomic_load(&piano_specres_failed, seq_cst))', 'if (false)'),
        ('_cpu_capabilities &= ~kHasFeatSPECRES;', '(void)0;'),
        ('gARM_FEAT_SPECRES = 0;', '(void)0;'),
        ('&& piano_specres_boot_capable &&', '&& true &&'),
        ('os_atomic_andnot(piano_caps_address(), kHasFeatSPECRES, seq_cst);', '(void)0;'),
        ('os_atomic_andnot(piano_caps_address(), kHasFeatSPECRES, release);', '(void)0;'),
        ('return _cpu_capabilities | (live & kHasFeatSPECRES);', 'return _cpu_capabilities;'),
        ('sctlr & SCTLR_EnRCTX) {\n\t\tgARM_FEAT_SPECRES', 'true) {\n\t\tgARM_FEAT_SPECRES'),
        ('#if !defined(ARM64_BOARD_CONFIG_BCM2837)', '#if 1'),
        ('#if !defined(ARM64_BOARD_CONFIG_BCM2837)\n\tif ((isar1 & ID_AA64ISAR1_EL1_API_MASK)',
         '#if 1\n\tif ((isar1 & ID_AA64ISAR1_EL1_API_MASK)'),
        ('text[i] = BRK_666_OPCODE;', 'text[i] = 0x40404040;'),
        ('addr64 < (commpage_text64_location', 'addr64 <= (commpage_text64_location'),
    ]
    with TemporaryDirectory(prefix='pfz-') as directory:
        inc = Path(directory) / 'staged.inc'
        exe = Path(directory) / 'host'
        def run(source, flags):
            inc.write_text(source)
            subprocess.run([os.getenv('CC', 'cc'), '-std=c11', *flags, '-I', directory,
                            '-I', xnu / 'osfmk', HERE / 'piano-pfz/host.c', '-o', exe], check=True)
            return subprocess.run([exe], capture_output=True, text=True)

        for flags in (['-O2'], ['-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']):
            result = run(src, flags)
            require(result.returncode == 0, result.stderr)
            require('APA=5 API=0 GPA=1 GPI=0 PAuth=1 PAuth2=1 FPAC=1 FPACCOMBINE=1' in result.stdout and
                    'APA=0 API=0 GPA=0 GPI=1 PAuth=0' in result.stdout, 'PAC field decode')
            print(*flags, result.stdout.splitlines()[-1])
        for old, new in mutations:
            result = run(replace(src, old, new), ['-O1'])
            require(result.returncode == 42, f'mutant {old} returned {result.returncode}: {result.stderr}')
    print(f'{len(mutations)} runtime mutants caught')


def audit(disassembly):
    rows = []
    labels = {}
    for line in disassembly.splitlines():
        if line.startswith('_') and line.endswith(':'):
            labels[line[:-1]] = len(rows)
        elif re.match(r'^[0-9a-f]{16}\s', line):
            pc, op, *args = line.split(None, 2)
            rows.append((int(pc, 16), op, ''.join(args)))
    require(rows and len(rows) * 4 <= 4096, 'text must fit one page')
    start = rows[0][0]
    for i, name in enumerate(('_pfz_enqueue', '_pfz_dequeue', '_pfz_tpidr_el0_update')):
        require(rows[i][1:] == ('b', name) and name in labels, 'jump table')
    require(all(row[1:] == ('brk', '#0x29a') for row in rows[3:32]), 'unused jump entries')
    allowed = set('add b b.ne bfi bl brk casa cbnz cbz clrex cmn ldp ldr ldxr lsr mov mrs msr '
                  'pacibsp retab stlr stp str svc wfe'.split())
    counts = Counter(op for _, op, _ in rows)
    require(counts.keys() <= allowed, f'unreviewed opcodes {counts.keys() - allowed}')
    require(counts['pacibsp'] == counts['retab'] == 8 and counts['casa'] == counts['stlr'] == 2 and
            counts['svc'] == counts['msr'] == counts['mrs'] == counts['bfi'] == 1, 'PFZ instructions')
    for i, (pc, op, args) in enumerate(rows):
        require(pc == start + 4 * i, 'disassembly gap')
        if i < labels['_pfz_enqueue']:
            require(op not in ('wfe', 'svc', 'bl'), 'blocking operation or call in PFZ')
        if op == 'pacibsp':
            require(rows[i + 1][1:] == ('stp', 'x29, x30, [sp, #-0x10]!'), 'signed frame save')
        if op == 'retab':
            require(rows[i - 1][1:] == ('ldp', 'x29, x30, [sp], #0x10'), 'signed frame restore')
        if op in ('b', 'bl', 'b.ne', 'cbz', 'cbnz'):
            dest = args.split()[-1]
            target = start + 4 * labels[dest] if dest in labels else int(dest, 16)
            require(start <= target < start + 4 * len(rows) and target % 4 == 0, 'external branch')
            if i < labels['_pfz_enqueue']:
                require(pc < target, 'PFZ loop')
        if op in ('msr', 'mrs'):
            require('TPIDR_EL0' in args, f'unexpected sysreg {args}')
        if op == 'bfi':
            require(args == 'x1, x0, #20, #44', 'TPIDR partition')
        if op == 'svc':
            require(args == '#0x80' and rows[i - 1][1:] == ('mov', 'x16, #-0x3a'), 'pfz_exit')
    return start, len(rows), labels['_pfz_enqueue']


def linked(kernel):
    def output(*args):
        return subprocess.check_output([*args, kernel], text=True)
    symbols = {name: int(addr, 16) for addr, name in
               re.findall(r'^([0-9a-f]+) . (\w+)$', output('nm', '-n'), re.M)}
    # otool may print either label at the first preemptible instruction.
    boundary = '_commpage_text_preemptible_functions'
    require(symbols[boundary] == symbols['_pfz_enqueue'], 'PFZ boundary alias')
    dis = output('otool', '-v', '-s', '__TEXT_EXEC', '__commpage_text')
    dis = dis.replace(boundary, '_pfz_enqueue')
    start, n, split = audit(dis)
    section = output('otool', '-l').split('sectname __commpage_text')[1].split('flags')[0]
    require('segname __TEXT_EXEC' in section and re.search(r'nreloc 0\b', section) and
            int(section.split('size ')[1].split()[0], 16) == 4 * n, 'section bounds/relocations')
    require(symbols[boundary] == start + split * 4, 'PFZ boundary')
    caught = reject_changes(audit, dis, [('TPIDR_EL0', 'SCTLR_EL1'), ('#20, #44', '#12, #52'),
                                         ('_pfz_enqueue', '_pfz_dequeue'), ('#-0x3a', '#-0x39'),
                                         ('\tcasa\t', '\tunknown\t'), ('\tpacibsp', '\twfe'),
                                         ('[sp], #0x10', '[sp], #0x20')])
    print(f'{n} instructions, {split * 4} PFZ bytes, {caught} disassembly mutants caught')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', nargs='?', type=Path)
    parser.add_argument('--kernel', type=Path)
    args = parser.parse_args()
    patch = PATCH.read_text()
    integration(patch)
    caught = reject_changes(integration, patch, [('config_arm_pfz ', ''), ('if (!started) {', 'if (started) {'),
                                                ('piano_specres_restore();', ''), ('x15, xzr', 'x14, xzr'),
                                                ('InvalidatePoU_IcacheRegion', 'removed'),
                                                ('_get_cpu_capabilities() & kHasFeatSPECRES', '1')])
    print(f'0163 integration checked, {caught} patch mutants caught')
    if args.xnu:
        host(args.xnu)
    if args.kernel:
        linked(args.kernel)


if __name__ == '__main__':
    main()
