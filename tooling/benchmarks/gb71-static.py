#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Index an arm64 Mach-O using Xcode text dumps. Never load or execute the image.

Pass the binary, dyld_info -function_starts, dyld_info -fixups and llvm-objdump
--macho -d --no-show-raw-insn --mattr=+v9.4a,+sme2,+bf16,+i8mm,+dotprod,+sha3,+aes
outputs in that order. Results are candidates, including untimed methods. Only
direct branches to function starts are followed. Indirect calls, alternate
entries, callbacks and library internals can all escape this analysis.
"""
import argparse
import collections
import re
import struct


def vtables(data, fixups, starts):
    # The command backend is a thin Mach-O with file offset 0 at __TEXT.
    base = struct.unpack_from("<Q", data, data.index(b"__TEXT\0") + 16)[0]
    refs = collections.defaultdict(list)
    ptrs = {}
    for line in fixups:
        fields = line.split()
        if len(fields) >= 5 and fields[3] == "rebase":
            src, dst = int(fields[2], 16), int(fields[4], 16) & ((1 << 63) - 1)
            ptrs[src] = dst
            refs[dst].append(src)
    groups = collections.defaultdict(set)
    # Itanium class RTTI contains a name pointer at +8. The vtable's
    # address point is one pointer after a reference to the class RTTI.
    for key, slots in refs.items():
        offset = key - base
        if not 0 <= offset < len(data):
            continue
        name = data[offset:offset + 512].split(b"\0")[0]
        # Match length-prefixed names inside TBB callbacks too. The "5"
        # of HTML5BrowserWorkload belongs to its name, not a length.
        label = None
        for size in re.finditer(rb"\d+", name):
            if len(size[0]) > 3:
                continue
            item = name[size.end():size.end() + int(size[0])]
            if re.fullmatch(rb"[A-Za-z0-9_]+Workload|CPUBackend|I8MM_WeightMatrix|SME_WeightMatrix", item):
                label = item.decode()
                break
        if not label:
            continue
        for slot in slots:
            for ref in refs.get(slot - 8, []):
                entry = ref + 8
                while ptrs.get(entry) in starts:
                    groups[label].add(ptrs[entry])
                    entry += 8
    return groups, ptrs


def scan(lines, starts):
    edges = collections.defaultdict(set)
    sites = collections.defaultdict(set)
    counts = collections.Counter()
    probes = collections.Counter()
    sysregs = collections.Counter()
    calls = collections.Counter()
    current = 0
    instructions = 0
    for line in lines:
        if line[9:11] != ":\t" or not line[:9].isalnum():
            continue
        instructions += 1
        address = int(line[:9], 16)
        if address in starts:
            current = address
        fields = line[11:].split("\t", 1)
        op = fields[0].strip().split(".")[0]
        arg = fields[1].strip() if len(fields) > 1 else ""
        if op in ("bl", "b"):
            if "symbol stub for: " in arg:
                calls[arg.split("symbol stub for: ")[1]] += 1
            elif arg.startswith("0x"):
                target = int(arg.split()[0], 16)
                if target in starts:
                    edges[current].add(target)
        elif op == "mrs":
            sysregs[arg.split(",")[-1].strip()] += 1
        elif 'literal pool for: "hw.' in arg:
            probes[arg.split('"')[1]] += 1
            print("OID", hex(address), hex(current), arg.split('"')[1])
        if op.startswith(("bfdot", "bfm", "bfc", "bfadd", "bfsub", "sdot", "udot", "usdot", "sudot", "smmla",
                          "ummla", "usmmla", "smstart", "smopa", "fmopa",
                          "sha1", "sha2", "sha5", "aes", "eor3", "bcax", "crc32", "ldadd", "cas")):
            counts[op] += 1
            sites[current].add(op)
    for label, stats in (("ISA", counts), ("MRS", sysregs), ("OID refs", probes)):
        print(label, dict(sorted(stats.items())))
    print("Instructions", instructions)
    print("Calls", {k: v for k, v in sorted(calls.items()) if re.search(
        "sysctl|pthread_create|schedparam|qos|sleep|dlopen|dlsym|hardware_concurrency|memcpy|bzero|memmove|memset", k)})
    return edges, sites


def paths(roots, edges):
    result = {}
    queue = collections.deque((root,) for root in sorted(roots))
    while queue:
        path = queue.popleft()
        if path[-1] in result:
            continue
        result[path[-1]] = path
        for dst in sorted(edges.get(path[-1], ())):
            if dst not in result:
                queue.append(path + (dst,))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--highway", type=lambda s: int(s, 16), default=0x10052a8ec,
                        help="target probe address in hex (default from build 703456)")
    parser.add_argument("binary", type=argparse.FileType("rb"))
    for name in ("functions", "fixups", "assembly"):
        parser.add_argument(name, type=argparse.FileType("r", errors="replace"))
    parser.add_argument("targets", nargs="*", type=lambda s: int(s, 16))
    args = parser.parse_args()
    starts = {int(s.split()[0], 16) for s in args.functions if s.lstrip().startswith("0x")}
    groups, ptrs = vtables(args.binary.read(), args.fixups, starts)
    edges, sites = scan(args.assembly, starts)
    # A Highway table has its initializer at index 0. Report the two
    # target slots only where the initializer actually calls the probe.
    for slot, fn in sorted(ptrs.items()):
        if args.highway in edges.get(fn, ()) and slot + 112 in ptrs:
            print("Highway", hex(fn), hex(slot), "14", hex(ptrs[slot + 112]),
                  "12", hex(ptrs.get(slot + 96, 0)))
    for name, roots in sorted(groups.items()):
        found = paths(roots, edges)
        print("Group", name, len(roots), len(found),
              " ".join(sorted(set().union(*(sites.get(f, ()) for f in found)))))
        for addr in args.targets:
            if addr in found:
                print(name, " -> ".join(map(hex, found[addr])))


if __name__ == "__main__":
    main()
