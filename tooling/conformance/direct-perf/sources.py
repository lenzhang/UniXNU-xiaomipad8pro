# SPDX-License-Identifier: MIT
"""Read saved exports: frame-rows folders, collect.zsh captures, fb4 folders. No device, no clock, no subprocess.

Every loader returns a Capture on two clocks. "mono" is the clock of the flip ring and of the kernel ledgers (mach_absolute_time,
microseconds). "wall" is the tablet's time of day, which stamps the reads and the log. Capture.offset is the interval that holds
wall - mono. A source that is missing, cut or unreadable stays an error text. Nothing here turns it into a number."""
import base64
import json
import re
import struct
from collections import namedtuple
from datetime import datetime, timedelta, timezone
from pathlib import Path


class Bad(Exception):
    """An export that cannot be used. The text says why."""


def need(ok, why):
    if not ok:
        raise Bad(why)


Read = namedtuple('Read', 't0 t1 body error')                 # wall microseconds around one read of one source
Job = namedtuple('Job', 't pid name cb gpu_us chunks timed submissions submits cpu_us elapsed_us')      # t: wall, from the log line
Flip = namedtuple('Flip', 'us frame')
Present = namedtuple('Present', 'seq us kind shown frame')


class Capture:
    def __init__(self, name, kind, scene):
        self.name, self.kind, self.scene = name, kind, scene
        self.reads = {}                 # source name -> [Read], in time order
        self.offset = None              # (lo, hi)
        self.clock_notes = []
        self.flips, self.covered = [], None         # covered: the mono interval in which no flip is missing
        self.marks = None               # (start, end) mono: the motion
        self.jobs, self.jobs_covered = None, None   # covered: wall
        self.presents, self.presents_covered = [], None         # flip trace, merged by sequence number; covered: mono
        self.meta = {}
        self.errors = []

    def add(self, name, read):
        self.reads.setdefault(name, []).append(read)

    def text(self, name, index=0):
        reads = self.reads.get(name)
        need(reads, f'{name}: not in this capture')
        read = reads[index]
        need(read.error is None, f'{name}: {read.error}')
        need(read.body.strip(), f'{name}: empty')
        return read.body


# ---- one text format for frame-rows and collect.zsh: "@@ src NAME t=WALL ms=N rc=N bytes=N" and the body
_SRC = re.compile(r'^@@ src (\S+) t=(\d+\.\d+) ms=(\d+) rc=(\d+) bytes=(\d+)[^\n]*\n', re.M)
_END = re.compile(r'^@@ end t=(\d+\.\d+)[^\n]*\s*\Z', re.M)


def parse_reads(text, what):
    """[(name, Read)]. A cut anywhere shows: every body has its announced length and the last line is the end line."""
    need(text.startswith('@@ '), f'{what}: no header line')
    end = _END.search(text)
    need(end, f'{what}: cut off, no end line')
    out, at, last = [], 0, 0
    while True:
        head = _SRC.search(text, at)
        if not head:
            return out
        name, size = head[1], int(head[5])
        body = text[head.end():head.end() + size]
        rest = text[head.end() + size:]
        error = None
        if len(body) != size or not rest.startswith('\n@@ '):
            error = f'cut off or longer than the announced {size} bytes'
        elif int(head[4]):
            error = f'the read failed (rc {head[4]}: {body.strip()[:60]!r})'
        t0 = round(float(head[2]) * 1e6)
        need(t0 >= last, f'{what}: the wall clock stepped back at {name}')
        last = t0
        out.append((name, Read(t0, t0 + (int(head[3]) + 1) * 1000, body, error)))
        at = head.end() + (size if error is None or 'rc' in error else 0)


# ---- the sources
_RING, _ENTRY = struct.Struct('<IIIIIIQQQII'), struct.Struct('<QIIHHIII')     # package/PianoDpu/DpuFlipRing.h


