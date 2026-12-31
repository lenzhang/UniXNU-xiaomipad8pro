#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
"""The tablet's half of gfpia.sh, in the installer environment (Linux): gfpia and the HAL library with its two models out of this tablet's
own modem and odm partitions, mounted read-only as stage-firmware does; the cover keyboard's daemon out of the way, because it holds the
RPMB listener; then fp-gfpia. All copies and the store that stands for Android's files are in RAM and go away at the end.

--stage-only stops before anything is loaded or switched. --any-build takes builds other than those the messages were read from.
--finger waits for one touch, --enrol says what an enrolment needs."""
import argparse
import contextlib
import hashlib
import os
from pathlib import Path
import shutil
import signal
import struct
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
import on_tablet  # noqa: E402

HERE = Path(__file__).resolve().parent
STORE = Path('/run/fp-store')
DAEMON = 'piano-keyboard-auth'
MODELS = {'asp.bin': ('__asp_CAP_S_2_bin', 0x4b540), 'palm.bin': ('DLWeightLightDubaiU4_12_10_14MisTouch', 0x48c88)}
LIMIT = {'': 100, '--enrol': 100, '--finger': 140}   # seconds for fp-gfpia; its own limits end earlier


def symbol(image, name, size):
    """SIZE bytes of the dynamic symbol NAME of a 64-bit ELF library."""
    headers, = struct.unpack_from('<Q', image, 32)
    count, = struct.unpack_from('<H', image, 56)
    segments = [struct.unpack_from('<II6Q', image, headers + 56 * i) for i in range(count)]

    def at(address, length):
        for kind, _, offset, start, _, in_file, _, _ in segments:
            if kind == 1 and start <= address and address + length <= start + in_file:
                return image[offset + address - start:offset + address - start + length]
        raise ValueError(f'{name}: not in the file')
    tables = {}
    for kind, _, offset, _, _, in_file, _, _ in segments:
        if kind == 2:
            tables = dict(struct.iter_unpack('<QQ', image[offset:offset + in_file // 16 * 16]))
    strings, symbols, wanted = tables[5], tables[6], name.encode() + b'\0'   # DT_STRTAB, DT_SYMTAB; the string table comes after
    for entry in range(symbols, strings, 24):
        label, _, _, section, address, length = struct.unpack('<IBBHQQ', at(entry, 24))
        if section and label <= tables[10] - len(wanted) and at(strings + label, len(wanted)) == wanted:   # DT_STRSZ
            if length != size:
                raise ValueError(f'{name} has {length} bytes, not {size}')
            return at(address, size)
    raise ValueError(f'no {name}')


def stage(folder, installer=on_tablet.INSTALLER):
    """gfpia.mbn, asp.bin and palm.bin in FOLDER; {constant of gf_message.h: the SHA-256 of what is on this tablet}."""
    with on_tablet.firmware(installer) as (module, reader):
        app = module.squash_mdt(reader.root('modem_a') / 'image', 'gfpia')
        library = (reader.root('odm_a') / 'lib64' / 'libgf_hal.so').read_bytes()
    (folder / 'gfpia.mbn').write_bytes(app)
    for name, (label, size) in MODELS.items():
        (folder / name).write_bytes(symbol(library, label, size))
    return {'GFPIA_SHA256': hashlib.sha256(app).hexdigest(), 'GF_HAL_SHA256': hashlib.sha256(library).hexdigest()}


def status(pid):
    """(name, state, parent) of a process, or None."""
    try:
        text = Path(f'/proc/{pid}/stat').read_text()
        command = Path(f'/proc/{pid}/cmdline').read_bytes().split(b'\0')
    except OSError:
        return None
    state, parent = text[text.rindex(')') + 2:].split()[:2]
    return os.path.basename(command[0]).decode(errors='replace'), state, int(parent)


def daemon():
    """The keyboard daemon's process and the loop that starts it again, or None."""
    for entry in Path('/proc').iterdir():
        found = entry.name.isdigit() and status(entry.name)
        if found and found[0] == DAEMON and found[1] != 'Z':
            return int(entry.name), found[2]
    return None


@contextlib.contextmanager
def without_daemon(wait=5):
    """The cover keyboard's daemon holds the RPMB listener, of which there is one. Its loop (init) stands still meanwhile."""
    end, found = time.monotonic() + wait, daemon()
    while not found and time.monotonic() < end:   # the loop sleeps 2 s between two starts
        time.sleep(0.2)
        found = daemon()
    if not found or found[1] <= 1:
        print(f'      {DAEMON}: ' + ('not running' if not found else 'not started by the loop, left alone'))
        yield
        return
    pid, loop = found
    os.kill(loop, signal.SIGSTOP)
    try:
        os.kill(pid, signal.SIGTERM)
        end = time.monotonic() + 5
        while (now := status(pid)) and now[1] != 'Z':
            if time.monotonic() > end:
                raise RuntimeError(f'{DAEMON} did not end')
            time.sleep(0.1)
        print(f'ok    {DAEMON} stopped, it comes back at the end')
        yield
    finally:
        os.kill(loop, signal.SIGCONT)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--stage-only', action='store_true')
    p.add_argument('--any-build', action='store_true')
    mode = p.add_mutually_exclusive_group()
    mode.add_argument('--finger', dest='mode', action='store_const', const='--finger', default='')
    mode.add_argument('--enrol', dest='mode', action='store_const', const='--enrol')
    args = p.parse_args()
    if not on_tablet.right_kernel():
        return 2
    try:
        try:
            digests = stage(HERE)
        except (OSError, ValueError, RuntimeError, KeyError, struct.error) as error:
            print(f'FAIL  gfpia and its models from this tablet\'s partitions: {error}')
            return 2
        others = [name for name, digest in digests.items() if digest != on_tablet.known(HERE / 'gf_message.h', name)]
        print(f'ok    gfpia and its models from this tablet, sha256 {digests["GFPIA_SHA256"][:16]}: '
              + (f'ANOTHER build than the messages were read from ({", ".join(others)})' if others
                 else 'the build the messages were read from'))
        if others and not args.any_build:
            print('RESULT none: nothing is sent to an unknown build (--any-build does)')
            return 2
        if args.stage_only:
            return 0
        shutil.rmtree(STORE, ignore_errors=True)   # ours, of a run that was cut off
        with without_daemon():
            return on_tablet.run([str(HERE / 'fp-gfpia'), *([args.mode] if args.mode else []), str(HERE), str(STORE)], LIMIT[args.mode])
    except RuntimeError as error:
        print(f'FAIL  {error}')
        return 2
    finally:
        for name in ('gfpia.mbn', *MODELS):
            (HERE / name).unlink(missing_ok=True)
        shutil.rmtree(STORE, ignore_errors=True)


if __name__ == '__main__':
    sys.exit(main())
