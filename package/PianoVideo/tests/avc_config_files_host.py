#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
# H.264 files of the shapes phones, editors and x264 write, made here with ffmpeg, through actual CoreMedia demux and image
# descriptions, our admission and the normalization of every sample. No decoder session on the tablet or host.
# Skipped without ffmpeg's libx264.   usage: avc_config_files_host.py <video-avc-audit>
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

ffmpeg = shutil.which('ffmpeg')
if not ffmpeg or 'libx264' not in subprocess.run([ffmpeg, '-hide_banner', '-encoders'], capture_output=True, text=True).stdout:
    print('AVC_CONFIG_FILES_SKIP no ffmpeg with libx264')
    sys.exit(0)
BSF = 'h264_metadata='
# name: size, encoder arguments, bitstream filter, accepted (or the decision that refuses it)
CLIPS = {
    'baseline': ('1920x1080', ['-profile:v', 'baseline'], '', True),
    'main': ('1920x1080', ['-profile:v', 'main'], '', True),
    'high': ('1920x1080', ['-profile:v', 'high'], '', True),
    'high-b-pyramid': ('1920x1080', ['-bf', '3', '-refs', '4'], '', True),
    'full-range': ('1920x1080', ['-pix_fmt', 'yuvj420p', '-color_range', 'pc'], '', True),
    'full-range-bt601': ('1920x1080', ['-pix_fmt', 'yuvj420p', '-color_range', 'pc', '-colorspace', 'smpte170m', '-color_primaries', 'smpte170m', '-color_trc', 'smpte170m'], '', True),
    'aspect-4-3': ('1440x1080', ['-vf', 'setsar=4/3'], '', True),
    'hrd-vbr': ('1920x1080', ['-b:v', '8M', '-maxrate', '8M', '-bufsize', '8M', '-x264-params', 'nal-hrd=vbr'], '', True),
    'hrd-100-mbit': ('1920x1080', ['-level', '5.1', '-b:v', '20M', '-maxrate', '200000001', '-bufsize', '200000001', '-x264-params', 'nal-hrd=vbr'], '', True),
    'refs-8-720p': ('1280x720', ['-refs', '8', '-level', '4.1'], '', True),
    'refs-5-1080p': ('1920x1080', ['-refs', '5', '-level', '4.1'], '', True),
    'portrait': ('1080x1920', ['-level', '4.0'], '', True),
    'portrait-full-range': ('1080x1920', ['-level', '4.0', '-pix_fmt', 'yuvj420p', '-color_range', 'pc'], '', True),
    'uncropped-1088': ('1920x1088', [], '', True),
    'poc-2': ('1920x1080', ['-bf', '0'], '', True),
    'slices-4': ('1920x1080', ['-slices', '4', '-bf', '0'], '', True),
    'level-relabelled': ('1920x1080', [], BSF + 'level=5.1', True),
    'interlaced': ('1920x1080', ['-flags', '+ildct+ilme', '-x264-params', 'tff=1'], '', 'avcC-configuration'),
    'high-422': ('1920x1080', ['-pix_fmt', 'yuv422p'], '', 'avcC-configuration'),
    'high-10': ('1920x1080', ['-pix_fmt', 'yuv420p10le'], '', 'avcC-configuration'),
}


def run(item):
    name, (size, args, bsf, expected) = item
    movie = folder / (name + '.mp4')
    formats = [] if '-pix_fmt' in args else ['-pix_fmt', 'yuv420p']
    subprocess.run([ffmpeg, '-nostdin', '-v', 'error', '-y', '-f', 'lavfi', '-i', f'testsrc2=s={size}:r=30', '-frames:v', '12', '-an',
                    '-c:v', 'libx264', '-threads', '2', '-preset', 'veryfast', *formats, *args, *(['-bsf:v', bsf] if bsf else []), str(movie)], check=True)
    result = subprocess.run([sys.argv[1], '--all', '--wide', str(movie)], capture_output=True, text=True, errors='replace')
    data = movie.read_bytes()
    at = data.index(b'avcC')
    avcc = data[at + 4:at - 4 + int.from_bytes(data[at - 4:at], 'big')]
    reject = re.search(r'V8_AUDIT_REJECT (.*)', result.stdout)
    accepted = result.returncode == 0 and 'V8_AUDIT_PASS samples=12' in result.stdout
    good = accepted if expected is True else not accepted and reject and f'stage={expected} ' in reject.group(1) + ' '
    return good, f'AVC_CONFIG_FILE {name:20} {"ok  " if good else "FAIL"} avcC {len(avcc):3} {"accept" if accepted else reject.group(1) if reject else result.stderr[-300:]}', avcc.hex()


with tempfile.TemporaryDirectory() as scratch:
    folder = Path(scratch)
    with ThreadPoolExecutor(4) as pool:
        results = list(pool.map(run, CLIPS.items()))
for good, line, avcc in results:
    print(line, avcc if '--hex' in sys.argv else '')
bad = sum(not good for good, _, _ in results)
print(f'AVC_CONFIG_FILES_{"FAIL" if bad else "PASS"} files {len(results)} failed {bad}')
sys.exit(bad != 0)
