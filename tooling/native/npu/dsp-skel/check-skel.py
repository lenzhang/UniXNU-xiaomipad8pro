#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Is this file a libpiano_npu_skel.so the DSP's loader can take?

    check-skel.py FILE

Reads the ELF itself, so it needs no binutils. A library the loader refuses ends the helper's DSP side with nothing but
error 0x80000406, so what can be known before is checked at the build: the machine, the three segments, the exported
entry, the relocation kinds, no other library asked for, and no symbol the unsigned shell of this tablet does not export."""
import struct
import sys

EM_HEXAGON = 164
R_ALLOWED = {33: "GLOB_DAT", 34: "JMP_SLOT", 35: "RELATIVE", 6: "32"}
EXPORTS = {"x1e_npu_skel_handle_invoke", "x1e_npu_skel_handle_invoke_uri", "x1e_npu_skel_handle_invoke_qaic_version"}
# Exported by the stock fastrpc_shell_unsigned_3
# (packaging/npu/dsp-runtime-source.json's file, read 2026-12-27). Weak ones may be absent.
SHELL = {
    "pthread_create", "pthread_join", "qurt_sem_init_val", "qurt_sem_down", "qurt_sem_add", "qurt_hvx_lock", "qurt_hvx_unlock",
    "qurt_hvx_get_units", "qurt_hvx_reserve", "HAP_power_set", "HAP_perf_get_time_us", "memcpy", "memset", "memmove",
}
SHELL_WEAK_PREFIX = "compute_resource_"
# What the compiler calls for (compiler-rt's names), as the same shell exports it.
RUNTIME = {"__extendhfsf2", "__truncsfhf2", "__truncdfhf2"}
RUNTIME |= {"__hexagon_" + n for n in "adddf3 addsf3 divdf3 divdi3 divsf3 divsi3 fixdfsi fixsfsi floatsidf floatsisf floatunsisf fixunssfsi moddi3 modsi3 muldf3 "
            "mulsf3 sqrtf subdf3 subsf3 udivdi3 udivsi3 umoddi3 umodsi3 memcpy_likely_aligned_min32bytes_mult8bytes".split()}
RUNTIME |= {"__save_r16_through_r%d" % r for r in (17, 19, 21, 23, 25, 27)}
RUNTIME |= {"__restore_r16_through_r%d_and_deallocframe%s" % (r, t) for r in (17, 19, 21, 23, 25, 27) for t in ("", "_before_tailcall")}


class Bad(Exception):
    pass


def need(ok, why):
    if not ok:
        raise Bad(why)


def check(blob):
    need(blob[:7] == b"\x7fELF\x01\x01\x01", "not a little-endian ELF32")
    kind, machine, _, _, phoff, _, flags, _, phentsize, phnum = struct.unpack_from("<HHIIIIIHHH", blob, 16)
    need(kind == 3, "not a shared object (e_type %d)" % kind)
    need(machine == EM_HEXAGON, "machine %d, not Hexagon (%d)" % (machine, EM_HEXAGON))
    need(flags & 0xFFFF == 0x73, "architecture flags 0x%x, not v73" % flags)
    seg = [struct.unpack_from("<8I", blob, phoff + i * phentsize) for i in range(phnum)]      # type offset vaddr paddr filesz memsz flags align
    load = [s for s in seg if s[0] == 1]
    dyn = [s for s in seg if s[0] == 2]
    need(sorted(s[6] & 7 for s in load) == [5, 6], "loadable segments must be one r-x and one rw-, found flags %s" % [s[6] & 7 for s in load])
    need(len(dyn) == 1 and len(seg) == 3, "one dynamic segment and nothing else expected")
    need(all(s[1] + s[4] <= len(blob) for s in seg), "a segment ends past the file")

    def at(address, size=1):
        for _, offset, vaddr, _, filesz, _, _, _ in load:
            if vaddr <= address and address + size <= vaddr + filesz:
                return offset + address - vaddr
        raise Bad("address 0x%x is in no segment" % address)
    tags = {}
    for i in range(dyn[0][4] // 8):
        tag, value = struct.unpack_from("<II", blob, dyn[0][1] + 8 * i)
        if tag == 0:
            break
        need(tag != 1, "asks for another library (DT_NEEDED)")
        need(tag != 22, "has text relocations (DT_TEXTREL)")
        tags[tag] = value
    need(4 in tags, "no SysV hash table: the loader finds no symbol without it")
    _, count = struct.unpack_from("<II", blob, at(tags[4], 8))
    strings = at(tags[5])

    def symbol(i):
        name, value, size, info, _, section = struct.unpack_from("<IIIBBH", blob, at(tags[6]) + 16 * i)
        end = blob.index(b"\0", strings + name)
        return blob[strings + name:end].decode(), value, info >> 4, section
    symbols = [symbol(i) for i in range(1, count)]
    exported = {n: v for n, v, _, s in symbols if s}
    need(EXPORTS <= set(exported), "not exported: %s" % sorted(EXPORTS - set(exported)))
    need(blob[at(exported["x1e_npu_skel_handle_invoke_uri"]):].startswith(b"file:///libpiano_npu_skel.so?x1e_npu_skel_handle_invoke&_modver=1.0\0"),
         "the interface string is another one")
    wanted = {n: b for n, _, b, s in symbols if not s}
    for n, bind in sorted(wanted.items()):
        weak = n.startswith(SHELL_WEAK_PREFIX)
        need(n in SHELL or weak or n in RUNTIME, "undefined symbol the DSP's shell does not export: " + n)
        need(not weak or bind == 2, n + " must be a weak reference")
    kinds = {}
    for table, size in ((tags.get(7), tags.get(8, 0)), (tags.get(23), tags.get(2, 0))):
        for i in range((size if table else 0) // 12):
            where, info, _ = struct.unpack_from("<IIi", blob, at(table, 12) + 12 * i)
            kinds[info & 0xFF] = kinds.get(info & 0xFF, 0) + 1
            need(info & 0xFF in R_ALLOWED, "relocation kind %d" % (info & 0xFF))
            need(any(s[6] & 2 and s[2] <= where and where + 4 <= s[2] + s[5] for s in load), "a relocation outside the writable segment")
    return "%d bytes, Hexagon v73, %d exports, %d symbols from the shell (%d weak), relocations %s" % (
        len(blob), len(exported), len(wanted), sum(b == 2 for b in wanted.values()), ", ".join("%s %d" % (R_ALLOWED[k], v) for k, v in sorted(kinds.items())))


def main(argv):
    if len(argv) != 2:
        print(__doc__.split("\n\n")[1].strip(), file=sys.stderr)
        return 2
    try:
        with open(argv[1], "rb") as f:
            print("check-skel: " + check(f.read()))
    except (Bad, OSError, struct.error, ValueError) as e:
        print("check-skel: %s: %s" % (argv[1], e), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
