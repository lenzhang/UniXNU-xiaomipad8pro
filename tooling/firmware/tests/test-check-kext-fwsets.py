#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The guard that keeps host-test fixture firmware sets out of every kext (tooling/firmware/check-kext-fwsets.py).

  - the tables a kext may embed are what firmware/known-sets alone generates: they pass;
  - the Power host suite's tables (the known sets plus the shift/noid fixtures) are refused, both fixtures named;
  - the audio host suite's tables are refused: the "test" set is named, although its other set carries the real
    os3.0.303 name over a stand-in's rows, and a stand-in beside the other real set is refused too (a set's name is
    no proof of its rows);
  - a missing real set, an edited table or header, a missing file: refused;
  - tooling/k27/build-native-kext.py runs the guard on every PianoFwSets.c it is given, before it reads the compile
    recipes, so a wrapper cannot compile a fixture-bearing table by leaving the check out;
  - the five wrappers whose kext embeds the tables generate them from firmware/known-sets alone, check, then compile;
    the Power wrapper's host tests keep their fixtures, and its kext command no longer reads their directory.
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve()
TOOLING = HERE.parents[2]
ROOT = TOOLING.parent
CHECKER = TOOLING / 'firmware/check-kext-fwsets.py'
GENERATOR = TOOLING / 'firmware/make-fwset-header.py'
COMPILER = TOOLING / 'k27/build-native-kext.py'
K27 = TOOLING / 'k27'
KNOWN = ROOT / 'firmware/known-sets'
POWER_FIXTURES = ROOT / 'package/PianoPower/tests/fixtures/fwsets'
AUDIO_FIXTURES = ROOT / 'package/PianoAudio/tests/fixtures/fwsets'
REAL = ['os3.0.303', 'os4.0.5']
# The kexts that embed the tables. A sixth one joins this list, and the guard, knowingly.
WRAPPERS = ['piano-a830', 'piano-audio', 'piano-power', 'piano-video', 'piano-wifi']


class Scratch(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix='kext-fwsets-')
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)

    def tool(self, *command):
        # No k27 tree or SDK: what a hosted runner has, whatever this shell was given.
        env = {k: v for k, v in os.environ.items() if k not in ('PIANO_K27_TREE', 'PIANO_K27_SDK', 'K27_RECIPE_DIR')}
        return subprocess.run([sys.executable, *map(str, command)], capture_output=True, text=True, env=env)

    def generate(self, out, *sets):
        """make-fwset-header.py --sets SETS... --out-dir OUT (no --sets: firmware/known-sets alone)."""
        command = [GENERATOR]
        for sets_dir in sets:
            command += ['--sets', sets_dir]
        made = self.tool(*command, '--out-dir', out)
        self.assertEqual(made.returncode, 0, made.stderr)
        return Path(out)

    def real_tables(self, name='kext'):
        return self.generate(self.tmp / name)

    def sets_dir(self, name, *sources):
        """A directory holding copies of the named set JSONs."""
        made = self.tmp / name
        made.mkdir()
        for source in sources:
            shutil.copy(source, made / Path(source).name)
        return made

    def check(self, *directories):
        return self.tool(CHECKER, *directories)


