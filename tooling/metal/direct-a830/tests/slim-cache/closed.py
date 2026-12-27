#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Is the whole shader compiler in the name that cached shaders are kept under? Reads compiler-identity.txt of a
finished build and the symbols of what the library links: nothing in the compiler may call code that is linked but not
listed, and no listed part may hold the name itself, which would then never settle.

    tests/slim-cache/closed.py BUILD/src/piano-direct-a830/libpiano_a830_direct.dylib
"""
from pathlib import Path
import hashlib
import subprocess
import sys


def symbols(path):
    defined, wanted = set(), set()
    for line in subprocess.run(["nm", "-g", path], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True).stdout.splitlines():
        words = line.split()
        if len(words) == 2 and words[0] == "U":
            wanted.add(words[1])
        elif len(words) == 3:
            defined.add(words[2])
    return defined, wanted


def main():
    library = Path(sys.argv[1]).resolve()
    build = library.parents[2]
    text = (build / "compiler-identity.txt").read_bytes()
    listed = [line.split("  ")[1] for line in text.decode().splitlines()]
    linked = [n for n in subprocess.run(["ninja", "-C", build, "-t", "inputs", library.relative_to(build)], check=True,
                                        stdout=subprocess.PIPE, text=True).stdout.split() if n.endswith(".o")]
    engine = {name: symbols(build / name)[0] for name in linked if name not in listed}
    # The three C++ files of the engine that are listed also bind and trace: only the compiler has to be closed.
    ours = library.relative_to(build).as_posix() + ".p/"
    compiler = [name for name in listed if name in linked and not (name.startswith(ours) and name.endswith(".cpp.o"))]
    wrong = 0
    for name in compiler:
        wanted = symbols(build / name)[1]
        for other, defined in engine.items():
            if called := wanted & defined:
                wrong += 1
                print(f"FAIL {name} calls {', '.join(sorted(called)[:3])} of {other}, which is not listed")
    tag = hashlib.sha256(text).hexdigest().encode()
    for name in listed:
        if (build / name).is_file() and tag in (build / name).read_bytes():
            wrong += 1
            print(f"FAIL {name} holds the name")
    if tag not in library.read_bytes():
        wrong += 1
        print("FAIL the library was built under another name")
    print(f"{len(compiler)} compiler objects of {len(linked)} linked, {len(engine)} not listed, {wrong} wrong")
    return bool(wrong or not compiler or not engine)


if __name__ == "__main__":
    sys.exit(main())
