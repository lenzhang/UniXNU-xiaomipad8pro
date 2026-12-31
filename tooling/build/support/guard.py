# SPDX-License-Identifier: BSD-2-Clause-Patent
"""What a release must not hold: Apple's files, the vendor's firmware, a person's or a tablet's values. prebuilt.py asks for every member of
the archives and for installer.img. Archives inside a member (the programs' package) and the installation environment's initramfs are
looked into. A finding names the member and the rule, never a value."""
import hashlib
import importlib.util
import io
import json
import lzma
import os
from pathlib import Path, PurePosixPath
import re
import struct
import tarfile
import zlib

REPO = Path(__file__).resolve().parents[3]
SETS = REPO / 'firmware/known-sets'
# Parts of a path no member has: Apple's files (.deflate: as they lie in the IPSW) and what is made of them, then the vendor's firmware, then a unit's own data.
NAMES = ('kernelcollection', 'kernelcache', 'boot.bin', 'boot.img', 'disk.img', 'disk.sparse', 'esp.fat', 'apple.trustcache', 'macosx',
         'iphoneos', 'kernel_debug_kit', 'command_line_tools', 'cltools', 'libclang_rt', 'iomobileframebufferabi', 'originalusbxhciabi',
         'novatek_nt', 'mcu_upgrade', 'vpu35_4v', 'amss', 'gngbt', 'gen80000_', 'mipps-keys', 'touch-calibration', 'mac-identity', 'identity.toml')
SUFFIXES = ('.dmg', '.ipsw', '.xip', '.pkg', '.aea', '.fcs.pem', '.mbn', '.mdt', '.fd', '.im4p', '.kc', '.mobileprovision', '.p12', '.deflate')
# File types of the vendor's firmware as the kernel asks for it, below the environment's firmware folder.
FIRMWARE = 'usr/lib/firmware/'
# The debug path in Qualcomm's UEFI drivers, as its own builds have it (modules built from source are below Build/pianoPkg), and in
# Microsoft's UFP program.
VENDOR_UEFI = re.compile(rb'(?:boot_images[/\\]boot|RELEASE_CLANG\d+LINUX[/\\]AARCH64)[/\\]QcomPkg|ufpdevicefw\.pdb')
MACHO, FAT = b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe'
CS_DIRECTORY = 0xfade0c02
# Of scripts/ci/privacy-scan.py's classes, those that also mean something in a program; a text gets all of them.
BINARY_CLASSES = ('home path', 'private key', 'access token')
HOME = re.compile(rb'/(?:home|Users)/([A-Za-z0-9][A-Za-z0-9._-]*)/')
OWN_MAC = '02:50:49:41:4e:'   # the two ends of the USB network, the same for every tablet (tooling/native/desk-ssh.sh)
SMALLEST = 1024   # a shorter vendor file (a segment's header, a JSON) is not told from chance inside another file


