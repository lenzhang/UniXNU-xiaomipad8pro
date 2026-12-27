#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The maintenance system with the updater in it: the stock maintenance initramfs (USB agent, partition tools), the Linux port's
newest kernel, its Wi-Fi modules and firmware, Python, wpa_supplicant, openssl, fsck.hfsplus, the updater and the owner's public key.

  build-maint.py --base DIR|initrd.gz --key PUBLIC.pem --cache DIR OUT

OUT gets Image, initrd.gz, piano.dtb and cmdline.txt: the folder tooling/k273/build-k273-esp.py --maint-from and tooling/pipeline/publish
--maint take. --cache keeps the packages of maint.lock.toml; a missing one is fetched. The same inputs give the same bytes."""
import argparse
import gzip
import hashlib
import io
import re
import struct
import subprocess
import tarfile
import tomllib
import urllib.request
from pathlib import Path

HERE = Path(__file__).resolve().parent
LIBS = 'usr/lib/aarch64-linux-gnu'
PROGRAMS = {'usr/bin/python3.12': 'bin/python3', 'usr/sbin/wpa_supplicant': 'bin/wpa_supplicant', 'usr/bin/openssl': 'bin/openssl',
            'usr/sbin/fsck.hfsplus': 'bin/fsck.hfsplus'}
APPLETS = ('udhcpc', 'insmod', 'umount', 'ip', 'reboot', 'mount')
# Loaded by piano-updater, dependencies first: the PCIe PHY and power control of the Wi-Fi chip, its driver, macOS's and big USB
# sticks' file systems. The two of the reboot reason are the base system's (piano-maint loads them by path).
MODULES = ('phy-qcom-qmp-pcie', 'pci-pwrctrl-pwrseq', 'qrtr-mhi', 'ccm', 'gcm', 'ath12k_wifi7', 'hfsplus', 'exfat')
BASE_MODULES = ('nvmem_qcom-spmi-sdam', 'nvmem-reboot-mode')
STDLIB_DROP = ('test/', 'idlelib/', 'tkinter/', 'turtledemo/', 'ensurepip/', 'lib2to3/', 'pydoc_data/', 'unittest/', 'venv/',
               'distutils/', 'config-3.12', 'sqlite3/', 'lib-dynload/_sqlite3', 'curses/', 'lib-dynload/_curses', 'lib-dynload/readline',
               'lib-dynload/_dbm', 'lib-dynload/_crypt')
CMDLINE = ('rdinit=/init console=ttyMSM0,115200n8 log_buf_len=2M panic=15 msm.separate_gpu_kms=0 '
           'piano.diag=maintenance piano.maint_idle=600')
READY = "\necho 'PIANO_CONSOLE_READY'\n"        # init's last step: the USB agent is up


def fetch(pin, cache):
    path = cache / pin['url'].rpartition('/')[2]
    if not path.is_file():
        with urllib.request.urlopen(pin['url'], timeout=60) as reply:
            path.write_bytes(reply.read())
    data = path.read_bytes()
    if hashlib.sha256(data).hexdigest() != pin['sha256']:
        raise SystemExit(f'{path}: not the pinned package')
    return data


def deb_files(data):
    """{path: (mode, bytes)} of a Debian package, links as text."""
    at = 8
    while at < len(data):
        name, size = data[at:at + 16].decode().strip().rstrip('/'), int(data[at + 48:at + 58])
        body = data[at + 60:at + 60 + size]
        at += 60 + size + (size & 1)
        if name.startswith('data.tar'):
            if name.endswith('.zst'):
                body = subprocess.run(['zstd', '-dcq'], input=body, stdout=subprocess.PIPE, check=True).stdout
            files = {}
            with tarfile.open(fileobj=io.BytesIO(body)) as tar:
                for m in tar:
                    path = re.sub(r'^(lib|bin|sbin)/', r'usr/\1/', m.name.removeprefix('./'))
                    if m.isfile():
                        files[path] = (0o100000 | m.mode, tar.extractfile(m).read())
                    elif m.issym():
                        files[path] = (0o120777, m.linkname.encode())
            return files
    raise SystemExit('not a Debian package')


def read_newc(data):
    files, at = {}, 0
    while True:
        field = [int(data[at + 6 + 8 * i:at + 14 + 8 * i], 16) for i in range(13)]
        name = data[at + 110:at + 110 + field[11] - 1].decode()
        at = (at + 110 + field[11] + 3) & ~3
        if name == 'TRAILER!!!':
            return files
        files[name.removeprefix('./')] = (field[1], data[at:at + field[6]], field[9], field[10])
        at = (at + field[6] + 3) & ~3


def newc(files):
    out = bytearray()

    def record(name, mode, data, major, minor, ino):
        name = name.encode() + b'\0'
        head = b'070701' + b''.join(b'%08x' % n for n in (ino, mode, 0, 0, 1, 0, len(data), 0, 0, major, minor, len(name), 0))
        out.extend(head + name + bytes(-(len(head) + len(name)) % 4) + data + bytes(-len(data) % 4))
    for ino, (name, (mode, data, *device)) in enumerate(sorted(files.items()), 1):
        record(name, mode, data, *(device or (0, 0)), ino)
    record('TRAILER!!!', 0, b'', 0, 0, 0)
    return bytes(out)


def needed(elf):
    """The DT_NEEDED names of a 64-bit little-endian ELF."""
    if elf[:4] != b'\x7fELF':
        return []
    phoff, phsize, phnum = struct.unpack_from('<Q', elf, 32)[0], *struct.unpack_from('<HH', elf, 54)
    segments = [struct.unpack_from('<IIQQQQQQ', elf, phoff + i * phsize) for i in range(phnum)]
    tags = [struct.unpack_from('<qQ', elf, s[2] + i) for s in segments if s[0] == 2 for i in range(0, s[5], 16)]
    strings = next((v for t, v in tags if t == 5), 0)
    base = next((strings - s[3] + s[2] for s in segments if s[0] == 1 and s[3] <= strings < s[3] + s[5]), 0)
    return [elf[base + v:elf.index(b'\0', base + v)].decode() for t, v in tags if t == 1]


def module_order(modules, roots):
    """Paths of ROOTS and what they need (modinfo's depends=), dependencies first."""
    by_name = {Path(p).stem.replace('-', '_'): p for p in modules}
    order = []

    def add(name):
        path = by_name[name.replace('-', '_')]
        if path not in order:
            depends = re.search(rb'\0depends=([^\0]*)\0', modules[path][1])[1].decode()
            for other in filter(None, depends.split(',')):
                add(other)
            order.append(path)
    for root in roots:
        add(root)
    return order


def build(base, lock, cache, key, out):
    files = {n: f for n, f in read_newc(gzip.decompress(base)).items() if not n.startswith('usr/lib/modules/')}
    kernel, firmware = (deb_files(fetch(pin, cache)) for pin in lock['kernel'])
    debs = {}
    for pin in lock['deb']:
        debs |= deb_files(fetch(pin, cache))

    image, = (f[1] for n, f in kernel.items() if n.startswith('boot/vmlinuz-'))
    dtb, = (f[1] for n, f in kernel.items() if n.endswith('/piano-boot.dtb'))
    modules = {n: f for n, f in kernel.items() if n.endswith('.ko')}
    order = module_order(modules, MODULES)
    files |= {n: modules[n] for n in order + module_order(modules, BASE_MODULES)}
    files |= {n: f for n, f in firmware.items() if n.startswith('usr/lib/firmware/ath12k/WCN7860/')}

    # programs and exactly the libraries they and Python's extension modules load; the base system's own libraries stay
    python = {n: f for n, f in debs.items() if n.startswith('usr/lib/python3.12/')
              and not n.removeprefix('usr/lib/python3.12/').startswith(STDLIB_DROP)}
    files |= python | {target: debs[source] for source, target in PROGRAMS.items()}
    todo = [f[1] for f in python.values()] + [debs[p][1] for p in PROGRAMS]
    while todo:
        for name in needed(todo.pop()):
            path = f'{LIBS}/{name}'
            if path in files or name.startswith('ld-linux'):
                continue
            while debs[path][0] == 0o120777:
                files[path] = debs[path]
                path = f'{LIBS}/{Path(debs[path][1].decode()).name}'
            files[path] = debs[path]
            todo.append(debs[path][1])

    for name in APPLETS:
        files.setdefault(f'bin/{name}', (0o120777, b'busybox'))
    init = files['init'][1].decode()
    if init.count(READY) != 1:
        raise SystemExit('the base system\'s init is not the known one')
    files['init'] = (0o100755, init.replace(READY, '\n[ "$mode" != maintenance ] || /bin/piano-updater &\n' + READY[1:]).encode())
    files['bin/piano-updater'] = (0o100755, (HERE / 'piano-updater').read_bytes())
    files['etc/udhcpc.script'] = (0o100755, (HERE / 'udhcpc.script').read_bytes())
    files['etc/piano-update-modules'] = (0o100644, ''.join(f'/{p}\n' for p in order).encode())
    for name in ('updater.py', 'package.py', 'wifi.py'):
        files[f'usr/lib/piano-update/{name}'] = (0o100644, (HERE / name).read_bytes())
    files['usr/lib/piano-update/update-key.pub'] = (0o100644, key)
    for name in list(files):
        for parent in Path(name).parents:
            files.setdefault(str(parent), (0o040755, b''))
    files.pop('.', None)

    out.mkdir(parents=True, exist_ok=True)
    (out / 'Image').write_bytes(image)
    (out / 'piano.dtb').write_bytes(dtb)
    (out / 'initrd.gz').write_bytes(gzip.compress(newc(files), 9, mtime=0))
    (out / 'cmdline.txt').write_text(CMDLINE + '\n')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--base', type=Path, required=True, help='the stock maintenance system: its folder or its initrd.gz')
    p.add_argument('--key', type=Path, required=True, help='the public half of the publishing key')
    p.add_argument('--cache', type=Path, required=True)
    p.add_argument('out', type=Path)
    args = p.parse_args()
    if b'PRIVATE' in args.key.read_bytes():
        raise SystemExit(f'{args.key} is a private key: give its public half')
    args.cache.mkdir(parents=True, exist_ok=True)
    base = args.base / 'initrd.gz' if args.base.is_dir() else args.base
    build(base.read_bytes(), tomllib.loads((HERE / 'maint.lock.toml').read_text()), args.cache, args.key.read_bytes(), args.out)
    for path in sorted(args.out.iterdir()):
        print(f'{hashlib.sha256(path.read_bytes()).hexdigest()}  {path.stat().st_size:>10}  {path}')


if __name__ == '__main__':
    main()
