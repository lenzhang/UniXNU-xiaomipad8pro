#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""The workload program on this machine's own GPU, as short as it goes, and copies of it whose shaders compute something wrong.
A wrong answer must end the program with status 3 and leave no result file."""
import json
import platform
import shutil
import subprocess
import tempfile
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import results
from sources import Bad

HERE = Path(__file__).resolve().parent
SHORT = ['--rounds', '2', '--long-ms', '5']
# name: (shader text, its wrong form, the section that must notice)
WRONG = dict(touch=('words[at] += 1;', 'words[at] += 2;', 'record'),
             lost_thread=('words[at] += 1;', 'if (at != 63) words[at] += 1;', 'wait'),
             seed=('mark[at] = seed ^ at;', 'mark[at] = (seed & ~1u) ^ at;', 'pipelines'),
             colour=('* float(seed & 0xffff)', '* float(seed & 0xfffe)', 'pipelines'),
             turns=('i < count; i++', 'i + 1 < count; i++', 'short'))


@unittest.skipUnless(platform.system() == 'Darwin' and shutil.which('xcrun'), 'needs Metal')
class Workload(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.dir = Path(cls.tmp.name)

        def build(item):
            name, change = item
            folder = cls.dir / name
            folder.mkdir()
            for f in ('perf.mm', 'Answers.h', 'kernels.metal', 'Makefile'):
                shutil.copy(HERE / f, folder)
            if change:
                text = (folder / 'kernels.metal').read_text()
                assert text.count(change[0]) == 1, name
                (folder / 'kernels.metal').write_text(text.replace(change[0], change[1]))
            return subprocess.run(['make', '-C', str(folder), f'OUT={folder}'] + ([] if name == 'right' else [str(folder / 'perf')]), capture_output=True, text=True)
        with ThreadPoolExecutor(4) as pool:
            made = list(pool.map(build, [('right', None), *WRONG.items()]))
        if 'embed' in made[0].stderr:
            raise unittest.SkipTest('this compiler has no #embed')
        for r in made:
            assert r.returncode == 0, r.stderr
        if 'no Metal device' in cls.run_one('right', 'wait').stderr:
            raise unittest.SkipTest('this machine has no Metal device')

    @classmethod
    def run_one(cls, name, *sections):
        out = cls.dir / name / 'w.json'
        out.unlink(missing_ok=True)
        return subprocess.run([str(cls.dir / name / 'perf'), '--out', str(out), *SHORT, *sections], capture_output=True, text=True, timeout=120)

    def test_right_answers(self):
        r = self.run_one('right')
        self.assertEqual(r.returncode, 0, r.stderr)
        doc = results.read(self.dir / 'right/w.json', 'workload')
        metrics, _ = results.workload(doc)
        for name in ('first use built, from spawn', 'first use new, from spawn', 'pipeline compute cold', 'pipeline render new_process',
                     'dispatch independent, this thread', 'submit and wait back_to_back, total', 'short job beside, commit to GPU start'):
            self.assertTrue(metrics[name].get('samples'), name)
        doc['answers'][0]['sha256'] = doc['answers'][-1]['sha256'][::-1]
        with self.assertRaises(Bad):
            results.workload(doc)

    def test_wrong_answers(self):
        with ThreadPoolExecutor(4) as pool:
            runs = list(pool.map(lambda name: self.run_one(name, WRONG[name][2]), WRONG))
        for name, r in zip(WRONG, runs):
            self.assertEqual(r.returncode, 3, f'{name}: {r.stderr or r.stdout}')
            self.assertIn('WRONG ANSWER', r.stderr)
            self.assertFalse((self.dir / name / 'w.json').exists())

    def test_bad_arguments(self):
        for more in (['nothing'], ['--rounds', '0'], ['--rounds', 'x']):
            r = subprocess.run([str(self.dir / 'right/perf'), '--out', str(self.dir / 'x.json'), *more], capture_output=True, text=True)
            self.assertEqual(r.returncode, 1, more)
            self.assertFalse((self.dir / 'x.json').exists())


if __name__ == '__main__':
    unittest.main()
