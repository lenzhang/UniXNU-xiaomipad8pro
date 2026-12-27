#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Reflection of the real frontend and AIR reader against Metal's own, on the host.

nice -n 19 python3 -B tooling/metal/c179/direct/tests/slim-reflection/run.py AIR_ARCHIVE [cost [METALLIB ...]]

AIR_ARCHIVE is what direct-a830/build-air.sh makes from NAMLibraryAir.rs for arm64 (its third argument).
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


if len(sys.argv) < 2 or not Path(sys.argv[1]).is_file():
    raise SystemExit(__doc__)
archive = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix="reflection-") as tmp:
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
    cxx = ["xcrun", "-sdk", "macosx", "clang++", "-std=c++20", "-O2" if "cost" in sys.argv else "-O0", "-Wno-deprecated-declarations",
           "-Wno-objc-protocol-method-implementation", "-Wno-incomplete-implementation",
           "-Wno-nonnull", "-Wno-protocol", "-Wno-objc-protocol-property-synthesis", "-Wno-unguarded-availability-new",
           "-I", out, "-I", direct, "-I", engine, "-I", root / "tooling/metal/turnip-a830/frontend",
           "-I", root / "package/PianoA830/adreno830", "-I", root / "package/NativeGopDisplay"]
    sources = {"reflection": here / "reflection.mm", "tex": engine / "tex/DirectTextureDescriptors.cpp"}
    metal = "xcrun -sdk macosx metal -std=metal3.1 "
    jobs = [sp.Popen(["sh", "-ec", script, here], env=env, cwd=out) for script in (
        "".join(f'{metal} -c "$0"/{name}.metal -o {name}.air; xcrun -sdk macosx metallib {name}.air -o {name}.metallib;'
                for name in ("arguments", "linked")),
        f'{metal} -DLIBRARY -dynamiclib -install_name @executable_path/libtone.metallib "$0"/dynamic.metal -o libtone.metallib;'
        f'{metal} "$0"/dynamic.metal -L . -ltone -o preloaded.metallib')]
    jobs += [sp.Popen(cxx + (["-fobjc-arc"] if path.suffix == ".mm" else []) + ["-c", path, "-o", out / f"{name}.o"], env=env)
             for name, path in sources.items()]
    if any([job.wait() for job in jobs]):
        raise SystemExit("slim-reflection: a source does not compile")
    objects = [out / f"{name}.o" for name in sources]

    names = lambda flag, obj: set(sp.check_output(["xcrun", "nm", flag, obj], env=env, text=True).split())
    # What the frontend wants of the engine and neither the archive nor an object here has ends the test when called.
    missing = {name for name in names("-uj", objects[0]) - names("-Uj", objects[1])
               if not name.startswith(("_piano_nam_air_", "_piano_argument_", "_piano_air_"))}
    traps = out / "traps.cpp"
    with traps.open("w") as file:
        print("#include <cstdio>\n#include <cstdlib>", file=file)
        for i, name in enumerate(sorted(missing)):
            if name.startswith(("_piano_", "__ZN5piano", "__ZNK5piano")):
                print(f'void trap{i}() asm("{name}"); void trap{i}() {{ '
                      f'std::fputs("unexpected engine call {name}\\n", stderr); std::_Exit(3); }}', file=file)
    exe = out / "reflection"
    frameworks = [word for name in ("Foundation", "Metal", "IOSurface", "IOKit", "Security", "CoreFoundation")
                  for word in ("-framework", name)]
    sp.run(cxx + objects + [traps, archive] + frameworks + ["-o", exe], env=env, check=True)
    raise SystemExit(sp.run([exe, *(out / f"{name}.metallib" for name in ("arguments", "linked", "libtone", "preloaded")),
                             *sys.argv[2:]], env=env).returncode)
