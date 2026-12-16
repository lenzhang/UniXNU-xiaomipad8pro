# SPDX-License-Identifier: MIT
"""Check the synthetic copy on both paths compiled by air-writable-storage."""

import operator
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


SLOTS = (1, 3, 5, 7)
NULL_RECORD = 1 << 28
CASES = [
    ((4, 4, 8, 8), False, False),
    ((8, 2, 8, 8), False, False),
    ((3, 5, 4, 8), False, False),
    ((7, 6, 8, 8), False, False),
    ((1, 2, 4, 8), False, False),
    ((8, 6, 8, 8), True, False),
    ((8, 6, 8, 8), False, True),
]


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
        byte_isam = "isam.v.base1 (u32)" in isa
        half_isam = "isam.v.base1 (u16)" in isa
        assert counts["stg.u8"] == counts["stg.u16"] == 1
        assert byte_isam != ("ldg.u8" in isa)
        if byte_isam:
            assert "shrm" in isa
        assert half_isam != ("ldg.u16" in isa)
        observed.add((byte_isam, half_isam))
    assert mixed and observed == {(True, True), (True, False), (False, True), (False, False)}


BINARY = {"iadd": operator.add, "iand": operator.and_, "ishl": operator.lshift,
          "ushr": operator.rshift, "ult": operator.lt, "uge": operator.ge,
          "ine": operator.ne,
          "usub_sat": lambda a, b: max(a - b, 0)}


def run_lane(body, lane, cached, memory, lengths, unaligned):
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
            assert not remainder
            if args[0] == 1:
                assert slot == 0
                value = (NULL_RECORD, 0)
            else:
                assert args[0] == 3
                address = 0 if slot in cached else slot
                value = (int(slot == 1 and unaligned), address, lengths[slot], 0)
        elif op == "pack_64_2x32":
            value = args[0][0] | (args[0][1] << 32)
        elif op == "@bindless_resource_ir3":
            value = cached[args[0]]
        elif op in ("@load_global", "@load_ssbo"):
            width = bits[dst] // 8
            if op == "@load_global" and args[0] == NULL_RECORD:
                value = 0xa5  # Confirm the result mask even with a nonzero safe value.
            else:
                slot, offset = args if op == "@load_ssbo" else divmod(args[0], 1 << 32)
                offset -= int(slot == 1 and unaligned)
                assert slot in (1, 3) and 0 <= offset <= lengths[slot] - width
                if op == "@load_ssbo":
                    assert offset % width == 0
                value = int.from_bytes(memory[slot][offset:offset + width], "little")
        else:
            raise AssertionError(line)
        values[dst] = value if isinstance(value, tuple) else value & ((1 << bits[dst]) - 1)
    assert active == [True]


def check_copy(body, cached):
    # Adjacent bytes/halves, odd tails, a straddling halfword, and views
    # shorter than a word. Sentinels follow the ends of the output views.
    extra_cases = [((0, 0, 8, 8), False, False), ((4, 8, 3, 5), False, False),
                   ((4, 8, 1, 2), False, False)]
    for sizes, unaligned, alias in CASES + extra_cases:
        lengths = dict(zip(SLOTS, sizes))
        byte_isam = sizes[0] >= 4 and sizes[0] % 4 == 0 and not unaligned and not alias
        expected_slots = [slot for slot, isam in ((1, byte_isam), (3, sizes[1] >= 4)) if isam]
        if cached != expected_slots:
            continue
        sentinel = b"\xcc" * 18
        memory = {1: bytes.fromhex("9125f762cb9de841"), 3: bytes.fromhex("8f4201d3c984baff"),
                  5: bytearray(sentinel), 7: bytearray(sentinel)}
        if alias:
            memory[5][:lengths[1]] = memory[1][:lengths[1]]
            memory[1] = memory[5]
        reference = {slot: bytes(memory[slot]) for slot in SLOTS}
        for lane in (3, 0, 7, 2, 1, 5, 4, 6, 0xffffffff):
            run_lane(body, lane, cached, memory, lengths, unaligned)
        for src, dst, width in [(1, 5, 1), (3, 7, 2)]:
            written = lengths[dst] // width * width
            copied = min(written, lengths[src] // width * width)
            expected = reference[src][:copied] + bytes(written - copied) + reference[dst][written:]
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
        sizes = re.findall(r"^\s*(\d+)\s+%\d+ = @load_ssbo", body, re.M)
        cached = sorted({{"32": 1, "16": 3}[width] for width in sizes})
        check_copy(body.splitlines(), cached)
        observed.add(tuple(cached))
    assert observed == {(1, 3), (1,), (3,), ()}


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as root:
        main(Path(root).resolve())
