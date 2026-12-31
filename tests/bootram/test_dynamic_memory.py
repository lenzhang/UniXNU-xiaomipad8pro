#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare the staged SEC map and the production ADT writes to independent Piano geometry."""
import json
import os
from pathlib import Path
import runpy
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

from memory_oracle import merge, physical_layout, subtract, intersection

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SOURCE = ROOT / 'firmware/memory'
sys.path.insert(0, str(ROOT / 'tooling/adt'))
from memory_plan import MemoryPlan, ranges
import ram_profiles


def build_fdt(nodes_spec, *, mem_reserves=(), magic=0xd00dfeed):
    """Build a valid big-endian FDT blob from a nested (name, props_list, children_list) tree."""
    strings = bytearray()
    str_cache = {}

    def str_off(s):
        if s not in str_cache:
            str_cache[s] = len(strings)
            strings.extend(s.encode('ascii') + b'\0')
        return str_cache[s]

    struct_buf = bytearray()

    def emit(node):
        name, props, children = node
        struct_buf.extend(struct.pack('>I', 1))
        raw_name = name.encode('ascii') + b'\0'
        struct_buf.extend(raw_name + bytes(-len(raw_name) % 4))
        for k, v in props:
            struct_buf.extend(struct.pack('>III', 3, len(v), str_off(k)))
            struct_buf.extend(v + bytes(-len(v) % 4))
        for child in children:
            emit(child)
        struct_buf.extend(struct.pack('>I', 2))

    emit(nodes_spec)
    struct_buf.extend(struct.pack('>I', 9))

    rsv_buf = bytearray()
    for a, n in mem_reserves:
        rsv_buf.extend(struct.pack('>QQ', a, n))
    rsv_buf.extend(struct.pack('>QQ', 0, 0))

    off_rsv = 40
    off_struct = off_rsv + len(rsv_buf)
    off_strings = off_struct + len(struct_buf)
    totalsize = off_strings + len(strings)
    hdr = struct.pack('>10I', magic, totalsize, off_struct, off_strings, off_rsv,
                      17, 16, 0, len(strings), len(struct_buf))
    return bytes(hdr + rsv_buf + struct_buf + strings)


def u32(v):
    return struct.pack('>I', v)


def reg_pairs(*pairs):
    return b''.join(struct.pack('>QQ', a, n) for a, n in pairs)


def make_adt_node(props, children=()):
    out = [struct.pack('<II', len(props), len(children))]
    for k, v in props:
        out.append(struct.pack('<32sI', k.encode('ascii'), len(v)))
        out.append(v)
        out.append(bytes(-len(v) % 4))
    for ch in children:
        out.append(ch)
    return b''.join(out)


def parse_adt_chosen(blob):
    def walk(off, depth):
        nprops, nchild = struct.unpack_from('<II', blob, off)
        off += 8
        props = {}
        for _ in range(nprops):
            name, length = struct.unpack_from('<32sI', blob, off)
            val = blob[off + 36:off + 36 + length]
            props[name.rstrip(b'\0').decode('ascii')] = val
            off += 36 + ((length + 3) & ~3)
        found = props if depth == 1 and props.get('name') == b'chosen\0' else None
        for _ in range(nchild):
            sub, off = walk(off, depth + 1)
            if sub is not None:
                found = sub
        return found, off

    chosen, end = walk(0, 0)
    assert end == len(blob), f'ADT length mismatch: {end} != {len(blob)}'
    return chosen


CELLS = [('#address-cells', u32(2)), ('#size-cells', u32(2))]
PA = 0xa8123ff8
PIL = (0x89e00000, 0xa3500000)


def blob(banks, grants, reserved=(), memreserve=(), compatible=b'xiaomi,piano\0qcom,sm8750\0', extra=()):
    deep = ('leaf', [], [])
    for i in range(20):
        deep = (f'sub-{i}', [], [deep])
    return build_fdt(('', CELLS + [('compatible', compatible)], [
        ('ddr-regions', [(f'region{i}', reg_pairs(r) + bytes(16)) for i, r in enumerate(banks)], []),
        ('memory', [('reg', reg_pairs(*grants[::2])), ('device_type', b'memory\0')], []),
        ('memory@880000000', [('status', b'ok\0'), ('device_type', b'memory\0'), ('reg', reg_pairs(*grants[1::2]))], []),
        ('reserved-memory', CELLS, [('held', [('reg', reg_pairs(*reserved))], []),
                                    ('unused', [('reg', reg_pairs(*banks)), ('status', b'disabled\0')], [])]),
        deep, *extra]), mem_reserves=memreserve)


