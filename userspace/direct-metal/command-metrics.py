#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Reduce PIANO_DIRECT_TRACE_COMPUTE=1 to one row per Metal command buffer."""
import csv
import sys
from collections import deque


def metrics(lines):
    commands = {}
    words = deque()
    remaining = 0
    for line in lines:
        kind, *items = line.split() or ['']
        if kind not in ('direct-batch', 'direct-dispatch', 'direct-inline-blits', 'direct-owner'):
            continue
        fields = dict(item.split('=', 1) for item in items if '=' in item)
        if kind == 'direct-batch':
            # A failed pre-submit validation can be retried individually.
            # Only a successful issue emits the corresponding owner records.
            words.clear()
            blit_words = 0
            remaining = int(fields['commands'])
        elif kind == 'direct-inline-blits':
            blit_words += int(fields['dwords'])
        elif kind == 'direct-dispatch':
            # Several physical launches can implement one logical region.
            if fields.get('continuation') == '1':
                if not words:
                    raise ValueError('partition without preceding dispatch')
                words[-1] += int(fields['dwords'])
            else:
                words.append(int(fields['dwords']))
        else:
            cb = int(fields['cb'])
            count, threads, dwords = commands.get(cb, (0, 0, 0))
            regions = int(fields['regions'])
            if remaining <= 0 or regions > len(words):
                raise ValueError('missing dispatch or batch records')
            commands[cb] = (count + int(fields['dispatch_count']),
                            min(2**64 - 1, threads + int(fields['estimated_threads'])),
                            dwords + blit_words + sum(words.popleft() for _ in range(regions)))
            blit_words = 0
            remaining -= 1
            if remaining == 0 and words:
                raise ValueError('unattributed dispatch packets')
    return commands


if __name__ == '__main__':
    writer = csv.writer(sys.stdout)
    writer.writerow(('cb', 'dispatch_count', 'estimated_threads', 'pm4_dwords'))
    for cb, totals in metrics(sys.stdin).items():
        writer.writerow((cb, *totals))