def parse_ring(text):
    try:
        data = base64.b64decode(''.join(text.split()), validate=True)
    except ValueError as e:
        raise Bad(f'flip ring: not base64 ({e})') from None
    need(len(data) >= _RING.size, 'flip ring: shorter than its header')
    magic, version, head, entry, capacity, count, first, total, now, _, hz = _RING.unpack_from(data)
    need((magic, version, head, entry) == (0x31524650, 1, _RING.size, _ENTRY.size), 'flip ring: not version 1')
    need(count <= capacity and len(data) >= head + count * entry, f'flip ring: {count} records do not fit in {len(data)} bytes')
    need(first + count == total, 'flip ring: records and total disagree')
    records = [_ENTRY.unpack_from(data, head + i * entry) for i in range(count)]
    flips = [Flip(r[0], r[2]) for r in records]             # the time and the frame counter after the latch
    need(all(a.us <= b.us for a, b in zip(flips, flips[1:])) and (not flips or flips[-1].us <= now), 'flip ring: time goes backwards')
    return dict(first=first, total=total, now=now, hz=hz, flips=flips)


def merge_rings(rings):
    """The flips after the first read's total, without a hole, and the mono interval they cover."""
    need(len(rings) >= 2, 'flip ring: two reads are needed')
    out, total = [], rings[0]['total']
    for a, b in zip(rings, rings[1:]):
        need(b['total'] >= a['total'] and b['now'] > a['now'], 'flip ring: went backwards, the tablet restarted')
        need(b['first'] <= total, f'flip ring: {b["first"] - total} flips were overwritten between two reads')
        out += b['flips'][total - b['first']:]
        total = b['total']
    need(all(a.us <= b.us for a, b in zip(out, out[1:])), 'flip ring: time goes backwards')
    return out, (rings[0]['now'], rings[-1]['now'])


_PRESENT = re.compile(r'^#(\d+) t=(\d+)\.(\d{6}) complete=\S+ swap=\d+ (\w+) .*? frame=(\d+) .*? res=(\S+) cur=(\S+) .*? flags=(\S+) ', re.M)


