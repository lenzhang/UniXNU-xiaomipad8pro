#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Where the time of a picture goes: the GPU's by render pass, and the processor's by what the Metal driver does.

    passes.py FOLDER [ROWS (20)]      the folder of passes-any.sh (any scene) or photos-passes.sh (Photos scrolls, GPU only)

The CPU meter and the GPU meter never run at once, and the scene without either is measured before and after: what the meters cost is printed.

The lines are DirectMetal's (direct-a830/render/DirectPerfProfile.hpp). A pass takes the time between its two stamps, loads, stores and tiles
included; "draws" is the part inside its draw calls. Both processes carry the chip's one clock, so their work is laid on one line: what the
ring did, when it stood still, how often it changed hands. A picture is a frame line of WindowServer, or one the panel got where the two differ.
"""
import re
import sys
from collections import Counter, defaultdict
from pathlib import Path

import judge

CLOCK, WRAP, BEAT = 19.2, 1 << 48, 32      # ticks a microsecond; the counter's period; bytes a beat (fd_pps_a7xx.cc)
LARGE = 1_000_000                          # pixels: a fifth of the panel and more
TOP_MHZ = 1100                             # the GPU's highest clock
BLUR = re.compile(r'blur|glass|gauss|kawase|downsample|upsample|filter', re.I)


def read(text, process):
    """(passes and other work in file order, the last piece of work before each frame line, the end line)."""
    work, frames, names, spills, end = [], [], [], {}, ''
    for line in text.splitlines():
        words = line.split()
        if not words:
            continue
        k = dict(w.split('=', 1) for w in words if '=' in w)
        if words[0] == 'gpuprof':
            names = [c.split(':')[0] for c in k.get('counters', '').split(',')]
        elif words[0] == 'p' and {'begin', 'cu', 's', 'm'} <= k.keys():
            sites = []
            for site in ('b', 'r'):
                if ',' in k.get(site, ''):
                    values = [float(v) for v in k[site].split(',')]
                    sites.append((values[0], Counter(dict(zip(names, values[1:])))))
            sums = sum((s[1] for s in sites), Counter())
            width, height = map(int, k['s'].split('x'))
            work.append({
                'process': process, 'kind': 'pass', 'begin': int(k['begin']), 'us': float(k['cu']),
                'draw_us': sum(s[0] for s in sites), 'mode': k['m'], 'why': k['why'], 'size': k['s'], 'pixels': width * height,
                'samples': int(k['ms']), 'draws': int(k['d']), 'tiles': int(k['ti']), 'fbf': int(k['fbf']), 'syncs': int(k['syncs']), 'lrz': k['lrz'] == '1',
                'shaded': sums['rb_3d_pixels'], 'cycles': sums['cp_always'],
                'read': (sums['uche_vbif_rd_ch0'] + sums['uche_vbif_rd_ch1']) * BEAT,
                'written': (sums['uche_vbif_wr_ch0'] + sums['uche_vbif_wr_ch1']) * BEAT,
                'targets': k['targets'].replace('MTLPixelFormat', ''), 'textures': k['textures'].replace('MTLPixelFormat', ''), 'fs': k['f'],
                'private': any(spills.get(v) for v in k.get('v', '').split(','))})
        elif words[0] == 'fsv' and 'private_bytes' in k:
            spills[words[1]] = int(k['private_bytes'])      # written before the first pass that uses it
        elif words[0] == 'other' and {'begin', 'kind', 'chunk_us'} <= k.keys():
            kind = 'pass without counters' if k['kind'] == 'pass' else k['kind']
            work.append({'process': process, 'kind': kind, 'begin': int(k['begin']), 'us': float(k['chunk_us'])})
        elif words[0] == 'frame' and work and (not frames or frames[-1] is not work[-1]):
            frames.append(work[-1])     # two frame lines without work between them are one picture
        elif words[0] == 'end':
            end = line
    return work, frames, end


def place(work):
    """Starts and ends in microseconds on one line, from the earliest."""
    if not work:
        return
    origin = work[0]['begin']
    for w in work:
        # The counter may wrap between two of them: the nearer way round.
        w['at'] = ((w['begin'] - origin + WRAP // 2) % WRAP - WRAP // 2) / CLOCK
        w['end'] = w['at'] + w['us']


def common(captures):
    """What both processes were watched for: the later start to the earlier end."""
    start = max(min(w['at'] for w in work) for work in captures)
    end = min(max(w['end'] for w in work) for work in captures)
    return start, end


def ring(work, start, end):
    """The ring between start and end: busy, idle and doubly counted microseconds, the short gaps, and the changes of hands."""
    busy = doubled = short = 0.0
    gaps = hands = 0
    last, owner = start, None
    for w in sorted(work, key=lambda w: w['at']):
        if w['at'] > last:
            if owner and w['at'] - last < 300:      # between jobs of one burst, not the wait for the next picture
                short += w['at'] - last
                gaps += 1
        else:
            doubled += min(last, w['end']) - w['at']
        busy += max(0.0, w['end'] - max(last, w['at']))
        last = max(last, w['end'])
        hands += owner not in (None, w['process'])
        owner = w['process']
    return {'busy': busy, 'idle': max(0.0, end - start - busy), 'doubled': max(0.0, doubled), 'short': short, 'gaps': gaps, 'hands': hands}


def loads(w):
    return ':load:' in w['targets']


def large(texture_or_target, layout):
    return any(part.endswith(':' + layout) for part in texture_or_target.split('/'))


def big_textures(w, layouts):
    """Whether one of the largest four textures is large and has one of these layouts."""
    for part in w['textures'].split('/')[1:]:
        size, _, layout = part.split(':')
        width, height = map(int, size.split('x'))
        if width * height >= LARGE and layout in layouts:
            return True
    return False


def scratch(w):
    """A target that is neither loaded nor stored: direct mode gives it memory, tile mode would not."""
    return ':dontcare:dontcare:' in w['targets']


# What each likely cause looks like in a pass. A pass can be in several: the lines do not add up.
CAUSES = (
    ('reads its own target in direct mode', lambda w: w['mode'] == 'sysmem' and w['fbf']),
    ('reads its own target in tile mode', lambda w: w['mode'] == 'gmem' and w['fbf']),
    ('tile mode, loads the picture, shades less than half of it', lambda w: w['mode'] == 'gmem' and loads(w) and w['shaded'] < 0.5 * w['pixels']),
    ('direct mode with a target that is thrown away: kept out of the choice of mode', lambda w: w['mode'] == 'sysmem' and scratch(w)),
    ('tile mode, shades each pixel less than 1.2 times: direct may be cheaper', lambda w: w['mode'] == 'gmem' and w['samples'] == 1 and w['shaded'] < 1.2 * w['pixels']),
    ('direct mode, large, shades each pixel 2 times and more: tiles may be cheaper', lambda w: w['mode'] == 'sysmem' and w['pixels'] >= LARGE and w['shaded'] >= 2 * w['pixels']),
    ('a blur by its name, large target', lambda w: BLUR.search(w['fs']) and w['pixels'] >= LARGE),
    ('a blur by its name, any size', lambda w: BLUR.search(w['fs'])),
    ('large target without UBWC', lambda w: w['pixels'] >= LARGE and (large(w['targets'], 'linear') or large(w['targets'], 'tiled'))),
    ('reads a large picture without UBWC', lambda w: big_textures(w, ('linear', 'tiled'))),
    ('a large target of 8 bytes a pixel and more', lambda w: w['pixels'] >= LARGE and re.search(r'RGBA16|RGBA32|RG32', w['targets'])),
    ('depth without LRZ', lambda w: re.search(r'(^|/)d:', w['targets']) and not w['lrz']),
    ('a fragment shader that keeps values in memory (spills)', lambda w: w['private']),
    ('no draw at all', lambda w: not w['draws']),
)


# Every pass is in one of these, the first that fits.
KINDS = (
    ('blurs, by their shaders\' names', lambda w: BLUR.search(w['fs'])),
    ('passes without a draw', lambda w: not w['draws']),
    ('large composites that read their own target', lambda w: w['pixels'] >= LARGE and w['fbf']),
    ('large composites', lambda w: w['pixels'] >= LARGE),
    ('small passes that read their own target', lambda w: w['fbf']),
    ('small passes', lambda w: True),
)

# The driver's kinds of CPU work (DirectMetal's direct-a830/CpuProfile.hpp). "client" is the caller's own handlers: not the driver's.
WORK = {
    'call_state': 'setters of the encoder', 'call_draw': 'draw calls recorded', 'encoder': 'passes begun and ended',
    'command_buffer': 'command buffers begun and committed', 'objects': 'textures and buffers made', 'pipelines': 'pipelines made',
    'queue': 'work items: order, events, fences', 'replay': 'recorded calls replayed', 'encode': 'passes encoded', 'bindings': 'bindings of draws',
    'state': 'state of draws', 'lookup': 'pipeline and shader lookups', 'submit': 'jobs put together', 'retire': 'finished jobs given back',
    'upload': 'bytes copied for the GPU', 'kernel_submit': 'kernel: submit', 'kernel_wait': 'kernel: waits for the GPU',
    'kernel_memory': 'kernel: memory', 'kernel_other': 'kernel: other calls', 'wait': 'waits for another thread',
}


def cpu_lines(text):
    """(the seconds of a capture with set=cpu, the first left out, its end line). The first holds the meter's own start."""
    seconds, end = [], ''
    for line in text.splitlines():
        words = line.split()
        if words[:1] == ['c'] and len(words) > 2:
            k = dict(w.split('=', 1) for w in words[2:] if '=' in w)
            if 'meter_us' not in k:
                continue      # cut
            second = {name: float(value) for name, value in k.items() if '.' not in name}
            second['work'] = {name: [float(v) for v in value.split('/')] for name, value in k.items() if '.' in name}
            seconds.append(second)
        elif words[:1] == ['end']:
            end = line
    return seconds[1:] if len(seconds) > 1 else seconds, end


