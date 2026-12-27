# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host only. Run with the same build directory as core_restart_host.py."""
import os
from pathlib import Path
import subprocess
import sys

tests = Path(__file__).resolve().parent
video = tests.parent
build = Path(sys.argv[1]).resolve()
source = (video / 'PianoVideo.cpp').read_text()


def section(first, end):
    start = source.index(first)
    return source[start:source.index(end, start)]


def run(name):
    binary = build / name
    checks = ['-O2'] if os.environ.get('PIANO_VIDEO_HOST_RELEASE') == '1' else [
        '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', *checks,
                    '-I', video, '-I', tests, '-I', video.parent / 'include', '-I', build, '-I', build / 'gen',
                    tests / (name + '.cpp'), build / 'PianoFwSets.o', '-o', binary], check=True)
    subprocess.run([binary], check=True)


(build / 'vboot_args.inc').write_text(
    section('struct Args {', '// The PA domain') + section('struct EncArgs {', 'void note(const char *fmt,'))
run('vboot_args')
