# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the real command-buffer markers and nmb_debug_marker on a host bridge.

The command buffer has an open render encoder. pushDebugGroup:/popDebugGroup and
insertDebugSignpost must succeed without a refusal or a transient blit encoder.
The pre-fix series is the known-positive: EncoderOpen and marker refusals.
"""
import json
import os
from pathlib import Path
import pwd
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[5]
NAM = ROOT / "tooling/metal/nam-ssbo-range"
HERE = NAM / "host/debugmarker"
FRONTEND = NAM / "source/build/c179-frontend-inputs/piano/tooling/metal/turnip-a830/frontend"
BASE = NAM / "source/build/c179-frontend-inputs/AdrenoMetal/NativeBridgeMetalFrontend.mm"
ADAPTER = NAM / "source/work/adapter"
FIX = NAM / "source/bridge-inputs/patches/command-buffer-debug-marker-installed.patch"
FRONTEND_FIX = "0152-frontend-command-buffer-signposts.patch"


def run(command, **kwargs):
    return subprocess.run(command, capture_output=True, text=True, timeout=300, **kwargs)


def checked(command, **kwargs):
    result = run(command, **kwargs)
    if result.returncode:
        raise AssertionError(f"command failed ({result.returncode}): {command!r}\n"
                             f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}")
    return result


def apply(patch, target):
    with patch.open("rb") as source:
        checked(["/usr/bin/patch", "-f", "-s", "-F", "0", "-V", "never", "-r", "/dev/null", str(target)],
                stdin=source, env={**os.environ, "LC_ALL": "C"})


def block(source, start, end, offset=0):
    begin = source.index(start, offset)
    return source[begin:source.index(end, begin)]


def frontend(work, fixed):
    target = work / "frontend.mm"
    env = {key: value for key, value in os.environ.items() if key != "NMB_FRAME_ROWS"}
    checked(["python3", "-B", str(FRONTEND / "piano-frontend-patch.py"), str(BASE), str(target)], env=env)
    for patch in sorted(FRONTEND.glob("*.patch")):
        if fixed or patch.name != FRONTEND_FIX:
            apply(patch, target)
    source = target.read_text()
    formatter = block(source, "static NSString *debugMarker", "@interface NBCommandBuffer")
    formatter = formatter.split("\n// SPDX-License-Identifier: MIT\n// NativeMetal PR #8.", 1)[0]
    implementation = source.index("@implementation NBCommandBuffer")
    methods = block(source, "- (void)debugMarker:(NSString *)text {",
                    "- (void)encodeCacheHintTag:", implementation)
    fixture = (HERE / "marker_frontend_host.mm").read_text()
    fixture = fixture.replace("// @PRODUCTION_DEBUG_FORMATTER@", formatter)
    return fixture.replace("// @PRODUCTION_COMMAND_MARKERS@", methods)


def bridge(work, fixed):
    shutil.copytree(ADAPTER, work / "adapter")
    source = work / "adapter/bridge/NativeMetalObjects.rs"
    if fixed:
        apply(FIX, source)
    text = source.read_text()
    production = block(text, "#[unsafe(no_mangle)]\npub extern \"C\" fn nmb_debug_marker",
                       "#[unsafe(no_mangle)]\npub extern \"C\" fn nmb_compute_encoder_new")
    fixture = (HERE / "marker_bridge_host.rs").read_text()
    return fixture.replace("// @PRODUCTION_DEBUG_MARKER@", production)


def rustc():
    # The self-test runner empties HOME: bypass the rustup shim, which then has no default.
    toolchain = json.loads((NAM / "source/bridge-inputs/bridge-manifest.json").read_text())["rust_toolchain"]
    homes = [os.environ.get("RUSTUP_HOME"), Path.home() / ".rustup",
             Path(pwd.getpwuid(os.getuid()).pw_dir) / ".rustup"]
    for home in homes:
        found = sorted(Path(home).glob(f"toolchains/{toolchain}*/bin/rustc")) if home and Path(home).is_dir() else []
        if found:
            return str(found[0])
    found = shutil.which("rustc")
    if found:
        return found
    candidate = Path(pwd.getpwuid(os.getuid()).pw_dir) / ".cargo/bin/rustc"
    if candidate.is_file():
        return str(candidate)
    raise AssertionError("rustc is required for the production bridge guard")


def variant(root, fixed):
    with tempfile.TemporaryDirectory(prefix=f"nam-marker-{'after' if fixed else 'before'}-", dir=root) as temporary:
        work = Path(temporary)
        rust = work / "marker.rs"
        objc = work / "marker.mm"
        rust.write_text(bridge(work, fixed))
        objc.write_text(frontend(work, fixed))
        library = work / "libmarker.a"
        executable = work / "marker-test"
        checked([rustc(), "--edition=2024", "--crate-type=staticlib", str(rust), "-o", str(library)])
        checked(["xcrun", "clang++", "-fobjc-arc", "-O1", "-std=c++17", "-Wno-unused-function",
                 str(objc), str(library), "-o", str(executable), "-framework", "Foundation"])
        return run([str(executable)])


def main():
    with tempfile.TemporaryDirectory(prefix="nam-command-markers-") as temporary:
        before = variant(temporary, False)
        print("BEFORE stdout:\n" + before.stdout + "BEFORE stderr:\n" + before.stderr, end="")
        known = (before.returncode != 0 and "EncoderOpen" in before.stderr
                 and "command buffer marker refused" in before.stderr)
        if not known:
            print("FAIL: the pre-fix guard did not show EncoderOpen and a command-buffer marker refusal")
            return 1
        if not FIX.is_file() or not (FRONTEND / FRONTEND_FIX).is_file():
            print("RESULT FAIL: the command-buffer marker fix patches are absent")
            return 1
        after = variant(temporary, True)
        print("AFTER stdout:\n" + after.stdout + "AFTER stderr:\n" + after.stderr, end="")
        if after.returncode or "PASS calls=3" not in after.stdout:
            print("RESULT FAIL: fixed command-buffer markers")
            return 1
        print("RESULT PASS: three markers, open render encoder, no refusal and no blit")
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
