# SPDX-License-Identifier: MIT
"""Check the synthetic copy on both paths compiled by air-writable-storage."""

import operator
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


def check_isa(directory):
    observed = set()
    mixed = False
    for path in directory.glob("*.isa"):
        isa = path.read_text()
        counts = {op: isa.count(op) for op in ("atomic.g.and", "atomic.g.or", "stg.u8", "stg.u16")}
        assert counts["atomic.g.and"] == counts["atomic.g.or"] == 0
        if "label=narrow_update" in isa:
            assert counts["stg.u8"] == 1 and "stg.u32" in isa and "ldg.u8" in isa
            mixed = True
            continue
        cached = "isam.v.base1 (u16)" in isa
        print("narrow_copy", "cached" if cached else "streaming", counts)
        assert counts["stg.u8"] == counts["stg.u16"] == 1
        assert "ldg.u8" in isa and (cached or "ldg.u16" in isa)
        observed.add(cached)
    assert mixed and observed == {True, False}


BINARY = {"iadd": operator.add, "iand": operator.and_, "ishl": operator.lshift,
          "ushr": operator.rshift, "ult": operator.lt, "uge": operator.ge,
          "usub_sat": lambda a, b: max(a - b, 0)}


def run_lane(body, lane, cached, memory, lengths):
    # Replay just this straight-line kernel's lowered NIR. The packet mock
    # checks the actual arguments but doesn't execute the shader. Keep only
    # the x component of invocation vectors. Model IOVAs as slot << 32.
    values, bits = {}, {}
    active = [True]
    for line in body:
        line = line.partition("//")[0].strip()
        if not line or line.startswith("block "):
            continue
        if line.startswith("if "):
            active.append(active[-1] and bool(values[line.split()[1]]))
            continue
        if line == "} else {":
            active[-1] = active[-2] and not active[-1]
            continue
        if line == "}":
            active.pop()
            continue
        if not active[-1]:
            continue

        lhs, _, rhs = line.partition(" = ")
        if not rhs:
            rhs = line
        op = rhs.split()[0]
        refs = re.findall(r"(%\d+)(?:\.([xyzw]+))?", rhs)
        args = []
        for ref, swizzle in refs:
            if op == "phi" and ref not in values:
                continue  # Only the executed predecessor has a value.
            arg = values[ref]
            if swizzle == "z":
                arg = arg[2]
            elif swizzle == "xy":
                arg = arg[:2]
            else:
                assert swizzle in ("", "x")
            args.append(arg)
        if op == "@store_global":
            value, address = args
            slot, offset = divmod(address, 1 << 32)
            width = bits[refs[0][0]] // 8
            assert slot in (5, 7) and offset + width <= lengths[slot]
            memory[slot][offset:offset + width] = value.to_bytes(width, "little")
            continue

        size, dst = lhs.split()
        bits[dst] = int(size.split("x")[0])
        if op == "load_const":
            value = int(re.search(r"0x[0-9a-f]+", rhs)[0], 16)
        elif op in BINARY:
            value = BINARY[op](*args)
        elif op == "bcsel":
            value = args[1] if args[0] else args[2]
        elif op in ("mov", "phi", "vec3", "u2u8", "u2u16", "u2u32", "u2u64"):
            value = args[0]
        elif op == "@load_workgroup_id":
            value = 0
        elif op == "@load_local_invocation_id":
            value = lane
        elif op == "@load_ubo":
            slot, remainder = divmod(args[1], 16)
            assert args[0] == 3 and not remainder
            value = (0, 0 if cached and slot == 3 else slot, lengths[slot], 0)
        elif op == "pack_64_2x32":
            value = args[0][0] | (args[0][1] << 32)
        elif op == "@bindless_resource_ir3":
            assert cached and args == [0]
            value = 3
        elif op in ("@load_global", "@load_ssbo"):
            slot, offset = args if op == "@load_ssbo" else divmod(args[0], 1 << 32)
            width = bits[dst] // 8
            assert slot in (1, 3) and offset + width <= lengths[slot]
            value = int.from_bytes(memory[slot][offset:offset + width], "little")
        else:
            raise AssertionError(line)
        values[dst] = value if isinstance(value, tuple) else value & ((1 << bits[dst]) - 1)
    assert active == [True]


def check_copy(body, cached):
    # Adjacent bytes/halves, odd tails, a straddling halfword, and views
    # shorter than a word. Sentinels follow the ends of the output views.
    for sizes in [(4, 4, 4, 4), (3, 5, 4, 8), (4, 6, 4, 8), (4, 8, 3, 5),
                  (4, 8, 1, 2), (1, 2, 4, 8), (1, 1, 4, 8)]:
        lengths = dict(zip((1, 3, 5, 7), sizes))
        if cached and lengths[3] < 4:
            continue
        sentinel = b"\xcc" * 12
        memory = {1: bytes.fromhex("9125f762"), 3: bytes.fromhex("8f4201d3c984baff"),
                  5: bytearray(sentinel), 7: bytearray(sentinel)}
        for lane in (3, 0, 2, 1):
            run_lane(body, lane, cached, memory, lengths)
        for src, dst, width in [(1, 5, 1), (3, 7, 2)]:
            written = lengths[dst] // width * width
            copied = min(written, lengths[src] // width * width)
            expected = memory[src][:copied] + bytes(written - copied) + sentinel[written:]
            assert memory[dst] == expected, (cached, sizes, dst, memory[dst], expected)


def main(directory):
    air = directory / "copy.air"
    subprocess.run(["xcrun", "-sdk", "macosx", "metal", "-x", "ir", "-c", "-Xclang",
                    "-opaque-pointers", "-Wno-override-module", Path(__file__).with_suffix(".ll"),
                    "-o", air], check=True)
    cmd = [sys.argv[1], "air-narrow-storage", air]
    if os.environ.get("PIANO_TEST_NO_DISASSEMBLY"):
        subprocess.run(cmd, check=True)
        return
    env = dict(os.environ, PIANO_DIRECT_SHADER_CACHE="0", IR3_SHADER_DEBUG="disasm",
               PIANO_DIRECT_DUMP_ISA=str(directory))
    result = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if result.returncode:
        sys.exit(result.stdout[-1000:])
    check_isa(directory)
    observed = set()
    for shader in result.stdout.replace("MESA: info: ", "").split("shader: MESA_SHADER_COMPUTE")[1:]:
        # The copy uses descriptors exclusively. Take the first NIR stage
        # after Direct storage lowering, before ir3 rewrites the operations.
        if "piano_direct_air_storage" not in shader or "piano_direct_air_roots" in shader:
            continue
        if "flrp_lowered: true" in shader:
            continue
        body = shader.split("impl main {", 1)[1].split("\n}", 1)[0]
        cached = "@load_ssbo" in body
        check_copy(body.splitlines(), cached)
        observed.add(cached)
    assert observed == {True, False}


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as root:
        main(Path(root).resolve())
