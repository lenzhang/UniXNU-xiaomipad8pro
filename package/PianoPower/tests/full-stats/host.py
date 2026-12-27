#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run under nice -n 19. Uses only host stand-ins and the specified export of the production sources."""
import re
import subprocess
import sys
import tempfile
from pathlib import Path

here = Path(__file__).resolve().parent
repo = here.parents[3]
tree = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else repo
power = tree / 'package/PianoPower'
policy = tree / 'package/PianoPolicy'
worker = (power / 'PianoPower.cpp').read_text()


def between(src, start, end):
    i = src.index(start)
    return src[i:src.index(end, i)]


def smc_source():
    # The same IOUserClient fixture as test_smc_client.py. Substitute the actual
    # charge transaction for its test peer, down through cancelQueued/decide.
    model = (Path(sys.argv[2] if len(sys.argv) > 2 else tree) / 'package/PianoPolicy/tests/smc_client_fixture.cpp.in').read_text()
    client = re.sub(r'^#include .*$', '', (policy / 'AppleSmc.cpp').read_text(), flags=re.M)
    worker_fields = between(worker, '  IOLock *fConfigLock', '  uint32_t fStatusSeq')
    methods = between(worker, 'IOReturn PianoPower::setProperties', '// Same worker and pin ownership')
    bench = between((here.parent / "chargerdata_acsync_host.cpp").read_text(), "struct Policy {", "static BatteryValues onPower")
    return (model[:model.index('// ---- PianoPower as')].replace('//@APPLE_SMC@', client)
            + between(model, 'struct Reply {', 'int main()')
            + (here / 'chls.cpp.in').read_text().replace('// FIELDS', worker_fields).replace('// METHODS', methods + bench))


def run(*args):
    subprocess.run(args, check=True)


with tempfile.TemporaryDirectory(dir=Path.cwd(), prefix='.full-stats-') as directory:
    out = Path(directory)
    flags = ['-Wall', '-Wextra', '-Werror', '-Wno-unused-function', '-I', power, '-I', policy,
             '-I', repo / 'package/include', '-I', out]
    run('python3', repo / 'tooling/firmware/make-fwset-header.py', '--sets', repo / 'firmware/known-sets',
        '--sets', here.parent / 'fixtures/fwsets', '--out-dir', out)
    objects = []
    for src in [power / 'ChargePolicy.c', power / 'PianoMca.c', power / 'AcDebounce.c', out / 'PianoFwSets.c']:
        obj = out / (src.stem + '.o')
        run('clang', '-std=c11', *flags, '-c', src, '-o', obj)
        objects.append(obj)
    (out / "publication.inc").write_text(between(worker, "void PianoPower::publishBattery(", "// The critical battery watch"))
    failed = False
    for name, body in [('power_source', (here / 'power_source.cpp').read_text()), ('chls', smc_source())]:
        src = out / (name + '.cpp')
        src.write_text(body)
        run('clang++', '-std=c++20', *flags, '-I', here, src, *objects, '-o', out / name)
        failed |= subprocess.run([out / name]).returncode != 0
    run('clang++', '-std=c++20', *flags, here / 'smc.cpp', '-I', here.parents[1], '-o', out / 'smc')
    run(out / 'smc')
    sys.exit(int(failed))