def compile_host(root):
    board = root / 'pianoPkg'
    lib = board / 'Library/MemoryMapLib'
    lib.mkdir(parents=True)
    shutil.copyfile(HERE / 'base.c', lib / 'MemoryMapLib.c')
    (lib / 'MemoryMapLib.inf').write_text('[Sources]\n  MemoryMapLib.c\n')
    fdf = board / 'piano.fdf'
    fdf.write_text('  INF SiliciumPkg/Drivers/RamManagerDxe/RamManagerDxe.inf\n  INF Other.inf\n')
    include = board / 'Include'
    include.mkdir()
    dxe = include / 'DXE.inc'
    dxe.write_text(fdf.read_text())
    staging = runpy.run_path(str(SOURCE / 'stage.py'))
    sec = root / 'Sec.inf'
    sec.write_bytes(b'[LibraryClasses]\r\n  ArmLib\r\n')
    staging['stage_sec'](root)
    staging['stage_sec'](root)
    assert sec.read_bytes() == b'[LibraryClasses]\r\n  MemoryMapLib\r\n  ArmLib\r\n'
    stage = staging['stage']
    stage(board)
    stage(board)
    assert fdf.read_text() == dxe.read_text() == '  INF Other.inf\n'
    assert (lib / 'MemoryMapLib.inf').read_text().count('PianoMemoryFdt.c') == 1
    # These functions are unchanged in 0007..0011. Compile their real definitions.
    patch = next((ROOT / 'firmware/patches/darwinboot').glob('0006-*')).read_text()
    added = '\n'.join(line[1:] for line in patch.splitlines() if line.startswith('+'))
    offsets = added[added.index('typedef struct {\n  UINTN Window'):added.index('} MEMORY_ADT_OFFSETS;') + len('} MEMORY_ADT_OFFSETS;')]
    writes = added[added.index('STATIC\nVOID\nMemoryPlanAdtSummary'):added.index('// The held list, from the plan')]
    (root / 'DarwinWrites.inc').write_text(offsets + '\n' + writes)
    binary = root / 'handoff'
    subprocess.run(['clang', '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                    '-I', root, '-I', lib, '-I', SOURCE, lib / 'PianoMemoryFdt.c',
                    HERE / 'test_dynamic_memory.c', '-o', binary], check=True)
    return binary


def endpoints(runs):
    return [(a, a+n) for a,n in runs]


def encoded(data):
    return [[a, a+n] for a,n in struct.iter_unpack('<QQ', data) if n]


class DynamicMemoryTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.root = Path(cls.tmp.name)
        cls.binary = compile_host(cls.root)
        cls.mp = MemoryPlan()

    def handoff(self, fdt, menu=None):
        path = self.root / 'tree'
        path.write_bytes(fdt)
        old = self.root / 'old'
        old.write_bytes(make_adt_node([('name', b'device-tree\0')], [
            make_adt_node([('name', b'other\0')]),
            make_adt_node([('name', b'chosen\0'), ('dram-size', bytes(8)), ('keep-me', b'preserved\0')],
                          [make_adt_node([('name', b'memory-map\0'), ('TrustCache', bytes(16))])]),
            make_adt_node([('name', b'cpus\0')])]))
        new = self.root / 'new'
        rows = json.loads(subprocess.check_output(
            [self.binary, path, old, new], env=os.environ | ({} if menu is None else {'PIANO_MENU': menu})))
        if not rows:
            return [], {}
        self.assertEqual(self.mp.prepared_size(old.read_bytes()), new.stat().st_size)
        self.assertEqual(self.mp.prepared_size(new.read_bytes()), new.stat().st_size)
        return rows, parse_adt_chosen(new.read_bytes())

    def test_recorded_grants_and_published_holes(self):
        for name in ('16g', '24g'):
            f = ram_profiles.fixture(name)
            for split in (False, True):
                with self.subTest(name=name, split=split):
                    banks, grants = f['ddr_regions'], list(f['memory'])
                    held = list(f['reserved_memory'])
                    reserves = []
                    if split:
                        a,n = grants.pop()
                        grants += [(a, n//2 + 4096), (a+n//2, n//2)]
                        held += [(0x900000123, 0x1fffff), (0x900100000, 0x300000)]
                        reserves = [(0xa8800001, 0x1000), (0xa00000000, 0x20000)]
                    data = blob(banks, grants, held, reserves)
                    pre = self.mp.preflight(data, 120 << 20)
                    rows, chosen = self.handoff(data)
                    self.assertTrue(rows)
                    table = sorted((a, a+n, key, kind) for key,a,n,kind in rows)
                    for left,right in zip(table, table[1:]):
                        self.assertLessEqual(left[1], right[0], (left, right))
                    self.assertEqual(chosen['keep-me'], b'preserved\0')
                    self.assertEqual(struct.unpack('<Q', chosen['dram-size'])[0], f['expected']['dram_size'])
                    self.assertEqual(encoded(chosen['darwinboot-dram-banks']), [list(r) for r in endpoints(banks)])
                    oracle = physical_layout(endpoints(banks), endpoints(grants),
                                             endpoints(held + reserves + [(PA,len(data))]))
                    low = subtract(oracle['outside'], [PIL])
                    offered = merge([(a,b) for a,b,_,kind in table if kind in (4,7)])
                    self.assertEqual(offered, merge(low + oracle['main']))
                    self.assertEqual(intersection(offered, 0xb8200000, 0xbd980000), [])
                    self.assertEqual([x[0] for x in table if x[2] == 'DXE_Heap'], [0xbd980000])
                    self.assertEqual(encoded(chosen['darwinboot-memory-excluded']), oracle['excluded'])
                    self.assertEqual(endpoints(ranges(pre, 'excluded')), list(map(tuple,oracle['excluded'])))
                    self.assertEqual(pre.window_size, struct.unpack('<Q', chosen['darwinboot-memory-size'])[0])
                    self.assertEqual(pre.pram_base, f['expected']['pram_base'])
                    kept = [[0xd5104000, 0xd5106000]]
                    self.assertEqual(encoded(chosen['darwinboot-memory-outside-kept']), kept)
                    self.assertEqual(encoded(chosen['darwinboot-memory-outside']), subtract(low, kept))
                    self.assertEqual(struct.unpack_from('<Q', chosen['piano-memory-plan'], 48)[0], pre.usable)

    def test_gunyah_queues_reach_chosen(self):
        """The hypervisor's node of the live tree, copied as it is; anything else leaves the slot zero."""
        banks = ram_profiles.fixture('16g')['ddr_regions']
        reg, interrupts = bytes(range(16)), bytes(range(16, 40))

        def node(parent='hypervisor', name=b'gunyah-resource-manager\0qcom,resource-manager\0', reg=reg, extra=(('interrupts', interrupts),)):
            return (parent, [], [('other@0', [('reg', bytes(16))], []), ('rm@1', [('reg', reg), ('compatible', name), *extra], [])])
        cases = {
            'found': (node(), reg + interrupts),
            'elsewhere': (node(parent='soc'), bytes(40)),
            'other node': (node(name=b'gunyah-message-queue\0'), bytes(40)),
            'no interrupts': (node(extra=()), bytes(40)),
            'short reg': (node(reg=bytes(8)), bytes(40)),
            'none': (('chosen', [], []), bytes(40)),
        }
        for name, (extra, want) in cases.items():
            with self.subTest(name):
                rows, chosen = self.handoff(blob(banks, banks, extra=(extra,)))
                self.assertTrue(rows)
                self.assertEqual(chosen['gunyah-resource-manager'], want)
                self.assertEqual(chosen['keep-me'], b'preserved\0')

    def test_menu_result_reaches_chosen(self):
        """One line of ASCII, NUL-terminated in a slot of fixed size; no menu leaves it zero. handoff() checks the tree's size."""
        banks = ram_profiles.fixture('16g')['ddr_regions']
        line = 'touch:scanning,940,31,14,6,1,1,4980,1548,0100000000000000,a502310233020000,keys:ready,16,1700,1,0,2050,2'
        for menu, want in ((None, ''), ('', ''), (line, line), ('x' * 191, 'x' * 191), ('x' * 500, 'x' * 191), ('ab\ncd', 'ab')):
            with self.subTest(menu):
                rows, chosen = self.handoff(blob(banks, banks), menu)
                self.assertTrue(rows)
                self.assertEqual(chosen['piano-menu'], want.encode().ljust(192, b'\0'))
                self.assertEqual(chosen['keep-me'], b'preserved\0')

    def test_short_and_missing_adsp_node(self):
        banks = ram_profiles.fixture('24g')['ddr_regions']
        for size in (0, 0x5730000, 0x5780000):
            data = blob(banks, banks, [(0xb8200000, size)])
            rows, chosen = self.handoff(data)
            self.assertTrue(rows)
            for runs in (endpoints(ranges(self.mp.preflight(data), 'low')), encoded(chosen['darwinboot-memory-outside'])):
                self.assertFalse(intersection(runs, 0xb8000000, 0xbd980000))
                self.assertIn(0xbd980000, [a for a,b in runs])

    def test_missing_or_inconsistent_grants(self):
        banks = ram_profiles.fixture('16g')['ddr_regions']
        for data in (blob(banks, ()), blob(banks, banks[1:]), blob(banks, banks[:1]),
                     blob(banks, [(1 << 63, 1 << 63)]), blob(banks, [(0x70000000, 4096)]),
                     blob(banks + banks[:1], banks), blob(banks, banks)[:-1], b'bad magic'):
            self.assertEqual(self.handoff(data), ([], {}))
            with self.assertRaises(ValueError):
                self.mp.preflight(data)

    def test_foreign_model_cannot_select_piano(self):
        banks = ram_profiles.fixture('16g')['ddr_regions']
        for compatible in (b'oneplus,erhai\0qcom,sm8750\0', b'xiaomi,piano-other\0'):
            with self.assertRaisesRegex(ValueError, 'xiaomi,piano'):
                self.mp.preflight(blob(banks, banks, compatible=compatible))


if __name__ == '__main__':
    unittest.main()
