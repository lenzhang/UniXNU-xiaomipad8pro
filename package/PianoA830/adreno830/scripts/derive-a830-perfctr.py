#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Generate A830PerfctrTable.h, the allowlist of Gen8 (A830) performance-counter groups the kernel may program for a
client (NativeAdrenoMethodPerfCounters, A830Perfctr).

Two references are read for their numeric facts only (no text is copied into the header):
  KGSL    the OnePlus SM8750 graphics-kernel: adreno_gen8_perfcounter.c (the gen8_perfcounters_<group> tables: counter
          lo/hi, select register, dependency registers; the gen8_perfcounter_groups table: which enable function, i.e.
          which host aperture, each group uses) and gen8_reg.h (register offsets). gen8_reg.h is the same file
          derive-a830-hwinit.py pins.
  Mesa    the pinned Mesa revision: src/freedreno/registers/adreno/a8xx_perfcntrs.json (groups, counter/select/slice
          select registers, select_offset, reserved counters), a8xx_perfcntrs.xml (the countable enums: the bound of a
          countable) and a6xx.xml (the A8XX register offsets).

Group ids are Mesa's group order (the index into a8xx_perfcntr_groups), so a client built on Mesa's tables names a
group the same way. Per group the generator compares, counter by counter, the counter offset, the select register and
the dependency (slice) registers of both references. A group is emitted (allowed) only when both agree; a group listed
in EXCLUDED is emitted with no counter and its reason; any other disagreement stops the generator. The host aperture is
KGSL's (the kernel programs the selects by MMIO as KGSL does; Mesa's "pipe" is the command-stream pipe that writes them).
The countable bound is the largest value of the group's Mesa enum + 1 (KGSL does not bound countables).

