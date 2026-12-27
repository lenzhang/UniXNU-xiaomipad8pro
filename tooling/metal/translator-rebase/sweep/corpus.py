#!/usr/bin/env python3
"""Build a SHA-256 corpus and an alias ledger from the Mac and read-only 27.3 images."""
import argparse
import hashlib
import json
import mmap
import os
import re
import struct
import subprocess
from collections import defaultdict
from pathlib import Path


def paths(root, errors):
    def error(exc):
        errors.append({"path": exc.filename, "error": str(exc)})

    for directory, dirs, files in os.walk(root, onerror=error):
        dirs.sort()
        for name in sorted(files):
            if name.lower().endswith(".metallib"):
                yield Path(directory) / name


def mtlb_directory(data, base=0, slice_size=None):
    """Read NAME/TYPE tags independently of AIR, even when translation rejects the container."""
    available = len(data) - base if slice_size is None else slice_size
    if available < 88 or data[base:base + 4] != b"MTLB":
        return None
    size, offset, length = struct.unpack_from("<QQQ", data, base + 16)
    if not (88 <= offset <= size <= available and offset + 4 + length <= size):
        return None
    end = base + offset + 4 + length
    count, = struct.unpack_from("<I", data, base + offset)
    if count > length // 8:
        return None
    at = base + offset + 4
    entries = []
    for _ in range(count):
        if at + 8 > end:
            return None
        entry_size, = struct.unpack_from("<I", data, at)
        limit = at + entry_size
        if entry_size < 8 or limit > end:
            return None
        at += 4
        name = stage = None
        terminated = False
        while at + 4 <= limit:
            tag = data[at:at + 4]
            at += 4
            if tag == b"ENDT":
                terminated = True
                break
            if at + 2 > limit:
                return None
            tag_size, = struct.unpack_from("<H", data, at)
            at += 2
            if at + tag_size > limit:
                return None
            if tag == b"NAME":
                name = data[at:at + tag_size].rstrip(b"\0").decode(errors="replace")
            if tag == b"TYPE" and tag_size == 1:
                stage = data[at]
            at += tag_size
        if not terminated or at != limit or name is None or stage is None:
            return None
        entries.append([name, stage])
    if at != end:
        return None
    return size, entries


def export_directory(data):
    magic = data[:4]
    if magic == b"MTLB":
        return mtlb_directory(data)
    if magic not in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf", b"\xcb\xfe\xba\xbe"):
        return None
    if len(data) < 8:
        return None
    record = struct.Struct(">IIQQII" if magic == b"\xca\xfe\xba\xbf" else ">IIIII")
    count, = struct.unpack_from(">I", data, 4)
    if count > (len(data) - 8) // record.size:
        return None
    slices = []
    for i in range(count):
        cpu, version, offset, size, *_ = record.unpack_from(data, 8 + i * record.size)
        if cpu == 0x01000017 and offset + size <= len(data):
            slices.append((version & 0xffffff, offset, size))
    # One slice per AIR version (CoreImage.metallib has two): a current system loads the newest.
    return mtlb_directory(data, *max(slices)[1:]) if slices else None


def embedded(cache, destination):
    """Carve structurally complete metallibs from decoded ARM shared-cache subcaches."""
    destination.mkdir(exist_ok=True)
    pattern = re.compile(r"dyld_shared_cache_arm64e(?:\.[0-9]+(?:\.[a-z]+)?)?$")
    for path in sorted(cache.iterdir()):
        if not pattern.fullmatch(path.name) or not path.stat().st_size:
            continue
        with path.open("rb") as file, mmap.mmap(file.fileno(), 0, access=mmap.ACCESS_READ) as mm:
            at = mm.find(b"MTLB")
            while at >= 0:
                parsed = mtlb_directory(mm, at)
                if parsed is not None:
                    size, entries = parsed
                    # An empty directory is not sufficient corroboration for a magic hit.
                    if entries and mm[at + 6:at + 8] in (b"\x01\0", b"\x02\0"):
                        data = mm[at:at + size]
                        name = f"{path.name}:{at:#x}"
                        output = destination / f"{hashlib.sha256(data).hexdigest()}.metallib"
                        if not output.exists():
                            output.write_bytes(data)
                        yield name, output
                        at += size - 1
                at = mm.find(b"MTLB", at + 1)


