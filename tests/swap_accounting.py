#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run portable replays, extracting the notification method from the selected tree."""
from argparse import ArgumentParser
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
parser = ArgumentParser(description=__doc__)
parser.add_argument('--export', type=Path, help='isolated export with the shared wiring applied')
args = parser.parse_args()
gop = (args.export or root).resolve() / 'package/NativeGopDisplay'
source = (gop / 'NativeGopDisplay.cpp').read_text()
wired = '#include "GopSwapAccounting.h"' in source
if args.export and not wired:
    parser.error('apply the shared accounting hunks to the export first')


def method(signature):
    start = source.index('\n' + signature) + 1
    return source[start:source.index('\n}', start) + 2]


with tempfile.TemporaryDirectory(prefix='swap_accounting.', dir=root / 'tests') as tmp:
    build = Path(tmp)
    (build / 'swap_accounting_notify.inc').write_text(method('IOReturn NativeGopDisplay::do_swap_info_notify_gated('))
    flags = ['-std=c++20', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
             '-fno-sanitize-recover=all', '-I', gop, '-I', build]
    cases = ['queue', 'host', 'delivery']
    if wired:
        aliases = source[source.index('template<class C, class A> A gopCancelArgument'):
                         source.index('class NativeGopDisplay : public IOMobileFramebufferLegacy')]
        (build / 'swap_accounting_aliases.inc').write_text(aliases)
        start = source.index('        [&]()', source.index('// Cumulative v2 partition'))
        (build / 'swap_accounting_log.inc').write_text(source[start:source.index('        uint64_t reportNs=', start)])
        hooks = ['bool NativeGopDisplay::clean_queue_gated(']
        hooks += ['IOReturn NativeGopDisplay::' + name + '(' for name in
                  ('swap_cancel', 'swap_cancel_all', 'dropSwap_gated', 'abort_swap_gated', 'verify_swap')]
        (build / 'swap_accounting_gate.inc').write_text('\n'.join(map(method, hooks)))
        cases.append('wiring')
        flags.append('-DACCOUNTING_WIRED')
    for case in cases:
        fixture = root / 'tests' / f'swap_accounting_{case}.cpp'
        subprocess.run(['clang++', *flags, fixture, '-o', build / case], check=True)
        subprocess.run([build / case], check=True)
