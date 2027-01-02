# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The files the line at the bottom of every page is made from (ui.c, ui_version), for runs of the interface on this computer."""
import hashlib
import json

BUILD = hashlib.sha256(b'sample').hexdigest()
LINE = f'v0.14.0 · {BUILD[:7]} · 16 GB / 512 GB · CSOT'


def make(root, version='0.14.0'):
    """A tablet's files under ROOT; returns the environment with which the interface reads them."""
    panel = 'sys/class/misc/nvt-thp-0/device'
    for name, text in {'etc/piano-installer.json': json.dumps(dict(version=version)),
                       'proc/cmdline': f'console=tty0 piano.initrd_sha256={BUILD} quiet\n',
                       'proc/meminfo': 'MemTotal:       15563740 kB\nMemFree:        9000000 kB\n',
                       'sys/class/block/sda/size': '998244352\n', f'{panel}/panel_vendor': 'csot\n'}.items():
        place = root / name
        place.parent.mkdir(parents=True, exist_ok=True)
        place.write_text(text)
    link = root / 'dev/disk/internal'
    link.parent.mkdir(parents=True, exist_ok=True)
    link.unlink(missing_ok=True)
    link.symlink_to('/dev/sda')
    return dict(PIANO_UI_ROOT=str(root))


def line(page=None):
    """The line of the page PAGE, a message of the server; without one that of the first picture, before the server says anything."""
    if page is None:
        return f'{LINE} · start'
    state = page['screen']
    if state == 'error':
        state = f'error {page["step"]}'
    elif state == 'progress':
        state = next(f'{step["id"]} {number}/{len(page["steps"])}' for number, step in enumerate(page['steps'], 1) if step['state'] == 'active')
    before = f'v{page["version_from"]} → ' if 'version_from' in page else ''
    after = f' → v{page["version_to"]}' if 'version_to' in page else ''
    return before + LINE.replace(BUILD[:7], BUILD[:7] + after) + f' · {state}'
