#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the AIR CLI, validator and simulated queue without opening IOKit."""
import os
from pathlib import Path
import pwd
import shutil
import struct
import subprocess
import sys
import tempfile

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}


def run(args, *, env=None, success=True):
    result = subprocess.run(args, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            env=env, check=False)
    print(result.stdout, end="")
    if (result.returncode == 0) != success:
        raise SystemExit(f"unexpected exit {result.returncode} from {args[0]}")
    return result.stdout


def instructions(data):
    words = struct.unpack(f"<{len(data) // 4}I", data)
    assert words[0] == 0x07230203
    i = 5
    while i < len(words):
        length, opcode = words[i] >> 16, words[i] & 0xFFFF
        assert length and i + length <= len(words)
        yield opcode, words[i + 1:i + length]
        i += length


def compile_fixture(runner, validator, source, entry, local, shared, addressing):
    with tempfile.TemporaryDirectory(prefix="direct-air-") as work:
        output = Path(work) / "air.spv"
        env = dict(os.environ, TMPDIR=work)
        stdout = run([runner, "--compile", source, entry, *local, "--emit-spirv", output], env=env)
        whole = run([runner, "--compile", source, entry, *local, "--full-threadgroups"], env=env)
        assert "binary_bytes=" in whole
        assert f"addressing={addressing}" in stdout
        assert f"local={'x'.join(local)}" in stdout
        assert f"shared_bytes={shared} " in stdout
        run([validator, "--target-env", "vulkan1.2", output])
        module = list(instructions(output.read_bytes()))
        address_model = {"logical": 0, "physical64": 5348}[addressing]
        assert any(op == 14 and args[0] == address_model for op, args in module)
        if entry == "gb_horizon_half":
            # DenormPreserve, SignedZeroInfNanPreserve and RoundingModeRTE.
            modes = {args[1] for op, args in module if op == 16 and args[2:] == (16,)}
            assert {4459, 4461, 4462} <= modes
            halves = {args[0] for op, args in module if op == 22 and args[1] == 16}
            halves.update(args[0] for op, args in module if op == 23 and args[1] in halves)
            assert any(op == 129 and args[0] in halves for op, args in module)  # OpFAdd
            assert any(op == 12 and args[0] in halves and args[3] == 50
                       for op, args in module)  # GLSL.std.450 Fma
        if shared != "0":
            assert any(op == 224 for op, _ in module)
            assert any(op == 59 and args[2] == 4 for op, args in module)


def bench(runner, fixtures):
    stdout = run([runner, "--mock", "--silicon-verify", "--bench", "--iterations", "96", fixtures])
    for entry in ("vector_add", "matmul_tiled", "gaussian_blur", "parallel_reduce", "vector_triad"):
        assert f"verify kernel={entry} physical=64" in stdout
    assert stdout.count("result=mock-pm4-and-fence") == 5
    for depth in (1, 2, 4):
        assert (f"backend=direct-mock kernel=vector_add depth={depth} peak={depth} "
                "dispatches=96 busy=0 dispatch_per_sec=") in stdout
    assert "kernel=matmul_tiled depth=4 peak=4 dispatches=64" in stdout
    assert "kernel=vector_triad depth=4 peak=4 dispatches=128" in stdout
    for entry, dispatches in (("vector_add", 96), ("matmul_tiled", 64), ("vector_triad", 128)):
        assert (f"kernel={entry} depth=2 peak=2 dispatches={dispatches} "
                f"batch_size=8 submits={dispatches // 8} busy=0") in stdout
    assert "cache cycles=8192 hits=" in stdout
    assert "scope=mock client_fault_delta=0 client_suspend_delta=0 recovery_delta=0" in stdout
    assert "GFLOPS=" not in stdout and "GB_per_sec=" not in stdout


def refused(runner, valid):
    with tempfile.TemporaryDirectory(prefix="direct-air-refused-") as work:
        file = Path(work) / "broken.metallib"
        file.write_bytes(b"MTLB")
        for args in ((file, "vector_add", "64", "1", "1"),
                     (valid, "missing", "64", "1", "1"),
                     (valid, "vector_add", "1024", "1024", "1")):
            stdout = run([runner, "--compile", *args], success=False)
            assert stdout.strip() and "binary_bytes=" not in stdout


