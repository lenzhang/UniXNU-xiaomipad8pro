#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Every HyperOS for this tablet that its vbmeta images are known of (hyperos-builds.json), as the partition images that the installer's
device check reads: test_builds.py and tooling/release/rehearse-release.py install on each, and on one that does not exist yet.

  hyperos_builds.py add BUILD DIR    DIR/vbmeta.img and DIR/vbmeta_system.img, from the official package of BUILD, into the list

The list has what the check depends on and no byte of Xiaomi's: each partition's name, sizes, hash algorithm and flags. The images are made
here with contents of their own, where the hash tree's top block is as far into super as in the official system, in sparse files."""
import hashlib
import json
from pathlib import Path
import runpy
import struct
import sys

HERE = Path(__file__).resolve().parent
LIST = HERE / 'hyperos-builds.json'
AVB = runpy.run_path(str(HERE.parents[1] / 'build/support/avbtool.py'))
PAGE, SECTOR = 4096, 512
METADATA = 16 * PAGE
FIRST = 1 << 20           # where super's first partition starts
IMAGES = ('vbmeta', 'vbmeta_system')
OFF = 3                   # vbmeta's flags once verification and dm-verity are off


def described(path):
    """What an official vbmeta image says of the partitions, without any digest or key."""
    data = Path(path).read_bytes()
    header = AVB['AvbVBMetaHeader'](data[:256])
    start = 256 + header.authentication_data_block_size + header.descriptors_offset
    trees, hashes, chains = [], [], []
    for d in AVB['parse_descriptors'](data[start:start + header.descriptors_size]):
        if isinstance(d, AVB['AvbHashtreeDescriptor']):
            trees.append([d.partition_name, d.image_size, d.tree_offset, d.tree_size, d.hash_algorithm, d.flags])
        elif isinstance(d, AVB['AvbHashDescriptor']):
            hashes.append([d.partition_name, d.image_size, d.hash_algorithm, d.flags])
        elif isinstance(d, AVB['AvbChainPartitionDescriptor']):
            chains.append(d.partition_name)
    return dict(flags=header.flags, trees=trees, hashes=hashes, chains=chains)


def official():
    """{build: {vbmeta image: what it describes}}"""
    return json.loads(LIST.read_text())


def future(builds):
    """A later HyperOS nobody has seen: the newest one with a partition whose hash this installer cannot compute, one that has no
    blocks in super, one of a single block, and a chained vbmeta of its own."""
    newest = json.loads(json.dumps(builds[max(builds)]))
    newest['vbmeta']['trees'] += [['mi_later', 8 * PAGE, 8 * PAGE, PAGE, 'blake9', 0], ['mi_single', PAGE, PAGE, 0, 'sha256', 0]]
    newest['vbmeta']['chains'].append('vbmeta_later')
    newest['vbmeta_later'] = dict(flags=0, trees=[['later_ext', 4 * PAGE, 4 * PAGE, PAGE, 'sha512', 0]], hashes=[], chains=[])
    return newest


