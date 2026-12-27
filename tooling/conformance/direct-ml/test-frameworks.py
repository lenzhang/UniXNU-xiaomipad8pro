# SPDX-License-Identifier: MIT
import struct
import tempfile
import unittest
from pathlib import Path

from cases import inventory, expected, inputs
from frameworks import packed, score, compare_file, generate


class Frameworks(unittest.TestCase):
    def test_qmm6_all_fields(self):
        for c in inventory():
            if c['op'] not in ('qmm6', 'qmv4'):
                continue
            d = inputs(c)
            bits = d['bits']
            wire = b''.join(struct.pack('<I', n) for n in packed(d))
            stream = ''.join(format(b, '08b')[::-1] for b in wire)
            codes = [int(stream[i:i+bits][::-1], 2) for i in range(0, len(stream), bits)]
            self.assertEqual(codes, d['q'])
            self.assertGreaterEqual(len(set(expected(c)['out'])), 2)

    def test_17_and_training(self):
        ops = {c['op'] for c in inventory() if c['framework'] == 'torch'}
        self.assertEqual(len(ops-{'train'}), 17)
        c = next(c for c in inventory() if c['op']=='train')
        self.assertEqual(expected(c), dict(loss=[9], grads=[-14, -6], updated=[2.75, .75]))

    def test_short_or_wrong_logits(self):
        with tempfile.TemporaryDirectory(dir=Path(__file__).parent) as t:
            a, b = Path(t)/'a', Path(t)/'b'
            a.write_bytes(struct.pack('<3f', 1, 2, 3))
            b.write_bytes(struct.pack('<3f', 0, 2, 3))
            self.assertEqual(compare_file(a,b,0,0)['bad'], 1)
            b.write_bytes(a.read_bytes()[:-4])
            self.assertTrue(compare_file(a,b,0,0)['bad'])

    def test_decode_accounting(self):
        calls = []
        def step(ids):
            calls.append(ids)
            return [len(calls)%2, 0.5]
        result, times = generate(step, [3, 1], 3)
        self.assertEqual(result, [0, 1, 0])
        self.assertEqual(calls, [[3, 1], [0], [1], [0]])
        self.assertEqual(len(times['decode_ns']), 3)
        self.assertEqual(score([1_000_000_000, 3_000_000_000], 1)['rate'], .5)

if __name__ == '__main__':
    unittest.main()
