#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The on-tablet updater of the maintenance Linux (docs/tablet-update.md): fetches the newest signed package of this tablet from the
home server, or takes one from a file, writes it next to the running version and switches the boot menu to it by one rename.

  updater.py run                      what init starts: does what macOS asked for (request.json on Shared), else shows a menu
  updater.py install [--from FILE|URL] [--dry-run]
  updater.py install --pack directmetal --from DIR --dry-run    verify a pack (in macOS; piano-update install --pack installs it)
  updater.py previous [--dry-run]     make the version kept as the rollback set the default again

OS updates write the EFI volume (partition esp), boot_a, and the folder piano-update on shared_data.
A version's folder is complete and read back from the medium before the menu names it, so a power cut leaves the menu on a version
that is whole. The one exception is boot_a, of which there is one copy: a cut inside its write needs fastboot."""
import argparse
import fcntl
import hashlib
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request
from pathlib import Path

try:
    import tomllib
except ModuleNotFoundError:   # Apple's Python 3.9 in macOS, where only packs are installed: the boot menu is the maintenance system's
    tomllib = None

sys.path.insert(0, str(Path(__file__).resolve().parent))
import package  # noqa: E402
from package import Bad  # noqa: E402

BLOCK = 4096
CHUNK = 1 << 20
MENU = package.ESP_CONFIG
UNIXNU = 'EFI/UniXNU'
PAYLOADS = f'{UNIXNU}/Payloads'
ROLLBACK = 'macos-rollback'     # the entry id UniXNULib's boot guard starts by itself (firmware/patches/unixnu/0008)
LABEL = 'piano-version='        # in an entry's args: read by nobody but macOS's update job, through kern.bootargs
BLKFLSBUF = 0x1261


class Unverified(Exception):
    """boot_a does not hold what was written: the tablet must not restart."""


# ------------------------------------------------------------------------------------------------------------- the package's source
class Server:
    """URL is the unit's folder on the home server: package.json in it, blobs/ next to it."""
    def __init__(self, url):
        self.url = url.rstrip('/')

    def open(self, url, at=0):
        try:
            return urllib.request.urlopen(urllib.request.Request(url, headers={'Range': f'bytes={at}-'} if at else {}), timeout=30)
        except (OSError, ValueError) as error:
            raise Bad(f'the update server does not answer: {error}') from None

    def package(self):
        with self.open(f'{self.url}/package.json') as reply:
            return reply.read()

    def blob(self, sha):
        return Stream(self, f"{self.url.rpartition('/')[0]}/blobs/{sha}")


class Stream:
    """The file at URL on SERVER. A connection the Wi-Fi loses goes on where it stopped, after the waits of the installer's
    downloads (tooling/linux-build/apple_aea.py persistent())."""
    TRIES = 12

    def __init__(self, server, url):
        self.server, self.url, self.at = server, url, 0
        self.reply = server.open(url)
        self.size = getattr(self.reply, 'length', None)

    def __enter__(self):
        return self

    def __exit__(self, *failure):
        self.reply.close()

    def read(self, count):
        for attempt in range(1, self.TRIES + 1):
            try:
                data = self.reply.read(count)
            except OSError:
                data = b''
            if data or self.size is None or self.at >= self.size:
                self.at += len(data)
                return data
            self.reply.close()
            if attempt > 1:
                time.sleep(min(30, 1 + 2 ** (attempt - 1)))
            try:
                self.reply = self.server.open(self.url, self.at)
            except Bad as error:
                failure = error
                continue
            if self.at and self.reply.status != 206:      # the whole file again: skip what is here
                for start in range(0, self.at, CHUNK):
                    self.reply.read(min(CHUNK, self.at - start))
            failure = Bad(f'the update server closes the connection after {self.at} of {self.size} bytes')
        raise failure


class Archive:
    """One tar file with package.json and blobs/."""
    def __init__(self, path):
        try:
            self.tar = tarfile.open(path, 'r:')
        except (OSError, tarfile.TarError) as error:
            raise Bad(f'{Path(path).name} cannot be read: {error}') from None

    def member(self, name):
        try:
            return self.tar.extractfile(name)
        except KeyError:
            raise Bad(f'the package file has no {name}') from None

    def package(self):
        return self.member('package.json').read()

    def blob(self, sha):
        return self.member(f'blobs/{sha}')


