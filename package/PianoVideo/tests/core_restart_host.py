# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
"""Run the kext's own close, release and stop functions (PianoVideo.cpp, extracted as they are) over the real bring-up code and
bringup_host.cpp's model of the SoC: core_restart_host.cpp has the cases."""
import os
from pathlib import Path
import subprocess
import sys

tests = Path(__file__).resolve().parent
video = tests.parent
build = Path(sys.argv[1]).resolve()
source = (video / 'PianoVideo.cpp').read_text()


def section(first, end, closing=''):
    start = source.index(first)
    return source[start:source.index(end, start)] + closing + '\n'


C = 'extern "C" '
(build / 'core_restart_lock.inc').write_text(section('bool gSystemSleeping;', '\n};\n', '\n};'))
(build / 'core_restart_owner.inc').write_text(
    section('struct DirectTarget {', '} gDirectStats;', '} gDirectStats;'))
(build / 'core_restart_native.inc').write_text(
    section('using EncoderTransaction =', '// ------', '')
    + section('static codec::Workload liveWorkload(', 'static bool admitWorkload(')
    + section('// A core that failed under its sessions', '// The caller holds the core-op lock only to issue')
    + section(C + 'bool piano_video_native_ready(void)', '// Wide codec support')
    + section('EncoderTransaction *nativeEncoder(uint32_t sid)', C + 'int piano_video_native_encoder_submit(')
    + section(C + 'int piano_video_native_encoder_submit_direct(', C + 'int piano_video_native_encoder_take(')
    + section('static int closeNativeEncoder(', C + 'int piano_video_native_open(')
    + section(C + 'int piano_video_native_frame_release(', '// ------')
    + section('namespace {\nuint64_t directKey', C + 'void piano_video_direct_report')
    + section(C + 'int piano_video_native_output_arm(', C + 'void piano_video_native_cancel(')
    + section(C + 'void piano_video_native_cancel(', '\n}\n', '\n}\n')
    + section(C + 'int piano_video_native_close(', '// ------')
    + section('IOReturn PianoVideo::setPowerState(', '\n}\n', '\n}\n'))
checks = ['-O2'] if os.environ.get('PIANO_VIDEO_HOST_RELEASE') == '1' else [
    '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']
cc, cxx = os.environ.get('CC', 'cc'), os.environ.get('CXX', 'c++')
mdt = build / 'core_restart_mdt.o'
subprocess.run([cc, '-std=c11', '-Wall', '-Wextra', '-Werror', *checks, '-I', video.parent / 'PianoPower', '-c', video.parent / 'PianoPower/QcomMdt.c', '-o', mdt], check=True)
binary = build / 'core_restart_host'
subprocess.run([cxx, '-std=c++20', '-Wall', '-Wextra', '-Werror', *checks, '-I', video, '-I', video.parent / 'PianoPower', '-I', tests, '-I', video.parent / 'include',
                '-I', build, '-I', build / 'gen', tests / 'core_restart_host.cpp', mdt, build / 'PianoFwSets.o', '-o', binary],
               check=True)
subprocess.run([binary], check=True, env={**os.environ, 'VIDEO_HOST_FW': ''})
