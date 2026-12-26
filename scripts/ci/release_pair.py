#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Bind a clean Piano build and selected CI results to one private pair.

Use 'key' before assembly and supply its digest to 'seal' afterwards. Inputs
are authorized, pinned local project receipts, never fetched. Each --input
takes a logical name, expected SHA-256 and file. Include the toolchain and
local build context (SDK, reference, source and external input hashes).
For a local prebuilt give both commands --prebuilt SHA256 MANIFEST.
"""
import argparse
import json
from pathlib import Path
import sys

import release_graph as graph

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tooling/persist'))
import pair_journal as journal
from payload_update import common, need, Refused


def read(path):
    path = Path(path)
    journal.regular(path)
    return json.loads(path.read_bytes())


def provenance(plan, inputs, panel, prebuilt=None):
    need(plan['board'] == 'piano' and plan['soc'] == 'SM8750' and plan['line'] == 'k273',
         'wrong board or kernel line')
    pins = {}
    for name, expected, path in inputs:
        need(name not in pins, f'duplicate input {name}')
        journal.regular(Path(path))
        pins[name] = common.sha(path)
        need(pins[name] == expected, f'stale input {name}')
    need('toolchain' in pins and 'context' in pins, 'pin toolchain and local context')
    origin = {'inputs': pins, 'source': plan['keys']['pair'], 'panel': panel}
    source_key = journal.identity(origin)
    build = dict(origin, mode='source', source_key=source_key)
    if prebuilt is not None:
        digest, previous = prebuilt
        need(journal.identity(previous) == digest, 'prebuilt manifest hash mismatch')
        need(previous['build']['source_key'] == source_key and previous['panel'] == panel, 'stale prebuilt')
        build.update(mode='prebuilt', prebuilt=digest)
    build['key'] = journal.identity(build)
    return build


def seal(plan, reports, inputs, panel, prebuilt, key, parent, esp, bundle):
    build = provenance(plan, inputs, panel, prebuilt)
    need(build['key'] == key, 'build inputs changed')
    build['coverage'] = graph.certify(plan, reports)
    manifest = journal.describe(esp, bundle, build=build, panel=panel, parent=parent)
    if prebuilt:
        expected = prebuilt[1]['files']
        need(expected.keys() == manifest['files'].keys() and all(
            journal.matches(expected[path], attrs) for path, attrs in manifest['files'].items()),
            'prebuilt product mismatch')
    return manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--since', help='same base as the coverage reports')
    parser.add_argument('--panel', required=True, choices=journal.pu.PANELS)
    parser.add_argument('--input', action='append', nargs=3, required=True, metavar=('NAME', 'SHA256', 'PATH'))
    parser.add_argument('--prebuilt', nargs=2, metavar=('SHA256', 'MANIFEST'))
    actions = parser.add_subparsers(dest='action', required=True)
    actions.add_parser('key')
    finish = actions.add_parser('seal')
    finish.add_argument('--key', required=True)
    finish.add_argument('--parent', help='selected digest, omit only for an empty store')
    finish.add_argument('--coverage', action='append', type=Path, required=True)
    finish.add_argument('esp', type=Path)
    finish.add_argument('bundle', type=Path)
    finish.add_argument('output', type=Path)
    args = parser.parse_args()
    runner = common.by_path('self_tests', Path(__file__).with_name('self-tests.py'))
    plan = runner.release_plan(args.since)
    previous = (args.prebuilt[0], read(args.prebuilt[1])) if args.prebuilt else None
    if args.action == 'key':
        print(provenance(plan, args.input, args.panel, previous)['key'])
        return
    doc = seal(plan, [read(p) for p in args.coverage], args.input, args.panel, previous,
               args.key, args.parent, args.esp, args.bundle)
    with args.output.open('xb') as out:
        out.write(journal.encode(doc))
    print(journal.identity(doc))


if __name__ == '__main__':
    try:
        main()
    except (Refused, ValueError, OSError, KeyError, TypeError) as error:
        sys.exit(f'release refused: {error}')
