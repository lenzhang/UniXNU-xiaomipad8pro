# SPDX-License-Identifier: MIT
"""Results of the workload program, the page, MotionMark 1.3.1, the ML runner and the driver's counters -> named metrics.

A metric is dict(unit, better, samples=[...]) or dict(unit, better, withheld=reason). `better` is 'less', 'more' or None.
A file whose answers, version or metadata are wrong raises Bad: it has no metrics at all."""
import hashlib
import importlib.util
import json
import math
import struct
from pathlib import Path
from statistics import median

from join import TIMED, rank
from sources import Bad, need

HERE = Path(__file__).resolve().parent
TYPES = dict(object=dict, array=list, string=str, boolean=bool, integer=int, number=(int, float))


def validate(value, schema, at='document'):
    """The part of JSON Schema that schema/*.json uses. An unknown keyword is an error, so no rule is silently skipped."""
    unknown = set(schema) - {'$schema', 'title', 'description', 'type', 'const', 'enum', 'required', 'properties', 'additionalProperties', 'items', 'minItems', 'maxItems', 'minimum', 'minLength'}
    need(not unknown, f'schema: unknown keywords {sorted(unknown)}')
    kind = schema.get('type')
    if kind:
        need(isinstance(value, TYPES[kind]) and (kind == 'boolean' or not isinstance(value, bool)), f'{at}: not of type {kind}')
        need(kind != 'number' or math.isfinite(value), f'{at}: not a finite number')
    need('const' not in schema or value == schema['const'], f'{at}: {value!r} instead of {schema.get("const")!r}')
    need('enum' not in schema or value in schema['enum'], f'{at}: {value!r} is not one of {schema.get("enum")}')
    need(value >= schema['minimum'] if 'minimum' in schema else True, f'{at}: below {schema.get("minimum")}')
    need(len(value) >= schema['minLength'] if 'minLength' in schema else True, f'{at}: empty')
    if isinstance(value, dict):
        for key in schema.get('required', ()):
            need(key in value, f'{at}: {key} is missing')
        rest = schema.get('additionalProperties')
        for key, one in value.items():
            if key in schema.get('properties', {}):
                validate(one, schema['properties'][key], f'{at}.{key}')
            elif rest is not None:
                need(rest is not False, f'{at}: unexpected {key}')
                validate(one, rest, f'{at}.{key}')
    if isinstance(value, list):
        need(schema.get('minItems', 0) <= len(value) <= schema.get('maxItems', math.inf), f'{at}: {len(value)} entries')
        for i, one in enumerate(value):
            validate(one, schema.get('items', {}), f'{at}[{i}]')


def read(path, schema=None):
    try:
        value = json.loads(Path(path).read_text(encoding='utf-8'))
    except (OSError, ValueError) as e:
        raise Bad(f'{Path(path).name}: {type(e).__name__}') from None
    if schema:
        validate(value, json.loads((HERE / f'schema/{schema}.schema.json').read_text()), Path(path).name)
    return value


def metric(unit, better, samples=None, **more):
    return dict(unit=unit, better=better, **({} if samples is None else dict(samples=samples)), **more)


# ---- the workload program
def turns(words, count):
    """value -> value * 1664525 + 1013904223 (mod 2^32), count times, from value = index."""
    factor, addend, f, a = 1, 0, 1664525, 1013904223
    n = count
    while n:
        if n & 1:
            factor, addend = factor * f % 2**32, (addend * f + a) % 2**32
        f, a, n = f * f % 2**32, (a * f + a) % 2**32, n >> 1
    return [(i * factor + addend) % 2**32 for i in range(words)]


