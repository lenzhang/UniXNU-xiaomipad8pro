# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile and exercise the frontend's real shared-event mach-port blocks.

The series is applied exactly as source/relink-plugin.sh applies it. The event,
device-creation and command-buffer methods are then spliced into a small host
bridge, so the check covers production code without a built NAM or a tablet.
On the pre-0151 series both selectors are missing: the known-positive failure.
With 0151, a mach-port round trip returns the same event and timeline, a command
buffer signal releases CPU waits and listeners, foreign ports refuse once,
10,000 round trips with caller deallocation leave the process's port-right
counts unchanged, and 70,000 calls without deallocation retain at most one
send right.
"""
import os
from pathlib import Path
import platform
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[5]
NAM = ROOT / "tooling/metal/nam-ssbo-range"
HERE = NAM / "host/sharedevent"
FRONTEND = NAM / "source/build/c179-frontend-inputs/piano/tooling/metal/turnip-a830/frontend"
BASE = NAM / "source/build/c179-frontend-inputs/AdrenoMetal/NativeBridgeMetalFrontend.mm"


def run(command, **kwargs):
    return subprocess.run(command, capture_output=True, text=True, timeout=300, **kwargs)


def checked(command, **kwargs):
    result = run(command, **kwargs)
    if result.returncode:
        raise AssertionError(f"command failed ({result.returncode}): {command!r}\n"
                             f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}")
    return result


def patched_frontend(work):
    target = work / "frontend.mm"
    env = {key: value for key, value in os.environ.items() if key != "NMB_FRAME_ROWS"}
    checked(["python3", "-B", str(FRONTEND / "piano-frontend-patch.py"), str(BASE), str(target)], env=env)
    for patch in sorted(FRONTEND.glob("*.patch")):
        with patch.open("rb") as source:
            checked(["/usr/bin/patch", "-f", "-s", "-F", "0", "-V", "never", "-r", "/dev/null", str(target)],
                    stdin=source, env={**env, "LC_ALL": "C"})
    return target.read_text()


def block(source, start, end):
    if start not in source or end not in source:
        raise AssertionError(f"production block marker changed: {start!r} / {end!r}")
    begin = source.index(start)
    return source[begin:source.index(end, begin)]


def main():
    with tempfile.TemporaryDirectory(prefix="nam-sharedevent-machport-") as temporary:
        work = Path(temporary).resolve()
        source = patched_frontend(work)
        replacements = {
            "// @PRODUCTION_EVENTS@": block(source, "@interface NBEvent : NBObject", "@interface NBFence : NBObject"),
            "// @PRODUCTION_DEVICE_METHODS@": block(source, "- (id<MTLEvent>)newEvent {", "- (id<MTLFence>)newFence {"),
            "// @PRODUCTION_COMMAND_METHODS@": block(
                source,
                "- (void)event:(id<MTLEvent>)event value:(uint64_t)value signal:(bool)signal {",
                "static void runCommandBufferHandlers",
            ),
        }
        fixture = (HERE / "shared_event_host.mm").read_text()
        for marker, production in replacements.items():
            if fixture.count(marker) != 1:
                raise AssertionError(f"fixture marker is not unique: {marker}")
            fixture = fixture.replace(marker, production)
        generated = work / "shared-event-host.mm"
        executable = work / "test-sharedevent-machport-host"
        generated.write_text(fixture)
        arch = "arm64e" if platform.machine() == "arm64" else "x86_64"
        checked([
            "xcrun", "clang++", "-target", f"{arch}-apple-macos14.0", "-fobjc-arc", "-O1",
            "-std=c++17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
            str(generated), "-o", str(executable), "-framework", "Foundation", "-framework", "Metal",
            "-framework", "IOSurface",
        ])
        result = run([str(executable)])
        print(result.stdout, end="")
        print(result.stderr, end="")
        return result.returncode


if __name__ == "__main__":
    raise SystemExit(main())
