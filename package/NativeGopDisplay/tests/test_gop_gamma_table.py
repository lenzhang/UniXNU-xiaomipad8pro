#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Hand the production set_gamma_table a 770-word table: it comes without a size, so no word of it may be read."""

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
#include <memory>
using IOReturn = int;
constexpr IOReturn kIOReturnSuccess = 0;
#define GOPLOG(...) ((void)0)
struct IOMFBGammaTable;
struct IOService {
    int calls = 0;
    int callPlatformFunction(const char *, bool, void *, void *, void *, void *) { return ++calls, 0; }
};
struct NativeGopDisplay {
    static constexpr unsigned kGammaWords = 771;
    uint32_t fDpuPcc = 2, fGammaCalls = 0, fGammaChanges = 0, fGammaHash = 0;
    IOService dpu;
    IOService *dpuService(bool) { return &dpu; }
    IOReturn set_gamma_table(IOMFBGammaTable *table);
};
@METHOD@
int main()
{
    const auto table = std::make_unique<uint32_t[]>(770);
    NativeGopDisplay d;
    const bool ok = d.set_gamma_table(reinterpret_cast<IOMFBGammaTable *>(table.get())) == kIOReturnSuccess && !d.dpu.calls;
    std::puts(ok ? "gamma table: accepted unread" : "FAIL: the unsized table was handed over");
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
    begin = source.index('\nIOReturn NativeGopDisplay::set_gamma_table(')
    method = source[begin:source.index('\nIOReturn NativeGopDisplay::set_color_remap_mode(', begin)]
    with tempfile.TemporaryDirectory() as temp:
        case = Path(temp) / 'gop_gamma_table.cpp'
        case.write_text(CASE.replace('@METHOD@', method))
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', case, '-o', case.with_suffix('')], check=True)
        return subprocess.run([case.with_suffix('')]).returncode


if __name__ == '__main__':
    raise SystemExit(main())
