# SPDX-License-Identifier: GPL-2.0-or-later
"""Sparse disk images with the tablet's partition tables: LUN 0 as pad1 has it (installed 2026-12; names and LBAs only, new GUIDs)
and a boot LUN with both slots. Read back through tooling/persist/build-gpt.py's own parser."""
import importlib.util
import struct
import sys
import uuid
import zlib
from pathlib import Path

B = 4096
LUN0_BLOCKS = 124552192
LUN0 = [('switch', 6, 7), ('ssd', 8, 15), ('dbg', 16, 23), ('bk01', 24, 31), ('secinfo', 32, 63), ('bk03', 64, 127),
        ('bk04', 128, 255), ('keystore', 256, 383), ('frp', 384, 511), ('countrycode_a', 512, 767), ('countrycode_b', 768, 1023),
        ('misc', 1024, 2047), ('bk05', 2048, 4095), ('logfs', 4096, 6143), ('ffu', 6144, 8191), ('vm-persist', 8192, 17919),
        ('vm-bootsys_a', 17920, 23039), ('vm-bootsys_b', 23040, 28159), ('mbnconfig', 28160, 36351), ('metadata', 36352, 52735),
        ('devinfo', 52736, 52737), ('vbmeta_system_a', 52738, 52769), ('vbmeta_system_b', 52770, 52801), ('bk07', 52802, 54015),
        ('charger', 54016, 54271), ('blackbox', 54272, 96255), ('oops', 96256, 100351), ('rawdump', 100352, 177151),
        ('opconfig', 177152, 182271), ('mem', 182272, 183295), ('mtdblk', 183296, 191487), ('rescue', 191488, 224255),
        ('super', 224256, 3632127), ('userdata', 3632128, 28797951), ('linux_rootfs', 28797952, 49769471),
        ('macos_data', 90401792, 124552186), ('esp', 90139648, 90401791), ('shared_data', 49769472, 90139647)]
BOOT_BLOCKS = 65536
BOOT = [('boot_a', 6, 24581), ('boot_b', 24582, 49157)]
ESP = {'first_lba': 90139648, 'blocks': 262144}


def write_table(path, blocks, table):
    """A sparse image of BLOCKS with TABLE's primary and backup GPT."""
    entries = bytearray(16384)
    for i, (name, first, last) in enumerate(table):
        struct.pack_into('<16s16sQQQ72s', entries, i * 128, uuid.uuid4().bytes_le, uuid.uuid4().bytes_le, first, last, 0,
                         name.encode('utf-16le'))
    disk = uuid.uuid4().bytes_le

    def header(mine, other, at):
        h = struct.pack('<8sIIIIQQQQ16sQIII', b'EFI PART', 0x10000, 92, 0, 0, mine, other, 6, blocks - 6, disk, at, 128, 128,
                        zlib.crc32(entries))
        return h[:16] + struct.pack('<I', zlib.crc32(h)) + h[20:]
    with open(path, 'wb') as f:
        f.truncate(blocks * B)
        mbr = bytearray(B)
        mbr[446:462] = struct.pack('<B3sB3sII', 0, b'\0\2\0', 0xee, b'\xff' * 3, 1, blocks - 1)
        mbr[510:512] = b'\x55\xaa'
        for at, data in ((0, mbr), (1, header(1, blocks - 1, 2)), (2, entries), (blocks - 5, entries),
                         (blocks - 1, header(blocks - 1, 1, blocks - 5))):
            f.seek(at * B)
            f.write(data)
    return path


def read_table(path):
    persist = Path(__file__).resolve().parents[2] / 'persist'
    sys.path.insert(0, str(persist))
    spec = importlib.util.spec_from_file_location('build_gpt', persist / 'build-gpt.py')
    tool = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(tool)
    with open(path, 'rb') as f:
        f.seek(B)
        head = tool.header(f.read(B))
        f.seek(head['entries_lba'] * B)
        return [(e['name'], e['first_lba'], e['last_lba']) for e in tool.entries_of(f.read(16384), 128)]


def fake_sysfs(root, disks):
    """class/block of DISKS {disk name: (device path, table)} as the kernel shows it, in 512-byte sectors."""
    for disk, (device, table) in disks.items():
        for i, (name, first, last) in enumerate(table, 1):
            node = root / 'devices' / device / disk / f'{disk}{i}'
            node.mkdir(parents=True)
            (node / 'uevent').write_text(f'MAJOR=8\nDEVNAME={disk}{i}\nPARTN={i}\nPARTNAME={name}\n')
            (node / 'start').write_text(f'{first * 8}\n')
            (node / 'size').write_text(f'{(last - first + 1) * 8}\n')
            (root / 'class/block').mkdir(parents=True, exist_ok=True)
            (root / 'class/block' / f'{disk}{i}').symlink_to(node)
    return root