def _scan():
    spec = importlib.util.spec_from_file_location('privacy_scan', REPO / 'scripts/ci/privacy-scan.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def segments(data):
    """[(address, size, file offset)] of the sections of the Mach-O DATA, and (offset, count) of its symbols."""
    found, symbols, at = [], (0, 0), 32
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        command, size = struct.unpack_from('<II', data, at)
        if size < 8:
            raise ValueError('a load command without a size')
        if command == 0x19:
            for index in range(struct.unpack_from('<I', data, at + 64)[0]):
                address, length, offset = struct.unpack_from('<QQI', data, at + 72 + 80 * index + 32)
                found.append((address, length, offset))
        elif command == 0x2:
            symbols = struct.unpack_from('<II', data, at + 8)
        at += size
    return found, symbols


def code_directories(data):
    """(identifier, platform) of each code directory in the signature of the Mach-O DATA."""
    at = 32
    for _ in range(struct.unpack_from('<I', data, 16)[0]):
        command, size = struct.unpack_from('<II', data, at)
        if size < 8:
            return
        if command == 0x1d:   # LC_CODE_SIGNATURE
            start, length = struct.unpack_from('<II', data, at + 8)
            blob = data[start:start + length]
            if len(blob) < 12:
                return
            for index in range(min(struct.unpack_from('>I', blob, 8)[0], 64)):
                offset, = struct.unpack_from('>I', blob, 12 + 8 * index + 4)
                if offset + 44 <= len(blob) and struct.unpack_from('>I', blob, offset)[0] == CS_DIRECTORY:
                    name, = struct.unpack_from('>I', blob, offset + 20)
                    yield blob[offset + name:].split(b'\0', 1)[0].decode('ascii', 'replace'), blob[offset + 38]
        at += size


def slices(data):
    """The 64-bit programs in DATA, a Mach-O or a universal file of them."""
    if data[:4] == MACHO:
        yield data
    elif data[:4] == FAT:
        count, = struct.unpack_from('>I', data, 4)
        for index in range(count if count < 20 else 0):   # a Java class has the same first bytes
            offset, size = struct.unpack_from('>II', data, 8 + 20 * index + 8)
            if data[offset:offset + 4] == MACHO:
                yield data[offset:offset + size]


def cpio(data):
    """(name, mode, bytes) of a newc archive."""
    at = 0
    while data[at:at + 6] == b'070701':
        fields = [int(data[at + 6 + 8 * i:at + 14 + 8 * i], 16) for i in range(13)]
        name = data[at + 110:at + 110 + fields[11] - 1].decode()
        start = at + 110 + fields[11] + 3 & ~3
        if name == 'TRAILER!!!':
            return
        yield name, fields[1], data[start:start + fields[6]]
        at = start + fields[6] + 3 & ~3


HOME_OK = _scan().HOME_OK
SOURCES = 'opt/piano/src/'   # this repository in installer.img


class Guard:
    def __init__(self):
        rows = [row for path in sorted(SETS.glob('*.json')) for row in json.loads(path.read_text())['files']]
        self.vendor = {}   # {size: {sha256: name}}
        for row in rows:
            if row['sha256'] != hashlib.sha256(bytes(row['bytes'])).hexdigest():   # two segments of the DSP's are all zero
                self.vendor.setdefault(row['bytes'], {})[row['sha256']] = row['name']
        self.names = {row['name'].lower() for row in rows} - {'regdb.bin'}
        self.embedded_probes = []
        touch_dir = os.environ.get('PIANO_TOUCH_FW_DIR')
        touch_root = Path(touch_dir) if touch_dir else REPO.parent / 'xiaomipad-8pro-mainline/firmware/novatek/piano'
        if touch_root.is_dir():
            for name in ('novatek_nt36532_piano_fw_boe.bin', 'novatek_nt36532_piano_fw_csot.bin'):
                path = touch_root / name
                if path.is_file():
                    blob = path.read_bytes()
                    probes = 0
                    for at in range(0, len(blob) - 256, 4096):
                        chunk = blob[at:at + 256]
                        if len(set(chunk)) > 64:
                            self.embedded_probes.append((name, chunk))
                            probes += 1
                            if probes >= 4:
                                break
        self.scan = _scan()

    def member(self, name, data, inside=()):
        """The rules member NAME with the bytes DATA breaks. INSIDE: the archives around it."""
        shown = ' in '.join([repr(name), *reversed(inside)])
        found = [f'{shown}: {rule}' for rule in self.rules(name, data)]
        if name.endswith('.tar') and len(inside) < 2:
            with tarfile.open(fileobj=io.BytesIO(data)) as tar:
                for member in tar:
                    if member.isfile():
                        found += self.member(member.name, tar.extractfile(member).read(), (*inside, PurePosixPath(name).name))
        return found

    def rules(self, name, data):
        lower, base = name.lower(), PurePosixPath(name).name.lower()
        if token := next((token for token in NAMES if token in lower), None):
            yield f'forbidden name ({token})'
        if suffix := next((suffix for suffix in SUFFIXES if lower.endswith(suffix)), None):
            yield f'forbidden type ({suffix})'
        if base in self.names or data and hashlib.sha256(data).hexdigest() in self.vendor.get(len(data), ()):
            yield 'a vendor firmware file'
        if VENDOR_UEFI.search(data):
            yield 'holds UEFI drivers of the vendor or Microsoft'
        for fw_name, probe in self.embedded_probes:
            if probe in data:
                yield f'holds embedded vendor firmware ({fw_name})'
                break
        yield from self.personal(name, data)
        for program in slices(data):
            try:
                if any(platform for _, platform in code_directories(program)):
                    yield 'a program of Apple\'s (platform binary)'
                if program[12:16] == b'\1\0\0\0' and (image := self.embedded(program)):   # MH_OBJECT
                    yield f'holds a vendor image ({image})'
            except struct.error:
                yield 'a damaged Mach-O'

    def personal(self, name, data):
        """Values of a person, a computer or a tablet. Texts get every class of the repository's scan."""
        if any(match[1].decode() not in HOME_OK for match in HOME.finditer(data)):
            yield 'a build computer\'s home path'
        try:
            text = data.decode() if len(data) < 8 << 20 and b'\0' not in data else None
        except UnicodeDecodeError:
            text = None
        lines = text.splitlines() if text is not None else ()
        for kind, pattern, real in self.scan.CLASSES:
            title = kind.rstrip('*')
            if kind.startswith(self.scan.PRIVATE_PREFIX):
                # The maintainer's own values: everywhere, as bytes. A short one would be found by chance in a program.
                body = data.decode('latin-1') if text is None and len(pattern.pattern) >= 8 else text or ''
                if any(real(match, match[0], name) for match in pattern.finditer(body)):
                    yield title
            elif text is None:
                if kind in BINARY_CLASSES[1:] and pattern.search(data.decode('latin-1')):
                    yield title
            elif kind != 'home path' and any(self.scan.MARK not in line and not match[0].startswith(OWN_MAC) and
                                             (not real or real(match, line, name))
                                             for line in lines for match in pattern.finditer(line)):
                yield title

    def embedded(self, data):
        """The name of a known vendor file that starts at a symbol of the object DATA, or None."""
        sections, (offset, count) = segments(data)
        starts = set()
        for index in range(count):
            _, kind, section, _, value = struct.unpack_from('<IBBHQ', data, offset + 16 * index)
            if kind & 0x0e == 0x0e and 0 < section <= len(sections):
                address, size, place = sections[section - 1]
                if place and address <= value < address + size:
                    starts.add((place + value - address, address + size - value))
        for start, room in starts:
            for size, known in self.vendor.items():
                if SMALLEST <= size <= room and (digest := hashlib.sha256(data[start:start + size]).hexdigest()) in known:
                    return known[digest]
        return None

    def installer(self, image, sums):
        """installer.img: an environment without vendor firmware or keys, made for the archives SUMS lists, with matching
        /etc/piano-installer.json version, URL, kernel/DTB digests and cmdline piano.initrd_sha256."""
        data = Path(image).read_bytes()
        try:
            magic, kernel, _, ramdisk = struct.unpack_from('<8s3I', data)
            if magic != b'ANDROID!' or len(data) < 4096 or struct.unpack_from('<2I', data, 36) != (4096, 2):
                raise ValueError('no boot image of version 2')
            dtb_size, = struct.unpack_from('<I', data, 1648)
            kernel_gz = data[4096:4096 + kernel]
            start = 4096 + (kernel + 4095 & ~4095)
            ramdisk_bytes = data[start:start + ramdisk]
            dtb_start = start + (ramdisk + 4095 & ~4095)
            dtb_bytes = data[dtb_start:dtb_start + dtb_size]
            cmdline = data[64:576].split(b'\0', 1)[0].decode('ascii', 'replace')
            kernel_plain = zlib.decompress(kernel_gz, wbits=31)
            if not kernel_plain or not ramdisk_bytes or not dtb_bytes:
                raise ValueError('empty kernel, initramfs or DTB segment')
            files = {name: body for name, mode, body in cpio(lzma.decompress(ramdisk_bytes))
                     if mode & 0o170000 == 0o100000}
        except (ValueError, lzma.LZMAError, zlib.error, struct.error) as error:
            return [f'not an installation environment: {error}']
        found = []
        listed = files.get('opt/piano/prebuilt.sha256', b'').decode().splitlines()
        want = [line for line in Path(sums).read_text().splitlines() if not line.endswith('  ' + Path(image).name)]
        if listed != want:
            found.append('made for other archives than these')
        manifest_path = Path(sums).with_name('prebuilt-manifest.json')
        expected_version = (REPO / 'VERSION').read_text().strip()
        if manifest_path.is_file():
            try:
                expected_version = json.loads(manifest_path.read_text()).get('version') or expected_version
            except (OSError, ValueError):
                pass
        meta_raw = files.get('etc/piano-installer.json')
        if not meta_raw:
            found.append("'etc/piano-installer.json': missing from initramfs")
        else:
            try:
                meta = json.loads(meta_raw.decode('utf-8'))
            except (UnicodeDecodeError, ValueError) as error:
                found.append(f"'etc/piano-installer.json': invalid JSON ({error})")
                meta = {}
            if meta:
                if meta.get('version') != expected_version:
                    found.append(f"'etc/piano-installer.json': version drift ({meta.get('version')!r} != {expected_version!r})")
                if f'/v{expected_version}/installer.img' not in str(meta.get('url', '')):
                    found.append(f"'etc/piano-installer.json': url does not name /v{expected_version}/installer.img")
                if meta.get('kernel_sha256') != hashlib.sha256(kernel_plain).hexdigest():
                    found.append("'etc/piano-installer.json': kernel_sha256 differs from unpacked Image")
                if meta.get('dtb_sha256') != hashlib.sha256(dtb_bytes).hexdigest():
                    found.append("'etc/piano-installer.json': dtb_sha256 differs from unpacked piano.dtb")
        cmd_kv = dict(word.split('=', 1) for word in cmdline.split() if '=' in word)
        if cmd_kv.get('piano.initrd_sha256') != hashlib.sha256(ramdisk_bytes).hexdigest():
            found.append('cmdline piano.initrd_sha256 differs from initramfs.img')
        if rel_raw := files.get('opt/piano/release.json'):
            try:
                rel_meta = json.loads(rel_raw.decode('utf-8'))
            except (UnicodeDecodeError, ValueError):
                found.append("'opt/piano/release.json': invalid JSON")
            else:
                if rel_meta.get('version') != expected_version:
                    found.append(f"'opt/piano/release.json': version drift ({rel_meta.get('version')!r} != {expected_version!r})")
        for name, data in files.items():
            if name.startswith(FIRMWARE):
                found.append(f'{name!r}: firmware, which the environment takes from the tablet\'s own Android')
            if hashlib.sha256(data).hexdigest() in self.vendor.get(len(data), ()):
                found.append(f'{name!r}: a vendor firmware file')
            if name.startswith('opt/piano/') or name.startswith('etc/') and not name.startswith('etc/ssl/') or name == 'init':
                found += [f'{name!r}: {rule}' for rule in self.repository(name.removeprefix(SOURCES), data) or ()] if name.startswith(SOURCES) \
                    else [f'{name!r}: {rule}' for rule in self.personal(name, data)]
        return found

    def repository(self, path, data):
        """The same of this repository's own file PATH, which is public as it is: what the scan of the whole repository says of it."""
        hits, allow = [], self.scan.load_allow()
        try:
            for number, line in enumerate(data.decode().splitlines(), 1):
                self.scan.scan_line(path, number, line, allow, hits)
        except UnicodeDecodeError:
            return list(self.personal(path, data))
        return sorted({kind for _, _, kind, *_ in hits})