class Verdicts(Scratch):
    def test_the_real_sets_are_the_two_committed_builds(self):
        ids = sorted(json.loads(path.read_text())['id'] for path in KNOWN.glob('*.json'))
        self.assertEqual(ids, REAL)

    def test_the_known_sets_alone_pass(self):
        good = self.real_tables()
        r = self.check(good)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertEqual(r.stderr, '')
        self.assertIn(f'check-kext-fwsets: ok {good}: the known sets "os3.0.303", "os4.0.5", nothing else', r.stdout)
        self.assertIn('1 of 1 kext table directories ok, 0 refused', r.stdout)

    def test_the_power_suites_fixture_tables_are_refused_by_name(self):
        host = self.generate(self.tmp / 'power-host', KNOWN, POWER_FIXTURES)   # what run-charge-host.sh generates
        r = self.check(host)
        self.assertEqual(r.returncode, 1)
        self.assertIn(f'check-kext-fwsets: FAIL {host}/PianoFwSets.c carries a set that is not a real known set: '
                      '"noid", "shift"', r.stderr)
        self.assertIn('0 of 1 kext table directories ok, 1 refused', r.stdout)

    def test_the_audio_suites_tables_are_refused_though_one_set_has_a_real_name(self):
        host = self.generate(self.tmp / 'audio-host', AUDIO_FIXTURES)   # what run-audio-host.sh generates
        self.assertIn('"os3.0.303", "os3"', (host / 'PianoFwSets.c').read_text())   # the stand-in under the real set's name
        r = self.check(host)
        self.assertEqual(r.returncode, 1)
        self.assertIn('carries a set that is not a real known set: "test"', r.stderr)

    def test_a_stand_in_under_a_real_name_is_refused_with_both_names_real(self):
        mixed = self.sets_dir('mixed', AUDIO_FIXTURES / 'os3.0.303.json', KNOWN / 'os4.0.5.json')
        tables = self.generate(self.tmp / 'tables', mixed)
        for set_id in REAL:
            self.assertIn(f'"{set_id}", ', (tables / 'PianoFwSets.c').read_text())
        r = self.check(tables)
        self.assertEqual(r.returncode, 1)
        self.assertIn('although it names the real sets', r.stderr)

    def test_a_missing_real_set_is_refused(self):
        only = self.sets_dir('only-os4', KNOWN / 'os4.0.5.json')
        r = self.check(self.generate(self.tmp / 'tables', only))
        self.assertEqual(r.returncode, 1)
        self.assertIn('does not carry every real known set: it holds "os4.0.5"', r.stderr)

    def test_an_edited_table_is_refused(self):
        good = self.real_tables()
        with (good / 'PianoFwSets.c').open('a') as edited:
            edited.write('/* edited by hand */\n')
        r = self.check(good)
        self.assertEqual(r.returncode, 1)
        self.assertIn('although it names the real sets', r.stderr)

    def test_an_edited_header_is_refused(self):
        good = self.real_tables()
        header = good / 'PianoFwSets.h'
        before = header.read_text()
        needle = f'#define PIANO_FWSET_COUNT {len(REAL)}\n'   # the header carries the set count too
        self.assertIn(needle, before)
        header.write_text(before.replace(needle, f'#define PIANO_FWSET_COUNT {len(REAL) + 2}\n'))
        r = self.check(good)
        self.assertEqual(r.returncode, 1)
        self.assertIn('although it names the real sets', r.stderr)

    def test_a_missing_file_is_refused(self):
        empty = self.tmp / 'empty'
        empty.mkdir()
        r = self.check(empty)
        self.assertEqual(r.returncode, 1)
        self.assertIn(f'{empty}/PianoFwSets.h is missing', r.stderr)
        good = self.real_tables()
        (good / 'PianoFwSets.c').unlink()
        r = self.check(good)
        self.assertEqual(r.returncode, 1)
        self.assertIn(f'{good}/PianoFwSets.c is missing', r.stderr)

    def test_each_directory_gets_its_own_verdict(self):
        good = self.real_tables('kext')
        bad = self.generate(self.tmp / 'power-host', KNOWN, POWER_FIXTURES)
        r = self.check(good, bad)
        self.assertEqual(r.returncode, 1)
        self.assertEqual(r.stdout.count('check-kext-fwsets: ok '), 1)
        self.assertIn('1 of 2 kext table directories ok, 1 refused', r.stdout)
        self.assertIn('"shift"', r.stderr)

    def test_no_directory_is_a_usage_error(self):
        r = self.tool(CHECKER)
        self.assertEqual(r.returncode, 2)
        self.assertIn('usage: check-kext-fwsets.py GEN_DIR', r.stderr)


