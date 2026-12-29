#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare N58 against a pre-N58 k273 source tree or the seven baseline patches.

--baseline uses the complete board file and split-slide implementation carried
in the DroidVM patches. For unrelated XNU lines outside the patch contexts
it leaves gaps. --before reads the six files from an already staged tree.
All patching and host compilation happen in a disposable directory.
"""
import argparse
import importlib
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import os

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(ROOT / 'tooling/kernel'))
source = importlib.import_module('k27-source')
BOARD = 'config/MASTER.arm64.bcm2837'
PAGER = 'osfmk/vm/vm_shared_region_pager.c'
IPC = 'osfmk/ipc/ipc_port.h'
IOKIT = 'iokit/conf/Makefile.template'
PANIC = 'bsd/kern/kern_sysctl.c'
CONSOLE = 'osfmk/console/serial_console.c'
FILES = (BOARD, PAGER, IPC, IOKIT, PANIC, CONSOLE)


def apply(tree, patch, *files):
    subprocess.run(['git', '--git-dir=/dev/null', 'apply', '--no-index', '--whitespace=nowarn',
                    *('--include=' + f for f in files), patch], cwd=tree, check=True, env=GIT_ENV)


def hunks(patch, name, after=False):
    """Read the real before/after lines of each hunk for a sparse host export."""
    diff = patch.read_text().split('+++ b/' + name + '\n')[1].split('\ndiff --git ')[0]
    for part in re.split(r'^@@ -', diff, flags=re.M)[1:]:
        header, *body = part.splitlines()
        first, count = map(int, header.split()[int(after)].lstrip('+').split(','))
        lines = [line[1:] for line in body if not line.startswith('-' if after else '+')]
        yield first, lines[:count]


def sparse(tree, name, chunks):
    dest = tree / name
    dest.parent.mkdir(parents=True, exist_ok=True)
    lines = dest.read_text().splitlines() if dest.exists() else []
    for first, body in chunks:
        assert len(lines) < first
        lines.extend([''] * (first - 1 - len(lines)))
        lines.extend(body)
    dest.write_text('\n'.join(lines) + '\n')


def stage_context(tree, baseline, plan, config):
    # 0002 supplies the entire large-slide branch. 0009 adds signing and
    # 0013 releases the source and its placeholder before the first neighbour.
    for path in plan:
        group, name = path.split('/')
        if group == 'baseline':
            if name[:4] not in ('0001', '0002', '0007', '0009', '0013', '0038', '0049'):
                continue
            patch = baseline / name
        elif group == 'k27' and 'full-launch-1227' not in name:
            patch = ROOT / 'patches' / path
        else:
            continue
        if name.startswith('0002-'):
            sparse(tree, PAGER, hunks(patch, PAGER))
        if name.startswith('0013-'):
            sparse(tree, PAGER, [list(hunks(patch, PAGER))[-1]])
        data = patch.read_bytes()
        if any(f'+++ b/{f}\n'.encode() in data for f in (PAGER, BOARD)):
            apply(tree, patch, PAGER, BOARD)
    # Stock guard and Makefile contexts are the removed/context lines of 0190.
    for name in (IPC, IOKIT, PANIC):
        sparse(tree, name, hunks(config, name))
    # The two console include blocks come from Piano, independently of 0190.
    def console(n):
        return list(hunks(next((ROOT / 'patches/k27').glob(n + '-*.patch')), CONSOLE, True))
    head = console('0175')[0]
    middle, tests = console('0171')[:2]
    assert head[1][-2:] == middle[1][:2]
    sparse(tree, CONSOLE, [head, (head[0] + len(head[1]), middle[1][2:]), tests])


def options(tree):
    text = (tree / BOARD).read_text()
    groups = {n: v.split() for n, v in re.findall(r'^#\s+(\w+)\s*=\s*\[([^]]*)\]', text, re.M)}

    def expand(token):
        if token in groups:
            for member in groups[token]:
                yield from expand(member)
        else:
            yield token

    return {n: set(expand(n)) for n in ('DEVELOPMENT', 'DEBUG', 'KASAN', 'SPTM', 'RELEASE')}


def preprocess(fragment, *macros):
    return subprocess.check_output(['cc', '-E', '-P', '-x', 'c', '-',
                                    *('-D' + m for m in macros)], input=fragment, text=True)


def configuration(tree, original):
    sets = options(tree)
    dev = sets['DEVELOPMENT']
    print('Board selections', *(f'{k}={len(v)}' for k, v in sets.items()))
    print('Removed', sorted(original['DEVELOPMENT'] - dev), 'added', sorted(dev - original['DEVELOPMENT']))
    keep = {'development', 'config_ext_paniclog', 'config_proc_resource_limits', 'config_arm_pfz',
            'config_skip_precise_user_kernel_time', 'dynamic_codesigning'}
    debug = {'mach_assert', 'config_xnupost'}
    tracking = {'proc_ref_debug', 'iokitstats', 'iotracking', 'lock_stats', 'config_iotrace',
                'config_memory_microstackshot', 'importance_trace', 'ubsan_minimal'}
    expected = dict(original, DEVELOPMENT=original['DEVELOPMENT'] - debug)
    checks = {'options': sets == expected and keep <= dev and not (debug | tracking) & dev and
              all(debug <= sets[k] for k in ('DEBUG', 'KASAN', 'SPTM'))}
    flags = (tree / IOKIT).read_text()
    checks['IOKit'] = all(f'CFLAGS_{k} += -DIOASSERT={int(k == "DEBUG")}' in flags
                          for k in ('RELEASE', 'DEVELOPMENT', 'DEBUG'))
    ipc = (tree / IPC).read_text()
    at = ipc.index('xnu_static_assert_struct_size(struct ipc_port,')
    layout = ipc[ipc.rindex('#if', 0, at):ipc.index('\n', ipc.index('#endif', at))]
    checks['IPC'] = all(f'ipc_port, {size})' in preprocess(layout, mode, f'MACH_ASSERT={asserts}')
                        for mode, asserts, size in [('DEVELOPMENT', 0, 144), ('DEBUG', 1, 160)])
    sysctl = (tree / PANIC).read_text()
    at = sysctl.index('SYSCTL_PROC(_debug, OID_AUTO, panic_test,')
    guard = sysctl[sysctl.rindex('#if __arm64__', 0, at):].splitlines()[0]
    checks['POST'] = all(('selected' in preprocess(guard + '\nselected\n#endif\n',
                                                  '__arm64__', mode, f'CONFIG_XNUPOST={post}')) == post
                         for mode, post in [('DEVELOPMENT', 0), ('DEBUG', 1)])
    console = (tree / CONSOLE).read_text()
    post = console.index('#ifdef CONFIG_XNUPOST')
    checks['console'] = console.index('#include <pexpert/pexpert.h>') < post
    for name, passed in checks.items():
        print('PASS' if passed else 'FAIL', name)
    return all(checks.values())


def pager(tree, sanitize):
    text = (tree / PAGER).read_text()
    start = text.index('static void\nshared_region_pager_source_done(')
    end = text.index('/*\n * shared_region_pager_data_request()', start)
    (tree / 'pager_helpers.inc').write_text(text[start:end])
    start = text.index('if (slide_info_page_size > PAGE_SIZE) {', end)
    end = text.index('\n\t\t} else\n', start) + len('\n\t\t}')
    (tree / 'pager_request.inc').write_text(text[start:end] + '\n')
    exe = tree / 'host'
    flags = ['-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if sanitize else ['-O2']
    # The pre-change branch never jumps to done.
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-label',
                    *flags, '-I', tree, HERE / 'full_launch_1227.c', '-o', exe], check=True)
    return subprocess.run([exe]).returncode == 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    inputs = parser.add_mutually_exclusive_group(required=True)
    inputs.add_argument('--before', type=Path, help='k273 source before the two topic patches')
    inputs.add_argument('--baseline', type=Path, help='DroidVM patches/xnu-12377')
    parser.add_argument('--old', action='store_true', help='run unchanged expectations on the old path')
    parser.add_argument('--sanitize', action='store_true')
    args = parser.parse_args()
    held = source.held_patches()
    plan = [e['path'] for e in source.patch_plan(None, 'k273', 'native-wc-options', 66)
            if e['path'] not in held]
    topics = [ROOT / 'patches' / p for p in plan if 'full-launch-1227-' in p]
    config, cache = topics
    with tempfile.TemporaryDirectory(dir=ROOT) as tmp:
        tree = Path(tmp)
        if args.before:
            for name in FILES:
                (tree / name).parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(args.before / name, tree / name)
        else:
            stage_context(tree, args.baseline.resolve(), plan, config)
        original = options(tree)
        if not args.old:
            for patch in (config, cache):
                apply(tree, patch)
        ok = configuration(tree, original)
        sys.stdout.flush()
        return 0 if pager(tree, args.sanitize) and ok else 1


if __name__ == '__main__':
    sys.exit(main())
