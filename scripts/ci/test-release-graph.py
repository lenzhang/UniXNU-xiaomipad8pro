#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline, tiny Git histories. Only the local fixture compiler is invoked."""
import json
from pathlib import Path
import os
import subprocess
import tempfile
import unittest
from unittest.mock import patch

import host_inventory as inventory
import release_graph as graph

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}


class GraphTests(unittest.TestCase):
    def setUp(self):
        # graph.plan and release_pair also invoke Git in this fixture.
        environment = patch.dict(os.environ, GIT_ENV, clear=True)
        environment.start()
        self.addCleanup(environment.stop)
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.root = Path(scratch.name)
        self.git('init', '-q')
        for name, data in {
            'board.toml': '[board]\nname="piano"\nsoc="SM8750"\n',
            'unixnu.lock': 'pin-a',
            'configs/k27-native-kexts.txt': 'PianoA830\n',
            'package/include/version.h': '#define LEVEL 7\n',
            'package/PianoA830/shared.h': '#include "../include/version.h"\n',
            'tooling/benchmarks/client.c': '#include "shared.h"\nint main(void) { return LEVEL != 7; }\n',
            'tooling/benchmarks/test-client.py': '',
            'tooling/kc/test-link.py': '',
            'tooling/persist/test-pair.py': '',
            'tooling/kernel/test-source.py': '',
            'scripts/ci/test-graph.py': '',
        }.items():
            self.write(name, data)
        self.base = self.commit()
        self.tests = [ospath for ospath in self.git('ls-files').splitlines() if '/test-' in ospath]

    def write(self, path, data):
        file = self.root / path
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(data)

    def git(self, *args):
        return subprocess.check_output(['git', *args], env=GIT_ENV, cwd=self.root, text=True).strip()

    def commit(self):
        self.git('add', '.')
        self.git('-c', 'user.name=Test', '-c', 'user.email=test@example.invalid', 'commit', '-qm', 'fixture')
        return self.git('rev-parse', 'HEAD')

    def plan(self):
        return graph.plan(self.root, self.base, self.tests, {}, [])

    def compile(self, name):
        # Same logical source and flags in independent, empty product directories.
        out = self.root / '.git' / name
        out.mkdir()
        binary = out / 'client'
        subprocess.run(['cc', '-Ipackage/PianoA830', '-c', 'tooling/benchmarks/client.c', '-o', binary],
                       check=True, cwd=self.root)
        return graph.digest(binary.read_bytes()), graph.canonical(self.plan())

    def test_two_clean_builds_and_transitive_header(self):
        a = self.compile('first')
        self.assertEqual(a, self.compile('second'))
        self.write('package/include/version.h', '#define LEVEL 8\n')
        self.commit()
        b = self.compile('third')
        self.assertNotEqual(a[0], b[0])
        before, after = json.loads(a[1]), json.loads(b[1])
        for name in ('drivers', 'desktop', 'collection', 'pair'):
            self.assertNotEqual(before['keys'][name], after['keys'][name], name)
        self.assertIn('tooling/benchmarks/test-client.py', after['selected'])
        self.assertIn('tooling/kc/test-link.py', after['selected'])
        self.assertIn('tooling/persist/test-pair.py', after['selected'])

    def test_generated_shared_header_invalidates_private_prebuilt(self):
        import release_pair as pair
        template = 'tooling/native/shared.hpp.in'
        self.write(template, '#define LEVEL 7\n')
        base = self.commit()
        old = graph.plan(self.root, base, self.tests, {}, [])
        self.write(template, '#define LEVEL 8\n')
        self.commit()
        new = graph.plan(self.root, base, self.tests, {}, [])
        self.assertEqual(new['changed'], [template])
        self.assertIn('tooling/kernel/test-source.py', new['selected'])
        self.assertIn('tooling/kc/test-link.py', new['selected'])
        self.assertTrue(all(old['keys'][k] != new['keys'][k] for k in graph.GROUPS))

        receipts = []
        for name in ('toolchain', 'context'):
            path = self.root / '.git' / name
            path.write_text('private fixture ' + name)
            receipts.append((name, graph.digest(path.read_bytes()), path))
        previous = {'panel': 'boe', 'build': pair.provenance(old, receipts, 'boe')}
        cached = (pair.journal.identity(previous), previous)
        self.assertEqual(pair.provenance(old, receipts, 'boe', cached)['mode'], 'prebuilt')
        with self.assertRaisesRegex(pair.Refused, 'stale prebuilt'):
            pair.provenance(new, receipts, 'boe', cached)
        # Canonical manifest independent of input and shard order, with no
        # local paths or receipt content. No product or image is assembled.
        reports = [{'plan': new, 'results': dict.fromkeys(new['selected'][i::2], 'pass')} for i in range(2)]

        def encode(inputs, shards):
            build = pair.provenance(new, inputs, 'boe')
            build['coverage'] = graph.certify(new, shards)
            return pair.journal.encode(build)

        first = encode(receipts, reports)
        self.assertEqual(first, encode(receipts[::-1], reports[::-1]))
        self.assertNotIn(str(self.root).encode(), first)
        self.assertNotIn(b'private fixture', first)
        with self.assertRaisesRegex(pair.Refused, 'stale input'):
            receipts[0][2].write_text('different compiler')
            encode(receipts, reports)

    def test_benchmark_include_is_a_real_build_input(self):
        header = 'tooling/benchmarks/shared.inc'
        self.write(header, '#define LEVEL 1\n')
        self.commit()
        old = self.plan()
        self.write(header, '#define LEVEL 2\n')
        self.commit()
        new = self.plan()
        self.assertNotEqual(old['keys']['desktop'], new['keys']['desktop'])
        self.assertIn(header, new['changed'])

    def test_newly_skipped_test_is_not_proof(self):
        path = 'tooling/benchmarks/test-new.py'
        self.write(path, 'assert True\n')
        self.commit()
        plan = graph.plan(self.root, self.base, self.tests + [path], {path: 'INPUT: no local kit'}, [])
        with self.assertRaisesRegex(ValueError, path):
            graph.certify(plan, [{'plan': plan, 'results': dict.fromkeys(self.tests, 'pass')}])

    def test_dirty_stale_pins_board_and_prebuilt(self):
        old = self.plan()
        self.write('unixnu.lock', 'pin-b')
        with self.assertRaisesRegex(ValueError, 'dirty'):
            self.plan()
        self.commit()
        fresh = self.plan()
        self.assertNotEqual(old['keys']['pair'], fresh['keys']['pair'])
        with self.assertRaisesRegex(ValueError, 'stale'):
            graph.certify(fresh, [{'plan': old, 'results': {}}])
        self.write('board.toml', '[board]\nname="piano"\nsoc="SM8750"\npanel="new"\n')
        self.commit()
        self.assertNotEqual(fresh['keys']['pair'], self.plan()['keys']['pair'])

    def test_history_rename_delete_and_revert(self):
        self.git('mv', 'tooling/benchmarks/client.c', 'tooling/kernel/renamed.c')
        self.commit()
        self.git('rm', 'tooling/kernel/renamed.c')
        self.commit()
        plan = self.plan()
        self.assertIn('tooling/benchmarks/test-client.py', plan['selected'])
        self.assertIn('tooling/kernel/test-source.py', plan['selected'])
        self.assertIn('tooling/kernel/renamed.c', plan['changed'])
        self.assertIn('tooling/benchmarks/client.c', plan['removed'])

    def test_orphan_stale_and_suite_owner(self):
        member = 'package/PianoA830/tests/host.cpp'
        runner = 'tooling/kc/test-link.py'
        def inventory(owner):
            return graph.plan(self.root, None, self.tests + [member], {member: 'SUITE: ' + owner}, [])
        self.assertEqual(inventory(runner)['suites'][member], runner)
        self.assertIn(member, inventory('scripts/deleted.py')['stale'])
        self.write(member, 'int main() {}')
        self.commit()
        plan = graph.plan(self.root, self.base, self.tests, {}, [member])
        with self.assertRaisesRegex(ValueError, member):
            graph.certify(plan, [{'plan': plan, 'results': dict.fromkeys(self.tests, 'pass')}])

    def test_native_suite_references_are_not_independent_passes(self):
        runner = 'package/Example/tests/run-tests.sh'
        members = ['package/Example/tests/' + name + '.cpp' for name in ('Plain', 'Loop', 'Absent')]
        self.write(runner, '# Absent.cpp\ncc Plain.cpp\nfor t in Loop; do cc "$t.cpp"; done\n')
        for path in members:
            self.write(path, 'int main() {}')
        self.commit()
        plan = graph.plan(self.root, self.base, self.tests + [runner], {}, members)
        self.assertEqual(plan['unregistered'], members[-1:])
        self.assertEqual(plan['references'], {p: [runner] for p in members[:-1]})
        self.assertIn(runner, plan['selected'])
        self.assertFalse(set(members).intersection(plan['selected']))

    def test_skip_only_edit_and_untracked_header(self):
        path = 'tooling/benchmarks/test-client.py'
        self.write('scripts/ci/self-tests.skip', path + ' # INPUT: needs a kit\n')
        self.commit()
        plan = graph.plan(self.root, self.base, self.tests, {path: 'INPUT: needs a kit'}, [])
        self.assertIn(path, plan['newly_skipped'])
        self.write('package/include/extra.h', '#define EXTRA 1\n')
        with self.assertRaisesRegex(ValueError, 'dirty'):
            self.plan()

    def test_cross_directory_owner_and_broken_recipe(self):
        member = 'firmware/nvram/test/path-b.c'
        owner = 'tooling/persist/test-nvram-path-b.py'
        self.write(member, 'int main() {}')
        self.write(owner, 'build("path-b.c")')
        self.commit()

        def plan():
            return graph.plan(self.root, self.base, self.tests + [owner], {}, [member], inventory)

        self.assertEqual(plan()['suites'], {member: owner})
        self.assertIn(owner, plan()['selected'])
        self.assertNotIn(member, plan()['selected'])
        self.write(owner, '# build("path-b.c")')
        self.commit()
        self.assertEqual(plan()['unregistered'], [member])

    def test_copy_requires_same_bytes_and_unavailable_is_not_a_pass(self):
        copy, original = 'tooling/native/copy.cpp', 'tooling/native/original.cpp'
        old = 'tooling/native/old.cpp'
        for table, items in ((inventory.COPIES, {copy: original}), (inventory.OBSOLETE, {old: 'retired'})):
            fixture = patch.dict(table, items)
            fixture.start()
            self.addCleanup(fixture.stop)
        local = 'tooling/native/piano-remote/tests/engine_host.c'
        names = [copy, original, local, old]
        for name in names:
            self.write(name, 'fixture')
        self.commit()
        plan = graph.plan(self.root, self.base, self.tests, {}, names, inventory)
        self.assertEqual(plan['duplicates'], {copy: original})
        self.assertEqual(set(plan['unavailable']), {local})
        self.assertEqual(set(plan['obsolete']), {old})
        self.assertTrue(set(plan['selected']).isdisjoint(names))
        with self.assertRaisesRegex(ValueError, local):
            graph.certify(plan, [{'plan': plan, 'results': dict.fromkeys(plan['selected'], 'pass')}])
        self.write(copy, 'no longer identical')
        self.commit()
        plan = graph.plan(self.root, self.base, self.tests, {}, names, inventory)
        self.assertIn(copy, plan['unregistered'])

    def test_codec_reader_change_selects_native_writer_check(self):
        writer = 'package/NativeRamBlock/Test/header-dump.cpp'
        self.write(writer, 'int main() {}')
        base = self.commit()
        self.write('tooling/persist/common.py', 'def store_header_block(): pass')
        self.commit()
        plan = graph.plan(self.root, base, self.tests + [writer], {}, [], inventory)
        self.assertIn(writer, plan['selected'])
        self.assertNotIn('tooling/kernel/test-source.py', plan['selected'])

    def test_coverage(self):
        plan = graph.plan(self.root, None, self.tests, {}, [])
        rows = dict.fromkeys(self.tests, 'pass')
        reports = [{'plan': plan, 'results': rows}]
        self.assertTrue(graph.certify(plan, reports))
        for status in ('skip', 'fail', None):
            broken = rows.copy()
            path = self.tests[-1]
            if status:
                broken[path] = status
            else:
                del broken[path]
            with self.assertRaisesRegex(ValueError, path):
                graph.certify(plan, [{'plan': plan, 'results': broken}])
        with self.assertRaisesRegex(ValueError, 'duplicate'):
            graph.certify(plan, reports * 2)


if __name__ == '__main__':
    unittest.main()