def cpu_split(seconds):
    """Microseconds of CPU: the process, the driver by kind of work as {kind: [caller's threads, driver's queues, how often]}, the meter."""
    process = sum(s['proc_us'] for s in seconds)
    sums = defaultdict(lambda: [0.0, 0.0, 0.0])
    sleeps = set()
    for s in seconds:
        for name, value in s['work'].items():
            sums[name] = [a + b for a, b in zip(sums[name], value + [0.0] * (3 - len(value)))]
            if len(value) == 3:
                sleeps.add(name)      # where the thread can sleep, the third number is its CPU time
    # A queue can lose its core in the middle of a kind: the kinds' time is laid on the CPU time the kernel counted for the work items.
    asleep = sum(v[2] for name, v in sums.items() if name.startswith('queued.') and name in sleeps)
    awake = sum(v[1] for name, v in sums.items() if name.startswith('queued.') and name not in sleeps)
    scale = max(0.0, sum(s['work_us'] for s in seconds) - asleep) / awake if awake else 0.0
    kinds = defaultdict(lambda: [0.0, 0.0, 0.0])
    for name, (count, wall, cpu) in sums.items():
        where, _, kind = name.partition('.')
        if kind == 'client':
            continue
        queued = where == 'queued'
        kinds[kind][queued] += cpu if name in sleeps else wall * scale if queued else wall
        kinds[kind][2] += count
    return process, dict(kinds), sum(s['meter_us'] for s in seconds)


