#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Provision and qualify Path B on an installed, dispatcher-owned tablet."""
import argparse
import base64
import contextlib
import datetime
import hashlib
import http.server
import json
import os
from pathlib import Path
import plistlib
import re
import shlex
import shutil
import stat
import struct
import subprocess
import sys
import threading
import time
import uuid
import zlib

import common
import layout_pad2
import nvram_path_b
import unit_profile

ROOT = common.DEVICE
HERE = Path(__file__).resolve().parent
BOOT_ARGS = common.by_path('boot_args', ROOT / 'tooling/adt/boot_args.py')
FD_TOOLS = common.by_path('check_fd_patch', ROOT / 'tooling/switch/check-fd-patch.py')
B = 4096
GUARD = 73728
REGION = 8
# Each of the two 16 KiB slots opens with the format header that pn_prepare
# writes and pn_committed requires (PianoNvram.h).
SLOT = 16384
SLOT_MAGIC = b'PNVRSLT1'
KEY = 'piano-nvram-qual'
RECEIPT = 'PianoNvramQualification'
BOOT_RECEIPT = 'PianoNvramBootQualification'
APFS = uuid.UUID('7c3457ef-0000-11aa-aa11-00306543ecac').bytes_le
ESP_TYPE = uuid.UUID(common.ESP_TYPE).bytes_le
ESP_ROOT = 'EFI/UniXNU/'
SESSION = '/usr/sbin/sysctl -n kern.bootsessionuuid'
CHOSEN = '/usr/sbin/ioreg -a -r -p IODeviceTree -n chosen -d 1 -w 0'
OPTIONS = '/usr/sbin/ioreg -p IODeviceTree -n options -r -d 1 -w 0'
CONTROLLER = '/usr/sbin/ioreg -a -r -c PianoNvramController -d 1 -w 0'
NVRAM = '/usr/sbin/nvram'


class Stop(Exception):
    pass


def need(condition, message):
    if not condition:
        raise Stop(message)


def digest(data):
    return hashlib.sha256(data).hexdigest()


def regular(path):
    need(path and path.exists() and stat.S_ISREG(path.stat().st_mode), f'regular file required ({path})')
    return path


def now():
    return datetime.datetime.now(datetime.timezone.utc)


def save_json(path, data):
    with path.with_suffix('.tmp').open('w') as stream:
        json.dump(data, stream, indent=2)
        stream.write('\n')
        stream.flush()
        os.fsync(stream.fileno())
    path.with_suffix('.tmp').replace(path)


class Evidence:
    def __init__(self, path):
        self.path = path
        path.mkdir(mode=0o700)
        self.log = path / 'evidence.jsonl'
        self.mutation = None

    def record(self, event, **fields):
        with self.log.open('a') as stream:
            stream.write(json.dumps({'utc': now().isoformat(), 'event': event, **fields}) + '\n')
            stream.flush()
            os.fsync(stream.fileno())
        print(event, flush=True)

    def begin_mutation(self):
        if self.mutation:
            self.mutation.write_text(str(self.path.resolve()) + '\n')


@contextlib.contextmanager
def unit_lock(unit, parent=Path('/tmp')):
    # Matches the install chains' mkdir lock. Never borrow an existing lock.
    path = parent / f'{unit}.lock'
    try:
        path.mkdir(mode=0o700)
    except FileExistsError:
        raise Stop(f'{path} is held; run qualification after the existing owner releases it') from None
    owner = path / 'owner'
    keep = False
    try:
        owner.write_text(f'Path B qualification PID {os.getpid()} since {now().isoformat()}\n')
        yield owner
    except BaseException:
        keep = (path / 'in-progress').exists()
        raise
    finally:
        if not keep:
            (path / 'in-progress').unlink(missing_ok=True)
            owner.unlink(missing_ok=True)
            path.rmdir()


def check_profile(path, record):
    """Compare the release record with the installer's verified per-unit layout."""
    layout = unit_profile.profile_of(regular(path))
    store, esp = record['store'], record['partition']
    owners = [e for e in layout.table['entries'] if e['name'] == store['partition']]
    need(len(owners) == 1 and store['partition'] in ('macos_data', 'linux_data'),
         'unit profile does not identify the recorded Data partition')
    owner = owners[0]
    pages = layout_pad2.seed_pages(layout.table)
    blocks = common.store_blocks(pages)
    need((esp['first_lba'], esp['blocks']) == (layout.esp_first, layout.esp_blocks) and
         (store['partition_first_lba'], store['partition_last_lba']) == (owner['first'], owner['last']) and
         record['seed']['pages'] == pages and store['blocks'] == blocks and
         store['first_lba'] == layout.data_store_lba and store['last_lba'] == layout.data_store_lba + blocks - 1 and
         store['reserve_blocks'] == owner['last'] - store['last_lba'] >= GUARD + REGION,
         'unit profile differs from the ESP record or has insufficient Data reserve')
    return layout


