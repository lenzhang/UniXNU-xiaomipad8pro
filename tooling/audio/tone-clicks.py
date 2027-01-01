#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Find clicks and gaps in a recording of a steady tone (no numpy needed).

  tone-clicks.py make OUT.wav [--seconds 300] [--level -12] [--freq 1060]   the tone to play: 48 kHz stereo, 20 ms ramps
  tone-clicks.py find REC.wav [--freq 1060] [--skip 1]                      16-bit WAV at any rate; the first channel is read

1060 Hz because no period of ours (5 to 40 ms) or buffer of the HAL's (256 to 4096 frames) is near a whole number of its cycles:
a lost or repeated one always shows. A three-sample filter that is silent for the tone turns a jump in it into a spike. A click is
a 10 ms block whose spike is at least six times the recording's usual one and 2 % of the tone; a gap is a block where the tone is
6 dB below its usual level. Blocks closer than 50 ms are one event. Prints each event and the times between them, then `clicks: N gaps: N`.
Exit status: 0 none, 1 some, 2 the recording has no usable tone (too quiet, too noisy, too short).
Another recorder format first: afconvert -f WAVE -d LEI16 IN.m4a REC.wav
"""
import argparse
import array
import math
import pathlib
import statistics
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / 'native'))
from pcm16_wav import read_pcm16_header, read_samples  # noqa: E402

RATE = 48000


def tone(seconds, level, freq, rate=RATE):
    """One channel of the tone, full scale 1.0 = 0 dBFS."""
    count, ramp, peak, step = int(seconds * rate), rate // 50, 32767 * 10 ** (level / 20), 2 * math.pi * freq / rate
    return [peak * min(1, i / ramp, (count - 1 - i) / ramp) * math.sin(step * i) for i in range(count)]


def write_wav(path, samples, rate=RATE, channels=2):
    pcm = array.array('h', (max(-32768, min(32767, round(v))) for v in samples for _ in range(channels)))
    if sys.byteorder == 'big':
        pcm.byteswap()
    data = pcm.tobytes()
    with open(path, 'wb') as out:
        out.write(b'RIFF' + struct.pack('<I', 36 + len(data)) + b'WAVEfmt ' +
                  struct.pack('<IHHIIHH', 16, 1, channels, rate, rate * channels * 2, channels * 2, 16) + b'data' + struct.pack('<I', len(data)))
        out.write(data)


def events(samples, rate, freq, skip=1.0):
    """[(seconds, 'click' or 'gap', size)]: a click's spike against the usual one, a gap's depth in dB. ValueError: no usable tone."""
    edge = int(skip * rate)
    samples = samples[edge:len(samples) - edge]
    block = rate // 100
    if len(samples) < 200 * block:
        raise ValueError('less than 2 s of recording between the ends')
    k = 2 * math.cos(2 * math.pi * freq / rate)
    spikes, levels = [], []
    for at in range(0, len(samples) - block - 1, block):
        part = samples[at:at + block + 2]
        spikes.append(max(abs(a + c - k * b) for a, b, c in zip(part, part[1:], part[2:])))
        levels.append(math.sqrt(sum(v * v for v in part) / len(part)))
    level, usual = statistics.median(levels), statistics.median(spikes)
    peak = level * math.sqrt(2)
    if peak < 33:
        raise ValueError('the tone is below -60 dBFS: record closer or louder')
    if usual > peak * 0.05:
        raise ValueError('the recording is too noisy, or the tone is not at %g Hz' % freq)
    limit, found = max(6 * usual, 0.02 * peak), []
    for i, (spike, now) in enumerate(zip(spikes, levels)):
        depth = 20 * math.log10(level / max(now, 1e-9))
        if depth < 6 and spike < limit:
            continue
        kind, size = ('gap', depth) if depth >= 6 else ('click', spike / max(usual, 1e-9))
        when = (edge + i * block) / rate
        if found and when - found[-1][3] < 0.05:
            first, old, biggest, _ = found[-1]
            if old == kind:
                size = max(size, biggest)
            elif old == 'gap':
                kind, size = old, biggest
            found[-1] = (first, kind, size, when)
        else:
            found.append((when, kind, size, when))
    return [event[:3] for event in found]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    make = commands.add_parser('make')
    make.add_argument('file')
    make.add_argument('--seconds', type=float, default=300)
    make.add_argument('--level', type=float, default=-12)
    find = commands.add_parser('find')
    find.add_argument('file')
    find.add_argument('--skip', type=float, default=1)
    for command in (make, find):
        command.add_argument('--freq', type=float, default=1060)
    args = parser.parse_args()
    if args.command == 'make':
        if not (0 < args.seconds <= 3600 and -60 <= args.level <= -3 and 20 <= args.freq <= 8000):
            parser.error('seconds up to 3600, level -60 to -3, freq 20 to 8000')
        write_wav(args.file, tone(args.seconds, args.level, args.freq))
        return 0
    try:
        with open(args.file, 'rb') as wav:
            rate, channels, frames = read_pcm16_header(wav)
            if not 0 < args.freq < rate / 4 or args.skip < 0:
                raise ValueError('the tone must be below a quarter of the sample rate')
            found = events(read_samples(wav, frames, channels)[::channels], rate, args.freq, args.skip)
    except (OSError, ValueError) as error:
        print('tone-clicks: %s' % error, file=sys.stderr)
        return 2
    last = None
    for when, kind, size in found:
        print('%9.2f s  %-5s  %s%s' % (when, kind, '%.0f dB down' % size if kind == 'gap' else '%.0f x usual' % size,
                                       '' if last is None else '  %.2f s after the last' % (when - last)))
        last = when
    clicks = sum(kind == 'click' for _, kind, _ in found)
    print('clicks: %d gaps: %d in %.0f s' % (clicks, len(found) - clicks, frames / rate))
    return 1 if found else 0


if __name__ == '__main__':
    sys.exit(main())