def stretch(folder, name):
    """What the kernel counted in one stretch of passes-any.sh; None when it is not there."""
    files = [folder / f'{name}.{when}.txt' for when in ('before', 'after')]
    if not all(f.exists() for f in files):
        return None
    before, after = (f.read_text(errors='replace') for f in files)
    start, end = (float(re.search(r'^at=([0-9.]+)', text)[1]) for text in (before, after))
    pictures = sum(judge.counter(after, c) - judge.counter(before, c) for c in ('hits', 'fallbacks'))

    def cpu(text):
        out = {}
        for pid, clock, path in re.findall(r'^cpu (\d+) +([0-9:.]+) (.*)$', text, re.M):
            seconds = 0.0
            for part in clock.split(':'):
                seconds = seconds * 60 + float(part)
            out[int(pid)] = (path.rsplit('/', 1)[-1], seconds * 1e6)
        return out

    old, new = cpu(before), cpu(after)
    old_gpu, new_gpu = judge.gpu(before), judge.gpu(after)
    return {
        'start': start, 'end': end, 'seconds': end - start, 'pictures': pictures,
        'cpu_us': {safe(name): us - old[pid][1] for pid, (name, us) in new.items() if pid in old},
        'gpu_us': Counter({safe(name): us - old_gpu.get((pid, name), 0) for (pid, name), us in new_gpu.items()}),
        'busy_us': judge.counter(after, 'busy_us') - judge.counter(before, 'busy_us'),
    }


