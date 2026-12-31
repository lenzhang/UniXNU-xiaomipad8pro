#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""flipFunction's gate for a direct frame going back to the shadow, on the production body.

NativeGopDisplay keeps a GPU lease until this call answers Shown. The flipper has to get the question also after flips went off
for the boot, and nothing out under a sleeping panel is an answer, not a reason to be asked again."""
from pathlib import Path
import subprocess
import tempfile

package = Path(__file__).resolve().parents[1]
source = (package / 'DpuFlip.cpp').read_text()
start = source.index('bool flipFunction(const OSSymbol *name')
body = source[start:source.index('\n}', start) + 2]

fixture = r'''
#include <cassert>
#include <cstdio>
#include "DpuFlip.h"
using namespace pianodpu;
using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnBadArgument, kIOReturnOffline };
struct OSSymbol { bool isEqualTo(const OSSymbol *o) const { return this == o; } } symbol, *gSymbol = &symbol;
struct IOLock { bool held = false; } gate, externalGate, *gLock = &gate, *gExternalLock = &externalGate;
void IOLockLock(IOLock *l) { assert(l && !l->held); l->held = true; }
void IOLockUnlock(IOLock *l) { assert(l->held); l->held = false; }
struct KernelHw {};
bool gServing, gPanelPaused, gQuarantined, *gScaleClient;
unsigned long long gExternalGeneration;
struct { void request(PianoDpuExternalRequest &) {} } gExternal;
struct { void kick() {} } gWatch;
bool externalReady() { return false; }
bool flipPresentationQuarantined() { return gQuarantined; }
void notifyScaleClient() {}
struct {
  flip::State state = flip::State::ready;
  flip::Target current;
  struct { bool pending; uint64_t observedUs; } presentTiming;
  bool busy = false, native = false;
  unsigned asked = 0;
  bool directBusy() const { return busy; }
  bool quarantined() const { return gQuarantined; }
  bool needsNativeCopy() const { return native; }
  bool watching() const { return false; }
  bool cursorVisible() const { return false; }
  void requestCursor(PianoDpuCursorRequest &, bool) {}
  void requestScale(PianoDpuFlipRequest &, bool) {}
  void requestVideo(PianoDpuVideoRequest &) {}
  void requestUbwc(flip::UbwcRequest &, PianoDpuCursorRequest *) {}
  void request(PianoDpuFlipRequest &r, bool, bool) { ++asked; r.result = kPianoDpuFlipShown; }
  void requestDirect(PianoDpuDirectRequest &r, PianoDpuCursorRequest *, bool) {
    assert(gate.held && (!gPanelPaused || !busy));
    ++asked;
    busy = r.flip.surface != nullptr;
    r.flip.result = kPianoDpuFlipShown;
  }
  unsigned kept = 0;
  void keepDirect(PianoDpuFlipRequest &r) { ++kept; busy = false; r.result = kPianoDpuFlipShown; }
} gFlipper;
''' + body + r'''
static uint32_t ask(void *surface, IOReturn want = kIOReturnSuccess, uintptr_t info = 0)
{
  PianoDpuDirectRequest r{};
  r.flip.size = sizeof r;
  r.flip.version = kPianoDpuDirectVersion;
  r.flip.surface = surface;
  r.flip.result = kPianoDpuFlipResults;
  IOReturn status = -1;
  assert(flipFunction(&symbol, &r, reinterpret_cast<void *>(kPianoDpuFlipDirect), nullptr,
                      reinterpret_cast<void *>(info), &status));
  assert(status == want && !gate.held);
  return r.flip.result;
}

int main()
{
  int surface;
  // Before the service is up there is no lock, no direct frame and nothing to ask.
  gLock = nullptr;
  assert(ask(nullptr) == kPianoDpuFlipOff && ask(&surface) == kPianoDpuFlipOff && !gFlipper.asked);
  gLock = &gate;
  // Off for the boot with a frame the give-up's flush did not take off: no new frame, the return is still asked.
  gFlipper.state = flip::State::failed;
  gFlipper.busy = true;
  assert(ask(&surface) == kPianoDpuFlipOff && !gFlipper.asked);
  assert(ask(nullptr) == kPianoDpuFlipShown && gFlipper.asked == 1 && !gFlipper.busy);
  // A sleeping panel: its engines may stand still, so a frame that is out waits. With none out there is nothing to wait for.
  gFlipper.state = flip::State::ready;
  gServing = gPanelPaused = gFlipper.busy = true;
  assert(ask(nullptr) == kPianoDpuFlipPaused && ask(&surface) == kPianoDpuFlipPaused && gFlipper.asked == 1);
  gFlipper.busy = false;
  assert(ask(nullptr) == kPianoDpuFlipShown && ask(&surface) == kPianoDpuFlipPaused && gFlipper.asked == 2);
  // A mode change or a revert that left the scan-out unknown keeps everything.
  gPanelPaused = false;
  gFlipper.busy = gQuarantined = true;
  assert(ask(nullptr, kIOReturnOffline) == kPianoDpuFlipIndeterminate && gFlipper.asked == 2);
  // The lease alone: never the shadow, and for a frame (a fence time in the same argument) it means nothing.
  gQuarantined = false;
  assert(ask(nullptr, kIOReturnSuccess, kPianoDpuFlipKeepFrame) == kPianoDpuFlipShown && gFlipper.kept == 1 && gFlipper.asked == 2);
  assert(ask(&surface, kIOReturnSuccess, kPianoDpuFlipKeepFrame) == kPianoDpuFlipShown && gFlipper.kept == 1 && gFlipper.asked == 3);
  puts("flipFunction direct return: off for the boot, panel asleep, quarantined, before the service, the lease alone");
}
'''
with tempfile.TemporaryDirectory() as work:
    path = Path(work) / 'direct_return.cpp'
    path.write_text(fixture)
    subprocess.run(['c++', '-std=c++20', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined',
                    '-fno-sanitize-recover=all', f'-I{package}', f'-I{package}/tests', str(path), '-o', str(path.with_suffix(''))], check=True)
    subprocess.run([str(path.with_suffix(''))], check=True)
