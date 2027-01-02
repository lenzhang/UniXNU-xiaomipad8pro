#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the production panel sleep and wake path of NativeGopDisplay and PianoDpu together on the DPU register model.

split: the two DSI links disagree after a completed 11/29. The backlight must stay dark, the touch parked and the display offline.
late: PianoDpu's worker sends 28/10 long after the request. The touch must stay parked until those commands are over.
missed: one and two front porches missed at a wake. The same wake tries again and ends lit.
never: no front porch at all. The display stays dark, the touch parked and the display online, and a later wake ends lit.
normal: 20 sleep and wake cycles end lit with the touch released.
rate: 30 -> 120 Hz at the display-on is refused and so is the way back. The display goes dark, the panel's wake writes 120 Hz again and
checks it as at a start, and the picture is back.
fault: the same with a scan-out that really runs wrong. It stays dark, with one request per display-on, until a wake finds it right.
split-rate: the same with two links that no longer agree. It stays dark.
down: 120 -> 30 Hz of a dark display and the way back are refused. The next display-on lights it.
key: after a failed wake macOS has the display on. PianoPolicy's wake request, and a repeated power-on, run the panel's wake again every time.
busy: the thread is away for longer than a front porch after each trigger (GitHub #62). The change is verified, the display stays lit.
mode: a refused change of the selected rate whose way back is refused too: the old rate's timing and panel group are written again."""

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
    unsigned pcc = 0, ahbVote = 0, refreshDb = 1, modeHz = 120;
    bool modesEnabled() const { return true; }
    const char *idleRefusal(bool) const { return nullptr; }
};
#include "panel_power_fixture.h"

#define CHECK(expr) do { if (!(expr)) { std::printf("FAIL %s line %d: %s\n", argv[1], __LINE__, #expr); \
    for (const auto &line : dpu::notes) std::printf("  %s\n", line.c_str()); std::exit(1); } } while (0)

namespace dpu {
@REREAD@
@RATE@
@SLEEP@
@WAKE@
@DISPLAYWAKE@
// PianoDpuIdleDisplay(on): the worker's way back to 120 Hz, and the answer behind it.
IOReturn idleDisplayOn()
{
  if (gS.idle.armed() && !gS.idle.broken() && gHz != idle::kHighHz) doIdleSwitch(idle::kHighHz, idle::Reason::displayOn);
  return gTimingHeld.hz ? kIOReturnNotReady : kIOReturnSuccess;
}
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
  const bool panelOk = want ? displayWake() : gAsleep || panelSleep();
  if (!want && !touchParked) dcsWithTouchRunning = true;
@REPLY@
}
}  // namespace dpu

@SETPOWER@

@HOLDPANEL@

@RETRYWAKE@

