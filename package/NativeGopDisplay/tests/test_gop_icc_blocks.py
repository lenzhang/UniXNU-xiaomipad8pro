#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Hand the production driver made-up ICC blocks in the layout QuartzCore 27.3 builds (floats behind a version word).

The driver declines them (IOMFBSupportsICC false), so none may reach the panel's colour matrix, whatever it holds. Without a set_block of
the driver's own the family's answer stands (kIOReturnUnsupported). With --revision 4a276814f1 the all-zero matrix, a black panel, passes.
"""

from argparse import ArgumentParser
import os
from pathlib import Path
import subprocess
import tempfile

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
ROOT = Path(__file__).resolve().parents[3]
HERE = 'package/NativeGopDisplay'

CASE = r'''
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include "GopColorLog.h"
#include "GopModes.h"
@INCLUDE@
using IOReturn = int;
struct task;
[[maybe_unused]] constexpr IOReturn kIOReturnSuccess = 0, kIOReturnUnsupported = int(0xe00002c7), kIOReturnBadArgument = int(0xe00002c2),
                   kIOReturnNotReady = int(0xe00002d8), kIOReturnNoMemory = int(0xe00002bd), kIOReturnOffline = int(0xe00002ea);
template <class... T> void logged(T...) {}
#define GOPLOG(...) logged(__VA_ARGS__)
[[maybe_unused]] static void IOLockLock(void *) {}
[[maybe_unused]] static void IOLockUnlock(void *) {}
[[maybe_unused]] static void *IOMalloc(size_t n) { return std::calloc(1, n); }
template <class T> struct PianoTemporary {
    T value;
    template <class F> PianoTemporary(F f) : value(f()) {}
    explicit operator bool() const { return true; }
    T &get() { return value; }
};
struct IOService {
    std::string applied;
    int callPlatformFunction(const char *name, bool, void *, void *, void *, void *) { return applied += name, 0; }
};
struct Family {
    IOReturn set_block(task *, unsigned, unsigned, const unsigned long long *, unsigned, const unsigned char *, unsigned long)
    {
        return kIOReturnUnsupported;
    }
    IOReturn get_block_size(task *, unsigned, unsigned *) { return kIOReturnUnsupported; }
    uint32_t protection_bits() { return 7; }   // [binary, 26C60] mov w0, #7; what get_protection_options hands to WindowServer
};
struct NativeGopDisplay : Family {
    static constexpr uint32_t kColorID = 100;
    uint32_t fDpuPcc = 1;   // as with Night Shift, on by default
    bool fPhysical = false;
    void *fCopyLock = nullptr;
    IOService dpu;
    IOService *dpuService(bool) { return &dpu; }
    bool presentationOnline() const { return true; }
    uint32_t chosenTimingID() const { return 7; }
    IOReturn get_block(task *, unsigned, unsigned, const unsigned long long *, unsigned, unsigned char *, unsigned long) const;
@MEMBERS@
};
@METHODS@
static int failures;
static void check(bool ok, const char *what)
{
    if (!ok) std::printf("FAIL: %s\n", what), ++failures;
}
// _IOMobileFramebufferSwapSetICCMatrix's payload: the version, three offsets, a row-major 3x3, three offsets.
struct Matrix {
    uint32_t version = 1;
    float before[3] = {}, m[9] = {}, after[3] = {};
};
// _IOMobileFramebufferSwapSetICCCurve's payload: the version, the type at +8, its floats behind it.
struct Curve {
    uint32_t version = 1, zero = 0, type = 0;
    float parameter[161] = {};
};
static_assert(sizeof(Matrix) == 0x40 && sizeof(Curve) == 0x290);

template <class T> void refused(const char *what, unsigned id, unsigned scalars, const T &block)
{
    NativeGopDisplay d;
    const unsigned long long scalar[4] = {1, 5, 0, 0};
    const IOReturn result = d.set_block(nullptr, id, 0, scalar, scalars, reinterpret_cast<const unsigned char *>(&block), sizeof block);
    check(result == kIOReturnUnsupported, (std::string(what) + ": not answered unsupported").c_str());
    check(d.dpu.applied.empty(), (std::string(what) + ": handed to the panel's colour matrix").c_str());
    unsigned char back[sizeof block], untouched[sizeof block];
    std::memset(back, 0xa5, sizeof back);
    std::memset(untouched, 0xa5, sizeof untouched);
    unsigned size = 0xa5a5;
    check(d.get_block(nullptr, id, 0, nullptr, 0, back, sizeof back) == kIOReturnUnsupported && !std::memcmp(back, untouched, sizeof back),
          (std::string(what) + ": read back").c_str());
    check(d.get_block_size(nullptr, id, &size) == kIOReturnUnsupported && size == 0xa5a5, (std::string(what) + ": has a size").c_str());
}

int main()
{
    Matrix m;
    refused("all-zero coefficients", 0x33, 3, m);
    m.version = 0;
    refused("all-zero matrix block", 0x33, 3, m);
    m = {};
    m.m[0] = m.m[4] = m.m[8] = 1;
    refused("identity matrix", 0x33, 3, m);
    const float p3ToSrgb[9] = {1.2249f, -0.2247f, 0, -0.0420f, 1.0419f, 0, -0.0197f, -0.0786f, 1.0979f};
    std::memcpy(m.m, p3ToSrgb, sizeof p3ToSrgb);
    refused("P3 to sRGB matrix", 0x33, 3, m);
    Curve c;
    c.parameter[0] = 2.2f;
    for (uint32_t type = 0; type <= 0x11; ++type) {
        c.type = type;
        refused("curve", 0x34, 4, c);
    }
    // The output mode, the block WindowServer asks for at each display-on, is still answered, whole and only with room for it.
    NativeGopDisplay d;
    uint32_t words[gopmodes::kOutModeSize / 4];
    std::memset(words, 0xff, sizeof words);
    auto *bytes = reinterpret_cast<unsigned char *>(words);
    check(d.get_block(nullptr, gopmodes::kOutModeBlock, 0, nullptr, 0, bytes, sizeof words - 1) == kIOReturnBadArgument && words[2] == ~0u,
          "a short output mode");
    check(d.get_block(nullptr, gopmodes::kOutModeBlock, 0, nullptr, 0, bytes, sizeof words) == kIOReturnSuccess && words[1] == 100 &&
              words[2] == 7, "the output mode");
    // No output of ours protects content. A protected film's surface is mapped into no program: Metal refuses it, the desktop stops.
    check(d.protection_bits() == 0, "the output claims content protection");
    if (!failures) std::puts("ICC blocks: 22 made-up blocks declined, the output mode answered");
    return failures != 0;
}
'''


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--revision', help='read the production methods from this Git revision')
    args = parser.parse_args()

    def read(path):
        return (subprocess.check_output(['git', 'show', f'{args.revision}:{path}'], cwd=ROOT, text=True, env=GIT_ENV) if args.revision
                else (ROOT / path).read_text())

    source = read(f'{HERE}/NativeGopDisplay.cpp')

    def body(start, end='\n}'):
        begin = source.index(start)
        return source[begin:source.index(end, begin) + len(end)]

    methods, members = [body('IOReturn NativeGopDisplay::get_block(')], []
    for name, arguments in (('set_block', 'task *, unsigned, unsigned, const unsigned long long *, unsigned, const unsigned char *, unsigned long'),
                            ('get_block_size', 'task *, unsigned, unsigned *')):
        if f'IOReturn NativeGopDisplay::{name}(' in source:
            methods.append(body(f'IOReturn NativeGopDisplay::{name}('))
            members.append(f'    IOReturn {name}({arguments});')
    if 'uint32_t NativeGopDisplay::protection_bits(' in source:
        methods.append(body('uint32_t NativeGopDisplay::protection_bits('))
        members.append('    uint32_t protection_bits();')
    with tempfile.TemporaryDirectory() as temp:
        include = ''
        if 'struct BlockState {' in source:   # the decoder this change removed
            members += [body('struct BlockState {', '\n    };'), 'BlockState *fBlocks = nullptr;']
            (Path(temp) / 'GopColorBlock.h').write_text(read(f'{HERE}/GopColorBlock.h'))
            include = '#include "GopColorBlock.h"'
        case = Path(temp) / 'gop_icc_blocks.cpp'
        case.write_text(CASE.replace('@INCLUDE@', include).replace('@MEMBERS@', '\n'.join(members)).replace('@METHODS@', '\n'.join(methods)))
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', '-I', ROOT / HERE, case, '-o', case.with_suffix('')], check=True)
        return subprocess.run([case.with_suffix('')], env={**os.environ, 'ASAN_OPTIONS': 'detect_leaks=0'}).returncode


if __name__ == '__main__':
    raise SystemExit(main())