class KextCompiler(Scratch):
    """tooling/k27/build-native-kext.py: every PianoFwSets.c is checked before the recipes are read or anything compiles."""

    def compile_tables(self, tables):
        out = self.tmp / 'objects'
        # Pass a missing --recipe-dir so find_sdk() (fb967b305) does not pick up a shared worktree SDK on dev hosts.
        return self.tool(COMPILER, 'Fixture', Path(tables) / 'PianoFwSets.c',
                         '--recipe-dir', self.tmp / 'no-recipes', '--out', out), out

    def test_a_fixture_bearing_table_is_refused_before_anything_compiles(self):
        host = self.generate(self.tmp / 'power-host', KNOWN, POWER_FIXTURES)
        r, out = self.compile_tables(host)
        self.assertEqual(r.returncode, 1)
        self.assertIn('check-kext-fwsets: FAIL', r.stderr)
        self.assertIn('"shift"', r.stderr)
        self.assertNotIn('Cannot read kext recipe', r.stdout + r.stderr)   # the guard refused first: the recipes were never asked for
        self.assertFalse(out.exists() and list(out.rglob('*.o')))

    def test_the_real_tables_pass_the_guard(self):
        good = self.real_tables()
        r, out = self.compile_tables(good)
        self.assertIn(f'check-kext-fwsets: ok {good}:', r.stdout)
        self.assertNotIn('check-kext-fwsets: FAIL', r.stderr)
        # Past the guard, the compiler goes on to the compile recipes; with no recipes there it stops at recipe lookup, never at the tables.
        self.assertEqual(r.returncode, 1)
        self.assertIn('Cannot read kext recipe', r.stderr)
        self.assertFalse(out.exists() and list(out.rglob('*.o')))

    def test_other_generated_tables_are_not_asked_about(self):
        (self.tmp / 'PianoOther.c').write_text('int other;\n')
        r = self.tool(COMPILER, 'Fixture', self.tmp / 'PianoOther.c',
                      '--recipe-dir', self.tmp / 'no-recipes', '--out', self.tmp / 'objects')
        self.assertNotIn('check-kext-fwsets', r.stdout + r.stderr)
        self.assertIn('Cannot read kext recipe', r.stderr)


def command(text, start):
    """The shell command that begins at START: its line and the lines it continues onto."""
    lines = []
    for line in text[start:].splitlines():
        lines.append(line)
        if not line.rstrip().endswith('\\'):
            break
    return '\n'.join(lines)


class Wrappers(unittest.TestCase):
    def test_the_kexts_that_embed_the_tables_generate_check_and_compile_them(self):
        embedding = sorted(path.stem[len('build-native-'):] for path in K27.glob('build-native-*.sh')
                           if 'PianoFwSets.c' in path.read_text())
        self.assertEqual(embedding, WRAPPERS)
        for name in WRAPPERS:
            with self.subTest(wrapper=name):
                text = (K27 / f'build-native-{name}.sh').read_text()
                generated = text.index('make-fwset-header.py" --out-dir "$O/gen"')
                line = text[text.rfind('\n', 0, generated) + 1:text.find('\n', generated)]
                self.assertNotIn('--sets', line)   # firmware/known-sets alone
                checked = text.index('check-kext-fwsets.py" "$O/gen"')
                compiled = text.index('python3 "$D/tooling/k27/build-native-kext.py"')
                self.assertLess(generated, checked)
                self.assertLess(checked, compiled)
                self.assertIn('"$O/gen/PianoFwSets.c"', text)   # and this is the table the kext compiles

    def test_the_power_host_tests_keep_their_fixtures_and_the_kext_command_never_sees_them(self):
        text = (K27 / 'build-native-piano-power.sh').read_text()
        # The host tests' tables: the known sets plus the shift/noid fixtures, in the host tests' own directory.
        self.assertIn('G=$T/gen', text)
        self.assertIn('make-fwset-header.py" --sets "$D/firmware/known-sets" --sets "$P/tests/fixtures/fwsets" '
                      '--out-dir "$G"', text)
        # The finding of 2026-12-09: the kext command compiled "$G/PianoFwSets.c" and put $G on the include path.
        self.assertNotIn('$G', command(text, text.index('python3 "$D/tooling/k27/build-native-kext.py"')))


if __name__ == '__main__':
    unittest.main()