def geometry(read, total, record, disk_guid=None, profile=None):
    """Capture exactly the metadata and aperture needed by the production disk codec."""
    blocks = {}

    def capture(at, count=1):
        need(0 <= at < total and 0 < count <= total - at, 'disk read exceeds LUN 0')
        data = read(at, count)
        need(len(data) == count * B, f'short disk read at LBA {at}')
        blocks[at, count] = data
        return data

    need(6 < total <= 1 << 32, 'LUN 0 must have 4 KiB geometry addressable by Path B')
    if profile:
        need(total == profile.lun0_blocks, 'LUN 0 size differs from the unit profile')
    main, backup = capture(1), capture(total - 1)
    ident = uuid.UUID(bytes_le=main[56:72])
    need(not disk_guid or ident == disk_guid, 'LUN 0 GPT GUID differs from the expected unit')
    tables = []
    for here, other, header in ((1, total - 1, main), (total - 1, 1, backup)):
        length, crc = struct.unpack_from('<II', header, 12)
        current, alternate, first, last = struct.unpack_from('<QQQQ', header, 24)
        # Never follow an unchecked array pointer into a partition. The C
        # codec repeats these checks against the sparse capture before use.
        need(92 <= length <= B and crc == zlib.crc32(header[:16] + bytes(4) + header[20:length]) and
             (current, alternate) == (here, other) and header[56:72] == ident.bytes_le and
             2 <= first <= last < total - 1, 'GPT header integrity or geometry mismatch')
        at, count, stride = struct.unpack_from('<QII', header, 72)
        need(header[:8] == b'EFI PART' and 0 < count <= 512 and
             128 <= stride <= B and not stride & (stride - 1), 'unreadable GPT entry geometry')
        span = (count * stride + B - 1) // B
        need((2 <= at and at + span <= first) if here == 1 else (last < at and at + span <= here),
             'GPT array overlaps usable space')
        table = capture(at, span)[:count * stride]
        need(zlib.crc32(table) == struct.unpack_from('<I', header, 88)[0], 'GPT array CRC mismatch')
        bounds = first, last, count, stride
        if here == 1:
            primary_bounds = bounds
        else:
            need(bounds == primary_bounds, 'GPT copies disagree on usable space or entry geometry')
        tables.append(table)
    need(tables[0] == tables[1], 'the primary and backup GPT entries differ')
    entries = []
    for i, at in enumerate(range(0, len(tables[0]), stride), start=1):
        row = tables[0][at:at + stride]
        if any(row[:16]):
            need(any(row[16:32]), 'occupied GPT entry has no partition GUID')
            first, last = struct.unpack_from('<QQ', row, 32)
            need(primary_bounds[0] <= first <= last <= primary_bounds[1], 'GPT entry outside usable space')
            label = row[56:128].decode('utf-16-le', errors='replace').split('\0', 1)[0]
            entries.append((i, row[:16], label, first, last + 1))

    store = record['store']
    seed = record['seed']
    esp = record['partition']
    targets = []
    for label, first, end in (
        (store['partition'], store['partition_first_lba'], store['partition_last_lba'] + 1),
        ('esp', esp['first_lba'], esp['first_lba'] + esp['blocks']),
    ):
        matches = [entry for entry in entries if entry[2] == label]
        need(len(matches) == 1 and matches[0][3:] == (first, end) and 1 < first < end < total,
             f'{label} GPT entry differs from the per-unit record')
        target = matches[0]
        need(target[0] >= 34 and all(e[0] == target[0] or e[4] <= first or end <= e[3] for e in entries),
             f'{label} intersects another GPT extent or the stock partition slots')
        targets.append(target)
    data, esp_entry = targets
    if profile:
        owners = {e['name']: e['number'] for e in profile.table['entries']}
        need((data[0], esp_entry[0]) == (owners[data[2]], profile.esp_number),
             'GPT partition numbers differ from the unit profile')
    need(data[2] in ('macos_data', 'linux_data') and data[1] != APFS and esp_entry[1] == ESP_TYPE,
         'expected owner Data and EFI system partition GPT types')

    start = store['first_lba']
    pages = seed['pages']
    nblocks = common.store_blocks(pages)
    tail = data[4] - GUARD - REGION
    need(data[3] <= start < start + nblocks <= tail and
         store['blocks'] == nblocks and store['last_lba'] + 1 == start + nblocks and
         store['reserve_blocks'] == data[4] - start - nblocks,
         'Data overlay or 32 KiB tail geometry differs from the record')
    head = capture(start)
    state = common.store_header(head)
    need(common.store_usable(state, seed) and state.get('bound_lba') == start,
         'Data header is foreign, damaged or unbound')
    # The installed pool has page zero on disk. The logical APFS address space
    # is bounded by the SHNGDATA page count, including all checkpoint blocks.
    bitmap = capture(start + 1)
    need(bitmap[0] & 1, 'installed Data APFS superblock page is absent from the overlay')
    superblock = capture(start + nblocks - pages)
    apfs_size = container_size(superblock)
    need(0 < apfs_size <= pages * B, 'Data APFS container exceeds the overlay')
    # Also detect a raw container at the owner partition base, outside the
    # SHNGDATA mapping. Do not initialize a tail within that container.
    if data[3] != start:
        raw_size = container_size(capture(data[3]))
        need(not raw_size or data[3] * B + raw_size <= start * B,
             'raw APFS container at the owner partition base overlaps the Data window or tail')
    capture(tail, REGION)
    return {'blocks': total, 'disk_guid': str(ident), 'data_number': data[0],
            'esp_number': esp_entry[0], 'tail': tail, 'apfs_bytes': apfs_size,
            'generation': state['generation'], 'bound_seed': state['identity'],
            'captures': blocks}


def container_size(block):
    if block[32:36] != b'NXSB':
        return 0
    block_size, count = struct.unpack_from('<IQ', block, 36)
    need(B <= block_size <= 65536 and not block_size & (block_size - 1) and count > 0,
         'malformed APFS container geometry')
    return block_size * count


