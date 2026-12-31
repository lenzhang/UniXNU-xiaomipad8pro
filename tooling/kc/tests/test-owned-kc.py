#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build synthetic collections through the local layout, native linker and emitter."""

import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import plistlib
import runpy
from struct import pack, pack_into
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest

HERE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HERE))

from fileset_kc import Kernelcache, load_commands
from kc_layout import BASE, LEGACY_LINK_BASE, LINK_BASE, PAGE, prelink_info
from kc_native import LinkError
from ptrauth_disc import discriminator, siphash24

STOCK = 0xfffffe0007004000
AMFI = 'com.apple.driver.AppleMobileFileIntegrity'
# Where kc_layout plans the fixture's __KLDDATA: below __BOOTDATA (0x234000, one page + GROWTH), __DATA (one page +
# GROWTH_BY_SEGMENT['__DATA'] = 0x20000) and its one page.
PLANNED_DATA = 0x20c000
KERNEL = 'com.apple.kernel'
IMPORT, SHIFT, REPLACEMENT = '_fixture_import', '_PAGE_SHIFT_CONST', '_k27_amfi_page_shift'
# kc-build.py links the collection at the base of the kernel it is given (its __TEXT less a page): a kernel linked at the
# -64 GiB base of before k27 0142 still gives the collections of before, byte for byte; one at LINK_BASE gives these.
EXPECTED_SHA256 = {
    (LEGACY_LINK_BASE, 'first-fit', '0'): 'f6da013e22a40dbea99127fccc3b61a226e7f1401aec765aca5fa6e822ffe4ee',
    (LEGACY_LINK_BASE, 'best-fit', '0'): '02fb939e0ee0f620efa4bb06ba307466453405d9e699f1d7a11ddec0339dea94',
    (LEGACY_LINK_BASE, 'best-fit', '1'): 'b7d8fe263a0fad9f6744da687146a967960b4467fad4e83ebe407c4b383d4d0a',
    (LINK_BASE, 'first-fit', '0'): '67007a125e3e6e2ee84ca9f418edac2aded284bad1db4604199608de442f7f9a',
    (LINK_BASE, 'best-fit', '0'): '4cf201287c103dd3032b751ef2744b709a8c14c3c718321a3cc3800af8a5b450',
    (LINK_BASE, 'best-fit', '1'): 'a22aa4e826ef1d73defe0054332b2c455eab9c9ae342392fdddbb89fcaa38840',
}


def header(kind, commands):
    body = b''.join(commands)
    return pack('<8I', 0xfeedfacf, 0x0100000c, 2, kind, len(commands), len(body), 0, 0) + body


def segment(address, name, size, sections=(), offset=None):
    offset = address if offset is None else offset
    body = b''.join(pack('<16s16sQQ8I', sec.encode(), name.encode(), va, length, fileoff,
                         0, 0, 0, 0, 0, 0, 0) for sec, va, length, fileoff in sections)
    return pack('<2I16s4Q4I', 0x19, 72 + len(body), name.encode(), address, size,
                offset, size, 5, 5, len(sections), 0) + body


def entry(identifier, offset):
    name = identifier.encode() + b'\0'
    name = name.ljust((len(name) + 7) & -8, b'\0')
    return pack('<IIQQII', 0x80000035, 32 + len(name), STOCK + offset, offset, 32, 0) + name


def put(data, offset, contents):
    data[offset:offset + len(contents)] = contents


def symbols(data, offset, items):
    table, strings = bytearray(), bytearray(b'\0')
    for name, kind, section, value in items:
        table.extend(pack('<IBBHQ', len(strings), kind, section, 0, value))
        strings.extend(name.encode() + b'\0')
    put(data, offset, table + strings)
    return pack('<6I', 2, 24, offset, len(items), offset + len(table), len(strings))


