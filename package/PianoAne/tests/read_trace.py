#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Decode the root-only binary snapshot emitted by sysctl -b machdep.piano_ane_trace."""

import argparse
from pathlib import Path
import struct

HEADER = struct.Struct('<IIIIQQQ')
# Version 2 (PianoAneTrace.h): version 1 plus request id, client id, wait time and refusal reason.
ROW = struct.Struct('<QQQQQQIIIIiIIIII32s256s')
VERSION = 2
# PIANO_ANE_REASONS in PianoAneControl.h, in order.
REASONS = ('none', 'no_helper', 'unmatched', 'queue_full', 'deadline', 'helper_died', 'caller_abort', 'bad_complete',
           'no_memory', 'bad_events')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('snapshot', type=Path)
    parser.add_argument('--after', type=int, default=0, help='show rows after this sequence')
    parser.add_argument('--cursor', action='store_true', help='print the last published sequence only')
    parser.add_argument('--prefix', action='store_true', help='include the captured input in hex')
    args = parser.parse_args()
    with args.snapshot.open('rb') as stream:
        data = stream.read(HEADER.size + 128 * ROW.size + 1)
    if len(data) < HEADER.size:
        parser.error('truncated trace header')
    version, record_size, capacity, count, published, dropped, busy = HEADER.unpack_from(data)
    if (version, record_size, capacity) != (VERSION, ROW.size, 128):
        parser.error('unsupported trace layout')
    if count > min(published, capacity) or len(data) != HEADER.size + capacity * ROW.size:
        parser.error('invalid trace size')
    if dropped != published - count + busy:
        parser.error('invalid drop counts')
    if args.cursor:
        print(published)
        return

    print(f'version={version} count={count} published={published} dropped={dropped} busy={busy}')
    first = published - count + 1
    for i in range(count):
        offset = HEADER.size + i * ROW.size
        (seq, size_in, size_out, request, client, wait_us, selector, usage, scalar_in, scalar_out, pid, rc, flags,
         captured, reason, _reserved, name, prefix) = ROW.unpack_from(data, offset)
        if seq != first + i or captured > min(len(prefix), size_in):
            parser.error(f'invalid record {i}')
        if seq <= args.after:
            continue
        process = name.split(b'\0', 1)[0].decode(errors='replace')
        path = 'direct' if flags & 8 else 'regular'
        why = REASONS[reason] if reason < len(REASONS) else str(reason)
        forwarded = f' request={request} client={client} wait_us={wait_us}' if flags & 0x20 else ''
        suffix = f' prefix={prefix[:captured].hex()}' if args.prefix else ''
        print(f'seq={seq} pid={pid} process={process!r} usage={usage} path={path} sel={selector} '
              f'scalars={scalar_in}/{scalar_out} struct={size_in:#x}/{size_out:#x} '
              f'flags={flags:#x} captured={captured} rc={rc:#010x} reason={why}{forwarded}{suffix}')


if __name__ == '__main__':
    main()