def build_slots(layout, record, out, init_unformatted=False):
    """Use the production C codec against the regular metadata capture.

    A non-zero aperture takes the `capture` verb unless init_unformatted is
    set and neither slot opens with the Path B format header. The initial pair
    is then prepared over a zeroed copy of the eight blocks; the media bytes
    themselves stay saved as nvram-before.bin for the caller.
    """
    tool = out / 'path-b-image'
    subprocess.run(['cc', '-std=c11', '-O2', '-I', str(ROOT / 'package/include'),
                    str(HERE / 'nvram-path-b-image.c'), '-o', str(tool)], check=True)
    image = out / 'lun0-metadata.sparse'
    with image.open('xb') as stream:
        stream.truncate(layout['blocks'] * B)
        for (at, _), data in layout['captures'].items():
            stream.seek(at * B)
            stream.write(data)
    bindings = out / 'nvram-binding.bin'
    region = out / 'nvram-region.bin'
    old = layout['captures'][layout['tail'], REGION]
    (out / 'nvram-before.bin').write_bytes(old)
    verb = 'capture' if any(old) else 'prepare'
    if verb == 'capture' and init_unformatted:
        # A slot header belongs to a Path B region of some binding, valid,
        # foreign or damaged. It is never replaced, whatever follows it.
        need(not (old.startswith(SLOT_MAGIC) or old[SLOT:].startswith(SLOT_MAGIC)),
             '--init-unformatted-tail refused: a 16 KiB tail slot begins with the Path B format header')
        # Only this temporary host copy is zeroed, so the codec prepares the
        # initial pair. The live tail is compared with nvram-before.bin later.
        with image.open('r+b') as stream:
            stream.seek(layout['tail'] * B)
            stream.write(bytes(REGION * B))
        verb = 'init_unformatted'
    cmd = [str(tool), 'capture' if verb == 'capture' else 'prepare', str(image), str(layout['data_number']),
           str(record['store']['first_lba']), str(bindings), str(region)]
    result = subprocess.run(cmd, text=True, capture_output=True)
    need(result.returncode == 0, result.stderr.strip() or 'production slot validation failed')
    need(result.stdout.strip().endswith(f'LBA {layout["tail"]}, {REGION} blocks'),
         'the production and qualification apertures differ')
    return bindings, region, verb


def read_esp(esp, record):
    expected = record['sha256']
    fat = common.fat32_read(regular(esp), expected_sha=expected)
    part = record['partition']
    need(not fat['problems'] and (fat['sector_bytes'], fat['hidden_sectors'], fat['total_sectors']) ==
         (B, part['first_lba'], part['blocks']) and esp.stat().st_size == part['blocks'] * B,
         'ESP size, FAT integrity or geometry differs from the per-unit record')
    return fat['files']


def esp_payload(files, record):
    menu = common.toml_loads(files[ESP_ROOT + 'unixnu.toml'].decode())
    default = menu['boot']['default']
    need(default == record['default'], 'actual ESP default differs from the record')
    choices = [item for item in menu['entry'] if item['id'] == default]
    need(len(choices) == 1 and choices[0]['type'] == 'xnu', 'expected one installed XNU default')
    entry = choices[0]
    kc = ESP_ROOT + entry['path']
    adt = kc + '.adt'
    if not entry['initrd'].startswith('\\'):
        initrd = ESP_ROOT + entry['initrd']
    else:
        initrd = entry['initrd'].lstrip('\\')
    seed = common.seed_info(files[initrd.replace('\\', '/')])
    need(all(seed[k] == record['seed'][k] for k in ('identity_sha256', 'pages', 'store_blocks')),
         'actual ESP seed differs from the installed Data record')
    return entry, kc, adt, seed


def compatible_esp(files, record, firmware):
    entry, kc, adt, seed = esp_payload(files, record)
    data = files[kc]
    qualified = nvram_path_b.KC_MARKER in data and all(
        key.encode() + b'\0' in data for key in (KEY, RECEIPT, BOOT_RECEIPT))
    volume = FD_TOOLS.piano_firmware_volume(regular(firmware).read_bytes())
    restore = (nvram_path_b.PROP.encode() + b'\0' in volume and KEY.encode() + b'\0' in volume)
    need(qualified and restore, f'qualification support missing (KC marker and receipt={qualified}, DarwinBoot restore and marker={restore})')
    line, _ = BOOT_ARGS.merged(entry['args'], files[adt])
    chosen = BOOT_ARGS.chosen(BOOT_ARGS.load(files[adt]))[0]
    nvram = {p[0]: p[2] for p in chosen if p[0].startswith('nvram-')}
    proxy = nvram.get('nvram-proxy-data', b'')
    need(nvram.get('nvram-bank-count') == struct.pack('<I', 1) and
         nvram.get('nvram-bank-size') == struct.pack('<I', 8192) and len(proxy) == 8192 and
         KEY.encode() + b'=' not in proxy, 'installed entry requires one CHRP bank with an empty qualification marker')

    core = entry['args'].encode().partition(b'\0')[0][:BOOT_ARGS.LEGACY_MAX].split()
    need(b'data-persist=2' in core and nvram_path_b.resumes_store(line.split(), record['store'], qualifying=True),
         'default entry does not safely resume the recorded read-write Data window')
    return kc, adt, seed, line, proxy


