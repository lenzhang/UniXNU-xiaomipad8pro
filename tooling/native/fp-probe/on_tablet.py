#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
"""The tablet's half of probe.sh, in the installer environment (Linux): fpapp out of this tablet's own modem partition, mounted
read-only as stage-firmware does, then fp-probe with it. The copy of fpapp is in RAM and goes away at the end.

--stage-only stops before anything is loaded or switched. --any-build takes an fpapp other than the one the command was read from."""
import argparse
import contextlib
import hashlib
from importlib.machinery import SourceFileLoader
import importlib.util
import os
from pathlib import Path
import subprocess
import sys

HERE = Path(__file__).resolve().parent
INSTALLER = Path('/opt/piano/src/tooling/installer')
DEBUGFS = Path('/sys/kernel/debug')
LIMIT = 45   # seconds for fp-probe; its own limits end earlier


def known(header, name='FPAPP_SHA256'):
    """The SHA-256 that HEADER defines as NAME."""
    return next(line.split('"')[1] for line in header.read_text().splitlines() if line.startswith(f'#define {name} '))


@contextlib.contextmanager
def firmware(installer=INSTALLER):
    """stage-firmware's functions, and this tablet's partitions, mounted read-only."""
    sys.path.insert(0, str(installer))
    loader = SourceFileLoader('stage_firmware', str(installer / 'stage-firmware'))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader('stage_firmware', loader))
    loader.exec_module(module)
    with module.stock_firmware.stock(module.LocalSerial()) as reader:
        yield module, reader


def stage(target, installer=INSTALLER):
    """fpapp as one image at TARGET; its SHA-256."""
    with firmware(installer) as (module, reader):
        data = module.squash_mdt(reader.root('modem_a') / 'image', 'fpapp')
    target.write_bytes(data)
    return hashlib.sha256(data).hexdigest()


def kernel_lines():
    """The kernel's own lines about this run: our modules, RPMh and the QTEE driver, no others."""
    text = subprocess.run(['dmesg'], capture_output=True, text=True, errors='replace').stdout
    return [line for line in text.splitlines() if any(word in line for word in ('piano_fp_', 'rpmh', 'qcomtee', 'SHM Bridge'))][-20:]


def right_kernel():
    release, wanted = os.uname().release, (HERE / 'kernel-release').read_text().strip()
    if release != wanted:
        print(f'FAIL  this kernel is {release}, the modules are for {wanted}: rebuild them')
    elif not Path('/dev/tee0').exists():
        print('FAIL  no /dev/tee0: qcomtee is not loaded')
    else:
        return True
    return False


def run(command, limit):
    """COMMAND with debugfs (it reads the pins there), at most LIMIT seconds, then the kernel's lines; its exit status."""
    mounted = False
    if not (DEBUGFS / 'gpio').exists():
        subprocess.run(['mount', '-t', 'debugfs', 'debugfs', str(DEBUGFS)], check=True)
        mounted = True
    try:
        sys.stdout.flush()
        status = subprocess.run(['timeout', str(limit), *command]).returncode
        for line in kernel_lines():
            print('dmesg', line)
        return status
    finally:
        if mounted:
            subprocess.run(['umount', str(DEBUGFS)])


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--stage-only', action='store_true')
    p.add_argument('--any-build', action='store_true')
    args = p.parse_args()
    if not right_kernel():
        return 2
    app = HERE / 'fpapp.mbn'
    try:
        try:
            digest = stage(app)
        except (OSError, ValueError, RuntimeError) as error:
            print(f'FAIL  fpapp from this tablet\'s modem partition: {error}')
            return 2
        same = digest == known(HERE / 'fp_message.h')
        print(f'ok    fpapp from this tablet, {app.stat().st_size} bytes, sha256 {digest[:16]}: '
              + ('the build the command was read from' if same else 'ANOTHER build than the command was read from'))
        if not same and not args.any_build:
            print('RESULT none: not sent to an unknown build (--any-build sends it)')
            return 2
        if args.stage_only:
            return 0
        return run([str(HERE / 'fp-probe'), str(app), str(HERE / 'piano_fp_l9.ko')], LIMIT)
    finally:
        app.unlink(missing_ok=True)


if __name__ == '__main__':
    sys.exit(main())
