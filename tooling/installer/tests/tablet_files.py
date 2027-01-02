# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddmr6
# Origin: https://github.com/yzddmr6/onepluspad-2pro-macos 8ba1bacd308cd8c9f370867ffa0f331450a854c4, tests/installer/test_tablet.py (Tablet,
# FakeShell, FakeSystem, FakeAssembly). Changed: a file of its own, a real partition table in a sparse file (disks.py), this board's
# partitions and ESP, and a power cut at every change of the storage.
"""A tablet for the installer's tests: its partition table in a sparse file, each partition a file or a folder of its own, and the
installation environment's commands done on them."""
from contextlib import contextmanager
import hashlib
import importlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import sys
import types
import unittest
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent), str(HERE)]
import disks  # noqa: E402
import identity  # noqa: E402
import test_board_files  # noqa: E402

try:
    import tablet
    import assembly
    from tooling.persist.volumes.installation import Window, stage
except ImportError as error:   # the parts other changes bring: environment.py, transfer.py, tooling/persist/volumes, account_seed.py
    raise unittest.SkipTest(f'needs the combined tree: {error}') from None
from local import LocalFastboot, LocalSerial  # noqa: E402

OWN = 'rdinit=/init piano.installer=1 piano.initrd_sha256=' + 'a1' * 32
ENV = {name: b'installer ' + name.encode() for name in ('Image', 'initramfs.img', 'piano.dtb')} | dict(cmdline=OWN.encode())
SYSTEM, PREBOOT = 'A1F403C5-3F35-493E-9265-223E2549ECF9', 'E1E30F61-F6D6-4E1E-9F2D-1D3E5A0B9C11'
NEXT_SYSTEM = 'B' * 8 + SYSTEM[8:]
RECORDS = [dict(path='/image/OS/sbin/launchd', cpu=1, subtype=2, filetype=2, hash_type=2, cdhash='11')]
APPLE = assembly.struct.pack('<2I', 1, 8) + assembly.struct.pack('<I16sI', 2, b'apple' * 3 + b'!', 1) + bytes(24)   # its trust cache
COMMIT = 900   # the block of the macOS partition whose text names the System volume there
BOOT_NUMBERS = {'boot_a': 12, 'boot_b': 48}
SMALL_BOOT = 4096 * 4
FACTORY_WIFI = '020000000001'


class Stop(Exception):
    """The power goes."""


def sha(data):
    return hashlib.sha256(data).hexdigest()


def slots_line(vendor_boot, active='a', android='a', vab=None, whole=None):
    """What slots.py reports of a tablet whose vbmeta_a describes VENDOR_BOOT."""
    size = min(4096, len(vendor_boot))
    line = f'SLOTS active={active} android={android} vendor_boot_a={size}:5a17:{sha(bytes.fromhex("5a17") + vendor_boot[:size])}'
    if vab is not None:
        line += f' vab={vab}'
    if whole is not None:
        line += f' whole={whole}'
    return line


