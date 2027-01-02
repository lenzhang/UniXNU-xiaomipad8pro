#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""How far a contact moved while its finger rested and pressed: what touch-press.sh recorded, in mm.

    judge.py FILE [--from MS] [--limit MM]

Per contact, from MS (500) after it came down to 200 ms before its end: the movement macOS was given, the movement the decoder saw, and
what the 3 x 3 rule of v1.3.7 makes of the same nodes (without the panel's edge mapping). Movement is the diagonal of the box around all
positions; a step is from one frame to the next, and one back turns against the last: a finger that rests gives none. Exit 1: a contact moved more than MM (0.30). Exit 2: nothing that proves anything.
"""
import argparse
import math
import sys

MM_PER_PX = 0.074
MM_PER_NODE = 3200 / 60 * MM_PER_PX
SIDE = 9


def frames(text):
    out = []
    for line in text.splitlines():
        words = line.split()
        nodes = [int(v) for v in words[13].split(',') if v] if len(words) == 14 else []
        if len(nodes) != SIDE * SIDE:
            continue
        n = [int(v) for v in words[:13]]
        out.append(dict(frame=n[0], ms=n[1], id=n[2], still=n[3], x=n[4], y=n[5], rawx=n[6], rawy=n[7], peak=n[8], area=n[9], load=n[10],
                        row=n[11], col=n[12], nodes=nodes))
    return out


def old_rule(f):
    """v1.3.7: 3 x 3 nodes about the peak, a node more toward the stronger side when the one past it is at most half of that side. Nodes."""
    def at(r, c):
        return f['nodes'][(r + 4) * SIDE + c + 4]
    r0 = c0 = -1
    r1 = c1 = 1
    left, right, up, down = at(0, -1), at(0, 1), at(-1, 0), at(1, 0)
    if right > left and 2 * at(0, 2) <= right:
        c1 = 2
    elif left > right and 2 * at(0, -2) <= left:
        c0 = -2
    if down > up and 2 * at(2, 0) <= down:
        r1 = 2
    elif up > down and 2 * at(-2, 0) <= up:
        r0 = -2
    w = x = y = 0
    for r in range(r0, r1 + 1):
        for c in range(c0, c1 + 1):
            k = max(at(r, c) - 25, 0)
            w, x, y = w + k, x + k * c, y + k * r
    return (f['col'] + x / w, f['row'] + y / w) if w else (f['col'], f['row'])


def movement(points):
    """(the diagonal of their box, the longest step, how many steps went back against the one before)"""
    xs, ys = [p[0] for p in points], [p[1] for p in points]
    steps = [math.dist(a, b) for a, b in zip(points, points[1:])]
    ways = [(b[0] - a[0], b[1] - a[1]) for a, b in zip(points, points[1:]) if a != b]
    back = sum(a[0] * b[0] + a[1] * b[1] < 0 for a, b in zip(ways, ways[1:]))
    return math.hypot(max(xs) - min(xs), max(ys) - min(ys)), max(steps, default=0), back


def contacts(all_frames):
    """Runs of one contact: the same number, no 200 ms without a frame."""
    runs = []
    for f in all_frames:
        if runs and runs[-1][-1]['id'] == f['id'] and f['ms'] - runs[-1][-1]['ms'] < 200:
            runs[-1].append(f)
        else:
            runs.append([f])
    return runs


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('file')
    ap.add_argument('--from', dest='start', type=int, default=500)
    ap.add_argument('--limit', type=float, default=0.30)
    a = ap.parse_args()
    with open(a.file, encoding='ascii') as f:
        recorded = frames(f.read())
    proved = moved = False
    for run in contacts(recorded):
        t0, t1 = run[0]['ms'], run[-1]['ms']
        part = [f for f in run if t0 + a.start <= f['ms'] <= t1 - 200]
        if len(part) < 60:
            continue
        peaks, areas = [f['peak'] for f in part], [f['area'] for f in part]
        given = movement([(f['x'] * MM_PER_PX, f['y'] * MM_PER_PX) for f in part])
        decoded = movement([(f['rawx'] * MM_PER_PX, f['rawy'] * MM_PER_PX) for f in part])
        lost = run[-1]['frame'] - run[0]['frame'] + 1 - len(run)
        print(f"contact {run[0]['id']}: {(t1 - t0) / 1000:.1f} s, {len(run)} frames ({lost} not recorded), peak {min(peaks)} to {max(peaks)}, "
              f"area {min(areas)} to {max(areas)} nodes, held still in {100 * sum(f['still'] for f in part) // len(part)} % of the frames")
        print(f"  given to macOS:     moved {given[0]:.2f} mm, longest step {given[1]:.2f}, steps back {given[2]}")
        print(f"  decoded:            moved {decoded[0]:.2f} mm, longest step {decoded[1]:.2f}")
        if any(any(f['nodes']) for f in part):
            old = movement([(x * MM_PER_NODE, y * MM_PER_NODE) for x, y in map(old_rule, part)])
            print(f"  the rule of v1.3.7: moved {old[0]:.2f} mm, longest step {old[1]:.2f}")
        if max(peaks) < 1.3 * min(peaks) and max(areas) < 1.3 * min(areas):
            print('  neither peak nor area rose by a third: this was no press')
            continue
        proved = True
        moved = moved or given[0] > a.limit
    if not proved:
        print('no contact of a second or more that pressed harder: nothing proved')
        return 2
    print(f"{'MOVED more than' if moved else 'PASS: no contact moved more than'} {a.limit:.2f} mm")
    return int(moved)


if __name__ == '__main__':
    sys.exit(main())
