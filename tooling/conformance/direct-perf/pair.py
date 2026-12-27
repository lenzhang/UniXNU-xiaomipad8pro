# SPDX-License-Identifier: MIT
"""Runs of two builds -> one table with every run, the medians, the tails and what may not be concluded."""
import json
from pathlib import Path
from statistics import median

import join
import results
from sources import Bad, _marks, load, need


def load_run(path):
    """(run, {metric name: metric}, notes). A part that cannot be used raises: a run is whole or it is not a run."""
    path = Path(path)
    run = results.read(path, 'run')
    here, metrics, notes = path.parent, {}, []
    parts = run['parts']
    need(parts, f'{run["id"]}: no result file')

    def put(got, what):
        for name in got[0]:
            need(name not in metrics, f'{run["id"]}: {name} twice')
        metrics.update(got[0])
        notes.extend(f'{run["id"]} {what}: {n}' for n in got[1])
    for one in parts.get('captures', ()):
        c = load(here / one['file'])
        doc = results.read(here / one['page'], 'page') if 'page' in one else None
        if doc:
            need(doc['scene'] == c.scene, f'{run["id"]}: the page shows {doc["scene"]}, the capture is of {c.scene}')
            try:
                _marks(c, round(doc['wall_start_ms'] * 1000), round(doc['wall_end_ms'] * 1000))
            except Bad as e:
                c.errors.append(str(e))
            put(results.page(doc), one['page'])
        put(results.capture(join.row(c, one.get('app'), run['machine']['panel_hz'])), one['file'])
    if 'workload' in parts:
        doc = results.read(here / parts['workload'], 'workload')
        need(doc['os_build'] == run['machine']['os_build'], f'{run["id"]}: the workload ran on {doc["os_build"]}, the run says {run["machine"]["os_build"]}')
        put(results.workload(doc), 'workload')
        run['workload'] = dict(run=doc['run'], options=doc['options'], order=doc['order'], device=doc['device'])
    if 'motionmark' in parts:
        doc = results.read(here / parts['motionmark'])
        put(results.motionmark(doc), 'MotionMark')
        run['motionmark'] = doc['options']
    if 'ml' in parts:
        put(results.ml(here / parts['ml']), 'ML')
    if 'driver' in parts:
        put(results.driver(here / parts['driver']), 'driver')
    notes += [f'{run["id"]} {name}: {m[k]}' for name, m in metrics.items() for k in ('count', 'beside', 'size') if k in m and 'summary' not in m]
    return run, metrics, notes


def same(runs, what, value):
    """Every run must agree, or the difference between two builds has a second cause."""
    seen = {}
    for run in runs:
        seen.setdefault(json.dumps(value(run), sort_keys=True), run['id'])
    need(len(seen) == 1, f'{what} differs: ' + ', '.join(f'{i} {v[:80]}' for v, i in seen.items()))


def pair(paths):
    """(table rows, notes, runs)."""
    loaded = [load_run(p) for p in paths]
    runs = [r for r, _, _ in loaded]
    sides = {s: [x for x in loaded if x[0]['side'] == s] for s in ('baseline', 'change')}
    need(all(sides.values()), 'runs of both sides are needed')
    need(len({r['id'] for r in runs}) == len(runs), 'a run id twice')
    used = [r['workload']['run'] for r in runs if 'workload' in r]
    need(len(set(used)) == len(used), 'the same workload result in two runs')
    same(runs, 'machine', lambda r: r['machine'])
    with_workload, with_motionmark = [r for r in runs if 'workload' in r], [r for r in runs if 'motionmark' in r]
    if with_workload:
        same(with_workload, 'workload', lambda r: {k: v for k, v in r['workload'].items() if k != 'run'})
    if with_motionmark:
        same(with_motionmark, 'MotionMark options', lambda r: r['motionmark'])
    for side, some in sides.items():
        same([r for r, _, _ in some], f'revision of the {side}', lambda r: r['revision'])
    before, after = (sides[s][0][0]['revision'] for s in ('baseline', 'change'))
    need(before != after, 'baseline and change are the same revision')
    notes = [n for _, _, more in loaded for n in more]
    order = [r['side'] for r in sorted(runs, key=lambda r: r['started'])]
    if len(runs) > 2 and sum(a != b for a, b in zip(order, order[1:])) < 2:
        notes.append('one side ran before the other: warming and drift are not separated from the change')
    targets = json.loads((results.HERE / 'targets.json').read_text())['targets']
    table = [compare(name, [m.get(name) for _, m, _ in sides['baseline']], [m.get(name) for _, m, _ in sides['change']], targets)
             for name in dict.fromkeys(n for _, m, _ in loaded for n in m)]
    known = {row['metric'] for row in table if row['change'].get('median') is not None}
    notes += [f'target without a measurement: {t["metric"]}' for t in targets if t['metric'] not in known]
    return table, notes, runs