def stage_esp(esp, files, record, parts, binding, out, ev):
    kc, adt, seed, line, proxy = parts
    # Use the same merge, budget and capacity rules the installed pair uses.
    # The proxy can contain private config, so pass it only on stdin.
    result = subprocess.run([str(out / 'path-b-image'), 'qualify', str(binding), str(out / 'nvram-region.bin')],
                            input=proxy, capture_output=True)
    need(result.returncode == 0, result.stderr.decode(errors='replace').strip() or 'slot preflight failed')
    staged, note = nvram_path_b.stage(BOOT_ARGS, files[adt], binding, seed, record['store'], line.split(), files[kc])
    ev.record('validated ESP payload', kc_sha256=digest(files[kc]), seed_sha256=seed['identity_sha256'],
              adt=adt, adt_sha256=digest(staged), binding_sha256=note['binding_sha256'])
    if staged == files[adt]:
        return None
    output = out / 'path-b-esp.img'
    shutil.copyfile(esp, output)
    sidecar = out / 'path-b.adt'
    sidecar.write_bytes(staged)
    # A retry against the same baseline and binding must stage the same
    # bytes, even if the first run was interrupted after writing the ESP.
    epoch = 1262304000
    os.utime(sidecar, (epoch, epoch))
    env = dict(os.environ, TZ='UTC', SOURCE_DATE_EPOCH=str(epoch), MTOOLS_SKIP_CHECK='1')
    subprocess.run(['mcopy', '-m', '-o', '-i', str(output), str(sidecar), f'::/{adt}'], check=True, env=env)
    updated = dict(record, image=output.name, sha256=common.sha(output),
                   files={p: digest(v) for p, v in (files | {adt: staged}).items()},
                   nvram_path_b=note)
    if isinstance(updated.get('adt'), dict):
        updated['adt'] = dict(updated['adt'], path=str(sidecar), bytes=len(staged), sha256=digest(staged))
    need(read_esp(output, updated) == files | {adt: staged},
         'staged ESP changed data beyond the selected ADT')
    path = out / 'path-b-esp.json'
    save_json(path, updated)
    ev.record('verified staged ESP', sha256=updated['sha256'], rollback_sha256=record['sha256'])
    return path


class Maintenance:
    def __init__(self, host):
        self.env = dict(os.environ, PIANO_MAINT_HOST=host)

    def run(self, command, timeout=120, allowed=(0,)):
        result = subprocess.run([sys.executable, str(ROOT / 'tooling/native/maint-shell.py'), command, str(timeout)],
                                env=self.env, capture_output=True, text=True, timeout=timeout + 20)
        need(result.returncode in allowed, f'maintenance command failed (status {result.returncode})')
        return result.stdout.replace('\r', '')

    def tool(self, *args, timeout=120):
        return self.run(shlex.join(['sh', '/run/pp/tablet.sh', *map(str, args)]), timeout)

    def locate(self):
        self.run("grep -Fqw 'piano.diag=maintenance' /proc/cmdline")
        info = dict(line.split('=', 1) for line in self.tool('map').splitlines() if '=' in line)
        self.disk = info['lun0']
        need(re.fullmatch(r'sd[a-z]+', self.disk) and info['lun0_block_size'] == str(B) and
             info['mounted'] == '0', 'expected unmounted 4 KiB UFS LUN 0 in RAM maintenance')
        size = int(info['lun0_bytes'])
        need(size % B == 0, 'LUN 0 byte size is not block aligned')
        return size // B, info

    def read(self, at, count):
        result = self.run(f'dd if=/dev/{self.disk} bs={B} skip={at} count={count} 2>/dev/null | base64')
        return base64.b64decode(''.join(result.split()), validate=True)

    def esp_sha(self, node, first, count):
        hashes = []
        for device, lba in ((node, 0), (self.disk, first)):
            response = self.tool('hash', device, lba, count, B, timeout=900)
            values = re.findall(r'^sha256=([0-9a-f]{64})$', response, re.M)
            need(len(values) == 1, 'could not verify the installed ESP by media readback')
            hashes.append(values[0])
        need(hashes[0] == hashes[1], 'partition-node and LUN 0 ESP readbacks differ')
        return hashes[0]

    def boot_installed(self, layout):
        primary = digest(layout['captures'][1, 1])
        cmd = (f"grep -Fqw 'piano.diag=maintenance' /proc/cmdline && "
               f'[ "$(dd if=/dev/{self.disk} bs={B} skip=1 count=1 2>/dev/null | sha256sum | cut -d" " -f1)" = {primary} ]'
               ' && sync && reboot -f')
        self.run(cmd, timeout=15, allowed=(0, 124, 125))

    def write_blocks(self, layout, node, number, start, size, rel, before, payload, serve_host):
        need(re.fullmatch(r'sd[a-z]+', self.disk) and node == f'{self.disk}{number}',
             'write target is not the validated LUN 0 partition node')
        count = len(payload) // B
        need(len(before) == len(payload) == count * B and 0 <= rel < rel + count <= size,
             'bounded partition write has unexpected geometry')
        expected = digest(payload)
        name = f'nvram-path-b-{uuid.uuid4().hex}.bin'
        # The same shell invocation rechecks the live GPT, Data header, and
        # tail bytes before opening the partition node for the only raw write.
        checks = []
        for (at, span), data in layout['captures'].items():
            checks.append(f'[ "$(h /dev/{self.disk} {at} {span})" = {digest(data)} ]')
        partition = f'/dev/{node}'
        disksize = layout['blocks'] * B
        commands = [
            "grep -Fqw 'piano.diag=maintenance' /proc/cmdline",
            f'[ "$(blockdev --getsize64 /dev/{self.disk})" = {disksize} ]',
            f'[ "$(cat /sys/class/block/{node}/start)" = {start * 8} ]',
            f'[ "$(cat /sys/class/block/{node}/size)" = {size * 8} ]',
            f'[ "$(blockdev --getsize64 {partition})" = {size * B} ]',
            f'[ "$(cat /sys/class/block/{node}/partition)" = {number} ]',
            f'! grep -q "^/dev/{self.disk}[0-9]* " /proc/mounts',
            f'! grep -q " $(cat /sys/class/block/{node}/dev) " /proc/self/mountinfo',
            f'[ ! "$(ls -A /sys/class/block/{node}/holders)" ]',
            f'blockdev --flushbufs /dev/{self.disk}',
            f'blockdev --flushbufs {partition}', *checks,
            f'[ "$(h {partition} {rel} {count})" = {digest(before)} ]',
            f'[ "$(wc -c < "$f")" = {len(payload)} ]',
            f'[ "$(sha256sum "$f" | cut -d" " -f1)" = {expected} ]',
            f'dd if="$f" of={partition} bs={B} seek={rel} count={count} conv=notrunc,fsync',
            f'blockdev --flushbufs {partition}',
            f'blockdev --flushbufs /dev/{self.disk}',
            f'[ "$(h {partition} {rel} {count})" = {expected} ]',
            f'[ "$(h /dev/{self.disk} {start + rel} {count})" = {expected} ]',
        ]
        script = (f'f=/run/pp/{name}; trap \'rm -f "$f"\' 0; '
                  f'h() {{ dd if="$1" bs={B} skip="$2" count="$3" 2>/dev/null | sha256sum | cut -d" " -f1; }}; '
                  + ' && '.join(commands) + ' && printf "verified=1\\n"')
        command = 'sh -c ' + shlex.quote(script)
        need(len(command) < 3900, 'maintenance guard exceeds the shell input buffer')

        class Blob(http.server.BaseHTTPRequestHandler):
            def do_GET(self):
                if self.path != '/' + name:
                    self.send_error(404)
                    return
                self.send_response(200)
                self.send_header('Content-Length', str(len(payload)))
                self.end_headers()
                self.wfile.write(payload)

            def log_message(self, *_args):
                pass

        with http.server.HTTPServer((serve_host, 0), Blob) as server:
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            try:
                self.tool('fetch', name, expected, server.server_port)
                result = self.run(command)
                need('verified=1' in result.splitlines(), 'bounded partition write has no readback receipt')
            finally:
                server.shutdown()
                thread.join()


