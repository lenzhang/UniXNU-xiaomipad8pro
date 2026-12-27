#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-test k27 0149 (patches/k27/0149-k27-piano-perflevel2-and-cpufamily.patch).

    python3 tooling/k27/test-piano-perflevel.py [XNU] [--no-mutants]

Without XNU, the policy and the functions the patch adds are compiled out of the patch. With the source checkout
printed by tooling/kernel/daily-kernel.sh xnu (0149 applied), the same checks also run through the tree's real
sysctl_hw_generic (every hw.* OID it answers and hw.perflevel0/1.*), ml_cpu_up/down_update_counts,
cpuid_get_cpufamily, commpage_init_cpu_capabilities and the lines that fill hw.cacheconfig. Each build runs
optimized and under ASan/UBSan (the full build defines the BCM2837 AMP board, as the piano kernel is built).

Also checked: the patch adds osfmk/arm64/piano_perflevel_policy.h byte for byte, touches the six files it
should, and never sets a commpage SME bit or a FEAT_SME* flag. --no-mutants skips the broken copies (of the policy,
of the added functions and of the staged text) that every run otherwise wants caught.
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
POLICY_DIR = HERE / 'piano-perflevel'
HARNESS = POLICY_DIR / 'perflevel-host-test.c'
PATCH = REPO / 'patches/k27/0149-k27-piano-perflevel2-and-cpufamily.patch'
POLICY = 'osfmk/arm64/piano_perflevel_policy.h'
ARM64_MAKEFILE = 'osfmk/arm64/Makefile'
KERN_MIB = 'bsd/kern/kern_mib.c'
MACHINE_ROUTINES = 'osfmk/arm64/machine_routines.c'
CPUID = 'osfmk/arm/cpuid.c'
COMMPAGE = 'osfmk/arm/commpage/commpage.c'
# the patch's files, in its order
FILES = (KERN_MIB, COMMPAGE, CPUID, MACHINE_ROUTINES, ARM64_MAKEFILE, POLICY)
KERN_MIB_BLOCK_END = '#endif /* ARM64_BOARD_CONFIG_BCM2837 && __AMP__ */'   # k27 0100's guard, under which piano_oryon_topology exists
POLICY_INCLUDE = '#include <arm64/piano_perflevel_policy.h>'
# a name of the policy's (piano_perflevel_*, piano_cpufamily_*, piano_sme_*, PIANO_*); comments do not carry these
POLICY_NAME = r'\b(?:piano_perflevel_\w+|piano_cpufamily_\w+|piano_sme_\w+|PIANO_\w+)'
BCM = '#if defined(ARM64_BOARD_CONFIG_BCM2837)'
# k27 0100 defines piano_oryon_topology under this guard only, so everything that names it takes the same one
BCM_AMP = '#if defined(ARM64_BOARD_CONFIG_BCM2837) && __AMP__'


def parse(patch_text):
    """{path: {'added': [lines], 'removed': [lines]}} of a Git diff."""
    files, path, hunk = {}, None, False
    for line in patch_text.split('\n'):
        if line.startswith('diff --git '):
            path = line.split(' b/', 1)[1]
            files[path] = {'added': [], 'removed': []}
            hunk = False
        elif path is None:
            continue                      # the mail header
        elif line.startswith('@@'):
            hunk = True
        elif line.startswith(('+++ ', '--- ', 'index ', 'new file mode ', '\\ ')):
            continue
        elif hunk:
            if line.startswith('+'):
                files[path]['added'].append(line[1:])
            elif line.startswith('-'):
                files[path]['removed'].append(line[1:])
    return files


def once(lines, wanted, after=-1):
    """The index of the one line equal to `wanted` (past `after`); a clear stop otherwise."""
    found = [i for i in range(after + 1, len(lines)) if lines[i] == wanted]
    if len(found) != 1:
        raise SystemExit(f'expected exactly one line {wanted!r} (past line {after}), found {len(found)}')
    return found[0]


