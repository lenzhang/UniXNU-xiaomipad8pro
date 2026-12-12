# SPDX-License-Identifier: GPL-2.0-or-later
"""Shared picker source selection and verification for host builds and boot seals."""
import os
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PUBLIC = ROOT / 'firmware/bootmenu/picker_sprites.h'
PRIVATE_OUT = ROOT / 'out/switch-apple-ui/bootmenu/private-assets'
MASTERS = dict(macos='macos', android='hyperos', ubuntu='ubuntu', windows='windows', options='options')


def sprite_flags(parser):
    group = parser.add_mutually_exclusive_group()
    group.add_argument('--require-private-sprites', action='store_true',
                       help='require all five local v4 sprites (default for boot seals)')
    group.add_argument('--allow-neutral-sprites', action='store_true',
                       help='build neutral assets or permit a verified neutral image for public CI')


def icon_directory(explicit=None, *, required=False, root=ROOT):
    override = explicit or os.environ.get('PIANO_PRIVATE_BOOTMENU_ICONS')
    if override:
        directory = Path(override).expanduser().resolve()
    else:
        common = subprocess.run(['git', 'rev-parse', '--git-common-dir'], cwd=root,
                                text=True, capture_output=True)
        main = (root / common.stdout.strip()).resolve().parent if not common.returncode else root
        relative = 'private/assets/bootmenu-v4-icons'
        directory = main / relative
        if not directory.exists():
            directory = root / relative
        if not directory.exists() and not required:
            return None
    missing = [f'v4-logo-{name}.png' for name in MASTERS.values()
               if not (directory / f'v4-logo-{name}.png').is_file()]
    if missing:
        raise ValueError(f'private picker missing {", ".join(missing)} in {directory}. '
                         'Set PIANO_PRIVATE_BOOTMENU_ICONS or use --allow-neutral-sprites for public CI.')
    return directory


def private_output(path):
    path = path.resolve()
    if path.is_relative_to(ROOT) and subprocess.run(
        ['git', '-C', ROOT, 'check-ignore', '-q', '--', path.relative_to(ROOT)]
    ).returncode:
        raise ValueError('private sprite output in the checkout must be Git-ignored')
    return path
