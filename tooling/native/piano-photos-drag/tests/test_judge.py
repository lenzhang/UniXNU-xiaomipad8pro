#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""judge.py on a made-up trace: 30 pictures a second, one stop that ends in a copy, one that does not, and a list that stood still."""
import importlib.util
from pathlib import Path

spec = importlib.util.spec_from_file_location('judge', Path(__file__).resolve().parents[1] / 'judge.py')
judge = importlib.util.module_from_spec(spec)
spec.loader.exec_module(judge)


def line(number, at, kind):
    us = round(at * 1e6)
    kinds = '---c' if kind == 'cursor' else 'b---'
    return f'#{number} t={us // 1000}.{us % 1000000:06d} complete=0.000000 swap={number} {kind} base=0000014c kinds={kinds} res=shown'


at, lines = 99.9, []
steps = [(1 / 30, 'base')] * 30 + [(0.1, 'boot'), (1 / 120, 'base')] + [(1 / 30, 'base')] * 30 + [(0.09, 'both'), (0.5, 'base'), (1 / 30, 'base')]
for number, (step, kind) in enumerate(steps):
    at += step
    lines.append(line(number, at, kind))
    lines.append(line(1000 + number, at + 0.004, 'cursor'))
text = '\n'.join(['-- t=1.000001 hz=120'] + lines)
row = 'p row=1 pid={} role=ws open=1 jobs=5 untimed=0 gpu_us={} name={}'
before = '\n'.join(['hits=100 fallbacks=2 lease-locked-ring-busy=2', row.format(171, 1000000, 'WindowServer')])
after = '\n'.join(['hits=163 fallbacks=3 lease-locked-ring-busy=3', row.format(171, 2280000, 'WindowServer'), row.format(9, 640000, 'Photos')])
got = judge.judge(text, before, after)
assert (got['stops'], got['stops that end in a copy']) == (2, 1), got
assert (got['flips'], got['copies'], got['refused for a writer']) == (63, 1, 1), got
assert abs(got['gpu ms a picture']['WindowServer'] - 20) < 1e-6 and abs(got['gpu ms a picture']['Photos'] - 10) < 1e-6, got
assert abs(got['seconds of movement'] - (60 / 30 + 0.1 + 1 / 120 + 0.09)) < 1e-3, got
assert abs(got['pictures a second'] - 63 / got['seconds of movement']) < 1e-6, got
print('PASS: pictures a second, stops, copies and the GPU time of a picture')
