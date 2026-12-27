# SPDX-License-Identifier: MIT
"""Reproduce the published control arithmetic from the saved runs, then show what each step of it could not know.

The old formulas are kept here on purpose and nowhere else. A published number matches when ours rounds to it."""
import json
import re
from bisect import bisect_right
from pathlib import Path

import join
from sources import Bad, load, need, parse_busy, parse_ps

PUBLISHED = Path(__file__).resolve().parent / 'fixtures/published.json'


def rounds_to(value, printed):
    """True when `value` rounds to the printed decimals (half a unit of the last place, plus float noise)."""
    places = len(printed.split('.')[1]) if '.' in printed else 0
    return abs(value - float(printed)) <= 0.5 * 10 ** -places + 1e-9


def old_row(c):
    """The published formulas on one fb4 capture."""
    j = c.meta
    before, after = j['counters_before'], j['counters_after']
    latches, span = len(c.flips), after['epoch'] - before['epoch']
    busy = [parse_busy(x['machdep.piano_gpu_busy']) for x in (before, after)]
    raw = (busy[1][0] - busy[0][0]) / 1e3 / latches
    out = dict(hz=j['fps'], outer_raw=raw, outer_rate=raw * j['seconds'] / span)
    ps = [parse_ps(x['ps']) for x in (before, after)]
    names = join.apps_of(c.scene)
    used = lambda some: sum(v[1] - ps[0][p][1] for p, v in ps[1].items() if v[0] in some and p in ps[0]) * 1000 / latches
    out.update(ws_cpu=used(('WindowServer',)), app_cpu=used(names))
    # The first and the last poll inside the wall marks, and the flips moved to the wall clock by the declared offset.
    a, b = round(j['pad_epoch_start'] * 1e6), round(j['pad_epoch_end'] * 1e6)
    polls = [r for r in c.reads['machdep.piano_gpu_busy'] if a <= r.t0 < b]
    lo, hi = polls[0].t0, polls[-1].t0
    n = sum(lo <= f.us + j['declared_offset'] < hi for f in c.flips)
    x, y = parse_busy(polls[0].body), parse_busy(polls[-1].body)
    out.update(inner_latches=n, submits=(y[1] - x[1]) / n, all_ms=(y[0] - x[0]) / 1e3 / n)
    mine = [k for k in c.jobs or () if lo <= k.t < hi]
    app = sum(k.gpu_us for k in mine) / 1e3 / n
    if mine:
        out.update(app_cb=len(mine), app_submissions=sum(k.submissions for k in mine), app_ms=app)
    out['remainder_ms'] = out['all_ms'] - app
    out['counter_histogram'] = j['gap_histogram_vsync']
    return out


def old_pan(folder):
    """GPU service by class from the kernel's one-second WORK lines against the ring entries on the same clock."""
    marks = json.loads((folder / 'z12-pan.json').read_text())
    keys = ('at-us', 'missed', 'polled', 'rs-jobs', 'rs-us', 'ext-jobs', 'ext-busy-us')
    work = []
    for line in (folder / 'r3b-lines.txt').read_text(errors='replace').splitlines():
        if 'R3b WORK ' in line:
            got = dict(re.findall(r'([\w-]+)=(\d+)', line))
            work.append({k: int(got[k]) for k in keys})
    work = [w for w in work if marks['start_us'] <= w['at-us'] <= marks['end_us']]
    need(len(work) >= 2, f'{folder.name}: fewer than two service lines in the pan')
    first, last, rest = work[0]['at-us'], work[-1]['at-us'], work[1:]
    need(not any(w['missed'] or w['polled'] for w in rest), f'{folder.name}: missed or polled fences')
    ring = [e['us'] for e in json.loads((folder / 'z12-pan-ring-entries.json').read_text())]
    n = bisect_right(ring, last) - bisect_right(ring, first)
    external = sum(w['ext-busy-us'] for w in rest)
    server = sum(w['rs-jobs'] * w['rs-us'] for w in rest)
    return dict(seconds=(last - first) / 1e6, latches=n, hz=n / (last - first) * 1e6, external_jobs=sum(w['ext-jobs'] for w in rest),
                server_jobs=sum(w['rs-jobs'] for w in rest), external_ms=external / 1e3 / n, server_ms=server / 1e3 / n,
                service=100 * (external + server) / (last - first))


