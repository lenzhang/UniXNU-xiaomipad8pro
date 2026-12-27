# SPDX-License-Identifier: MIT
import unittest

from cases import inventory, expected, compare, inputs


class Oracles(unittest.TestCase):
    def case(self, name):
        return next(c for c in inventory() if c['id'] == name)

    def test_all_seed_commits_have_executable_cases(self):
        cases = inventory()
        self.assertEqual(len(cases), len({c['id'] for c in cases}))
        self.assertEqual(len({c['origin'] for c in cases if len(c['origin']) == 8
                              and c['origin'].isalnum()}), 19)
        for c in cases:
            if c['framework'] not in ('Vision', 'llama.cpp', 'mlx-lm') and c['op'] != 'gemm2048':
                with self.subTest(case=c['id']):
                    self.assertTrue(all(expected(c).values()))

    def test_signed_windows(self):
        c = self.case('mlx.conv2d')
        x = inputs(c)['x']
        # Independent cross-correlation by scattering from each valid pixel.
        y = [0] * 12
        for i, v in enumerate(x):
            for k, w in enumerate(inputs(c)['w']):
                r, s = i//4 + 1 - k//3, i%4 + 1 - k%3
                if 0 <= r < 3 and 0 <= s < 4:
                    y[4*r+s] += v*w
        ref = expected(c)
        self.assertEqual(y, ref['out'])
        self.assertEqual(compare(c, ref, dict(ref, out=y))['bad'], 0)
        # A completion check and an interior sample both miss the erased windows.
        bad = [0 if i < 4 or not i%4 else v for i, v in enumerate(y)]
        self.assertEqual(bad[5], y[5])
        self.assertEqual(compare(c, ref, dict(ref, out=bad))['bad'], 6)
        self.assertEqual(compare(c, ref, dict(ref, guards=[0, 0]))['bad'], 2)

    def test_extrema_value_can_be_right_with_wrong_index(self):
        c = self.case('mlx.extrema')
        x = inputs(c)['x']
        ref = expected(c)
        self.assertEqual(x[ref['imax'][0]], x[-1])
        for wrong in (len(x)-1, 0xffffffff):
            self.assertEqual(compare(c, ref, dict(ref, imax=[wrong]))['bad'], 1)

    def test_special_values_and_all_components(self):
        c = self.case('mlx.complex64')
        ref = expected(c)
        self.assertTrue(compare(c, ref, {'real': ref['real']})['bad'])
        self.assertTrue(compare(c, ref, dict(ref, imag=[float('nan')]*4))['bad'])
        self.assertTrue(compare(c, ref, dict(ref, real=ref['real'][:-1]))['bad'])
        self.assertTrue(compare(c, {'z': [-0.]}, {'z': [0.]})['bad'])

    def test_boundaries(self):
        c = self.case('torch.softmax.65537')
        ref = expected(c)
        y = ref['out'].copy()
        y[-2:] = y[:2]
        self.assertEqual(compare(c, ref, {'out': y})['bad'], 2)
        self.assertEqual(expected(self.case('mlx.gradient'))['out'], [3, 12])

    def test_each_lane_and_transpose(self):
        for flags in range(4):
            got = expected(self.case('Metal.tile.'+str(flags)))
            self.assertEqual(len(set(got['lanes'])), 64)
            self.assertEqual(sorted(got['lanes']), sorted(x for x in got['out'] if x != -99))
            self.assertNotEqual(got['lanes'][2], got['lanes'][4])


if __name__ == '__main__':
    unittest.main()
