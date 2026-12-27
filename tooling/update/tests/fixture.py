# SPDX-License-Identifier: GPL-2.0-or-later
"""Small packages and a tablet's volumes as folders, for the updater's tests."""
import hashlib
import json
import os
import stat
import subprocess
import sys
import tomllib
from pathlib import Path

sys.dont_write_bytecode = True
sys.path[:0] = [str(Path(__file__).resolve().parents[1]), str(Path(__file__).resolve().parent)]
import package  # noqa: E402
import pad1_disk  # noqa: E402

MENU = '''# the tablet's own head
version = 1
[boot]
timeout = 0
default = "macos-27.3"
[kits]
autoload = false
[[entry]]
id = "macos-27.3"
title = "macOS 27.3"
type = "xnu"
path = "Payloads/k273/kernel.macho"
initrd = "Payloads/k273/scratch-data.img"
args = "data-persist=2 piano-boot-guard=180"
[[entry]]
id = "macos-27.3-diag"
title = "macOS 27.3, diagnostics"
type = "xnu"
path = "Payloads/k273/kernel.macho"
initrd = "Payloads/k273/scratch-data.img"
args = "piano-reset-after=240"
[[entry]]
id = "maint-linux"
title = "Maintenance Linux"
type = "linux"
path = "Payloads/maint/Image"
initrd = "Payloads/maint/initrd.gz"
dtb = "Payloads/maint/piano.dtb"
args = "piano.diag=maintenance"
[[entry]]
id = "ubuntu"
title = "Ubuntu"
type = "linux"
path = "Payloads/ubuntu/Image"
args = "root=PARTLABEL=linux_rootfs"
[[entry]]
id = "tools"
title = "Tools"
type = "action"
action = "tools"
'''
SYSTEM = ('kernel.macho', 'kernel.macho.adt', 'kernel.macho.trustcache', 'scratch-data.img')
FILES = ('EFI/UniXNU/boot-logo.bin', 'EFI/UniXNU/firmware/PianoAudio/spk.bin', 'EFI/UniXNU/firmware/PianoVideo/vpu.mbn')
MAINT = ('Image', 'initrd.gz', 'piano.dtb')
BOOT_A = 300


