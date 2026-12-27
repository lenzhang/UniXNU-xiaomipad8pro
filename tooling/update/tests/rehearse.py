#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The whole update in QEMU: the real maintenance system (kernel, initramfs, updater) on a full-size sparse disk with pad1's partition
table, pad1's own EFI volume, an HFSX Shared and a boot LUN, against tooling/pipeline/serve. Needs a kit and a published store, so
it is run by hand:

  rehearse.py --maint DIR --store STORE --esp ESP.img --boot-a BOOT.img --key PUBLIC.pem --cache DEBS
               --work DIR [--cuts N] [--every-write]

The first run is timed; then N runs are killed at evenly spaced times (QEMU's process ends: what Linux had not flushed is lost) and
finished by a second one. After each: every partition but esp, shared_data and boot_a is untouched, the menu starts a whole
version. --every-write logs one run's writes and looks at the EFI volume after each. Only the network is not the tablet's: the virtual card stands for the Wi-Fi."""
import argparse
import array
import gzip
import hashlib
import importlib.util
import json
import os
import re
import struct
import subprocess
import sys
import tempfile
import threading
import time
import tomllib
from importlib.machinery import SourceFileLoader
from pathlib import Path

import fixture  # noqa: F401  (paths)
import package
import pad1_disk
import updater

TOP = Path(__file__).resolve().parents[3]
B = pad1_disk.B
PCIE = '4010000000.pcie'        # where QEMU's virt machine has its disks
WIFI = '''import subprocess
for c in ('ip link set eth0 up', 'ip addr add 10.0.2.15/24 dev eth0', 'ip route add default via 10.0.2.2'):
    subprocess.run(c.split(), check=True)
'''
PREPARE = '''#!/bin/sh
while read -r module; do insmod "$module" 2>/dev/null; done </etc/piano-update-modules
p=$(grep -lx PARTNAME=shared_data /sys/class/block/*/uevent); p=${p%/uevent}
mkfs.hfsplus -s -v Shared /dev/${p##*/} && mkdir /s && mount -t hfsplus /dev/${p##*/} /s && mkdir /s/piano-update &&
  cp /usr/lib/piano-update/config.json /s/piano-update/ && echo '{"action": "install"}' >/s/piano-update/request.json &&
  umount /s && echo UPDATER prepared >/dev/console
sync; reboot -f
'''
START = f'''#!/bin/sh
while read -r module; do insmod "$module" 2>/dev/null; done </etc/piano-update-modules
python3 -c "
import sys; sys.path.insert(0, '/usr/lib/piano-update'); sys.argv = ['updater.py', 'run']
import updater; updater.CONTROLLER = '{PCIE}'
updater.Screen.choose = lambda self, title, choices: print('menu:', title, '->', choices[0]) or 0
updater.main()" 2>&1 | while read -r l; do echo "UPDATER $l"; done >/dev/console
sync; reboot -f
'''


def load(path, name):
    spec = importlib.util.spec_from_loader(name, SourceFileLoader(name, str(path)))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def copy_data(source, target, at):
    """SOURCE's data into TARGET from block AT, holes left out."""
    with open(source, 'rb') as a, open(target, 'r+b') as b:
        end = os.fstat(a.fileno()).st_size
        pos = 0
        while pos < end:
            try:
                pos = os.lseek(a.fileno(), pos, os.SEEK_DATA)
            except OSError:
                break
            hole = os.lseek(a.fileno(), pos, os.SEEK_HOLE)
            a.seek(pos)
            b.seek(at * B + pos)
            while pos < hole and (data := a.read(min(1 << 20, hole - pos))):
                b.write(data)
                pos += len(data)


def make_disks(args, work):
    lun0 = pad1_disk.write_table(work / 'lun0.img', pad1_disk.LUN0_BLOCKS, pad1_disk.LUN0)
    boot = pad1_disk.write_table(work / 'boot.img', pad1_disk.BOOT_BLOCKS, pad1_disk.BOOT)
    copy_data(args.esp, lun0, pad1_disk.ESP['first_lba'])
    copy_data(args.boot_a, boot, 6)
    for name, a, _ in pad1_disk.LUN0:         # a mark in every partition that is not ours
        if name not in ('esp', 'shared_data'):
            with open(lun0, 'r+b') as f:
                f.seek(a * B)
                f.write(hashlib.sha256(name.encode()).digest() * 128)
    return lun0, boot


def overlay(args, work, url):
    """(initramfs that formats Shared and leaves macOS's request on it, initramfs that starts the updater): the maintenance system's
    own with the rehearsal's files over it: the network, and where QEMU has the disks."""
    build = load(TOP / 'tooling/update/build-maint.py', 'build_maint')
    config = {'unit': 'pad1', 'url': url, 'wifi': {'ssid': 'rehearsal'}}
    pin = next(d for d in tomllib.loads((TOP / 'tooling/update/maint.lock.toml').read_text())['deb'] if d['name'] == 'hfsprogs')
    ready = (PREPARE, {'usr/lib/piano-update/config.json': (0o100644, json.dumps(config).encode()),
                       'bin/mkfs.hfsplus': build.deb_files(build.fetch(pin, args.cache))['usr/sbin/mkfs.hfsplus']})
    paths = []
    for name, (script, files) in (('prepare', ready), ('update', (START, {'usr/lib/piano-update/wifi.py': (0o100644, WIFI.encode())}))):
        files['bin/piano-updater'] = (0o100755, script.encode())
        paths.append(work / f'initrd-{name}')
        paths[-1].write_bytes((args.maint / 'initrd.gz').read_bytes() + gzip.compress(build.newc(files)))
    return paths


def boot(args, work, disks, initrd, kill_after=None, log_to=None):
    """One start of the maintenance system; (seconds, its lines). KILL_AFTER seconds end it as a power cut would."""
    command = ['nice', 'qemu-system-aarch64', '-M', 'virt', '-accel', 'hvf', '-cpu', 'host', '-smp', '2', '-m', '4096', '-nographic',
               '-no-reboot', '-kernel', args.maint / 'Image', '-initrd', initrd, '-nic', 'user,model=virtio-net-pci',
               '-append', (args.maint / 'cmdline.txt').read_text().strip().replace('ttyMSM0,115200n8', 'ttyAMA0')]
    for i, disk in enumerate(disks):
        if log_to and i == 0:
            command += ['-blockdev', f'driver=file,node-name=f0,filename={disk}', '-blockdev', f'driver=file,node-name=l0,filename={log_to}',
                        '-blockdev', f'driver=blklogwrites,node-name=d0,file=f0,log=l0,log-sector-size={B}',
                        '-device', f'virtio-blk-pci,drive=d0,logical_block_size={B},physical_block_size={B}']
            continue
        command += ['-drive', f'file={disk},if=none,id=d{i},format=raw,cache=writeback,discard=ignore',
                    '-device', f'virtio-blk-pci,drive=d{i},logical_block_size={B},physical_block_size={B}']
    start = time.monotonic()
    out = work / 'console.log'
    with open(out, 'wb') as f:
        qemu = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=f, stderr=subprocess.STDOUT)
        try:
            qemu.wait(kill_after or 170)
        except subprocess.TimeoutExpired:
            qemu.kill()
            qemu.wait()
            if not kill_after:
                print(out.read_text(errors='replace')[-3000:])
                raise SystemExit('the maintenance system did not finish') from None
    text = out.read_text(errors='replace')
    return time.monotonic() - start, re.findall(r'UPDATER (.*?)\r?\n', text)