def content(build, name, what):
    return hashlib.sha256(f'{build} {name} {what}'.encode()).digest() * (PAGE // 32)


def tree_descriptor(build, row):
    d = AVB['AvbHashtreeDescriptor']()
    d.partition_name, d.image_size, d.tree_offset, d.tree_size, d.hash_algorithm, d.flags = row
    d.dm_verity_version, d.data_block_size, d.hash_block_size = 1, PAGE, PAGE
    d.fec_num_roots = d.fec_offset = d.fec_size = 0
    d.salt = hashlib.sha256(d.partition_name.encode()).digest()
    top = content(build, d.partition_name, 'tree' if d.tree_size else 'data')
    known = d.hash_algorithm if d.hash_algorithm in hashlib.algorithms_available else 'sha256'
    d.root_digest = hashlib.new(known, d.salt + top).digest()
    return d


def hash_descriptor(row, image):
    d = AVB['AvbHashDescriptor']()
    d.partition_name, _, d.hash_algorithm, d.flags = row
    d.image_size, d.salt = len(image), b'salt'
    d.digest = hashlib.new(d.hash_algorithm, d.salt + image).digest()
    return d


def chain_descriptor(name):
    d = AVB['AvbChainPartitionDescriptor']()
    d.rollback_index_location, d.partition_name, d.public_key, d.flags = 1, name, b'key of nobody', 0
    return d


def sealed(descriptors, flags):
    header, data = AVB['AvbVBMetaHeader'](), b''.join(bytes(d.encode()) for d in descriptors)
    header.descriptors_size, header.auxiliary_data_block_size, header.flags = len(data), len(data), flags
    return (bytes(header.encode()) + data).ljust(64 << 10, b'\0')


def lp_metadata(slot, runs):
    """liblp's metadata of SLOT with RUNS, [(name, first byte in super, bytes)]; no blocks at all where bytes is 0."""
    parts, extents = b'', b''
    for name, first, size in runs:
        parts += struct.pack('<36s4I', f'{name}_{slot}'.encode(), 1, len(extents) // 24, 1 if size else 0, 1)
        if size:
            extents += struct.pack('<QIQI', size // SECTOR, 0, first // SECTOR, 0)
    header = struct.pack('<IHHI', 0x414C5030, 10, 2, 256).ljust(80, b'\0')
    header += struct.pack('<12I', 0, len(runs), 52, len(parts), len(extents) // 24, 24, 0, 0, 48, 0, 0, 64)
    return (header.ljust(256, b'\0') + parts + extents).ljust(METADATA, b'\0')


def write(folder, build, described_by, vendor_boot, verification=True, absent=()):
    """The tablet with BUILD (its row of the list) in slot A as the factory leaves it, in FOLDER (/dev/disk/by-partlabel): slot B has the
    same vbmeta and no blocks in super, as the user's tablet of feedback 46f8f264, and Android's own record says that no update is pending. VENDOR_BOOT: the bytes of its vendor_boot_a. ABSENT: partitions without blocks."""
    folder, runs, blocks, at = Path(folder), [], [], FIRST
    for image, says in described_by.items():
        trees = [tree_descriptor(build, row) for row in says['trees']]
        found = [*trees, *(hash_descriptor(row, vendor_boot if row[0] == 'vendor_boot' else b'') for row in says['hashes']),
                 *(chain_descriptor(name) for name in says['chains'])]
        for slot in 'ab':
            (folder / f'{image}_{slot}').write_bytes(sealed(found, says['flags'] if verification or image != 'vbmeta' else OFF))
        for d in trees:
            # Behind the tree, or the one block, comes error correction data.
            size = 0 if d.partition_name in absent else d.tree_offset + d.tree_size + 2 * PAGE
            runs.append((d.partition_name, at, size))
            if size:
                blocks.append((at, content(build, d.partition_name, 'data')))
                blocks.append((at + d.tree_offset, content(build, d.partition_name, 'tree' if d.tree_size else 'fec')))
            at += -(-size // FIRST) * FIRST
    geometry = struct.pack('<II32sIII', 0x616C4467, 52, b'', METADATA, 3, PAGE).ljust(PAGE, b'\0')
    with (folder / 'super').open('wb') as out:
        out.write(bytes(PAGE) + 2 * geometry + lp_metadata('a', runs) + lp_metadata('b', [(name, 0, 0) for name, *_ in runs]))
        for first, data in blocks:
            out.seek(first)
            out.write(data)
        out.truncate(at)
    (folder / 'misc').write_bytes(bytes(32 << 10) + struct.pack('<BIBB', 2, 0x56740AB0, 0, 0) + bytes(57))


def main(arguments):
    if len(arguments) != 3 or arguments[0] != 'add':
        sys.exit(__doc__)
    builds = official() if LIST.is_file() else {}
    builds[arguments[1]] = {image: described(Path(arguments[2]) / f'{image}.img') for image in IMAGES}
    rows = (f' {json.dumps(name)}: {{\n' + ',\n'.join(f'  {json.dumps(image)}: {json.dumps(says)}' for image, says in builds[name].items()) + '}'
            for name in sorted(builds))
    LIST.write_text('{\n' + ',\n'.join(rows) + '\n}\n')


def newc(files):
    """FILES, {name: bytes}, as an initramfs has them."""
    out = b''
    for name, data in {**files, 'TRAILER!!!': b''}.items():
        fields = (0, 0o100644, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name) + 1, 0)
        out += b'070701' + b''.join(b'%08X' % n for n in fields) + name.encode() + b'\0'
        out += bytes(-len(out) % 4) + data
        out += bytes(-len(out) % 4)
    return out


if __name__ == '__main__':
    main(sys.argv[1:])
