#!/usr/bin/env python3
"""Minimal Android dynamic-partition (super) reader: extracts whole logical partitions from a raw super image.

Read-only. Parses the LP metadata (geometry at 4096; the primary metadata header found by its magic 0x414C5030 in
the first 256 KiB: little-endian) and copies every linear extent of the requested partitions, in metadata order,
into OUTDIR/NAME.img. Two header layouts are implemented, both seen in the wild:
  - v1.x (AOSP fs_mgr/liblp metadata_format.h): counts at header+24..36, entries 52/24 bytes;
  - v10 (HyperOS 4 / Android 16 super images, geometry magic 0x616C4467): header_size 256, tables checksum 32
    bytes, the tables offsets move to header+80 (partitions offset / count / entry size, then extents offset /
    count / entry size); entries are the same 52/24 bytes.
No block-device support, no update payloads: the use here is hashing firmware out of an owner-supplied super image
without installing lpunpack (firmware/known-sets/README.md).

    lpunpack-min.py --partition odm_a --partition vendor_a super.img OUTDIR
    lpunpack-min.py --list super.img
"""
import argparse
import os
import struct
import sys

GEOMETRY_MAGIC_V1 = 0x6C507459
GEOMETRY_MAGIC_V10 = 0x616C4467
HEADER_MAGIC = 0x414C5030
SECTOR = 512
PARTITION_ENTRY = 52   # name[36], attributes u32, first_extent_index u32, num_extents u32, group u32
EXTENT_ENTRY = 24      # num_sectors u64, destination u32, target_data u64, source u32


def fail(msg):
    print(f"lpunpack-min: {msg}", file=sys.stderr)
    raise SystemExit(1)


def read_exact(f, offset, size, what):
    f.seek(offset)
    data = f.read(size)
    if len(data) != size:
        fail(f"{what}: short read at {offset} ({len(data)} of {size} bytes)")
    return data


def find_header(f):
    """The primary metadata header: its magic in the first 256 KiB, 4-byte aligned."""
    blob = read_exact(f, 0, 256 * 1024, "image head")
    for at in range(0, len(blob) - 256, 4):
        if struct.unpack_from("<I", blob, at)[0] == HEADER_MAGIC:
            return at
    fail("no LP metadata header magic in the first 256 KiB (not a raw super image?)")


def parse_metadata(f):
    geometry = read_exact(f, 4096, 8, "geometry")
    magic, struct_size = struct.unpack_from("<II", geometry)
    if magic not in (GEOMETRY_MAGIC_V1, GEOMETRY_MAGIC_V10):
        fail(f"geometry magic {magic:#x} at 4096 is neither LP v1 ({GEOMETRY_MAGIC_V1:#x}) nor v10 ({GEOMETRY_MAGIC_V10:#x})")
    at = find_header(f)
    header = read_exact(f, at, 104, "metadata header")
    _magic, ver = struct.unpack_from("<II", header, 0)
    major = ver & 0xffff
    header_size = struct.unpack_from("<I", header, 8)[0]
    tables_size = struct.unpack_from("<I", header, 44)[0]
    if major == 10:
        part_off, part_num, part_size, ext_off, ext_num, ext_size = struct.unpack_from("<IIIIIII"[0:0] or "<6I", header, 80)
    else:
        (part_off, part_num, ext_off, ext_num, _grp_off, _grp_num) = struct.unpack_from("<6I", header, 24)
        part_size = ext_size = 0
    if part_size and part_size != PARTITION_ENTRY:
        fail(f"partition entry size {part_size}, expected {PARTITION_ENTRY}")
    if ext_size and ext_size != EXTENT_ENTRY:
        fail(f"extent entry size {ext_size}, expected {EXTENT_ENTRY}")
    tables = read_exact(f, at + header_size, tables_size, "metadata tables")
    partitions = []
    for i in range(part_num):
        base = part_off + i * PARTITION_ENTRY
        name = tables[base:base + 36].split(b"\0", 1)[0].decode("utf-8", "replace")
        _attr, first, num = struct.unpack_from("<III", tables, base + 36)
        partitions.append((name, first, num))
    extents = []
    for i in range(ext_num):
        base = ext_off + i * EXTENT_ENTRY
        num_sectors, _dest, target = struct.unpack_from("<QIQ", tables, base)[:3]
        extents.append((num_sectors, target))
    return partitions, extents, at


def main():
    ap = argparse.ArgumentParser(description="extract logical partitions from a raw super image")
    ap.add_argument("--partition", action="append", default=[], help="partition to extract (repeatable)")
    ap.add_argument("--list", action="store_true", help="list partitions and sizes, extract nothing")
    ap.add_argument("super")
    ap.add_argument("outdir", nargs="?")
    args = ap.parse_args()

    if os.path.isdir(args.super):
        fail(f"{args.super} is a directory (a sparse image? convert it first; this tool reads raw super only)")
    with open(args.super, "rb") as f:
        partitions, extents, _at = parse_metadata(f)
        if args.list:
            for name, first, num in partitions:
                sectors = sum(extents[i][0] for i in range(first, first + num))
                print(f"{name} {sectors * SECTOR}")
            return
        unknown = [p for p in args.partition if not any(name == p for name, _f, _n in partitions)]
        if unknown:
            fail(f"no such partition(s): {', '.join(unknown)} (see --list)")
        if not args.partition:
            fail("no --partition given (see --list)")
        if not args.outdir:
            fail("no OUTDIR given")
        os.makedirs(args.outdir, exist_ok=True)
        image_size = os.path.getsize(args.super)
        for want in args.partition:
            for name, first, num in partitions:
                if name != want:
                    continue
                out_path = os.path.join(args.outdir, name + ".img")
                written = 0
                with open(out_path, "wb") as out:
                    for i in range(first, first + num):
                        num_sectors, target = extents[i]
                        end = (target + num_sectors) * SECTOR
                        if end > image_size:
                            fail(f"{name}: extent {i} ends at {end}, past the image ({image_size})")
                        f.seek(target * SECTOR)
                        left = num_sectors * SECTOR
                        while left:
                            chunk = f.read(min(left, 8 << 20))
                            if not chunk:
                                fail(f"{name}: extent {i} truncated")
                            out.write(chunk)
                            left -= len(chunk)
                            written += len(chunk)
                print(f"{name}: {written} bytes -> {out_path}")
                break


if __name__ == "__main__":
    main()
