# SPDX-License-Identifier: MIT
"""One row per capture: latches joined to CPU, GPU service and pictures over the same marks.

A number is a dict with exactly one of
  value      a point, with the range [low, high] that clock and read uncertainty allow
  at_most / at_least   a bound: the counters cover more, or less, than the frames they are divided by
  withheld   the reason why there is no number; `range` is added when only its width was the reason
Nothing unknown is 0. Elapsed times and GPU service are never added to CPU time."""
from bisect import bisect_left
from collections import Counter

from sources import LEDGER_ROW, Bad, need, parse_busy, parse_cpufreq, parse_ledger, parse_ps, parse_state

# ANALYSIS-gpu-ms-per-frame-1226, common pass of T1-T4: time may be given to processes only within these.
CLOSE_MS, CLOSE_SHARE, TIMED, MARKS_US = 0.30, 0.05, 0.99, 50_000
APPS = {'finder': ('Finder',), 'desktop': ('Finder',), 'maps': ('Maps',), 'weather': ('Weather',),
        'browser': ('Safari', 'com.apple.WebKit.GPU', 'com.apple.WebKit.WebContent')}
PAGES = ('safari', 'canvas', 'scroll', 'content', 'drag', 'video', 'idle')


def withheld(why, **more):
    return dict(withheld=str(why), **more)


def attempt(fn, *args):
    try:
        return fn(*args)
    except Bad as e:
        return withheld(e)


def grow(values, what):
    """Last minus first; every step in between is checked, so a reset followed by growth cannot pass."""
    for a, b in zip(values, values[1:]):
        need(b >= a, f'{what} went backwards ({a} -> {b}): a reset')
    return values[-1] - values[0]


def apps_of(scene, app=None):
    return (app,) if app else APPS['browser'] if scene in PAGES else APPS.get(scene, ())


