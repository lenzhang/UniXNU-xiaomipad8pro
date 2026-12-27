# SPDX-License-Identifier: MIT
import unittest

from cases import inventory, expected, inputs, compare


class Dispatch(unittest.TestCase):
    def test_groups_and_tail(self):
        grids=[c for c in inventory() if c['op']=='groups']
        self.assertEqual([c['params']['rows'] for c in grids],[65535,65536,65537,65539])
        for c in grids:
            ref=expected(c)
            y=ref['out'].copy()
            self.assertEqual(len(y),c['params']['rows']*2)
            if len(y)>2*65536:
                y[2*65536:2*65536+2]=y[:2]
                self.assertEqual(compare(c,ref,dict(out=y))['bad'],2)

    def test_matrix_not_one_vector(self):
        c=next(c for c in inventory() if c['op']=='qmm6')
        d=inputs(c)
        self.assertEqual(len(expected(c)['out']),64*64)
        self.assertEqual(len(d['x']),64*64)
        self.assertEqual(len(d['q']),64*64)

    def test_complex_packed_components(self):
        c=next(c for c in inventory() if c['id']=='Metal.complex64')
        self.assertEqual(expected(c),dict(real=[7,0,-20,29],imag=[21,-22,39,-24]))


if __name__=='__main__':
    unittest.main()