def _candidate_builds():
    repo = Path(__file__).resolve().parents[3]
    roots = [repo]
    git_common = subprocess.run(
        ["git", "-C", str(repo), "rev-parse", "--git-common-dir"], env=GIT_ENV,
        capture_output=True, text=True, check=False,
    )
    if git_common.returncode == 0:
        common_dir = Path(git_common.stdout.strip())
        if not common_dir.is_absolute():
            common_dir = (repo / common_dir).resolve()
        common_root = common_dir.parent
        if common_root not in roots:
            roots.append(common_root)
    user_home = Path(pwd.getpwuid(os.getuid()).pw_dir)
    for worktree in ("wt-land-check", "wt-nam-s37"):
        wt = user_home / "scratch" / worktree
        if wt not in roots:
            roots.append(wt)
    for root in roots:
        for arch in ("arm64", "arm64e"):
            yield root / "out/direct-a830" / arch


def _run_default_suite():
    validator = shutil.which("spirv-val")
    if not validator and Path("/opt/homebrew/bin/spirv-val").is_file():
        validator = "/opt/homebrew/bin/spirv-val"
    if not validator:
        print("SKIP: spirv-val not found in PATH or /opt/homebrew/bin")
        return

    required = (
        "piano-direct-metal-compute",
        "vector_add.air",
        "vector_add.metallib",
        "matmul_tiled.metallib",
        "gaussian_blur.metallib",
        "parallel_reduce.metallib",
        "phase2_textures.metallib",
        "gb71_compute.metallib",
    )
    explicit = os.environ.get("DIRECT_A830_BUILD")
    candidates = [Path(explicit)] if explicit else list(_candidate_builds())
    base = None
    for build in candidates:
        cand = build / "src/piano-direct-a830"
        if all((cand / name).is_file() for name in required):
            base = cand
            break
    if base is None:
        if explicit:
            raise SystemExit(f"FAIL: DIRECT_A830_BUILD lacks required AIR fixtures: {explicit}")
        print("SKIP: direct-a830 build with piano-direct-metal-compute and metallib fixtures not found")
        return

    here = Path(__file__).resolve().parent
    runner = str(base / "piano-direct-metal-compute")
    for name, x, y, z, shared in (
        ("vector_add", "64", "1", "1", "0"),
        ("matmul_tiled", "8", "8", "1", "32768"),
        ("gaussian_blur", "8", "8", "1", "0"),
        ("parallel_reduce", "64", "1", "1", "256"),
    ):
        compile_fixture(runner, validator, str(base / f"{name}.metallib"), name, [x, y, z], shared, "physical64")
    compile_fixture(runner, validator, str(base / "gb71_compute.metallib"),
                    "gb_horizon_half", ["16", "2", "1"], "0", "logical")
    compile_fixture(runner, validator, str(here / "kernels/vector_add.metal"),
                    "vector_add", ["128", "1", "1"], "0", "physical64")
    compile_fixture(runner, validator, str(base / "vector_add.air"),
                    "vector_triad", ["64", "1", "1"], "0", "physical64")
    generic = base / "generic_private.metallib"
    if generic.is_file():
        compile_fixture(runner, validator, str(generic), "generic_private", ["1", "1", "1"], "0", "physical64")
    for entry in ("phase2_sobel", "phase2_gaussian_sample", "phase2_feature_match",
                  "phase2_texture_uint", "phase2_texture_int"):
        compile_fixture(runner, validator, str(base / "phase2_textures.metallib"),
                        entry, ["8", "4", "1"], "0", "logical")
    refused(runner, str(base / "vector_add.metallib"))
    bench(runner, str(base))


if __name__ == "__main__":
    if len(sys.argv) == 1:
        _run_default_suite()
        sys.exit(0)
    action, *args = sys.argv[1:]
    if action == "compile":
        runner, validator, source, entry, x, y, z, shared, *model = args
        compile_fixture(runner, validator, source, entry, [x, y, z], shared,
                        model[0] if model else "physical64")
    elif action == "bench":
        bench(*args)
    elif action == "refused":
        refused(*args)
    else:
        raise SystemExit(f"unknown test action {action}")
