#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run python3 package/PianoVideo/tests/vtenc_mutate.py to check the encoder regression tests.

Build each original and then each single-fault variant against the same test sources.
A failed compile, timeout, sanitizer error or unrelated assertion fails this check.
"""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

VIDEO = Path(__file__).resolve().parents[1]
ROOT = VIDEO.parents[1]
FLAGS = ['-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
VT = 'vt/PianoVideoVTEncoder.h'
HFI = 'VideoEncodeSession.h'
HEVC = 'VideoEncodeHEVC.h'
CASES = {
    'bringup_host': [
        ('primary-only recon', 'VideoBuffers.h', 'return port == 2 || type == Dpb;', 'return port == 2;',
         'translate(kStreamSecond, dpb.iova()'),
    ],
    'enc_hevc_host': [
        ('ignore LAST info', HFI, 'if (!drainSent && !cleanup)', 'if (!(v[10] & kFlagLast) && !cleanup)',
         'tx.drainStream()'),
        ('invent LAST on empty', HFI, '++r.empty;', '++r.empty; if (drainSent) r.last = true;',
         'tx.r.drainAck && !tx.r.last'),
        ('require RESUME ACK', HFI, ('bool openAck = false', 'if (type == Start) {',
         'tx(Resume, 3, PortRaw, PayloadU32, &Drain, 1)'),
         ('bool resumeAck = false, openAck = false', 'if (type == Resume) resumeAck = true; else if (type == Start) {',
          'tx(Resume, 3, PortRaw, PayloadU32, &Drain, 1) || wait([this] { return resumeAck; })'), 'tx.drainStream()'),
        ('fixed level', HEVC, 's.pt.profile != profile', 's.pt.level != 150 || s.pt.profile != profile',
         'picture.bytes'),
        ('padded height only', HEVC, 's.codedHeight > expected.codedHeight', 's.codedHeight != expected.codedHeight',
         'picture.bytes'),
        ('reject SDR description', HEVC, 'described && (expectedColor & (1u << 24)) && s.color != expectedColor',
         'described && s.color != expectedColor', 'picture.bytes'),
    ],
    'vt_encode_host': [
        ('busy on full queue', VT, 'if (!rc && !slot) return;', 'if (!rc && !slot) rc = Busy;', 'replies.empty()'),
        ('drain while emitting', VT, 'if (emission.frame) return;\n      IOLockUnlock(lock);',
         'IOLockUnlock(lock);', 'iris.drains == drains'),
    ],
}


def main():
    with tempfile.TemporaryDirectory() as temporary:
        work = Path(temporary)
        gen = work / 'gen'
        video = work / 'PianoVideo'
        shutil.copytree(VIDEO, video, ignore=shutil.ignore_patterns('fixtures'))
        shutil.copytree(VIDEO.parent / 'common', work / 'common')
        subprocess.run([sys.executable, ROOT / 'tooling/firmware/make-fwset-header.py', '--out-dir', gen], check=True)
        objects = []
        for source in (gen / 'PianoFwSets.c', VIDEO.parent / 'PianoPower/QcomMdt.c'):
            objects.append(work / (source.stem + '.o'))
            subprocess.run([os.getenv('CC', 'cc'), '-std=c11', *FLAGS, '-I', gen, '-I', VIDEO.parent / 'PianoPower', '-c', source, '-o', objects[-1]],
                           check=True)

        def run(test, label, expected=None):
            binary = work / test
            subprocess.run([os.getenv('CXX', 'c++'), '-std=c++20', *FLAGS, '-I', video, '-I', VIDEO.parent / 'PianoPower', '-I', video / 'vt',
                            '-I', VIDEO.parent / 'include', '-I', gen, video / 'tests' / (test + '.cpp'),
                            *objects, '-o', binary], check=True)
            result = subprocess.run([binary], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=300,
                                    env=dict(os.environ, VIDEO_HOST_FW=''))
            log = result.stdout
            matched = (result.returncode != 0 and expected in log) if expected else result.returncode == 0
            if not matched or 'AddressSanitizer:' in log or 'runtime error:' in log:
                sys.exit(f'{test} {label} failed check ({result.returncode})\n{log}')
            print(f'PASS {test} {label}', flush=True)

        for test, variants in CASES.items():
            run(test, 'original')
            for label, name, old, new, expected in variants:
                path = video / name
                source = path.read_text()
                mutant = source
                edits = zip(old, new) if isinstance(old, tuple) else [(old, new)]
                for before, after in edits:
                    if mutant.count(before) != 1:
                        sys.exit(f'Update {label} for {path.name}')
                    mutant = mutant.replace(before, after)
                path.write_text(mutant)
                run(test, label, expected)
                path.write_text(source)


if __name__ == '__main__':
    main()
