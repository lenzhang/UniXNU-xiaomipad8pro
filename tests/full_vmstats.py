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


def run(xnu):
    here = Path(__file__).resolve().parent
    osfmk = xnu / 'osfmk'
    vm = (osfmk / 'mach/vm_statistics.h').read_text()
    info = (osfmk / 'mach/host_info.h').read_text()
    host = (osfmk / 'kern/host.c').read_text()

    # Keep the actual layouts, sizeof/offsetof counts and truncation rule.
    abi = [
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
        subprocess.run(['clang', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I', build, here / 'full_vmstats.c', '-o', binary], check=True)
        results = [subprocess.run([binary, case]).returncode
                   for case in ('layouts', 'warnings', 'readers')]
        if any(results):
            raise SystemExit(f'{sum(bool(code) for code in results)}/3 VM statistics cases failed')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--xnu', required=True, type=Path)
    run(parser.parse_args().xnu)
