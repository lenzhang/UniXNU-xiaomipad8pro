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


checks = ['-O2'] if os.environ.get('PIANO_VIDEO_HOST_RELEASE') == '1' else [
    '-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']


def run(name, *objects):
    binary = build / name
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', *checks,
                    '-I', video, '-I', video.parent / 'PianoPower', '-I', tests, '-I', video.parent / 'include', '-I', build, '-I', build / 'gen',
                    tests / (name + '.cpp'), build / 'PianoFwSets.o', *objects, '-o', binary], check=True)
    subprocess.run([binary], check=True)


(build / 'vboot_args.inc').write_text(
    section('struct Args {', '// The PA domain') + section('struct EncArgs {', 'void note(const char *fmt,'))
run('vboot_args')

# Reuse the restart suite's recording lock, memory descriptors and register model.
# Keep this independent of its generated includes so both jobs may run concurrently.
model = (tests / 'core_restart_host.cpp').read_text()
prefix = model[:model.index('#include "core_restart_native.inc"')]
prefix = prefix.replace('#include "core_restart_lock.inc"', section('bool gSystemSleeping;', '\n};\n') + '\n};')
prefix = prefix.replace('#include "core_restart_owner.inc"', section('struct DirectTarget {', 'DirectChoice gLastDirectChoice;'))
prefix = prefix.replace('struct KernelHw : Model {', 'struct KernelHw : Model {\n' +
                        section('  PianoFirmware fwFile', '  void sha256('))
(build / 'vboot_model.inc').write_text(prefix + '\nnamespace {\n' +
    section('using EncoderTransaction =', '// ------') +
    model[model.index("struct Source :"):model.index('bool reaches(')] +
    model[model.index('void fresh('):model.index('void finish(')] +
    model[model.index('void allGone('):model.index('// ----', model.index('void allGone('))] + '}\n')
C = 'extern "C" '
(build / 'vboot_native.inc').write_text(
    section('static codec::Workload liveWorkload(', 'static ClockLoad coreLoad(')
    + section('// A core that failed under its sessions', '// The effective limit')
    + section(C + 'bool piano_video_native_encoder_enabled(', C + 'int piano_video_native_encoder_submit(')
    + section(C + 'int piano_video_native_encoder_submit_direct(', C + 'int piano_video_native_encoder_take(')
    + section('static int closeNativeEncoder(', C + 'int piano_video_native_submit(')
    + section('namespace {\nuint64_t directKey', C + 'void piano_video_direct_report')
    + section(C + 'int piano_video_native_output_arm(', C + 'int piano_video_native_drain(')
    + section(C + 'int piano_video_native_close(', '// ------'))
mdt = build / 'vboot_mdt.o'
subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror', *checks, '-I', video.parent / 'PianoPower', '-c',
                video.parent / 'PianoPower/QcomMdt.c', '-o', mdt], check=True)
run('vboot_native', mdt)
