#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the production panel-power wake branch of NativeGopDisplay::jobDoneAction against PianoDpu's real DpuIdle controller.

Sequence: display off (dark rate 30 Hz applied) -> wake through the panel-power job -> DpuIdle must know the display is on and
decide the 120 Hz family (vtotal 2310) after the idle window, with the display-on call before the publish and the backlight."""

from argparse import ArgumentParser
import os
from pathlib import Path
import subprocess
import tempfile

from test_gop_vblank_dispatch import ROOT, TESTS

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

CASE = r'''
#include "gop_wake_dpuidle_fixture.h"

using pianodpu::idle::Controller;
using pianodpu::idle::Reason;

static unsigned failures;
#define CHECK(expr) do { if (!(expr)) { ++failures; std::printf("FAIL line %d: %s\n", __LINE__, #expr); } } while (0)

static int indexOf(const NativeGopDisplay &d, const char *name)
{
    for (size_t i = 0; i < d.calls.size(); ++i)
        if (std::string(d.calls[i]) == name) return int(i);
    return -1;
}

int main()
{
    NativeGopDisplay obj;
    NativeGopDisplay *const display = &obj;
    Controller &c = obj.idle;
    pianodpu::idle::Settings s;
    s.bits = 1;                       // the daily line: bit 0 (display off) only, dark rate 30 Hz
    s.darkHz = 30;
    s.idleMs = 1100;
    s.darkIdleUsesConfiguredRate = true;
    c.configure(s);
    c.arm(1000);
    obj.nowMs = 2000;
    obj.dpuIdleDisplay(false);    // the gate's off path
    c.applied(30);                    // the dark down-switch committed
    CHECK(!c.displayOn() && c.decide(2100).hz == 30 && c.decide(2100).why == Reason::dark);
    CHECK(pianodpu::modes::familyVtotal(30) == 9240);

    obj.calls.clear();
    obj.nowMs = 60000;
    const bool done = true;
    bool wake = true;
''' + '@WAKE@' + r'''
    (void)done;
    // The wake branch ran: PianoDpu was told, before the publish and the backlight (the panel at 120 Hz first).
    CHECK(c.displayOn());
    CHECK(c.hz() == 120);
    const int dpu = indexOf(obj, "dpuIdleDisplay(true)");
    CHECK(dpu >= 0 && dpu > indexOf(obj, "darkIdleLit"));
    const int restore = indexOf(obj, "restoreDynamicMode");
    CHECK(restore > dpu && restore < indexOf(obj, "publishDisplayPower(true)"));
    CHECK(restore < indexOf(obj, "backlightCallout(true)"));
    CHECK(dpu < indexOf(obj, "publishDisplayPower(true)") && dpu < indexOf(obj, "backlightCallout(true)"));
    CHECK(indexOf(obj, "holdPanel") < 0 && indexOf(obj, "queueScanoutRepair") < 0);
    // After the idle window the decision stays in the 120 Hz family: vtotal 2310, not the dark 9240.
    for (uint64_t t : {60000ull, 60500ull, 61200ull, 90000ull}) {
        const auto d = c.decide(t);
        CHECK(d.hz == 120 && pianodpu::modes::familyVtotal(d.hz) == 2310);
    }
    std::printf("%s\n", failures ? "FAILED" : "ok");
    return failures ? 1 : 0;
}
'''


def wake_branch(revision):
    path = 'package/NativeGopDisplay/NativeGopDisplay.cpp'
    if revision:
        source = subprocess.check_output(['git', 'show', f'{revision}:{path}'], env=GIT_ENV, cwd=ROOT, text=True)
    else:
        source = (ROOT / path).read_text()
    start = source.index('\nvoid NativeGopDisplay::jobDoneAction(')
    begin = source.index('\n    if (wake) {\n', start)
    end = source.index('\n    }\n', begin) + 7
    return source[begin:end]


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--revision', help='read the production wake branch from this Git revision')
    args = parser.parse_args()
    case = CASE.replace('@WAKE@', wake_branch(args.revision))
    with tempfile.TemporaryDirectory() as temp:
        source = Path(temp) / 'gop_wake_dpuidle.cpp'
        source.write_text('#include <string>\n' + case)
        binary = source.with_suffix('')
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I', TESTS,
                        '-I', ROOT / 'package/PianoDpu', source, '-o', binary], check=True)
        return subprocess.run([binary]).returncode


if __name__ == '__main__':
    raise SystemExit(main())
