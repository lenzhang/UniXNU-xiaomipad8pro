#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline half of the frame benchmark. It reads files and writes to standard output; it reaches no other machine.

  perf.py row CAPTURE [--app NAME] [--hz N] [--page PAGE.json]    one capture as a row of numbers, bounds and reasons
  perf.py check RUN.json...                                       run metadata, answers and parts; 0 only when all are right
  perf.py pair RUN.json... [--json]                               baseline against change, all runs, medians, tails, local targets
  perf.py replay [--controls DIR] [--pans DIR]                    the published numbers from their saved runs"""
import argparse
import json
import sys

import join
import pair
import replay
import results
from sources import Bad, _marks, load


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='what', required=True)
    row = sub.add_parser('row')
    row.add_argument('capture')
    row.add_argument('--app')
    row.add_argument('--hz', type=int)
    row.add_argument('--page')
    for name in ('check', 'pair'):
        sub.add_parser(name).add_argument('runs', nargs='+')
    sub.choices['pair'].add_argument('--json', action='store_true')
    old = sub.add_parser('replay')
    old.add_argument('--controls')
    old.add_argument('--pans')
    a = parser.parse_args()
    if a.what == 'row':
        c = load(a.capture)
        if a.page:
            doc = results.read(a.page, 'page')
            _marks(c, round(doc['wall_start_ms'] * 1000), round(doc['wall_end_ms'] * 1000))
        print(json.dumps(join.row(c, a.app, a.hz), indent=1))
    elif a.what == 'check':
        for path in a.runs:
            run, metrics, notes = pair.load_run(path)
            print(f'{run["id"]}: {sum("samples" in m for m in metrics.values())} of {len(metrics)} metrics measured', *notes, sep='\n  ')
    elif a.what == 'pair':
        table, notes, runs = pair.pair(a.runs)
        print(json.dumps(dict(format='direct-perf-pair-1', runs=runs, table=table, notes=notes), indent=1) if a.json else pair.markdown(table, notes, runs), end='')
    else:
        lines, compared, wrong = replay.replay(a.controls, a.pans)
        print(*lines, f'{compared} published numbers compared, {wrong} differ', sep='\n')
        return 1 if wrong else 0
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except Bad as e:
        sys.exit(f'perf.py: {e}')
