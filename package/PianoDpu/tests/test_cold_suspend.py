#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compile the real platform dispatch and copy worker against the cold register model."""
from pathlib import Path
import argparse
import subprocess

tests = Path(__file__).resolve().parent
pkg = tests.parent.parent
ap = argparse.ArgumentParser(description=__doc__)
ap.add_argument('--build', type=Path, required=True)
ap.add_argument('--source', type=Path, default=tests.parent / 'DpuSlices.cpp')
ap.add_argument('--gop', type=Path, default=pkg / 'NativeGopDisplay/NativeGopDisplay.cpp')
args = ap.parse_args()
out = args.build.resolve()
out.mkdir(parents=True, exist_ok=True)
s = args.source.read_text()
g = args.gop.read_text()
lamp = (pkg / 'PianoBacklight/PianoBacklight.cpp').read_text()
sleep = lamp[lamp.index('    if (p.sleep == 1) {'):lamp.index('    const bool resuming = p.sleep')]
ack = lamp[lamp.index('    if (p.display) display(p.on,'):lamp.index('    if (p.reference >= 0')]
dispatch = s.split('bool dpuSlicesPlatformFunction(')[-1].split('  if ((gA.dynamicRefresh')[0]
dispatch = dispatch[dispatch.index('  if (!name) return false;'):]
init = s.split('void dpuSlicesStart(IOService *dpu)\n{')[1].split('  if (gA.level < 2)')[0]
init = init.split('  thread_deallocate(t);')[1]
functions = ''.join('bool ' + name + '()' + s.split('bool ' + name + '()')[1].split('\n}')[0] + '\n}\n'
                    for name in ('panelSleep', 'panelWake'))
readback = s[s.index('bool reread(const char *after)'):s.index('bool doSwitch(')]
night = s[s.index('void nightShiftUpdateLocked('):s.index('\n}\n', s.index('void nightShiftUpdate(bool replay, const char *why)\n{')) + 3]
panel = g[g.index('bool NativeGopDisplay::setPanelPower('):]
panel = panel[:panel.index('\n}') + 2]
worker = g.split('        if (fPanelPower.begin(on)) {')[1].split('            if (fPanelPower.wakeComplete')[0]
transition = s.split('    bool panelOk = true;')[1].split('    if (colorDirty')[0]
colour = s.split('    if (colorDirty && gA.pcc)')[1].split('      if (nightMatrices !=')[0]
cold = next((line for line in s.splitlines() if 'const bool coldWake = want' in line), '')
(out / 'ColdCaller.inc').write_text(f'''
bool lampBarrier(bool systemSleep) {{
  auto &fCtl = rig->lamps;
  struct {{ int sleep; bool display, on; unsigned system, api; }} p{{systemSleep ? 1 : -1, !systemSleep, false, 0, 0}};
  auto display = [&](bool on, unsigned system, unsigned api) {{ fCtl.display(on, system, api); }};
  const auto restartAmbient = []() {{}};
  unsigned wakeDeadline = 1, gSleepTaken = 0, gBlankTaken = 0;
  const unsigned asked = 1, blank = 1;
  bool gDarkForSleep = false, gDarkForPanel = false;
{sleep}
{ack}
  CHECK(systemSleep ? gSleepTaken == asked && !wakeDeadline : gBlankTaken == blank);
  return systemSleep ? gDarkForSleep : gDarkForPanel;
}}
{readback}
{night}
{functions}
void install(IOService *dpu) {{
  (void)dpu;
{init}
}}
bool dispatch(const OSSymbol *name, IOReturn *result) {{
  (void)result;
{dispatch}
  return false;
}}
bool transition(int want) {{
  const int nightShiftPower = want;
  const bool colorDirty = false, modeSet = false, nightShiftDirty = false, colorRetry = false;
  {cold}
  bool panelOk = true;
{transition}
  if (colorDirty && gA.pcc){colour}
  }}
  return panelOk;
}}
{panel}
void NativeGopDisplay::copy() {{
  IOLockLock(fCopyLock);
  bool on;
  if (fPanelPower.begin(on)) {{
{worker}
    IOLockUnlock(fCopyLock);
  }}
}}
''')
subprocess.run(['python3', str(pkg.parent / 'tooling/panel/panel-tables.py'), 'header',
                str(pkg.parent / 'data/panel'), str(out / 'PanelTables.h')], check=True)
binary = out / 'cold-suspend'
subprocess.run(['clang++', '-std=c++20', '-Wall', '-Wextra', '-Werror', '-I', str(out),
                '-I', str(tests.parent), '-I', str(pkg / 'include'), '-I', str(pkg / 'PianoBacklight'),
                '-x', 'c++', str(tests / 'cold-suspend.cpp.in'), '-o', str(binary)], check=True)
raise SystemExit(subprocess.run([str(binary)]).returncode)