def first(lines, wanted, after=-1):
    """The index of the first line equal to `wanted` past `after`; a clear stop if there is none."""
    for i in range(after + 1, len(lines)):
        if lines[i] == wanted:
            return i
    raise SystemExit(f'no line {wanted!r} past line {after}')


def once_starting(lines, prefix, after=-1):
    """The index of the one line starting with `prefix` (past `after`)."""
    found = [i for i in range(after + 1, len(lines)) if lines[i].startswith(prefix)]
    if len(found) != 1:
        raise SystemExit(f'expected exactly one line starting {prefix!r} (past line {after}), found {len(found)}')
    return found[0]


def definition(lines, signature, above=1):
    """A function's lines: `above` lines above its signature line (its return type) through its closing brace."""
    start = once(lines, signature)
    if start < above:
        raise SystemExit(f'{signature!r}: no return type above it')
    return lines[start - above:first(lines, '}', start) + 1]


def slice_(lines, first, last):
    """The lines from `first` through `last`, each met exactly once, `last` after `first`."""
    return lines[once(lines, first):once(lines, last, once(lines, first)) + 1]


def block(lines, opening, closing):
    """The lines from the one line `opening` through the first line `closing` after it."""
    start = once(lines, opening)
    return lines[start:first(lines, closing, start) + 1]


def text(lines):
    return ''.join(line + '\n' for line in lines)


def slice_starting(lines, opening, closing):
    """The lines from the one starting with `opening` through the one starting with `closing` after it."""
    start = once_starting(lines, opening)
    return lines[start:once_starting(lines, closing, start) + 1]


def mib_init(mib):
    """The arm64 lines of kern_mib.c that fill hw.cacheconfig: from the second naming of the lowest level's type
    (the first is sysctl_hw_cachesize's) through `packages = 1;`."""
    first = '	cluster_type_t min_perflevel_cluster_type = cpu_type_for_perflevel('
    found = [i for i, line in enumerate(mib) if line.startswith(first)]
    if len(found) != 2:
        raise SystemExit(f'{KERN_MIB}: expected the lowest level\'s type to be named twice, found {len(found)}')
    return mib[found[1]:once(mib, '	packages = 1;', found[1]) + 1]


def patch_pieces(diff):
    """What the patch adds, as the three includes of the patch build."""
    added_mib = diff[KERN_MIB]['added']
    start = once(added_mib, 'extern _Atomic unsigned int piano_die_active_cpus[PIANO_PERFLEVELS];')
    functions = added_mib[start:once(added_mib, KERN_MIB_BLOCK_END, start)]
    return {
        'piano-machine-routines.inc': text(definition(diff[MACHINE_ROUTINES]['added'],
                                                      'piano_die_count_cpu(ml_topology_cpu_t *cpu, bool up)')),
        'piano-kern-mib.inc': text(functions),
        'piano-cpuid.inc': text(definition(diff[CPUID]['added'], 'piano_cpufamily(int *cpufamily)')),
    }


def header_constants(*sources):
    """The one-line #defines the staged code names, from the staged headers."""
    hw = 'NCPU|AVAILCPU|PAGESIZE|CACHELINE|L1ICACHESIZE|L1DCACHESIZE|L2CACHESIZE|L3CACHESIZE|L2SETTINGS|L3SETTINGS'
    patterns = (
        (sources[0], r'^#define (?:CPU_VID_|CPU_PART_)[^\n]+$'),          # osfmk/arm/cpuid.h
        (sources[1], r'^#define CPU(?:FAMILY|SUBFAMILY)_[^\n]+$'),       # osfmk/mach/machine.h
        (sources[2], r'^#define (?:kCache32|kCache64|kCache128|kUP|kNumCPUs|kNumCPUsShift|kFastThreadLocalStorage'
                      r'|kHasVfp|kHasFMA|kHasEvent|kHasFeatSME)[^\n]+$'),  # osfmk/arm/cpu_capabilities.h
        (sources[3], r'^#define HW_(?:' + hw + '|TARGET|PRODUCT|MACHINE|MODEL|USERMEM|EPOCH|VECTORUNIT)[^\n]+$'),
    )
    lines = []
    for source, pattern in patterns:
        found = re.findall(pattern, source.read_text(), re.MULTILINE)
        if not found:
            raise SystemExit(f'{source.name}: no constants matched')
        lines.extend(line for line in found if not line.endswith('\\'))
    return lines