def compare(ours, printed):
    """[(key, ours, printed, matches)] for the keys the publication printed."""
    return [(k, ours.get(k), v, ours.get(k) is not None and rounds_to(ours[k], v)) for k, v in printed.items() if k not in ('run', 'pan', 'folder')]


def split_sums(split):
    """The published CPU split adds up within the rounding of its cells (0.005 each)."""
    out = []
    for i, scene in enumerate(split['columns']):
        top = sum(r[i] for r in split['top_five'])
        driver = top + sum(r[i] for r in split['other_driver'])
        whole = split['driver'][i] + split['outside'][i]
        cells = len(split['top_five'])
        out += [(f'{scene}: five largest', top, split['top_five_sum'][i], abs(top - split['top_five_sum'][i]) <= .005 * (cells + 1)),
                (f'{scene}: driver rows', driver, split['driver'][i], abs(driver - split['driver'][i]) <= .005 * (cells + len(split['other_driver']) + 1)),
                (f'{scene}: whole', whole, split['whole'][i], abs(whole - split['whole'][i]) <= .005 * 3)]
    return out


def lessons(old, row):
    """What the old arithmetic hid in this run, in our terms."""
    out = []
    gpu, display = row['gpu'], row['display']
    if 'value' in gpu.get('all', {}):
        out.append(f'bracket busy over motion latches {old["outer_raw"]:.2f}, held to the motion rate {old["outer_rate"]:.2f}, '
                   f'same marks {gpu["all"]["low"]:.2f} to {gpu["all"]["high"]:.2f} ms per latch')
    if 'counter_disagrees' in display:
        zero = old['counter_histogram'].get('0', 0)
        out.append(f'{display["counter_disagrees"]} of {display["latches"] - 1} intervals differ by a refresh between the frame counter and the '
                   f'time ({zero} counted as no refresh, {display["same_refresh"]} by time)')
    out += row['clock']['notes']
    for name, p in row['service'].get('processes', {}).items():
        if p.get('untimed_submits'):
            out.append(f'{name}: {p["untimed_submits"]} kernel submits have no GPU time, so its {p["at_least"]:.2f} ms is a lower bound and '
                       f'the remainder {old["remainder_ms"]:.2f} ms is not WindowServer\'s')
    return out


def replay(controls=None, pans=None):
    """(report lines, numbers compared, numbers that differ). A missing run is an error, never a pass."""
    published = json.loads(PUBLISHED.read_text())
    lines, compared, wrong = [], 0, 0

    def judge(name, results):
        nonlocal compared, wrong
        bad = [r for r in results if not r[3]]
        compared, wrong = compared + len(results), wrong + len(bad)
        lines.append(f'{name}: {len(results) - len(bad)} of {len(results)} published numbers reproduced')
        lines.extend(f'  {k}: ours {v}, published {p}' for k, v, p, _ in bad)
    for entry in published['controls'] if controls else ():
        c = load(Path(controls) / entry['run'])
        need(not c.errors, f'{entry["run"]}: {"; ".join(c.errors)}')
        old = old_row(c)
        judge(entry['run'], compare(old, entry))
        lines.extend('  ' + l for l in lessons(old, join.row(c)))
    for entry in published['pans'] if pans else ():
        try:
            judge(f'{entry["pan"]} {entry["folder"]}', compare(old_pan(Path(pans) / entry['folder']), entry))
        except (OSError, KeyError, ValueError) as e:
            raise Bad(f'{entry["folder"]}: {type(e).__name__} {e}') from None
    judge('CPU split table', split_sums(published['cpu_split']))
    return lines, compared, wrong
