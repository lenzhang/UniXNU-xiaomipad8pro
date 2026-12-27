# SPDX-License-Identifier: MIT
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

from runner import counts, pair, catalog, run, reference
from cases import inventory, expected


class Runner(unittest.TestCase):
    def setUp(self):
        t=tempfile.TemporaryDirectory(dir=Path(__file__).parent)
        self.addCleanup(t.cleanup)
        self.root=Path(t.name)

    def test_inventory_without_sources(self):
        doc = catalog({})
        self.assertEqual(len(doc['local']),70)
        self.assertEqual(doc['upstream'],[])
        self.assertIn('MLX Python tests',doc['missing'])
        self.assertIn('MLX native tests',doc['missing'])
        self.assertNotIn('480', {str(c['id']) for c in doc['local']})
        self.assertEqual(doc['historical']['system_ops_approx'],480)
        self.assertIsNone(doc['historical']['mlx_ids'])

    def test_scalar_child(self):
        c=next(c for c in inventory() if c['id']=='mlx.conv2d')
        value=reference(c,self.root)
        self.assertEqual(value['outputs'],expected(c))
        self.assertEqual(value['status'],'pass')
        self.assertEqual(value['backend'],'reference')

    def test_success_is_not_agreement(self):
        c=next(c for c in inventory() if c['id']=='mlx.extrema')
        cpu=dict(status='pass',outputs=expected(c),backend='cpu')
        other=dict(cpu,backend='gpu',outputs=dict(cpu['outputs'],imax=[33]),observation='pass',
                   evidence=dict(pid=25,jobs=1),pid=25)
        self.assertEqual(pair(c,cpu,other)['status'],'mismatch')
        self.assertEqual(pair(c,cpu,dict(other,outputs=cpu['outputs'],evidence=dict(pid=25,jobs=0)))['status'],
                         'backend_mismatch')
        self.assertEqual(pair(c,cpu,dict(other,outputs=cpu['outputs'],evidence=dict(pid=43,jobs=9)))['status'],
                         'backend_mismatch')

    def test_truncated_binary_on_both_sides(self):
        c=next(c for c in inventory() if c['op']=='decode')
        cpu=dict(status='pass',backend='cpu',outputs=dict(tokens=[7],vocabulary=[3]))
        gpu=dict(cpu,backend='gpu',observation='pass',evidence=dict(pid=4,jobs=1),pid=4)
        for b in ['cpu','gpu']:
            (self.root/(b+'.f32')).write_bytes(bytes(4))
        self.assertEqual(pair(c,cpu,gpu,self.root)['status'],'mismatch')

    def test_wrong_shape(self):
        c=next(c for c in inventory() if c['op']=='complex64')
        cpu=dict(status='pass',backend='cpu',outputs=expected(c),shapes={'real':[2,2]})
        gpu=dict(cpu,backend='gpu',observation='pass',evidence=dict(pid=4,jobs=1),pid=4,
                 shapes={'real':[4,1]})
        self.assertEqual(pair(c,cpu,gpu)['status'],'mismatch')

    def test_skip_cannot_cover_gpu_crash(self):
        c=inventory()[0]
        self.assertEqual(pair(c,dict(status='skip'),dict(status='crash'))['status'],'crash')

    def test_tallies(self):
        items=[dict(suite='upstream',framework='mlx',backend='cpu',status=s)
               for s in ['pass','skip','mismatch','crash','compile','missing','not_run']]
        row=counts(items)['upstream/mlx/cpu']
        self.assertEqual(row['total'],7)
        self.assertEqual(row['run'],5)
        self.assertEqual(row['pass'],1)
        self.assertEqual(row['compile'],1)

    def test_missing_and_uncollected_stay_in_denominator(self):
        doc=catalog({})
        result=run({},doc,self.root,['Vision.face','absent-case'])
        self.assertEqual(result['selected'],2)
        self.assertEqual(result['counts']['local/Vision/gpu']['missing'],1)
        self.assertEqual(result['uncollected'],['absent-case'])

    def test_offline_cli(self):
        cmd=[sys.executable,'-B',str(Path(__file__).with_name('runner.py'))]
        output=subprocess.check_output(cmd+['oracle','mlx.extrema'])
        result=json.loads(output)
        result['outputs']['imax']=[4294967295]
        path=self.root/'bad.json'
        path.write_text(json.dumps(result))
        p=subprocess.run(cmd+['compare','mlx.extrema',str(path)],capture_output=True)
        self.assertEqual(p.returncode,1)
        self.assertEqual(json.loads(p.stdout)['first']['output'],'imax')


if __name__=='__main__':
    unittest.main()
