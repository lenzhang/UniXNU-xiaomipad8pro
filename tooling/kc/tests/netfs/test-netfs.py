#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Row N17: SMB, NFS and the automounter through the real build script, on a synthetic collection."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from netfs_fixture import (ADDED, ANALYTICS, AUTOFS, COMPRESSION, CORECRYPTO, DIRECT_CALL, LIBRARIES, NFS, ROOTS, SMBFS, TEXT,
                           TRIGGERS, UNDER, relocate, row34, stock)
from fileset_kc import Kernelcache
from kc_layout import BASE, prelink_info
from kc_move import pc_relative
from row34_inventory import load_order, problems

TOOLS, owned, run = row34.TOOLS, row34.owned, row34.run
KEEP = (TOOLS / 'kc-keep.txt').read_text().split()
BEFORE = [name for name in KEEP if name not in ROOTS]


def kext_rows(kc):
    return prelink_info(kc)['_PrelinkInfoDictionary']


class NetworkFileSystems(unittest.TestCase):
    build = relocate.RelocateTests.build        # tooling/kc/build-kc-k27.sh in a scratch repository, with the real keep list

    def setUp(self, **options):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        self.base, self.kernel, self.output = (self.root / name for name in ('base.bin', 'kernel.macho', 'out.bin'))
        self.base.write_bytes(stock(**options))
        self.kernel.write_bytes(owned.replacement_kernel(text=TEXT))

    def link(self, keep):
        """The layout step and the builder with another list. The base is written anew: the move rewrites it."""
        self.base.write_bytes(stock())
        directory = tempfile.TemporaryDirectory(dir=self.root)
        self.addCleanup(directory.cleanup)
        tools = row34.tools_with_keep(directory.name, keep)
        for args in ((tools / 'kc_layout.py', self.base, self.kernel, '--check-linked', '--move'),
                     (tools / 'kc-build.py', self.base, self.kernel, self.output, '--keep', *keep)):
            result = run(*args)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return Kernelcache(self.output.read_bytes())

    def test_the_build_keeps_the_three_with_their_libraries(self):
        result = self.build()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        data = self.output.read_bytes()
        kc = Kernelcache(data)
        self.assertLessEqual({*ROOTS, TRIGGERS, COMPRESSION, CORECRYPTO, ANALYTICS}, kc.entries.keys())
        self.assertEqual(problems(kc, kext_rows(kc), ROOTS), [])
        order = load_order(kext_rows(kc), ROOTS)
        for name in ROOTS:
            for library in LIBRARIES[name]:
                self.assertLess(order.index(library), order.index(name))

        self.assertEqual(data[TEXT[0]:sum(TEXT)], self.kernel.read_bytes()[3 * row34.PAGE:3 * row34.PAGE + TEXT[1]])
        code = {name: next(seg for seg in kc.macho(name)['segments'] if seg['name'] == '__TEXT_EXEC') for name in kc.entries
                if name in row34.EXEC}
        at = {name: seg['va'] - BASE for name, seg in code.items()}
        self.assertEqual({name for name in at if at[name] != row34.EXEC[name]}, set(UNDER))
        self.assertTrue(all(at[name] + row34.CODE_SIZE[name] <= TEXT[0] for name in UNDER))
        chains = {site: target - BASE for site, _, target, *_ in kc.chained_sites()}
        for name in (*ROOTS, TRIGGERS, COMPRESSION):
            with self.subTest(name=name):
                site = BASE + row34.slot(name, row34.CONST)
                expected = [0xe0000, *(at[library] for library in LIBRARIES[name]), at[name] + row34.START, at[name] + row34.HELPER]
                self.assertEqual([chains[site + 8 * i] for i in range(len(expected))], expected)
                start = at[name] + row34.START
                word = int.from_bytes(data[start:start + 4], 'little')              # adrp of its own __DATA_CONST
                self.assertEqual(pc_relative(word, BASE + start), (site, True))
        call = at[COMPRESSION] + DIRECT_CALL
        self.assertEqual(pc_relative(int.from_bytes(data[call:call + 4], 'little'), BASE + call), (BASE + 0xe0000, False))

    def test_each_root_brings_its_own_libraries(self):
        for root, expected in ((SMBFS, {TRIGGERS, COMPRESSION, CORECRYPTO, ANALYTICS}), (NFS, {TRIGGERS, CORECRYPTO}),
                               (AUTOFS, {TRIGGERS})):
            with self.subTest(root=root):
                kc = self.link([name for name in KEEP if name == root])
                self.assertEqual(kc.entries.keys() - {row34.KERNEL}, {root} | expected)
                self.assertEqual(problems(kc, kext_rows(kc), [root]), [])

    def test_the_list_names_each_root_once_and_adds_only_their_closure(self):
        self.assertEqual([KEEP.count(root) for root in ROOTS], [1, 1, 1])
        after, before = (self.link(keep).entries.keys() for keep in (KEEP, BEFORE))
        self.assertEqual(after - before, ADDED | ({CORECRYPTO, ANALYTICS} - before))
        self.assertEqual(before - after, set())

    def test_a_missing_library_fails_the_checks_after_the_link(self):
        """A base without the library links (the closure takes what the prelink list has). The two release checks name it."""
        checks = json.loads((TOOLS / 'netfs-fileset-features.json').read_text())
        self.assertEqual({check['entry'] for check in checks.values()}, ADDED)
        for check in checks.values():                       # the synthetic kexts' one start symbol
            check['symbols'] = [f'_{check["entry"].rsplit(".", 1)[1]}_start']
        for library in (None, TRIGGERS, COMPRESSION):
            with self.subTest(library=library):
                self.setUp(leave_out=(library,) if library else ())
                features = self.root / 'features.json'
                features.write_text(json.dumps(checks))
                result = self.build()
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                inventory = run(TOOLS / 'tests/row34/row34_inventory.py', self.output, '--ids', *ROOTS)
                feature = run(TOOLS / 'check-fileset-features.py', self.output, features, '--out', self.root / 'found.json')
                self.assertEqual((inventory.returncode, feature.returncode), (1, 1) if library else (0, 0),
                                 inventory.stdout + feature.stdout + feature.stderr)
                if library:
                    self.assertIn(f'problem: {library}: absent from the prelink list', inventory.stdout)
                    self.assertIn(library, feature.stdout + feature.stderr)

    def test_the_next_kernel_keeps_its_room(self):
        """nfs ends just below the text the planner estimates from its reference kernel. It moves too, or the kernel's
        window would start above it (27.3: 0xad8000 instead of 0xba0000)."""
        self.kernel.write_bytes(owned.replacement_kernel())     # the reference: half the linked kernel's text
        plans = []
        for name, keep in (('before', BEFORE), ('after', KEEP)):
            (self.root / name).mkdir()
            shell = self.root / name / 'segaddrs.sh'
            result = run(row34.tools_with_keep(self.root / name, keep) / 'kc_layout.py', self.base, self.kernel, '--write', shell)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            plans.append(subprocess.check_output(['bash', shell], text=True))
        self.assertEqual(*plans)


if __name__ == '__main__':
    sys.exit(unittest.main())