def source_of(place):
    return Server(place) if re.match(r'https?://', str(place)) else Archive(place)


# ------------------------------------------------------------------------------------------------------------- writing and reading back
def sync_folder(path):
    fd = os.open(path, os.O_RDONLY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def drop_cache(fd):
    if hasattr(os, 'posix_fadvise'):
        os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)


def copy(reader, out, piece, progress):
    done, digest = 0, hashlib.sha256()
    while data := reader.read(CHUNK):
        out.write(data)
        digest.update(data)
        done += len(data)
        progress(len(data))
        if done > piece['bytes']:
            break
    if done != piece['bytes'] or digest.hexdigest() != piece['sha256']:
        raise Bad(f"a piece arrived damaged ({done} of {piece['bytes']} bytes): nothing was switched")


def write_file(path, reader, piece, progress=lambda n: None):
    """PATH holds PIECE, read back from the medium."""
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, 'wb') as out:
        copy(reader, out, piece, progress)
        out.flush()
        os.fsync(out.fileno())
        drop_cache(out.fileno())
    sync_folder(path.parent)
    if package.file_sha(path) != piece['sha256']:
        raise Bad(f'{path.name} does not read back as written: nothing was switched')


def piece_of(data):
    return {'sha256': hashlib.sha256(data).hexdigest(), 'bytes': len(data)}


def replace_file(path, reader, piece):
    """PATH becomes PIECE by one rename."""
    new = path.with_name(path.name + '.new')
    write_file(new, reader, piece)
    os.replace(new, path)
    sync_folder(path.parent)


def replace_text(path, text):
    data = text.encode()
    replace_file(path, io.BytesIO(data), piece_of(data))


def write_device(path, reader, piece):
    """The partition PATH starts with PIECE, read back from the medium."""
    with open(path, 'r+b', buffering=0) as out:
        copy(reader, out, piece, lambda n: None)
        os.fsync(out.fileno())
        if hasattr(os, 'posix_fadvise') and Path(path).is_block_device():
            fcntl.ioctl(out.fileno(), BLKFLSBUF)
    if device_sha(path, piece['bytes']) != piece['sha256']:
        raise Unverified('boot_a does not read back as written. Do not restart the tablet: start the update again.')


def device_sha(path, size):
    digest = hashlib.sha256()
    with open(path, 'rb') as f:
        while size and (data := f.read(min(size, CHUNK))):
            digest.update(data)
            size -= len(data)
    return digest.hexdigest() if not size else ''


# ------------------------------------------------------------------------------------------------------------------- the boot menu
class Menu:
    """unixnu.toml as text blocks, one per [[entry]], so what this program does not own stays as it is, byte for byte."""
    def __init__(self, text):
        head, *blocks = re.split(r'(?m)^(?=\[\[entry\]\][ \t]*$)', text)
        self.head = head
        self.entries = [(tomllib.loads(block)['entry'][0], block) for block in blocks]
        self.data = tomllib.loads(text)
        if [entry for entry, _ in self.entries] != self.data.get('entry'):
            raise Bad('this tablet\'s boot menu file has a form the updater does not know')

    @property
    def default(self):
        return self.data['boot']['default']

    def entry(self, name):
        return next((entry for entry, _ in self.entries if entry.get('id') == name), None)


def entry_text(entry):
    return '[[entry]]\n' + ''.join(f'{key} = {json.dumps(value)}\n' for key, value in entry.items()) + '\n'


def folder_of(entry):
    """The version folder (under Payloads) an xnu entry starts from."""
    return Path(entry['path']).parts[1]


