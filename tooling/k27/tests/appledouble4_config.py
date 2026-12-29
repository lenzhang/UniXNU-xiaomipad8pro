#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Reconstruct daily BCM2837 option groups and print their cc -dM projection.

By default use the postimages in the local series. With a pinned 0001–0049
directory, replay the entire board file instead. Neither mode runs doconf or
sees the final VFS translation unit. Verify that unit separately at integration.
"""
import argparse
import importlib
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[3]
KERNEL = ROOT / 'tooling/kernel'
BOARD = 'config/MASTER.arm64.bcm2837'
sys.path.insert(0, str(KERNEL))
source = importlib.import_module('k27-source')


def changes(baseline):
    plan = source.patch_plan(baseline, 'k273', 'native-wc-options', 66)
    held = source.held_patches()
    for row in plan:
        group, name = row['path'].split('/')
        if group in ('armcpu', 'armdtplatform') or row['path'] in held:
            continue
        if group == 'baseline' and baseline is None:
            continue
        path = (baseline if group == 'baseline' else ROOT / 'patches' / group) / name
        data = path.read_bytes()
        if f'+++ b/{BOARD}\n'.encode() in data:
            yield data


def board_text(baseline):
    if baseline is None:
        # Later hunks supersede earlier definitions. Keep context lines too.
        for data in changes(None):
            hunk = data.split(f'+++ b/{BOARD}\n'.encode())[1].split(b'\ndiff --git ')[0]
            for line in hunk.decode().splitlines():
                if line.startswith((' #', '+#')):
                    yield line[1:]
        return

    with tempfile.TemporaryDirectory(dir=ROOT) as work:
        for data in changes(baseline):
            subprocess.run(['git', 'apply', '--include=' + BOARD, '--whitespace=nowarn', '-'],
                           cwd=work, input=data, check=True,
                           env=dict({k: v for k, v in os.environ.items() if not k.startswith('GIT_')},
                                    GIT_CEILING_DIRECTORIES=str(ROOT)))
        yield from (Path(work) / BOARD).read_text().splitlines()


def projection(baseline=None):
    recipe = (KERNEL / 'native-make.sh').read_text()
    machine, config = re.search(r'MACHINE_CONFIGS=(\w+)\s+KERNEL_CONFIGS=(\w+)', recipe).groups()
    if machine != 'BCM2837' or config != 'DEVELOPMENT':
        raise ValueError('daily target changed, check the filesystem option path')
    groups = {}
    for line in board_text(baseline):
        match = re.fullmatch(r'#\s*(\w+)\s*=\s*\[([^]]*)\]\s*', line)
        if match:
            groups[match[1]] = match[2].split()
    if 'FILESYS_DEV' not in groups[config] or 'FILESYS_BASE' not in groups['FILESYS_DEV']:
        raise ValueError('incomplete DEVELOPMENT filesystem selection')

    def expand(group):
        for token in groups[group]:
            if token in groups:
                yield from expand(token)
            else:
                yield token

    # Only model conventional config_* -> CONFIG_* selections. Do not infer
    # defaults in the generic MASTER or manufacture absent options as zero.
    selected = set(expand(config))
    flags = ['-D' + key.upper() + '=1' for key in sorted(selected) if key.startswith('config_')]
    flags += re.findall(r'-[DU]CONFIG_\w+(?:=\w+)?', recipe)
    dump = subprocess.check_output(['cc', '-E', '-dM', *flags, '-x', 'c', '-'], input='', text=True)
    return selected, dump


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline', type=Path)
    selected, dump = projection(parser.parse_args().baseline)
    print('Reconstructed DEVELOPMENT, config_* count', sum(k.startswith('config_') for k in selected),
          file=sys.stderr)
    sys.stdout.write(dump)
