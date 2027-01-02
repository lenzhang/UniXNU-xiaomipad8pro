#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""judge.py FOLDER: each moment in which a video of safari-video.sh stood still or began again, and who stood still then."""
import re
import sys
from pathlib import Path

LEAST = 0.5     # seconds: shorter than this is not called a stop
FLOOR = 0.9     # of real time, the clock of a video that runs


def fields(text):
    return dict(part.split('=', 1) for part in text.split() if '=' in part)


def number(text):
    try:
        return float(text)
    except (TypeError, ValueError):
        return 0.0


def page(text):
    """(states by video, events), times in seconds since 1970."""
    lines = text.splitlines()
    began = number(fields(lines[0])['at']) / 1000
    states, events = {}, []
    for line in lines[1:]:
        match = re.match(r'(\d+) (state|event) (.*)', line)
        if not match:
            continue
        at, rest = began + int(match[1]) / 1000, match[3]
        got = fields(rest)
        if match[2] == 'state':
            states.setdefault(got['v'], []).append({'at': at, **{key: number(got.get(key)) for key in ('t', 'shown', 'ready', 'ahead', 'paused', 'seeking', 'loop')}})
        else:
            events.append((at, rest.split()[0], got.get('v'), rest.split()[1] if rest.startswith('visibility') else ''))
    return states, events


def kernel(text):
    """(looks at the decoder: (at, pictures in, out, decoded without output), times of the pictures on the screen in seconds since start)."""
    looks, shown = [], {}
    for block in re.split(r'^=== ', text, flags=re.M)[1:]:
        at = number(fields(block.splitlines()[0]).get('at'))
        got = re.search(r'frames-in (\d+) frames-out (\d+)', block)
        if got:
            silent = re.search(r'no-destination (\d+)', block)
            looks.append((at, int(got[1]), int(got[2]), int(silent[1]) if silent else 0))
        for match in re.finditer(r'^#(\d+) t=([\d.]+) (.*)$', block, flags=re.M):
            if re.search(r'swap=\d+ (base|both) ', match[3]) and ' res=shown' in match[3]:
                shown[int(match[1])] = float(match[2]) / 1000
    return looks, [shown[key] for key in sorted(shown)]


def decoder(looks, begin, end):
    """Pictures in, out and decoded without output between the first and the last look inside. All sessions together: the page may load others."""
    inside = [look for look in looks if begin <= look[0] <= end]
    return tuple(new - old for old, new in zip(inside[0][1:], inside[-1][1:])) if len(inside) > 1 else None


def stops(states):
    """(begin, end, 'picture' or 'clock', seconds buffered, ready) of one video."""
    found = []
    for kind in ('picture', 'clock'):
        start = None
        for old, new in zip(states, states[1:] + [None]):
            stands = False
            if new and not old['paused'] and not new['paused'] and not new['seeking']:
                runs = new['t'] - old['t'] >= 0.5 * (new['at'] - old['at']) and new['t'] > old['t']
                stands = runs and new['shown'] == old['shown'] if kind == 'picture' else new['t'] == old['t']
            if stands and start is None:
                start = old
            if not stands and start is not None:
                if old['at'] - start['at'] >= LEAST:
                    found.append((start['at'], old['at'], kind, start['ahead'], start['ready']))
                start = None
    return sorted(found)


def why(kind, ahead, moved, hidden):
    if hidden:
        return 'the page was not visible: WebKit shows no pictures then, which is right'
    if kind == 'clock':
        return 'nothing was loaded ahead: the network or the page' if ahead < 0.3 else 'there was video loaded ahead: WebKit or the decoder'
    if moved is None:
        return 'too short: fewer than two looks at the decoder'
    fed, out, silent = moved
    numbers = f' ({fed} in, {out} out, {silent} without output)'
    if fed - out - silent > 4:
        return 'the decoder had pictures and did not give them back: OURS, the decoder' + numbers
    if fed == 0:
        return 'nothing was given to the decoder: WebKit or the page' + numbers
    if silent > out:
        return 'WebKit decoded again from a key frame, after a seek or when it took its pictures back' + numbers
    return 'the decoder went on: WebKit did not put its pictures up' + numbers


def report(folder):
    folder = Path(folder)
    states, events = page((folder / 'page.txt').read_text())
    looks, shown = kernel((folder / 'kernel.txt').read_text())
    began = min(rows[0]['at'] for rows in states.values()) if states else 0
    lines = []
    lives = {when: {line.split(' ', 1)[1].strip() for line in (folder / 'processes.txt').read_text().splitlines() if line.startswith(when)} for when in ('before', 'after')}
    gone = sorted(lives['before'] - lives['after'])
    lines.append('WebKit processes that ended: ' + (', '.join(f'{row.rsplit("/", 1)[-1]} {row.split()[0]}' for row in gone) or 'none'))
    hides = [(at, what) for at, name, _, what in events if name == 'visibility']

    def hidden(begin, end):
        last = [what for at, what in hides if at <= begin]
        return bool(last and last[-1] == 'hidden') or any(begin < at < end and what == 'hidden' for at, what in hides)

    for video, rows in sorted(states.items(), key=lambda item: int(item[0])):
        # The probe is silent while nothing changes: a clock that stands has one state, and the next comes when it goes on.
        rows = [row for index, row in enumerate(rows) for row in ([row] if index + 1 == len(rows) or rows[index + 1]['at'] - row['at'] < 0.6 else [row, {**row, 'at': rows[index + 1]['at'] - 0.25}])]
        played = sum(max(0, new['t'] - old['t']) for old, new in zip(rows, rows[1:]) if new['t'] - old['t'] < 2)
        pictures = rows[-1]['shown'] - rows[0]['shown']
        if played < 1:
            continue
        lines.append(f'video {video}: {played:.1f} s played, {pictures:.0f} pictures ({pictures / played:.1f} a second)')
        for begin, end, kind, ahead, _ in stops(rows):
            lines.append(f'  at {begin - began:5.1f} s for {end - begin:.1f} s the {kind} stood still'
                         f'{" while the clock ran" if kind == "picture" else ""}: {why(kind, ahead, decoder(looks, begin, end), hidden(begin, end))}')
        for old, new in zip(rows, rows[1:]):
            if old['t'] > 2 and new['t'] < 1:
                near = {name for at, name, which, _ in events if which == video and old['at'] - 0.5 <= at <= new['at'] + 0.1}
                cause = ('the page loaded it again' if near & {'emptied', 'loadstart'} else 'it had ended' if 'ended' in near or new['loop'] else
                         'the page sought back' if 'seeking' in near else 'without any event: WebKit')
                lines.append(f'  at {new["at"] - began:5.1f} s it began again from {old["t"]:.1f} s: {cause}')
    gaps = sorted((new - old for old, new in zip(shown, shown[1:])), reverse=True)
    if gaps:
        lines.append(f'screen: {len(shown)} pictures in {shown[-1] - shown[0]:.1f} s; the longest without a new one {gaps[0] * 1000:.0f} ms, '
                     f'{sum(gap > 0.05 for gap in gaps)} over 50 ms')
    return lines


if __name__ == '__main__':
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    print('\n'.join(report(sys.argv[1])))