def judge(work, disks, before, after):
    """What the firmware would start from these disks; asserts what must hold after any cut."""
    lun0, bootlun = disks
    common = updater.sys.modules.get('common') or load(TOP / 'tooling/persist/common.py', 'common')
    with open(lun0, 'rb') as f:
        for name, a, _ in pad1_disk.LUN0:
            if name not in ('esp', 'shared_data'):
                f.seek(a * B)
                assert f.read(B) == hashlib.sha256(name.encode()).digest() * 128, f'{name} was written'
        f.seek(pad1_disk.ESP['first_lba'] * B)
        files = common.fat32_read(f.read(pad1_disk.ESP['blocks'] * B))
    files = files['files']
    menu = tomllib.loads(files[package.ESP_CONFIG].decode())
    entries = {e['id']: e for e in menu['entry']}

    def version(entry):
        base = f"EFI/UniXNU/{entry['path'].rpartition('/')[0]}/"
        for name, system in (('old', before['system']), ('new', after['system'])):
            if all(n in {k.removeprefix(base) for k in files if k.startswith(base)}
                   and hashlib.sha256(files[base + n]).hexdigest() == p['sha256'] for n, p in system.items()):
                return name
        raise AssertionError(f"{entry['id']} does not start a whole version")
    for entry in entries.values():
        for key in ('path', 'initrd', 'dtb'):
            assert key not in entry or f"EFI/UniXNU/{entry[key]}" in files, f"{entry['id']}: no {entry[key]}"
    boot_a = updater.package.hashlib.sha256()
    with open(bootlun, 'rb') as f:
        f.seek(6 * B)
        boot_a.update(f.read(after['boot_a']['bytes']))
    rollback = entries.get('macos-rollback')
    return version(entries[menu['boot']['default']]), rollback and version(rollback), boot_a.hexdigest(), files