--check regenerates the header and compares it byte for byte with the one in the repository (exit 1 on a difference).
"""
import argparse
import hashlib
import json
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUTPUT = ROOT / 'A830PerfctrTable.h'
MESA_REV = 'cecc0e96d7193c72356a31abb0cc589e4fc0415e'
KGSL_PINS = {
    'adreno_gen8_perfcounter.c': '9a8b829c73d194d6384017e9d734f71916779c39b1c2fb8cb7bcbe23946bb6b9',
    'gen8_reg.h': 'e85cb422ed221896433afcd6d931fd129f4c8e2edb730d15dfc1fc71c9aa51e2',
}
MESA_FILES = ('src/freedreno/registers/adreno/a8xx_perfcntrs.json', 'src/freedreno/registers/adreno/a8xx_perfcntrs.xml',
              'src/freedreno/registers/adreno/a6xx.xml')
PIPE_NONE, PIPE_BR, PIPE_BV = 0, 1, 2
ENABLE_PIPE = {'gen8_counter_br_enable': PIPE_BR, 'gen8_counter_bv_enable': PIPE_BV, 'gen8_counter_enable': PIPE_NONE}
# Groups the kernel never programs for a client, with the reason (the IMPL three-way table repeats them).
EXCLUDED = {
    'RBBM': 'kernel-owned: the RBBM counters and their slice selects belong to the power/busy accounting; KGSL keeps the '
            'group out of the restore list (flags 0)',
    'BV_VPC': 'the references disagree: KGSL selects VPC_PERFCTR_VPC_SEL_2[6+i] (and lists it again as a dependency), '
              'Mesa VPC_PERFCTR_VPC_SEL[6+i] with VPC_SEL_1/VPC_SEL_2[6+i] as slice selects',
    'BV_TSE': 'the references disagree: Mesa also writes GRAS_PERFCTR_TSEFE_SEL[i] (a BR TSE slice select) for the BV '
              'group, KGSL writes the select only',
}
# KGSL aperture vs Mesa command-stream pipe, where they differ (justified in the IMPL table: MMIO follows KGSL).
PIPE_DIFFERENCES = {'TP', 'SP', 'UFC', 'BV_TP', 'BV_SP', 'BV_UFC'}
GENS = ['A2XX', 'A3XX', 'A4XX', 'A5XX', 'A6XX', 'A7XX', 'A8XX']


def sha256(data):
    return hashlib.sha256(data).hexdigest()


def variant_has_a8xx(spec):
    if spec is None:
        return True
    for item in spec.split(','):
        item = item.strip()
        if item.endswith('-'):
            if GENS.index(item[:-1]) <= GENS.index('A8XX'):
                return True
        elif '-' in item:
            lo, hi = item.split('-')
            if GENS.index(lo) <= GENS.index('A8XX') <= GENS.index(hi):
                return True
        elif item == 'A8XX':
            return True
    return False


def mesa_registers(xml):
    """name -> (offset, stride) for the A8XX view of every <array>/<reg32>/<reg64>."""
    found = {}
    for match in re.finditer(r'<(array|reg32|reg64)\s([^>]*?)/?>', xml):
        attrs = dict(re.findall(r'(\w+)="([^"]*)"', match.group(2)))
        if 'name' not in attrs or 'offset' not in attrs or not variant_has_a8xx(attrs.get('variants')):
            continue
        found.setdefault(attrs['name'], (int(attrs['offset'], 0), int(attrs.get('stride', '1'), 0)))
    return found


def mesa_enums(xml):
    return {m.group(1): max(int(v, 0) for v in re.findall(r'value="([^"]+)"', m.group(2)))
            for m in re.finditer(r'<enum name="(\w+)"[^>]*>(.*?)</enum>', xml, re.S)}


def kgsl_tables(perfcounter_c, reg_h):
    regs = {m.group(1): int(m.group(2), 0)
            for m in re.finditer(r'^#define\s+(GEN8_\w+)\s+(0x[0-9a-fA-F]+|\d+)\b', reg_h, re.M)}
    groups = {}
    for m in re.finditer(r'static struct adreno_perfcount_register gen8_perfcounters_(\w+)\[\] = \{(.*?)\n\};',
                         perfcounter_c, re.S):
        entries = []
        for e in re.finditer(r'\{\s*KGSL_PERFCOUNTER_NOT_USED,\s*0,\s*0,\s*(\w+),\s*(\w+),\s*(-?\w+),\s*(\w+)'
                             r'(?:,\s*0,\s*\{([^}]*)\})?\s*\}', m.group(2)):
            lo, hi, _, sel, deps = e.groups()
            names = [x.strip() for x in (deps or '').split(',') if x.strip()]
            if lo not in regs:   # the GMU/GBIF/ALWAYSON tables use other register files; never allowed
                entries = None
                break
            entries.append({'lo': regs[lo], 'hi': regs[hi], 'sel': regs[sel], 'deps': [regs[x] for x in names]})
        groups[m.group(1)] = entries
    table = perfcounter_c[perfcounter_c.index('gen8_perfcounter_groups'):]
    table = table[:table.index('};')]
    pipes = {}
    for m in re.finditer(r'GEN8_(BV_)?(REGULAR_)?PERFCOUNTER_GROUP(?:_FLAGS)?\((?:gen8,\s*)?(\w+),\s*(\w+)(?:,\s*([^)]*))?\)',
                         table):
        bv, regular, _, low, rest = m.groups()
        name = ('bv_' if bv else '') + low
        if regular:
            pipes[name] = PIPE_NONE
        else:
            enable = next((f for f in ENABLE_PIPE if f in (rest or '')), None)
            pipes[name] = ENABLE_PIPE.get(enable)
    return groups, pipes


def derive(kgsl_dir, mesa_git):
    texts = {}
    for name, pin in KGSL_PINS.items():
        data = (kgsl_dir / name).read_bytes()
        if sha256(data) != pin:
            sys.exit(f'{name}: sha256 {sha256(data)} is not the pinned {pin}')
        texts[name] = data.decode()
    mesa = {}
    for path in MESA_FILES:
        data = subprocess.run(['git', f'--git-dir={mesa_git}', 'show', f'{MESA_REV}:{path}'], check=True,
                              capture_output=True).stdout
        mesa[path.rsplit('/', 1)[1]] = data.decode()
    kgsl, kgsl_pipe = kgsl_tables(texts['adreno_gen8_perfcounter.c'], texts['gen8_reg.h'])
    regs = mesa_registers(mesa['a6xx.xml'])
    enums = mesa_enums(mesa['a8xx_perfcntrs.xml'])
    groups = json.loads(mesa['a8xx_perfcntrs.json'])['groups']
    rows, notes = [], []
    for gid, group in enumerate(groups):
        name, num = group['name'], group['num']
        low = name.lower()
        k = kgsl.get(low)
        if k is None:
            sys.exit(f'{name}: no KGSL table')
        offset = int(group.get('select_offset', 0))
        sel0, sel_stride = regs[group['select']]
        lo0, lo_stride = regs[group['counter']]
        slices = [regs[s] for s in group.get('slice_select', [])]
        mesa_counters = [{'lo': lo0 + i * lo_stride,
                          'sel': sel0 + (i + offset) * sel_stride,
                          'deps': [s0 + (i + offset) * st for s0, st in slices]} for i in range(num)]
        mesa_pipe = {'BR': PIPE_BR, 'BV': PIPE_BV}.get(group.get('pipe'), PIPE_NONE)
        pipe = kgsl_pipe.get(low)
        reserved = group.get('reserved', [])
        countables = enums[group['countable_type']] + 1
        differences = []
        if len(k) != num:
            differences.append(f'KGSL has {len(k)} counters, Mesa {num}')
        for i, (a, b) in enumerate(zip(k, mesa_counters)):
            if a['lo'] != b['lo'] or a['hi'] != b['lo'] + 1:
                differences.append(f'counter {i}: KGSL lo {a["lo"]:#x}, Mesa {b["lo"]:#x}')
            if a['sel'] != b['sel']:
                differences.append(f'counter {i}: KGSL select {a["sel"]:#x}, Mesa {b["sel"]:#x}')
            if a['deps'] != b['deps']:
                differences.append(f'counter {i}: KGSL deps {[hex(x) for x in a["deps"]]}, Mesa {[hex(x) for x in b["deps"]]}')
        if pipe != mesa_pipe and name not in PIPE_DIFFERENCES and name not in EXCLUDED:
            differences.append(f'KGSL aperture {pipe}, Mesa pipe {mesa_pipe}')
        if (pipe != mesa_pipe) != (name in PIPE_DIFFERENCES):
            if name not in EXCLUDED:
                differences.append('pinned pipe difference no longer holds')
        if name in EXCLUDED:
            rows.append((gid, name, pipe, 0, 0, countables, [], EXCLUDED[name]))
            notes.append(f'{name}: excluded, {EXCLUDED[name]}' + (f' ({"; ".join(differences[:2])})' if differences else ''))
            continue
        if differences:
            sys.exit(f'{name}: the references disagree: ' + '; '.join(differences))
        if any(len(c['deps']) > 2 for c in k):
            sys.exit(f'{name}: more than two dependency registers')
        if reserved and reserved != [0]:
            sys.exit(f'{name}: reserved counters {reserved} (only counter 0 is supported)')
        first = 1 if reserved else 0
        rows.append((gid, name, pipe, first, num, countables, k, 'counter 0 is the kernel\'s (CP_PERFCTR_CP_SEL[0])'
                     if first else ''))
        if name in PIPE_DIFFERENCES:
            notes.append(f'{name}: KGSL programs the select without an aperture, Mesa emits it on the {group["pipe"]} pipe')
    return rows, notes, {**{f'kgsl {n}': p for n, p in KGSL_PINS.items()}, 'mesa': MESA_REV}


def render(rows, notes, sources):
    out = ['/* SPDX-License-Identifier: MIT */',
           '/* Generated by scripts/derive-a830-perfctr.py; do not edit. Regenerate, then check with --check.',
           ' *',
           ' * The Gen8 (A830) performance-counter groups a client may have the kernel program (A830Perfctr). Group ids are',
           ' * Mesa\'s a8xx_perfcntr_groups order. Every allowed counter has the same counter, select and dependency registers',
           ' * in KGSL and Mesa; the aperture is KGSL\'s (pipe << 12 in CP_APERTURE_CNTL_HOST, 0 = none). countables is the',
           ' * bound of a countable (the group\'s Mesa enum maximum + 1). hi = lo + 1. Sources:']
    for name, pin in sources.items():
        out.append(f' *   {name:32s} {pin}')
    out.append(' * Notes:')
    for note in notes:
        words, line = note.split(), ' *  '
        for w in words:
            if len(line) + len(w) + 1 > 120:
                out.append(line)
                line = ' *    '
            line += ' ' + w
        out.append(line)
    out += [' */', '#ifndef A830_PERFCTR_TABLE_H', '#define A830_PERFCTR_TABLE_H', '#include <stdint.h>', '',
            'struct A830PerfctrCounter {uint16_t lo,sel,dep[2];};   /* register dword offsets; dep 0 = none */',
            'struct A830PerfctrGroup {',
            '    const char *name;',
            '    uint8_t pipe;          /* KGSL aperture: 0 none, 1 BR, 2 BV */',
            '    uint8_t first,count;   /* allowed counters [first, count); count 0 = group not allowed */',
            '    uint16_t countables;   /* a countable must be below this */',
            '    uint16_t index;        /* first entry in A830PerfctrCounters */',
            '};',
            f'#define A830_PERFCTR_GROUP_COUNT {len(rows)}u',
            f'#define A830_PERFCTR_COUNTER_MAX {max(r[4] for r in rows)}u',
            f'#define A830_PERFCTR_COUNTERS {sum(r[4] for r in rows)}u   /* entries of A830PerfctrCounters */',
            '']
    out.append('static const A830PerfctrCounter A830PerfctrCounters[]={')
    index, starts = 0, []
    for gid, name, pipe, first, count, countables, k, _ in rows:
        starts.append(index)
        if not count:
            continue
        cells = []
        for c in k:
            deps = c['deps'] + [0] * (2 - len(c['deps']))
            cells.append(f'{{{c["lo"]:#06x},{c["sel"]:#06x},{{{deps[0]:#06x},{deps[1]:#06x}}}}}')
        out.append(f'    /* {gid:2d} {name} */')
        for i in range(0, len(cells), 4):
            out.append('    ' + ','.join(cells[i:i + 4]) + ',')
        index += count
    out.append('};')
    out.append('static const A830PerfctrGroup A830PerfctrGroups[A830_PERFCTR_GROUP_COUNT]={')
    for (gid, name, pipe, first, count, countables, _, why), start in zip(rows, starts):
        line = f'    {{"{name}",{pipe},{first},{count},{countables},{start}}},'
        comment = f' /* {gid}' + (': not allowed, see the notes' if not count else f': {why}' if why else '') + ' */'
        out.append(line + comment)
    out.append('};')
    out.append('#endif')
    return '\n'.join(out) + '\n'


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--kgsl', type=Path, required=True, help='directory with the KGSL files')
    parser.add_argument('--mesa-git', type=Path, required=True, help='Mesa git directory holding the pinned revision')
    parser.add_argument('--check', action='store_true')
    args = parser.parse_args()
    text = render(*derive(args.kgsl, args.mesa_git))
    if args.check:
        if OUTPUT.read_text() != text:
            print(f'{OUTPUT.name}: differs from the generator output')
            return 1
        print(f'{OUTPUT.name}: up to date')
        return 0
    OUTPUT.write_text(text)
    print(f'wrote {OUTPUT}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