def parse_trace(text):
    """machdep.native_gop_flip_trace (package/NativeGopDisplay/GopFlipTrace.h) -> ([Present], total written)."""
    head = re.match(r'\s*flip trace: (\d+) presents \(first #(\d+), (\d+) written\)', text)
    need(head, 'flip trace: no first line')
    count, first, total = map(int, head.groups())
    got = [Present(int(m[1]), int(m[2]) * 1000 + int(m[3]) // 1000, m[4], 'L' in m[8], int(m[5])) for m in _PRESENT.finditer(text)]
    need([p.seq for p in got] == list(range(first, first + count)), 'flip trace: lines are missing')
    return got, total


def merge_traces(reads):
    """Presents by sequence number. A hole between two reads is an error: then no kind can be counted."""
    seen = {}
    for presents, _ in reads:
        seen.update((p.seq, p) for p in presents)
    need(seen, 'flip trace: no present')
    keys = sorted(seen)
    need(keys[-1] - keys[0] + 1 == len(keys), f'flip trace: {keys[-1] - keys[0] + 1 - len(keys)} presents were overwritten between two reads')
    return [seen[k] for k in keys]


def seconds(clock):
    need(re.fullmatch(r'(\d+:){1,2}\d{1,2}(\.\d+)?', clock), f'ps: {clock!r} is not a CPU time')
    return sum(float(x) * 60 ** i for i, x in enumerate(reversed(clock.split(':'))))


def parse_ps(text):
    """`ps -axo pid=,ppid=,time=,rss=,comm=` -> {pid: (name, CPU seconds, resident KiB)}."""
    out = {}
    for line in filter(str.strip, text.splitlines()):
        m = re.match(r'\s*(\d+)\s+\d+\s+([\d:.]+)\s+(\d+)\s+(\S.*?)\s*$', line)
        need(m, f'ps: unreadable line {line.strip()[:60]!r}')
        need(int(m[1]) not in out, 'ps: a pid twice')
        out[int(m[1])] = (m[4].split('/')[-1], seconds(m[2]), int(m[3]))
    need(out, 'ps: no process')
    return out


def parse_busy(text):
    m = re.match(r'\s*busy_us (\d+)\b.*?\bsubmits (\d+)\b', text)
    need(m, 'piano_gpu_busy: no busy_us or submits')
    return int(m[1]), int(m[2])


def parse_state(text):
    """machdep.piano_gpu_state -> (mono time of the record, MHz)."""
    m = re.match(r'\s*at_us=(\d+) .*?\bmhz=(\d+)\b', text)
    need(m, 'piano_gpu_state: no at_us or mhz')
    return int(m[1]), int(m[2])


_LEDGER_HEAD = ('now_us', 'fence', 'accounted', 'mixed_us', 'lost', 'skipped', 'late', 'rows_full', 'surfaces_full')
LEDGER_ROW = ('pictures', 'read', 'replaced', 'freed', 'reread', 'writes', 'unlisted', 'jobs', 'untimed', 'gpu_us')


def parse_ledger(text):
    """machdep.piano_gpu_frames (NativeAdrenoFrameLedger.h) -> {'head': {}, 'rows': {(serial, role): {}}}."""
    lines = text.strip().splitlines()
    need(lines and lines[0].startswith('piano_gpu_frames 1 '), 'piano_gpu_frames: not version 1')
    end = re.match(r'end rows=(\d+) surfaces=(\d+)\b', lines[-1])
    need(end, 'piano_gpu_frames: cut off, no end line')

    def numbers(line, keys):
        got = dict(re.findall(r'\b(\w+)=(\d+)(?=\s|$)', line.split(' name=')[0]))
        need(all(k in got for k in keys), f'piano_gpu_frames: unreadable line {line[:60]!r}')
        return {k: int(got[k]) for k in keys}
    out, surfaces = dict(head=numbers(lines[0], _LEDGER_HEAD), rows={}), 0
    for line in lines[1:-1]:
        m = re.match(r'p row=(\d+) pid=(-?\d+) role=(\w+) .*? name=(.*)$', line)
        need(m or line.startswith('s line='), f'piano_gpu_frames: unreadable line {line[:60]!r}')
        if not m:
            surfaces += 1
            continue
        key = (int(m[1]), m[3])
        need(key not in out['rows'], 'piano_gpu_frames: a row twice')
        out['rows'][key] = dict(numbers(line, LEDGER_ROW), pid=int(m[2]), role=m[3], name=m[4])
    need((len(out['rows']), surfaces) == (int(end[1]), int(end[2])), 'piano_gpu_frames: lines are missing')
    return out


def parse_cpufreq(text):
    """machdep.piano_cpufreq_state -> {'c0': {MHz: ms}, 'c1': {MHz: ms}, 'power': {key: text}}."""
    out = {}
    for c in ('c0', 'c1'):
        m = re.search(rf'\| {c} now_mhz=.*?\bres_ms=((?:\d+:\d+,)*\d+:\d+)(?=\s|$)', text, re.S)
        need(m, f'piano_cpufreq_state: no time per level of {c}')
        out[c] = {int(a): int(b) for a, b in (p.split(':') for p in m[1].split(','))}
    out['power'] = {k: v for k, v in re.findall(r'\b(power_state|charger_mw|soc_pct|battery_ma|env_skin_mC|batt_mC)=(\S+)', text)}
    return out


# ---- the Direct driver's line per render command buffer
_LOG = re.compile(r'^(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+)([+-]\d{4})?\s.*?\b(\S+)\[(\d+):[0-9a-f]+\] '
                  r'\[com\.unixnu\.piano\.direct:submit\] native-metal direct: render_cb=(\d+) (.*)$')


def parse_jobs(text, zone):
    """[Job]. A command buffer that appears twice (two log exports joined) is refused: its GPU time would count twice."""
    jobs, seen = [], set()
    for line in text.splitlines():
        m = _LOG.match(line)
        if not m:
            continue
        got = {k: int(v) for k, v in re.findall(r'\b(\w+)=(\d+)(?=\s|$)', m[6])}
        keys = ('gpu_us', 'chunks', 'gpu_timed_chunks', 'gpu_submissions', 'kernel_submits', 'worker_cpu_us', 'worker_wall_us')
        need(all(k in got for k in keys), f'driver log: an unreadable render_cb line of {m[3]}')
        key = (int(m[4]), int(m[5]))
        need(key not in seen, f'driver log: render_cb={key[1]} of pid {key[0]} twice')
        seen.add(key)
        jobs.append(Job(log_time(m[1], m[2] or zone), key[0], m[3], key[1], *(got[k] for k in keys)))
    return jobs


def log_time(stamp, zone):
    m = re.fullmatch(r'([+-])(\d\d):?(\d\d)', zone or '')
    need(m, 'driver log: no time zone')
    tz = timezone((1 if m[1] == '+' else -1) * timedelta(hours=int(m[2]), minutes=int(m[3])))
    return round(datetime.strptime(stamp, '%Y-%m-%d %H:%M:%S.%f').replace(tzinfo=tz).timestamp() * 1e6)


# ---- clocks
def clip_offset(capture, declared=None):
    """wall - mono from the exports' own evidence. A record's mono stamp lies inside its read when the kernel stamps it at the read
    (flip ring, ledger), and before the read's end when it is older (GPU state). `declared` is another tool's (lo, hi)."""
    lo, hi = declared or (-float('inf'), float('inf'))
    first = (lo, hi)
    for name, stamp in (('ring', lambda b: parse_ring(b)['now']), ('machdep.piano_gpu_frames', lambda b: parse_ledger(b)['head']['now_us'])):
        for r in capture.reads.get(name, ()):
            if r.error is None and r.body.strip():
                now = stamp(r.body)
                lo, hi = max(lo, r.t0 - now), min(hi, r.t1 - now)
    late = [r.t1 - parse_state(r.body)[0] for r in capture.reads.get('machdep.piano_gpu_state', ()) if r.error is None and r.body.strip()]
    if late:
        if declared and min(late) < sum(first) / 2:
            capture.clock_notes.append(f'the declared clock offset puts GPU state records {round((sum(first) / 2 - min(late)) / 1000)} ms '
                                       'into the future; the offset is clipped to what they allow')
        hi = min(hi, min(late))
    if lo > hi:
        raise Bad(f'clock mismatch: no wall-to-ring offset fits every read (short by {(lo - hi) / 1000:.1f} ms)')
    need(lo > -float('inf') and hi < float('inf'), 'clock: nothing ties the wall clock to the ring')
    capture.offset = (int(lo), int(hi))


# ---- loaders
def _json(path):
    try:
        data = json.loads(path.read_text(encoding='utf-8'))
    except (OSError, ValueError) as e:
        raise Bad(f'{path.name}: {type(e).__name__}') from None
    need(isinstance(data, dict), f'{path.name}: not an object')
    return data


def _finish(capture, step):
    """Run one step of a loader; a failure is the capture's, not the program's."""
    try:
        step()
    except Bad as e:
        capture.errors.append(str(e))


def _kernel_parts(c):
    def ring():
        need('ring' in c.reads, 'flip ring: not in this capture')
        c.flips, c.covered = merge_rings([parse_ring(c.text('ring', i)) for i in range(len(c.reads['ring']))])

    def trace():
        name = 'machdep.native_gop_flip_trace'
        reads = [i for i, r in enumerate(c.reads.get(name, ())) if r.error is None]
        if reads:
            c.presents = merge_traces([parse_trace(c.text(name, i)) for i in reads])
            need(c.offset, 'flip trace: no clock offset')
            c.presents_covered = (c.presents[0].us, c.reads[name][reads[-1]].t0 - c.offset[1])
    for step in (ring, lambda: clip_offset(c), trace):
        _finish(c, step)


def _marks(c, start, end):
    """Wall marks of a motion -> mono, through the middle of the offset."""
    need(c.offset, 'marks: no clock offset')
    middle = sum(c.offset) // 2
    c.marks = (start - middle, end - middle)
    need(c.marks[0] < c.marks[1], 'marks: the motion ends before it starts')


def load_text(path):
    """A collect.zsh capture: one file, any number of reads per source."""
    text = path.read_text(encoding='ascii', errors='replace')
    head = re.match(r'@@ direct-perf 1 scene=(\S+) t=\S+', text)
    c = Capture(path.name, 'collect', head[1] if head else '?')
    try:
        need(head, f'{path.name}: not a direct-perf capture')
        for name, read in parse_reads(text, path.name):
            c.add(name, read)
    except Bad as e:
        c.errors.append(str(e))
        return c
    _kernel_parts(c)
    return c


def load_rows(folder):
    """A frame-rows folder: run.json, before.txt, after.txt."""
    c = Capture(folder.name, 'frame-rows', '?')
    try:
        c.meta = _json(folder / 'run.json')
        c.scene = c.meta.get('scene', '?')
        for phase in ('before', 'after'):
            file = folder / f'{phase}.txt'
            need(file.is_file(), f'{file.name}: missing')
            for name, read in parse_reads(file.read_text(encoding='ascii', errors='replace'), file.name):
                c.add(name, read)
    except Bad as e:
        c.errors.append(str(e))
        return c
    _kernel_parts(c)
    if isinstance(c.meta.get('start_us'), int) and isinstance(c.meta.get('end_us'), int):
        c.marks = (c.meta['start_us'], c.meta['end_us'])        # already on the ring's clock
    if c.meta.get('void'):
        c.errors.append(f'the scene driver voided the run: {c.meta["void"]}')
    return c


def load_fb4(folder):
    """An fb4 scene folder: control.json (flips of the motion only), poll.txt, direct.log."""
    c = Capture(folder.parent.name + '/' + folder.name, 'fb4', folder.name)
    try:
        j = c.meta = _json(folder / 'control.json')
        need(j.get('ring_complete') is True, 'flip ring: incomplete')
        c.flips = [Flip(int(a), int(b)) for a, b in j['flips']]
        need(len(c.flips) == j['latches'], f'flip ring: {len(c.flips)} flips stored, {j["latches"]} counted')
        c.marks = c.covered = (int(j['start_us']), int(j['end_us']))
        need(all(c.marks[0] <= f.us < c.marks[1] for f in c.flips), 'flip ring: a flip outside the motion')
        for side in ('counters_before', 'counters_after'):
            for name, body in j[side].items():
                if isinstance(body, str):
                    t = round(j[side]['epoch'] * 1e6)
                    c.add(name + '.bracket', Read(t, t, body, None))
        declared = round(j['pad_epoch_start'] * 1e6) - c.marks[0]
        error = round(j['clock_error_us'])
    except (Bad, KeyError, TypeError, ValueError) as e:
        c.errors.append(str(e) if isinstance(e, Bad) else f'control.json: {type(e).__name__} {e}')
        return c
    if (folder / 'poll.txt').is_file():
        for kind, stamp, body in re.findall(r'^([GB]) (\d+\.\d+) (.*)$', (folder / 'poll.txt').read_text(errors='replace'), re.M):
            t = round(float(stamp) * 1e6)
            c.add('machdep.piano_gpu_state' if kind == 'G' else 'machdep.piano_gpu_busy', Read(t, t, body, None))
    c.meta['declared_offset'] = declared
    _finish(c, lambda: clip_offset(c, (declared - error, declared + error)))
    log, zone = folder / 'direct.log', folder.parent / 'pad-tz.txt'
    if log.is_file() and zone.is_file():
        def jobs():
            tz = zone.read_text().strip()
            c.jobs = parse_jobs(log.read_text(errors='replace'), tz)
            window = folder / 'direct.window'
            need(window.is_file(), 'driver log: no window of its export')
            c.jobs_covered = tuple(log_time(t + '.0', tz) for t in window.read_text().strip().split('|'))
        _finish(c, jobs)
    return c


def load(path):
    p = Path(path)
    if p.is_file():
        return load_text(p)
    if (p / 'run.json').is_file():
        return load_rows(p)
    if (p / 'control.json').is_file():
        return load_fb4(p)
    found = sorted(p.glob('*/control.json')) if p.is_dir() else []
    if len(found) == 1:
        return load_fb4(found[0].parent)
    c = Capture(p.name, '?', '?')
    c.errors.append(f'no capture in {p.name}: neither a direct-perf text, run.json nor one control.json')
    return c
