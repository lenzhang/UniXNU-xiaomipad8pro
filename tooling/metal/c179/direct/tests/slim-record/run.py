#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run with nice -n 19 python3 -B tooling/metal/c179/direct/tests/slim-record/run.py [checkout].

`checkout` is the tree whose recorder and replay are tested, by default this one."""
from pathlib import Path
import subprocess as sp
import sys
import tempfile

here = Path(__file__).resolve().parent
root = Path(sys.argv[1]).resolve() if sys.argv[1:] else here.parents[5]
direct = root / "tooling/metal/c179/direct"
engine = root / "tooling/metal/direct-a830"


def section(text, start, stop):
    at = text.index(start)
    return text[at:text.index(stop, at)]


with tempfile.TemporaryDirectory(prefix=".record-", dir=Path.cwd()) as tmp:
    out = Path(tmp)
    env = {"PATH": "/usr/bin:/bin", "TMPDIR": tmp, "HOME": tmp}
    sp.run(["python3", "-B", direct / "extract-source-compiler.py",
            direct.parent / "adapter/NativeBridgeMetalFrontend.mm", out / "DirectSourceCompiler.inc"],
           env=env, check=True)
    # Include the default compute window and host clock code without the packet emitter.
    timing = (engine / "GpuTiming.cpp").read_text()
    compute = (engine / "engine.cpp").read_text()
    (out / "clock.inc").write_text(
        section(compute, "unsigned piano::a830::compute_window_depth()", "namespace piano::a830::detail") +
        "namespace piano::a830::detail::timing {\n" +
        section(timing, "uint64_t counter_delta(", "static IOReturn query_clock") +
        section(timing, "double correlated_seconds(", "static thread_local") +
        section(compute, "std::optional<SubmissionTimes> timestamps(", "} // namespace detail::timing") + "}\n")
    cxx = ["clang++", "-std=c++20", "-fobjc-arc", "-Wno-deprecated-declarations",
           "-Wno-objc-protocol-method-implementation", "-Wno-incomplete-implementation",
           "-Wno-nonnull", "-Wno-protocol", "-Wno-objc-protocol-property-synthesis", "-Wno-unguarded-availability-new",
           "-I", out, "-I", direct, "-I", engine, "-I", root / "tooling/metal/turnip-a830/frontend",
           "-I", root / "package/PianoA830/adreno830", "-I", root / "package/NativeGopDisplay"]
    parts = {here / "record.mm": out / "main.o", engine / "tex/DirectTextureDescriptors.cpp": out / "tex.o"}
    for source, part in parts.items():
        sp.run(cxx + ["-c", source, "-o", part], env=env, check=True)
    obj = out / "record.o"
    sp.run(["clang++", "-r", "-nostdlib", *parts.values(), "-o", obj], env=env, check=True)
    # Link the complete frontend. Any call to the omitted native backend is a test failure.
    imports = sp.check_output(["nm", "-uj", obj], env=env, text=True).splitlines()
    traps = out / "traps.cpp"
    with traps.open("w") as file:
        print("#include <cstdio>\n#include <cstdlib>", file=file)
        for i, name in enumerate(imports):
            if name.startswith(("_IO", "_kIOSurface", "_piano_", "__ZN5piano", "__ZNK5piano")):
                print(f'void trap{i}() asm("{name}"); void trap{i}() {{ '
                      f'std::fputs("unexpected backend call {name}\\n", stderr); std::_Exit(2); }}', file=file)
    exe = out / "record"
    sp.run(cxx + [obj, traps, "-framework", "Foundation", "-framework", "Metal", "-o", exe],
           env=env, check=True)
    raise SystemExit(sp.run([exe], env=env | {"MallocScribble": "1"}).returncode)
