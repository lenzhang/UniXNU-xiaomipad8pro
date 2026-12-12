#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the AIR CLI, validator and simulated queue without opening IOKit."""
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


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
    with tempfile.TemporaryDirectory(dir=Path.cwd()) as work:
        output = Path(work) / "air.spv"
        env = dict(os.environ, TMPDIR=work)
        stdout = run([runner, "--compile", source, entry, *local, "--emit-spirv", output], env=env)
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
    with tempfile.TemporaryDirectory(dir=Path.cwd()) as work:
        file = Path(work) / "broken.metallib"
        file.write_bytes(b"MTLB")
        for args in ((file, "vector_add", "64", "1", "1"),
                     (valid, "missing", "64", "1", "1"),
                     (valid, "vector_add", "1024", "1024", "1")):
            stdout = run([runner, "--compile", *args], success=False)
            assert stdout.strip() and "binary_bytes=" not in stdout


if __name__ == "__main__":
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