def staged_pieces(xnu):
    """The staged tree's real code, as the includes of the full build."""
    mib = (xnu / KERN_MIB).read_text().split('\n')
    machine = (xnu / MACHINE_ROUTINES).read_text().split('\n')
    cpuid = (xnu / CPUID).read_text().split('\n')
    commpage = (xnu / COMMPAGE).read_text().split('\n')
    # the helper inside its #if, then the tree's own family and subfamily readers
    signature = once(cpuid, 'piano_cpufamily(int *cpufamily)')
    family_start = max(i for i in range(signature) if cpuid[i] == BCM)
    family_end = first(cpuid, '	return cpusubfamily;', signature)
    family = cpuid[family_start:family_end + 2]
    constants = slice_starting(mib, '#define CTLHW_RETQUAD', '#define HW_PERFLEVEL_NAME')
    constants += header_constants(xnu / 'osfmk/arm/cpuid.h', xnu / 'osfmk/mach/machine.h',
                                  xnu / 'osfmk/arm/cpu_capabilities.h', xnu / 'bsd/sys/sysctl.h')
    sme = text(block((xnu / 'osfmk/arm/misc_protos.h').read_text().split('\n'), 'typedef enum {',
                     '} arm_sme_version_t;')[1:-1])
    versions = re.findall(r'ARM_\w+', sme)
    if versions != ['ARM_SME_UNSUPPORTED', 'ARM_FEAT_SME', 'ARM_FEAT_SME2', 'ARM_FEAT_SME2p1', 'ARM_SME_VERSION_MAX']:
        raise SystemExit(f'arm_sme_version_t is {versions}, not the 0, 1, 2, 3 the policy assumes')
    common = (xnu / 'osfmk/arm/machine_routines_common.c').read_text().split('\n')
    readers = [block(common, 'const char *cluster_type_names[MAX_CPU_TYPES] = {', '};')]
    for signature in ('ml_cpu_get_info_type(ml_cpu_info_t * ml_cpu_info, cluster_type_t cluster_type)',
                      'ml_get_cpu_number_type(cluster_type_t cluster_type, bool logical, bool available)',
                      'ml_get_cluster_type_name(cluster_type_t cluster_type, char *name, size_t name_size)',
                      'ml_cpu_cache_sharing(unsigned int level, cluster_type_t cluster_type, bool include_all_cpu_types __unused)',
                      'ml_get_cpu_types(void)'):
        readers.append(definition(common, signature))
    return {
        'piano-machine-common.inc': text([line for reader in readers for line in reader + ['']]),
        'piano-machine-routines.inc': text(definition(machine, 'piano_die_count_cpu(ml_topology_cpu_t *cpu, bool up)') +
                                          definition(machine, 'ml_cpu_up_update_counts(int cpu_id)') +
                                          definition(machine, 'ml_cpu_down_update_counts(int cpu_id)')),
        'piano-kern-mib.inc': text(slice_(mib, 'cluster_type_t cpu_type_for_perflevel(int perflevel);',
                                          '	return SYSCTL_RETURN(req, cachesize);') + ['}']),
        'piano-cpuid.inc': text(family),
        'piano-commpage.inc': text(definition(commpage, 'commpage_init_cpu_capabilities( void )')),
        'piano-mib-init.inc': text(mib_init(mib)),
        'piano-constants.inc': text(constants),
    }


