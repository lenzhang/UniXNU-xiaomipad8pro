#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""What a command buffer holds, on the real frontend without an engine (no Mesa build needed).

Run with nice -n 19 python3 -B tooling/metal/c179/direct/tests/slim-life/run.py [--tsan | --cost]. host.sh
runs public Metal calls on the whole bundle.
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


with tempfile.TemporaryDirectory(prefix="life-") as tmp:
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
    # -O2 as relink-plugin.sh builds it: ARC hands autoreleased objects over differently without.
    cxx = ["clang++", "-std=c++20", "-O2", "-fobjc-arc", "-Wno-deprecated-declarations",
           "-Wno-objc-protocol-method-implementation", "-Wno-incomplete-implementation",
           "-Wno-nonnull", "-Wno-protocol", "-Wno-objc-protocol-property-synthesis", "-Wno-unguarded-availability-new",
           "-I", out, "-I", direct, "-I", engine, "-I", root / "tooling/metal/turnip-a830/frontend",
           "-I", root / "package/PianoA830/adreno830", "-I", root / "package/NativeGopDisplay"]
    if "--tsan" in sys.argv:
        cxx += ["-fsanitize=thread", "-g1"]
    obj = out / "life.o"
    sp.run(cxx + ["-c", here / "life.mm", "-o", obj], env=env, check=True)
    # What the frontend wants of the engine ends the test when called.
    imports = sp.check_output(["nm", "-uj", obj], env=env, text=True).splitlines()
    traps = out / "traps.cpp"
    with traps.open("w") as file:
        print("#include <cstdio>\n#include <cstdlib>", file=file)
        for i, name in enumerate(imports):
            if name.startswith(("_piano_", "__ZN5piano", "__ZNK5piano")):
                print(f'void trap{i}() asm("{name}"); void trap{i}() {{ '
                      f'std::fputs("unexpected engine call {name}\\n", stderr); std::_Exit(2); }}', file=file)
    exe = out / "life"
    frameworks = [word for name in ("Foundation", "Metal", "IOSurface", "IOKit") for word in ("-framework", name)]
    sp.run(cxx + [obj, traps, *frameworks, "-o", exe], env=env, check=True)
    raise SystemExit(sp.run([exe, *sys.argv[1:]], env=env).returncode)
