#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""tone-clicks.py on made-up recordings: room noise, hum and a clock 60 ppm off, without and with clicks and gaps."""
import importlib.util
import math
import pathlib
import random
import subprocess
import sys
import tempfile

here = pathlib.Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('tone_clicks', here / 'tone-clicks.py')
clicks = importlib.util.module_from_spec(spec)
spec.loader.exec_module(clicks)


def recording(rate, level, noise, seconds=12, faults=()):
    """What a microphone hears. faults: (second, kind): a lost period, a period played twice, silence, one bad sample, torn sound."""
    rng = random.Random(546)
    source = clicks.tone(seconds + 1, level, 1060 * (1 + 60e-6), rate)
    period = rate // 100
    for at, kind in sorted(faults, reverse=True):
        i = int(at * rate)
        if kind == 'lost':
            del source[i:i + period]
        elif kind == 'twice':
            source[i:i] = source[i - period:i]
        elif kind == 'silence':
            source[i:i + 3 * period] = [0.0] * (3 * period)
        elif kind == 'sample':
            source[i] += 32767 * 10 ** (level / 20)
        elif kind == 'torn':
            source[i:i + period // 4] = [0.0] * (period // 4)
    hum = 2 * math.pi * 50 / rate
    return [v + rng.gauss(0, noise) + 40 * math.sin(hum * i) for i, v in enumerate(source[:seconds * rate])]


def main():
    faults = ((2.5, 'lost'), (4.0, 'twice'), (5.5, 'silence'), (7.25, 'sample'), (9.0, 'torn'))
    runs = 0
    with tempfile.TemporaryDirectory() as folder:
        wav = str(pathlib.Path(folder) / 'rec.wav')
        for rate in (16000, 44100, 48000):
            for level, noise in ((-12, 3), (-30, 3), (-12, 20)):
                for with_faults in ((), faults):
                    clicks.write_wav(wav, recording(rate, level, noise, faults=with_faults), rate, 1 + runs % 2)
                    run = subprocess.run([sys.executable, '-B', str(here / 'tone-clicks.py'), 'find', wav], capture_output=True, text=True)
                    what = (rate, level, noise, len(with_faults), run.returncode, run.stdout, run.stderr)
                    assert run.returncode == (1 if with_faults else 0), what
                    lines = run.stdout.splitlines()
                    assert len(lines) == 1 + len(with_faults), what
                    for line, (at, kind) in zip(lines, with_faults):
                        words = line.split()
                        assert abs(float(words[0]) - at) < 0.04, what
                        assert words[2] == ('gap' if kind == 'silence' else 'click') or kind == 'torn', what
                    runs += 1
        # Nothing to judge by is not "no clicks".
        for samples in ([0.0] * 48000 * 4, recording(48000, -40, 400, 4), recording(48000, -12, 3, 2)):
            clicks.write_wav(wav, samples)
            run = subprocess.run([sys.executable, '-B', str(here / 'tone-clicks.py'), 'find', wav], capture_output=True, text=True)
            assert run.returncode == 2 and run.stderr.startswith('tone-clicks: '), (run.returncode, run.stdout, run.stderr)
            runs += 1
        # The tone it makes is clean.
        made = str(pathlib.Path(folder) / 'tone.wav')
        for args in (['make', made, '--seconds', '5'], ['find', made]):
            run = subprocess.run([sys.executable, '-B', str(here / 'tone-clicks.py')] + args, capture_output=True, text=True)
            assert run.returncode == 0, (args, run.stdout, run.stderr)
            runs += 1
    print('PASS tone-clicks: %d runs' % runs)


if __name__ == '__main__':
    main()