def collection(two_pages=False, overlap=False):
    data = bytearray(0x290000)
    kernel_map = {
        '__TEXT': (0x8000, PAGE), '__DATA_CONST': (0x40000, PAGE), '__LASTDATA_CONST': (0x54000, PAGE),
        '__TEXT_EXEC': (0xd0000, PAGE), '__KLD': (0xf4000, PAGE), '__LAST': (0xf8000, PAGE),
        '__KLDDATA': (0x230000, PAGE), '__DATA': (0x234000, PAGE), '__BOOTDATA': (0x244000, PAGE),
        '__LINKINFO': (0x280000, PAGE), '__LINKEDIT': (0x284000, 3 * PAGE),
    }
    text = 0x90000 if overlap else 0xac000
    amfi_map = {'__TEXT': (0x38000, PAGE), '__TEXT_EXEC': (text, PAGE),
                '__DATA_CONST': (0x58000, PAGE), '__DATA': (0x260000, PAGE), '__LINKEDIT': (0x284000, 3 * PAGE)}
    amfi_const, amfi_data = amfi_map['__DATA_CONST'][0], amfi_map['__DATA'][0]
    meta = [{'CFBundleIdentifier': AMFI, '_PrelinkExecutableLoadAddr': STOCK + 0x38000 - (1 << 64),
             '_PrelinkKmodInfo': STOCK + amfi_data - (1 << 64), 'OSBundleLibraries': {}}]
    info = plistlib.dumps({'_PrelinkInfoDictionary': meta})
    put(data, 0x100000, info)
    apple = [segment(STOCK + start, name, size, offset=start) for name, (start, size) in kernel_map.items()]
    apple.append(symbols(data, 0x284000, [(IMPORT, 0xf, 1, STOCK + 0xd0000), (SHIFT, 0xf, 1, STOCK + 0x40000)]))
    put(data, 0x8000, header(2, apple))
    amfi = [segment(STOCK + start, name, size, offset=start) for name, (start, size) in amfi_map.items()]
    put(data, 0x38000, header(11, amfi))
    pack_into('<Q', data, amfi_data + 156, STOCK + 0x38000)
    pack_into('<I', data, text, 0x94000000 | (0xd0000 - text) // 4)
    pack_into('<Q', data, amfi_const, 0x40000 | 0x81231234 << 32)
    starts = [0xffff] * 12
    starts[(amfi_const - 0x40000) // PAGE] = 0
    fixups = pack('<7I', 0, 28, 0, 0, 0, 1, 0) + pack('<II', 1, 8)
    fixups += pack('<IHHQIH', 46, PAGE, 8, 0x40000, 0, len(starts)) + pack('<12H', *starts)
    put(data, 0x284400, fixups)
    head_size = PAGE * (2 if two_pages else 1)
    top = [
        segment(STOCK, '__TEXT', head_size, offset=0),
        segment(STOCK + head_size, '__PRELINK_TEXT', 0x40000 - head_size, offset=head_size),
        segment(STOCK + 0x40000, '__DATA_CONST', 0x30000, offset=0x40000),
        segment(STOCK + 0x74000, '__TEXT_EXEC', 0x8c000, offset=0x74000),
        segment(STOCK + 0x100000, '__PRELINK_INFO', 0x120000,
                [('__info', STOCK + 0x100000, len(info), 0x100000)], offset=0x100000),
        segment(STOCK + 0x220000, '__DATA', 0x60000, offset=0x220000),
        segment(STOCK + 0x280000, '__LINKEDIT', 0x10000, offset=0x280000),
    ]
    if two_pages:
        top.insert(3, segment(STOCK + (text if overlap else 0x70000), '__DATA_SPTM', PAGE,
                              offset=text if overlap else 0x70000))
    top.extend((entry(KERNEL, 0x8000), entry(AMFI, 0x38000), pack('<4I', 0x80000034, 16, 0x284400, len(fixups))))
    put(data, 0, header(12, top))
    return data


def replacement_kernel(text=(0xe0000, PAGE), base=BASE, data_start=0x21c000):
    data = bytearray(0x40000)
    layout = [
        ('__TEXT', 0x4000, PAGE), ('__DATA_CONST', 0x40000, PAGE), ('__LASTDATA_CONST', 0x54000, PAGE),
        ('__TEXT_EXEC', *text), ('__KLD', 0xf4000, PAGE), ('__LAST', 0xf8000, PAGE),
        ('__KLDDATA', data_start, PAGE), ('__DATA', data_start + PAGE, PAGE), ('__BOOTDATA', 0x234000, PAGE),
        ('__PRELINK_DATA', 0x248000, 0), ('__LINKINFO', 0x280000, PAGE), ('__LINKEDIT', 0x284000, PAGE),
    ]
    commands = []
    for i, (name, start, size) in enumerate(layout):
        fileoff = i * PAGE
        sections = [('__thread_starts', base + start + 0x800, 8, 0x800)] if name == '__TEXT' else []
        commands.append(segment(base + start, name, size, sections, fileoff))
    commands.append(symbols(data, 0x3c000, [
        (IMPORT, 0xf, 1, base + 0xe0000), (SHIFT, 0xf, 1, base + 0x40100), (REPLACEMENT, 0xf, 1, base + 0x40108),
    ]))
    put(data, 0, header(2, commands))
    put(data, 0x800, pack('<2I', 0, 0xffffffff))
    return data


def native_object(size, log_format=None):
    data = bytearray(0x1000)
    specs = [
        ('__text', '__TEXT', 0, pack('<2I', 0x94000000, 0xd65f03c0), 0x400, 0x700, 1),
        ('__const', '__DATA', 8, b'f' * size, 0x420, 0, 0),
        ('__data', '__DATA', 8 + size, pack('<Q', 0), 0x650, 0x708, 1),
    ]
    if log_format is not None:
        specs.append(('__cstring', '__TEXT', 16 + size, log_format + b'\0', 0x600, 0, 0))
    sections = []
    for name, seg, address, contents, offset, relocoff, count in specs:
        sections.append(pack('<16s16sQQ8I', name.encode(), seg.encode(), address, len(contents),
                             offset, 3, relocoff, count, 0, 0, 0, 0))
        put(data, offset, contents)
    reloc = 3 | 1 << 27
    put(data, 0x700, pack('<4I', 0, reloc | 2 << 28 | 2 << 25 | 1 << 24, 0, reloc | 3 << 25))
    raw = pack('<2I16s4Q4I', 0x19, 72 + 80 * len(sections), b'', 0, 0, 0, 0, 7, 7, len(sections), 0)
    symtab = symbols(data, 0x800, [('_start', 0xf, 1, 0), ('_stop', 0xf, 1, 4),
                                  ('_firmware', 0xf, 2, 8), (IMPORT, 1, 0, 0)])
    put(data, 0, header(1, [raw + b''.join(sections), symtab]))
    return data


class OwnedKCTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.base = self.root / 'base.bin'
        self.kernel = self.root / 'kernel.macho'
        self.kernel.write_bytes(replacement_kernel())
        self.descriptors = []
        for name, size in (('Small', 24), ('Large', 384), ('Codeless', 0)):
            spec = dict(name=name, bundle=f'com.unixnu.driver.{name}', libraries={}, personalities={})
            if size:
                obj, objects = self.root / f'{name}.o', self.root / f'{name}.objects'
                obj.write_bytes(native_object(size))
                objects.write_text(json.dumps([str(obj)]))
                spec.update(objects=str(objects), start='_start', stop='_stop')
            descriptor = self.root / f'{name}.json'
            descriptor.write_text(json.dumps(spec))
            self.descriptors.append(descriptor)

    def run_tool(self, file, *args, **options):
        env = {name: value for name, value in os.environ.items() if not name.startswith(('KC_', 'PIANO_'))}
        return subprocess.run([sys.executable, HERE / file, *args], capture_output=True, text=True,
                              env=env | options, timeout=20)

    def test_layout_pair_has_relink_flags_and_input_hashes(self):
        self.base.write_bytes(collection(two_pages=True))
        shell = self.root / 'segaddrs.sh'
        result = self.run_tool('kc_layout.py', self.base, self.kernel, '--write', shell)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        layout = json.loads(shell.with_suffix('.json').read_text())
        self.assertEqual(layout['base_kc_sha256'], hashlib.sha256(self.base.read_bytes()).hexdigest())
        self.assertEqual(layout['layout_reference_kernel_sha256'], hashlib.sha256(self.kernel.read_bytes()).hexdigest())
        self.assertEqual(layout['DATA_CONST_START'], 0x40000)
        self.assertEqual(layout['DATA_START'], PLANNED_DATA)
        flags = subprocess.check_output(['bash', shell], text=True)
        self.assertIn(f'-Wl,-segaddr,__TEXT,{BASE + PAGE:#x}', flags)
        self.assertIn(f'-Wl,-segaddr,__KLDDATA,{BASE + PLANNED_DATA:#x}', flags)

    def test_kernel_text_takes_the_pages_the_kept_kexts_leave_below_kld(self):
        self.base.write_bytes(collection())  # AMFI's text ends at 0xb0000; __KLD is at 0xf4000
        shell = self.root / 'segaddrs.sh'
        result = self.run_tool('kc_layout.py', self.base, self.kernel, '--write', shell)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        flags = subprocess.check_output(['bash', shell], text=True)
        # One page of reference text plus the margin plans 0xe0000; the pages below it were left unused.
        self.assertIn(f'-Wl,-segaddr,__TEXT_EXEC,{BASE + 0xb0000:#x}', flags)
        self.assertIn(f'-Wl,-segaddr,__KLD,{BASE + 0xf4000:#x}', flags)
        self.assertEqual(json.loads(shell.with_suffix('.json').read_text())['DATA_START'], PLANNED_DATA)
        # 0x18000 of text outgrows reference + margin (0x14000): it overlaps __KLD from 0xe0000 and
        # fits from 0xb0000. Nothing else about the linked kernel changes.
        for start, fits in ((0xe0000, False), (0xb0000, True)):
            self.kernel.write_bytes(replacement_kernel(text=(start, 0x18000)))
            result = self.run_tool('kc_layout.py', self.base, self.kernel, '--check-linked')
            self.assertEqual(result.returncode == 0, fits, result.stdout + result.stderr)
            self.assertEqual('overlap __TEXT_EXEC / __KLD' in result.stdout, not fits, result.stdout)
        # --check-linked reads the base from the kernel: the same layout linked at the -64 GiB base checks the same.
        self.kernel.write_bytes(replacement_kernel(text=(0xb0000, 0x18000), base=LEGACY_LINK_BASE))
        result = self.run_tool('kc_layout.py', self.base, self.kernel, '--check-linked')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        # --write plans at LINK_BASE unless --base names another.
        result = self.run_tool('kc_layout.py', self.base, self.kernel, '--write', shell, '--base', hex(LEGACY_LINK_BASE))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(f'-Wl,-segaddr,__TEXT,{LEGACY_LINK_BASE + PAGE:#x}', subprocess.check_output(['bash', shell], text=True))

    def test_the_link_base_is_the_build_s(self):
        import kc_fixture
        self.assertEqual(BASE, LINK_BASE)
        self.assertEqual(kc_fixture.BASE, LINK_BASE)
        repo = HERE.parents[1]
        self.assertIn(f'ARM64_LINK_ADDR={LINK_BASE:#x} ', (repo / 'tooling/kernel/native-make.sh').read_text())
        self.assertIn(f'base={LINK_BASE:#x} ', (repo / 'tooling/kernel/vma2-segaddrs.sh').read_text())
        self.assertNotIn(f'{LEGACY_LINK_BASE:#x}', (repo / 'tooling/kernel/native-make.sh').read_text())

    def test_xml_fixups_imports_and_native_placement(self):
        for two_pages in (False, True):
            self.base.write_bytes(collection(two_pages))
            for base, mode, const in EXPECTED_SHA256:
                self.kernel.write_bytes(replacement_kernel(base=base))
                with self.subTest(two_pages=two_pages, base=hex(base), mode=mode, const=const):
                    output = self.root / 'owned.bin'
                    result = self.run_tool('kc-build.py', self.base, self.kernel, output, '--keep', AMFI, '--native',
                                           *self.descriptors, KC_NATIVE_PLACEMENT=mode, KC_NATIVE_CONST_TO_TEXT=const)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    checked = self.run_tool('check-kc-output.py', output, *self.descriptors)
                    self.assertEqual(checked.returncode, 0, checked.stdout + checked.stderr)
                    data = output.read_bytes()
                    self.assertEqual(hashlib.sha256(data).hexdigest(), EXPECTED_SHA256[base, mode, const])
                    kc = Kernelcache(data)
                    self.assertEqual(kc.base, base)
                    self.assertIn(f'base {base:#x}', result.stdout)
                    rows = {row['CFBundleIdentifier']: row for row in prelink_info(kc)['_PrelinkInfoDictionary']}
                    meta = next(seg for seg in kc.segments if seg['name'] == '__PRELINK_INFO')
                    self.assertTrue(kc.section_data(meta['sections'][0]).startswith(b'<?xml '))
                    self.assertNotIn('com.unixnu.driver.Codeless', kc.entries)
                    self.assertNotIn('_PrelinkExecutableLoadAddr', rows['com.unixnu.driver.Codeless'])
                    self.assertNotIn('__DATA_SPTM', {seg['name'] for seg in kc.segments})
                    chains = {site: (target, auth, diversity) for site, _, target, auth, diversity, *_ in kc.chained_sites()}
                    self.assertEqual(chains[base + 0x58000], (base + 0x40108, True, 0x1234))
                    for name in ('Small', 'Large'):
                        macho = kc.macho(f'com.unixnu.driver.{name}')
                        segs = {seg['name']: seg for seg in macho['segments']}
                        expected = '__TEXT' if const == '1' else '__DATA_CONST'
                        self.assertIn('__const', {sec['name'] for sec in segs[expected]['sections']})
                        data_address = segs['__DATA']['va']
                        self.assertEqual(chains[data_address + 0xd0], (base + 0xe0000, False, 0))
                        self.assertEqual(chains[data_address + 180], (segs['__TEXT_EXEC']['va'], True, 0xe4fe))

    def test_values_of_an_apple_personality_come_from_the_linked_macos(self):
        take = runpy.run_path(str(HERE / 'kc_prelink.py'))['with_apple_values']
        apple = [{'CFBundleIdentifier': 'com.apple.pad', 'IOKitPersonalities': {'Built-in': {
            'Curves': [1, 2], 'IOClass': 'Apple', 'DefaultMultitouchProperties': {'Curves': [3], 'Other': 4}}}}]
        ours = {'bundle': 'b', 'personalities': {'Pad': {'IOClass': 'Ours', 'DefaultMultitouchProperties': {'rate': 120}}},
                'apple_values': {'Pad': {'bundle': 'com.apple.pad', 'personality': 'Built-in', 'keys': ['Curves', 'Missing']}}}
        self.assertEqual(take(ours, apple)['personalities'],
                         {'Pad': {'IOClass': 'Ours', 'Curves': [1, 2], 'DefaultMultitouchProperties': {'rate': 120, 'Curves': [3]}}})
        self.assertEqual(take(ours, [])['personalities'], ours['personalities'])    # another macOS without that entry
        self.assertNotIn('Curves', ours['personalities']['Pad'])

    def test_native_placement_tries_a_larger_gap_when_best_fit_runs_out(self):
        placement = runpy.run_path(str(HERE / 'kc-build.py'))['NativePlacement']
        segments = '__TEXT', '__TEXT_EXEC', '__DATA_CONST', '__DATA'

        def plan(sizes, *gaps):
            """The offsets of SIZES in GAPS (their sizes), one 0x1000 above another."""
            regions = {name: (at * 0x100000, (at + 1) * 0x100000) for at, name in enumerate(segments)}
            low = regions['__DATA'][0]
            occupied, at = [], low
            for gap in gaps:
                occupied.append((at + gap, at + 0x1000))
                at += 0x1000
            occupied.append((at, regions['__DATA'][1]))
            kexts = [({'bundle': f'kext{i}'}, SimpleNamespace(sizes={**dict.fromkeys(segments, 0x10), '__DATA': size}))
                     for i, size in enumerate(sizes)]
            return [row['__DATA'] - BASE - low for row in placement(regions, occupied, 'best-fit').plan(kexts)]
        self.assertEqual(plan([0x80, 0x50], 0x200, 0x90), [0x1000, 0])          # each in its smallest gap
        # 0x60 in the gap of 0x70 leaves no room for the second 0x30.
        self.assertEqual(plan([0x60, 0x40, 0x30, 0x30], 0x70, 0x90), [0x1000, 0, 0x40, 0x1060])
        with self.assertRaisesRegex(LinkError, r'kext1: no room for its 0x50-byte native __DATA \(largest gap 0x40'):
            plan([0x50, 0x50], 0x90)

    def test_kext_uuid_tracks_log_string_changes(self):
        self.base.write_bytes(collection())
        bundle = 'com.unixnu.driver.Small'
        output = self.root / 'owned.bin'
        uuids = []
        for log_format in (b'Small: %u', b'Small: %u', b'Small: %s'):
            (self.root / 'Small.o').write_bytes(native_object(24, log_format))
            result = self.run_tool('kc-build.py', self.base, self.kernel, output, '--keep', AMFI,
                                   '--native', *self.descriptors)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            kc = Kernelcache(output.read_bytes())
            macho = kc.macho(bundle)
            uuid = next(kc.data[pos + 8:pos + 24]
                        for cmd, pos, _ in load_commands(kc.data, macho['header_at']) if cmd == 0x1b)
            row = next(row for row in prelink_info(kc)['_PrelinkInfoDictionary'] if row['CFBundleIdentifier'] == bundle)
            self.assertEqual(uuid, row['OSBundleUUID'])
            cstrings = next(sec for seg in macho['segments'] for sec in seg['sections'] if sec['name'] == '__cstring')
            self.assertEqual(kc.section_data(cstrings), log_format + b'\0')
            uuids.append(uuid)
        self.assertEqual(uuids[0], uuids[1])
        self.assertNotEqual(uuids[1], uuids[2])

    def test_space_caps_data_const_gap_at_region_end(self):
        for low, occupied_start, occupied_end, gap_end in (
            (0x58000, 0x58000, 0x5cdf0, 0x70000),
            (0x5cde9, 0x6fff9, 0x70000, 0x6fff0),
        ):
            with self.subTest(low=hex(low)):
                data = collection()
                put(data, 0x8000, header(2, [
                    segment(STOCK + offset, name, size, offset=offset)
                    for name, offset, size in (
                        ('__LASTDATA_CONST', 0x54000, low - 0x54000), ('__TEXT_EXEC', 0xd0000, PAGE),
                        ('__PRELINK_DATA', 0x248000, 0),
                    )
                ]))
                put(data, 0x38000, header(11, [
                    segment(STOCK + occupied_start, '__DATA_CONST', occupied_end - occupied_start, offset=occupied_start),
                    segment(STOCK + 0x74000, '__TEXT_EXEC', PAGE, offset=0x74000),
                ]))
                self.base.write_bytes(data)
                report = self.root / 'space.json'
                gap_size = gap_end - 0x5cdf0
                result = self.run_tool('../k27/kc-space.py', self.base, '--top', '0', '--json', report,
                                       '--fit', f'DATA_CONST={gap_size}', '--fit', f'DATA_CONST={gap_size + 16}')
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                space = json.loads(report.read_text())
                region = space['regions']['__DATA_CONST']
                self.assertEqual(region['high'], '0x70000')
                self.assertEqual(region['largest_gap'], gap_size)
                self.assertEqual(region['top_gaps'], [{'at': '0x5cdf0', 'bytes': gap_size}])
                self.assertEqual([fit['at'] for fit in space['fit']], ['0x5cdf0', None])

    def test_explicit_layout_is_bound_to_its_base(self):
        self.base.write_bytes(collection())
        shell = self.root / 'segaddrs.sh'
        result = self.run_tool('kc_layout.py', self.base, self.kernel, '--write', shell)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        output = self.root / 'owned.bin'
        layout = str(shell.with_suffix('.json'))
        self.kernel.write_bytes(replacement_kernel(data_start=PLANNED_DATA))  # linked where the plan puts it
        result = self.run_tool('kc-build.py', self.base, self.kernel, output, '--keep', AMFI, KC_SEGADDRS_JSON=layout)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.base.write_bytes(collection(two_pages=True))
        result = self.run_tool('kc-build.py', self.base, self.kernel, output, '--keep', AMFI, KC_SEGADDRS_JSON=layout)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn('refers to a different base KC', result.stderr)

    def test_unused_top_level_segment_cannot_contain_a_retained_kext(self):
        self.base.write_bytes(collection(two_pages=True, overlap=True))
        output = self.root / 'bad.bin'
        result = self.run_tool('kc-build.py', self.base, self.kernel, output, '--keep', AMFI)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn('top-level segment __DATA_SPTM is not rebuilt, but holds', result.stderr)
        self.assertFalse(output.exists())

    def test_pac_discriminator(self):
        self.assertEqual(siphash24(bytes(range(16)), bytes(range(15))), 0xa129ca6149be45e5)
        self.assertEqual(discriminator('_ZN10IOService5startEPS_'), 0x9d8a)

    def test_strict_vtable_rejects_wrong_declaration_discriminator(self):
        check = runpy.run_path(str(HERE / 'kc-build.py'))['check_vtable']
        kc = SimpleNamespace(base=STOCK, macho=lambda name: name,
                             symbols=lambda _: [('__ZTV4Base', 0xf, 1, 0, STOCK + 0x100)])
        spec = dict(base='Base', base_kext='fixture', **{'class': 'Demo'}, slots=1, check_pac=True)
        definitions = {'__ZTV4Demo': BASE + 0x200}
        segments = {'__TEXT_EXEC': {'va': BASE + 0x400, 'data': b'\0' * 32}}
        stock = {BASE + 0x110: (BASE + 0x300, True, 0x6497, True, 0)}
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            check(kc, spec, definitions, [(BASE + 0x210, BASE + 0x400, True, 0x6497, True, 0)], segments, stock, {})
            with self.assertRaisesRegex(LinkError, 'Demo: strict vtable check failed'):
                check(kc, spec, definitions, [(BASE + 0x210, BASE + 0x400, True, 0xa9a3, True, 0)], segments, stock, {})
        self.assertIn('0 problem slots', output.getvalue())
        self.assertIn('vtable slot 0: driver PAC', output.getvalue())

    def test_kernel_vtable_uses_linked_symbols_and_threaded_pointers(self):
        check = runpy.run_path(str(HERE / 'kc-build.py'))['check_vtable']
        spec = {'base': 'Base', 'base_kext': 'com.apple.kernel', 'class': 'Demo',
                'slots': 1, 'check_pac': True}
        definitions = {'__ZTV4Demo': BASE + 0x200}
        kernel_symbols = {'__ZTV4Base': [BASE + 0x100]}
        segments = {'__TEXT_EXEC': {'va': BASE + 0x400, 'data': b'\0' * 32}}
        base_sites = {BASE + 0x110: (BASE + 0x300, True, 0x6497, True, 0)}
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            check(None, spec, definitions, [(BASE + 0x210, *base_sites[BASE + 0x110])],
                  segments, base_sites, kernel_symbols)
            with self.assertRaisesRegex(LinkError, 'Demo: strict vtable check failed'):
                check(None, spec, definitions, [(BASE + 0x210, BASE + 0x308, True, 0x6497, True, 0)],
                      segments, base_sites, kernel_symbols)
        self.assertIn('0 problem slots', output.getvalue())
        self.assertIn('1 problem slots', output.getvalue())


if __name__ == '__main__':
    unittest.main()
