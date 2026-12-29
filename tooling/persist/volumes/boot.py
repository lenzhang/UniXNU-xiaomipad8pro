# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Boot artifacts shared by the Linux builder and offline installer."""
import json
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile

from tooling.adt import boot_args
from tooling.persist import common
from . import macos_release
from .build_volumes import boot_properties
from .installation import SCAN, Window

ROOT = Path('EFI/UniXNU')
KERNEL = ROOT / 'Payloads/kernel.macho'
SEED = ROOT / 'Payloads/scratch-data.img'
MENU = ROOT / 'unixnu.toml'
MATCH = ('<dict><key>IOProviderClass</key><string>IOMedia</string><key>IOPropertyMatch</key>'
         '<dict><key>UUID</key><string>{}</string></dict></dict>')


def bind(adt, record):
    """Keep the panel, unit and memory properties. Derive all volume selectors from one checkpoint."""
    ids = boot_properties(record)
    ids['root-matching'] = MATCH.format(ids.pop('root_match_volume_uuid'))
    root = boot_args.load(adt)
    props = boot_args.chosen(root)[0]
    props[:] = [p for p in props if p[0] not in ids and p[0] != 'owner-systemos-uuid']
    for key, value in ids.items():
        data = value.encode('ascii') + b'\0'
        props.append([key, len(data), data, None])
    return boot_args.serialize(root)


def arguments(window):
    # Same persistent defaults as build-esp.py. No verbose console, reset, lab replacement or SystemOS union on this entry.
    dropped = ('-v', 'piano-reset-after', 'piano-reset-to', 'data-persist', 'droidvm-utc', 'vm_compression_limit',
               'native-ufs-root-part', 'union-hide-lower')
    args = [word for word in common.ram_images().K27_ARGS if boot_args.name_of(word) not in dropped]
    args += ['native-ufs-pool-only=1', 'data-persist=2', 'amfi_unrestrict_task_for_pid=1', 'data-store-part=' + window.partition]
    if window.bound_lba:
        args.append(f'data-store-lba={window.bound_lba}')
    return args + list(boot_args.SMP_ARGS)


def payload(tree, record, seed, kc, adt, trust):
    """Prepare the boot set in a caller-owned directory outside the download and source runs."""
    tree = Path(tree)
    prefix, tail = boot_args.fit(arguments(Window(**record['store'])), 'macos')
    dt = bind(Path(adt).read_bytes(), record)
    if tail:
        dt = boot_args.with_set(dt, 'macos', tail)
    (tree / KERNEL).parent.mkdir(parents=True, exist_ok=True)
    (tree / SCAN).parent.mkdir(parents=True, exist_ok=True)
    (tree / SCAN).write_text(json.dumps(record, indent=2) + '\n')
    dt_path = Path(str(KERNEL) + '.adt')
    (tree / dt_path).write_bytes(dt)
    # Menu timing and file names from tooling/persist/build-esp.py.
    (tree / MENU).write_text(
        'version = 1\n[boot]\ntimeout = 3\ndefault = "macos"\n[kits]\nautoload = false\n'
        '[[entry]]\nid = "macos"\ntitle = "macOS (native)"\ntype = "xnu"\npath = "Payloads/kernel.macho"\n'
        'initrd = "Payloads/scratch-data.img"\nargs = ' + json.dumps(' '.join(prefix)) + '\n')
    files = {KERNEL: kc, Path(str(KERNEL) + '.trustcache'): trust, SEED: seed}
    for rel, src in files.items():
        shutil.copyfile(src, tree / rel)
    return {rel: tree / rel for rel in (*files, dt_path, MENU)}


def package(bundle, table, kc, adt, trust, esp):
    """Build just the ESP. The two sparse streams stay outside the FAT filesystem."""
    table = table.get('layout', table)
    record = json.loads((bundle / 'disk.json').read_text())
    if vars(Window.layout(table)) != record['store']:
        raise ValueError('disk and ESP are for different store windows')
    inventory = json.loads(Path(str(trust) + '.inventory.json').read_text())
    code = dict(root_code_sha256=macos_release.system_code(inventory['records']))
    record.update(code)
    with tempfile.TemporaryDirectory(dir=esp.parent) as folder:
        payload(folder, record, bundle / 'scratch-disk.img', kc, adt, trust)
        subprocess.run(['mformat', '-C', '-F', '-S', '5', '-M', '4096', '-h', '1', '-s', '1', '-c', '1',
                        '-v', 'PIANOESP', '-N', '50494e4f', '-H', str(table['esp_first']),
                        '-T', str(table['esp_blocks']), '-i', esp, '::'], check=True)
        common.set_esp_hiddsec(esp, table['esp_first'])
        subprocess.run(['mcopy', '-s', '-i', esp, Path(folder)/'EFI', '::/'], check=True)
    (bundle / 'root-code.json').write_text(json.dumps(code) + '\n')
