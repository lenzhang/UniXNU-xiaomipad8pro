#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Freeze the supplied system tree's Direct inputs without invoking a compiler."""
import argparse
import collections
import hashlib
import importlib.util
import json
import mmap
import os
import plistlib
import re
import struct
import sys
from pathlib import Path

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
# build.sh stages the same independent reader under piano/. Never call its
# main(), which also inventories the live host and the current user's files.
reader = next(p for p in (HERE.parents[2] / "translator-rebase/sweep/corpus.py", HERE.parents[1] / "piano/corpus.py")
              if p.is_file())
spec = importlib.util.spec_from_file_location("sweep", reader)
sweep = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sweep)

TYPES = ("vertex", "fragment", "kernel", "unqualified", "visible", "extern", "intersection", "mesh", "object")
ELIGIBLE = TYPES[:3]
NON_STAGE = TYPES[3:6]
DEFAULT = "declared typed zeros except 125=1 (little endian)"
# A reproducible proxy on inputs only. The published aggregate supplies no RT list.
RT = r"(?i)ray[_. -]?(?:trac|query|intersect)|acceleration[_. -]?structure|intersector"
CACHE = re.compile(r"dyld_shared_cache_arm64e(?:\.[0-9]+(?:\.[a-z]+)?)?")


def stage(kind):
    return TYPES[kind] if kind < len(TYPES) else "other"


def library_name(path):
    framework = re.fullmatch(r".*/([A-Za-z0-9]+)\.framework/.*/([^/]+)\.metallib", "/" + path)
    return "-".join(framework.groups()) if framework else Path(path).name.removesuffix(".metallib")


def digest(data):
    return hashlib.sha256(data).hexdigest()


def encode(manifest):
    return (json.dumps(manifest, sort_keys=True, separators=(",", ":")) + "\n").encode()


def lines(path):
    return [line for line in path.read_text().splitlines() if line and not line.startswith("#")]


def describe(path, data, offset=None, directory=None):
    if offset is None:
        directory = sweep.export_directory(data)
    entries = [] if directory is None else directory[1]
    count = len(entries) if directory is not None else None
    state = "ok" if entries else "parsed-zero" if directory else "parse-loss" if data else "empty"
    # If a tag is broken, retain the thin directory's declared count as
    # unresolved. Never invent names or stages for those entries.
    if directory is None and len(data) >= 88 and data[:4] == b"MTLB":
        at, = struct.unpack_from("<Q", data, 24)
        if 88 <= at <= len(data) - 4:
            count, = struct.unpack_from("<I", data, at)
    return dict(path=path, offset=offset, size=len(data), sha256=digest(data),
                entries=entries, count=count, state=state)


def embedded(path, relative):
    # Same decoded ARM subcaches and directory reader as sweep.embedded.
    # Keep offsets, including repeated content. Avoid persistent extractions.
    if not path.stat().st_size:
        return
    with path.open("rb") as f, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as data:
        at = data.find(b"MTLB")
        while at >= 0:
            parsed = sweep.mtlb_directory(data, at)
            if parsed is not None:
                size, _ = parsed
                yield describe(relative, memoryview(data)[at:at + size], at, parsed)
                at += size
            else:
                # Magic alone also occurs in unrelated data. Retain broken
                # candidates with the sweep header signature and directory.
                if at + 88 <= len(data) and data[at + 6:at + 8] in (b"\1\0", b"\2\0"):
                    size, start = struct.unpack_from("<QQ", data, at + 16)
                    if 88 <= start <= min(size, len(data) - at):
                        lib = describe(relative, memoryview(data)[at:at + size], at)
                        lib["declared_size"] = size
                        yield lib
                at += 4
            at = data.find(b"MTLB", at)


def discover(root, errors):
    def error(exc):
        errors.append([str(Path(exc.filename).relative_to(root)), exc.strerror])

    for directory, dirs, files in os.walk(root, onerror=error):
        # Stay on the supplied volume, without following links into another
        # installation or counting framework aliases a second time.
        dirs[:] = sorted(d for d in dirs if not (Path(directory) / d).is_symlink()
                         and not os.path.ismount(Path(directory) / d))
        for name in sorted(files):
            if name.lower().endswith(".metallib") or CACHE.fullmatch(name):
                path = Path(directory) / name
                if not path.is_symlink():
                    yield str(path.relative_to(root)), None


