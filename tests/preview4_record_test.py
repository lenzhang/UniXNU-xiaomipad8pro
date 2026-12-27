#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
import json
import unittest
from preview4_record import decode

HEADER = """pfr 1 program=private-name
queue 1
cb 2 1
tex 3 2 80 16 16 1 1 1 1 5 0 1
htex 4 8 2 10 16 16 1 1 1 1 1 0 1 extra=1
render 7 2 16 16 c0=3,1,1
e7 use 3 1
e7 ft 0 4
e7 draw 3 0 3 1
e7 end
commit 2 0 9
"""


def read(*rows, header=HEADER):
    stream = header.splitlines() + list(rows)
    return list(decode(stream + [f'eof {1 + len(stream)}']))[0]


class Recorder(unittest.TestCase):
    def test_legacy(self):
        row = read()
        self.assertEqual((row['declared'], row['bound'], row['targets']), ([3], [4], [3]))
        self.assertEqual((row['coverage'], row['sampled']), ('unknown', 'unknown'))

    def test_late(self):
        row = read('# lookup 7 f 3 32 4 reachable more=private-label', '# lookup 7 f 3 32 4 reachable')
        self.assertEqual(row['handles'], [dict(stage='f', slot=3, offset=32, texture=4, format=10,
                                              surface=True, state='reachable', count=2)])
        self.assertNotIn('private', json.dumps(row))
        self.assertEqual(row['sampled'], 'unknown')

    def test_missing(self):
        for token in ('0 unreachable', '99 reachable', '0 unread', '0 future'):
            row = read('# lookup 7 v 3 8 ' + token)
            self.assertEqual(row['handles'][0]['state'], 'unread')
            self.assertEqual(row['coverage'], 'unknown')

    def test_compute(self):
        header = HEADER.split('render')[0] + 'compute 9 2 0\ne9 dispatch 1 1 1 1 1 1\ne9 end\n'
        row = read('# lookup 9 k 0 0 0 empty', '# lookup 9 k 0 8 3 unreachable', header=header)
        self.assertEqual([x['state'] for x in row['handles']], ['empty', 'unreachable'])

    def test_damaged(self):
        for tail in ('', 'eof 0', 'eof 12 truncated=1', 'eof 12 error=1', 'eof 12\neof 13'):
            with self.assertRaises(ValueError):
                list(decode((HEADER + tail).splitlines()))

    def test_no_cross_pass(self):
        with self.assertRaises(KeyError):
            read('# lookup 8 f 1 8 3 reachable')
        with self.assertRaises(ValueError):
            read('# lookup 7 k 1 8 3 reachable')


if __name__ == '__main__':
    unittest.main()