# The patch's shape: the files in order, with additions only.
# The only added lines that may name a commpage SME bit or a FEAT_SME* flag: none of them sets one.
SME_STATEMENTS = frozenset((
    '\t_Static_assert(PIANO_KHASFEAT_SME == kHasFeatSME && PIANO_KHASFEAT_SME2 == kHasFeatSME2 &&',
    '\t    PIANO_KHASFEAT_SME2P1 == kHasFeatSME2p1, "the policy\'s SME bits are the commpage\'s");',
    '\tbits = piano_sme_capabilities(bits, arm_sme_version());',
    '\tpiano_sme_flags(bits, &gARM_FEAT_SME, &gARM_FEAT_SME2, &gARM_FEAT_SME2p1);',
))


def check_patch_shape(diff):
    if tuple(diff) != FILES:
        raise SystemExit(f'the patch touches {tuple(diff)}, expected {FILES}')
    for path in FILES:
        if diff[path]['removed']:
            raise SystemExit(f'{path}: the patch removes lines: {diff[path]["removed"]}')
    # A file that names the policy includes it: a host build would not see the missing include.
    for path in (KERN_MIB, COMMPAGE, CPUID, MACHINE_ROUTINES):
        uses = any(re.search(POLICY_NAME, line) for line in diff[path]['added'])
        if uses != (POLICY_INCLUDE in diff[path]['added']):
            raise SystemExit(f'{path}: ' + ('names the policy without including it' if uses else
                                            'includes the policy it does not name'))
    for path in (KERN_MIB, MACHINE_ROUTINES):
        for line in diff[path]['added']:
            if line.startswith(BCM) and line != BCM_AMP:
                raise SystemExit(f'{path}: a guard without __AMP__ around code that names k27 0100\'s topology')
    for path in FILES:
        for line in diff[path]['added']:
            if ('kHasFeatSME' in line or 'gARM_FEAT_SME' in line) and line not in SME_STATEMENTS:
                raise SystemExit(f'{path}: an added line names an SME bit or flag: {line!r}')
            if re.search(r'FEAT_SME\w*\s*=\s*1\b', line) or re.match(r'#define\s+(?!PIANO_)\w*SME', line):
                raise SystemExit(f'{path}: an added line sets an SME flag or defines an SME bit: {line!r}')
    return sum(len(diff[path]['added']) for path in FILES), sum(len(diff[path]['removed']) for path in FILES)