def inventory(root, options, libraries=None, names=()):
    root = root.resolve()
    errors, found = [], []
    paths = discover(root, errors)
    if libraries:
        paths = ((line.partition("\t")[0].lstrip("/"), line.partition("\t")[2]) for line in lines(libraries))
    for relative, mark in paths:
        name = library_name(relative)
        if names and not any(part in name for part in names):
            continue
        path = root / relative
        try:
            if not path.resolve().is_relative_to(root):
                errors.append([relative, "outside supplied root"])
                continue
            if CACHE.fullmatch(path.name):
                found.extend(embedded(path, relative))
                continue
            lib = describe(relative, path.read_bytes())
        except OSError as exc:
            lib = dict(path=relative, offset=None, size=None, sha256=None, entries=[], count=None,
                       state="missing" if isinstance(exc, FileNotFoundError) else "unreadable", error=exc.strerror)
        if mark is not None:
            lib["no_stage"] = mark == "no-stage"
        found.append(lib)

    counts = collections.Counter(library_name(lib["path"]).casefold() for lib in found)
    found.sort(key=lambda lib: (lib["path"], lib["offset"]))
    for lib in found:
        name = library_name(lib["path"])
        # Retain familiar table names when unambiguous, including the
        # existing QuartzCore options. Never share a table or infer a set
        # from another library just because two basenames coincide.
        table = name
        if counts[name.casefold()] > 1 or not name or name.casefold().endswith("+options"):
            table = digest(encode([lib["path"], lib["offset"]]))
            if (options / f"{name}.options.tsv").is_file():
                errors.append([lib["path"], f"ambiguous {name}.options.tsv, use {table}.options.tsv for this path"])
        lib["table"] = table
        sets = options / f"{table}.options.tsv"
        lib["options"] = [line.split("\t", 2) for line in lines(sets)] if sets.is_file() else []
        if sets.is_file() and (not lib["options"] or any(len(row) < 3 for row in lib["options"])):
            errors.append([lib["path"], f"empty or malformed option sets {digest(sets.read_bytes())}"])
            lib["options"] = []

    version = root / "System/Library/CoreServices/SystemVersion.plist"
    system = {}
    if version.resolve().is_relative_to(root) and version.is_file():
        try:
            info = plistlib.loads(version.read_bytes())
            system = {k: info[k] for k in ("ProductVersion", "ProductBuildVersion") if k in info}
        except (OSError, plistlib.InvalidFileException, ValueError):
            system = {"version": "unavailable"}
    return dict(system=system, libraries=found, errors=errors, default=DEFAULT, rt_pattern=RT,
                scope="list" if libraries else "volume", filters=sorted(names))


def arguments(parser):
    parser.add_argument("--root", type=Path, required=True, help="authorized extracted system volume")
    parser.add_argument("--libraries", type=Path, help="select a path list instead of discovery (subset only)")
    parser.add_argument("--options", type=Path, default=HERE, help="directory of NAME.options.tsv files")
    parser.add_argument("names", nargs="*", help="select libraries by name substring (subset only)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    arguments(parser)
    parser.add_argument("--out", type=Path, required=True, help="manifest JSON file")
    args = parser.parse_args()
    manifest = inventory(args.root, args.options, args.libraries, args.names)
    data = encode(manifest)
    args.out.write_bytes(data)
    libs = manifest["libraries"]
    print("manifest", digest(data), "libraries", len(libs), "entries", sum(len(lib["entries"]) for lib in libs),
          "V/F/K", sum(kind < 3 for lib in libs for _, kind in lib["entries"]))
    for path, error in manifest["errors"]:
        print(path, error)
    for lib in libs:
        if lib["state"] != "ok":
            print(lib["path"], lib["offset"], lib["state"])
    return int(not libs or bool(manifest["errors"]) or any(lib["state"] != "ok" for lib in libs))


if __name__ == "__main__":
    sys.exit(main())
