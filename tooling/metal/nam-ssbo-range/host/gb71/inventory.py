#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Inventory Geekbench's local Metal resources and extract its plaintext PLXR shader files."""
import argparse
import hashlib
import mmap
import pathlib
import struct
import subprocess

ENTRY = struct.Struct("<IIQQ")
DIRECTORY_ENTRY = struct.Struct("<I60s")
SHADER_SUFFIXES = {".metal", ".metallib", ".air"}


def read_archive(archive, output):
    with archive.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
        magic, index_offset, index_size = struct.unpack_from("<4sQI", data)
        if magic != b"PLXR" or index_offset < 20 or index_offset + index_size != len(data):
            raise ValueError(f"invalid PLXR header in {archive}")
        entries = {}
        for kind, inode, offset, size in ENTRY.iter_unpack(data[index_offset:]):
            if offset < 20 or offset + size > index_offset or inode in entries:
                raise ValueError(f"invalid PLXR entry {inode} in {archive}")
            entries[inode] = kind, offset, size
        pending = [(pathlib.PurePosixPath(), 0)]
        visited = set()
        while pending:
            path, inode = pending.pop()
            kind, offset, size = entries[inode]
            if kind == 0:
                if inode in visited:
                    raise ValueError(f"cyclic PLXR directory {path}")
                visited.add(inode)
                for child, name in DIRECTORY_ENTRY.iter_unpack(data[offset:offset + size]):
                    name = name.split(b"\0", 1)[0].decode()
                    if name in (".", ".."):
                        continue
                    if len(pathlib.PurePosixPath(name).parts) != 1 or name.startswith("/"):
                        raise ValueError(f"invalid PLXR name {name!r}")
                    pending.append((path / name, child))
            elif path.suffix.lower() in SHADER_SUFFIXES:
                content = data[offset:offset + size]
                destination = output / archive.name / path
                destination.parent.mkdir(parents=True, exist_ok=True)
                destination.write_bytes(content)
                print(f"{archive.name}/{path}\t{size}\t{hashlib.sha256(content).hexdigest()}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("resources", type=pathlib.Path)
    parser.add_argument("output", type=pathlib.Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    for path in sorted(args.resources.rglob("*")):
        if not path.is_file():
            continue
        if path.suffix == ".plxr":
            read_archive(path, args.output)
        elif path.suffix.lower() in SHADER_SUFFIXES:
            print(f"loose\t{path.relative_to(args.resources)}")
    binary = args.resources / "geekbench_aarch64"
    for tool, pattern in [(["nm", "-m", "-u"], "_OBJC_CLASS_$_MPS"),
                          (["otool", "-ov"], " ")]:
        result = subprocess.check_output([*tool, binary], text=True)
        lines = [line.strip() for line in result.splitlines() if pattern in line]
        if tool[0] == "otool":
            lines = [line for line in lines if any(key in line for key in (
                "newLibrary", "newFunction", "newCompute", "Pooling2D", "onvolution2D",
                "runWithMTLCommandQueue", "initWithDevice", "encodeToCommandBuffer",
                "matrixMultiplication", "IndirectCommandBuffer"))]
        print("\n".join(sorted(set(lines))))


if __name__ == "__main__":
    main()