def expected(a):
    """The words that one answer must hold, from its kernel's definition (kernels.metal)."""
    kernel = a['kernel']
    if kernel == 'turns':
        return turns(a['words'], a['count'])
    if kernel == 'seededKernel':
        return [a['seed'] ^ i for i in range(a['words'])]
    if kernel == 'touch':
        full, extra = divmod(a['dispatches'], a['slots'])
        return [a['rounds'] * (full + (i // 64 < extra)) for i in range(a['words'])]
    raise Bad(f'answer: unknown kernel {kernel!r}')


def check_answers(answers):
    known = {}
    for a in answers:
        key = tuple(sorted((k, v) for k, v in a.items() if k not in ('what', 'sha256')))
        if key not in known:
            try:
                words = expected(a)
            except KeyError as e:
                raise Bad(f'answer of {a["what"]}: {e} is missing') from None
            known[key] = hashlib.sha256(struct.pack(f'<{len(words)}I', *words)).hexdigest()
        need(known[key] == a['sha256'], f'WRONG ANSWER: {a["what"]}')


ANSWERED = dict(pipelines=('compute pipeline',), record=('record dependent', 'record independent', 'record concurrent'),
                wait=('wait back_to_back', 'wait each_refresh'), short=('short job',))
CLOCK_MOVED = 0.03


def workload(doc):
    """(metrics, notes) of a validated direct-perf-workload-1 document."""
    names = {a['what'] for a in doc['answers']}
    order, sections, out, notes = doc['order'], doc['sections'], {}, []
    need(set(order) == set(sections) and len(doc['clock_us']) == len(order) + 1, 'workload: sections and clock checks do not match')
    need('clock' in names, 'workload: no answer of the clock check')
    for section in order:
        for what in ANSWERED.get(section, ()):
            need(what in names, f'workload: no answer of {what}')
    check_answers(doc['answers'])
    for i, section in enumerate(order):
        a, b = (median(c) for c in doc['clock_us'][i:i + 2])
        moved = abs(a - b) / min(a, b)
        got = dict(first=_first, pipelines=_pipelines, record=_record, wait=_wait, short=_short)[section](sections[section])
        if moved > CLOCK_MOVED:
            notes.append(f'{section}: the clock check took {a:.0f} us before and {b:.0f} us after')
            for name, m in got.items():
                if section in ('wait', 'short') or 'GPU' in name:        # the others are CPU time or compilation
                    m['clock_moved'] = True
        out.update(got)
    out['clock check'] = metric('us', None, [x for c in doc['clock_us'] for x in c])
    for key in ('footprint', 'metal_allocated'):
        out[f'memory {key}'] = metric('MiB', 'less', [doc['after'][key] / 2**20])
    for when in ('before', 'after'):
        if doc[when]['low_power'] or doc[when]['thermal']:
            notes.append(f'{when} the run: low power {doc[when]["low_power"]}, thermal state {doc[when]["thermal"]}')
    return out, notes


def _first(cases):
    out, order = {}, ('spawned', 'entered', 'device', 'library', 'pipeline', 'committed', 'answered')
    for how, runs in cases.items():
        for r in runs:
            need(all(k in r for k in order), f'first {how}: a stamp is missing')
            need(all(r[a] <= r[b] for a, b in zip(order, order[1:])), f'first {how}: the stamps are out of order')
        ms = lambda a, b: [(r[b] - r[a]) / 1e6 for r in runs]
        # Two boundaries, because the published one is not stated: with and without the start of the process.
        out[f'first use {how}, from spawn'] = metric('ms', 'less', ms('spawned', 'answered'))
        out[f'first use {how}, from main'] = metric('ms', 'less', ms('entered', 'answered'))
        for a, b, name in (('entered', 'device', 'device and queue'), ('device', 'library', 'library'), ('library', 'pipeline', 'pipeline'),
                           ('pipeline', 'committed', 'record and commit'), ('committed', 'answered', 'commit to answer')):
            out[f'first use {how}, {name}'] = metric('ms', 'less', ms(a, b))
    return out


def _pipelines(s):
    out = {}
    for when in ('cold', 'hot', 'new_process'):
        for kind in ('compute', 'render'):
            one = s[when][kind]
            need(len(one['build_us']) == len(one['specialize_us']) > 0, f'pipelines {when}: samples are missing')
            out[f'pipeline {kind} {when}'] = metric('us', 'less', [a + b for a, b in zip(one['specialize_us'], one['build_us'])])
    return out


def timed(unit, samples, good):
    """Samples that need the job's GPU times. A job without them has 0 there: it is left out, and too many of them leave no number."""
    n = sum(good)
    if n < TIMED * len(good):
        return metric(unit, 'less', withheld=f'{len(good) - n} of {len(good)} jobs have no GPU time between commit and return')
    return metric(unit, 'less', [x for x, ok in zip(samples, good) if ok], **({} if n == len(good) else dict(count=f'{n} of {len(good)} jobs with a GPU time')))


def _record(s):
    out = {}
    for kind, one in s.items():
        need(one['dispatches'] == 2000, f'record {kind}: {one["dispatches"]} dispatches, the reference shape has 2000')
        for key, name in (('thread_us', 'this thread'), ('process_us', 'process')):
            out[f'dispatch {kind}, {name}'] = metric('us', 'less', one[key])
        out[f'dispatch {kind}, GPU'] = timed('us', one['gpu_us'], [x > 0 for x in one['gpu_us']])
    return out


def _wait(s):
    out = {}
    for rhythm, one in s.items():
        parts = ('total_us', 'record_us', 'commit_us', 'to_gpu_start_us', 'gpu_us', 'gpu_end_to_return_us')
        need(one['total_us'] and all(len(one[k]) == len(one['total_us']) for k in parts), f'wait {rhythm}: samples are missing')
        good = [a >= 0 and b > 0 and c >= 0 for a, b, c in zip(*(one[k] for k in parts[3:]))]
        for key, name in zip(parts, ('total', 'record', 'commit returns', 'commit to GPU start', 'GPU', 'GPU end to return')):
            out[f'submit and wait {rhythm}, {name}'] = timed('us', one[key], good) if key in parts[3:] else metric('us', 'less', one[key])
        out[f'submit and wait {rhythm}, process CPU'] = metric('us', 'less', [one['process_cpu_us']])
    return out


def _short(s):
    out = {}
    right = lambda j: len(j) == 4 and j[0] <= j[1] < j[2] <= j[3]
    long_jobs = [j for r in s['long'] for j in r['jobs'] if right(j)]
    waiting = lambda j: any(l[0] <= j[0] < l[2] for l in long_jobs)        # a long job was committed and not finished
    need(any(map(right, s['alone'])), 'short: no job has a GPU time, so its size is unknown')
    for when in ('alone', 'beside'):
        need(s[when], f'short {when}: no job')
        jobs = s[when] if when == 'alone' else [j for j in s[when] if waiting(j)]
        for name, a, b in (('commit to GPU start', 0, 1), ('GPU start to end', 1, 2), ('commit to return', 0, 3)):
            ms = [(j[b] - j[a]) / 1e6 for j in jobs]
            name = f'short job {when}, {name}'
            out[name] = metric('ms', 'less', withheld='no short job ran while a long one was in flight') if not jobs else \
                metric('ms', 'less', ms) if b == 3 else timed('ms', ms, list(map(right, jobs)))
            if when == 'beside':
                out[name]['beside'] = f'{len(jobs)} of {len(s[when])} beside a long job'
    size = [(j[2] - j[1]) / 1e3 for j in s['alone'] if right(j)]
    if abs(median(size) / s['wanted_us'] - 1) > .1:
        for k in out:
            out[k]['size'] = f'the job takes {median(size):.0f} us alone, {s["wanted_us"]:.0f} were wanted'
    for i, r in enumerate(s['long']):
        jobs = [j for j in r['jobs'] if right(j)]
        need(jobs, 'short: a computing process has no job with a GPU time')
        out[f'long job {i + 1}, GPU start to end'] = metric('ms', None, [(j[2] - j[1]) / 1e6 for j in jobs])
        span = max(j[3] for j in r['jobs']) - min(j[0] for j in r['jobs'])
        out[f'long client {i + 1}, jobs per second'] = metric('1/s', 'more', [len(r['jobs']) / span * 1e9])
    return out


# ---- the page (page/scenes.html)
def page(doc):
    """(metrics, notes). requestAnimationFrame counts callbacks, not pictures on the panel: those come from the capture's latches."""
    scene, gaps = doc['scene'], doc['intervals_ms']
    total = sum(gaps)
    need(all(g >= 0 for g in gaps) and total > 0, 'page: time goes backwards')
    clock = doc['wall_end_ms'] - doc['wall_start_ms']
    need(abs(clock - total) <= max(50, .01 * total), f'page: {total:.0f} ms of callbacks in {clock:.0f} ms of wall clock')
    need(total >= .98 * 1000 * doc['seconds'], f'page: {total / 1000:.1f} of {doc["seconds"]} s')
    need(doc['hidden'] == 0, 'page: it was hidden during the run')
    need(scene in ('idle', 'video') or doc['changed'] >= .99 * len(gaps), f'page: only {doc["changed"]} of {len(gaps)} callbacks changed the picture')
    out = {f'page {scene}, callbacks': metric('1/s', 'more', [1000 * len(gaps) / total]), f'page {scene}, callback interval': metric('ms', 'less', gaps)}
    if scene == 'video':
        v = doc['video']
        need((v['width'], v['height']) == (1920, 1080), f'video: {v["width"]}x{v["height"]}, not 1920x1080')
        need(abs(v['media_seconds'] / (clock / 1000) - 1) < .02, f'video: {v["media_seconds"]:.1f} s of it played in {clock / 1000:.1f} s')
        rate = v['total'] / v['media_seconds']
        need(abs(rate - 60) < 1.5, f'video: {rate:.1f} frames/s, not 60')
        out['video frames dropped'] = metric('frames', 'less', [v['dropped']])
        out['video frames presented'] = metric('1/s', 'more', [v['presented'] / clock * 1000])
    return out, []


# ---- MotionMark
TESTS = ('Multiply', 'Canvas Arcs', 'Leaves', 'Paths', 'Canvas Lines', 'Images', 'Design', 'Suits')


def motionmark(doc):
    """The saved `benchmarkRunnerClient.results`. The page's own debug JSON has no score and is refused here."""
    for key in ('version', 'options', 'score', 'scoreLowerBound', 'scoreUpperBound', 'results'):
        need(isinstance(doc, dict) and key in doc, f'MotionMark: no {key}; save the object that the README names')
    need(doc['version'] == '1.3.1', f'MotionMark {doc["version"]}, not 1.3.1')
    out, scores = {}, []
    need(doc['results'], 'MotionMark: no iteration')
    for i, iteration in enumerate(doc['results']):
        tests = iteration.get('testsResults', {}).get('MotionMark', {})
        need(set(tests) == set(TESTS), f'MotionMark: iteration {i + 1} has {len(set(tests) & set(TESTS))} of the 8 tests')
        each = [tests[t].get('score') for t in TESTS]
        need(all(isinstance(x, (int, float)) and math.isfinite(x) and x > 0 for x in each), 'MotionMark: a test without a score')
        mean = math.exp(sum(map(math.log, each)) / len(each))
        need(abs(mean / iteration['score'] - 1) < 1e-6, f'MotionMark: the tests give {mean:.2f}, the iteration says {iteration["score"]:.2f}')
        scores.append(mean)
    need(abs(sum(scores) / len(scores) / doc['score'] - 1) < 1e-6, 'MotionMark: the total is not the mean of its iterations')
    out['MotionMark 1.3.1'] = metric('score', 'more', scores, bounds=[doc['scoreLowerBound'], doc['scoreUpperBound']])
    for t in TESTS:
        out[f'MotionMark {t}'] = metric('score', 'more', [r['testsResults']['MotionMark'][t]['score'] for r in doc['results']])
    rate = doc['options'].get('frame-rate')
    return out, [f'MotionMark at {rate} frames/s']


# ---- tokens: the ML runner's own timer and verdict (tooling/conformance/direct-ml/runner.py)
def ml(folder):
    path = Path(folder) / 'results.jsonl'
    try:
        rows = [json.loads(l) for l in path.read_text().splitlines()]
    except (OSError, ValueError) as e:
        raise Bad(f'ML results: {type(e).__name__}') from None
    out = {}
    for case in ('mlx-lm.decode', 'llama.cpp.decode'):
        mine = {r['backend']: r for r in rows if r['id'] == case}
        if not mine:
            continue
        verdict, gpu = mine.get('pair', {}).get('status', 'missing'), mine.get('gpu', {})
        out[f'{case}, generated tokens'] = metric('1/s', 'more', [gpu['timing']['rate']]) if verdict in ('pass', 'below_target') else \
            metric('1/s', 'more', withheld=f'the runner\'s verdict is {verdict}')
    need(out, 'ML results: no decode case')
    return out, []


# ---- the driver's own counters (tooling/metal/c179/direct/tools/direct_stats.py)
def driver(path):
    spec = importlib.util.spec_from_file_location('direct_stats', HERE.parents[1] / 'metal/c179/direct/tools/direct_stats.py')
    stats = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(stats)
    try:
        dumps = stats.parse(Path(path).read_text(errors='replace').splitlines())
    except (OSError, ValueError) as e:
        raise Bad(f'driver counters: {e}') from None
    need(dumps, 'driver counters: no dump')
    out, notes = {}, ['driver stages are elapsed time that overlaps other work; they are never added to CPU or GPU time']
    for d in dumps:
        if not d['complete']:
            notes.append(f'{d["proc"]}[{d["pid"]}]: its dump is cut off and not used')
            continue
        for q in d['queues']:
            for key, value in q.items():
                if key.endswith('_us') and isinstance(value, list) and len(value) == 4 and q['records']:
                    out[f'driver {d["proc"]} queue {q["queue"]} {key[:-3]} elapsed'] = metric(
                        'us', None, summary=dict(p50=value[0], p95=value[1], p99=value[2], max=value[3]), count=q['records'], dropped=q['dropped'])
    return out, notes


# ---- a capture's row
def by_name(processes):
    """{'WindowServer[300]': number} -> {'WindowServer': number}. A pid is another one in every run; processes of one name are added."""
    out = {}
    for key, got in processes.items():
        out.setdefault(key.rsplit('[', 1)[0], []).append(got)
    for name, some in out.items():
        kinds = {next(k for k in ('value', 'at_most', 'at_least', 'withheld') if k in g) for g in some}
        if len(some) == 1:
            out[name] = some[0]
        elif kinds == {'value'}:
            out[name] = {k: sum(g[k] for g in some) for k in ('value', 'low', 'high')}
        elif kinds in ({'at_most'}, {'at_least'}):
            out[name] = {k: sum(g[k] for g in some) for k in kinds}
        else:
            out[name] = dict(withheld=f'{len(some)} processes of this name, not all measured')
    return out


def capture(row):
    scene, out = row['scene'], {}

    def put(name, unit, better, got):
        if 'value' in got:
            out[f'{scene} {name}'] = metric(unit, better, [got['value']], range=[got['low'], got['high']])
        else:
            bound = next((f'{k.replace("_", " ")} {got[k]:.2f}' for k in ('at_most', 'at_least') if k in got), None)
            reach = got.get('range')
            out[f'{scene} {name}'] = metric(unit, better, withheld=bound or got.get('withheld', 'not measured') +
                                            (f' ({reach["low"]:.2f} to {reach["high"]:.2f})' if reach else ''))
    part = lambda group, key: row[group] if 'withheld' in row[group] else row[group][key]
    d = row['display']
    missing = {'withheld': d.get('withheld')}
    point = lambda v: dict(value=v, low=v, high=v)
    put('latches', '1/s', 'more', point(d['fps']) if 'fps' in d else missing)
    for p in ('p50', 'p95', 'p99', 'max'):
        put(f'latch interval {p}', 'ms', 'less', point(d['gap_ms'][p]) if 'fps' in d else missing)
    put('repeated refreshes', 'refreshes', 'less', point(d['repeated']) if 'fps' in d else missing)
    put('pointer-only updates', 'updates', None, row['pointer'] if 'withheld' in row['pointer'] else point(row['pointer']['pointer_only']))
    put('GPU busy per latch', 'ms', 'less', part('gpu', 'all'))
    clock = part('gpu', 'clock')
    put('GPU cycles per latch', 'million', 'less', clock if 'withheld' in clock else clock['cycles'])
    for group, what in (('cpu', 'CPU'), ('service', 'GPU')):
        for name, got in by_name(row[group].get('processes', {})).items():
            put(f'{name} {what} per latch', 'ms', 'less', got)
    for key in ('pictures', 'read', 'replaced'):
        app = row['pictures'].get('app', row['pictures'])
        name = dict(pictures='made', read='read', replaced='replaced unseen')[key]
        put(f'app pictures {name}', '1/s', 'less' if key == 'replaced' else None, app if 'withheld' in app else point(app[key] / row['pictures']['seconds']))
    server = next((p for name, p in row['cpu'].get('processes', {}).items() if name.startswith('WindowServer')), None)
    if server:
        out[f'{scene} WindowServer memory'] = metric('MiB', 'less', [server['rss_mib'][1]])
    machine, notes = row['machine'], []
    for key, name in (('c0_mhz', 'CPU clock, cluster 0'), ('c1_mhz', 'CPU clock, cluster 1')):
        put(name, 'MHz', None, point(machine[key]) if key in machine else machine)
    if 'power' in machine:
        notes.append(f'{scene} power: ' + ', '.join(f'{k} {v} -> {machine["power"]["after"].get(k, "?")}' for k, v in machine['power']['before'].items()))
    return out, row['errors'] + row['clock']['notes'] + notes


def stats(samples, better=None):
    """Median and the bad side: the slowest samples, or the lowest rates."""
    s = sorted(samples, reverse=better == 'more')
    return dict(count=len(s), median=median(s), p95=rank(s, .95), worst=s[-1])
