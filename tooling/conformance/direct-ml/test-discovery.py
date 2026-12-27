# SPDX-License-Identifier: MIT
import json
import tempfile
import unittest
from pathlib import Path

from discover import collect, execute, native_cases, native_result
from xml.etree import ElementTree as ET

FIXTURE = '''
import os, unittest, random
class CPU(unittest.TestCase):
    @unittest.skip("fixture exclusion")
    def test_skip(self): pass
    def test_wrong(self): self.assertEqual([3, 0], [3, 7])
    def test_crash(self): os._exit(35)
    def test_seed(self): self.assertEqual(random.random(), random.Random(23).random())
def parameter(n):
    def run(self): self.assertEqual(sum(range(n)), n*(n-1)//2)
    return run
for n in [2, 17]:
    setattr(CPU, 'test_sum_'+str(n), parameter(n))
'''


class Discovery(unittest.TestCase):
    def setUp(self):
        t = tempfile.TemporaryDirectory(dir=Path(__file__).parent)
        self.addCleanup(t.cleanup)
        self.root = Path(t.name)
        self.source = self.root/'test_input.py'
        self.source.write_text(FIXTURE)
        self.plan = dict(collector='unittest', path=str(self.root), revision='fixture-1', seed=23)
        self.data = collect(self.plan)
        self.rows = {r['id'].split('.')[-1]: r for r in self.data['cases']}

    def test_parameterized_round_trip(self):
        self.assertEqual(len(self.rows), 6)
        results = []
        for name in ('test_sum_17', 'test_sum_2', 'test_seed'):
            row = self.rows[name]
            self.assertEqual(row['revision'], 'fixture-1')
            self.assertEqual(len(row['sha256']), 64)
            self.assertIn('test_input.py', row['fixtures'])
            results.append(execute(self.plan, json.loads(json.dumps(row)), 'host'))
        self.assertEqual([r['status'] for r in results], ['pass']*3)
        self.assertEqual(len({r['pid'] for r in results}), 3)

    def test_skip_crash_wrong_missing(self):
        for name, status in [('test_skip', 'skip'), ('test_wrong', 'mismatch'), ('test_crash', 'crash')]:
            r = execute(self.plan, self.rows[name], 'host')
            self.assertEqual(r['status'], status, r)
        missing = dict(self.rows['test_seed'], id='test_input.CPU.test_gone')
        self.assertEqual(execute(self.plan, missing, 'host')['status'], 'uncollected')
        self.source.write_text(FIXTURE+'\n')
        self.assertEqual(execute(self.plan, self.rows['test_seed'], 'host')['status'], 'stale')

    def test_missing_inputs(self):
        self.assertTrue(collect(dict(self.plan, path=str(self.root/'absent')))['missing'])
        self.assertTrue(collect(dict(self.plan, collector='doctest', path=str(self.root/'bin')))['missing'])

    def test_native_skips_do_not_hide_the_requested_case(self):
        def outcome(text,rc=0):
            doc=ET.fromstring('<TestSuite><TestCase name="sibling" skipped="true"/>'+text+'</TestSuite>')
            return native_result(doc,'wanted',rc)['status']
        self.assertEqual(outcome('<TestCase name="wanted"><OverallResult success="true"/></TestCase>'),'pass')
        self.assertEqual(outcome('<TestCase name="wanted" skipped="true"/>'),'skip')
        self.assertEqual(outcome('<TestCase name="other"/>'),'uncollected')
        self.assertEqual(outcome('<TestCase name="wanted"/><TestCase name="extra"/>'),'uncollected')
        self.assertEqual(outcome('<TestCase name="wanted">pipeline state failed</TestCase>',1),'compile')
        self.assertEqual(outcome('<TestCase name="wanted"><OverallResult success="false"/></TestCase>'),'mismatch')

    def test_native_not_summary(self):
        name = 'matrix [6 bits], two rows'
        cases = native_cases('doctest', f'<doctest><TestCase name="{name}" filename="t.cpp" line="13"/>'
                             '<OverallResultsTestCases unskipped="1"/></doctest>')
        self.assertEqual(cases[0]['id'], name)
        self.assertEqual(cases[0]['params']['line'], '13')
        xml = '<MatchingTests><TestCase><Name>add</Name><Tags>[ops]</Tags></TestCase></MatchingTests>'
        self.assertEqual(native_cases('catch2', xml)[0]['id'], 'add')

if __name__ == '__main__':
    unittest.main()