def mapped_node(info, label, number, first, count):
    node = f'{info["lun0"]}{number}'
    need(info.get(label, '').split()[:3] == [node, str(first * 8), str(count * 8)],
         f'Linux {label} partition mapping disagrees with GPT')
    return node


def esp_delta(base, stage, base_sha, stage_sha, blocks):
    """Return the changed sector runs and the exact rollback bytes."""
    changes = []
    stride = 256
    old_sha, new_sha = hashlib.sha256(), hashlib.sha256()
    with base.open('rb') as old, stage.open('rb') as new:
        for first in range(0, blocks, stride):
            count = min(stride, blocks - first)
            before, after = old.read(count * B), new.read(count * B)
            need(len(before) == len(after) == count * B, 'ESP delta input ended early')
            old_sha.update(before)
            new_sha.update(after)
            if before == after:
                continue
            # Merge adjacent differences within the already bounded chunk.
            changed = [i for i in range(count) if before[i * B:(i + 1) * B] != after[i * B:(i + 1) * B]]
            start = prev = changed[0]
            for i in [*changed[1:], count + 1]:
                if i != prev + 1:
                    a, b = start * B, (prev + 1) * B
                    changes.append((first + start, before[a:b], after[a:b]))
                    start = i
                prev = i
        need(not old.read(1) and not new.read(1) and old_sha.hexdigest() == base_sha and
             new_sha.hexdigest() == stage_sha, 'ESP delta inputs changed since inspection')
    need(changes, 'the staged ESP has no changed sectors')
    return changes


