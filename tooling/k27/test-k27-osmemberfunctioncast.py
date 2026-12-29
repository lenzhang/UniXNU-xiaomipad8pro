#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-test k27 0211: OSMemberFunctionCast of a virtual function under Apple clang and upstream clang.

The fixture carries the patched OSMetaClass.cpp resolver (ptmf_vfpthunk_slot and OSMetaClassBase::_ptmf2ptf) and XNU's
OSMemberFunctionCast macro. Build it for arm64e with Apple clang (which has __builtin_load_member_function_pointer) and
with upstream clang (ptrauth_member_function_pointer_type_discrimination, no builtin), with and without BTI, and run it:
an overridden virtual method, a deep vtable slot and a non-virtual method must resolve as Apple's kernel expects. The
-K27_OSMFC_UNPATCHED control under upstream clang reports the shared vfpthunk (all overrides compare equal).
"""
import glob
import os
import platform
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
FIXTURE = Path(__file__).resolve().parent / 'osmemberfunctioncast' / 'test_osmfc_host.cpp'
PATCH = ROOT / 'patches/k27/0211-k27-osmemberfunctioncast-resolve-virtual-thunks.patch'
FLAGS = ['-target', 'arm64e-apple-macos15.0', '-O2', '-std=c++20',
         '-fptrauth-function-pointer-type-discrimination', '-D__PTRAUTH_INTRINSICS__=1',
         '-D__ptrauth_abi_version__=0', '-Wall', '-Wextra', '-Werror']
BTI = ['-mbranch-protection=bti']
CONTROL = ['-DK27_OSMFC_UNPATCHED']


def version(clang):
    try:
        done = subprocess.run([*clang, '--version'], capture_output=True, text=True)
    except OSError:
        return ''
    return done.stdout + done.stderr if done.returncode == 0 else ''


def sdk_flags():
    xcrun = shutil.which('xcrun')
    if not xcrun:
        return []
    found = subprocess.run([xcrun, '--sdk', 'macosx', '--show-sdk-path'], capture_output=True, text=True)
    return ['-isysroot', found.stdout.strip()] if found.returncode == 0 and Path(found.stdout.strip()).is_dir() else []


def apple_clang():
    xcrun = shutil.which('xcrun')
    if xcrun:
        found = subprocess.run([xcrun, '--find', 'clang++'], capture_output=True, text=True)
        if found.returncode == 0 and Path(found.stdout.strip()).is_file():
            return [found.stdout.strip()]
    clang = shutil.which('clang++')
    if clang and 'Apple clang' in version([clang]):
        return [clang]
    return None


def upstream_clang():
    env = os.environ.get('K27_UPSTREAM_CLANG') or os.environ.get('UPSTREAM_CLANG')
    candidates = [env] if env else []
    candidates += ['/opt/homebrew/opt/llvm/bin/clang++', '/opt/homebrew/opt/llvm@23/bin/clang++',
                   '/usr/local/opt/llvm/bin/clang++', '/usr/bin/clang++', shutil.which('clang++')]
    for name in ('llvm', 'llvm@23', 'llvm@22', 'llvm@21'):
        candidates += sorted(glob.glob(f'/opt/homebrew/opt/{name}/bin/clang++'))
        candidates += sorted(glob.glob(f'/usr/local/opt/{name}/bin/clang++'))
    seen = set()
    for candidate in candidates:
        if not candidate or candidate in seen:
            continue
        seen.add(candidate)
        text = version([candidate])
        if 'clang' in text and 'Apple clang' not in text and Path(candidate).is_file():
            return [candidate]
    return None


def run_case(clang, tmp, name, extra, want):
    binary = tmp / name
    built = subprocess.run([*clang, *FLAGS, *sdk_flags(), *extra, str(FIXTURE), '-o', str(binary)],
                           capture_output=True, text=True)
    if built.returncode:
        raise SystemExit(f'{name}: compile failed:\n{built.stdout}{built.stderr}')
    done = subprocess.run([str(binary)], capture_output=True, text=True)
    if done.returncode or done.stdout != want:
        raise SystemExit(f'{name}: rc={done.returncode} got {done.stdout!r} want {want!r}'
                         + (f'\n{done.stderr}' if done.stderr else ''))
    print(f'ok {name}: {done.stdout.strip()}')


def main():
    if not PATCH.is_file():
        raise SystemExit(f'missing {PATCH.relative_to(ROOT)}')
    patch_text = PATCH.read_text()
    for needle in ('libkern/c++/OSMetaClass.cpp', 'iokit/Kernel/IOWorkLoop.cpp'):
        if f'diff --git a/{needle} ' not in patch_text:
            raise SystemExit(f'{PATCH.name}: no diff for {needle}')
    for path in (PATCH, FIXTURE):
        if 'ptmf_vfpthunk_slot' not in path.read_text():
            raise SystemExit(f'{path.name}: no resolver')
    if platform.system() != 'Darwin' or platform.machine() != 'arm64':
        print('SKIP: an arm64 Mac is needed to run arm64e Mach-O binaries')
        return
    apple = apple_clang()
    upstream = upstream_clang()
    if apple is None:
        raise SystemExit('no Apple clang++ found')
    if upstream is None:
        print('SKIP: no upstream clang++ found (set K27_UPSTREAM_CLANG)')
        return
    apple_patched = ('feat=1 builtin=1 diff_bd=1 diff_dg=1 diff_bp=0 diff_dp=1 '
                     'diff_deep=1 nonvirt_diff=0 calls=1\n')
    upstream_patched = apple_patched.replace('builtin=1', 'builtin=0')
    upstream_control = ('feat=1 builtin=0 diff_bd=0 diff_dg=0 diff_bp=0 diff_dp=0 '
                        'diff_deep=0 nonvirt_diff=0 calls=1\n')
    with tempfile.TemporaryDirectory(prefix='k27-osmfc-') as directory:
        tmp = Path(directory)
        run_case(apple, tmp, 'apple-patched', [], apple_patched)
        run_case(apple, tmp, 'apple-patched-bti', BTI, apple_patched)
        run_case(apple, tmp, 'apple-control', CONTROL, apple_patched)
        run_case(upstream, tmp, 'upstream-patched', [], upstream_patched)
        run_case(upstream, tmp, 'upstream-patched-bti', BTI, upstream_patched)
        run_case(upstream, tmp, 'upstream-control', CONTROL, upstream_control)
        run_case(upstream, tmp, 'upstream-control-bti', [*CONTROL, *BTI], upstream_control)
    print('test-k27-osmemberfunctioncast: PASS')


if __name__ == '__main__':
    main()
