#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Read PFR1 lookup comments offline. Never echo arbitrary tokens or app metadata."""
from collections import Counter
import json
import sys


def number(token):
    if not token.isascii() or not token.isdecimal():
        raise ValueError
    return int(token)


def decode(lines):
    """Yield encoder-level evidence only. Records can follow end and commit."""
    textures = {}
    passes = {}
    eof = False
    for n, line in enumerate(lines, 1):
        if eof:
            raise ValueError
        row = line.split()
        if n == 1 and row[:2] != ['pfr', '1']:
            raise ValueError
        if not row:
            continue
        kind = row[0]
        if kind == 'eof':
            if number(row[1]) != n or any(k in ('truncated=1', 'error=1') for k in row[2:]):
                raise ValueError
            eof = True
        elif kind in ('tex', 'htex'):
            ident = number(row[1])
            start = 3 + (kind == 'htex')
            if not ident or ident in textures:
                raise ValueError
            textures[ident] = dict(format=number(row[start]), surface=bool(number(row[start + 9])))
        elif kind in ('render', 'compute'):
            enc = number(row[1])
            if not enc or enc in passes:
                raise ValueError
            targets = [number(k.split('=', 1)[1].split(',')[0]) for k in row[5:]
                       if k.startswith('c') and k.partition('=')[0][1:].isdecimal() and '=' in k]
            passes[enc] = dict(encoder=enc, kind=kind, targets=targets, work=0, bound=set(),
                               declared=set(), observations=Counter(), sampled='unknown')
        elif kind.startswith('e') and kind[1:].isdecimal():
            entry = passes.get(number(kind[1:]))
            if entry is None:
                continue  # blit
            op = row[1]
            if op in ('ft', 'vt', 'ctex'):
                entry['bound'].add(number(row[3]))
            elif op == 'use':
                entry['declared'].add(number(row[2]))
            elif op in ('draw', 'drawi', 'drawp', 'dispatch'):
                entry['work'] += 1
        elif row[:2] == ['#', 'lookup']:
            entry = passes[number(row[2])]
            stage, slot, offset, texture, state = row[3], *map(number, row[4:7]), row[7]
            if stage not in (('v', 'f') if entry['kind'] == 'render' else ('k',)):
                raise ValueError
            if state not in ('reachable', 'unreachable', 'empty', 'unread'):
                state = 'unread'
            if state in ('reachable', 'unreachable') and texture not in textures:
                state = 'unread'
            if state in ('unread', 'empty'):
                texture = None
            entry['observations'][stage, slot, offset, texture, state] += 1
    if not eof:
        raise ValueError
    for entry in passes.values():
        if not entry['work'] and not entry['observations']:
            continue
        for key in ('bound', 'declared'):
            entry[key] = sorted(entry[key])
        observed = entry.pop('observations')
        entry['handles'] = [
            dict(stage=stage, slot=None if slot == 0xffffffff else slot, offset=offset,
                 texture=texture, state=state, count=count, **textures.get(texture, {}))
            for (stage, slot, offset, texture, state), count in observed.items()
        ]
        entry['coverage'] = ('unknown' if not observed or any(k[-1] == 'unread' for k in observed)
                             else 'observed')
        yield entry


def main():
    try:
        with open(sys.argv[1], encoding='ascii') as src:
            seen = False
            for entry in decode(src):
                seen = True
                print(json.dumps(entry, sort_keys=True))
            if seen:
                return 0
    except (OSError, ValueError, IndexError, KeyError):
        pass
    print('unknown (missing or incomplete recorder evidence)', file=sys.stderr)
    return 2


if __name__ == '__main__':
    sys.exit(main())
