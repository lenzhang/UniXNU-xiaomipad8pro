#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Row 34: udf and webdav lie under the kernel's text. Their code moves in the base, through the real build script."""

import hashlib
import json
import os
from pathlib import Path
import shutil
from struct import pack_into, unpack_from
import subprocess
import tempfile
import unittest

from row34_fixture import (BASE, CODE_SIZE, CONST, DROPPED, EXEC, HELPER, HID, L2TP, LIBRARIES, PAGE, PPP, SEVEN, START, STOCK,
                           TOOLS, UDF, WEBDAV, owned, run, slot, stock, tools_with_keep, uleb)
from fileset_kc import Kernelcache, load_commands
from kc_layout import prelink_info
from kc_move import pc_relative
from row34_inventory import problems

REPO = TOOLS.parents[1]
KEEP = (TOOLS / 'kc-keep.txt').read_text().split()
MOVED = {UDF: 0x84230, WEBDAV: 0x85030}     # the dropped kext's code, the smallest gap, each at its offset in the page
TEXT = 0xe0000                              # the replacement kernel's one page of text


def targets(words, at):
    """Where each PC-relative operand of WORDS at AT points."""
    return [pc_relative(word, at + 4 * i) for i, word in enumerate(words)]


class RelocateTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        self.base, self.kernel, self.output = (self.root / name for name in ('base.bin', 'kernel.macho', 'out.bin'))
        self.base.write_bytes(stock())
        self.kernel.write_bytes(owned.replacement_kernel())

    def move(self, *extra):
        return run(TOOLS / 'kc_layout.py', self.base, self.kernel, '--check-linked', '--move', *extra)

    def build(self):
        """tooling/kc/build-kc-k27.sh in a scratch repository, with the pin of the synthetic base and one native kext."""
        repo = self.root / 'repo'
        shutil.copytree(TOOLS, repo / 'tooling/kc', ignore=shutil.ignore_patterns('__pycache__', 'tests'))
        for name in ('tooling/repro/k27-inputs.py', 'tooling/k27/check-native-kexts.py', 'tooling/k27/kc-space.py'):
            (repo / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(REPO / name, repo / name)
        for name in ('check-kext-imports.py', 'check-kext-sysctls.py', 'check-args-defaults.py'):   # gates of our own kexts
            (repo / 'tooling/k27' / name).touch()
        data = self.base.read_bytes()
        pin = {'size': len(data), 'sha256': hashlib.sha256(data).hexdigest()}
        (repo / 'tooling/repro/pins.json').write_text(json.dumps({'kernelcache': pin, 'k27': {'kernelcache': pin}}))
        objects = repo / 'out/native-kexts'
        objects.mkdir(parents=True)
        (objects / 'Small.o').write_bytes(owned.native_object(24))
        (objects / 'Small.objects').write_text(json.dumps([str(objects / 'Small.o')]))
        descriptor = repo / 'Small.json'
        descriptor.write_text(json.dumps(dict(name='Small', bundle='com.unixnu.driver.Small', libraries={}, personalities={},
                                              objects=str(objects / 'Small.objects'), start='_start', stop='_stop')))
        env = {name: value for name, value in os.environ.items() if not name.startswith(('KC_', 'PIANO_', 'K27', 'NATIVE'))}
        env.update(HOME=str(self.root), KC_BASE=str(self.base), LLVM_NM='/usr/bin/true')
        return subprocess.run(['bash', repo / 'tooling/kc/build-kc-k27.sh', self.kernel, self.output, descriptor],
                              cwd=repo, env=env, capture_output=True, text=True, timeout=60)

    def test_the_build_keeps_all_seven_and_ppp(self):
        before = self.base.read_bytes()
        result = self.build()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(self.base.read_bytes() == before)       # the pinned base stays, its copy moves
        data = self.output.read_bytes()
        kc = Kernelcache(data)
        self.assertLessEqual({*SEVEN, PPP, 'com.unixnu.driver.Small'}, kc.entries.keys())
        self.assertNotIn(DROPPED, kc.entries)
        self.assertEqual(problems(kc, prelink_info(kc)['_PrelinkInfoDictionary'], SEVEN), [])
        kernel = kc.macho('com.apple.kernel')
        text = next(seg for seg in kernel['segments'] if seg['name'] == '__TEXT_EXEC')
        source = self.kernel.read_bytes()
        self.assertEqual(text['va'], BASE + TEXT)
        self.assertEqual(data[TEXT:TEXT + PAGE], source[3 * PAGE:4 * PAGE])         # nothing of a kext in the kernel's text
        chains = {site: (target, auth, diversity) for site, _, target, auth, diversity, *_ in kc.chained_sites()}
        used = []
        for name in kc.entries:
            used += [(seg['va'], seg['va'] + seg['size'], name) for seg in kc.macho(name)['segments']
                     if seg['size'] and seg['name'] != '__LINKEDIT']
        used.sort()
        for (_, end, left), (start, _, right) in zip(used, used[1:]):
            self.assertLessEqual(end, start, (left, right))
        for name in (HID, PPP, *SEVEN):
            with self.subTest(name=name):
                at, size = MOVED.get(name, EXEC[name]), CODE_SIZE[name]
                macho = kc.macho(name)
                segments = {seg['name']: seg for seg in macho['segments']}
                code_segment, section = segments['__TEXT_EXEC'], segments['__TEXT_EXEC']['sections'][0]
                for part in (code_segment, section):
                    self.assertEqual((part['va'] - BASE, part['size'], part['fileoff']), (at, size, at))
                self.assertEqual(at % PAGE, EXEC[name] % PAGE)
                words = unpack_from(f'<{size // 4}I', data, at)
                old = unpack_from(f'<{size // 4}I', before, EXEC[name])
                for i, (now, was) in enumerate(zip(targets(words, BASE + at), targets(old, STOCK + EXEC[name]))):
                    if was is None:
                        self.assertEqual(words[i], old[i])
                        continue
                    target = was[0] - STOCK
                    if not was[1] and EXEC[name] <= target < EXEC[name] + size or was[1] and target == EXEC[name] & ~0xfff:
                        target += at - EXEC[name]                                   # inside its code: moved with it
                    self.assertEqual(now, (BASE + target, was[1]), hex(i * 4))
                symbols = {symbol: value - BASE for symbol, _, sect, _, value in kc.symbols(macho) if sect}
                self.assertEqual(symbols, {f'_{name.rsplit(".", 1)[1]}_start': at + START, '_helper': at + HELPER,
                                           '_const': slot(name, CONST) + 0x100})
                blob = next(unpack_from('<2I', data, pos + 8) for cmd, pos, _ in load_commands(data, macho['header_at'])
                            if cmd == 0x26)
                self.assertEqual(data[blob[0]:blob[0] + blob[1]].rstrip(b'\0'),
                                 uleb([at + START - slot(name, 0x1c000), HELPER - START]))
                site, libraries = BASE + slot(name, CONST), LIBRARIES[name]
                expected = [(TEXT, False, 0), *((EXEC[library], False, 0) for library in libraries),
                            (at + START, False, 0), (at + HELPER, True, 0xc0de)]
                self.assertEqual([chains[site + 8 * i] for i in range(len(expected))],
                                 [(BASE + target, auth, diversity) for target, auth, diversity in expected])

    def test_the_plan_leaves_the_kernel_where_it_was(self):
        """The planner gives the relink the addresses of a list without udf and webdav: the kernel is not linked again."""
        plans = []
        for name, keep in (('without', [root for root in KEEP if root not in (UDF, WEBDAV)]), ('with', KEEP)):
            (self.root / name).mkdir()
            shell = self.root / name / 'segaddrs.sh'
            result = run(tools_with_keep(self.root / name, keep) / 'kc_layout.py', self.base, self.kernel, '--write', shell)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            plans.append(shell.read_bytes())
        self.assertEqual(*plans)
        self.assertIn(f'-segaddr,__TEXT_EXEC,{BASE + 0xcc000:#x}'.encode(), plans[0])       # above IOHIDFamily's code

    def test_the_former_list_moves_nothing(self):
        """Rollback: without udf and webdav on the list the builder gets the base as it is."""
        layout = tools_with_keep(self.root, [root for root in KEEP if root not in (UDF, WEBDAV)]) / 'kc_layout.py'
        before = self.base.read_bytes()
        result = run(layout, self.base, self.kernel, '--check-linked', '--move')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(self.base.read_bytes() == before)

    def test_code_goes_only_where_the_kernel_maps_kexts(self):
        """The pages between the kernel's text and __KLD are not mapped with the kexts' code, however well they fit."""
        self.base.write_bytes(stock(exec_at={UDF: 0xe0000, WEBDAV: 0xe1000}, code_size={DROPPED: 0x1000, HID: 0x7000}))
        self.kernel.write_bytes(owned.replacement_kernel(text=(0xe0000, 0x12000)))        # 0x2000 left before __KLD
        result = self.move()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        kc = Kernelcache(self.base.read_bytes())
        for name in (UDF, WEBDAV):
            code_segment = next(seg for seg in kc.macho(name)['segments'] if seg['name'] == '__TEXT_EXEC')
            self.assertLess(code_segment['va'] - kc.base + code_segment['size'], 0xe0000)

    def refused(self, message):
        before = self.base.read_bytes()
        result = self.move()
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn(message, result.stdout + result.stderr)
        self.assertTrue(self.base.read_bytes() == before)

    def test_an_operand_that_leaves_the_kext_stops_the_move(self):
        self.base.write_bytes(stock(poke={EXEC[UDF] + 0x80: 0x94000000 | (0xd0000 - EXEC[UDF] - 0x80) // 4 & 0x3ffffff}))
        self.refused(f'{UDF} cannot move: the instruction at {STOCK + EXEC[UDF] + 0x80:#x} reaches {STOCK + 0xd0000:#x}')

    def test_a_kext_that_branches_into_moved_code_stops_the_move(self):
        places = {PPP: 0xe2000}
        branch = 0x94000000 | (0xe2000 - EXEC[L2TP] - 0x80) // 4
        self.base.write_bytes(stock(exec_at=places))
        self.assertEqual(self.move().returncode, 0)
        self.base.write_bytes(stock(exec_at=places, poke={EXEC[L2TP] + 0x80: branch}))
        self.refused(f'{PPP} cannot move: the instruction at {STOCK + EXEC[L2TP] + 0x80:#x}')

    def test_no_gap_and_no_other_segment(self):
        others = [name for name in LIBRARIES if name not in (HID, UDF, WEBDAV)]
        packed = {name: 0x74000 + i * 0x1000 for i, name in enumerate(others)} | {HID: 0x7a000}      # to 0xdf000
        self.base.write_bytes(stock(leave_out=(DROPPED,), exec_at=packed, code_size={HID: 0x65000}))
        self.refused(f'no gap of {CODE_SIZE[WEBDAV]:#x} bytes for its code')
        self.base.write_bytes(stock())
        kernel = owned.replacement_kernel()
        for cmd, pos, _ in load_commands(kernel):
            if cmd == 0x19 and kernel[pos + 8:pos + 24].rstrip(b'\0') == b'__LASTDATA_CONST':
                pack_into('<Q', kernel, pos + 32, 2 * PAGE)                         # into the kexts' __DATA_CONST
        self.kernel.write_bytes(kernel)
        self.refused('CONFLICT kexts')

    def test_the_builder_alone_does_not_write_the_kernel_over_a_kext(self):
        result = run(TOOLS / 'kc-build.py', self.base, self.kernel, self.output, '--keep', *KEEP)
        self.assertEqual(result.returncode, 1, result.stdout)
        self.assertIn('overlap at 0xe0230', result.stderr)
        self.assertFalse(self.output.exists())


if __name__ == '__main__':
    unittest.main()
