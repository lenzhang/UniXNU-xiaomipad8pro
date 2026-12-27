#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors
# Copyright (c) 2026, Leo Zhang
# Origin: yzddmr6/onepluspad-2pro-macos image/seed_settings.py (JOBS, launchd_overrides) at
# 8ba1bacd308cd8c9f370867ffa0f331450a854c4 (see NOTICE.full-services-1227.md)
"""launchd's overrides in a new install's Data seed, from the lists piano-boot-quiet.sh applies at every boot.

stage.py calls seed() on the mounted seed with the staged bytes of the two lists, so a new list is a new manifest and a new seed.
Run by itself it prints the listed labels of the system domain, one a line (tooling/k27/build-desktop-images.sh)."""
from pathlib import Path
import plistlib
import subprocess

HERE = Path(__file__).resolve().parent
HELPER = '/usr/local/libexec/piano-boot-quiet.sh'   # the boot script, and where the unit piano-job-lists installs its lists
DISABLED = '/usr/local/libexec/piano-disabled-jobs'
RESTORED = '/usr/local/libexec/piano-restored-jobs'
OVERRIDES = 'private/var/db/com.apple.xpc.launchd'


def labels(text):
    """(system labels, account labels) of a list: LABEL or gui/LABEL, then what only the boot script reads."""
    jobs = [line.split('#', 1)[0].split() for line in text.splitlines()]
    names = [job[0] for job in jobs if job]
    return (tuple(n for n in names if not n.startswith('gui/')),
            tuple(n.removeprefix('gui/') for n in names if n.startswith('gui/')))


def launchd_overrides(previous, disabled, restored=()):
    """The override database PREVIOUS with DISABLED off and without the disables of RESTORED; every other entry stays."""
    original = plistlib.loads(previous)
    if not isinstance(original, dict):
        raise SystemExit('launchd overrides: not a dictionary')
    updated = {label: off for label, off in original.items() if not (label in restored and off is True)}
    updated.update(dict.fromkeys(disabled, True))
    if updated == original:
        return previous
    return plistlib.dumps(updated, fmt=plistlib.FMT_BINARY if previous.startswith(b'bplist00') else plistlib.FMT_XML)


def seed(mount, disabled, restored):
    """Write the lists (their text) into the databases the seed at MOUNT has: the system's and the first account's. In place, as a
    file made here would not be root's; one the seed lacks is the boot script's to make. Returns the paths written."""
    written = []
    for name, off, on in zip(('disabled.plist', 'disabled.501.plist'), labels(disabled), labels(restored)):
        path = Path(mount) / OVERRIDES / name
        if path.is_symlink() or not path.is_file():
            continue
        previous = path.read_bytes()
        data = launchd_overrides(previous, off, on)
        if data == previous:
            continue
        with path.open('r+b') as handle:
            handle.write(data)
            handle.truncate(len(data))
        subprocess.run(['xattr', '-c', str(path)], check=False)
        written.append(f'/{OVERRIDES}/{name}')
    return written


if __name__ == '__main__':
    print('\n'.join(labels((HERE / 'disabled-jobs').read_text())[0]))