class Tablet:
    dmesg = ''

    def __init__(self, root):
        self.root = Path(root)
        for path in ('run/piano', 'proc', 'etc', 'dev/disk/by-partlabel', 'store', 'opt/piano'):
            (self.root / path).mkdir(parents=True)
        self.disk = disks.factory_disk(self.root / 'store/lun0')
        self.changes, self.cut, self.log, self.table = 0, None, [], None
        self.active_slot = 'a'
        (self.root / 'etc/piano-installer.json').write_text('{"version": "0.2.0", "url": "https://release.example/installer.img"}')
        (self.root / 'proc/cmdline').write_text(OWN + ' androidboot.serialno=fixture\n')
        (self.root / 'run/piano/abl-cmdline').write_text(OWN + ' androidboot.serialno=fixture\n')
        self.power(80, False)
        self.triplet = {name: (name + ' android ').encode() * (SMALL_BOOT // len(name + ' android ')) for name in tablet.TRIPLET}
        for name, data in self.triplet.items():
            (self.root / 'dev/disk/by-partlabel' / name).write_bytes(data)
        self.slots = slots_line(self.triplet['vendor_boot_a'])
        self.sysfs()
        (self.data('userdata')).write_bytes(b'photos')

    def reset(self):
        """What a restart of the tablet leaves: the storage."""
        self.cut = None
        for name in ('setup-esp', 'setup-shared', 'setup-linux'):
            point = self.root / 'run' / name
            if point.is_symlink():
                point.unlink()

    def is_held(self, by='blockdev'):
        """Whether something has a partition open as BY asks the kernel to read the table again: it keeps the old one then."""
        return False

    def change(self, what):
        """Before and after each change of the storage the power may go: CUT counts them down."""
        self.changes += 1
        if self.cut is not None and self.changes > self.cut:
            raise Stop(what)

    def power(self, capacity, online):
        for name, files in (('battery', dict(type='Battery', capacity=capacity, status='Discharging')),
                            ('usb', dict(type='USB', online=int(online)))):
            place = self.root / 'sys/class/power_supply' / name
            place.mkdir(parents=True, exist_ok=True)
            for key, value in files.items():
                (place / key).write_text(f'{value}\n')

    @property
    def parts(self):
        if self.table is None:
            self.table = {p['name']: p for p in disks.Gpt(self.disk).parts()}
        return self.table

    def data(self, name):
        """The storage of partition NAME: it goes with the place on the disk, not with the number."""
        return self.root / f'store/{self.parts[name]["first"]}'

    def sysfs(self):
        block = self.root / 'sys/class/block'
        shutil.rmtree(block, ignore_errors=True)
        internal = self.root / 'dev/disk'
        for link in internal.glob('internal*'):
            link.unlink()
        for name, part in self.parts.items():
            node = block / f'sda{part["number"]}'
            node.mkdir(parents=True)
            # The kernel's own form of the name: low bytes, 0 ends it, '!' where C's isprint() (with 0xA0-0xFF) says no.
            shown = bytes(ord('!') if c < 32 or 127 <= c < 160 else c for c in name.encode('utf-16-le')[::2].split(b'\0')[0])
            (node / 'uevent').write_bytes(f'DEVNAME=sda{part["number"]}\nPARTN={part["number"]}\nPARTNAME='.encode() + shown + b'\n')
            (node / 'start').write_text(f'{part["first"] * 8}\n')
            (node / 'size').write_text(f'{(part["last"] - part["first"] + 1) * 8}\n')
            store = self.data(name)
            if name in ('userdata', 'macos_data', 'windows_data', 'windows_msr', 'windows_c', 'windows_winre',
                        'linux_rootfs', 'metadata') and not store.exists():
                with store.open('wb') as stream:
                    stream.truncate(8 << 20)
            if name == 'macos_nvram' and not store.exists():
                store.write_bytes(b'left' * (2 << 20))   # what was in the place before
            for link in (internal / f'internal{part["number"]}', self.root / f'dev/sda{part["number"]}'):
                link.unlink(missing_ok=True)
                link.symlink_to(store)
        for name, number in BOOT_NUMBERS.items():
            node = block / f'sde{number}'
            node.mkdir()
            (node / 'uevent').write_text(f'DEVNAME=sde{number}\nPARTN={number}\nPARTNAME={name}\n')
            (node / 'size').write_text(f'{SMALL_BOOT // 512}\n')
        for at, name in enumerate(('init_boot_a', 'vendor_boot_a')):
            node = block / f'sde{at + 1}'
            node.mkdir()
            (node / 'uevent').write_text(f'DEVNAME=sde{at + 1}\nPARTN={at + 1}\nPARTNAME={name}\n')
        for name, dev in (('boot_a', 'sde12'), ('init_boot_a', 'sde1'), ('vendor_boot_a', 'sde2')):
            link = self.root / 'dev' / dev
            if not link.is_symlink():
                link.symlink_to(f'disk/by-partlabel/{name}')

    def boot(self, name='boot_a'):
        return (self.root / 'dev/disk/by-partlabel' / name).read_bytes()

    def files(self, name='esp'):
        store = self.data(name)
        return {p.relative_to(store).as_posix(): p.read_bytes() for p in sorted(store.rglob('*')) if p.is_file()}

    def system(self):
        with self.data('macos_data').open('rb') as disk:
            return System(disk.fileno()).installed[0]

    def make_system(self, uuid, xid=7):
        """The checkpoint of the macOS partition: its System volume and its number, in one write."""
        with self.data('macos_data').open('r+b') as disk:
            os.pwrite(disk.fileno(), f'{uuid:36}{xid}'.encode().ljust(64, b'\0'), COMMIT * 4096)


class Shell(LocalSerial):
    def __init__(self, files):
        super().__init__(files.root)
        self.t = files
        self.writable = False
        self.checked = []

    def run(self, command, timeout=600, quiet=False):
        env = re.fullmatch(r'if piano-self-image (\S+); then echo present; fi', command)
        if env:
            place = Path(env[1])
            return 'present' if all((place / n).is_file() and (place / n).read_bytes() == d for n, d in ENV.items()) else ''
        return '\n'.join(filter(None, (self.simple(shlex.split(part)) for part in re.split(r'\s*(?:;|&&)\s*', command)))).strip()

    def simple(self, words):
        t, name = self.t, words[0]
        if words[:2] == ['installer-device', 'inspect']:
            mounts = ''.join(f'/dev/sda35 /run/{p} vfat rw 0 0\n' for p in ('setup-esp', 'setup-shared') if (t.root / 'run' / p).is_symlink())
            return f'MODEL=xiaomi,piano qcom,sm8750\n{t.slots}\nTABLE\n' + disks.report(t.disk) + '\nMOUNTS\nproc /proc proc rw 0 0\n' + mounts
        if words == ['piano-net', 'address']:
            return FACTORY_WIFI
        if words[:2] == ['installer-device', 'boot-info']:
            return '\n'.join(f'{n} {len(t.boot(n))}\n{sha(t.boot(n))}  /dev/disk/by-partlabel/{n}' for n in tablet.TRIPLET)
        if words[:2] == ['installer-device', 'sensors']:
            (t.root / 'run/sensors').mkdir(exist_ok=True)
            (t.root / 'run/sensors/persist.tar').write_bytes(b'registry')
            return 'SOC0'
        if words[:2] == ['installer-device', 'set-next-boot']:
            t.log.append(('next-boot', words[2]))
        elif name == 'python3':
            t.log.append(('mark-boot',))
            return 'boot_a marked'
        elif name == 'blockdev':
            assert len(words) == 3, words   # BusyBox's takes one device
            if words[1] in ('--setrw', '--setro') and words[2] == tablet.CFG['disk']:
                self.writable = words[1] == '--setrw'
            if words[1] == '--rereadpt':
                assert words[2] == tablet.CFG['disk']
                if t.is_held():
                    raise RuntimeError('blockdev: ioctl error on BLKRRPART: Device or resource busy')
                t.sysfs()
        elif name == 'cut' and words[-1] == '/proc/uptime':
            return '321.50'
        elif name == 'dmesg':
            return t.dmesg
        elif name == 'sync':
            t.change('sync')
        elif name == 'mkdir':
            point = self.path(words[-1])
            if not point.is_symlink():
                point.mkdir(parents=True, exist_ok=True)
        elif name == 'fsck.fat':
            assert self.writable and not self.path(tablet.ESP_MOUNT).is_symlink()
            assert words[1] == '-a' and self.path(words[2]).samefile(t.data('esp'))
            self.checked.append(words[2])
        elif name == 'mount':
            if '-w' in words:
                assert self.writable and self.checked[-1] == words[-2]
                assert words[3:6] == ['-w', '-o', 'dirsync']
            store, point = self.path(words[-2]).resolve(), self.path(words[-1])
            kind = store.with_name(store.name + '.kind')
            if not kind.is_file() or kind.read_text() != words[2]:
                raise RuntimeError(f'mount: {words[-2]}: wrong fs type')
            assert self.writable or 'rw' not in words[4].split(','), 'mounted for writing on a read-only disk'
            if not point.is_symlink():
                point.rmdir()
            point.unlink(missing_ok=True)
            point.symlink_to(store)
        elif name == 'umount':
            self.path(words[1]).unlink()
        elif name in ('mkfs.fat', 'mkfs.hfsplus'):
            assert self.writable
            t.change(name)
            store = self.path(words[-1]).resolve()
            if store.is_dir():
                shutil.rmtree(store)
            store.unlink(missing_ok=True)
            store.mkdir()
            store.with_name(store.name + '.kind').write_text('vfat' if name == 'mkfs.fat' else 'hfsplus')
            t.log.append((name, words))
            t.change(name)
        elif name == 'fsck.hfsplus' or words == ['||', ':'] or name == ':':
            pass
        elif name == 'blkid':
            store = self.path(words[-1]).resolve()
            kind = store.with_name(store.name + '.kind')
            return kind.read_text().strip() if kind.is_file() else ''
        elif name in ('e2fsck', 'resize2fs', 'fatlabel'):
            assert self.writable
            t.log.append((name, words))
        elif name == 'blkdiscard':
            partition = next(n for n, p in t.parts.items() if words[1] == f'/dev/sda{p["number"]}')
            t.change('erase')
            store = t.data(partition)
            if store.is_dir():
                shutil.rmtree(store)
            store.write_bytes(b'')
            store.with_name(store.name + '.kind').unlink(missing_ok=True)
            t.log.append(('erase', partition))
            t.change('erase')
        elif name == 'sgdisk' and words[1] == '-i':
            active_num = '12' if getattr(t, 'active_slot', 'a') == 'a' else '48'
            return f'Attribute flags: {"003F" if words[2] == active_num else "0082"}000000000000'
        elif name == 'sgdisk' and words[1].startswith('--backup='):
            self.path(words[1].split('=', 1)[1]).write_bytes(disks.report(t.disk).encode())
            t.saved_table = bytes(disks.Gpt(t.disk).entries)
        elif words[:2] == ['installer-device', 'write-table'] and words[2].startswith('--load-backup='):
            assert self.writable and self.path(words[2].split('=', 1)[1]).is_file()
            gpt = disks.Gpt(t.disk)
            gpt.entries[:] = t.saved_table
            gpt.save()
            t.table = None
            t.log.append(('table-back',))
        elif name == 'sgdisk' and words[1] == '--verify':
            return 'No problems found.'
        elif words[:2] == ['installer-device', 'write-table']:
            assert self.writable
            t.change('table')
            disks.Gpt(t.disk).sgdisk(*words[2:])
            t.table = None
            if not t.is_held('sgdisk'):   # it only warns then, and succeeds
                t.sysfs()
            t.log.append(('table',))
            t.change('table')
        elif name == 'piano-self-image':
            place = Path(words[1])
            place.mkdir(parents=True, exist_ok=True)
            for file, data in ENV.items():
                (place / file).write_bytes(data)
        else:
            raise AssertionError(f'unexpected command: {shlex.join(words)}')
        return ''


class Fastboot(LocalFastboot):
    def flash(self, name, path):
        """Half the partition, then the whole: a cut leaves neither image."""
        data, target = Path(path).read_bytes(), self.shell.t.root / 'dev/disk/by-partlabel' / name
        if name == 'macos_nvram':
            target = self.shell.t.data(name)
        self.shell.t.change('flash')
        target.write_bytes(data[:len(data) // 2] + target.read_bytes()[len(data) // 2:])
        self.shell.t.change('flash')
        target.write_bytes(data)
        self.shell.t.log.append(('flash', name))
        self.shell.t.change('flash')


class System:
    """tooling/persist/volumes system_disk.SystemUpdate over the macOS partition of a Tablet."""

    def __init__(self, fd):
        data = os.pread(fd, 64, COMMIT * 4096).rstrip(b'\0').decode()
        self.installed, self.xid = {0: data[:36].strip(), 2: PREBOOT}, int(data[36:] or 0)

    def system(self, volumes):
        return volumes

    def set_aside(self, sizes):
        return None if self.full else [(1000, size) for size in sizes]

    def free_runs(self):
        return [(1000, (10 << 30) // 4096)]
    full = False


class StoreWindow(Window):
    def installed(self, fd, *_):
        return System(fd)


# A boot image of these tests is its text: the original Android's, or 'hooked SELECTOR UEFI ' in front of it.
HOOK = '''
from pathlib import Path
def read_android(data):
    if b'piano.installer=1' in data[:4096]:
        raise ValueError('boot image is the installer environment')
    return dict(kernel=data)
def read_android_permissive(data):
    if b'piano.installer=1' in data[:4096]:
        raise ValueError('boot image is the installer environment')
    return dict(kernel=data)
def has_linux(kernel):
    return b' android' in kernel
def inspect_hooked_boot(data):
    if b'rooted' in data or b'piano.installer=1' in data[:4096]:
        raise ValueError('AVB payload digest mismatch')
    if data[:4] not in (b'boot', b'hook') or b' android' not in data[-16:] and b'macos-only' not in data:
        raise ValueError('part written')
    return data.split()[2] if data[:4] == b'hook' else None
def is_hooked_with(data, selector, uefi):
    return data[:4] == b'hook' and data.split()[1:3] == [Path(p).read_bytes() for p in (selector, uefi)]
def is_standalone_with(data, uefi):
    return data.startswith(b'standalone ' + Path(uefi).read_bytes() + b' ')
def hook_boot_image(android, selector, uefi, output, live=None, avb_sources=(), capacity=None, permissive=False):
    data = Path(android).read_bytes()
    if not permissive and (b'rooted' in data or b'piano.installer=1' in data[:4096]):
        raise ValueError('AVB payload digest mismatch')
    if b' android' not in data:
        raise ValueError('image_size leaves the FD kernel reservation')
    if data[:4] == b'hook':
        data = data.split(b'|', 1)[1].rjust(len(data), b'.')
    size = capacity or len(data)
    head = b'hook ' + b' '.join(Path(p).read_bytes() for p in (selector, uefi)) + b' |'
    Path(output).write_bytes((head + data[len(head):]).ljust(size, b'.')[:size])
    return output
def seal_standalone_boot(uefi, output, avb_sources=(), capacity=16384):
    head = b'standalone ' + Path(uefi).read_bytes() + b' '
    Path(output).write_bytes(head.ljust(capacity, b'.')[:capacity])
    return output
'''


MODULES = b'Usb.efi', b'Panel.xml'   # of the UEFI, fetched for it


class Release:
    """The parts of a release and of Apple's macOS that the fake assembly makes everything from."""

    def __init__(self, t, version='0.2.0', macos='27.3 (26C1)', system=SYSTEM, records=RECORDS, cover=b'cover image'):
        self.t, self.version, self.macos, self.system, self.records, self.cover = t, version, macos, system, records, cover
        self.recipes, self.menus = [], []

    def boot_tree(self, release, record, before=(), system=None, its_seed=None):
        release.version = self.version
        output, work = release.out / 'build', release.out / 'work'
        shutil.rmtree(output, ignore_errors=True)
        shutil.rmtree(work, ignore_errors=True)
        (output / 'setup').mkdir(parents=True)
        work.mkdir()
        fetched = work / 'fetched'
        fetched.write_bytes(b'collection ' + self.macos.encode())
        (release.out / assembly.KEPT_MODULES).mkdir(exist_ok=True)
        for data in MODULES:
            (release.out / assembly.KEPT_MODULES / sha(data)).write_bytes(data)
        for name, data in (('selector.bin', b'selector'), ('uefi.img', b'uefi' + self.version.encode()), ('apply-update.sh', b'apply ' + self.version.encode()),
                           ('userland-update.tar', b'programs ' + self.version.encode()), ('kernel.adt', test_board_files.release_tree())):
            (output / 'setup' / name).write_bytes(data)
        kernel = work / 'kernel'
        kernel.write_bytes(b'kernel ' + self.version.encode() + self.macos.encode())
        seed = work / 'seed'
        seed.write_bytes(b'seed')
        reader = types.SimpleNamespace()

        def collection(output, *rest):
            image = output / 'inputs/firmware' / assembly.COVER   # every module's firmware file, ABSENT's marker where Android has none
            image.parent.mkdir(parents=True)
            image.write_bytes(self.cover or assembly.stock_firmware.ABSENT)
            return kernel

        @contextmanager
        def stock(shell):
            yield reader
        files = {'SHA256SUMS': (b'sums ' + self.version.encode(), 0o644)}
        with mock.patch.multiple(assembly, collection=collection, driver_files=self.driver_files,
                                 programs=lambda *a: (files, [dict(self.records[0], path='/p', cdhash='22' * 20)])), \
                mock.patch.multiple(assembly.stock_firmware, stock=stock, installed_set=lambda reader: dict(short_name='os3')), \
                mock.patch.multiple(assembly.macos_release, release=lambda: self.macos), \
                mock.patch.multiple(assembly.trust_gate, make_trust=lambda records, base: json.dumps(records).encode()):
            return assembly.boot_tree(release, output, work, record, its_seed or seed, self.records, APPLE if system else b'apple', fetched, before, system)

    def driver_files(self, kc, reader, known, tree):
        path = tree / 'EFI/UniXNU/firmware/gpu.bin'
        path.parent.mkdir(parents=True)
        path.write_bytes(b'gpu')

    def record(self, window):
        volume = lambda index, uuid, group: dict(index=index, name=str(index), role=1, uuid=uuid, group=group, features=0)  # noqa: E731
        data = '8748FE31-7E7F-4BFA-A7E2-7A4F5E14D0F6'
        record = dict(isc=dict(volumes=[]), main=dict(offset=0, size=1, volumes=[
            volume(0, self.system, data), volume(1, data, data), volume(2, PREBOOT, data)]), store=vars(window))
        return dict(record, boot=assembly.build_volumes.boot_properties(record))

    def assemble(self, device, window, recipe, downloads, release):
        self.recipes.append(Path(recipe).read_text())
        release.progress('download', 1, 2)
        self.t.make_system('')
        self.t.change('assemble')
        record = self.record(window)
        result = self.boot_tree(release, record)
        (result['esp'] / assembly.SCAN / 'disk.json').write_text(json.dumps(record))
        self.t.make_system(self.system)
        self.t.log.append(('assemble', device))
        self.t.change('assemble')
        return result

    def assemble_beside(self, device, window, downloads, release, esp, installed):
        record = self.record(window)
        before = assembly.program_records(esp, installed)
        result = self.boot_tree(release, record, before)
        self.t.change('beside')
        with self.t.data('macos_data').open('rb') as disk:
            xid = System(disk.fileno()).xid + 1
            stage(esp, dict(record, switch_xid=xid), assembly.esp_files(result['esp']))
            self.t.change('commit')
            self.t.make_system(self.system, xid)
            self.t.change('commit')
            assembly.resume(esp, System(disk.fileno()))
        return result

    def update(self, esp, installed, downloads, release):
        if not (esp / assembly.SCAN / 'disk.json').is_file():
            return self.boot_tree(release, None, system=assembly.adopted.System.read(esp, installed),
                                  its_seed=esp / installed / assembly.menu_config.SEED)
        record = json.loads((esp / assembly.SCAN / 'disk.json').read_text())
        self.records = json.loads((esp / assembly.SCAN / 'root-inventory.json').read_text())['records']
        result = self.boot_tree(release, record, assembly.program_records(esp, installed))
        shutil.rmtree(result['esp'] / assembly.SCAN)
        return result

    def module(self):
        def download(url, destination, progress, check):
            Path(destination).write_bytes(b'installer.img')
            check(destination)
        return dict(vars(assembly), assemble=self.assemble, assemble_beside=self.assemble_beside, update=self.update, download=download,
                    preflight=lambda: None, check_firmware=lambda shell: None, store_window=lambda first, pages, part: StoreWindow(
                        part.name, (first - part.first) * 4096, pages, first))


class Case(unittest.TestCase):
    """A test with one tablet after another, whose installer uses the fakes above."""

    def setUp(self):
        import tempfile
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)
        hook = self.folder / 'hook.py'
        hook.write_text(HOOK)
        self.made = 0
        real_put = tablet.TabletInstaller.put

        def put(app, root, rel, source):
            app.channel.t.change(rel)
            real_put(app, root, rel, source)
            app.channel.t.change(rel)

        def build(text, stage, reader):
            pack = stage / 'piano-sensors.pack'
            pack.write_bytes(b'sensors')
            return pack

        @contextmanager
        def stock(shell):
            yield None
        for patcher in (mock.patch.object(tablet, 'HOOK_TOOL', hook), mock.patch.object(tablet.TabletInstaller, 'put', put),
                        mock.patch.object(tablet.sensors, 'build', build), mock.patch.object(tablet.stock_firmware, 'stock', stock),
                        mock.patch('os.fsync'),   # the storage here is what Tablet.change() counts, not this computer's
                        mock.patch('builtins.print')):
            patcher.start()
            self.addCleanup(patcher.stop)

    def tablet(self):
        self.made += 1
        return Tablet(self.folder / f'tablet{self.made}')

    def app(self, t, mode, layout=None, release=None, **options):
        """The installer after a start of the installation environment."""
        t.reset()
        shell = Shell(t)
        release = release or Release(t)
        release.t = t
        self.made += 1
        app = tablet.TabletInstaller(mode, layout, options.pop('region', 'zh_CN'), shell, Fastboot(shell, tablet.CFG['disk']),
                                     work=self.folder / f'work{self.made}', assembly=release.module(), **options)
        app.macos = mock.patch.object(tablet.macos_release, 'release', lambda: release.macos)
        run = app.run

        def patched():
            with app.macos:
                return run()
        app.run = patched
        return app

    def installed(self, layout='android-linux-macos', **options):
        t = self.tablet()
        self.app(t, 'install', layout, **options).run()
        return t


__all__ = ['Case', 'MODULES', 'NEXT_SYSTEM', 'Release', 'Stop', 'System', 'Tablet', 'identity', 'importlib', 'slots_line', 'tablet', 'assembly', 'sha']