def new_menu(old, manifest, folder, rollback, maint):
    """The menu text with MANIFEST's systems in FOLDER, the ROLLBACK entry, and everything else of the OLD menu as it was. The Tools
    entry of a menu written before W-527 goes: the start menu has no such page any more."""
    head = re.sub(r'(?m)^(default\s*=\s*).*$', lambda m: m[1] + json.dumps(manifest['default']), old.head, count=1)
    text = head
    for entry in manifest['menu']:
        moved = {key: f'Payloads/{folder}/{entry[key]}' for key in ('path', 'initrd') if key in entry}
        text += entry_text(entry | moved)
    if rollback:
        text += entry_text(rollback)
    for entry, block in old.entries:
        if entry.get('type') == 'xnu' or (entry.get('type'), entry.get('action')) == ('action', 'tools'):
            continue
        if maint and entry.get('id') == 'maint-linux':
            block = entry_text(entry | maint)
        text += block if block.endswith('\n') else block + '\n'
    made = Menu(text)
    kept = lambda menu: {k: v for k, v in menu.data.items() if k != 'entry'} | {'boot': menu.data['boot'] | {'default': ''}}  # noqa: E731
    if kept(made) != kept(old) or made.default != manifest['default'] or not made.entry(made.default):
        raise Bad('the new boot menu does not parse back as intended: nothing was switched')
    return text


# --------------------------------------------------------------------------------------------------------------------- the tablet
class Tablet:
    """The mounted volumes and boot_a. ESP and SHARED are folders, BOOT_A is a device or a file."""
    def __init__(self, esp, shared, boot_a, place):
        self.esp, self.boot_a, self.place = Path(esp), Path(boot_a), place     # place: the ESP's {first_lba, blocks}
        self.home = Path(shared) / 'piano-update'

    def json(self, name):
        try:
            return json.loads((self.home / name).read_text())
        except (OSError, ValueError):
            return {}

    def menu(self):
        return Menu((self.esp / MENU).read_text())