def write_jsonl(path, rows):
    with path.open("w") as file:
        for row in rows:
            print(json.dumps(row, ensure_ascii=False), file=file)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--system", type=Path, action="append", default=[],
                        help="27.3 image roots, highest priority first")
    parser.add_argument("--cache273", type=Path)
    parser.add_argument("--app-root", type=Path, action="append", default=[],
                        help="extra locally staged or read-only mounted Mac app roots")
    parser.add_argument("--scratch-list", type=Path, required=True,
                        help="newline-separated local .metallib paths from scratch")
    args = parser.parse_args()
    args.output.mkdir(exist_ok=True)
    errors = []
    candidates = []

    for root in args.system:
        for path in paths(root, errors):
            logical = "/" + str(path.relative_to(root))
            candidates.append(("system273", logical, path))
    if args.cache273 is not None:
        for name, path in embedded(args.cache273, args.output / "cache273"):
            candidates.append(("cache273", name, path))

    developer = Path(os.getenv("DEVELOPER_DIR") or subprocess.check_output(["xcode-select", "-p"], text=True).strip())
    cryptex = Path("/System/Volumes/Preboot/Cryptexes")
    for root in (cryptex / "OS", cryptex / "App", cryptex / "Rosetta", cryptex / "ExclaveOS"):
        for path in paths(root, errors):
            candidates.append(("host_system", "/" + str(path.relative_to(root)), path))
    for root in map(Path, ("/System/Library", "/System/Applications", "/Library", "/Applications",
                           str(Path.home() / "Applications"))):
        for path in paths(root, errors):
            source = "host_apps" if ".app/" in str(path) and not str(path).startswith("/System/")                 else "host_system"
            if path.is_relative_to(developer):
                source = "host_xcode_platforms"
            candidates.append((source, str(path), path))
    for path in paths(Path.home() / "Library", errors):
        candidates.append(("host_user", str(path), path))
    for root in args.app_root:
        for path in paths(root, errors):
            candidates.append(("host_apps", str(path), path))
    for line in sorted(set(args.scratch_list.read_text().splitlines())):
        path = Path(line)
        candidates.append(("scratch", str(path), path))

    used = {}
    libraries = {}
    aliases = []
    directory = []
    for source, logical, path in candidates:
        try:
            data = path.read_bytes()
        except OSError as exc:
            errors.append({"path": str(path), "error": str(exc)})
            continue
        sha = hashlib.sha256(data).hexdigest()
        seen = used.get(logical)
        chosen = seen is None or seen == sha
        used.setdefault(logical, sha)
        alias = dict(sha=sha, chosen=chosen, source=source, logical=logical, path=str(path))
        aliases.append(alias)
        if not chosen or sha in libraries:
            continue
        row = dict(alias, size=len(data), magic=data[:4].hex())
        libraries[sha] = row
        parsed = export_directory(data)
        if parsed is not None:
            for index, (name, stage) in enumerate(parsed[1]):
                directory.append(dict(sha=sha, index=index, name=name, type=stage))
    write_jsonl(args.output / "libraries.jsonl", libraries.values())
    write_jsonl(args.output / "aliases.jsonl", aliases)
    write_jsonl(args.output / "directory.jsonl", directory)
    write_jsonl(args.output / "inventory-errors.jsonl", errors)
    summary = defaultdict(int)
    for row in libraries.values():
        summary[row["source"]] += 1
    print(json.dumps(dict(summary), sort_keys=True))


if __name__ == "__main__":
    main()
