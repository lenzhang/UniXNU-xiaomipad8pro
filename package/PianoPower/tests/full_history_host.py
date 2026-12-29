# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the real history caller and publication code with scripted hardware replies.

nice -n 19 python3 package/PianoPower/tests/full_history_host.py [export]
Without a path, include this topic's shared hunks in a temporary copy.
With a path, exercise exactly that tree (including the unmodified predecessor).
"""
import pathlib
import shutil
import subprocess
import sys
import tempfile

here = pathlib.Path(__file__).resolve().parent
root = pathlib.Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else here.parents[2]
power = root / 'package/PianoPower'


def run(*args, **kw):
    subprocess.run(args, check=True, **kw)


def cut(a, b):
    start = src.index(a)
    return src[start:src.index(b, start)]


def method(name):
    start = src.index(' PianoPower::' + name + '(')
    return src[src.rindex('\n', 0, start):src.index('\n}\n', start) + 3]


with tempfile.TemporaryDirectory(dir=pathlib.Path.cwd()) as temp:
    t = pathlib.Path(temp)
    driver = power / 'PianoPower.cpp'
    if len(sys.argv) == 1 and 'struct ChargeHistory {' in driver.read_text():
        paths = ('package/PianoPower/PianoPower.cpp', 'package/PianoPower/tests/portcharge_source.py',
                 'package/PianoPower/tests/portcharge_host.cpp', 'package/PianoPower/tests/sleep/wake_host.py')
        for path in paths:
            (t / path).parent.mkdir(exist_ok=True, parents=True)
            shutil.copyfile(root / path, t / path)
        run('patch', '-s', '-p1', '-i', power / 'full-history-1227.patch', cwd=t)
        driver = t / paths[0]
    src = driver.read_text()
    old = 'struct ChargeHistory {' in src
    history = cut('struct ChargeHistory {', '// Explicit ldr/str') if old else '#include "ChargeHistory.h"\n'
    (t / 'types.inc').write_text(history + cut('struct CpSession {', '// The ADSP thread never touches'))
    edge = cut('  // Prefer the fresh CC', '  if (fLink.in.physical_detach') if old else '  recordCharge(v, o);'
    if not old:
        assert '  recordCharge(v, o);' in method('stepPolicy')
    (t / 'caller.inc').write_text(
        method('publishLastCharge') + method('cpAnswered') + ('' if old else method('recordCharge')) +
        'void PianoPower::edge(LinkView v, LinkOutcome o) {\n' + edge + '\n}\n' +
        'void PianoPower::send() {\n' +
        cut('  if (gCpSess && gCpSess->ppsPending && fMca.sent_write', '  fRequestDue = now +') + '}\n' +
        'void PianoPower::answer(uint64_t now) {\n' +
        cut('      const bool cp = cpAnswered(now);', '      if (gCpSess && gCpSess->plan.owns_volt') + '}\n' +
        'void PianoPower::read() {\n' + ('' if old else '    const int r = McaAnswer;\n' +
        cut('    if (fPolicyOn && (r == McaAnswer || r == McaCycleDone))', '    if (gCpSess &&')) + '}\n' +
        'void PianoPower::pump() {\n' + ('' if old else '  auto &S = *gCpSess; auto &y = S.sys;\n' +
        cut('  fHistory.pumpInput(', '  piano_cp_decide(') +
        cut('  fHistory.pumpReason(', '  if (!S.plan.owns_volt')) + '}\n')
    flags = ['-Wall', '-Wextra', '-Werror', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
             '-I', t, '-I', power, '-I', root / 'package/include']
    run('clang', '-std=c11', *flags, '-c', power / 'ChargePolicy.c', '-o', t / 'policy.o')
    run('clang++', '-std=c++20', *flags, here / 'full_history_host.cpp', t / 'policy.o', '-o', t / 'history')
    sys.exit(subprocess.run([t / 'history']).returncode)
