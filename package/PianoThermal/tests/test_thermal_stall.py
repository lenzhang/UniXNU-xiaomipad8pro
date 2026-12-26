#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build and run thermal_stall.cpp: the thermal thread stops at every place of a pass, with a die that heats as the recorded ones.

  test_thermal_stall.py [SCENE [PLACE]] [-v]   the scenes on this tree (PIANO_THERMAL_HOST_SANITIZE=1: with ASan and UBSan)
  test_thermal_stall.py --source DIR           on another copy of package/PianoThermal (a tag's, to see it fail there)
  test_thermal_stall.py --mutants              one fault at a time in the watch; every one must fail
"""
import argparse
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

TESTS = Path(__file__).resolve().parent
THERMAL = TESTS.parent
PACKAGE = THERMAL.parent

# The two register accesses and the FastChannel store report to the model; nothing else of the driver's text is touched.
HOOKS = {
    'PianoThermal.cpp': [
        ('  uint32_t v;\n  __asm__ volatile("ldr %w0, [%1]"', '  uint32_t v;\n  hostTouch(hostSensor(a) ? "sensor" : "register", 300);\n  __asm__ volatile("ldr %w0, [%1]"'),
        ('uint32_t v) { __asm__ volatile("str %w0, [%1]"', 'uint32_t v) { hostTouch("register", 300); __asm__ volatile("str %w0, [%1]"'),
    ],
    'Scmi.h': [('  *fc.chan = d.levels[index].key;\n', '  *fc.chan = d.levels[index].key;\n  hostFcWrite(fc.chan);\n')],
}

POWER = '''#pragma once
#include "PianoDarkIdle.h"
namespace pianopower {
enum : unsigned long { kOff = 0, kOn = 1 };
constexpr IOReturn kAckNow = 0;
inline IOReturn join(IOService *) { return 0; }
struct DarkIdle {   // the display stays lit
  template <class F> bool start(uint32_t, F, void *) { return true; }
  pianodark::Action next() const { return pianodark::Action::none; }
  bool enterBegin() { return false; }
  bool enterEnd() { return false; }
  void leaveDone() {}
  void value(uint32_t) {}
  void did(const char *, ...) {}
};
}
'''
FOLLOW = '''#pragma once
namespace pianodisplay { struct Follow { void start(void *, void *) {} bool dark() const { return false; } }; }
'''


def build(source, out, flags):
    """The harness around the sources in `source`; the compiler's result."""
    tree = out / 'package'
    tree.mkdir()
    for entry in PACKAGE.iterdir():
        if entry.name not in ('PianoThermal', 'include'):
            (tree / entry.name).symlink_to(entry)
    shutil.copytree(PACKAGE / 'include', tree / 'include')
    shutil.copytree(source, tree / 'PianoThermal')
    (tree / 'include/PianoPowerContract.h').write_text(POWER)
    (tree / 'include/PianoDisplayFollow.h').write_text(FOLLOW)
    thermal = tree / 'PianoThermal'
    for name, edits in HOOKS.items():
        text = (thermal / name).read_text()
        for old, new in edits:
            if text.count(old) != 1:
                sys.exit(f'{name}: {text.count(old)} places of {old!r}')
            text = text.replace(old, new)
        (thermal / name).write_text(text)
    # an empty file for every kernel header; thermal_stall_kernel.h has the names
    names = set()
    for path in [*thermal.glob('*.h'), thermal / 'PianoThermal.cpp', *(tree / 'include').glob('*.h')]:
        names |= set(re.findall(r'#include <((?:IOKit|libkern|kern|mach|machine|pexpert|sys)/[^>]+)>', path.read_text()))
    for name in names - {'sys/errno.h'}:
        (out / 'shim' / name).parent.mkdir(parents=True, exist_ok=True)
        (out / 'shim' / name).write_text('')
    command = shlex.split(os.environ.get('CXX', 'c++')) + ['-std=c++20', '-O1', '-g', '-w', '-Dprivate=public', *flags]
    if (thermal / 'StallWatch.h').exists():
        command.append('-DSTALL_WATCH')
    command += ['-iquote', thermal, '-I', out / 'shim', '-I', tree / 'include', '-I', TESTS, TESTS / 'thermal_stall.cpp', '-o', out / 'thermal_stall']
    return subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('scene', nargs='*')
    parser.add_argument('-v', action='store_true')
    parser.add_argument('--source', type=Path, default=THERMAL)
    options = parser.parse_args()
    flags = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if os.environ.get('PIANO_THERMAL_HOST_SANITIZE') == '1' else []
    with tempfile.TemporaryDirectory(prefix='thermal-stall-') as temp:
        built = build(options.source, Path(temp), flags)
        if built.returncode:
            print(built.stdout[:12000])
            return 1
        return subprocess.run([Path(temp) / 'thermal_stall', *options.scene, *(['-v'] if options.v else [])]).returncode


if __name__ == '__main__':
    sys.exit(main())
