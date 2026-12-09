# SPDX-License-Identifier: GPL-2.0-or-later
"""Known-positive guard for NBComputeEncoder's explicit-imageblock selector.

The unpatched frontend must not respond to setImageblockWidth:height:. The fixed
frontend and bridge must forward the raw sizes to ComputeCommandEncoder, preserve
Metal's normalization rules and log an Invalid refusal once with both values.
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
HERE = NAM / "host/imageblock"
FRONTEND = NAM / "source/build/c179-frontend-inputs/piano/tooling/metal/turnip-a830/frontend"
BASE = NAM / "source/build/c179-frontend-inputs/AdrenoMetal/NativeBridgeMetalFrontend.mm"
ADAPTER = NAM / "source/work/adapter"
FIX = NAM / "source/bridge-inputs/patches/compute-imageblock-size-installed.patch"
FRONTEND_FIX = "0153-frontend-compute-imageblock-size.patch"
EXPORT = 'extern "C" bool nmb_compute_set_imageblock_size(NmbEncoder *,uint64_t,uint64_t);'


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


def frontend(work, fixed):
    target = work / "frontend.mm"
    env = {key: value for key, value in os.environ.items() if key != "NMB_FRAME_ROWS"}
    checked(["python3", "-B", str(FRONTEND / "piano-frontend-patch.py"), str(BASE), str(target)], env=env)
    for patch in sorted(FRONTEND.glob("*.patch")):
        if fixed or patch.name != FRONTEND_FIX:
            apply(patch, target)
    source = target.read_text()
    method = ""
    if fixed:
        begin = source.index("- (void)setImageblockWidth:(NSUInteger)width height:(NSUInteger)height",
                             source.index("@implementation NBComputeEncoder"))
        method = source[begin:source.index("- (void)dispatch:", begin)]
    fixture = (HERE / "imageblock_frontend_host.mm").read_text()
    fixture = fixture.replace("// @PRODUCTION_IMAGEBLOCK_EXPORT@", EXPORT if fixed else "")
    return fixture.replace("// @PRODUCTION_IMAGEBLOCK_METHOD@", method)


def bridge(work, fixed):
    shutil.copytree(ADAPTER, work / "adapter")
    source = work / "adapter/bridge/NativeMetalObjects.rs"
    production = ""
    if fixed:
        apply(FIX, source)
        text = source.read_text()
        begin = text.index('#[unsafe(no_mangle)]\npub extern "C" fn nmb_compute_set_imageblock_size')
        end = text.index('#[unsafe(no_mangle)]', begin + 24)
        production = text[begin:end]
    fixture = (HERE / "imageblock_bridge_host.rs").read_text()
    return fixture.replace("// @PRODUCTION_IMAGEBLOCK_EXPORT@", production)


def rustc():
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
    with tempfile.TemporaryDirectory(prefix=f"nam-imageblock-{'after' if fixed else 'before'}-", dir=root) as temporary:
        work = Path(temporary)
        rust = work / "imageblock.rs"
        objc = work / "imageblock.mm"
        rust.write_text(bridge(work, fixed))
        objc.write_text(frontend(work, fixed))
        library = work / "libimageblock.a"
        executable = work / "imageblock-test"
        checked([rustc(), "--edition=2024", "--crate-type=staticlib", str(rust), "-o", str(library)])
        checked(["xcrun", "clang++", "-fobjc-arc", "-O1", "-std=c++17", "-Wno-unused-function",
                 str(objc), str(library), "-o", str(executable), "-framework", "Foundation"])
        return run([str(executable)])


def main():
    with tempfile.TemporaryDirectory(prefix="nam-compute-imageblock-") as temporary:
        before = variant(temporary, False)
        print("BEFORE stdout:\n" + before.stdout + "BEFORE stderr:\n" + before.stderr, end="")
        if before.returncode == 0 or "missing=1" not in before.stdout:
            print("FAIL: the base unexpectedly answers setImageblockWidth:height:")
            return 1
        print("FAIL-BEFORE: NBComputeEncoder setImageblockWidth:height: missing=1")
        if not FIX.is_file() or not (FRONTEND / FRONTEND_FIX).is_file():
            print("RESULT FAIL: the compute imageblock fix patches are absent")
            return 1
        after = variant(temporary, True)
        print("AFTER stdout:\n" + after.stdout + "AFTER stderr:\n" + after.stderr, end="")
        if after.returncode or "PASS selector=1 calls=5" not in after.stdout:
            print("RESULT FAIL: fixed compute imageblock selector/export")
            return 1
        print("PASS-AFTER: ComputeCall::ImageblockSize(32,32), 16x32, 0x5->1x1, 17x32->32x32")
        print("PASS-AFTER: Invalid 64x64 logged once with both values; prior extent unchanged")
        print("RESULT PASS: ordinary compute imageblock selector reaches the runtime")
        return 0


if __name__ == "__main__":
    raise SystemExit(main())
