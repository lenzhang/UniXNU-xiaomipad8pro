#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check k27 0176: the memory type of every VM_WIMG mode, real-time DRAM being Normal non-cacheable (0x44).

Without arguments, or with a staged XNU tree, the kernel's own wimg_to_pte, MAIR sequence and bzero_phys cases run on the host.
--kernel FILE evaluates the same two routines of a linked standalone Mach-O kernel, with the macOS tools.
"""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(__file__).resolve().parent))
from k27_xnu_input import resolve_xnu

HEADERS = ('pexpert/pexpert/arm64/board_config.h', 'pexpert/pexpert/arm64/BCM2837.h', 'osfmk/vm/memory_types.h',
           'osfmk/arm/memory_types.h', 'osfmk/arm64/proc_reg.h')
SOURCES = ('osfmk/arm/pmap/pmap.c', 'osfmk/arm64/loose_ends.c', 'osfmk/arm64/start.s')

# The MAIR byte of each mode (DRAM, everything else). Any other value of the byte is the kernel's default, write-back.
MODES = {
    0x02: (0xff, 0xff),   # COPYBACK
    0x06: (0x44, 0x0c),   # WCOMB
    0x07: (0x0c, 0x00),   # IO: registers stay Device-nGnRnE
    0x0b: (0xbb, 0xbb),   # WTHRU
    0x12: (0xff, 0xff),   # INNERWBACK
    0x16: (0x44, 0x0c),   # RT
    0x26: (0x0c, 0x0c),   # POSTED_COMBINED_REORDERED
    0x27: (0x0c, 0x04),   # POSTED: Device-nGnRE
    0x2e: (0x0c, 0x08),   # POSTED_REORDERED: Device-nGRE
}
EXPECTED = {(wimg, dram): MODES.get(wimg, (0xff, 0xff))[not dram] for wimg in range(256) for dram in (True, False)}
ZVA = {0x02, 0x06, 0x0b, 0x12, 0x16}   # bzero_phys may use DC ZVA, which faults on Device memory
CONDITION = ' || defined(BCM2837)'

HOST = '''#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <machine/config.h>
#include <vm/memory_types.h>
#include <arm64/proc_reg.h>
#ifdef BOARD_HAS_UCNORMAL
#error the board advertises HAS_UCNORMAL_MEM
#endif
#define MARK_AS_PMAP_TEXT
#define __improbable(x) (x)
typedef uint64_t pt_entry_t, pmap_paddr_t;
static unsigned piano_gpu_wc_runs, piano_gpu_wc_count;
static bool is_dram_addr(pmap_paddr_t pa) { return pa != 0; }
static bool piano_gpu_wc_contains(unsigned runs, unsigned count, pmap_paddr_t pa) { return runs && count && pa; }
static void pmap_wcrt_on_non_dram_count_increment_atomic(void) {}
#include "wimg.inc"
static uint64_t mair(void)
{
	uint64_t x0, x1;
#include "mair.inc"
	return x0;
}
static int zva(unsigned wimg_bits)
{
#include "bzero.inc"
		return 1;
	default:
		return 0;
	}
}
int main(void)
{
	for (unsigned wimg = 0; wimg < 256; wimg++) {
		for (unsigned dram = 0; dram < 2; dram++) {
			const uint64_t index = (wimg_to_pte(wimg, dram) >> 2) & 7;
			printf("%u %u %u\\n", wimg, dram, (unsigned)(mair() >> (8 * index)) & 0xff);
		}
		printf("zva %u %d\\n", wimg, zva(wimg));
	}
}
'''


def require(ok, message):
    if not ok:
        raise ValueError(message)


def between(text, start, end):
    require(text.count(start) == 1, f'{start!r} is not unique')
    text = text[text.index(start):]
    return text[:text.index(end)]


def compare(found, what):
    wrong = [f'{wimg:#04x}/{"DRAM" if dram else "other"} {found.get((wimg, dram), -1):#x} (want {want:#x})'
             for (wimg, dram), want in EXPECTED.items() if found.get((wimg, dram)) != want]
    require(not wrong and len(found) == len(EXPECTED), f'{what}: ' + ', '.join(wrong[:6]))


def host(files, flags=()):
    """Compile the staged text and compare its table; ValueError says what differs."""
    pmap = files['osfmk/arm/pmap/pmap.c']
    asserts = re.search(r'#if defined\(BCM2837\)\n/\* k27 0176: .*?#endif\n', pmap, re.S)
    body = re.search(r'^MARK_AS_PMAP_TEXT static pt_entry_t\nwimg_to_pte\(.*?^}\n', pmap, re.S | re.M)
    require(asserts and body, 'pmap.c: no 0176 asserts or no wimg_to_pte')
    mair = between(files['osfmk/arm64/start.s'], '// Set up MAIR attr0', 'msr\t\tMAIR_EL1, x0')
    mair = re.sub(r'\bmov\t+x1, #\((MAIR_\w+)(.+)', r'x1 = ((uint64_t)\1\2;', mair.replace('mov\t\tx0, xzr', 'x0 = 0;'))
    mair = re.sub(r'\borr\t+x0, x0, x1', 'x0 |= x1;', mair)
    switch = 'switch (wimg_bits & VM_WIMG_MASK) {'
    require(switch in files['osfmk/arm64/loose_ends.c'], 'loose_ends.c: no zero-fill switch')
    with TemporaryDirectory(prefix='rt-cache-attr-') as scratch:
        scratch = Path(scratch)
        for name in HEADERS:
            path = scratch / name.replace('pexpert/pexpert/', 'pexpert/').replace('osfmk/', '')
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(files[name])
        (scratch / 'machine').mkdir()
        (scratch / 'machine/config.h').write_text('#include <pexpert/arm64/board_config.h>\n#ifdef HAS_UCNORMAL_MEM\n'
                                                  '#define BOARD_HAS_UCNORMAL\n#endif\n')
        (scratch / 'machine/memory_types.h').write_text('#include <arm/memory_types.h>\n')
        (scratch / 'wimg.inc').write_text(asserts[0] + body[0])
        (scratch / 'mair.inc').write_text(mair)
        (scratch / 'bzero.inc').write_text(between(files['osfmk/arm64/loose_ends.c'], switch, '/**'))
        (scratch / 'host.c').write_text(HOST)
        build = subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu11', '-w', '-D__arm64__=1', '-DKERNEL_PRIVATE',
                                '-DARM64_BOARD_CONFIG_BCM2837', *flags, '-I', scratch, scratch / 'host.c', '-o', scratch / 'host'],
                               capture_output=True, text=True)
        require(build.returncode == 0, 'compile: ' + build.stderr)
        rows = [line.split() for line in subprocess.run([scratch / 'host'], check=True, capture_output=True,
                                                        text=True).stdout.splitlines()]
    compare({(int(w), d == '1'): int(byte) for w, d, byte in rows if w != 'zva'}, 'wimg_to_pte')
    zva = {int(w) for name, w, yes in rows if name == 'zva' and yes == '1'}
    require(zva == ZVA, f'bzero_phys cases: {sorted(map(hex, zva ^ ZVA))}')


def source(xnu):
    files = {name: (xnu / name).read_text() for name in HEADERS + SOURCES}
    for flags in ((), ('-fsanitize=address,undefined', '-fno-sanitize-recover=all')):
        host(files, flags)
    # Each part of the patch, and the two settings it must not be replaced with, has to be noticed.
    index, mode, zva = 'osfmk/arm64/proc_reg.h', 'osfmk/arm/memory_types.h', 'osfmk/arm64/loose_ends.c'
    board = '#define BCM2837\n'
    changes = [
        ('the index', index, 'APPLEVIRTUALPLATFORM' + CONDITION + '\n', 'APPLEVIRTUALPLATFORM\n', 'real-time index'),
        ('the mode', mode, CONDITION, '', 'write-combining plus RT'),
        ('the zero fill', zva, CONDITION, '', "bzero_phys cases: ['0x16']"),
        ('HAS_FEAT_XS', HEADERS[1], board, board + '#define HAS_FEAT_XS 1\n', 'without FEAT_XS'),
        ('HAS_UCNORMAL_MEM', HEADERS[1], board, board + '#define HAS_UCNORMAL_MEM 1\n', 'advertises HAS_UCNORMAL_MEM'),
        ('the MAIR byte', SOURCES[2], '#(MAIR_WRITECOMB <<', '#(MAIR_POSTED <<', '0x16/DRAM 0x4 (want 0x44)'),
    ]
    for what, name, old, new, expected in changes:
        require(old in files[name], f'{what}: nothing to change in {name}')
        try:
            host({**files, name: files[name].replace(old, new, 1)})
        except ValueError as error:
            require(expected in str(error), f'{what}: unexpected failure: {error}')
        else:
            raise ValueError(f'{what}: the change went unnoticed')
    print(f'PASS: 0176 source: {len(EXPECTED)} mode rows and {len(ZVA)} zero-fill modes, plain and ASan/UBSan; '
          f'{len(changes)} changes caught')


CONDITIONS = {'eq': lambda a, b: a == b, 'ne': lambda a, b: a != b, 'lt': lambda a, b: a < b, 'le': lambda a, b: a <= b,
              'gt': lambda a, b: a > b, 'ge': lambda a, b: a >= b, 'hi': lambda a, b: a > b, 'ls': lambda a, b: a <= b,
              'lo': lambda a, b: a < b, 'hs': lambda a, b: a >= b}


def disassemble(kernel, symbol):
    text = subprocess.run(['xcrun', 'llvm-objdump', '--no-show-raw-insn', f'--disassemble-symbols={symbol}', kernel],
                          check=True, capture_output=True, text=True).stdout
    rows = [(int(pc, 16), op, args.split(';')[0].strip()) for pc, op, args in
            re.findall(r'^([0-9a-f]+):\s+(\S+)[ \t]*(.*)$', text, re.M)]
    require(rows, f'{kernel}: no {symbol}')
    return rows


def run(rows, registers, stop, call=None):
    """Evaluate the few instructions these routines use. Compared values are small and non-negative; anything else is an error."""
    reg = dict(registers)
    at = {pc: i for i, (pc, _, _) in enumerate(rows)}
    flags, i = (0, 0), 0

    def value(name):
        if name.startswith('#'):
            return int(name[1:], 0)
        if name in ('xzr', 'wzr'):
            return 0
        require(name[1:] in reg, f'read of unset {name}')
        return reg[name[1:]] & (0xffffffff if name[0] == 'w' else ~0)

    def put(name, number):
        reg[name[1:]] = number & (0xffffffff if name[0] == 'w' else (1 << 64) - 1)

    for _ in range(200):
        pc, op, args = rows[i]
        i += 1
        a = [part.strip() for part in args.split(',')]
        if op == stop:
            return value(a[-1]) if op == 'msr' else reg['0']
        if op in ('pacibsp', 'stp', 'ldp') or (op == 'add' and a[0] == 'x29'):
            continue   # the frame; the callee-saved values it restores are not results
        if op == 'mov':
            put(a[0], value(a[1]))
        elif op == 'movk':
            shift = int(a[2].split('#')[1]) if len(a) == 3 else 0
            put(a[0], value(a[0]) & ~(0xffff << shift) | value(a[1]) << shift)
        elif op in ('and', 'orr', 'add', 'sub') and len(a) == 3:
            left, right = value(a[1]), value(a[2])
            put(a[0], {'and': left & right, 'orr': left | right, 'add': left + right, 'sub': left - right}[op])
        elif op == 'cmp':
            flags = value(a[0]), value(a[1])
        elif op == 'csel':
            put(a[0], value(a[1] if CONDITIONS[a[3]](*flags) else a[2]))
        elif op == 'cset':
            put(a[0], CONDITIONS[a[1]](*flags))
        elif op == 'adrp':
            put(a[0], 0)
        elif op == 'ldr' and a[0].startswith('w'):
            put(a[0], 0)   # piano_gpu_wc_count: no GPU carve-out
        elif op == 'bl':
            call(args, reg)
        elif op == 'b' or op.startswith('b.') or op in ('cbz', 'cbnz'):
            taken = (op == 'b' or op.startswith('b.') and CONDITIONS[op[2:]](*flags) or
                     op in ('cbz', 'cbnz') and (value(a[0]) == 0) == (op == 'cbz'))
            if taken:
                target = int(a[-1].split()[0], 16)
                require(target in at, f'{pc:#x}: branch out of the routine')
                i = at[target]
        else:
            raise ValueError(f'{pc:#x}: unreviewed instruction {op} {args}')
    raise ValueError('the routine does not end')


def binary(kernel):
    start = disassemble(kernel, 'common_start')
    end = [i for i, row in enumerate(start) if row[1:] == ('msr', 'MAIR_EL1, x0')]
    require(len(end) == 1, 'one MAIR_EL1 write in common_start')
    first = max(i for i, row in enumerate(start[:end[0]]) if row[1:] == ('mov', 'x0, xzr'))
    mair = run(start[first:end[0] + 1], {}, 'msr')
    routine = disassemble(kernel, '_wimg_to_pte')
    found = {}
    for wimg, dram in EXPECTED:
        def call(target, reg):
            if '<_arm_is_dram_address>' in target:
                reg['0'] = int(dram)
            else:
                require('<_pmap_wcrt_on_non_dram_count_increment_atomic>' in target, f'unreviewed call {target}')
        pte = run(routine, {'0': wimg, '1': 0x1000}, 'retab', call)
        found[wimg, dram] = mair >> (8 * (pte >> 2 & 7)) & 0xff
        require((pte >> 53 & 3 == 3) == (found[wimg, dram] not in (0xff, 0xbb)), f'{wimg:#x}: execute-never bits')
    compare(found, f'MAIR_EL1 {mair:#018x}')
    print(f'PASS: 0176 kernel: MAIR_EL1 {mair:#018x}, {len(found)} mode rows, real-time DRAM {found[0x16, True]:#x}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', type=Path, nargs='?', help='staged XNU tree with 0176 applied')
    parser.add_argument('--kernel', type=Path, help='linked standalone kernel to evaluate')
    args = parser.parse_args()
    if args.kernel:
        binary(args.kernel)
        if args.xnu is None:
            return 0
    with TemporaryDirectory(prefix='rt-cache-attr-xnu-') as scratch:
        xnu = resolve_xnu(args.xnu, HEADERS + SOURCES, scratch)
        if xnu is None:
            print('SKIP: no XNU input (pass a staged tree, or set K27_SOURCE_REPO and K27_BASELINE_DIR)')
            return 77
        source(xnu)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
