#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Which edits make a cached shader stale? build.sh names the compiler that a cached shader came from
(PIANO_DIRECT_BUILD_TAG, part of every key). This makes real edits in a source tree, one at a time, runs the real
build.sh as far as that name and checks it: the same after an edit that leaves the compiler's code alone, another one
after an edit that does not. Each edit is undone afterwards.

    git archive HEAD tooling package/PianoA830 | tar -x -C TREE    # an export of its own: it is edited and built in
    tests/slim-cache/identity.py TREE [CASE ...]                   # default: every case; --list names them

DIRECT_A830_ARCH, DIRECT_A830_MESA_GIT, DIRECT_A830_TRANSLATOR_GIT, JOBS and CARGO_BUILD_JOBS act as in build.sh.
The cases of the translator build it again (minutes); --quick leaves them out.
"""
from pathlib import Path
import contextlib
import os
import re
import subprocess
import sys
import time

E = "tooling/metal/direct-a830/"
SAME, OTHER = "same", "other"
END = None  # append to the file


def last(folder, name="*.patch"):
    """The patch of FOLDER, of that name, that build.sh applies last."""
    return lambda tree: max((tree / E / folder).glob(name)).relative_to(tree).as_posix()


# name: (expected name, file, text, replacement). A `same` edit is one that a build must not empty the cache for.
CASES = {
    "nothing": (SAME, None, "", ""),
    "a test": (SAME, E + "render/DirectRenderTests.cpp", END, "\n// another case\nstatic const int slim_cache_probe = 1;\n"),
    "a new test file": (SAME, E + "tests/slim-cache/probe.cpp", END, "int main() {}\n"),
    "a comment in the compiler": (SAME, E + "compiler.c", END, "\n/* a remark */\n"),
    "the text above a Mesa patch": (SAME, last("mesa-ir3"), "Subject: ", "Subject: again, "),
    "the engine's packets": (SAME, E + "pm4.cpp", END, "\nnamespace piano::a830 { int slim_cache_probe() { return 1; } }\n"),
    "the engine": (SAME, E + "engine.cpp", END, "\nnamespace piano::a830 { int slim_cache_probe() { return 1; } }\n"),
    "the build recipe": (SAME, E + "build.sh", "set -euo pipefail\n", "set -euo pipefail\n# a remark\n"),
    "the compute compiler": (OTHER, E + "compiler.c", ".limit = 64, .expensive_alu_ok = true",
                             ".limit = 65, .expensive_alu_ok = true"),
    "a pass in a header": (OTHER, E + "tile_shuffle.h", END,
                           "\nint slim_cache_probe(int x);\nint slim_cache_probe(int x) { return x + 1; }\n"),
    "the graphics compiler": (OTHER, E + "gfx/DirectGraphicsCompiler.c", END,
                              "\nint slim_cache_probe(int x);\nint slim_cache_probe(int x) { return x + 1; }\n"),
    "the ray query pass": (OTHER, E + "rt/ray_query.c", END,
                           "\nint slim_cache_probe(int x);\nint slim_cache_probe(int x) { return x + 1; }\n"),
    "the shader ABI": (OTHER, E + "gfx/DirectGraphicsCompiler.h", "GFX_LINEAR_SLOT = GFX_ID_SLOT + 2",
                       "GFX_LINEAR_SLOT = GFX_ID_SLOT + 1"),
    "the target": (OTHER, "package/PianoA830/board/PianoGpuInputs.h", "PIANO_GPU_CHIP_ID 0x44050001u",
                   "PIANO_GPU_CHIP_ID 0x44050002u"),
    "a Mesa patch, a device feature in a generated table": (
        OTHER, last("mesa-ir3", "0039-*"), "+        double_pvtmem_size_quirk = True", "+        double_pvtmem_size_quirk = False"),
    "a NIR patch": (OTHER, last("mesa-ir3", "0028-*"), "replacement = op == nir_op_umax",
                    "replacement = op == nir_op_umin"),
    "an ir3 patch": (OTHER, last("mesa-ir3", "0034-*"),
                     "create_immed_typed_shared(&ctx->build, 1, TYPE_U16", "create_immed_typed_shared(&ctx->build, 3, TYPE_U16"),
    "a compiler option": (OTHER, E + "meson.build", "  link_with : [libfreedreno_ir3, libfreedreno_layout],\n  cpp_args",
                          "  link_with : [libfreedreno_ir3, libfreedreno_layout],\n  c_args : ['-ffast-math'],\n  cpp_args"),
    "what the engine asks of the graphics compiler": (
        OTHER, E + "gfx/DirectGraphicsPipeline.cpp", "std::max(1u, options.amplification_max)", "std::max(2u, options.amplification_max)"),
    "how constants reach the translator": (OTHER, E + "AirInput.hpp", "values.reserve(constants.size());",
                                           "values.reserve(constants.size() + 1);"),
    "a stored render record": (OTHER, E + "render/DirectRenderCache.cpp", "constexpr uint32_t artifact_version = ",
                               "constexpr uint32_t artifact_version = 100 + "),
    "a stored compute record": (OTHER, E + "cache/ComputeArtifact.hpp", "append(bytes, spirv);", "append(bytes, spirv.first(1));"),
    # The translator (minutes).
    "a test of the translator": (SAME, E + "air/0062-tests-specialized-function-handles.patch",
                                 '.expect("library")', '.expect("a library")'),
    "the metadata entry points": (SAME, "tooling/metal/c179/direct/NAMLibraryAir.rs", END,
                                  '\n#[unsafe(no_mangle)]\nextern "C" fn slim_cache_probe() -> u32 { 1 }\n'),
    "the last translator patch": (OTHER, E + "air/0078-translator-slotted-handle-tables.patch",
                                  "+            let last = fb.binary(BinOp::ISub, count, one)?;",
                                  "+            let last = fb.binary(BinOp::IAdd, count, one)?;"),
}
SLOW = ("a test of the translator", "the metadata entry points", "the last translator patch")


class Tree:
    def __init__(self, root):
        self.root = Path(root).resolve()
        self.script = self.root / E / "build.sh"
        self.arch = os.environ.get("DIRECT_A830_ARCH", "arm64e")
        self.build = self.root / "out/direct-a830" / self.arch
        self.tag_file = self.root / "out/direct-a830/mesa/src/piano-direct-a830/piano/DirectBuildTag.h"

    def ninja(self, *arguments):
        subprocess.run(["ninja", "-C", self.build, "-j", os.environ.get("JOBS", "4"), *arguments], check=True,
                       stdout=subprocess.DEVNULL)

    def name(self):
        """The compiler's name, by build.sh itself, cut where it goes on to build the product."""
        text = self.script.read_text()
        recipe = text[:text.index("\ntarget=piano-direct-a830\n")]
        ran = subprocess.run(["bash", "-c", recipe, self.script], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if ran.returncode:
            sys.exit(ran.stdout[-4000:] + "\nbuild.sh failed")
        return re.search(r'"([0-9a-f]{64})"', self.tag_file.read_text())[1]

    @contextlib.contextmanager
    def edited(self, case):
        _, file, text, replacement = CASES[case]
        if file is None:
            yield
            return
        path = self.root / (file(self.root) if callable(file) else file)
        before = path.read_bytes() if path.exists() else None
        old = (before or b"").decode()
        if text is not END and text not in old:
            sys.exit(f"{case}: {path} has no {text!r}")
        path.parent.mkdir(parents=True, exist_ok=True)
        try:
            path.write_text(old + replacement if text is END else old.replace(text, replacement, 1))
            yield
        finally:
            path.unlink() if before is None else path.write_bytes(before)


def main():
    arguments = [a for a in sys.argv[1:] if not a.startswith("--")]
    if "--list" in sys.argv:
        print("\n".join(CASES))
        return 0
    if not arguments:
        sys.exit(__doc__)
    cases = arguments[1:] or [c for c in CASES if "--quick" not in sys.argv or c not in SLOW]
    tree = Tree(arguments[0])
    original, wrong = tree.name(), 0
    print(f"{original[:16]}  the tree as it is", flush=True)
    for case in cases:
        start = time.monotonic()
        with tree.edited(case):
            name = tree.name()
        got = SAME if name == original else OTHER
        ok = got == CASES[case][0]
        wrong += not ok
        print(f"{name[:16]}  {'ok  ' if ok else 'FAIL'} {got:5} {time.monotonic() - start:5.0f} s  {case}", flush=True)
    restored = tree.name() == original
    print(f"{len(cases)} edits, {wrong} wrong; undone, the name is {'the first one again' if restored else 'ANOTHER ONE'}")
    return bool(wrong or not restored)


if __name__ == "__main__":
    sys.exit(main())