def side_of(some, better):
    """Each run's median, then the median of those; the tails over all samples."""
    out = dict(runs=[median(m['samples']) if m and 'samples' in m else None for m in some])
    summary = lambda m: 'its own summary: ' + ', '.join(f'{k} {number(v)}' for k, v in m['summary'].items())
    lost = [('not measured' if m is None else m.get('withheld') or summary(m)) for m in some if not (m and 'samples' in m)]
    if lost:
        out['withheld'] = f'{len(lost)} of {len(some)} runs: {lost[0]}'
        return out
    whole = results.stats([x for m in some for x in m['samples']], better)
    return dict(out, median=median(out['runs']), p95=whole['p95'], worst=whole['worst'], count=whole['count'])


def compare(name, base, change, targets):
    one = next(m for m in base + change if m)
    row = dict(metric=name, unit=one['unit'], better=one['better'], baseline=side_of(base, one['better']), change=side_of(change, one['better']))
    a, b = row['baseline'], row['change']
    if 'median' in a and 'median' in b:
        if any(m.get('clock_moved') for m in base + change):
            row['difference'] = 'withheld: the GPU clock moved during a run'
        else:
            if a['median']:
                row['percent'] = 100 * (b['median'] / a['median'] - 1)
            if min(a['runs']) <= max(b['runs']) and min(b['runs']) <= max(a['runs']):
                row['difference'] = 'inside the spread of the runs'
            elif min(len(base), len(change)) < 3:
                row['difference'] = 'fewer than three runs a side'
            elif one['better']:
                row['difference'] = 'better' if (b['median'] > a['median']) == (one['better'] == 'more') else 'worse'
            else:
                row['difference'] = 'moved'
    for t in targets:
        if t['metric'] == name:
            kind = 'at_least' if 'at_least' in t else 'at_most'
            row['target'] = {kind: t[kind], 'local': True}
            row['target']['met'] = None if 'median' not in b else b['median'] >= t[kind] if kind == 'at_least' else b['median'] <= t[kind]
    return row


def number(x):
    return '-' if x is None else f'{x:.0f}' if abs(x) >= 1000 else f'{x:.3g}' if abs(x) < 1 else f'{x:.2f}'


def markdown(table, notes, runs):
    out = ['| run | side | Direct | kernel | started |', '|---|---|---|---|---|']
    for r in sorted(runs, key=lambda r: r['started']):
        out.append(f'| {r["id"]} | {r["side"]} | {r["revision"]["direct"][:12]} | {r["revision"]["kernel"][:12]} | {r["started"]} |')
    out += ['', '| metric | unit | baseline runs | median | p95 | worst | change runs | median | p95 | worst | difference | local target |', '|---|---|---|---|---|---|---|---|---|---|---|---|']
    for row in table:
        cells = [row['metric'], row['unit']]
        for side in (row['baseline'], row['change']):
            cells.append(' '.join(number(x) for x in side['runs']))
            cells += [number(side[k]) for k in ('median', 'p95', 'worst')] if 'median' in side else [side['withheld'], '-', '-']
        cells.append((f'{row["percent"]:+.1f} %, ' if 'percent' in row else '') + row.get('difference', '-'))
        t = row.get('target')
        cells.append('-' if not t else f'{"≥" if "at_least" in t else "≤"} {t.get("at_least", t.get("at_most"))}: ' + {None: 'unknown', True: 'met', False: 'not met'}[t['met']])
        out.append('| ' + ' | '.join(str(c).replace('|', '/') for c in cells) + ' |')
    return '\n'.join(out + [''] + [f'* {n}' for n in notes]) + '\n'