# Broken copies of the policy, of the added functions and of the staged text: every one must be caught.
MUTANTS = (
    ('the argument no longer turns the levels off', POLICY_DIR / 'piano_perflevel_policy.h',
     '\treturn enabled && oryon_topology &&', '\treturn (enabled || !enabled) && oryon_topology &&'),
    ('a 4+4 shape is reported as two levels', POLICY_DIR / 'piano_perflevel_policy.h',
     'perf_die_cpus == PIANO_PERFLEVEL_PERF_CPUS && prime_die_cpus == PIANO_PERFLEVEL_PRIME_CPUS;',
     'perf_die_cpus >= 1u && prime_die_cpus >= 1u;'),
    ('level 1 counts the Prime die', POLICY_DIR / 'piano_perflevel_policy.h',
     '\t\treturn (int)PIANO_PERFLEVEL_PERF_DIE;', '\t\treturn (int)PIANO_PERFLEVEL_PRIME_DIE;'),
    ('the SME2 bit is left at SME version 1', POLICY_DIR / 'piano_perflevel_policy.h',
     '\tif (sme_version < PIANO_ARM_FEAT_SME2) {', '\tif (sme_version < PIANO_ARM_FEAT_SME) {'),
    ('the family without an argument is UNKNOWN', POLICY_DIR / 'piano_perflevel_policy.h',
     'argument_found ? (uint32_t)argument : PIANO_CPUFAMILY_DEFAULT',
     '(argument_found || !argument_found) ? (uint32_t)argument : PIANO_CPUFAMILY_DEFAULT'),
    ('every CPU reports the family', POLICY_DIR / 'piano_perflevel_policy.h',
     '\treturn implementor == PIANO_CPU_VID_QUALCOMM;',
     '\treturn implementor == PIANO_CPU_VID_QUALCOMM || implementor != PIANO_CPU_VID_QUALCOMM;'),
    ("a level's cache geometry is the E type's", 'piano-kern-mib.inc',
     '\t\tml_cpu_get_info_type(&cpu_info, CLUSTER_TYPE_P);\n\t\tval = (int)cpu_info.l2_cache_size;',
     '\t\tml_cpu_get_info_type(&cpu_info, CLUSTER_TYPE_E);\n\t\tval = (int)cpu_info.l2_cache_size;'),
    ('a level counts all its CPUs, up or not', 'piano-kern-mib.inc',
     '\t\tval = (int)piano_hw_die_cpus((unsigned int)die, true);', '\t\tval = (int)piano_hw_die_cpus((unsigned int)die, false);'),
    # the staged text
    ('landmine 1: the OIDs outside the levels take the reported count', 'piano-kern-mib.inc',
     '\t\tperflevel = n_perflevels - 1;', '\t\tperflevel = piano_hw_nperflevels(n_perflevels) - 1;'),
    ('landmine 2: hw.cachelinesize follows the level', 'piano-kern-mib.inc',
     '\tif (arg2 == HW_CACHELINE && piano_hw_split_levels()) {', '\tif (arg2 == HW_CACHELINE && false) {'),
    ('landmine 3: hw.nperflevels keeps the kernel\'s count', 'piano-kern-mib.inc',
     '\treturn piano_hw_split_levels() ? PIANO_PERFLEVELS : n_perflevels;', '\treturn n_perflevels;'),
    ('the level OIDs go on through the stock switch', 'piano-kern-mib.inc',
     '\t\tif (piano_hw_split_levels()) {\n\t\t\treturn sysctl_hw_piano_level(req, perflevel, arg2);\n\t\t}',
     '\t\tif (false) {\n\t\t\treturn sysctl_hw_piano_level(req, perflevel, arg2);\n\t\t}'),
    ('the commpage keeps an advertised SME bit', 'piano-commpage.inc',
     '\tbits = piano_sme_capabilities(bits, arm_sme_version());', '\tbits |= 0;'),
    ('a cleared SME bit leaves its flag', 'piano-commpage.inc',
     '\tpiano_sme_flags(bits, &gARM_FEAT_SME, &gARM_FEAT_SME2, &gARM_FEAT_SME2p1);', '\t(void)bits;'),
    ('the family is reported for every implementor', 'piano-cpuid.inc',
     "\tif (!piano_cpufamily_reported(cpuid_info()->arm_info.arm_implementor)) {", '\tif (false) {'),
    ('the family is reported for no implementor', 'piano-cpuid.inc',
     "\tif (!piano_cpufamily_reported(cpuid_info()->arm_info.arm_implementor)) {", '\tif (true) {'),
)
# the first eight break the patch's own code; the rest, a staged tree's text
PATCH_MUTANTS, STAGED_MUTANTS = MUTANTS[:8], MUTANTS[8:]


