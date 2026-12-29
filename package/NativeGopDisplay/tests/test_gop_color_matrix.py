#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Hand the production swap_set_color_matrix the bytes macOS 27.3 sends for the identity: nothing may reach the panel's PCC."""

from argparse import ArgumentParser
import os
from pathlib import Path
import subprocess
import tempfile

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

ROOT = Path(__file__).resolve().parents[3]

CASE = r'''
#include <cstdint>
#include <cstdio>
#include <cstring>
using IOReturn = int;
constexpr IOReturn kIOReturnSuccess = 0;
#define GOPLOG(...) ((void)0)
struct IOMFBColorFixedMatrix;
enum IOMFBColorMatrixFunction : unsigned {};
struct IOService {
    int calls = 0;
    int callPlatformFunction(const char *, bool, void *, void *, void *, void *) { return ++calls, 0; }
};
struct NativeGopDisplay {
    static constexpr unsigned kColorFunctions = 16;
    uint32_t fDpuPcc = 1, fColorCalls = 0, fColorChanges = 0, fColorSeen = 0, fColorFunction[kColorFunctions] = {};
    struct State { uint64_t colorLast[kColorFunctions][9] = {}; } state, *fSwapTimeline = &state;
    IOService dpu;
    IOService *dpuService(bool) { return &dpu; }
    IOReturn swap_set_color_matrix(IOMFBColorFixedMatrix *matrix, IOMFBColorMatrixFunction function, unsigned int arg);
};
@METHOD@
int main()
{
    constexpr uint64_t one = 1ull << 32;
    uint64_t sent[9] = {0, 0, 0, one, 0, 0, 0, one, 0};   // pad1's log, 2026-12-27
    NativeGopDisplay d;
    const bool ok = d.swap_set_color_matrix(reinterpret_cast<IOMFBColorFixedMatrix *>(sent), IOMFBColorMatrixFunction(2), 0) ==
                    kIOReturnSuccess && !d.dpu.calls;
    std::puts(ok ? "swap colour matrix: accepted, not applied" : "FAIL: the misread matrix was handed to the PCC");
    return !ok;
}
'''


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--revision', help='read the production method from this Git revision')
    args = parser.parse_args()
    path = 'package/NativeGopDisplay/NativeGopDisplay.cpp'
    source = (subprocess.check_output(['git', 'show', f'{args.revision}:{path}'], cwd=ROOT, text=True, env=GIT_ENV) if args.revision
              else (ROOT / path).read_text())
    begin = source.index('\nIOReturn NativeGopDisplay::swap_set_color_matrix(')
    method = source[begin:source.index('\n}\n', begin) + 3]
    with tempfile.TemporaryDirectory() as temp:
        case = Path(temp) / 'gop_color_matrix.cpp'
        case.write_text(CASE.replace('@METHOD@', method))
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-g', '-Wall', '-Wextra', '-Wno-unused-parameter', '-Werror', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', case, '-o', case.with_suffix('')], check=True)
        return subprocess.run([case.with_suffix('')]).returncode


if __name__ == '__main__':
    raise SystemExit(main())
