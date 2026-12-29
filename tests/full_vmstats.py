#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile the Mach VM statistics server path from a staged XNU source tree."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def section(text, start, stop):
    begin = text.index(start)
    return text[begin:text.index(stop, begin)]


def desktop_case(desktop, build, flags):
    patch = desktop / 'tooling/metal/turnip-a830/frontend/0023-frontend-unified-memory-working-set.patch'
    additions = '\n'.join(line[1:] for line in patch.read_text().splitlines() if line.startswith('+'))
    reader = section(additions, 'static uint64_t readRecommendedWorkingSet()', '\n}')
    (build / 'reader.inc').write_text(reader + '\n}\n')
    server = build / 'server.o'
    binary = build / 'reader'
    subprocess.run(['clang', '-std=gnu11', *flags, '-Dmain=server_test_main', '-c',
                    Path(__file__).with_suffix('.c'), '-o', server], check=True)
    subprocess.run(['clang++', '-std=c++17', *flags, server,
                    Path(__file__).with_name('full_vmstats_reader.cpp'), '-o', binary], check=True)
    return subprocess.run([binary]).returncode


def run(xnu, desktop):
    here = Path(__file__).resolve().parent
    osfmk = xnu / 'osfmk'
    vm = (osfmk / 'mach/vm_statistics.h').read_text()
    info = (osfmk / 'mach/host_info.h').read_text()
    host = (osfmk / 'kern/host.c').read_text()

    # Keep the actual layouts, sizeof/offsetof counts, truncation rule and units of the page counts (k27 0218).
    param = (osfmk / 'mach/vm_param.h').read_text()
    abi = [
        section(param, '#define VM_USER_PAGES(count)', '#include <kern/debug.h>'),
        section(vm, 'struct vm_statistics {', 'typedef struct vm_purgeable_stat'),
        section(info, 'typedef integer_t       *host_info_t;', '#define KERNEL_VERSION_MAX'),
        section(info, '#define HOST_LOAD_INFO ', 'struct host_preferred_user_arch {'),
    ]
    # Both complete dispatchers, including their _from_user entry points.
    server = [
        section(host, 'static void\nget_host_vm_stats(', 'kern_return_t\nhost_processors('),
        section(host, 'kern_return_t\nhost_statistics(', 'kern_return_t\nhost_priv_statistics('),
    ]
    with tempfile.TemporaryDirectory(prefix='vmstats-', dir=here) as tmp:
        build = Path(tmp)
        (build / 'abi.inc').write_text('\n'.join(abi))
        (build / 'server.inc').write_text('\n'.join(server))
        binary = build / 'vmstats'
        flags = ['-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                 '-fno-sanitize-recover=all', '-I', build]
        subprocess.run(['clang', '-std=gnu11', *flags, here / 'full_vmstats.c',
                        '-o', binary], check=True)
        results = [subprocess.run([binary, case]).returncode
                   for case in ('layouts', 'warnings', 'readers')]
        if desktop:
            results.append(desktop_case(desktop, build, flags))
        if any(results):
            raise SystemExit(f'{sum(bool(code) for code in results)}/{len(results)} VM statistics cases failed')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--xnu', required=True, type=Path)
    parser.add_argument('--desktop', type=Path, help='also link the reader from a desktop export')
    args = parser.parse_args()
    run(args.xnu, args.desktop)
