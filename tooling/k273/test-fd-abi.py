#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Run the 27.3 kernel's own descriptor and at-system-call code on the host (fd-abi/fd_abi_host.c).

    python3 -B tooling/k273/test-fd-abi.py [XNU] [--no-mutants]

The kernel functions, their system call table and argument layouts come out of a staged k273 XNU tree: XNU, a build's tree, or the
needed files staged here from the local mirror. The same scenarios run at three points of patches/k273: 0001 alone, 0003 (the
series before 0005) and 0005. Each point must fail exactly the scenarios its missing patches explain.
"""
import argparse
import os
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
sys.path.insert(0, str(ROOT / 'tooling/k27'))
from k27_xnu_input import resolve_xnu  # noqa: E402

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

PATCHES = {name[:4]: ROOT / 'patches/k273' / name for name in (
    '0002-k273-pipe2-retval-abi.patch', '0003-k273-pipe2-clofork.patch',
    '0005-bsd-complete-darwin26-clofork-and-at-syscall-semantics.patch')}
DESCRIP, GUARDED, PIPE, EVENT, VFS, CALLS = (f'bsd/{name}' for name in (
    'kern/kern_descrip.c', 'kern/kern_guarded.c', 'kern/sys_pipe.c', 'kern/kern_event.c', 'vfs/vfs_syscalls.c',
    'dev/arm/systemcalls.c'))
HEADERS = ('bsd/sys/fcntl.h', 'bsd/sys/fcntl_private.h', 'bsd/sys/attr.h', 'bsd/sys/guarded.h', 'bsd/sys/namei.h')
HELPER = 'bsd/kern/k27_fd_clofork.h'
NEEDED = (DESCRIP, GUARDED, PIPE, EVENT, VFS, CALLS, *HEADERS, HELPER, 'bsd/sys/filedesc.h', 'bsd/sys/file_internal.h',
          'bsd/kern/syscalls.master', 'bsd/kern/makesyscalls.sh')

FUNCTIONS = (
    (DESCRIP, 'fg_alloc_init fg_ref procfdtbl_reservefd procfdtbl_releasefd procfdtbl_waitfd procfdtbl_clearfd fdrelse finishdup '
              'fdt_exec fdt_fork fdalloc fileproc_alloc_init fileproc_free falloc_withinit fp_lookup fp_get_noref_locked fp_drop '
              'fp_free fp_close_and_unlock close_nocancel sys_dup dup2 sys_dup2 sys_dup3 dup2_flags sys_fcntl_out '
              'sys_fcntl_nocancel'),
    (GUARDED, 'guarded_fileproc_alloc guarded_fileproc_init guarded_fileproc_copy_guard guarded_fileproc_unguard fp_isguarded '
              'fp_guard_exception'),
    (PIPE, 'pipe pipe2 pipe_common'),
    (EVENT, 'kqueue_internal kqueue'),
    (VFS, 'nameiat fchflagsat fsctl fsctlat fsctlat_internal'),
    (CALLS, 'arm_prepare_u64_syscall_return'),
)
# number: handler, as 27.3's libsystem_kernel calls them
CALL_NUMBERS = {41: 'sys_dup', 42: 'pipe', 90: 'sys_dup2', 148: 'pipe2', 149: 'sys_dup3', 214: 'fchflagsat', 242: 'fsctl',
                249: 'fsctlat', 362: 'kqueue', 406: 'sys_fcntl_nocancel'}
CONSTANTS = re.compile(r'(?:O_\w+|AT_\w+|FSOPT_\w+|NAMEI_\w+|GUARD_(?:CLOSE|DUP|TYPE_FD)|FD_CLO\w+|F_DUPFD\w*|F_[GS]ETF[DL]|'
                       r'FREAD|FWRITE|FEXEC|FNONBLOCK|FWASWRITTEN|[OF]FLAGS)')

SETFD = {'setfd_sets_close_on_fork', 'setfd_clears_close_on_fork', 'setfd_leaves_the_other_end_alone'}
DUPFD = {'dupfd_clofork', 'dupfd_clofork_failures'}
BEFORE_0005 = SETFD | DUPFD | {'fchflagsat_refuses_at_unique', 'fsctlat_stays_beneath'}
PIPE2 = {'pipe2_returns_both_ends', 'pipe2_flags_one_at_a_time'}
GETFD = {'getfd_reports_both_flags'}
GUARD = 'setfd_keeps_a_guarded_descriptor_from_the_child'
KQUEUE = 'setfd_keeps_a_kqueue_from_the_child'

MUTANTS = (
    ('one return register', 'pipe_common(p, uap->flags, retval)', '(pipe_common(p, uap->flags, retval) ?: (retval[1] = 0))', PIPE2),
    ('write end without its flags', 'wf->fp_flags |= fp_flags;', '', PIPE2),
    ('fork ignores the flag', '((ofp->fp_flags & FP_CLOFORK) && !in_exec) ||', '',
     PIPE2 | SETFD - {'setfd_clears_close_on_fork'} | {GUARD, 'dupfd_clofork', 'neighbouring_dups'}),
    ('exec honours the fork flag', '((ofp->fp_flags & FP_CLOFORK) && !in_exec) ||', '(ofp->fp_flags & FP_CLOFORK) ||',
     {'pipe2_flags_one_at_a_time', 'setfd_sets_close_on_fork', 'setfd_leaves_the_other_end_alone', 'dupfd_clofork'}),
    ('F_GETFD without the fork flag', '((fp->fp_flags & FP_CLOFORK) ? FD_CLOFORK : 0);', '0;', GETFD),
    ('F_DUPFD_CLOFORK as F_DUPFD', '(cmd == F_DUPFD_CLOFORK ? FP_CLOFORK : 0)', '0', {'dupfd_clofork'}),
    ('F_SETFD without the guard', 'fp->fp_guard_attrs, FILEGLOB_DTYPE(fp->fp_glob))', '0, FILEGLOB_DTYPE(fp->fp_glob))', {GUARD}),
    ('F_SETFD without the type', 'fp->fp_guard_attrs, FILEGLOB_DTYPE(fp->fp_glob))', 'fp->fp_guard_attrs, DTYPE_VNODE)', {KQUEUE}),
    ('AT_UNIQUE looked up', 'AT_SYMLINK_NOFOLLOW_ANY | AT_RESOLVE_BENEATH)) {\n\t\treturn EINVAL;',
     'AT_SYMLINK_NOFOLLOW_ANY | AT_RESOLVE_BENEATH | AT_UNIQUE)) {\n\t\treturn EINVAL;', {'fchflagsat_refuses_at_unique'}),
    ('beneath dropped', 'if (options & FSOPT_RESOLVE_BENEATH) {', 'if (0) {', {'fsctlat_stays_beneath'}),
    ('beneath always', 'if (options & FSOPT_RESOLVE_BENEATH) {', 'if (1) {', {'fsctlat_paths'}),
)
HELPER_MUTANTS = (
    ('guard needs GUARD_CLOSE', 'if (guard_attrs != 0)', 'if (guard_attrs & GUARD_CLOSE)', {GUARD}),
    ('kqueue not enforced', 'case DTYPE_KQUEUE:', '', {KQUEUE}),
    ('never cleared', '~(unsigned int)FP_CLOFORK', '~0u', {'setfd_clears_close_on_fork'}),
    ('other bits lost', 'return fp_flags | FP_CLOFORK;', 'return FP_CLOFORK;', {'setfd_sets_close_on_fork'}),
)


def function(source, name):
    match = re.search(r'((?:^[A-Za-z_][\w *]*\n)+)' + name + r'\([^;{]*\)\n\{.*?^\}\n', source, re.M | re.S)
    if not match or len(re.findall(rf'^{name}\([^;{{]*\)\n\{{', source, re.M)) != 1:
        raise ValueError(f'expected one definition of {name}')
    return match[0]


def between(source, start, end):
    first = source.index(start)
    return source[first:source.index(end, first) + len(end)] + '\n'


def kernel_types(xnu):
    text = ''
    for header in HEADERS:
        for match in re.finditer(r'^#define[ \t]+(\w+)(?:\([^)]*\))?[ \t]+.*$', (xnu / header).read_text(), re.M):
            if CONSTANTS.fullmatch(match[1]):
                text += f'#undef {match[1]}\n{match[0]}\n'
    files = (xnu / 'bsd/sys/file_internal.h').read_text()
    table = (xnu / 'bsd/sys/filedesc.h').read_text()
    text += ''.join(re.findall(r'^#define NDFILE.*\n|^#define NDEXTENT.*\n|^#define UF_\w+.*\n', table, re.M))
    text += between(table, '__options_decl(filedesc_flags_t', '#define FILEDESC_FORK_INHERITED_MASK (FD_CHROOT)')
    text += between(table, 'struct filedesc {', '\n};')
    return text + between(files, '__options_decl(fileproc_vflags_t', '#define FG_NOPROC       ((struct proc *)~0UL)')


def kernel_code(xnu, generated):
    parts = []
    for path, names in FUNCTIONS:
        source = (xnu / path).read_text()
        for name in names.split():
            code = function(source, name)
            if name == 'sys_fcntl_nocancel':
                # Up to F_GETFL; the commands after it need whole filesystems. An unknown command on a file that is no
                # vnode ends in the default case's EBADF, on a vnode in the filesystem's ENOTTY.
                head, _ = code.split('\tcase F_SETFL:\n', 1)
                if 'case F_GETFL:' not in head or '\nout:\n\treturn sys_fcntl_out(p, fd, fp, error);\n}' not in code:
                    raise ValueError('sys_fcntl_nocancel changed shape')
                code = head + '\tdefault:\n\t\terror = fp->f_type == DTYPE_VNODE ? ENOTTY : EBADF;\n\t\tgoto out;\n\t}\n' \
                    'out:\n\treturn sys_fcntl_out(p, fd, fp, error);\n}\n'
            parts.append(code)
    guarded = (xnu / GUARDED).read_text()
    vfs = (xnu / VFS).read_text()
    flags = re.search(r'\tif \(flags & O_CLOEXEC\) \{\n\t\tfp->fp_flags \|= FP_CLOEXEC;\n\t\}\n'
                      r'\tif \(flags & O_CLOFORK\) \{\n\t\tfp->fp_flags \|= FP_CLOFORK;\n\t\}\n', vfs)
    context = re.search(r'#define SYS_FCNTL_DECLARE_VFS_CONTEXT\(context\) \\\n(?:.*\\\n)*.*\n', (xnu / DESCRIP).read_text())
    prototypes = [re.sub(r'\n\{.*', ';\n', code, flags=re.S) for code in parts]
    layouts = (generated / 'sysproto.h').read_text()
    entries = (generated / 'init_sysent.c').read_text()
    text = between(layouts, '#if CONFIG_REQUIRES_U32_MUNGING\n#define\tPAD_(t)', '#define\tPADR_(t)\t0\n#endif')
    rows = []
    for number, handler in CALL_NUMBERS.items():
        row, = re.findall(rf'^\t(\{{.*\}}), +/\* {number} = {handler} \*/$', entries, re.M)
        rows.append(f'\t[{number}] = {row},\n')
    for name in sorted(set(re.findall(r'AC\((\w+)\)', ''.join(rows))) | {'pipe_args', 'kqueue_args'}):
        text += between(layouts, f'struct {name} {{', '\n};')
    munges = ''.join(f'#define {name} NULL\n' for name in sorted(set(re.findall(r'munge_\w+', ''.join(rows)))))
    helper = '#include "k27_fd_clofork.h"\n' if '#include "k27_fd_clofork.h"' in (xnu / DESCRIP).read_text() else ''
    return ''.join((text, between(guarded, 'struct gfp_crarg {', '\n};'), helper, context[0], *prototypes,
                    'static void open1_descriptor_flags(struct fileproc *fp, int flags)\n{\n', flags[0], '}\n', *parts, munges,
                    '#define AC(name) (sizeof(struct name) / sizeof(syscall_arg_t))\n',
                    'static const struct sysent table[] = {\n', *rows, '};\n'))


def failures(work, code, types, include, leases=1, sanitize=False):
    work.mkdir(parents=True, exist_ok=True)
    (work / 'kernel_code.h').write_text(code)
    (work / 'kernel_types.h').write_text(types)
    exe = work / 'fd-abi'
    # The kernel's own sources leave unused parameters and labels behind; everything else stays an error.
    command = [os.environ.get('CC', 'clang'), '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused', '-Wno-sign-compare',
               '-Wno-unused-parameter', f'-DCONFIG_FILE_LEASES={leases}', '-I', work, '-I', include,
               HERE / 'fd-abi/fd_abi_host.c', '-o', exe]
    command += ['-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if sanitize else ['-O0']
    subprocess.run(command, check=True)
    result = subprocess.run([exe], capture_output=True, text=True, timeout=120)  # it runs in milliseconds; a loaded host is slow to start it
    lines = result.stdout.splitlines()
    failed = {line.split()[1].rstrip(':') for line in lines if line.startswith('FAIL ')}
    if result.returncode != (42 if failed else 0) or not lines:
        raise RuntimeError(f'the model stopped ({result.returncode}):\n{result.stdout}{result.stderr}')
    return failed, lines


def reverse(tree, number):
    subprocess.run(['git', '-C', tree, '--git-dir=/dev/null', 'apply', '--reverse', '--whitespace=nowarn', PATCHES[number]], check=True, env=GIT_ENV)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('xnu', nargs='?', type=Path)
    parser.add_argument('--no-mutants', action='store_true')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix='piano-fd-abi-') as scratch:
        scratch = Path(scratch)
        xnu = resolve_xnu(args.xnu, NEEDED, scratch / 'staged')
        if xnu is None:
            print('SKIP: staged k273 XNU tree not found (pass XNU or provide K27_SOURCE_REPO and K27_BASELINE_DIR)')
            return
        points = {}
        for name, missing in (('0005', ()), ('0003', ('0005',)), ('0001', ('0005', '0003', '0002'))):
            tree = points[name] = scratch / name
            for path in NEEDED:
                (tree / path).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(xnu / path, tree / path)
            for number in missing:
                reverse(tree, number)
        generated = scratch / 'generated'
        generated.mkdir()
        subprocess.run(['bash', points['0005'] / 'bsd/kern/makesyscalls.sh', points['0005'] / 'bsd/kern/syscalls.master'],
                       cwd=generated, check=True)
        built = {name: (kernel_code(tree, generated), kernel_types(tree)) for name, tree in points.items()}
        code, types = built['0005']
        include = points['0005'] / 'bsd/kern'
        helper = (points['0005'] / HELPER).read_text()
        problems = []

        def point(name, leases, expected):
            failed, lines = failures(scratch / f'run-{name}-{leases}', *built[name], points[name] / 'bsd/kern', leases, name == '0005')
            if failed != expected:
                problems.append(f'{name}: unexpected {sorted(failed ^ expected)}\n  ' + '\n  '.join(lines))
            return f'patches/k273 through {name}, file leases {leases}: {len(lines) - len(failed)} passed, {len(failed)} failed'

        def mutant(index, name, old, new, expected, in_helper):
            source = helper if in_helper else code
            if old not in source:
                raise ValueError(f'mutation site missing for {name}')
            work = scratch / f'mutant-{index}'
            work.mkdir()
            (work / 'k27_fd_clofork.h').write_text(helper.replace(old, new, 1) if in_helper else helper)
            failed, lines = failures(work, code if in_helper else code.replace(old, new, 1), types, work)
            if failed != expected:
                problems.append(f'mutant {name}: caught by {sorted(failed)}, expected {sorted(expected)}\n  ' + '\n  '.join(lines))
            return f'caught {name}: {", ".join(sorted(failed))}'

        with ThreadPoolExecutor(4) as pool:
            jobs = [pool.submit(point, '0005', 1, set()), pool.submit(point, '0005', 0, set()),
                    pool.submit(point, '0003', 1, BEFORE_0005), pool.submit(point, '0001', 1, BEFORE_0005 | PIPE2 | GETFD)]
            if not args.no_mutants:
                jobs += [pool.submit(mutant, index, *row, index >= len(MUTANTS))
                         for index, row in enumerate(MUTANTS + HELPER_MUTANTS)]
            for job in jobs:
                print(job.result())
        if problems:
            sys.exit('\n'.join(problems))


if __name__ == '__main__':
    main()
