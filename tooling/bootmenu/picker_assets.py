# SPDX-License-Identifier: GPL-2.0-or-later
"""Shared picker source selection and verification for host builds and boot seals."""
import hashlib
import lzma
import os
import re
import runpy
import struct
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
PUBLIC = ROOT / 'firmware/bootmenu/picker_sprites.h'
PRIVATE_OUT = ROOT / 'out/switch-apple-ui/bootmenu/private-assets'
MASTERS = dict(macos='macos', android='hyperos', ubuntu='ubuntu', windows='windows', options='options')


def sprite_flags(parser):
    group = parser.add_mutually_exclusive_group()
    group.add_argument('--require-private-sprites', dest='sprite_policy', action='store_const', const='private',
                       help='require all five local v4 sprites')
    group.add_argument('--bundled-sprites', '--allow-neutral-sprites', dest='sprite_policy', action='store_const',
                       const='bundled', help='use the five committed logos even when local overrides are set')


def icon_directory(explicit=None, *, required=False, root=ROOT):
    override = explicit or os.environ.get('PIANO_PRIVATE_BOOTMENU_ICONS')
    if override:
        directory = Path(override).expanduser().resolve()
    elif not required:
        return None
    else:
        common = subprocess.run(['git', 'rev-parse', '--git-common-dir'], cwd=root,
                                text=True, capture_output=True)
        main = (root / common.stdout.strip()).resolve().parent if not common.returncode else root
        relative = 'private/assets/bootmenu-v4-icons'
        directory = main / relative
        if not directory.exists():
            directory = root / relative
    missing = [f'v4-logo-{name}.png' for name in MASTERS.values()
               if not (directory / f'v4-logo-{name}.png').is_file()]
    if missing:
        raise ValueError(f'private picker missing {", ".join(missing)} in {directory}. '
                         'Set PIANO_PRIVATE_BOOTMENU_ICONS or use --bundled-sprites.')
    return directory


def private_output(path):
    path = path.resolve()
    if path.is_relative_to(ROOT) and subprocess.run(
        ['git', '-C', ROOT, 'check-ignore', '-q', '--', path.relative_to(ROOT)]
    ).returncode:
        raise ValueError('private sprite output in the checkout must be Git-ignored')
    return path


def sprite_arrays(header):
    """Recover the bytes emitted by the baker, including little-endian row tables."""
    arrays = {key: bytes.fromhex(body.replace('0x', '').replace(',', ''))
              for key, body in re.findall(r'uint8_t (\w+)\[\] = \{([^}]+)\};', header)}
    result = {}
    for name in MASTERS:
        rows = re.search(rf'\b{name}_rows\[PICKER_SPRITE_SIZE\] = \{{(.*?)\}};', header, re.S)
        if not rows:
            raise ValueError(f'missing {name} row table')
        words = [int(n) for n in re.findall(r'\d+', rows[1])]
        components = {part: arrays[f'{name}_{part}'] for part in ('palette', 'indices', 'coverage')}
        components['rows'] = struct.pack(f'<{len(words)}H', *words)
        components['retina'] = arrays[f'{name}_retina']
        if f'{name}_retina_focused' in arrays:
            components['retina_focused'] = arrays[f'{name}_retina_focused']
        result[name] = components
    return result


def verify_volume(volume, *, policy=None, icon_dir=None):
    """Verify each tile from the payload, including older kits with a private marker."""
    markers = [name for name in ('bundled', 'private', 'neutral') if f'picker: {name} sprites\0'.encode() in volume]
    if len(markers) != 1:
        raise ValueError('missing or conflicting picker sprite markers')
    flavor = markers[0]
    if flavor == 'neutral':
        raise ValueError('neutral picker refused: rebuild the FD with the bundled logos')
    if policy and flavor != policy:
        raise ValueError(f'expected {policy} picker sprites, found {flavor}')
    # An inherited private FD can contain exactly the now-published tiles.
    # Without a local override, verify those bytes directly from the header.
    directory = icon_directory(icon_dir, required=policy == 'private') if flavor == 'private' else None
    if directory:
        baker = runpy.run_path(str(Path(__file__).with_name('bake-assets.py')))
        expected = sprite_arrays(baker['header_text'](baker['load_sprites'](directory)))
    else:
        expected = sprite_arrays(PUBLIC.read_text())
    digests = {}
    for name, components in expected.items():
        for part, data in components.items():
            if not data or data not in volume:
                raise ValueError(f'picker sprite mismatch: {name} {part}')
        digests[name] = hashlib.sha256(b''.join(components.values())).hexdigest()
    return {'sprites': flavor + '-v4', 'sprite_sha256': digests}


def verify_firmware(payload, *, policy=None):
    """Accept a standalone FD or the BootShim + FD + DTB kernel field."""
    reader = runpy.run_path(str(ROOT / 'tooling/switch/check-fd-patch.py'))
    try:
        volume = reader['piano_firmware_volume'](payload)
    except lzma.LZMAError as error:
        raise ValueError(f'invalid firmware volume: {error}') from error
    return verify_volume(volume, policy=policy)