def safe(name):
    """A program's name as the driver writes it into a file's name."""
    return ''.join(chr(b) if chr(b).isascii() and (chr(b).isalnum() or chr(b) in '-_.') else '_' for b in name.encode())


def shown(marks, seconds, panel):
    """Pictures in these seconds: the frame lines, unless the panel's count says that they are something else (two jobs a picture)."""
    if panel and panel['pictures'] > 0 and seconds:
        rate = panel['pictures'] / panel['seconds']
        if not 0.9 < marks / seconds / rate < 1.1:
            return rate * seconds
    return float(marks)


def clock(folder, one):
    """The voted GPU clock and the DDR vote in one stretch, as the kernel wrote them once a second."""
    path = folder / 'clock.txt'
    if not path.exists() or not one:
        return ''
    mhz, cap, ddr, seen = [], [], [], set()
    for line in path.read_text(errors='replace').splitlines():
        k = dict(w.split('=', 1) for w in reversed(line.split()) if '=' in w)
        if not re.fullmatch(r'\d+', k.get('at', '')) or not one['start'] - 1 <= int(k['at']) <= one['end']:
            continue
        if k.get('mhz', '').isdigit() and k.get('at_us') not in seen:
            seen.add(k.get('at_us'))
            mhz.append(int(k['mhz']))
            cap.append(int(k.get('cap_mhz', 0)))
        if k.get('ddr_kbps', '').isdigit():
            ddr.append(int(k['ddr_kbps']) / 1e6)
    parts = []
    if mhz:
        parts.append(f'GPU clock voted {sum(mhz) / len(mhz):.0f} MHz ({min(mhz)} to {max(mhz)}, allowed {min(cap)})')
    if ddr:
        parts.append(f'DDR vote {sum(ddr) / len(ddr):.2f} GB/s ({min(ddr):.2f} to {max(ddr):.2f})')
    return ', '.join(parts)


def overview(folder):
    """The kernel's own counts of the four stretches, and what the meters cost."""
    out = []
    stretches = {name: stretch(folder, name) for name in ('plain1', 'cpu', 'plain2', 'gpu')}
    for name, label in (('plain1', 'as it is'), ('cpu', 'with the CPU meter'), ('plain2', 'as it is, again'), ('gpu', 'with the GPU meter')):
        one = stretches[name]
        if not one:
            continue
        n = one['pictures']
        if n <= 0:
            out.append(f'{label}: no picture reached the panel')
            continue
        out.append(f'{label}: {n / one["seconds"]:.1f} pictures a second; a picture: '
                   + '; '.join(f'{who} CPU {us / 1000 / n:.2f} ms, GPU {one["gpu_us"][who[:19]] / 1000 / n:.2f} ms' for who, us in one['cpu_us'].items()))
        others = [f'{who} {us / 1000 / n:.2f}' for who, us in one['gpu_us'].most_common(4) if us > 0 and who not in {w[:19] for w in one['cpu_us']}]
        if others:
            out.append(f'  GPU ms of others: {", ".join(others)}')
        out.append(f'  {clock(folder, one) or "clock not noted"}')
    plains = [one for one in (stretches['plain1'], stretches['plain2']) if one and one['pictures'] > 0]
    if len(plains) == 2:
        each = lambda one, what: one[what].get('WindowServer', 0) / one['pictures']
        for what, name, label in (('cpu_us', 'cpu', 'the CPU meter on WindowServer\'s CPU time'), ('gpu_us', 'gpu', 'the GPU meter on its GPU time')):
            a, b = (each(one, what) for one in plains)
            one = stretches[name]
            if not one or one['pictures'] <= 0 or a + b <= 0:
                continue
            base = (a + b) / 2
            out.append(f'cost of measuring, {label}: {100 * (each(one, what) / base - 1):+.1f} % a picture '
                       f'(the scene alone moved {100 * abs(a - b) / base:.1f} % between its two stretches)')
    return out, stretches


