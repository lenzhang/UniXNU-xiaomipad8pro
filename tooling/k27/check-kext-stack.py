#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The deepest stack a native kext's own code can take from a thread's entry, before the kernel's frames (a static bound).

    check-kext-stack.py OBJECT.o ENTRY [--indirect NAME,...] [--max BYTES]

Each function's frame is read from its prologue (`stp ..., [sp, #-N]!` and `sub sp, sp, #N`), its callees from the object's
BRANCH26 relocations (bl and tail calls); a function with an indirect call (blr) is given edges to every function whose name
contains one of --indirect (the kext's function-pointer targets). Functions outside the object count 0: the kernel's own frames
come on top of the result (XNU's IOKit mapping path took about 3-4 KiB on piano). A kernel thread has 16 KiB (KERNEL_STACK_SIZE);
the camera thread's sequence overflowed it on 2026-11-13 (c3rp: `Invalid kernel stack pointer (probable overflow)`). ENTRY is a
substring of the mangled name. Prints the path; exit 1 when it is deeper than --max.
"""
import argparse
from bisect import bisect_right
from struct import iter_unpack
import subprocess
import sys

from kext_object import TextObject
from kc_native import signed


def stack_frame(code):
    frame = 0
    indirect = False
    for word, in iter_unpack('<I', code):
        if word & 0xff8003ff == 0xd10003ff:  # sub sp, sp, #imm{, lsl #12}
            frame += ((word >> 10) & 0xfff) << (12 if word & (1 << 22) else 0)
        if word & 0x3bc003e0 == 0x298003e0:  # stp, pre-indexed with sp as base
            width = word >> 30
            shift = width + 2 if word & (1 << 26) else (width >> 1) + 2
            frame += max(0, -signed((word >> 15) & 0x7f, 7)) << shift
        if (word & 0xfffffc1f == 0xd63f0000                    # blr
                or word & 0xfffff81f == 0xd63f081f             # blraaz / blrabz
                or word & 0xfffff800 == 0xd73f0800):           # blraa / blrab
            indirect = True
    return frame, indirect


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('object')
    parser.add_argument('entry')
    parser.add_argument('--indirect', default='')
    parser.add_argument('--max', type=int, default=0)
    parser.add_argument('--brief', action='store_true', help='one line per entry (the path only when over --max)')
    args = parser.parse_args()
    obj = TextObject(args.object)
    frames, edges = {}, {}
    for start in obj.functions.values():
        if start not in frames:
            frames[start] = stack_frame(obj.code(start))
            edges[start] = set()
    for address, kind, target in obj.relocations:
        if kind == 2:  # ARM64_RELOC_BRANCH26
            start = obj.boundaries[bisect_right(obj.boundaries, address) - 1]
            if start in edges:
                edges[start].add(target)
    frame = {name: frames[start][0] for name, start in obj.functions.items()}
    targets = [t for t in args.indirect.split(',') if t]
    indirect = {name for name in frame if any(target in name for target in targets)}
    calls = {name: edges[start] | (indirect if frames[start][1] else set())
             for name, start in obj.functions.items()}
    memo = {}

    def depth(f, seen):
        if f not in frame or f in seen:
            return 0, []
        if f in memo:
            return memo[f]
        best = (0, [])
        for c in sorted(calls[f]):
            d = depth(c, seen | {f})
            if d[0] > best[0]:
                best = d
        memo[f] = (frame[f] + best[0], [f] + best[1])
        return memo[f]

    roots = [k for k in frame if args.entry in k]
    if not roots:
        sys.exit(f'check-kext-stack: no function matching {args.entry} in {args.object}')
    worst = 0
    for r in roots:
        total, path = depth(r, frozenset())
        worst = max(worst, total)
        names = subprocess.run(['xcrun', 'c++filt'], input='\n'.join(path), capture_output=True, text=True).stdout.split('\n')
        print(f'check-kext-stack: {names[0][:90]}: at most {total} bytes of its own frames'
              + (f' (limit {args.max})' if args.max else ''))
        if args.brief and not (args.max and total > args.max):
            continue
        at = 0
        for name, shown in zip(path, names):
            at += frame[name]
            print(f'  {frame[name]:6d} {at:6d}  {shown[:110]}')
    if args.max and worst > args.max:
        print(f'check-kext-stack: deeper than {args.max} bytes: the kernel paths below it may overflow the 16 KiB stack', file=sys.stderr)
        sys.exit(1)


if __name__ == '__main__':
    main()
