# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# Origin: yzddmr6/onepluspad-2pro-macos, drivers/soc/power/tests/charge.cpp at PIN below.
"""Compare the registry fields with the pinned reference model. Run under nice -n 19.

Pass a local reference checkout and optionally an exported Piano tree. Only
git show reads the reference. Its generated header and C++ stay in a temporary
directory. No driver, installation or device build is invoked.
"""
from pathlib import Path
import subprocess
import sys
import tempfile
import os

GIT_ENV = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}

PIN = '8ba1bacd308cd8c9f370867ffa0f331450a854c4'
POWER = 'drivers/soc/power/'


def blob(name):
    return subprocess.check_output(['git', '-C', sys.argv[1], 'show', PIN + ':' + name], env=GIT_ENV)


def replay():
    source = blob(POWER + 'tests/charge.cpp').decode()
    # Reuse Sim and the complete charge-history block, including its assertions.
    # The extra dip is on PPS during the pump close, a path common to both boards.
    sim = source[:source.index('int main()')]
    start = source.index('    { // Fixed PD, then PPS.')
    end = source.index('    {', source.index('assert(t.m.lastCharge.path == Supply::Fixed9'))
    tests = source[start:end]
    for marker, name, var in (
        ('        checkPd();', 'pps', 's'),
        ('        assert(!last.pdos', 'pc', 's'),
        ('        assert(!s.m.online && s.m.lastCharge.ppsMv', 'reset', 's'),
        ('        assert(s.m.lastCharge.path == Supply::Base', 'asking', 's'),
        ('        assert(t.m.lastCharge.path == Supply::Fixed9', 'fixed', 't'),
    ):
        tests = tests.replace(marker, f'        dump("{name}", {var}.m.lastCharge);\n' + marker)
    return sim.replace('#include "UsbcPan.h"', '').replace('#include "BatteryText.h"', '') + '''
static void dump(const char *name, const ChargeSummary &q) {
    printf("%s %u %u %llu %llu %u %u %u %u %u %u", name, unsigned(q.path), unsigned(q.reason),
           (unsigned long long)q.peakMw, (unsigned long long)q.durationMs,
           q.ppsMinMv, q.ppsMaxMv, q.ppsLimitMa, q.ppsMv, q.ppsMa, q.pdos);
    for (unsigned i = 0; i < q.pdos; ++i) printf(" %08x", q.pdo[i]);
    puts("");
}
int main() {
''' + tests + '''
    Sim dip; dip.pps(3000); dip.run(2000, 1000);
    dip.f.pump.buckReady = true;
    dip.f.pump.ppsWantMv = 8800; dip.f.pump.ppsWantMa = 2000;
    dip.f.pump.delivering = true; dip.f.pumpInput = {dip.f.pump.seen, 8800, 2000}; dip.tick(1000);
    dip.f.usb.online = false; dip.f.usb.vbusUV = 200000; dip.f.port = {}; dip.tick(1000);
    assert(dip.m.online && !dip.m.lastCharge.durationMs);
    dip.f.usb.online = true; dip.f.usb.vbusUV = 5000000; dip.tick(1000);
    dip.f.usb.online = false; dip.f.port = {}; dip.run(3000, 1000);
    dump("dip", dip.m.lastCharge);
}
'''


cases = {'fixed': 'fixed before handback', 'asking': 'asking and missing read',
         'pps': 'fixed to PPS and rejected pair', 'pc': 'weak computer reconnect and sleep',
         'transport': 'transport restart', 'firmware': 'firmware restart', 'dip': 'VBUS dip with plug still in'}
with tempfile.TemporaryDirectory(dir=Path.cwd()) as tmp:
    t = Path(tmp)
    for header in ('ChargeModel', 'ChargeBoard', 'ChargeCell', 'ChargeFacts', 'ChargeSupply', 'ChargeLevers', 'ChargePump'):
        (t / (header + '.h')).write_bytes(blob(POWER + header + '.h'))
    for header in ('ChargeEnvelope.h', 'BatteryLimit.h'):
        (t / header).write_bytes(blob('drivers/board/erhai/charge/' + header))
    (t / 'board.toml').write_bytes(blob('boards/erhai/board.toml'))
    (t / 'compile.py').write_bytes(blob(POWER + 'compile.py'))
    subprocess.run([sys.executable, 'compile.py', '--header', 'board.toml', 'ErhaiPowerBoard.h'], cwd=t, check=True)
    (t / 'sim.cpp').write_text(replay())
    subprocess.run(['clang++', '-std=c++20', 'sim.cpp', '-o', 'sim'], cwd=t, check=True)
    rows = subprocess.check_output([t / 'sim'], text=True).splitlines()
    host = Path(__file__).with_name('full_history_host.py')
    result = subprocess.run([sys.executable, host, *sys.argv[2:]], stdout=subprocess.PIPE, text=True)
    print(result.stdout, end='')
    records = dict(line[7:].split(' | ') for line in result.stdout.splitlines() if line.startswith('record '))
    resets = iter(('transport', 'firmware'))
    seen = set()
    for line in rows:
        name, fields = line.split(' ', 1)
        if name == 'reset':
            name = next(resets)
        if records.get(cases[name]) != fields:
            sys.exit(f'{name}: expected {fields}, got {records.get(cases[name])}')
        seen.add(name)
    if seen != set(cases) or result.returncode:
        sys.exit('incomplete replay or failed host checks')
    print(f'{len(seen)} pinned donor records matched, including all PDO words')