def find_partition(name, sysfs='/sys', controller='1d84000'):
    """(device node, first LBA, blocks) of partition NAME on the tablet's own storage. A USB stick can carry any label."""
    found = []
    for node in Path(sysfs, 'class/block').iterdir():
        if controller in str(node.resolve()) and f'PARTNAME={name}\n' in (node / 'uevent').read_text():
            first, sectors = (int((node / part).read_text()) for part in ('start', 'size'))
            found.append((f'/dev/{node.name}', first * 512 // BLOCK, sectors * 512 // BLOCK))
    if len(found) != 1:
        raise Bad(f'{len(found)} partitions named {name} on this tablet\'s storage')
    return found[0]


# ------------------------------------------------------------------------------------------------------------------------ the plan
class Update:
    """Installs MANIFEST with the pieces of SOURCE (None: every piece is on the tablet already). plan() decides, run() writes."""
    def __init__(self, tablet, manifest, source, raw=b'', say=print, progress=lambda n: None):
        self.t, self.m, self.source, self.raw, self.say, self.progress = tablet, manifest, source, raw, say, progress
        self.folder = f"v-{manifest['version']}"
        self.payloads = tablet.esp / PAYLOADS
        self.old = tablet.menu()
        self.pool = {}
        self.steps = []

    def step(self, text, action, *args):
        self.steps.append((text, action, args))

    def run(self):
        for text, action, args in self.steps:
            self.say(text)
            action(*args)

    # -- what is there -----------------------------------------------------------------------------------------------------------
    def fixed_files(self):
        base = self.t.esp / UNIXNU
        return {p.relative_to(self.t.esp).as_posix(): p for p in base.rglob('*') if p.is_file()
                and package.fixed_path(p.relative_to(self.t.esp).as_posix()) and p.suffix != '.new'}

    def holds(self, path, piece):
        """PATH is PIECE by content. Only a file of the right size is read."""
        if not path.is_file() or path.stat().st_size != piece['bytes']:
            return False
        if path not in self.pool:
            self.pool[path] = package.file_sha(path)
        return self.pool[path] == piece['sha256']

    def local(self, piece):
        """A file of the EFI volume with PIECE's content, or None."""
        for folder in (self.payloads.iterdir() if self.payloads.is_dir() else ()):
            if folder.name.startswith(('v-', 'maint', 'k273')):
                for path in folder.rglob('*'):
                    if self.holds(path, piece):
                        return path
        return next((path for path in self.fixed_files().values() if self.holds(path, piece)), None)

    def reader(self, piece):
        path = self.local(piece)
        if path:
            return open(path, 'rb')
        if not self.source:
            raise Bad('the previous version is not complete on this tablet')
        return self.source.blob(piece['sha256'])

    def put(self, path, piece):
        with self.reader(piece) as data:
            write_file(path, data, piece, self.progress)
        self.pool.pop(path, None)

    def record(self, folder):
        """What is known of the version in FOLDER: its manifest. A version the Mac installed has none and is described from the disk."""
        try:
            return json.loads((self.payloads / folder / 'version.json').read_text())
        except (OSError, ValueError):
            pass
        entry = self.old.entry(self.old.default)
        path = self.payloads / folder
        system = {p.name: {'sha256': package.file_sha(p), 'bytes': p.stat().st_size} for p in path.iterdir() if p.is_file()}
        version = f"mac-{system[Path(entry['path']).name]['sha256'][:8]}"
        menu = [e | {k: Path(e[k]).name for k in ('path', 'initrd') if k in e}
                for e, _ in self.old.entries if e.get('type') == 'xnu' and folder_of(e) == folder and e['id'] != ROLLBACK]
        for e in menu:
            if e['id'] == entry['id']:
                e['args'] = label(e['args'], version)
        size = self.m['boot_a']['bytes'] if self.m.get('boot_a') else 0
        return {'schema': package.SCHEMA, 'unit': self.m['unit'], 'version': version, 'commit': '', 'subject': 'installed from the Mac',
                'esp': self.t.place, 'system': system, 'menu': menu, 'default': entry['id'],
                'files': {name: {'sha256': package.file_sha(p), 'bytes': p.stat().st_size} for name, p in self.fixed_files().items()},
                'boot_a': {'sha256': device_sha(self.t.boot_a, size), 'bytes': size} if size else None,
                'userland': {'stage': healthy(self.t)[1]}}

    def rollback(self):
        """(folder, record) of the version the boot guard falls back to: the running default if it is known to reach the desktop,
        else the rollback version that is there."""
        folder = folder_of(self.old.entry(self.old.default))
        spare = self.old.entry(ROLLBACK)
        if folder != self.folder:
            record = self.record(folder)
            if record['version'].startswith('mac-') or healthy(self.t)[0] == record['version']:
                return folder, record
        if spare and folder_of(spare) != self.folder:
            return folder_of(spare), self.record(folder_of(spare))
        return None, None

    # -- what to do --------------------------------------------------------------------------------------------------------------
    def plan(self):
        m, t = self.m, self.t
        if m['esp'] != t.place:
            raise Bad('this package is for a tablet with another partition layout')
        target = self.payloads / self.folder
        keep, kept = self.rollback()
        maint, maint_folder = self.maint()
        named = {folder_of(e) for e, _ in self.old.entries if e.get('type') in ('xnu', 'linux')}
        for path in sorted(self.payloads.iterdir()):
            if path.name.startswith(('v-', 'maint-')) and path.name not in named | {self.folder, maint_folder}:
                self.step(f'remove the unused {path.name}', shutil.rmtree, path)

        # the new version's folder, whole, while the menu names the running one
        wanted = {target / name: piece for name, piece in m['system'].items()}
        wanted |= {target / 'files' / name: piece for name, piece in m['files'].items()}
        boot = m.get('boot_a')
        boot_changes = bool(boot) and device_sha(t.boot_a, boot['bytes']) != boot['sha256']
        if boot_changes:
            wanted[target / 'boot_a.img'] = boot
        if maint:
            wanted |= {self.payloads / maint_folder / name: piece for name, piece in m['maint']['files'].items()}
        new_bytes = 0
        for path, piece in wanted.items():
            if not self.holds(path, piece):
                where = 'copy' if self.local(piece) else 'fetch'
                new_bytes += piece['bytes']
                self.step(f"{where} {path.relative_to(self.payloads)} ({piece['bytes'] / 1e6:.1f} MB)", self.put, path, piece)
        if self.source:
            self.step('record the version', replace_text, target / 'version.json', json.dumps(m, indent=1, sort_keys=True))

        # the userland archive, for macOS to install once it runs on the new kernel
        if 'archive' in m['userland']:
            home = t.home / m['version']
            for name, piece in (('userland-update.tar', m['userland']['archive']), ('apply-update.sh', m['userland']['apply'])):
                if not self.holds(home / name, piece):
                    self.step(f"fetch {name} ({piece['bytes'] / 1e6:.1f} MB)", self.put, home / name, piece)
            self.step('keep the signed manifest for macOS', self.keep_package, home / 'package.json')   # Shared is not root's alone

        # what the running version needs to come back
        live = self.fixed_files()
        changed = [name for name, piece in m['files'].items() if name not in live or not self.holds(live[name], piece)]
        if kept:
            back = self.payloads / keep
            for name in changed:
                piece = kept['files'].get(name)
                if piece and not self.holds(back / 'files' / name, piece):
                    new_bytes += piece['bytes']
                    self.step(f'keep the running {name}', self.put, back / 'files' / name, piece)
            if boot_changes and kept.get('boot_a') and not self.holds(back / 'boot_a.img', kept['boot_a']):
                new_bytes += kept['boot_a']['bytes']
                self.step('keep the running boot_a', self.save_boot_a, back / 'boot_a.img', kept['boot_a'])
            if not (back / 'version.json').is_file():
                self.step('record the running version', replace_text, back / 'version.json', json.dumps(kept, indent=1, sort_keys=True))
        self.new_bytes = new_bytes

        # the switch
        if boot_changes:
            self.step('write boot_a: do not switch the tablet off', self.write_boot_a, target / 'boot_a.img', boot)
        for name in changed:
            self.step(f'replace {name}', self.replace_fixed, t.esp / name, target / 'files' / name, m['files'][name])
        entry = None
        if kept:
            entry = next(dict(e) for e in kept['menu'] if e['id'] == kept['default'])
            entry |= {'id': ROLLBACK, 'title': f"macOS, previous version ({kept['version']})"}
            entry |= {key: f'Payloads/{keep}/{entry[key]}' for key in ('path', 'initrd') if key in entry}
        text = new_menu(self.old, m, self.folder, entry, maint)
        self.step(f"make {m['version']} the version that starts", replace_text, t.esp / MENU, text)
        state = {'default': brief(m), 'rollback': brief(kept) if kept else None, 'result': {'ok': True, 'text': ''}}
        self.step('tell macOS', self.finish, state, {self.folder, keep, maint_folder})
        return self

    def maint(self):
        """(the menu entry's new values, folder) of a maintenance system that differs from the installed one; else (None, its folder)."""
        entry = self.old.entry('maint-linux')
        there = folder_of(entry) if entry else ''
        new = self.m.get('maint')
        if not new or not entry or 'piano.installer=1' in entry.get('args', '').split():
            return None, there      # the installation environment has this updater in it and updates itself (tooling/installer/environment.py)
        names = {'path': 'Image', 'initrd': 'initrd.gz', 'dtb': 'piano.dtb'}
        same = all(self.holds(self.payloads / there / name, new['files'][name]) for name in names.values())
        if same and entry.get('args') == new['args']:
            return None, there
        folder = f"maint-{new['files']['initrd.gz']['sha256'][:12]}"
        return {key: f'Payloads/{folder}/{name}' for key, name in names.items()} | {'args': new['args']}, folder

    # -- the steps that are more than one call ----------------------------------------------------------------------------------
    def save_boot_a(self, path, piece):
        with open(self.t.boot_a, 'rb') as data:
            write_file(path, Limited(data, piece['bytes']), piece)

    def keep_package(self, path):
        replace_file(path, io.BytesIO(self.raw), piece_of(self.raw))

    def write_boot_a(self, path, piece):
        with open(path, 'rb') as data:
            write_device(self.t.boot_a, data, piece)

    def replace_fixed(self, path, source, piece):
        with open(source, 'rb') as data:
            path.parent.mkdir(parents=True, exist_ok=True)
            replace_file(path, data, piece)

    def finish(self, state, used):
        replace_text(self.t.home / 'state.json', json.dumps(state, indent=1))
        for path in self.payloads.iterdir():
            if path.name.startswith(('v-', 'maint', 'k273')) and path.name not in used:
                shutil.rmtree(path)
        for path in self.t.home.iterdir():
            if path.is_dir() and path.name != self.m['version']:
                shutil.rmtree(path)


class Limited:
    def __init__(self, f, left):
        self.f, self.left = f, left

    def read(self, n):
        data = self.f.read(min(n, self.left))
        self.left -= len(data)
        return data


def brief(record):
    return {'version': record['version'], 'subject': record.get('subject', ''), 'stage': record['userland']['stage']}


def label(args, version):
    return ' '.join([a for a in args.split() if not a.startswith(LABEL)] + [LABEL + version])


def healthy(tablet):
    """(version, userland stage) of the last start that reached the desktop, as macOS wrote them; version "-": installed from the Mac."""
    try:
        version, stage = (tablet.home / 'healthy').read_text().split()
        return version, stage
    except (OSError, ValueError):
        return '', ''


def verify_pack(name, place, *, manifest_sha256=None):
    """Local, explicitly selected macOS pack. No tablet, maintenance state or boot devices are opened."""
    if name == 'directinfer':
        print('directinfer: retired as a standalone pack (OS NPU and FastRPC drivers now ship in base userland); nothing changed')
        return
    import enhancement
    source = Path(place)
    selected = None
    if source.is_dir():
        source /= f'{name}.manifest.json'
    elif source.name.endswith('.tar.zst'):
        selected = source.name
        source = source.with_name(f'{name}.manifest.json')
    raw = source.read_bytes()
    if manifest_sha256 is not None and hashlib.sha256(raw).hexdigest() != manifest_sha256:
        raise Bad(f'{name}: manifest SHA-256 mismatch')
    manifest = json.loads(raw)
    filename = package.check_pack(manifest, name, enhancement.running_abi(name))
    if selected and filename != selected:
        raise Bad(f'{source.name} describes {filename}, not {selected}')
    with tempfile.TemporaryDirectory() as tmp:
        work = Path(tmp)
        # Verify a private copy, including the exact member set.
        archive = work / 'pack.tar.zst'
        shutil.copyfile(source.with_name(filename), archive)
        if package.file_sha(archive) != manifest['pack_sha256']:
            raise Bad(f'{filename}: archive SHA-256 mismatch')
        enhancement.unpack(archive, manifest, work / 'payload')
    print(f"{name} {manifest['version']}: verified")


def install(tablet, place, public, *, unit, dry=False, **ui):
    """The newest package of PLACE becomes the version that starts. True when something was installed."""
    source = source_of(place)
    raw = source.package()
    manifest = package.unseal(raw, public)
    if manifest['unit'] != unit:
        raise Bad(f"this package is for {manifest['unit']}, and this tablet is {unit}")
    if folder_of(tablet.menu().entry(tablet.menu().default)) == f"v-{manifest['version']}":
        ui.get('say', print)(f"{manifest['version']} is the newest version and is installed")
        return False
    return carry_out(Update(tablet, manifest, source, raw, **ui), dry)


def previous(tablet, *, dry=False, **ui):
    """The rollback version becomes the version that starts."""
    menu = tablet.menu()
    entry = menu.entry(ROLLBACK)
    if not entry:
        raise Bad('there is no previous version on this tablet')
    folder = folder_of(entry)
    manifest = json.loads((tablet.esp / PAYLOADS / folder / 'version.json').read_text())
    manifest['userland'] = {'stage': manifest['userland']['stage']}   # macOS keeps the previous userland itself (userland.prev)
    manifest.pop('maint', None)
    update = Update(tablet, manifest, None, **ui)
    update.folder = folder
    return carry_out(update, dry)


def carry_out(update, dry):
    update.plan()
    free = shutil.disk_usage(update.t.esp).free
    was = folder_of(update.old.entry(update.old.default))   # both versions first, for a photo of the screen
    update.say(f"{was.removeprefix('v-') if was.startswith('v-') else 'the version installed from the Mac'} -> {update.folder.removeprefix('v-')}")
    if dry:
        for text, _, _ in update.steps:
            update.say(text)
        update.say(f'dry run: nothing was written ({update.new_bytes / 1e6:.0f} MB needed, {free / 1e6:.0f} MB free)')
        return False
    update.run()
    return True


# ------------------------------------------------------------------------------------------------------------------ the session
class Screen:
    """The tablet's text console and its volume and power keys."""
    KEYS = {114: 'down', 115: 'up', 116: 'ok'}

    def __init__(self, tty='/dev/tty1'):
        try:
            self.tty = open(tty, 'w', buffering=1)
        except OSError:
            self.tty = sys.stdout
        self.done = self.shown = 0

    def say(self, text=''):
        keepalive()
        print(text, flush=True)
        if self.tty is not sys.stdout:
            self.tty.write(text + '\n')

    def progress(self, n):
        self.done += n
        if self.done - self.shown >= 16 * CHUNK:
            self.shown = self.done
            keepalive()
            self.tty.write(f'\r  {self.done / 1e6:.0f} MB\r')
            self.tty.flush()

    def choose(self, title, choices):
        import select
        import struct
        files = [open(p, 'rb', buffering=0) for p in sorted(Path('/dev/input').glob('event*'))]
        at = 0
        while True:
            self.tty.write('\033[2J\033[H' + title + '\n\n')
            for i, text in enumerate(choices):
                self.tty.write(('> ' if i == at else '  ') + text + '\n')
            self.tty.write('\nvolume keys: move, power key: choose\n')
            self.tty.flush()
            key = None
            while not key:
                for f in select.select(files, [], [])[0]:
                    kind, code, value = struct.unpack('16xHHi', f.read(24))
                    if kind == 1 and value == 1:
                        key = self.KEYS.get(code)
            keepalive()
            if key == 'ok':
                return at
            at = (at + (1 if key == 'down' else -1)) % len(choices)


def keepalive():
    """The maintenance system restarts after an idle time (piano-maint watchdog): this session is not idle."""
    state = Path('/run/piano-maint')
    if state.is_dir():
        (state / 'keepalive').touch()
    if Path('/run/installer-active').exists():      # the installation environment's own mark (tooling/installer/init)
        subprocess.run(['installer-mark'])


def mount(name, kind, folder, options):
    device, first, blocks = find_partition(name, controller=CONTROLLER)
    Path(folder).mkdir(parents=True, exist_ok=True)
    if not os.path.ismount(folder):
        if kind == 'hfsplus':       # a volume macOS did not put away cleanly mounts read-only until it is checked
            subprocess.run(['fsck.hfsplus', '-p', device], stdout=subprocess.DEVNULL)
        subprocess.run(['mount', '-t', kind, '-o', options, device, folder], check=True)
    return Path(folder), {'first_lba': first, 'blocks': blocks}


CONTROLLER = '1d84000'      # the UFS controller's address (dts/piano.dts): the tablet's own storage


def open_tablet():
    # dirsync: without it vfat may write a new folder's name before the folder itself, and a power cut between the two leaves a folder
    # full of old bytes, whose removal would free blocks of living files (tests/rehearse.py --every-write)
    esp, place = mount('esp', 'vfat', '/run/piano-update/esp', 'umask=077,dirsync')
    shared, _ = mount('shared_data', 'hfsplus', '/run/piano-update/shared', 'umask=022')
    if os.statvfs(shared).f_flag & os.ST_RDONLY:
        raise Bad('the volume Shared needs First Aid in macOS\'s Disk Utility first')
    (shared / 'piano-update').mkdir(exist_ok=True)
    return Tablet(esp, shared, find_partition('boot_a', controller=CONTROLLER)[0], place)


def restart():
    os.sync()
    for folder in ('esp', 'shared'):
        subprocess.run(['umount', f'/run/piano-update/{folder}'])
    subprocess.run(['reboot', '-f'])


def join_wifi(config, screen):
    screen.say(f"joining {config['wifi']['ssid']}")
    done = subprocess.run([sys.executable, str(Path(__file__).with_name('wifi.py')), 'connect'], input=json.dumps(config['wifi']),
                          capture_output=True, text=True)
    if done.returncode:
        raise Bad(f'no Wi-Fi: {done.stderr.strip() or done.stdout.strip()}')


def stick():
    """The newest piano-update*.tar on a USB stick."""
    for node in sorted(Path('/sys/class/block').iterdir()):
        if '/usb' in str(node.resolve()):
            folder = Path('/run/piano-update/usb') / node.name
            folder.mkdir(parents=True, exist_ok=True)
            for kind in ('vfat', 'exfat', 'hfsplus'):
                if not subprocess.run(['mount', '-t', kind, '-o', 'ro', f'/dev/{node.name}', folder], stderr=subprocess.DEVNULL).returncode:
                    if found := sorted(folder.glob('piano-update*.tar'), key=lambda p: p.stat().st_mtime):
                        return found[-1]
    return None


def do(action, tablet, screen, public, place=None, dry=False):
    ui = {'say': screen.say, 'progress': screen.progress, 'dry': dry}
    if action == 'previous':
        return previous(tablet, **ui)
    config = tablet.json('config.json')
    if not config.get('unit'):
        raise Bad('this tablet is not set up for updates: run "piano-update setup" in macOS')
    if not place:
        place = stick() or config['url']
    if re.match(r'https?://', str(place)):
        join_wifi(config, screen)
        place = f"{place.rstrip('/')}/{config['unit']}"
    return install(tablet, place, public, unit=config['unit'], **ui)


def session(public):
    """One start of the maintenance system."""
    screen = Screen()
    try:
        tablet = open_tablet()
    except (Bad, OSError, subprocess.CalledProcessError) as error:
        if screen.choose(f'The updater is not available: {error}', ['Restart into macOS', 'Stay here (USB maintenance)']) == 0:
            restart()
        return
    request = tablet.json('request.json')
    choices = ['install', 'previous', 'restart', 'stay']
    while True:
        action = request.get('action')
        if not action:
            action = choices[screen.choose('Piano maintenance system', [
                'Install the newest version', 'Go back to the previous version', 'Restart into macOS', 'Stay here (USB maintenance)'])]
        if action == 'stay':
            screen.say('the USB agent is ready')
            return
        if action == 'restart':
            return restart()
        try:
            place = tablet.home / request['file'] if request.get('file') else request.get('url')
            if request:                             # one start per request, whatever comes of it
                keep_result(tablet, False, 'the update was interrupted')
                (tablet.home / 'request.json').unlink(missing_ok=True)
            if not do(action, tablet, screen, public, place):
                keep_result(tablet, True, '')
            screen.say('done: restarting')
            return restart()
        except Unverified as error:
            screen.say(str(error))
            screen.choose(str(error), ['Try again'])
            request = request | {'action': action}
        except (Bad, OSError, KeyError, ValueError, subprocess.CalledProcessError) as error:
            screen.say(f'not updated: {error}')
            keep_result(tablet, False, str(error))
            if request:
                return restart()
            time.sleep(10)


def keep_result(tablet, ok, text):
    replace_text(tablet.home / 'state.json', json.dumps(tablet.json('state.json') | {'result': {'ok': ok, 'text': text}}, indent=1))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('action', choices=('run', 'install', 'previous'))
    p.add_argument('--from', dest='place', help='a package file, or the server\'s address')
    p.add_argument('--pack', choices=package.PACK_ABI, help='verify this userland pack in a local directory, archive or manifest')
    p.add_argument('--manifest-sha256', help='trusted digest of the standalone manifest')
    p.add_argument('--dry-run', action='store_true', help='print every step, write nothing')
    p.add_argument('--key', default=str(Path(__file__).with_name('update-key.pub')), help='the owner\'s public key')
    args = p.parse_args()
    if args.pack:
        if args.action != 'install' or (args.pack != 'directinfer' and not args.place):
            p.error('--pack requires install --from DIR, ARCHIVE or MANIFEST')
        if args.pack != 'directinfer' and not args.dry_run:
            p.error('--pack only verifies here (--dry-run); sudo piano-update install --pack installs')
        try:
            return verify_pack(args.pack, args.place, manifest_sha256=args.manifest_sha256)
        except (Bad, OSError, ValueError, tarfile.TarError, subprocess.CalledProcessError) as error:
            sys.exit(f'{args.pack}: {error}')
    if args.manifest_sha256 is not None:
        p.error('--manifest-sha256 requires --pack')
    if args.action == 'run':
        return session(args.key)
    try:
        do(args.action, open_tablet(), Screen(), args.key, args.place, args.dry_run)
    except (Bad, Unverified) as error:
        sys.exit(str(error))


if __name__ == '__main__':
    main()
