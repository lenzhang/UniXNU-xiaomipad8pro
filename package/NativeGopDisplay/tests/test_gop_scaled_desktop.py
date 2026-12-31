#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A desktop of another size than the panel shows whole, with the pointer's tip where WindowServer has it, whether the DPU's scaler
takes that size or not.

Runs the production job, composition and recovery methods over the panel's real geometry: the desktops of 150 to 250 %, their
pitches, the reserved framebuffer, and a model of what the DPU scans out of it. Also the pointer that moves on its plane while a frame
of the panel's own size is composed in memory."""

from pathlib import Path
import os
import shlex
import subprocess
import tempfile

TESTS = Path(__file__).resolve().parent
METHODS = ['bool NativeGopDisplay::runJob(', 'NativeGopDisplay::ScaledResult NativeGopDisplay::runScaledJob(',
           'bool __attribute__((noinline)) NativeGopDisplay::restoreScaled(', 'bool NativeGopDisplay::drawJob(',
           'bool NativeGopDisplay::finishDraw(', 'bool NativeGopDisplay::runNativeRecovery(',
           'void NativeGopDisplay::composeBands(', 'void NativeGopDisplay::copyBandThreadMain(', 'bool NativeGopDisplay::compose(',
           'void __attribute__((noinline)) NativeGopDisplay::pollComposeCursor(',
           'gopdirect::ShadowResult __attribute__((noinline)) NativeGopDisplay::redrawMovedCursor(']
driver = (TESTS.parent / 'NativeGopDisplay.cpp').read_text()


def body(start):
    at = driver.index('\n' + start) + 1
    return driver[at:driver.index('\n}', at) + 2]


def fields(start):   # a production struct's own members
    at = driver.index(start)
    at = driver.index('{\n', at) + 2
    return driver[at:driver.index('\n};', at)]


text = '\n'.join(map(body, METHODS)).replace('__asm__ volatile("dsb sy" ::: "memory");', ';')
with tempfile.TemporaryDirectory() as temp:
    temp = Path(temp)
    (temp / 'band_work.inc').write_text(fields('struct NativeGopDisplay::BandWork {') + '\n')
    (temp / 'band_worker.inc').write_text(fields('struct NativeGopDisplay::BandWorker {') + '\n')
    source = temp / 'scaled_desktop.cpp'
    source.write_text(f'#include "scaled_desktop_fixture.h"\n{text}\n#include "scaled_desktop_cases.h"\n')
    binary = source.with_suffix('')
    flags = shlex.split(os.environ.get('GOP_SCALE_CXXFLAGS', '-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all'))
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', *flags, '-I', temp, '-I', TESTS,
                    source, '-o', binary], check=True)
    raise SystemExit(subprocess.run([binary]).returncode)
