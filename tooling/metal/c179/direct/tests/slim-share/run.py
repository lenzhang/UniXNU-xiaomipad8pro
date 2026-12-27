#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Shared textures between two processes on the real frontend without an engine (no Mesa build needed).

Run with nice -n 19 python3 -B tooling/metal/c179/direct/tests/slim-share/run.py [CASE ...]. host.sh is the
same program on the whole bundle.
"""
from pathlib import Path
import subprocess as sp
import sys
import tempfile

here = Path(__file__).resolve().parent
direct = here.parents[1]
root = direct.parents[3]
engine = root / "tooling/metal/direct-a830"


def section(text, start, stop):
    at = text.index(start)
    return text[at:text.index(stop, at)]


with tempfile.TemporaryDirectory(prefix="share-") as tmp:
    out = Path(tmp)
    env = {"PATH": "/usr/bin:/bin", "TMPDIR": tmp, "HOME": tmp}
    sp.run(["python3", "-B", direct / "extract-source-compiler.py",
            direct.parent / "adapter/NativeBridgeMetalFrontend.mm", out / "DirectSourceCompiler.inc"],
           env=env, check=True)
    timing = (engine / "GpuTiming.cpp").read_text()
    compute = (engine / "engine.cpp").read_text()
    (out / "clock.inc").write_text(
        section(compute, "unsigned piano::a830::compute_window_depth()", "namespace piano::a830::detail") +
        "namespace piano::a830::detail::timing {\n" +
        section(timing, "uint64_t counter_delta(", "static IOReturn query_clock") +
        section(timing, "double correlated_seconds(", "static thread_local") +
        section(compute, "std::optional<SubmissionTimes> timestamps(", "} // namespace detail::timing") + "}\n")
    cxx = ["clang++", "-std=c++20", "-Wno-deprecated-declarations",
           "-Wno-objc-protocol-method-implementation", "-Wno-incomplete-implementation",
           "-Wno-nonnull", "-Wno-protocol", "-Wno-objc-protocol-property-synthesis", "-Wno-unguarded-availability-new",
           "-I", out, "-I", direct, "-I", engine, "-I", root / "tooling/metal/turnip-a830/frontend",
           "-I", root / "package/PianoA830/adreno830", "-I", root / "package/NativeGopDisplay"]
    sources = {"fixture": here / "fixture.mm", "share": here / "share.mm",
               "tex": engine / "tex/DirectTextureDescriptors.cpp"}
    jobs = [sp.Popen(cxx + (["-fobjc-arc", "-DSHARE_FIXTURE"] if path.suffix == ".mm" else []) +
                     ["-c", path, "-o", out / f"{name}.o"], env=env) for name, path in sources.items()]
    if any([job.wait() for job in jobs]):
        raise SystemExit("slim-share: a source does not compile")
    objects = [out / f"{name}.o" for name in sources]
    names = lambda flag, obj: set(sp.check_output(["nm", flag, obj], env=env, text=True).split())
    # What the frontend wants of the engine and no object here has ends the test when called.
    missing = names("-uj", objects[0]) - names("-Uj", objects[2])
    traps = out / "traps.cpp"
    with traps.open("w") as file:
        print("#include <cstdio>\n#include <cstdlib>", file=file)
        for i, name in enumerate(sorted(missing)):
            if name.startswith(("_piano_", "__ZN5piano", "__ZNK5piano")):
                print(f'void trap{i}() asm("{name}"); void trap{i}() {{ '
                      f'std::fputs("unexpected engine call {name}\\n", stderr); std::_Exit(3); }}', file=file)
    exe = out / "share"
    frameworks = [word for name in ("Foundation", "Metal", "IOSurface", "IOKit") for word in ("-framework", name)]
    sp.run(cxx + objects + [traps] + frameworks + ["-o", exe], env=env, check=True)
    raise SystemExit(sp.run([exe, *sys.argv[1:]], env=env | {"CFFIXED_USER_HOME": tmp}).returncode)