def cpu_report(folder, process, text, panel):
    """(lines, [(ms a picture, what)]) of one process."""
    seconds, end = cpu_lines(text)
    if not seconds:
        return [f'{process}, CPU: no whole second in its capture; {end or "no end line"}'], []
    total, kinds, meter = cpu_split(seconds)
    marks = sum(s['swaps'] or s['presents'] for s in seconds)
    length = sum(s['dt_ms'] for s in seconds) / 1000
    pictures = shown(marks, length, panel)
    if not pictures:
        return [f'{process}, CPU: no picture in its capture'], []
    ms = lambda us: us / 1000 / pictures
    ours = sum(v[0] + v[1] for v in kinds.values())
    out = [f'{process}, CPU: {ms(total):.2f} ms a picture ({pictures / length:.1f} pictures a second): in the Metal driver and its kernel calls {ms(ours):.2f} '
           f'({100 * ours / total if total else 0:.0f} %), outside of it {ms(total - ours):.2f}; the meter itself about {ms(meter):.2f}, in both',
           '   total  caller  queues  times a picture']
    ranked = sorted(kinds.items(), key=lambda e: -sum(e[1][:2]))
    for kind, (called, queued, count) in ranked:
        if called + queued >= 0.0005 * total or count >= pictures:
            out.append(f'{ms(called + queued):8.3f}{ms(called):8.3f}{ms(queued):8.3f} {count / pictures:8.1f}  {WORK.get(kind, kind)}')
    cycles, instructions = (sum(s[name] for s in seconds) for name in ('cycles', 'instr'))
    if cycles and total:
        out.append(f'   {instructions / pictures / 1e6:.2f} M instructions a picture, {cycles / total:.0f} MHz on average, '
                   f'{sum(s["wakeups"] for s in seconds) / pictures:.1f} wakeups')
    causes = [(ms(called + queued), f'{process}, CPU in the driver: {WORK.get(kind, kind)}') for kind, (called, queued, _) in ranked[:3]]
    return out, causes


def report(folder, rows=20):
    out, stretches = overview(folder)
    causes = []
    for what in ('cpu', 'gpu'):
        names = sorted((f.name.split('.', 1)[1][:-4] for f in folder.glob(f'{what}.*.txt') if f.name not in (f'{what}.before.txt', f'{what}.after.txt')),
                       key=lambda n: (n != 'WindowServer', n))
        if what == 'cpu':
            for name in names:
                lines, found = cpu_report(folder, name, (folder / f'cpu.{name}.txt').read_text(errors='replace'), stretches['cpu'])
                out += [''] + lines
                causes += found
        elif names:
            lines, found = gpu_report(folder, {n: folder / f'gpu.{n}.txt' for n in names}, stretches['gpu'], rows)
            out += [''] + lines
            causes += found
    old = {n: folder / f'passes.{n}.txt' for n in ('WindowServer', 'Photos')}
    if all(f.exists() for f in old.values()):
        lines, _ = gpu_report(folder, old, None, rows)
        return out + lines
    if not causes:
        sys.exit('\n'.join(out + [f'no capture in {folder}']))
    for side in ('GPU', 'CPU'):
        found = sorted((c for c in causes if f', {side}' in c[1]), key=lambda c: -c[0])[:3]
        if found:
            out += ['', f'largest on the {side}, ms a picture:'] + [f'{ms:7.2f}  {label}' for ms, label in found]
    return out


