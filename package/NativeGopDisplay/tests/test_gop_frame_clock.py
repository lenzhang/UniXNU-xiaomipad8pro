#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The production report of a frame's refresh to the GPU's clock: which display reports, and what."""

from argparse import ArgumentParser
import os
from pathlib import Path
import subprocess
import tempfile

from test_gop_vblank_dispatch import methods

FIXTURE = r'''
#include "../GopRefresh.h"
#include <cstdio>
#include <cstdlib>
#define CHECK(x) do { if (!(x)) { std::printf("line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)
struct OSSymbol {};
static uint64_t gNow = 1000000000;
static uint64_t mach_absolute_time() { return gNow; }
static void absolutetime_to_nanoseconds(uint64_t abs, uint64_t *ns) { *ns = abs; }
struct IOService {
    unsigned calls = 0;
    uint64_t fence = 0, due = 0, period = 0;
    void callPlatformFunction(const OSSymbol *, bool, void *a, void *b, void *c, void *)
    {
        ++calls; fence = uintptr_t(a); due = uintptr_t(b); period = uintptr_t(c);
    }
};
static OSSymbol symbol;
static const OSSymbol *gGpuDeadlineSymbol = &symbol;
struct NativeGopDisplay {
    static inline NativeGopDisplay *sDisplays[2];
    bool fExternal = false, fPlugged = true, fPowerPublished = true, fPowerPublishedOn = true, fVblIdle = false, online = true;
    uint32_t fRefreshHz = 120;
    uint64_t fVBLDue = 0;
    IOService *fGpu = nullptr;
    bool presentationOnline() const { return online; }
    uint32_t litHz() const;
    void reportGpuFrame(uint32_t fence);
};
'''
SCENES = r'''
int main()
{
    IOService gpu;
    NativeGopDisplay panel, tv;
    panel.fGpu = tv.fGpu = &gpu;
    tv.fExternal = true; tv.fRefreshHz = 60;
    const auto told = [&](NativeGopDisplay &d) { const unsigned n = gpu.calls; d.reportGpuFrame(77); return gpu.calls != n; };
    CHECK(!told(panel));                       // no display started
    NativeGopDisplay::sDisplays[0] = &panel;
    panel.fVBLDue = gNow + 5000000;
    CHECK(told(panel) && gpu.fence == 77 && gpu.due == gNow + 4500000 && gpu.period == 0);
    panel.fVblIdle = true;                     // the idle tick's deadline is no refresh
    CHECK(told(panel) && gpu.due == gNow + goprefresh::periodNs(120) - 500000);
    panel.fVblIdle = false;
    NativeGopDisplay::sDisplays[1] = &tv;
    CHECK(told(panel) && !told(tv));           // the faster one
    panel.fRefreshHz = 60;
    CHECK(told(panel) && !told(tv));           // the panel of two equals
    panel.fPowerPublishedOn = false;           // the lid closed: the external one's frames count, with its own period
    tv.fVBLDue = gNow + 9000000;
    CHECK(!told(panel) && told(tv) && gpu.due == gNow + 8500000 && gpu.period == goprefresh::periodNs(60));
    tv.fPlugged = false;
    CHECK(!told(tv));
    tv.fPlugged = true; tv.online = false;
    CHECK(!told(tv));
    tv.online = true; panel.fPowerPublishedOn = true; tv.fRefreshHz = 144;
    CHECK(!told(panel) && told(tv) && gpu.period == goprefresh::periodNs(144));
    std::puts("PASS: one display's frames reach the GPU's clock: the fastest lit one, the panel of two equals, each with its due time");
}
'''


def main():
    ArgumentParser(description=__doc__).parse_args()
    display = methods('package/NativeGopDisplay/NativeGopDisplay.cpp',
                      ['uint32_t NativeGopDisplay::litHz', 'void NativeGopDisplay::reportGpuFrame'], None)
    tests = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory() as temp:
        source = Path(temp) / 'frame_clock.cpp'
        source.write_text('\n'.join([FIXTURE, *display, SCENES]))
        binary = source.with_suffix('')
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                        '-fno-sanitize-recover=all', '-I', tests, source, '-o', binary], check=True)
        return subprocess.run([binary]).returncode


if __name__ == '__main__':
    raise SystemExit(main())