def build_and_run(case_root, files, sanitized, full):
    """Compile the harness with `files` written beside it and run it; its output, or the failure."""
    case_root.mkdir()
    for name, content in files.items():
        (case_root / name).write_text(content)
    # a copy beside its includes: a quoted include looks there first, never in the repository's directory
    harness = case_root / HARNESS.name
    shutil.copy(HARNESS, harness)
    binary = case_root / 'test'
    command = [os.environ.get('CC', 'cc'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-I', str(case_root)]
    command += ['-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if sanitized else ['-O2']
    if full:
        # the tree's own code is not -Wextra clean (kernel builds do not ask for it)
        command += ['-DPIANO_TEST_FULL_HANDLER', '-DARM64_BOARD_CONFIG_BCM2837=1', '-D__AMP__=1',
                    '-Wno-sign-compare', '-Wno-void-pointer-to-int-cast']
    command += [str(harness), '-o', str(binary)]
    compiled = subprocess.run(command, capture_output=True, text=True)
    if compiled.returncode:
        return f'does not compile:\n{compiled.stderr}'
    ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=300)
    return ''.join((ran.stdout, ran.stderr))


def run(args):
    patch_text = PATCH.read_text()
    diff = parse(patch_text)
    added, removed = check_patch_shape(diff)
    print(f'0149: {len(FILES)} files, {added} lines added, {removed} removed; no added line sets an SME bit or flag', flush=True)

    xnu = args.xnu.resolve(strict=True) if args.xnu else None
    header = POLICY_DIR / 'piano_perflevel_policy.h'
    with tempfile.TemporaryDirectory(prefix='piano-perflevel-') as directory:
        root = Path(directory)
        patched = root / 'patched'
        patched.mkdir()
        applied = subprocess.run(['git', f'--git-dir={root / ".git"}', 'apply', '--no-index',
                                  f'--include=*/{Path(POLICY).name}', '--whitespace=nowarn', str(PATCH)], env=GIT_ENV,
                                 cwd=patched, capture_output=True, text=True)
        if applied.returncode:
            raise SystemExit(f'{PATCH.name}: {applied.stderr.strip()}')
        policy = (patched / POLICY).read_text()
        if (patched / POLICY).read_bytes() != header.read_bytes():
            raise SystemExit(f'{PATCH.name} does not give {header.name} byte for byte')
        print(f'0149: gives {header.name} byte for byte', flush=True)

        patch_files = {Path(POLICY).name: policy, **patch_pieces(diff)}
        modes = [('the patch', False, patch_files)]
        if xnu is not None:
            staged_files = {**patch_pieces(diff), **staged_pieces(xnu)}
            staged_policy = (xnu / POLICY).read_bytes()
            if staged_policy != header.read_bytes():
                raise SystemExit(f'{xnu / POLICY}: differs from {header.name}')
            staged_files[Path(POLICY).name] = staged_policy.decode()
            modes.append(('the staged tree', True, staged_files))

        cases = 0
        for label, full, files in modes:
            for sanitized in (False, True):
                out = build_and_run(root / f'case{cases}', files, sanitized, full)
                cases += 1
                if not out.startswith('piano-perflevel:'):
                    print(out, end='')
                    raise SystemExit(f'{label}, {"ASan/UBSan" if sanitized else "optimized"}: the harness failed')
                print(f'{label}, {"ASan/UBSan" if sanitized else "optimized"}: {out.strip()}', flush=True)

        if args.no_mutants:
            return
        caught = 0
        for staged, name, target, old, new in ([(False, *m) for m in PATCH_MUTANTS] +
                                               [(True, *m) for m in STAGED_MUTANTS]):
            if staged and xnu is None:
                continue
            files = dict(modes[-1][2] if staged else patch_files)
            key = target.name if isinstance(target, Path) else target
            if files[key].count(old) != 1:
                raise SystemExit(f'mutant "{name}": its line is in {key} {files[key].count(old)} times')
            files[key] = files[key].replace(old, new)
            out = build_and_run(root / f'mutant{caught}', files, False, staged)
            if out.startswith('piano-perflevel:') or out.startswith('does not compile'):
                print(out, end='')
                raise SystemExit(f'mutant not caught by a check: {name}')
            caught += 1
            why = out.strip().splitlines()[0].strip().replace(str(root) + '/', '')
            print(f'caught: {name}: {why}', flush=True)
        skipped = len(STAGED_MUTANTS) if xnu is None else 0
        print(f'piano-perflevel: {caught} broken copies caught'
              + (f'; the {skipped} that break the staged text need a checkout' if skipped else ''), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('xnu', nargs='?', type=Path, help='a staged checkout with 0149 applied')
    parser.add_argument('--no-mutants', action='store_true', help='do not run the broken copies')
    args = parser.parse_args()
    try:
        run(args)
    except SystemExit:
        raise
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.exit(2, f'test-piano-perflevel: {error}\n')


if __name__ == '__main__':
    main()