void NativeGopDisplay::wakeKey()
{
    using IOService [[maybe_unused]] = Wake;
    using dpu::note;
    [[maybe_unused]] const struct { const char *why; } x{"power key"};
@POLICY@
}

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
    static_cast<model::Dpu &>(gIo) = model::modeSwitchFixture();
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
    // The panel's wake that the display asked for itself.
    const auto asked = [&] {
        CHECK(d.fPanelPower.pending);
        std::thread w(worker);
        d.run();
        w.join();
    };
    const auto isLit = [&] {
        return d.lit && d.published && d.online && !touchParked && d.fPanelPower.canPresent() && gIo.lit() && !gPaused && !gStillHeld &&
               !gQuarantined && gModeFailure == kIOReturnSuccess;
    };
    // Dark, attached, no flip and nothing asked for until the next display-on.
    const auto isHeld = [&] {
        return !d.lit && !d.published && d.online && !d.fPanelPower.offline && !d.fPanelPower.canPresent() && !d.fPanelPower.pending &&
               d.fPanelNeedsWake && gPaused && !gQuarantined && gS.panelGate.admit(true, [](const char *) {});
    };
    if (mode == "rate" || mode == "fault" || mode == "split-rate") {
        gS.idle.configure({.bits = 1, .darkHz = gHz, .darkIdleUsesConfiguredRate = true});
        gS.idle.arm(nowMs());
        gS.idle.applied(gHz);
        edge(false);
        CHECK(gAsleep && touchParked);
        gIo.fault = mode == "rate" ? FaultIo::apart : FaultIo::wrongCadence;
        notes.clear();
        edge(true);
        CHECK(!gAsleep && !d.lit && !d.published && gPaused);   // the panel is awake, no rate is verified, no lamp
        CHECK(d.online && !gQuarantined);
        CHECK(noted("no rate is verified") == 1 && !noted("written again and verified"));
        if (mode == "rate") {
            const size_t dcs = gIo.dcs.size();
            asked();
            CHECK(isLit() && gHz == 120 && modes::matchesScanout(gIo, readPath(gIo), 120));
            CHECK(d.repairs == 1 && gIo.dcs.size() == dcs && !gIo.refused.size());
            CHECK(noted("no rate is verified") == 1 && noted("written again and verified") == 1 && !noted("stays dark"));
            CHECK(gS.idle.broken() || !gS.idle.armed());   // the idle refresh is off, as after its other failures
            edge(false);
            edge(true);
            CHECK(isLit() && gHz == 120 && d.repairs == 1 && noted("written again and verified") == 1);
        } else {
            if (mode == "split-rate") gIo.fault = FaultIo::split;
            asked();
            CHECK(isHeld() && noted("stays dark") == 1 && !noted("and verified at the wake"));
            // A wake that finds the links apart takes the display offline, as without a rate change before it: no further request.
            for (unsigned again = 2; again < (mode == "fault" ? 4 : 3); ++again) {
                edge(false);
                CHECK(!d.lit && !d.published && gPaused);
                edge(true);
                CHECK(!d.lit && !d.published && gPaused && !d.fPanelPower.canPresent() && !d.fPanelPower.pending);
                if (mode == "fault") CHECK(isHeld() && noted("stays dark") == again);
                else CHECK(!d.online);
            }
            CHECK(noted("no rate is verified") == 1 && !d.repairs);
            if (mode == "fault") {
                gIo.fault = FaultIo::none;
                edge(false);
                edge(true);
                CHECK(isLit() && gHz == 120 && d.repairs == 1 && noted("written again and verified") == 1);
            }
        }
    } else if (mode == "down") {
                gIo.fault = FaultIo::apart;
        d.lit = d.published = false;   // the dark rate, after the lamps
        CHECK(doIdleSwitch(30, idle::Reason::dark) == IdleOutcome::failed && gPaused && !gQuarantined);
        gHz = 60;                      // the hold read the timing before it latched
        edge(false);
        CHECK(gAsleep && gPaused);
        edge(true);
        CHECK(isLit() && gHz == 120 && noted("no rate is verified") == 1 && noted("written again and verified") == 1);
    } else if (mode == "key") {
        const unsigned old = gHz, next = old == 120 ? 90 : 120;
        // Nothing to do on a lit display, nor on one that macOS has off: its own power-on follows the request.
        d.wakeKey();
        CHECK(!d.fPanelPower.pending && isLit());
        edge(false);
        d.wakeKey();
        CHECK(!d.fPanelPower.pending && gAsleep);
        edge(true);
        CHECK(isLit());
        gIo.fault = FaultIo::wrongCadence;
        CHECK(doModeSwitch(next, old, false, true) == kIOReturnNotReady);
        d.holdPanel();
        asked();
        CHECK(isHeld() && noted("stays dark") == 1);
        for (unsigned again = 2; again < 5; ++again) {
            if (again % 2) d.power(true);   // WindowServer, which has it on already
            else d.wakeKey();
            d.wakeKey();                    // one wake for both
            asked();
            CHECK(isHeld() && noted("stays dark") == again);
        }
        gIo.fault = FaultIo::none;
        d.wakeKey();
        asked();
        CHECK(isLit() && gHz == old && noted("written again and verified") == 1);
        d.wakeKey();
        CHECK(!d.fPanelPower.pending);
        // The same after a wake whose commands found no front porch: the panel is asleep.
        edge(false);
        gIo.porchHiddenUntil = UINT64_MAX;
        edge(true);
        CHECK(gAsleep && !d.lit && !d.fPanelPower.pending);
        gIo.porchHiddenUntil = 0;
        d.wakeKey();
        asked();
        CHECK(isLit() && !gAsleep);
    } else if (mode == "busy") {
        const unsigned old = gHz, next = old == 120 ? 90 : 120;
        gIo.awayUs = 400;   // a porch is 220 us at 120 Hz
        const IOReturn r = doModeSwitch(next, old, false, true);
        if (gTimingHeld.hz) {   // as v1.3.10 went on
            d.holdPanel();
            asked();
        }
        CHECK(r == kIOReturnSuccess && isLit() && gHz == next && modes::matchesScanout(gIo, readPath(gIo), next));
        CHECK(!gSwitchFailures && !noted("no rate is verified") && !gIo.commandsInFrame);
        for (const auto &half : gIo.half) CHECK(half.b2 == modes::modeByHz(next)->b2 && half.b3 == modes::modeByHz(next)->b3);
    } else if (mode == "mode") {
        const unsigned old = gHz, next = old == 120 ? 90 : 120;
        for (bool wrong : {false, true}) {
            notes.clear();
            gIo.fault = wrong ? FaultIo::wrongCadence : FaultIo::apart;
            CHECK(doModeSwitch(next, old, false, true) == kIOReturnNotReady && gPaused && !gQuarantined);
            CHECK(doModeSwitch(next, old, false, true) == kIOReturnNotReady && noted("no rate is verified") == 1);
            d.holdPanel();   // applyDynamicMode
            CHECK(!d.lit && !d.published);
            asked();
            if (wrong) {
                CHECK(isHeld() && noted("stays dark") == 1);
                gIo.fault = FaultIo::none;
                edge(false);
                edge(true);
            }
            CHECK(isLit() && gHz == old && modes::matchesScanout(gIo, readPath(gIo), old));
            CHECK(noted("written again and verified") == 1 && d.repairs == 1u + wrong);
            for (const auto &half : gIo.half) CHECK(half.b2 == modes::modeByHz(old)->b2 && half.b3 == modes::modeByHz(old)->b3);
        }
        gIo.fault = FaultIo::none;
        CHECK(doModeSwitch(next, old, false, true) == kIOReturnSuccess && gHz == next);   // later changes work again
    } else if (mode == "normal") {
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
            packages = ['package/' + name for name in ('NativeGopDisplay', 'PianoDpu', 'PianoPolicy', 'PianoA830/adreno830/platform', 'include')]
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
        holds = ' recoverTiming()   //' in dpu
        policy = (tree / 'package/PianoPolicy/PianoPolicy.cpp').read_text()
        retries = 'NativeGopDisplay::retryWake()' in gop
        parts = {
            'RESULT': power,
            'REREAD': method(dpu, 'bool reread('),
            'SLEEP': method(dpu, 'bool panelSleep('),
            'WAKE': method(dpu, 'bool panelWake('),
            'REQUEST': between(dpu, '\nbool dpuSlicesPlatformFunction(', '    } else if (!gS.panelGate.admit(',
                               '    IOLockUnlock(gLock);\n    return true;'),
            'REPLY': between(dpu, '\nvoid serve()', '    if (want >= 0 && gA.panel) {\n      IOLockLock(gLock);',
                             '    if (gA.refresh == kRefreshAuto &&'),
            'RATE': '\n'.join([
                method(dpu, 'struct HeldTiming {') + ' gTimingHeld;' if holds else 'struct { unsigned hz = 0; } gTimingHeld;',
                *(method(dpu, name) for name in ('unsigned liveRate(', 'void holdTiming(') if holds),
                method(dpu, 'IOReturn doModeSwitch('),
                between(dpu, '\nuint32_t framePeriodUs(', 'uint32_t framePeriodUs(', '\n'),
                *(method(dpu, name) for name in ('void idleAppliedLocked(', 'void idleDisableLocked(')),
                between(dpu, '\nenum class IdleOutcome', 'enum class IdleOutcome', '\n'),
                method(dpu, 'IdleOutcome doIdleSwitch('),
                method(dpu, '__attribute__((noinline)) bool recoverTiming(') if holds else '',
                method(dpu, 'void refreshPanelOptions(')]),
            'DISPLAYWAKE': method((tree / 'package/PianoDpu/DpuColdKernel.inc').read_text(), 'bool displayWake('),
            'HOLDPANEL': method(gop, 'void NativeGopDisplay::holdPanel(') if holds else 'void NativeGopDisplay::holdPanel() {}',
            'RETRYWAKE': method(gop, 'bool NativeGopDisplay::retryWake(') if retries else 'bool NativeGopDisplay::retryWake() { return false; }',
            'POLICY': between(policy, '\nvoid PianoPolicy::perform(', '        if (fConfig.act) {\n', '        break;\n') if retries else '',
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
        cases += [(name, hz) for name in ('normal', 'missed', 'never', 'mode', 'key', 'busy') for hz in ('30', '60', '90', '120', '144')
                  if name not in ('mode', 'key', 'busy') or hz != '30']
        cases += [('down', '120')] + [(name, hz) for name in ('rate', 'fault', 'split-rate') for hz in ('30', '60')]
        return max([abs(subprocess.run([binary, *case], timeout=30).returncode) for case in cases])


if __name__ == '__main__':
    raise SystemExit(main())
