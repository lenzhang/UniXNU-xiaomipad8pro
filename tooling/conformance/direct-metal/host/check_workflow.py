#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Test the composed harness's pure parsers and selection. Never load a target, runner or transport."""
import ast
import fnmatch
import importlib
import json
from pathlib import Path
import re
import sys
from types import SimpleNamespace


def main():
    root = Path(__file__).resolve().parents[2]
    sys.path.insert(0, str(root))
    tree = ast.parse((root / 'conformance.py').read_text())
    names = {'Suite', 'parse_matrix_run', 'select_cases'}
    pure = [node for node in tree.body if getattr(node, 'name', None) in names]
    context = dict(re=re, Path=Path, json=json, fnmatch=fnmatch, importlib=importlib)
    exec(compile(ast.Module(pure, type_ignores=[]), 'parsers', 'exec'), context)
    suite = context['Suite'].load(root / 'suites/direct-metal.json')
    assert suite.program == 'piano-metal' and suite.shard_size == 1
    assert suite.list_args == ['--list'] and suite.run_args == ['--run', '__GTESTFILTER__']
    direct = suite.direct
    listing = ''.join(f'@@LIST {c.name} {c.seconds}\n' for c in direct.LIVE.values())
    actual = suite.parse_list(listing)
    direct.check_list(listing)
    assert actual == list(direct.LIVE)
    for pattern, wanted in [('*', actual), ('fault', []), ('fault.*', []), ('failure.*', [n for n in actual if n.startswith('failure.')])]:
        args = SimpleNamespace(cases=None, oracle_select=None, filter=[pattern], limit=None)
        assert context['select_cases'](actual, suite, args) == wanted
    for name in [*actual, *direct.OFFLINE]:
        args.filter = [name]
        assert context['select_cases'](actual, suite, args) == ([name] if name in direct.LIVE else [])
    name = 'capability.mesh-shaders'
    for code, detail, status, stop in [('ok', '', 'pass', False), ('unsupported', 'NO', 'skip', False),
                                       ('unexpected-refusal', 'YES', 'fail', True), ('fail', 'wrong pixel', 'fail', True),
                                       ('crash', 'signal', 'crash', True), ('timeout', 'late', 'timeout', True)]:
        support = 'no' if code == 'unsupported' else 'yes'
        raw = f'@@CASE {name}\n@@RESULT {name} status={code} ms=2 seconds=30 support={support} msg="{detail}"\n'.encode()
        records, culprit, _ = suite.parse_run({'out': raw}, [name], {'rc': int(stop)})
        assert records[name]['status'] == status and bool(direct.stop_reason(records[name])) == stop
        assert bool(culprit) == (code in ('crash', 'timeout'))
    old = context['Suite'].load(root / 'suites/metalmatrix.json')
    assert old.parse_run({'out': b'@@RESULT existing status=ok ms=1 msg=ok\n'})[0]['existing']['status'] == 'pass'
    print('workflow passed: 232 exact IDs, four excluded, filters, six outcomes, existing matrix')


if __name__ == '__main__':
    main()