class Fat:
    """The directory tree of the EFI volume at START of an open image: cheap enough to look at after every write."""
    def __init__(self, f, start):
        self.f, self.start = f, start
        head = self.at(0, 512)
        self.size = int.from_bytes(head[11:13], 'little')
        self.cluster = head[13] * self.size
        fats, blocks = head[16], int.from_bytes(head[36:40], 'little')
        self.fat = int.from_bytes(head[14:16], 'little') * self.size
        self.data = self.fat + fats * blocks * self.size
        self.root = int.from_bytes(head[44:48], 'little')

    def at(self, offset, size):
        self.f.seek(self.start + offset)
        return self.f.read(size)

    def content(self, cluster, table):
        parts = []
        while 2 <= cluster < 0x0ffffff8:
            parts.append(self.at(self.data + (cluster - 2) * self.cluster, self.cluster))
            cluster = table[cluster] & 0x0fffffff
        return b''.join(parts)

    def tree(self):
        """({short path: (first cluster, bytes)}, [directories whose cluster is not theirs yet])."""
        table = array.array('I', self.at(self.fat, self.data - self.fat))
        files, bad, todo = {}, [], [('', self.root)]
        while todo:
            path, cluster = todo.pop()
            data = self.content(cluster, table)
            if path and data[:11] != b'.          ':
                bad.append(path)
                continue
            for at in range(0, len(data), 32):
                e = data[at:at + 32]
                if e[0] == 0:
                    break
                if e[0] == 0xe5 or e[11] & 8 or e[0] == 0x2e:
                    continue
                name = f"{path}/{e[:11].decode('latin-1')}"
                first = int.from_bytes(e[26:28] + e[20:22], 'little')
                if e[11] & 16:
                    todo.append((name, first))
                else:
                    files[name] = first, int.from_bytes(e[28:32], 'little')
        return files, bad