def gpu_report(folder, files, panel, rows):
    """(lines, [(ms a picture, what)]): the passes of these processes, WindowServer first."""
    out, captures, frames, processes = [], [], [], []
    for process, file in files.items():
        work, marks, end = read(file.read_text(errors='replace'), process)
        if not work:
            if process == 'WindowServer':
                sys.exit(f'{process}: no pass in its capture')
            out.append(f'{process}: no pass in its capture; left out')
            continue
        processes.append(process)
        out.append(f'{process}: {len(work)} pieces of work; {end or "NO END LINE: the capture was cut"}')
        captures.append(work)
        if process == 'WindowServer':
            frames = marks
    everything = [w for work in captures for w in work]
    place(everything)
    start, end = common(captures)
    if end <= start:
        sys.exit('the two captures have no moment in common')
    inside = [w for w in everything if w['at'] >= start and w['end'] <= end]
    marks = sum(w['at'] >= start and w['end'] <= end for w in frames)
    pictures = shown(marks, (end - start) / 1e6, panel)
    if not pictures:
        sys.exit('no frame line of WindowServer between the passes: no picture to divide by')
    ms = lambda us: us / 1000 / pictures
    seconds = (end - start) / 1e6
    out.append(f'{pictures:.0f} pictures in {seconds:.1f} s, {pictures / seconds:.1f} a second'
               + ('' if pictures == marks else f' by the panel\'s count; the capture has {marks} frame lines'))
    for name in ('plain', 'measured'):
        files = [folder / name / f for f in ('pictures.txt', 'before.txt', 'after.txt')]
        if all(f.exists() for f in files):
            got = judge.judge(*(f.read_text(errors='replace') for f in files))
            spent = ', '.join(f'{who} {value:.1f}' for who, value in got['gpu ms a picture'].items() if who in ('WindowServer', 'Photos'))
            out.append(f'  the kernel\'s count, {"without" if name == "plain" else "with"} the capture: {got["pictures a second"]:.1f} pictures a second, ms a picture: {spent}')
    for process in processes:
        mine = [w for w in inside if w['process'] == process]
        passes = [w for w in mine if w['kind'] == 'pass']
        kinds = defaultdict(float)
        for w in mine:
            if w['kind'] != 'pass':
                kinds[w['kind']] += w['us']
        out.append(f'{process}: {ms(sum(w["us"] for w in mine)):.2f} ms a picture; passes {len(passes) / pictures:.1f} a picture, '
                   f'in draws {ms(sum(w["draw_us"] for w in passes)):.2f}, loads, stores and tiles {ms(sum(w["us"] - w["draw_us"] for w in passes)):.2f}'
                   + ''.join(f', {kind} {ms(us):.2f}' for kind, us in sorted(kinds.items(), key=lambda e: -e[1])))
        cycles, in_draws = sum(w['cycles'] for w in passes), sum(w['draw_us'] for w in passes)
        if cycles and in_draws:
            mhz = cycles / in_draws
            out.append(f'  the GPU ran at {mhz:.0f} MHz inside the passes: at {TOP_MHZ} MHz the same work is about {ms(sum(w["us"] for w in mine)) * mhz / TOP_MHZ:.2f} ms')
        out.append(f'  draws that read their own target {sum(w["fbf"] for w in passes) / pictures:.1f} a picture, cache flushes with a wait for them '
                   f'{sum(w["syncs"] for w in passes) / pictures:.1f}')
    line = ring(inside, start, end)
    out.append(f'the ring, ms a picture: busy {ms(line["busy"]):.2f}, still {ms(line["idle"]):.2f}; of that {ms(line["short"]):.2f} in '
               f'{line["gaps"] / pictures:.1f} gaps below 0.3 ms between jobs; changes of hands {line["hands"] / pictures:.1f}; counted twice {ms(line["doubled"]):.2f}')
    timing = folder / 'cp_timing.txt'
    if timing.exists():
        out += ['the kernel, the last 256 submissions of a picture (submit-to-start is the wait behind the work before):'] + \
            ['  ' + text for text in timing.read_text(errors='replace').splitlines()]

    out += ['', 'by kind, ms a picture:']
    coarse = defaultdict(lambda: [0.0, 0])
    for w in inside:
        label = next(name for name, test in KINDS if test(w)) if w['kind'] == 'pass' else f'between passes: {w["kind"]}'
        mine = coarse[w['process'], label]
        mine[0] += w['us']
        mine[1] += 1
    for (process, label), (us, count) in sorted(coarse.items(), key=lambda e: -e[1][0]):
        out.append(f'{ms(us):7.2f} {count / pictures:6.1f} a picture  {process}: {label}')

    groups = defaultdict(list)
    for w in inside:
        if w['kind'] == 'pass':
            groups[w['process'], w['mode'], w['size'], w['samples'], w['targets'], w['why'], w['fs']].append(w)
        else:
            groups[w['process'], w['kind']].append(w)
    ranked = sorted(groups.items(), key=lambda e: -sum(w['us'] for w in e[1]))
    total = sum(w['us'] for w in inside)
    out += ['', 'ms/pict share  n/pict  ms each  draws  MB read/written  shaded  what']
    for key, members in ranked[:rows]:
        n, us = len(members), sum(w['us'] for w in members)
        head = f'{ms(us):7.3f} {100 * us / total:4.1f}% {n / pictures:7.2f} {us / n / 1000:8.3f}'
        if key[1:] and members[0]['kind'] != 'pass':
            out.append(f'{head}  {"":38} {key[0]} {key[1]}')
            continue
        mean = lambda name: sum(w[name] for w in members) / n
        one = max(members, key=lambda w: w['us'])
        pixels = max(one['pixels'], 1)
        out.append(f'{head} {mean("draw_us") / mean("us") if us else 0:6.0%} {mean("read") / 1e6:8.1f}/{mean("written") / 1e6:<7.1f}'
                   f' {mean("shaded") / pixels:5.2f}x  {key[0]} {key[2]} {key[1]} ({key[5]}'
                   f'{", tiles " + str(one["tiles"]) if one["tiles"] else ""}) {key[3]}x {mean("draws"):.0f} draws'
                   f'{", " + str(one["fbf"]) + " read the target, " + str(one["syncs"]) + " waits" if one["fbf"] else ""}')
        out.append(f'{"":9}{key[4]} <- {one["textures"]} | {key[6][:150]}')
    if len(ranked) > rows:
        rest = sum(w['us'] for _, members in ranked[rows:] for w in members)
        out.append(f'{ms(rest):7.3f} {100 * rest / total:4.1f}%  in {len(ranked) - rows} more kinds')

    out += ['', 'likely causes, ms a picture (a pass can be in several):']
    causes = [(ms(us), f'{process}, GPU: {label}') for (process, label), (us, _) in coarse.items() if label.startswith('between')]
    for label, test in CAUSES:
        found = [w for w in inside if w['kind'] == 'pass' and test(w)]
        by = {p: sum(w['us'] for w in found if w['process'] == p) for p in processes}
        out.append(f'{ms(sum(by.values())):7.2f}' + ''.join(f'  {p} {ms(us):5.2f}' for p, us in by.items()) + f'  {len(found) / pictures:5.1f} a picture  {label}')
        causes += [(ms(us), f'{p}, GPU: {label}') for p, us in by.items() if us]
    return out, causes


if __name__ == '__main__':
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    print('\n'.join(report(Path(sys.argv[1]), int(sys.argv[2]) if len(sys.argv) == 3 else 20)))
