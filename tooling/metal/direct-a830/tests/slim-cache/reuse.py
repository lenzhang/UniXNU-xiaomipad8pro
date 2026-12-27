#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""What an update of the library costs the shaders an application has cached. Builds real libraries from TREE with
build.sh, one after the other, and runs one application (reuse.cpp, a new process each time) on one cache directory:
installed, started again, after an update that only touches a test, after one that changes the shader compiler, and
after going back to the first library.

    tests/slim-cache/reuse.py TREE             # TREE as for identity.py
    tests/slim-cache/reuse.py TREE --samples N # no edits: first use of N processes, cold and with a full cache
    tests/slim-cache/reuse.py TREE --settings  # no edits: Mesa's own settings, which no key holds, use no cache
"""
from pathlib import Path
import hashlib
import json
import os
import re
import shlex
import statistics
import struct
import subprocess
import sys
import tempfile

from identity import Tree

HERE = Path(__file__).resolve().parent
P = "src/piano-direct-a830/"
FIXTURES = [P + name + ".air" for name in ("vector_add", "matmul_tiled", "gaussian_blur", "parallel_reduce", "phase2_textures")]
MOCK = P + "render/direct-render-tests.p/DirectRenderMock.cpp.o"


class Application:
    def __init__(self, tree, work):
        self.tree, self.work = tree, work

    def update(self):
        """Builds the library as build.sh does, then the application against it."""
        name = self.tree.name()
        self.tree.ninja(P + "libpiano_a830_direct.dylib", P + "libpiano_a830_direct_mock.a", MOCK,
                        P + "render/DirectRenderTests.metallib", *FIXTURES)
        folder = self.tree.build / P
        commands = json.loads((self.tree.build / "compile_commands.json").read_text())
        [command] = [c for c in commands if c["file"].endswith("render/DirectRenderTests.cpp")]
        flags = [f for f in shlex.split(command["command"])[1:] if re.match(r"-[ID]|-std|-target|-isysroot|-arch|arm64|/.*\.sdk$", f)]
        subprocess.run(["xcrun", "clang++", *flags, "-O2", "-Wno-unused-command-line-argument", HERE / "reuse.cpp",
                        self.tree.build / MOCK, folder / "libpiano_a830_direct_mock.a", folder / "libpiano_a830_direct.dylib",
                        "-framework", "IOKit", "-framework", "CoreFoundation", "-Wl,-rpath," + str(folder),
                        "-o", self.work / "application"], cwd=self.tree.build, check=True)
        return name

    def run(self, cache, **settings):
        environment = dict(os.environ, **settings, PIANO_DIRECT_SHADER_CACHE="1", PIANO_METAL_DIRECT_RENDER="1",
                           PIANO_DIRECT_SHADER_CACHE_DIR=str(cache / "compute"), PIANO_DIRECT_RENDER_CACHE_DIR=str(cache / "render"))
        out = subprocess.run([self.work / "application", self.tree.build / P], env=environment, check=True,
                             stdout=subprocess.PIPE, text=True).stdout
        found = {f"{line.split()[0]}.{key}": float(value) for line in out.splitlines() for key, value in re.findall(r"(\w+)=(\S+)", line)}
        found["programs"] = re.search(r"^programs (\w+)", out, re.M)[1]
        return found


def records(cache):
    """The stored records by content, whatever their keys, and the bytes they take."""
    files = [path.read_bytes() for path in cache.rglob("*.ir3cache")]
    return sorted(hashlib.sha256(f[struct.unpack_from("<I", f, 8)[0]:]).hexdigest() for f in files), sum(map(len, files))


def updates(tree, work):
    app, cache, wrong = Application(tree, work), work / "cache", 0

    def step(title, hits, against=None, build=True):
        """HITS: every pipeline comes from the cache, or none does. AGAINST: a run whose programs these must be."""
        nonlocal wrong
        name = app.update() if build else None
        got = app.run(cache)
        reference = work / ("reference-" + title.replace(" ", "-"))
        without = app.run(reference)  # the same library with an empty cache
        same = got["programs"] == without["programs"] and set(records(reference)[0]) <= set(records(cache)[0])
        reused = [got["compute.hits"], got["render.hits"]]
        compiled = [got["compute.misses"], got["render.misses"]]
        ok = same and (not any(compiled) and all(reused) if hits else not any(reused) and all(compiled))
        if against:
            ok = ok and records(reference)[0] == against
        wrong += not ok
        kept, size = records(cache)
        print(f"{'ok  ' if ok else 'FAIL'} {title:34} {(name or 'same')[:8]:9} from cache {reused[0]:3.0f} + {reused[1]:.0f}, "
              f"compiled {compiled[0]:3.0f} + {compiled[1]:.0f}, first dispatch {got['compute.first_ms']:7.2f} ms, "
              f"programs {'as compiled afresh' if same else 'DIFFER'}, {len(kept)} records {size} bytes", flush=True)
        return records(reference)[0]

    first = step("installed", False)
    step("started again", True, first, build=False)
    with tree.edited("a test"):
        step("updated a test only", True, first)
    with tree.edited("the compute compiler"), tree.edited("the graphics compiler"):
        step("updated the shader compiler", False)
    step("went back to the first library", True, first)
    print(f"5 runs, {wrong} wrong (compute + render)")
    return bool(wrong)


# Every setting by which the environment changes what the linked Mesa compiles, with a value that does.
SETTINGS = {"FD_DEV_FEATURES": "has_early_preamble=0", "GCM": "1", "MESA_SPIRV_FORCE_UNSTRUCTURED": "1",
            "IR3_SHADER_DEBUG": "nopreamble", "NIR_DEBUG": "nir"}


def settings(tree, work):
    app, wrong = Application(tree, work), 0
    app.update()
    plain = app.run(work / "full")
    for name, value in SETTINGS.items():
        got = app.run(work / "full", **{name: value})
        app.run(work / name, **{name: value})
        after = app.run(work / name)  # an ordinary process that follows on the same cache
        ok = not got["compute.hits"] and not got["render.hits"] and not after["compute.hits"] and after["programs"] == plain["programs"]
        wrong += not ok
        print(f"{'ok  ' if ok else 'FAIL'} {name + '=' + value:36} took {got['compute.hits']:.0f} + {got['render.hits']:.0f} programs made without it; "
              f"an ordinary process after it took {after['compute.hits']:.0f} + {after['render.hits']:.0f} made with it"
              f"{'' if after['programs'] == plain['programs'] else ' AND DRAWS WITH OTHER CODE'}")
    print(f"{len(SETTINGS)} settings, {wrong} wrong")
    return bool(wrong)


def samples(tree, work, count):
    app = Application(tree, work)
    app.update()
    app.run(work / "full")
    app.run(work / "warm-up")
    keys = ("compute.first_ms", "compute.all_ms", "render.all_ms")
    for title, folder in (("empty cache", lambda i: work / f"empty-{i}"), ("full cache", lambda i: work / "full")):
        runs = [app.run(folder(i)) for i in range(count)]
        for key in keys:
            values = sorted(run[key] for run in runs)
            print(f"{title:12} {key:18} n={count} min {values[0]:.2f} median {statistics.median(values):.2f} "
                  f"p95 {values[int(.95 * (count - 1))]:.2f} max {values[-1]:.2f}")
    content, size = records(work / "full")
    print(f"{len(content)} records, {size} bytes")


if __name__ == "__main__":
    mode = sys.argv[2:]
    if len(sys.argv) < 2 or not (not mode or mode == ["--settings"] or mode[0] == "--samples" and len(mode) == 2):
        sys.exit(__doc__)
    with tempfile.TemporaryDirectory(prefix="slim-cache-") as folder:
        run = [updates] if not mode else [settings] if len(mode) == 1 else [samples, int(mode[1])]
        sys.exit(run[0](Tree(sys.argv[1]), Path(folder), *run[1:]))