def every_write(args, work, fresh, initrd):
    """Runs the update once with every write of the tablet's own storage logged by QEMU, then does the writes again one by one on the
    disk as it was, and looks at the EFI volume after each: a cut there may leave no directory that is named before it is written."""
    log = work / 'writes.log'
    log.touch()
    disks = [work / 'lun0.img', work / 'boot.img']
    before = work / 'replay.img'
    subprocess.run(['cp', '-c', fresh[0], before], check=True)
    for disk, copy in zip(disks, fresh):
        disk.unlink(missing_ok=True)
        subprocess.run(['cp', '-c', copy, disk], check=True)
    boot(args, work, disks, initrd, log_to=log)
    first, blocks = pad1_disk.ESP['first_lba'], pad1_disk.ESP['blocks']
    writes, seen = 0, {}
    with open(log, 'rb') as f, open(before, 'r+b') as disk:
        _, _, entries, sector = struct.unpack('<QQQI', f.read(28))
        at, fat = sector, Fat(disk, first * B)
        for _ in range(entries):
            f.seek(at)
            block, count, flags, _ = struct.unpack('<QQQQ', f.read(32))
            f.seek(at + sector)
            at += sector + (0 if flags & 4 else count * sector)
            if flags & 4 or not count or not first <= block < first + blocks:
                continue
            data = f.read(count * sector)
            disk.seek(block * sector)
            disk.write(data)
            writes += 1
            if len(data) <= 1 << 16:              # directories and the table; the files' data comes in larger pieces
                for path in fat.tree()[1]:
                    seen.setdefault(path, writes)
    print(f'{writes} writes to the EFI volume, one cut after each: {len(seen)} directories named before they were written')
    for path, n in seen.items():
        print(f'  {path} after write {n}')
    return not seen


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    for name in ('maint', 'store', 'esp', 'boot-a', 'key', 'cache', 'work'):
        p.add_argument(f'--{name}', type=Path, required=True)
    p.add_argument('--cuts', type=int, default=0)
    p.add_argument('--first', type=float, default=0.0, help='the first cut as a share of the timed run')
    p.add_argument('--every-write', action='store_true', help='log the writes and look at the EFI volume after each')
    args = p.parse_args()
    sys.path.insert(0, str(TOP / 'tooling/persist'))
    import common
    serve = load(TOP / 'tooling/pipeline/serve', 'serve')
    server = serve.make_server(args.store, 0, '127.0.0.1')
    server.RequestHandlerClass.log_request = lambda *a: None
    threading.Thread(target=server.serve_forever, daemon=True).start()
    url = f'http://10.0.2.2:{server.server_address[1]}/{server.token}'
    after = package.unseal((args.store / 'pad1/package.json').read_bytes(), args.key)
    old = common.fat32_read(args.esp)['files']
    folder = 'EFI/UniXNU/Payloads/k273/'
    before = {'system': {n.removeprefix(folder): {'sha256': hashlib.sha256(d).hexdigest()} for n, d in old.items() if n.startswith(folder)}}
    args.work.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.work) as tmp:
        tmp = Path(tmp)
        disks = make_disks(args, tmp)
        prepare, initrd = overlay(args, tmp, url)
        assert boot(args, tmp, disks, prepare)[1] == ['prepared']
        fresh = [Path(f'{d}.fresh') for d in disks]
        for disk, copy in zip(disks, fresh):
            subprocess.run(['cp', '-c', disk, copy], check=True)
        took, said = boot(args, tmp, disks, initrd)
        print('\n'.join(said))
        default, rollback, boot_sha, files = judge(tmp, disks, before, after)
        print(f'finished in {took:.0f} s: starts {default}, falls back to {rollback}, boot_a {"new" if boot_sha == after["boot_a"]["sha256"] else "OLD"}')
        assert (default, rollback, boot_sha) == ('new', 'old', after['boot_a']['sha256'])
        if args.every_write and not every_write(args, tmp, fresh, initrd):
            sys.exit('FAIL')
        for i in range(args.cuts):
            at = took * (args.first + (1 - args.first) * (i + 0.5) / args.cuts)
            for disk, copy in zip(disks, fresh):
                disk.unlink()
                subprocess.run(['cp', '-c', copy, disk], check=True)
            _, said = boot(args, tmp, disks, initrd, kill_after=at)
            default, rollback, boot_sha, _ = judge(tmp, disks, before, after)
            _, again = boot(args, tmp, disks, initrd)
            end = judge(tmp, disks, before, after)[:3]
            menu = ' from the menu' if any(line.startswith('menu:') for line in again) else ''
            print(f'cut at {at:.1f} s ({said[-1] if said else "before the updater"}): started {default}; the next run{menu}: {end[0]}, {end[1]}')
            assert end == ('new', 'old', after['boot_a']['sha256']) or default == 'new', again[-3:]
    print('PASS')


if __name__ == '__main__':
    main()
