#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the production panel sleep and wake path of NativeGopDisplay and PianoDpu together on the DPU register model.

split: the two DSI links disagree after a completed 11/29. The backlight must stay dark, the touch parked and the display offline.
late: PianoDpu's worker sends 28/10 long after the request. The touch must stay parked until those commands are over.
missed: one and two front porches missed at a wake. The same wake tries again and ends lit.
never: no front porch at all. The display stays dark, the touch parked and the display online, and a later wake ends lit.
normal: 20 sleep and wake cycles end lit with the touch released."""

from argparse import ArgumentParser
import os
from pathlib import Path
import subprocess
import sys
import tempfile

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

ROOT = Path(__file__).resolve().parents[3]

CASE = r'''
#define PANEL_POWER_RESULT @RESULT@
#include "DpuModes.h"
struct SliceArgsDouble {
    bool panel = true, directScanout = false, nightShift = false, panelEngines = false;
    unsigned pcc = 0, ahbVote = 0;
    bool modesEnabled() const { return true; }
};
#include "panel_power_fixture.h"

#define CHECK(expr) do { if (!(expr)) { std::printf("FAIL %s line %d: %s\n", argv[1], __LINE__, #expr); std::exit(1); } } while (0)

namespace dpu {
@REREAD@
@SLEEP@
@WAKE@
IOReturn requestPanel(void *p1)
{
  IOReturn answer = kIOReturnNotReady, *result = &answer;
  IOLockLock(gLock);
  if (false) {
@REQUEST@
  IOLockUnlock(gLock);
  return answer;
}

// serve(): one request, taken at once and carried out workerDelayMs later.
void worker()
{
  IOLockLock(gLock);
  while (gS.panelWant < 0) IOLockSleep(gLock, &gS, THREAD_UNINT);
  const int want = gS.panelWant;
  gS.panelWant = -1;
  IOLockUnlock(gLock);
  std::this_thread::sleep_for(std::chrono::milliseconds(workerDelayMs));
  if (!want && !touchParked) dcsWithTouchRunning = true;
  const bool panelOk = want ? panelWake() : panelSleep();
  if (!want && !touchParked) dcsWithTouchRunning = true;
@REPLY@
}
}  // namespace dpu

@SETPOWER@

void NativeGopDisplay::copyWorkerEdge()
{
    IOLockLock(fCopyLock);
    do {
        bool on;
@EDGE@
    } while (false);
    IOLockUnlock(fCopyLock);
}

void NativeGopDisplay::jobDone(NativeGopDisplay *display)
{
    const bool done = false;
    IOLockLock(display->fCopyLock);
@TAKE@
    IOLockUnlock(display->fCopyLock);
@COMPLETE@
    (void)done;
}

int main(int argc, char **argv)
{
    using namespace dpu;
    const std::string mode = argv[1];
    gIo = model::modeSwitchFixture();
    // The rate the engines keep: the dark rate, or a fixed one (the idle refresh rests at 60, 90 and 144 Hz).
    gHz = argc > 2 ? unsigned(std::atoi(argv[2])) : 30;
    if (gHz != 120) CHECK(!modes::switchTiming(gIo, gHz, {.fixedHz = gHz}).why);
    gPath = readPath(gIo);
    CHECK(countersOn(gIo, gPath));
    gPanelOptions.engines = false;
    NativeGopDisplay d;
    const auto edge = [&](bool on) {
        d.power(on);
        std::thread w(worker);
        d.run();
        w.join();
    };
    if (mode == "normal") {
        for (unsigned i = 0; i < 20; ++i) {
            edge(false);
            CHECK(gAsleep && touchParked && !d.lit && !gIo.lit());
            edge(true);
            CHECK(!gAsleep && !touchParked && d.lit && d.online && gIo.lit() && !gPaused);
        }
        CHECK(!dcsWithTouchRunning && gSleeps == 20 && gPanelWakes == 20 && !gPanelWakeFails);
    } else if (mode == "split") {
        edge(false);
        CHECK(gAsleep && touchParked);
        gIo.regs[dsiReg(1, kDsiTotal)] ^= 1u << 16;
        gIo.dsi[1].total ^= 1u << 16;
        edge(true);
        const auto p = readPath(gIo);
        CHECK(p.link[0].period == p.link[1].period && p.link[0].dsiTotal != p.link[1].dsiTotal);
        CHECK(gPanelUnsafe && gPaused);
        CHECK(!d.lit);
        CHECK(!d.online && touchParked && !d.fPanelPower.canPresent());
    } else if (mode == "missed") {
        for (unsigned missed = 1; missed <= 2; ++missed) {
            edge(false);
            gIo.porchHiddenUntil = gIo.ns + (uint64_t(missed) * panel::kDmaDoneTimeoutUs + 1000) * 1000;
            edge(true);
            CHECK(!gAsleep && !touchParked && d.lit && d.online && gIo.lit() && !gPaused && !gIo.commandsInFrame);
        }
        CHECK(gPanelWakes == 2 && !gPanelWakeFails && !gPanelBroken && !gPanelUnsafe);
    } else if (mode == "never") {
        for (unsigned failed = 1; failed <= 2; ++failed) {
            edge(false);
            CHECK(gAsleep && touchParked);
            for (unsigned again = 0; again < 2; ++again) {   // display on, off and on again without a front porch
                if (again) edge(false);
                gIo.porchHiddenUntil = UINT64_MAX;
                const size_t sent = gIo.dcs.size();
                edge(true);
                CHECK(gIo.dcs.size() == sent && !gIo.lit() && !d.lit && touchParked);
                CHECK(d.online && d.fPanelNeedsWake && !d.fPanelPower.offline && !d.fPanelPower.canPresent());
                CHECK(gAsleep && gPaused && !gPanelBroken && !gPanelUnsafe && gS.panelGate.ready && !gS.panelGate.fallback);
                CHECK(modes::matchesScanout(gIo, readPath(gIo), gHz));
            }
            edge(false);
            CHECK(d.online && !d.lit && touchParked);
            gIo.porchHiddenUntil = 0;
            edge(true);
            CHECK(!gAsleep && !touchParked && d.lit && d.online && gIo.lit() && !gPaused && d.fPanelPower.canPresent());
            CHECK(gPanelWakeFails == 2 * failed);
        }
    } else {
        workerDelayMs = 100;   // past the 15 ms the 1500 ms reply deadline of s98a takes here
        d.power(false);
        std::thread w(worker);
        d.run();
        d.power(true);         // the user turns the display on again
        std::thread w2;
        if (d.fPanelNeedsWake) w2 = std::thread(worker);
        d.run();
        w.join();
        if (w2.joinable()) w2.join();
        CHECK(!dcsWithTouchRunning);
        CHECK(!gAsleep && gSleeps == 1 && gPanelWakes == 1 && !touchParked && d.lit && gIo.lit());
    }
    std::printf("panel power %s, %u Hz: ok\n", argv[1], gHz);
}
'''


def between(source, start, first, last):
    begin = source.index(first, source.index(start))
    return source[begin:source.index(last, begin)]


def method(source, signature):
    begin = source.index('\n' + signature) + 1
    return source[begin:source.index('\n}', begin) + 2]


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--revision', help='read both drivers from this Git revision')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as temp:
        tree = ROOT
        if args.revision:
            tree = Path(temp) / 'tree'
            tree.mkdir()
            packages = ['package/' + name for name in ('NativeGopDisplay', 'PianoDpu', 'PianoA830/adreno830/platform', 'include')]
            archive = subprocess.run(['git', 'archive', args.revision, *packages], cwd=ROOT, check=True,
                                     stdout=subprocess.PIPE, env=GIT_ENV).stdout
            subprocess.run(['tar', '-xf', '-', '-C', tree], input=archive, check=True)
            for fixture in ('package/NativeGopDisplay/tests/panel_power_fixture.h', 'package/PianoDpu/tests/dpu_model.h'):
                (tree / fixture).write_text((ROOT / fixture).read_text())
        subprocess.run([sys.executable, '-B', ROOT / 'tooling/panel/panel-tables.py', 'header', ROOT / 'data/panel',
                        Path(temp) / 'PanelTables.h'], check=True, stdout=subprocess.DEVNULL)
        gop = (tree / 'package/NativeGopDisplay/NativeGopDisplay.cpp').read_text()
        dpu = (tree / 'package/PianoDpu/DpuSlices.cpp').read_text()
        power = 'bool' if '\nbool NativeGopDisplay::setPanelPower(' in gop else 'void'
        matching = 'IOService::serviceMatching(pianotouch::kServiceClass)', 'serviceMatchingDouble()'
        found = 'match ? IOService::copyMatchingService(match) : nullptr', 'match ? &touchService : nullptr'
        done = '\nvoid NativeGopDisplay::jobDoneAction('
        parts = {
            'RESULT': power,
            'REREAD': method(dpu, 'bool reread('),
            'SLEEP': method(dpu, 'bool panelSleep('),
            'WAKE': method(dpu, 'bool panelWake('),
            'REQUEST': between(dpu, '\nbool dpuSlicesPlatformFunction(', '    } else if (!gS.panelGate.admit(',
                               '    IOLockUnlock(gLock);\n    return true;'),
            'REPLY': between(dpu, '\nvoid serve()', '    if (want >= 0 && gA.panel) {\n      IOLockLock(gLock);',
                             '    if (gA.refresh == kRefreshAuto &&'),
            'SETPOWER': method(gop, power + ' NativeGopDisplay::setPanelPower(').replace(*matching).replace(*found),
            'EDGE': between(gop, '\nvoid NativeGopDisplay::copyThread', '        if (fPanelPower.begin(on)) {',
                            '        auto &job = '),
            'TAKE': between(gop, done, '    const bool wake = ', '    const bool done = '),
            'COMPLETE': between(gop, done, '    IOLockUnlock(display->fCopyLock);\n', '    // An expired client').split('\n', 1)[1],
        }
        case = CASE
        for name, text in parts.items():
            case = case.replace(f'@{name}@', text)
        source = Path(temp) / 'gop_panel_power.cpp'
        source.write_text('#include <string>\n' + case)
        binary = source.with_suffix('')
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-pthread',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I', temp,
                        '-I', tree / 'package/NativeGopDisplay/tests', '-I', tree / 'package/PianoDpu', source, '-o', binary], check=True)
        cases = [(name,) for name in ('split', 'late')]
        cases += [(name, hz) for name in ('normal', 'missed', 'never') for hz in ('30', '60', '90', '120', '144')]
        return max(subprocess.run([binary, *case]).returncode for case in cases)


if __name__ == '__main__':
    raise SystemExit(main())