def replace_esp(maint, layout, node, esp, runs, original, target, serve_host, ev):
    first, size = esp['first_lba'], esp['blocks']

    def write(rel, old, new):
        maint.write_blocks(layout, node, layout['esp_number'], first, size, rel, old, new, serve_host)

    ev.record('applying ESP-only sector delta',
              runs=[{'offset': rel, 'blocks': len(old) // B, 'old_sha256': digest(old), 'new_sha256': digest(new)}
                    for rel, old, new in runs])
    try:
        for rel, old, new in runs:
            write(rel, old, new)
        need(maint.esp_sha(node, first, size) == target, 'staged ESP did not verify on media')
    except (Stop, OSError, subprocess.SubprocessError):
        ev.record('ESP write interrupted; checking whether the sector delta can be reversed')
        changed = []
        for rel, old, new in runs:
            actual = maint.read(first + rel, len(old) // B)
            need(actual in (old, new), 'unexpected ESP sector bytes; preserve the lock and verified rollback image')
            if actual == new:
                changed.append((rel, new, old))
        for rel, old, new in reversed(changed):
            write(rel, old, new)
        need(maint.esp_sha(node, first, size) == original, 'ESP rollback did not verify on media')
        ev.record('original ESP restored and verified', sha256=original)
        raise


def provision(a, record, files, parts, ev, maint, profile=None):
    total, info = maint.locate()
    observed = geometry(maint.read, total, record, a.disk_guid, profile)
    # An absent attribute is the fail-closed default.
    binding, region, action = build_slots(observed, record, ev.path,
                                          init_unformatted=getattr(a, 'init_unformatted_tail', False))
    ev.record('validated live GPT, Data overlay and APFS geometry',
              **{k: v for k, v in observed.items() if k != 'captures'},
              region_sha256=common.sha(region), aperture_blocks=REGION,
              source_sha256={f'{at}+{count}': digest(data) for (at, count), data in observed['captures'].items()},
              firmware_sha256=common.sha(a.firmware))
    stage = stage_esp(a.esp, files, record, parts, binding, ev.path, ev)
    data = record['store']
    blocks = data['partition_last_lba'] + 1 - data['partition_first_lba']
    node = mapped_node(info, data['partition'], observed['data_number'], data['partition_first_lba'], blocks)
    esp = record['partition']
    esp_node = mapped_node(info, 'esp', observed['esp_number'], esp['first_lba'], esp['blocks'])
    target = read_json(stage)['sha256'] if stage else record['sha256']
    current = maint.esp_sha(esp_node, esp['first_lba'], esp['blocks'])
    need(current in (record['sha256'], target), 'installed ESP is neither the verified base nor the staged image')
    runs = esp_delta(a.esp, stage.with_suffix('.img'), current, target, esp['blocks']) if current != target else []
    ev.record('verified installed ESP baseline', sha256=current)
    if action != 'capture':
        before = bytes(REGION * B)
        if action == 'prepare':
            ev.record('initializing eight zero blocks', first_lba=observed['tail'])
        else:
            # nvram-before.bin, byte for byte. The same shell invocation compares
            # the live tail with it through the partition node, then replaces it.
            before = observed['captures'][observed['tail'], REGION]
            ev.record('initializing eight unformatted tail blocks', first_lba=observed['tail'],
                      before_sha256=digest(before))
        ev.begin_mutation()
        first = data['partition_first_lba']
        maint.write_blocks(observed, node, observed['data_number'], first, blocks, observed['tail'] - first,
                           before, region.read_bytes(), a.serve_host)
        ev.record('32 KiB provisioned and verified through partition and LUN 0', sha256=common.sha(region))
    else:
        ev.record('preserved existing committed Path B slots', sha256=common.sha(region))
    updated = geometry(maint.read, total, record, a.disk_guid, profile)
    want = dict(observed['captures'])
    want[observed['tail'], REGION] = region.read_bytes()
    need(updated['captures'] == want, 'post-provision metadata or aperture differs from the expected bytes')
    ev.record('GPT, Data header, presence and APFS geometry verified after provisioning')
    if runs:
        ev.begin_mutation()
        replace_esp(maint, updated, esp_node, esp, runs, current, target, a.serve_host, ev)
    ev.record('ESP activation verified', sha256=target)
    maint.boot_installed(updated)
    return binding.read_bytes()


def executable(path):
    path = regular(path).resolve()
    need(os.access(path, os.X_OK), f'runner must be executable ({path})')
    return path


def wait_for(probe, deadline, interval, what):
    while True:
        result = probe()
        if result is not None:
            return result
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise Stop(f'timed out waiting for {what}')
        time.sleep(min(interval, remaining))


class Runtime:
    def __init__(self, runner, unit):
        self.argv = [str(executable(runner)), unit]

    def run(self, command):
        try:
            return subprocess.run([*self.argv, command], capture_output=True, timeout=45)
        except subprocess.TimeoutExpired:
            return subprocess.CompletedProcess(self.argv, 124, b'', b'')

    def output(self, command):
        result = self.run(command)
        need(result.returncode == 0, f'installed command failed (status {result.returncode}): {command}')
        return result.stdout

    def session(self):
        result = self.run(SESSION)
        return str(uuid.UUID(result.stdout.decode().strip())) if result.returncode == 0 else None

    def chosen(self, binding):
        nodes = plistlib.loads(self.output(CHOSEN))
        matches = [node for node in nodes if nvram_path_b.PROP in node]
        need(len(matches) == 1, 'no unique chosen Path B handoff')
        item = matches[0]
        handoff = item[nvram_path_b.PROP]
        need(isinstance(handoff, bytes) and len(handoff) == nvram_path_b.HANDOFF_BYTES and
             handoff[:nvram_path_b.BIND_BYTES] == binding, 'DarwinBoot handoff is missing or bound to another Data store')
        seq, = struct.unpack_from('<Q', handoff, 96)
        need(seq > 0, 'DarwinBoot did not restore a committed Path B slot')
        return seq, struct.unpack_from('<I', handoff, 112)[0], item.get('nvram-proxy-data')

    def controller(self):
        nodes = plistlib.loads(self.output(CONTROLLER))
        matches = [node for node in nodes if RECEIPT in node]
        need(len(matches) == 1, 'no unique native Path B controller with durable receipts')
        node = matches[0]
        sequence, nonce = read_receipt(node[RECEIPT])
        boot_sequence, boot_nonce = read_receipt(node[BOOT_RECEIPT])
        return dict(sequence=sequence, nonce=nonce, boot_sequence=boot_sequence, boot_nonce=boot_nonce,
                    committed=node['PianoNvramCommittedSequence'], status=node['PianoNvramStatus'],
                    lifetime_charges=node['PianoNvramLifetimeCharges'], boot_attempts=node['PianoNvramBootAttempts'])

    def marker(self):
        result = self.run(f'{NVRAM} {KEY}')
        if (result.returncode == 1 and KEY.encode() in result.stderr and
                re.search(rb'\b(?:not found|was not found)\b', result.stderr, re.I)):
            return None
        need(result.returncode == 0, f'nvram {KEY} read failed (status {result.returncode})')
        key, sep, nonce = result.stdout.decode().removesuffix('\n').partition('\t')
        need(key == KEY and sep and '\n' not in nonce, 'unexpected output from nvram key read')
        return nonce

    def checked_command(self, session, command):
        prefix = f'[ "$({SESSION} | tr \'[:upper:]\' \'[:lower:]\')" = {shlex.quote(session)} ] || exit 77'
        return self.run(f'{prefix}; {command}')


def read_receipt(raw):
    need(isinstance(raw, bytes) and 8 <= len(raw) <= 72, 'invalid controller receipt buffer')
    return struct.unpack_from('<Q', raw)[0], raw[8:].decode('ascii')


def proxy_nonce(bank):
    """Read the marker from the DarwinBoot snapshot without logging other variables."""
    need(isinstance(bank, bytes) and len(bank) == 8192, 'missing one-bank CHRP boot proxy')
    offset = 32
    while offset + 16 <= len(bank):
        length = struct.unpack_from('<H', bank, offset + 2)[0] * 16
        if not length:
            break
        need(16 <= length <= len(bank) - offset, 'invalid CHRP boot-proxy partition bounds')
        name = bank[offset + 4:offset + 16].rstrip(b'\0')
        if name in (b'common', b'2common'):
            matches = [row.split(b'=', 1)[1] for row in bank[offset + 16:offset + length].split(b'\0')
                       if row.startswith(KEY.encode() + b'=')]
            need(len(matches) <= 1, 'duplicate qualification marker in boot proxy')
            return matches[0].decode('ascii') if matches else None
        offset += length
    raise Stop('CHRP boot proxy has no common partition')


def qualify(a, ev, runtime, binding):
    need(len(binding) == nvram_path_b.BIND_BYTES and binding[:8] == nvram_path_b.MAGIC,
         'an exact 96-byte Path B binding is required')
    deadline = time.monotonic() + a.boot_timeout
    before = wait_for(runtime.session, deadline, a.poll, 'installed macOS')
    handoff, digest_before, bank = runtime.chosen(binding)
    need(re.search(rb'<class IODTNVRAM[, >]', runtime.output(OPTIONS)),
         'IODeviceTree:/options does not resolve to IODTNVRAM')
    original = runtime.controller()
    need(original['boot_sequence'] == handoff and original['sequence'] >= handoff and
         original['sequence'] == original['committed'] and original['status'] == 0,
         'initial controller receipt is inconsistent with the restored slot')
    need(not original['boot_nonce'] and not original['nonce'] and
         (bank is None or proxy_nonce(bank) is None) and runtime.marker() is None,
         'qualification key already exists; preserve it and review the preceding evidence')
    need(runtime.session() == before, 'boot changed during initial inspection')
    nonce = now().strftime('%Y%m%dT%H%M%SZ-') + uuid.uuid4().hex
    ev.record('ready to write nonce', bootsessionuuid=before, nonce=nonce, controller=original,
              loader_sequence=handoff, loader_digest=digest_before, binding_sha256=digest(binding))

    def mutate(session, command):
        result = runtime.checked_command(session, command)
        need(result.returncode == 0, f'installed NVRAM operation failed (status {result.returncode})')

    def sync_and_wait(session, minimum, value):
        # CHRP returns the controller's write status, including Busy for a
        # queued snapshot. nvram can report a command error in that case.
        # A session guard or transport failure still stops the run.
        result = runtime.checked_command(session, f'{NVRAM} -s')
        need(result.returncode in (0, 1), f'installed sync request failed (status {result.returncode})')
        ev.record('waiting for exact durable NVRAM receipt', sync_status=result.returncode)

        def poll():
            need(runtime.session() == session, 'boot changed while waiting for a durable transaction')
            snap = runtime.controller()
            if (snap['sequence'] > minimum and snap['sequence'] == snap['committed'] and snap['status'] == 0
                    and snap['nonce'] == value):
                return snap
            return None

        return wait_for(poll, time.monotonic() + a.commit_timeout, a.poll, 'exact durable NVRAM receipt')

    ev.begin_mutation()
    mutate(before, f'{NVRAM} {KEY}={nonce}')
    need(runtime.marker() == nonce, 'NVRAM did not accept the exact nonce')
    saved = sync_and_wait(before, original['sequence'], nonce)
    ev.record('nonce durably committed', controller=saved)
    ev.record('requesting shutdown -r now', bootsessionuuid=before)
    reboot = runtime.checked_command(before, '/sbin/shutdown -r now')
    ev.record('reboot command returned', status=reboot.returncode)
    # SSH can disconnect before returning the reboot status. A different UUID
    # plus the same DarwinBoot binding and restored slot are the actual gate.
    need(reboot.returncode in (0, 124, 125, 255), 'shutdown -r now was refused')

    def next_boot():
        session = runtime.session()
        return session if session and session != before else None

    after = wait_for(next_boot, time.monotonic() + a.boot_timeout, a.poll, 'a different kern.bootsessionuuid')
    restored, digest_after, restored_proxy = runtime.chosen(binding)
    current = runtime.controller()
    need(restored >= saved['sequence'] and current['boot_sequence'] == restored and current['boot_nonce'] == nonce and
         current['sequence'] == current['committed'] and current['status'] == 0 and
         (restored_proxy is None or proxy_nonce(restored_proxy) == nonce) and
         runtime.marker() == nonce and current['nonce'] == nonce and current['sequence'] >= restored,
         'new boot did not restore the exact nonce from the durable Path B slot')
    need(runtime.session() == after, 'boot changed during persistence verification')
    ev.record('exact nonce restored from Path B in a new boot', bootsessionuuid=after, nonce=nonce,
              loader_sequence=restored, loader_digest=digest_after, controller=current,
              checked_early_proxy=restored_proxy is not None)
    ev.record('requesting deletion of the qualification marker', bootsessionuuid=after)
    mutate(after, f'{NVRAM} -d {KEY}')
    need(runtime.marker() is None, 'qualification key is still visible after deletion')
    cleaned = sync_and_wait(after, current['sequence'], '')
    need(runtime.marker() is None and runtime.session() == after, 'deletion did not remain effective on the verified boot')
    ev.record('PASS: persistence verified and deletion durably committed', controller=cleaned,
              bootsessionuuid_before=before, bootsessionuuid_after=after)


def read_json(path):
    return json.loads(regular(path).read_text())


def parser():
    p = argparse.ArgumentParser(description=__doc__)
    mode = p.add_mutually_exclusive_group(required=True)
    mode.add_argument('--check', action='store_true', help='offline check only, or run fixtures if given no inputs')
    mode.add_argument('--provision', action='store_true', help='initialize if needed, bind ESP and run the reboot qualification')
    mode.add_argument('--qualify', action='store_true', help='run the reboot qualification on an active binding')
    p.add_argument('--init-unformatted-tail', action='store_true',
                   help='with --provision only: replace non-zero tail bytes when neither 16 KiB slot begins with the '
                        'Path B format header')
    p.add_argument('--unit', choices=('pad2', 'pad1'))
    p.add_argument('--profile', type=Path, help='cross-check the ESP record and GPT against this installer unit profile')
    p.add_argument('--record', type=Path, help='verified baseline installed ESP record')
    p.add_argument('--esp', type=Path, help='regular baseline ESP image, defaults to the image named by --record')
    p.add_argument('--firmware', type=Path, help='regular matching installed FD or signed boot image')
    p.add_argument('--lun-image', type=Path, help='regular 4 KiB offline disk capture for --check')
    p.add_argument('--disk-guid', type=uuid.UUID, help='private, independently recorded per-unit disk GUID')
    p.add_argument('--binding', type=Path, help='provisioned 96-byte binding for --qualify')
    p.add_argument('--evidence', type=Path, help='new private evidence directory, with existing parent')
    p.add_argument('--maint-host', help='explicit unit RAM-maintenance NCM endpoint')
    p.add_argument('--serve-host', help='local NCM address used by the maintenance image for fetching')
    p.add_argument('--runner', type=Path, help='installed root shell runner, invoked as RUNNER UNIT COMMAND')
    p.add_argument('--boot-timeout', type=float, default=600)
    p.add_argument('--commit-timeout', type=float, default=1920, help='Path B commit wait per write or delete, in seconds')
    p.add_argument('--poll', type=float, default=5)
    return p


def main():
    p = parser()
    a = p.parse_args()
    ev = None
    try:
        need(not a.init_unformatted_tail or a.provision, '--init-unformatted-tail requires --provision')
        if a.profile:
            need(a.record and (a.check or a.provision), '--profile requires --record with --check or --provision')
        if a.check and not any((a.record, a.esp, a.firmware, a.lun_image, a.evidence)):
            return subprocess.run([sys.executable, str(HERE / 'test-qualify-nvram-pathb.py')]).returncode
        if a.check or a.provision:
            record = read_json(a.record)
            profile = check_profile(a.profile, record) if a.profile else None
            need(a.firmware, '--firmware is required with an ESP record')
            need(not a.unit or record.get('pad', a.unit) == a.unit, 'ESP record names a different unit')
            a.esp = a.esp or a.record.parent / record['image']
            files = read_esp(a.esp, record)
            parts = compatible_esp(files, record, a.firmware)
        if a.check:
            if a.lun_image:
                need(a.evidence, '--evidence is required when checking an offline LUN image')
                with regular(a.lun_image).open('rb') as stream:
                    size = os.fstat(stream.fileno()).st_size
                    need(stat.S_ISREG(os.fstat(stream.fileno()).st_mode) and size % B == 0,
                         'offline LUN image must be a regular file of 4 KiB blocks')
                    def read(at, count):
                        stream.seek(at * B)
                        return stream.read(count * B)

                    checked = geometry(read, size // B, record, a.disk_guid, profile)
                ev = Evidence(a.evidence)
                binding, _, action = build_slots(checked, record, ev.path)
                ev.record('verified offline geometry and slots', action=action,
                          **{k: v for k, v in checked.items() if k != 'captures'})
                stage_esp(a.esp, files, record, parts, binding, ev.path, ev)
            print('PASS: offline check only')
            return 0
        need(os.environ.get('PIANO_TEST_NO_REAL_DEVICE') != '1', 'host tests cannot run live phases')
        need(a.unit and a.runner and a.evidence, 'live phases require --unit, --runner and --evidence')
        need(a.boot_timeout > 0 and a.commit_timeout > 0 and a.poll > 0, 'timeouts and poll interval must be positive')
        runtime = Runtime(a.runner, a.unit)
        if a.provision:
            need(a.disk_guid and a.maint_host and a.serve_host,
                 'provisioning requires --disk-guid, --maint-host and --serve-host')
        else:
            binding = regular(a.binding).read_bytes()
        with unit_lock(a.unit) as owner:
            ev = Evidence(a.evidence)
            ev.mutation = owner.with_name('in-progress')
            ev.record('acquired dispatcher unit lock', unit=a.unit, mode='provision' if a.provision else 'qualify')
            try:
                if a.provision:
                    binding = provision(a, record, files, parts, ev, Maintenance(a.maint_host), profile)
                qualify(a, ev, runtime, binding)
            except (Exception, SystemExit, KeyboardInterrupt) as exc:
                ev.record('STOP: preserve logs and inspect the last completed operation', reason=str(exc))
                raise
        return 0
    except (Stop, OSError, ValueError, KeyError, TypeError, struct.error, subprocess.SubprocessError) as exc:
        print(f'STOP: {exc}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
