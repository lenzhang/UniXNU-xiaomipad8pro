#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host test of the shader corpus: test-corpus.py [DRIVER LIBRARY OTHER-LIBRARY]

Run the offline directory and table tests unconditionally. The three arguments also exercise native compilation.
DRIVER is piano-direct-batch-compile, the libraries are two of ours. A universal file must give the table of its newest
AIR slice, and a library that is missing, unreadable, empty or only partly listed must fail the run and leave no table:
QuartzCore, a universal file, gave an empty table and a passing run until 12-26."""
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.dont_write_bytecode = True
sys.path.insert(0, str(HERE / "corpus"))
import test_system

suite = unittest.defaultTestLoader.loadTestsFromModule(test_system)
if not unittest.TextTestRunner().run(suite).wasSuccessful():
    sys.exit(1)
if len(sys.argv) == 1:
    print("PASS offline corpus tests. Native tests require DRIVER LIBRARY OTHER-LIBRARY.")
    sys.exit(0)
if len(sys.argv) != 4:
    sys.exit(__doc__)

AIR, GPU = 0x01000017, 0x01000013
driver, library, other = sys.argv[1], Path(sys.argv[2]).read_bytes(), Path(sys.argv[3]).read_bytes()
checks = 0


def require(condition, what, detail=""):
    global checks
    checks += 1
    if not condition:
        sys.exit(f"FAIL {what}\n{detail}")


def universal(slices, wide=False):
    head = struct.pack(">II", 0xcafebabe + wide, len(slices))
    offset = 4096
    body = b""
    for cpu, version, data in slices:
        head += struct.pack(">IIQQII" if wide else ">IIIII", cpu, version, offset + len(body), len(data), 12, *[0] * wide)
        body += data
    return head.ljust(offset, b"\0") + body


def entries(data):
    """Offset of the type byte of every function, by name."""
    offset, = struct.unpack_from("<Q", data, 24)
    count, = struct.unpack_from("<I", data, offset)
    found, at = {}, offset + 4
    for _ in range(count):
        size, = struct.unpack_from("<I", data, at)
        tag, name, kind = at + 4, None, None
        while data[tag:tag + 4] != b"ENDT":
            length, = struct.unpack_from("<H", data, tag + 4)
            if data[tag:tag + 4] == b"NAME":
                name = data[tag + 6:tag + 6 + length].rstrip(b"\0").decode()
            if data[tag:tag + 4] == b"TYPE":
                kind = tag + 6
            tag += 6 + length
        found[name] = kind
        at += size
    return found


def retyped(data, names, kind):
    data = bytearray(data)
    for name, at in entries(data).items():
        if name in names:
            data[at] = kind
    return bytes(data)


with tempfile.TemporaryDirectory() as temporary:
    root = Path(temporary)
    (root / "dumps").mkdir()

    def run(out, files, options=None):
        """files: name -> (bytes or None for a missing file, mark)."""
        shutil.rmtree(root / "system", ignore_errors=True)
        (root / "system").mkdir()
        for name, (data, _) in files.items():
            if data is not None:
                (root / "system" / f"{name}.metallib").write_bytes(data)
        (root / "list").write_text("# comment\n" + "".join(
            f"/{name}.metallib" + (f"\t{mark}" if mark else "") + "\n" for name, (_, mark) in files.items()))
        (root / "options").mkdir(exist_ok=True)
        for name, text in (options or {}).items():
            (root / "options" / f"{name}.options.tsv").write_text(text)
        done = subprocess.run([sys.executable, HERE / "run-corpus.py", "--driver", driver, "--out", root / out, "--root",
                               root / "system", "--libraries", root / "list", "--options", root / "options"],
                              capture_output=True, text=True, env=dict(os.environ, TMPDIR=str(root / "dumps")))
        shutil.rmtree(root / "options")
        require(not list((root / "dumps").iterdir()), "no statistics file is left for the next kernel")
        return done.returncode, done.stdout + done.stderr

    def table(out, name):
        path = root / out / f"{name}.tsv"
        return sorted(path.read_text().splitlines()[1:]) if path.exists() else None

    names = list(entries(library))
    newest = [(GPU, 0x53, b"\xcf\xfa\xed\xfe" + bytes(60)), (AIR, 8, other), (AIR, 13, library), (AIR, 9, other)]
    status, text = run("good", {"thin": (library, ""), "fat": (universal(newest), ""), "fat64": (universal(newest, True), "")})
    require(status == 0 and "CORPUS PASS 3 libraries" in text, "whole libraries pass", text)
    thin = table("good", "thin")
    require([row.split("\t")[0] for row in thin] == sorted(names), "one row per function", thin)
    require(any("\tOK\t" in row and "hash=" in row for row in thin), "statistics", thin)
    require(table("good", "fat") == thin and table("good", "fat64") == thin, "a universal file is its newest AIR slice")

    offset, = struct.unpack_from("<Q", library, 24)
    empty = bytearray(library)
    struct.pack_into("<I", empty, offset, 0)
    struct.pack_into("<Q", empty, 32, 4)
    bad = {
        "no-air": (universal(newest[:1]), "without an AIR slice"),
        "empty": (bytes(empty), "names no function"),
        "cut": (library[:offset + 40], ""),
        "noise": (b"MTLB" + bytes(200), ""),
        "blank": (b"", "cannot read"),
        "missing": (None, "No such file"),
        "unlisted": (retyped(library, names[:1], 9), ""),
        "no-code": (retyped(library, names, 5), "nothing compiles"),
    }
    for name, (data, reason) in bad.items():
        status, text = run("bad", {name: (data, "")})
        lines = [line for line in text.splitlines() if line.startswith(f"CORPUS FAIL {name}: ")]
        require(status == 1 and lines and reason in lines[0], f"{name} fails the run and says why", text)
        require(table("bad", name) is None, f"{name} leaves no table")
    status, text = run("bad", {"thin": (library, ""), "missing": (None, "")})
    require(status == 1 and table("bad", "thin") == thin, "one bad library fails the run, the others keep their tables", text)

    # Functions without a stage: a row each, never a silent gap, and only a marked library may have nothing else.
    status, text = run("part", {"mesh": (retyped(library, names[:1], 7), ""),
                                "extern": (retyped(library, names, 5), "no-stage")})
    require(status == 0 and len(table("part", "mesh")) == len(names) == len(table("part", "extern")), "skipped, not lost", text)
    require(sum("\tSKIP\t" in row for row in table("part", "mesh")) == 1, "one mesh function skipped")
    status, text = run("part", {"thin": (library, "no-stage")})
    require(status == 1 and "has stages" in text, "a wrong mark fails", text)

    # Option sets: one row per set, by constant name and by index; a function the library lacks fails.
    sets = "constant_fragment\toff\tuse_tint:53:00\nconstant_fragment\ton\tuse_tint:53:01\nconstant_fragment\tindex\t7:53:01\n" \
           "constant_fragment\tunset\t\n"
    status, text = run("sets", {"thin": (library, "")}, {"thin": sets})
    rows = {row.split("\t")[0]: row.split("\t")[5] for row in table("sets", "thin+options") or []}
    require(status == 0 and len(rows) == 4, "four option sets", text)
    require(rows["constant_fragment#on"] == rows["constant_fragment#index"] != rows["constant_fragment#off"],
            "the constant reaches the compiler", rows)
    require(rows["constant_fragment#unset"] == rows["constant_fragment#off"], "a constant left undefined reads as zero", rows)
    status, text = run("sets", {"thin": (library, "")}, {"thin": "nothing\toff\t\n"})
    require(status == 1 and table("sets", "thin+options") is None, "an option set without its function fails", text)

    def compare(base, candidate):
        done = subprocess.run([sys.executable, HERE / "compare-corpus.py", root / base, root / candidate],
                              capture_output=True, text=True)
        return done.returncode, done.stdout + done.stderr

    require(compare("good", "good")[0] == 0, "equal runs compare", compare("good", "good")[1])
    require("changed hash 0 " in compare("good", "good")[1], "no changed hash")
    status, text = compare("good", "bad")
    require(status == 1 and "not the same corpus" in text, "a missing table is not 'no change'", text)
    shutil.copytree(root / "good", root / "worse")
    path = root / "worse" / "fat.tsv"
    lines = path.read_text().splitlines()
    done = [i for i, line in enumerate(lines) if "\tOK\t" in line]
    metrics = lines[done[0]].split("hash=")[1]
    waves = metrics.split("waves=")[1].split(",")[0]
    lines[done[0]] = lines[done[0]].replace("hash=", "hash=f").replace(f"waves={waves}", "waves=1", 1)
    path.write_text("\n".join(lines) + "\n")
    status, text = compare("good", "worse")
    require(status == 0 and "changed hash 1 " in text and f" {waves} -> 1" in text, "a worse variant is named", text)
    lines[done[1]] = lines[done[1]].replace("\tOK\t", "\tFAIL\t").split("\tvs:")[0].split("\tfs:")[0]
    path.write_text("\n".join(lines) + "\n")
    status, text = compare("good", "worse")
    require(status == 1 and "NEWLY FAILING fat" in text, "a newly failing function fails the comparison", text)

print(f"PASS shader corpus: {checks} checks")
