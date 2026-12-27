#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Piano Metal index. CASES.tsv is an input independent of the registrations."""
import argparse
import csv
from dataclasses import dataclass
import hashlib
from pathlib import Path
import re

ROOT = Path(__file__).resolve().parent
PIN = 'ec0c82a99bf79bcf065a0d666636fc19ab9135e0e4813abeee552c759eba6441'


@dataclass(frozen=True)
class Case:
    name: str
    source: str
    seconds: int
    triage: str
    offline: bool

    @property
    def owner(self):
        return 'core' if self.triage == 'cases' else self.triage


def load():
    path = ROOT / 'CASES.tsv'
    if hashlib.sha256(path.read_bytes()).hexdigest() != PIN:
        raise ValueError('CASES.tsv changed from the pinned triage allocation')
    with path.open() as stream:
        rows = [Case(name, source, int(limit), triage, status == 'offline model only')
                for name, source, limit, triage, status in list(csv.reader(stream, delimiter='\t'))[1:]]
    if (len(rows) != 236 or len({c.name for c in rows}) != 236 or sum(c.offline for c in rows) != 4
            or any(c.offline != c.name.startswith('fault.') for c in rows)):
        raise ValueError('invalid case index')
    return rows


INDEX = load()
LIVE = {c.name: c for c in INDEX if not c.offline}
OFFLINE = {c.name: c for c in INDEX if c.offline}


def registrations(root=ROOT):
    """The pin uses unconditional, single-line CASE declarations, ordered by file and line."""
    header = (root / 'Registry.h').read_text()
    default = int(re.search(r'int seconds = (\d+)', header)[1])
    for path in sorted((root / 'cases').glob('*.mm')):
        for number, line in enumerate(path.read_text().splitlines(), 1):
            if re.match(r'\s*#\s*if', line):
                raise ValueError(f'{path.name}:{number}: conditional registration needs review')
            if not re.search(r'\bCASE\s*\(', line):
                continue
            found = re.match(r'CASE\("([^"]+)"(?:, (\d+))?\) \{', line)
            if not found:
                raise ValueError(f'{path.name}:{number}: cannot enumerate {line}')
            yield found[1], int(found[2] or default), path.name


def check(actual):
    expected = [(c.name, c.seconds, Path(c.source.split(':')[0]).name) for c in LIVE.values()]
    actual = list(actual)
    if actual != expected:
        i = next((i for i, (a, b) in enumerate(zip(actual, expected)) if a != b), min(len(actual), len(expected)))
        raise ValueError(f'registration {i+1}: got {actual[i:i+1]}, expected {expected[i:i+1]}')


def check_list(text):
    lines = [line.split() for line in text.split('\n') if line.startswith('@@LIST ')]
    if [row[1:3] for row in lines] != [[c.name, str(c.seconds)] for c in LIVE.values()]:
        raise ValueError('compiled ordinary IDs, order or limits differ from CASES.tsv')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--owner', help='print ordinary IDs for a conformance --cases file')
    parser.add_argument('--compiled-list', type=Path, help='saved matrix list.out from int')
    args = parser.parse_args()
    check(registrations())
    if args.compiled_list:
        check_list(args.compiled_list.read_text())
    if args.owner:
        names = [c.name for c in LIVE.values() if c.owner == args.owner]
        if not names:
            parser.error('no ordinary cases for this owner')
        print(*names, sep='\n')
    else:
        print(f'{len(INDEX)} indexed, {len(LIVE)} ordinary, {len(OFFLINE)} offline')