def content(version, name, size=250):
    """NAME's bytes in VERSION: the first fixed file is the same in all versions."""
    seed = name if name == FILES[0] else f'{version}:{name}'
    return (hashlib.sha256(seed.encode()).digest() * (size // 32 + 1))[:size]


def keypair(folder):
    private, public = folder / 'key.pem', folder / 'key.pub'
    subprocess.run(['openssl', 'ecparam', '-name', 'prime256v1', '-genkey', '-noout', '-out', private], check=True, capture_output=True)
    subprocess.run(['openssl', 'ec', '-in', private, '-pubout', '-out', public], check=True, capture_output=True)
    return private, public


def make_package(store, version, key, *, boot='1', maint='1', stage=None, **over):
    """VERSION under STORE as the server lays it out: pad1/package.json and blobs/."""
    blobs = store / 'blobs'
    blobs.mkdir(parents=True, exist_ok=True)

    def piece(data):
        sha = hashlib.sha256(data).hexdigest()
        (blobs / sha).write_bytes(data)
        return {'sha256': sha, 'bytes': len(data)}
    menu = [{'id': 'macos-27.3', 'title': f'macOS {version}', 'type': 'xnu', 'path': 'kernel.macho', 'initrd': 'scratch-data.img',
             'args': f'data-persist=2 piano-boot-guard=180 piano-version={version}'},
            {'id': 'fastboot', 'title': 'fastboot', 'type': 'xnu', 'path': 'kernel.macho', 'args': 'piano-reset-after=1'}]
    manifest = {
        'schema': 1, 'unit': 'pad1', 'version': version, 'commit': 'c' * 40, 'subject': f'version {version}', 'esp': pad1_disk.ESP,
        'default': 'macos-27.3', 'menu': menu,
        'system': {n: piece(content(version, n)) for n in SYSTEM}, 'files': {n: piece(content(version, n)) for n in FILES},
        'boot_a': piece(content(boot, 'boot_a', BOOT_A)),
        'maint': {'args': 'piano.diag=maintenance', 'files': {n: piece(content(maint, n)) for n in MAINT}},
        'userland': {'archive': piece(content(version, 'userland')), 'apply': piece(content(version, 'apply')),
                     'stage': stage or f'stage-{version}'}} | over
    unit = store / manifest['unit']
    unit.mkdir(exist_ok=True)
    (unit / 'package.json').write_bytes(package.seal(manifest, key))
    return manifest


def make_volumes(root, version='A'):
    """The tablet as the Mac installed VERSION: the EFI volume with payload folder k273, Shared, and boot_a."""
    esp, shared, boot = root / 'esp', root / 'shared', root / 'boot_a'
    unixnu = esp / 'EFI/UniXNU'
    files = {f'Payloads/k273/{n}': content(version, n) for n in SYSTEM}
    files |= {n.removeprefix('EFI/UniXNU/'): content(version, n) for n in FILES}
    files |= {f'Payloads/maint/{n}': content('1', n) for n in MAINT} | {'Payloads/ubuntu/Image': b'ubuntu', 'unixnu.toml': MENU.encode()}
    for name, data in files.items():
        (unixnu / name).parent.mkdir(parents=True, exist_ok=True)
        (unixnu / name).write_bytes(data)
    (shared / 'piano-update').mkdir(parents=True)
    (shared / 'piano-update/healthy').write_text(f'- stage-{version}\n')
    (shared / 'piano-update/config.json').write_text(json.dumps({'unit': 'pad1', 'url': 'http://192.0.2.1/t'}))
    boot.write_bytes(content('1', 'boot_a', BOOT_A) + b'after the image')
    return esp, shared, boot


def starts(esp, boot=None, versions=('A', 'B', 'C')):
    """What the firmware does with this EFI volume: (version of the default entry, version of the rollback entry or None). Asserts that
    each is whole, that the systems which are not ours are there, and that each fixed file is some version's, whole."""
    unixnu = esp / 'EFI/UniXNU'
    menu = tomllib.loads((unixnu / 'unixnu.toml').read_text())
    entries = {e['id']: e for e in menu['entry']}

    def whole(entry):
        base = unixnu / entry['path']
        have = {n: (base.parent / n).read_bytes() for n in SYSTEM}
        fits = [v for v in versions if have == {n: content(v, n) for n in SYSTEM}]
        assert len(fits) == 1, f"entry {entry['id']} does not start a whole version"
        return fits[0]
    default = whole(entries[menu['boot']['default']])
    rollback = whole(entries['macos-rollback']) if 'macos-rollback' in entries else None
    maint = entries['maint-linux']
    assert any(all((unixnu / maint[k]).read_bytes() == content(m, n) for k, n in zip(('path', 'initrd', 'dtb'), MAINT)) for m in '12')
    assert (unixnu / entries['ubuntu']['path']).read_bytes() == b'ubuntu'
    assert entries['tools']['action'] == 'tools' and menu['kits'] == {'autoload': False}
    for name in FILES:
        assert any((esp / name).read_bytes() == content(v, name) for v in versions), f'{name} is torn'
    if boot:
        assert boot.read_bytes()[BOOT_A:] == b'after the image'
    return default, rollback


class PowerCut(BaseException):
    pass


class Power:
    """Cuts the power at the N-th write, sync, rename or removal of the updater. What was written and never synced is lost."""
    def __init__(self, updater, n):
        self.u, self.left, self.unsynced, self.opened, self.log = updater, n, set(), {}, []

    def event(self, what):
        self.log.append(what)
        self.left -= 1
        if self.left == 0:
            for path in self.unsynced:
                if Path(path).is_file():
                    os.truncate(path, os.path.getsize(path) // 2)
            raise PowerCut(what)

    def __enter__(self):
        u, real = self.u, {}
        self.real = real
        for owner, name in ((u, 'copy'), (u.os, 'fsync'), (u.os, 'replace'), (u.shutil, 'rmtree')):
            real[owner, name] = getattr(owner, name)
        power = self

        class Out:
            def __init__(self, out):
                self.out = out

            def write(self, data):
                half = len(data) // 2
                self.out.write(data[:half])
                self.out.flush()
                power.event(f'write {self.out.name}')
                self.out.write(data[half:])

        def copy(reader, out, piece, progress):
            if not str(out.name).endswith('boot_a'):        # a device's torn write is torn in place, not shortened
                self.unsynced.add(str(out.name))
            self.opened[out.fileno()] = str(out.name)
            real[u, 'copy'](reader, Out(out), piece, progress)

        def fsync(fd):
            self.event('sync')
            if stat.S_ISREG(os.fstat(fd).st_mode):      # a folder's descriptor can have a closed file's number
                self.unsynced.discard(self.opened.pop(fd, None))

        def replace(a, b):
            self.event(f'rename {b}')
            real[u.os, 'replace'](a, b)
            if str(a) in self.unsynced:
                self.unsynced.discard(str(a))
                self.unsynced.add(str(b))

        def rmtree(path, *args, **kw):
            files = [p for p in Path(path).rglob('*') if p.is_file()]
            for p in files[:len(files) // 2]:
                p.unlink()
            self.event(f'remove {path}')
            real[u.shutil, 'rmtree'](path, *args, **kw)
        for (owner, name), new in zip(real, (copy, fsync, replace, rmtree)):
            setattr(owner, name, new)
        return self

    def __exit__(self, *_):
        for (owner, name), old in self.real.items():
            setattr(owner, name, old)
