#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Replay the 0184 recorder on a byte bank. Optionally pass an applied source export to run EARLY_BOOT."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parents[1]
PM = HERE / 'piano-pm'
HEADER = 'piano_halt_cause_policy.h'
PATCH = next((HERE.parents[1] / 'patches/k27').glob('0184-*.patch'))
RECORD = next((HERE.parents[1] / 'patches/k27').glob('0097-*.patch'))
MUTANTS = [
    ('PHC_PANIC = PH_PANIC', 'PHC_PANIC = 0x4a'),
    ('PHC_GUARD + cpu', 'PHC_GUARD + 1'),
    ('PHC_NO_EXEC = 0x48', 'PHC_NO_EXEC = 0x47'),
    ('stackshot ? PHC_STACKSHOT', '!stackshot ? PHC_STACKSHOT'),
    ('resume ? PHC_RESUME', 'resume ? PHC_UNKNOWN'),
    ('cpu : PHC_UNKNOWN', 'cpu : 0'),
    ('r[1] == PH_VERSION &&', 'r[1] != 0 &&'),
    ('&& r[PH_CAUSE]', '&& 0'),
    ('r[0] != PH_MAGIC', 'r[0] == PH_MAGIC'),
    ('s == PR_GUARD_CPU', 's == PR_TIMER'),
    ('s <= PR_GPU_RESET + 6', 's < PR_GPU_RESET + 6'),
    ('s >= PR_PANIC_PE_RESET', 's > PR_PANIC_PE_RESET'),
    ('i <= piano_record_end(r)', 'i < piano_record_end(r)'),
    ('r[i] == PH_PANIC', 'r[i] == PH_FINAL'),
    ('!final &&', 'final &&'),
    ('r[PH_WDT] < 8', 'r[PH_WDT] < 7'),
    ('unclean, no recorded resetter', 'none'),
    ('%s-stop-timeout-unknown', '%s-stop-timeout-CPU0'),
    ('%s-resume-timeout', '%s-stop-timeout'),
]


def main():
    patch = PATCH.read_text()
    added = '\n'.join(s[1:] for s in patch.splitlines() if s.startswith('+') and not s.startswith('+++'))
    header = (PM / HEADER).read_text()
    diff = patch.split(f'+++ b/osfmk/arm64/{HEADER}\n')[1].split('diff --git')[0]
    assert ''.join(s[1:] for s in diff.splitlines(True) if s.startswith('+')) == header
    for trigger in ('piano_halt_capture(piano_guard_cause(stuck))', 'piano_halt_capture(PHC_NO_EXEC)'):
        assert patch.split(trigger)[1].splitlines()[1].strip().startswith('piano_guard_retry_reset();')
    assert 'piano_debug_timeout(is_stackshot, false, timeout_cpu)' in added
    assert 'piano_debug_timeout(trap_is_stackshot, true, -1)' in added
    assert 'piano_halt_healthy();' in added and 'strlcat(piano_last_halt, cause,' in added
    assert not any(t in added for t in ('delay(', 'PE_parse_boot_arg', 'SYSCTL_', 'SDAM_RETRY', 'SDAM_REASON'))
    # The record must not hang on an optional device-tree node: pad1's tree had no Bluetooth address and lost it.
    init = RECORD.read_text().split('+piano_last_halt_init(void)\n')[1].split('\n+}')[0]
    assert 'ml_psci_conduit' in init and 'SecureDT' not in init, 'the reset record depends on a device-tree node'
    start = added.index('static uint8_t halt_previous;')
    end = added.index('\n}', added.index('piano_halt_open(', start)) + 2
    with tempfile.TemporaryDirectory() as d:
        work = Path(d)
        staged = []
        if len(sys.argv) > 1:
            arm = Path(sys.argv[1]) / 'osfmk/arm64'
            machine = (arm / 'machine_routines.c').read_text()
            assert added[start:end] in machine
            assert machine.count('piano_halt_healthy();') == 1
            assert 'piano_halt_healthy();' in machine.split('\npiano_guard_healthy(')[1].split('\n}')[0]
            init = machine.index('static void\npiano_last_halt_init(void)')
            (work / 'init.inc').write_text(machine[init:machine.index('\n}', init) + 2] + '\n')
            assert (arm / HEADER).read_text() == header
            for name in ('piano_halt_trace.h', 'piano_halt_record.h'):
                (work / name).write_bytes((arm / name).read_bytes())
            staged.append('-DSTAGED')
        (work / 'recorder.inc').write_text(added[start:end] + '\n')
        report = next(line for line in added.splitlines() if 'printf("piano-last-halt: first-cause=' in line)
        (work / 'report.inc').write_text(report + '\n')
        (work / 'test.c').write_bytes((PM / 'test_piano_halt_cause_policy.c').read_bytes())

        def run(policy, *flags):
            (work / HEADER).write_text(policy)
            subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-I', HERE / 'piano-halt', *staged, *flags, 'test.c', '-o', 'test'], check=True, cwd=d)
            return subprocess.run([work / 'test'], capture_output=True, text=True)

        for flags in (['-O2'], ['-O1', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']):
            result = run(header, *flags)
            if result.returncode:
                raise SystemExit(result.stderr)
            print(result.stdout.strip())
        for old, new in MUTANTS:
            assert header.count(old) == 1, old
            if run(header.replace(old, new), '-O2').returncode != 1:
                raise SystemExit(f'mutant escaped: {old} -> {new}')
    print(f'0184: {len(MUTANTS)} policy mutants caught')


if __name__ == '__main__':
    main()
