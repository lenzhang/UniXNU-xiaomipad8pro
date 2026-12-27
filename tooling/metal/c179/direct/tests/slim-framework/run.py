#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""A command buffer's transitions and handlers, on this Mac's Metal and on the real frontend (no Mesa build needed).

Run with nice -n 19 python3 -B tooling/metal/c179/direct/tests/slim-framework/run.py [CASE ...]. Each case is a process.
"""
from pathlib import Path
import subprocess as sp
import sys
import tempfile
import time

here = Path(__file__).resolve().parent
direct = here.parents[1]
root = direct.parents[3]
engine = root / "tooling/metal/direct-a830"
LIMIT = 20   # seconds, for all cases together: the longest works for 3


def section(text, start, stop):
    at = text.index(start)
    return text[at:text.index(stop, at)]


with tempfile.TemporaryDirectory(prefix="framework-") as tmp:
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
    cxx = ["clang++", "-std=c++20", "-O1", "-fobjc-arc", "-Wno-deprecated-declarations",
           "-Wno-objc-protocol-method-implementation", "-Wno-incomplete-implementation",
           "-Wno-nonnull", "-Wno-protocol", "-Wno-objc-protocol-property-synthesis", "-Wno-unguarded-availability-new",
           "-I", out, "-I", direct, "-I", engine, "-I", root / "tooling/metal/turnip-a830/frontend",
           "-I", root / "package/PianoA830/adreno830", "-I", root / "package/NativeGopDisplay"]
    obj = out / "framework.o"
    sp.run(cxx + ["-c", here / "framework.mm", "-o", obj], env=env, check=True)
    # What the frontend wants of the engine ends the test when called; a capture's frame mark says nothing here.
    imports = sp.check_output(["nm", "-uj", obj], env=env, text=True).splitlines()
    traps = out / "traps.cpp"
    with traps.open("w") as file:
        print("#include <cstdio>\n#include <cstdlib>", file=file)
        for i, name in enumerate(imports):
            if name.startswith(("_piano_", "__ZN5piano", "__ZNK5piano")):
                body = "" if "profile_frame" in name else \
                    f'std::fputs("unexpected engine call {name}\\n", stderr); std::_Exit(3);'
                print(f'void trap{i}() asm("{name}"); void trap{i}() {{ {body} }}', file=file)
    exe = out / "framework"
    frameworks = [word for name in ("Foundation", "Metal", "IOSurface", "IOKit") for word in ("-framework", name)]
    sp.run(cxx + [obj, traps] + frameworks + ["-o", exe], env=env, check=True)

    listed = [line.split() for line in sp.check_output([exe, "--list"], env=env, text=True).splitlines()]
    wanted = sys.argv[1:] or [name for name, _ in listed]
    if unknown := set(wanted) - {name for name, _ in listed}:
        raise SystemExit(f"slim-framework: no case {' '.join(sorted(unknown))}")
    runs = [(side, name) for name, kind in listed if name in wanted and name != "cost"
            for side in (["--reference"] if kind == "client" else []) + ["--direct"]]
    jobs = [(side, name, sp.Popen([exe, side, name], env=env, text=True, stdout=sp.PIPE, stderr=sp.STDOUT))
            for side, name in runs]
    end = time.monotonic() + LIMIT
    failed = 0
    for side, name, job in jobs:
        try:
            text = job.communicate(timeout=max(0.1, end - time.monotonic()))[0]
        except sp.TimeoutExpired:
            job.kill()
            text = job.communicate()[0] + "    hangs\n"
        failed += job.returncode != 0
        print(f"{'ok  ' if job.returncode == 0 else 'FAIL'} {side[2:]:9} {name}\n{text}", end="")
    if "cost" in wanted:   # alone, after the others
        print("cost\n" + sp.check_output([exe, "--direct", "cost"], env=env, text=True), end="")
    print(f"slim-framework: {len(jobs) - failed} of {len(jobs)} runs passed, 0 skipped")
    raise SystemExit(failed != 0)