def rank(ordered, share):
    """Nearest rank."""
    return ordered[max(0, -int(-share * len(ordered) // 1) - 1)]


class Row:
    def __init__(self, capture, app=None, hz=None):
        self.c, self.apps = capture, apps_of(capture.scene, app)
        self.times = [f.us for f in capture.flips]
        ring_hz = capture.meta.get('hz') or 0
        self.hz = hz or (ring_hz if ring_hz in (60, 90, 120, 144) else 120)

    # ---- windows
    def window(self):
        need(self.c.covered, 'no covered flip interval')
        a, b = self.c.marks or self.c.covered
        need(self.c.covered[0] <= a < b <= self.c.covered[1], 'truncated: the flips do not cover the whole motion')
        return a, b

    def inside(self, name, interval):
        """Reads of a source that lie in a mono interval whatever the true clock offset is."""
        need(self.c.offset, 'no clock offset')
        lo, hi = self.c.offset
        return [r for r in self.c.reads.get(name, ()) if r.error is None and r.t0 - hi >= interval[0] and r.t1 - lo <= interval[1]]

    def select(self, name):
        """The reads to difference: those inside the motion, else the two around it when the flips cover those as well."""
        need(name in self.c.reads, f'{name}: not in this capture')
        got = self.inside(name, self.window())
        if len(got) >= 2:
            return got, 'inside the motion'
        got = self.inside(name, self.c.covered)
        bad = [r.error for r in self.c.reads[name] if r.error]
        need(len(got) >= 2, f'{name}: {bad[0]}' if bad else f'{name}: truncated, fewer than two reads in the interval of the flips')
        return got, 'between the reads around the motion'

    def latches(self, first, last):
        """(middle, fewest, most) flips between two reads, over every clock offset that is possible."""
        need(self.c.offset, 'no clock offset')
        lo, hi = self.c.offset
        count = lambda a, b: bisect_left(self.times, b) - bisect_left(self.times, a)
        offsets = {lo, hi}
        for stamp in (first.t0, first.t1, last.t0, last.t1):
            for us in self.times[max(0, bisect_left(self.times, stamp - hi) - 1):bisect_left(self.times, stamp - lo) + 1]:
                offsets.update(o for o in (stamp - us - 1, stamp - us, stamp - us + 1) if lo <= o <= hi)
        fewest = min(count(first.t1 - o, last.t0 - o) for o in offsets)
        most = max(count(first.t0 - o, last.t1 - o) for o in offsets)
        middle = (lo + hi) // 2
        n = count((first.t0 + first.t1) // 2 - middle, (last.t0 + last.t1) // 2 - middle)
        need(fewest > 0, 'no latch between the two reads: nothing to divide by')
        return n, fewest, most

    def per_latch(self, amount, latches, unit, scale=1.0):
        n, fewest, most = latches
        low, high = amount * scale / most, amount * scale / fewest
        out = dict(low=low, high=high, unit=unit + ' per latch', latches=n)
        if high - low > CLOSE_SHARE * high:
            return withheld('the clock offset leaves the latch count uncertain', range=out)
        return dict(value=amount * scale / n, **out)

    # ---- the display
    def display(self):
        a, b = self.window()
        flips = [f for f in self.c.flips if a <= f.us < b]
        need(len(flips) >= 3, f'{len(flips)} latches in the motion')
        period = 1e6 / self.hz
        gaps = [y.us - x.us for x, y in zip(flips, flips[1:])]
        steps = [round(g / period) for g in gaps]
        counter = [(y.frame - x.frame) & 0xffffffff for x, y in zip(flips, flips[1:])]        # the counter has 32 bits
        ordered = sorted(gaps)
        return dict(seconds=(b - a) / 1e6, latches=len(flips), fps=len(flips) / (b - a) * 1e6, hz=self.hz,
                    gap_ms=dict(p50=rank(ordered, .5) / 1e3, p95=rank(ordered, .95) / 1e3, p99=rank(ordered, .99) / 1e3, max=ordered[-1] / 1e3),
                    refreshes=dict(sorted(Counter(steps).items())), repeated=sum(s - 1 for s in steps if s > 1),
                    same_refresh=steps.count(0), off_grid=sum(abs(g / period - s) > .25 for g, s in zip(gaps, steps)),
                    counter_disagrees=sum(s != k for s, k in zip(steps, counter)))

    def pointer(self):
        a, b = self.window()
        need(self.c.presents, 'no flip trace: pointer-only updates are not separated (they are not in the flip ring either)')
        need(self.c.presents_covered, 'flip trace: no clock offset')
        first, last = self.c.presents_covered
        need(first <= a and last >= b, f'the flip trace covers {(max(0, min(b, last) - max(a, first))) / 1e6:.1f} of {(b - a) / 1e6:.1f} s')
        shown = Counter(p.kind for p in self.c.presents if p.shown and a <= p.us < b)
        return dict(pointer_only=shown['cursor'], with_picture=shown['base'] + shown['both'] + shown['boot'],
                    not_shown=sum(not p.shown for p in self.c.presents if a <= p.us < b))

    # ---- the GPU
    def gpu(self):
        reads, where = self.select('machdep.piano_gpu_busy')
        values = [parse_busy(r.body) for r in reads]
        busy, submits = (grow([v[i] for v in values], f'piano_gpu_busy {k}') for i, k in enumerate(('busy_us', 'submits')))
        need(busy > 0, 'piano_gpu_busy did not move: no GPU work, or the counter stands still')
        span = (reads[0].t1, reads[-1].t0)
        need(busy <= reads[-1].t1 - reads[0].t0, f'busy time {busy} us is longer than its interval: overlapping or foreign counters')
        n = self.latches(reads[0], reads[-1])
        a, b = self.window()
        offset = sum(self.c.offset) // 2
        out = dict(interval=where, seconds=(span[1] - span[0]) / 1e6, busy_us=busy, submits=submits,
                   busy_share=busy / (span[1] - span[0]), all=self.per_latch(busy, n, 'ms', 1e-3),
                   submits_per_latch=self.per_latch(submits, n, 'submits'),
                   unmeasured_s=dict(start=max(0, reads[0].t0 - offset - a) / 1e6, end=max(0, b - reads[-1].t1 + offset) / 1e6))
        out['clock'] = attempt(self.clock, reads, values, n)
        return out

    def clock(self, reads, values, n):
        """Cycles from the clock samples between each pair of busy reads: the lowest and the highest clock seen bound them."""
        samples = [(r.t0, parse_state(r.body)[1]) for r in self.c.reads.get('machdep.piano_gpu_state', ()) if r.error is None]
        low = high = 0
        seen = Counter()
        for (a, x), (b, y) in zip(zip(reads, values), zip(reads[1:], values[1:])):
            mhz = [m for t, m in samples if a.t0 <= t <= b.t1]
            near = [m for t, m in samples if t < a.t0][-1:]
            need(mhz, 'no GPU clock sample between two busy reads')
            low, high = low + (y[0] - x[0]) * min(mhz + near), high + (y[0] - x[0]) * max(mhz + near)
            seen.update(mhz)
        span = dict(low=low / 1e6 / n[2], high=high / 1e6 / n[1], unit='million cycles per latch')
        cycles = dict(value=(low + high) / 2e6 / n[0], **span) if span['high'] - span['low'] <= CLOSE_SHARE * span['high'] else \
            withheld('the GPU clock moved between samples', range=span)
        return dict(mhz_samples=dict(sorted(seen.items())), cycles=cycles)

    # ---- pictures and GPU service by process
    def ledger(self):
        name = 'machdep.piano_gpu_frames'
        reads, where = self.select(name)
        tables = [parse_ledger(r.body) for r in reads]
        a, b = tables[0], tables[-1]
        us = grow([t['head']['now_us'] for t in tables], 'piano_gpu_frames now_us')
        need(us > 0, 'piano_gpu_frames: the same time twice')
        head = {k: grow([t['head'][k] for t in tables], f'piano_gpu_frames {k}')
                for k in ('mixed_us', 'lost', 'skipped', 'late', 'rows_full', 'surfaces_full')}
        total = lambda t: {k: sum(r[k] for r in t['rows'].values()) for k in LEDGER_ROW}
        whole = {k: grow([total(t)[k] for t in tables], f'piano_gpu_frames {k} of all rows') for k in LEDGER_ROW}
        zero = dict.fromkeys(LEDGER_ROW, 0)
        servers = [{r['pid'] for r in t['rows'].values() if r['role'] == 'ws'} for t in (a, b)]
        need(servers[0] and servers[0] == servers[1], f'WindowServer restarted or is missing ({sorted(servers[0])} -> {sorted(servers[1])})')
        rows = {}
        for key, r in b['rows'].items():
            old = a['rows'].get(key)
            need(old is None or (old['pid'], old['name']) == (r['pid'], r['name']), f'piano_gpu_frames: row {key[0]} changed its process')
            rows[key] = dict({k: grow([(old or zero)[k], r[k]], f'piano_gpu_frames {k} of pid {r["pid"]}') for k in LEDGER_ROW},
                             pid=r['pid'], role=r['role'], name=r['name'], new=old is None)
        need(whole['gpu_us'] + head['mixed_us'] <= us + MARKS_US, 'GPU service adds up to more than the interval: overlapping rows')
        n = self.latches(reads[0], reads[-1])
        jobs = whole['jobs'] + head['lost'] + head['skipped']
        need(jobs > 0, 'piano_gpu_frames: no job finished')
        timed = 1 - (whole['untimed'] + head['lost'] + head['skipped']) / jobs
        at_mark = [(t['head']['fence'] - t['head']['accounted']) & 0xffffffff for t in (a, b)]       # fences have 32 bits
        return dict(interval=where, seconds=us / 1e6, head=head, whole=whole, rows=rows, latches=n, timed_share=timed, jobs=jobs,
                    unfinished_at_marks=at_mark, retired_rows=sum(k not in b['rows'] for k in a['rows']), reads=(reads[0], reads[-1]))

    def service(self, ledger):
        """GPU service by process, closed against the busy counter, or only its lower bounds."""
        busy = self.c.reads.get('machdep.piano_gpu_busy', ())
        n, reasons, picked = ledger['latches'], [], []
        for read in ledger['reads']:
            near = min((r for r in busy if r.error is None), key=lambda r: abs(r.t0 - read.t0), default=None)
            need(near, 'no busy counter to close the processes against')
            picked.append(near)
            if abs(near.t0 - read.t0) > MARKS_US:
                reasons.append(f'busy and ledger were read {abs(near.t0 - read.t0) / 1e3:.0f} ms apart')
        all_us = grow([parse_busy(r.body)[0] for r in picked], 'piano_gpu_busy busy_us')
        named = ledger['whole']['gpu_us']
        residual = (all_us - named) / 1e3 / n[0]
        limit = max(CLOSE_MS, CLOSE_SHARE * all_us / 1e3 / n[0])
        if ledger['timed_share'] < TIMED:
            reasons.append(f'{100 * ledger["timed_share"]:.1f} % of the jobs have a time of their own, {100 * TIMED:.0f} are needed')
        if abs(residual) > limit:
            reasons.append(f'|busy - processes| is {abs(residual):.2f} ms per latch, {limit:.2f} is allowed')
        for key in ('lost', 'skipped', 'rows_full'):
            if ledger['head'][key]:
                reasons.append(f'{key} grew by {ledger["head"][key]}')
        processes = {}
        for r in sorted(ledger['rows'].values(), key=lambda r: -r['gpu_us']):
            if r['jobs']:
                ms = self.per_latch(r['gpu_us'], n, 'ms', 1e-3)
                processes[f'{r["name"]}[{r["pid"]}]'] = dict(ms if not reasons else dict(at_least=r['gpu_us'] / 1e3 / n[2], unit='ms per latch'),
                                                              jobs=r['jobs'], untimed=r['untimed'])
        return dict(attribution=withheld('; '.join(reasons)) if reasons else 'closed', processes=processes,
                    residual_ms=residual, mixed_ms=ledger['head']['mixed_us'] / 1e3 / n[0], timed_share=ledger['timed_share'],
                    unfinished_at_marks=ledger['unfinished_at_marks'])

    def pictures(self, ledger):
        """What the app made and what the compositor used. A picture that was read is not yet a latch."""
        rows = [r for r in ledger['rows'].values() if r['role'] not in ('ws', 'driver')]
        keys = ('pictures', 'read', 'replaced', 'freed', 'reread', 'unlisted')
        add = lambda some: {k: sum(r[k] for r in some) for k in keys}
        out = dict(seconds=ledger['seconds'], latches=ledger['latches'][0], everyone=add(rows))
        # The kernel keeps 19 characters of a name.
        mine = [r for r in rows if any(r['name'] == a[:19] for a in self.apps)]
        out['app'] = dict(add(mine), pids=sorted({r['pid'] for r in mine})) if mine else \
            withheld(f'missing app: no row of {" or ".join(self.apps) or "an app (name it with --app)"}')
        if out['everyone']['unlisted'] or ledger['head']['rows_full']:
            out['latches_without_new_picture'] = withheld(f'{out["everyone"]["unlisted"]} jobs did not list their surfaces')
        else:       # one picture read reaches at most one first latch; several can reach the same one
            out['latches_without_new_picture'] = dict(at_least=max(0, ledger['latches'][1] - out['everyone']['read']))
        return out

    def logged(self):
        """Without the ledger: the GPU time that one process logged for its own render command buffers. Never a remainder's owner."""
        need(self.c.jobs is not None, 'no per-process source: neither piano_gpu_frames nor a driver log')
        reads, _ = self.select('machdep.piano_gpu_busy')
        a, b = reads[0].t0, reads[-1].t0
        need(self.c.jobs_covered[0] <= a and self.c.jobs_covered[1] >= b, 'truncated: the driver log does not cover the busy reads')
        jobs = [j for j in self.c.jobs if a <= j.t < b]
        n = self.latches(reads[0], reads[-1])
        out = dict(processes={}, attribution=withheld('the log has no WindowServer time and counts only render command buffers'))
        for pid, name in sorted({(j.pid, j.name) for j in jobs}):
            mine = [j for j in jobs if j.pid == pid]
            total = {k: sum(getattr(j, k) for j in mine) for k in ('gpu_us', 'chunks', 'timed', 'submissions', 'submits', 'cpu_us', 'elapsed_us')}
            need(total['gpu_us'] <= b - a, f'{name} logs {total["gpu_us"]} us of GPU time in {b - a} us: overlapping records')
            out['processes'][f'{name}[{pid}]'] = dict(
                at_least=total['gpu_us'] / 1e3 / n[2], unit='ms per latch', command_buffers=len(mine), partial=sum(j.timed < j.chunks for j in mine),
                timed_chunks=total['timed'], chunks=total['chunks'], untimed_submits=total['submits'] - total['submissions'],
                worker_cpu_ms=total['cpu_us'] / 1e3 / n[0], worker_blocked_elapsed_ms=max(0, total['elapsed_us'] - total['cpu_us']) / 1e3 / n[0])
        missing = [a for a in self.apps if a not in {j.name for j in jobs}]
        if missing:
            out['missing_app'] = f'{", ".join(missing)} logged no render command buffer: unknown, not zero'
        busy = grow([parse_busy(r.body)[0] for r in reads], 'piano_gpu_busy busy_us')
        out['residual_ms'] = (busy - sum(j.gpu_us for j in jobs)) / 1e3 / n[0]
        need(out['residual_ms'] >= 0, f'the logged GPU time exceeds the busy counter by {-out["residual_ms"]:.2f} ms per latch')
        return out

    # ---- the CPU and the rest
    def cpu(self):
        if 'ps' in self.c.reads:
            reads, where = self.select('ps')
            n, bound = self.latches(reads[0], reads[-1]), None
        else:
            reads = self.c.reads.get('ps.bracket', ())
            need(len(reads) == 2, 'ps: not in this capture')
            a, b = self.window()
            lo, hi = self.c.offset or (0, 0)
            need(self.c.offset and reads[0].t1 - lo <= a and reads[1].t0 - hi >= b, 'ps: the reads do not enclose the motion')
            n, bound = bisect_left(self.times, b) - bisect_left(self.times, a), 'at_most'
            where = 'the reads enclose the motion; the latches outside it are unknown, so this is an upper bound'
        first, last = parse_ps(reads[0].body), parse_ps(reads[-1].body)
        for table in (first, last):
            need(sum(v[0] == 'WindowServer' for v in table.values()) == 1, 'ps: not exactly one WindowServer')
        out = dict(interval=where, seconds=(reads[-1].t0 - reads[0].t0) / 1e6, processes={},
                   ended=sum(p not in last for p in first), started=sum(p not in first for p in last))
        for pid, (name, used, rss) in sorted(last.items()):
            if name != 'WindowServer' and name not in self.apps:
                continue
            need(pid in first and first[pid][0] == name, f'{name}[{pid}] started between the reads: restarted')
            ms = 1000 * grow([first[pid][1], used], f'CPU time of {name}')
            out['processes'][f'{name}[{pid}]'] = dict(
                dict(at_most=ms / n, unit='ms per latch') if bound else self.per_latch(ms, n, 'ms'), rss_mib=[first[pid][2] / 1024, rss / 1024])
        gone = [f'{v[0]}[{p}]' for p, v in first.items() if v[0] in self.apps + ('WindowServer',) and p not in last]
        need(not gone, f'{", ".join(gone)} ended between the reads')
        missing = [a for a in self.apps[:1] if a not in {v[0] for v in last.values()}]
        if missing:
            out['missing_app'] = f'{missing[0]} is not running: unknown, not zero'
        return out

    def machine(self):
        reads, where = self.select('machdep.piano_cpufreq_state')
        a, b = parse_cpufreq(reads[0].body), parse_cpufreq(reads[-1].body)
        out = dict(interval=where, power=dict(before=a['power'], after=b['power']))
        for c in ('c0', 'c1'):
            need(a[c].keys() == b[c].keys(), f'piano_cpufreq_state: other levels in {c}')
            ms = {mhz: grow([a[c][mhz], b[c][mhz]], f'time of {c} at {mhz} MHz') for mhz in b[c]}
            need(sum(ms.values()) > 0, f'piano_cpufreq_state: {c} did not count')
            out[c + '_mhz'] = sum(m * t for m, t in ms.items()) / sum(ms.values())
        return out

    def build(self):
        c = self.c
        row = dict(format='direct-perf-row-1', capture=c.name, kind=c.kind, scene=c.scene, errors=c.errors, clock=dict(notes=c.clock_notes))
        if c.offset:
            row['clock']['offset_uncertainty_ms'] = (c.offset[1] - c.offset[0]) / 1000
        for name in ('display', 'pointer', 'gpu', 'cpu', 'machine'):
            row[name] = attempt(getattr(self, name))
        ledger = attempt(self.ledger) if 'machdep.piano_gpu_frames' in c.reads else None
        if ledger is None:
            row['service'] = attempt(self.logged)
            row['pictures'] = withheld('no piano_gpu_frames in this capture: made, read and replaced pictures are unknown')
        elif 'withheld' in ledger:
            row['service'] = row['pictures'] = ledger
        else:
            row['service'], row['pictures'] = attempt(self.service, ledger), attempt(self.pictures, ledger)
        return row


def row(capture, app=None, hz=None):
    return Row(capture, app, hz).build()
